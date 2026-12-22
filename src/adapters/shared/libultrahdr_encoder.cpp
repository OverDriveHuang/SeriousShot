#include "adapters/shared/libultrahdr_encoder.hpp"
#include "core/image_software_metadata.hpp"
#include "domain/color/extended_p3_mapper.hpp"
#include "domain/color/display_p3_icc_profile.hpp"

#include "domain/output/screenshot_tone_map.hpp"

#include <ultrahdr_api.h>
#include <ultrahdr/gainmapmath.h>
#include <ultrahdr/icc.h>
#include <ultrahdr/jpegdecoderhelper.h>
#include <ultrahdr/jpegencoderhelper.h>

#include <algorithm>
#include <array>
#include <csetjmp>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

extern "C" {
#include <jpeglib.h>
}

namespace hdrshot {
namespace {

using EncoderHandle = std::unique_ptr<uhdr_codec_private_t, decltype(&uhdr_release_encoder)>;

Error codec_error(
    const char* stage,
    const uhdr_error_info_t* native = nullptr,
    std::map<std::string, std::string> context = {}) {
  context["stage"] = stage;
  if (native != nullptr) {
    context["nativeCode"] = std::to_string(static_cast<int>(native->error_code));
    if (native->has_detail != 0) context["nativeDetail"] = native->detail;
  }
  return Error{ErrorCode::ultra_hdr_encoding_failed, "LibUltraHdrEncoder",
               Retryability::never, std::move(context)};
}

bool succeeded(const uhdr_error_info_t& status) {
  return status.error_code == UHDR_CODEC_OK;
}

struct JpegError {
  jpeg_error_mgr manager{};
  std::jmp_buf jump;
  char message[JMSG_LENGTH_MAX]{};
};

void jpeg_failure(j_common_ptr codec) {
  auto* error = reinterpret_cast<JpegError*>(codec->err);
  codec->err->format_message(codec, error->message);
  std::longjmp(error->jump, 1);
}

struct JpegState {
  jpeg_compress_struct codec{};
  JpegError error{};
  unsigned char* bytes{};
  unsigned long byte_count{};
  ~JpegState() {
    if (codec.mem != nullptr) jpeg_destroy_compress(&codec);
    std::free(bytes);
  }
};

// All nonnegative binary16 inputs through 1.0. A ~15 KB immutable table avoids
// repeating pow() for every channel; calculations use the shared FP32 OETF.
const auto& sdr_srgb_codes() {
  static const auto codes = [] {
    std::array<std::uint8_t, 0x3C01U> result{};
    for (std::size_t i = 0; i < result.size(); ++i) {
      const auto linear = ExtendedP3Mapper::decode_binary16(
          static_cast<std::uint16_t>(i)).value();
      result[i] = static_cast<std::uint8_t>(std::lround(
          255.0F * ExtendedP3Mapper::encode_extended_srgb(linear)));
    }
    return result;
  }();
  return codes;
}

Result<EncodedUltraHdrJpeg, Error> encode_sdr_jpeg(
    const LinearDisplayP3HalfImage& source, UltraHdrJpegQuality quality,
    std::string_view software) {
  const auto icc = DisplayP3IccProfile::bytes();
  if (icc.empty() || icc.size() > std::numeric_limits<unsigned int>::max()) {
    return Result<EncodedUltraHdrJpeg, Error>::failure(codec_error("sdr_icc"));
  }
  const auto width = static_cast<std::size_t>(source.size_px.width);
  std::vector<JSAMPLE> row(width * 3U);
  const auto exif = software.empty() ? std::vector<std::uint8_t>{}
                                     : jpeg_software_exif(software);
  const auto& codes = sdr_srgb_codes();
  const bool allow_edge_clip = source.source_visible_maximum_linear_component.has_value();
  const auto state = std::make_unique<JpegState>();
  state->codec.err = jpeg_std_error(&state->error.manager);
  state->error.manager.error_exit = jpeg_failure;
  // All RAII owners precede setjmp; mutable libjpeg state lives on the heap.
  // No C++ object with a destructor may be created across a fallible JPEG call.
  if (setjmp(state->error.jump) != 0) {
    return Result<EncodedUltraHdrJpeg, Error>::failure(codec_error(
        "sdr_jpeg", nullptr, {{"nativeDetail", state->error.message}}));
  }
  jpeg_create_compress(&state->codec);
  jpeg_mem_dest(&state->codec, &state->bytes, &state->byte_count);
  state->codec.image_width = static_cast<JDIMENSION>(source.size_px.width);
  state->codec.image_height = static_cast<JDIMENSION>(source.size_px.height);
  state->codec.input_components = 3;
  state->codec.in_color_space = JCS_RGB;
  jpeg_set_defaults(&state->codec);
  // Standard JPEG RGB->YCbCr coefficients, independent of P3 primaries.
  // 4:4:4 retains colored text/edges and matches the current UHDR base layout.
  for (int c = 0; c < 3; ++c) {
    state->codec.comp_info[c].h_samp_factor = 1;
    state->codec.comp_info[c].v_samp_factor = 1;
  }
  jpeg_set_quality(&state->codec, ultra_hdr_jpeg_quality_value(quality), TRUE);
  state->codec.dct_method = JDCT_ISLOW;
  jpeg_start_compress(&state->codec, TRUE);
  if (!exif.empty()) {
    jpeg_write_marker(&state->codec, JPEG_APP0 + 1, exif.data(),
                      static_cast<unsigned int>(exif.size()));
  }
  jpeg_write_icc_profile(&state->codec, icc.data(), static_cast<unsigned int>(icc.size()));
  while (state->codec.next_scanline < state->codec.image_height) {
    const auto start = static_cast<std::size_t>(state->codec.next_scanline) * width * 4U;
    for (std::size_t x = 0; x < width; ++x) {
      for (std::size_t c = 0; c < 3; ++c) {
        auto bits = source.rgba_half[start + x * 4U + c];
        // Renderer-owned SDR classification allows final clipping of positive
        // finite AA residuals and capture-tolerance excursions; source stays intact.
        if (allow_edge_clip && bits > 0x3C00U && bits < 0x7C00U) bits = 0x3C00U;
        // Accept signed zero; reject negative, >1, NaN or infinity instead of
        // silently clipping a renderer contract violation into SDR.
        if (bits > 0x3C00U && bits != 0x8000U) {
          return Result<EncodedUltraHdrJpeg, Error>::failure(
              codec_error("sdr_sample_out_of_range"));
        }
        row[x * 3U + c] = codes[bits == 0x8000U ? 0U : bits];
      }
    }
    JSAMPROW row_pointer = row.data();
    if (jpeg_write_scanlines(&state->codec, &row_pointer, 1) != 1) {
      return Result<EncodedUltraHdrJpeg, Error>::failure(codec_error("sdr_scanline"));
    }
  }
  jpeg_finish_compress(&state->codec);
  return Result<EncodedUltraHdrJpeg, Error>::success(EncodedUltraHdrJpeg{
      std::vector<std::uint8_t>(state->bytes, state->bytes + state->byte_count),
      JpegOutputKind::display_p3_sdr});
}

// Gain is measured against the pixels an Ultra HDR reader will actually
// decode. RGB shares the range, exponent and offsets for both ISO and XMP.
constexpr float kGainOffset = 0.5F / static_cast<float>(kUltraHdrReferenceWhiteNits);
struct GainStats {
  float lo{}, hi{};  // Include 0 stops (no change), even on a constant image.
  double sum{};
};

struct GainCurve {
  float lo, hi, gamma;
};

GainCurve gain_curve(const GainStats& stats, std::size_t samples) {
  const float span = stats.hi - stats.lo;
  if (span < 1e-4F) return {stats.lo, stats.lo + 0.1F, 1.0F};
  const double mean = (stats.sum / static_cast<double>(samples) - stats.lo) / span;
  // Favor local code density near the mean log gain, regularized toward
  // gamma=1. Half a code avoids log(0). This is not a brightness exponent.
  const auto gamma = static_cast<float>(std::clamp(
      2.0 / (1.0 - std::log(std::max(0.5 / 255.0, mean))), 0.5, 1.2));
  float lo = stats.lo, hi = stats.hi;
  if (lo < 0 && hi > 0) {
    // A neutral code is also decoded through libultrahdr's rounded gain
    // table. Place zero at or above both decoders' coordinates. Otherwise
    // the offset can turn an exactly black pixel into a nonzero sample.
    constexpr float steps = static_cast<float>(ultrahdr::kGainFactorNumEntries - 1);
    auto z = std::clamp(std::lround(255.0F * std::pow(-lo / span, gamma)), 1L, 254L);
    float x{};
    for (; z < 255; ++z) {
      const float exact = std::pow(static_cast<float>(z) / 255.0F, 1.0F / gamma);
      x = std::max(exact, std::round(exact * steps) / steps);
      // A coarse table near the lower endpoint can cross a code boundary.
      if (std::lround(255.0F * std::pow(x, gamma)) == z) break;
    }
    const float extent = std::max(-lo / x, hi / (1.0F - x));
    lo = -x * extent;
    hi = (1.0F - x) * extent;
  }
  return {lo, hi, gamma};
}

// No shared per-pixel state. Merge statistics in row order on both platforms.
template <class Function>
void run_gain_rows(std::size_t w, std::size_t h, const Function& process) {
  const std::size_t count = std::min({h, (w * h + 65535U) / 65536U,
      static_cast<std::size_t>(std::clamp(std::thread::hardware_concurrency(), 1U, 12U))});
  std::array<std::jthread, 11> workers;
  std::size_t started = 0;
  try {
    for (; started + 1 < count; ++started) {
      workers[started] = std::jthread(process, h * started / count, h * (started + 1) / count);
    }
  } catch (const std::bad_alloc&) {
    // Limited resources need not prevent finishing the image.
  } catch (const std::system_error&) {
    // If a thread cannot be started, the caller handles all remaining rows.
  }
  process(h * started / count, h);
  for (std::size_t i = 0; i < started; ++i) workers[i].join();
}

bool make_gain_codes(const LinearDisplayP3HalfImage& hdr, uhdr_raw_image_t& decoded,
                     std::vector<std::uint8_t>& codes, uhdr_gainmap_metadata_t& metadata) {
  const std::size_t w = decoded.w, h = decoded.h;
  const auto samples = w * h * 3U;
  // Bound the temporary buffer for very large captures. Instead of allocating
  // several GiB, recompute log gains on the second pass for those images.
  const bool cache = samples <= (128U * 1024U * 1024U) / sizeof(float);
  auto gains = cache ? std::make_unique_for_overwrite<float[]>(samples) : nullptr;
  std::vector<GainStats> rows(h);
  const auto pixel = [&](std::size_t x, std::size_t y) {
    const auto sdr = ultrahdr::srgbInvOetfLUT(
        ultrahdr::p3YuvToRgb(ultrahdr::getYuv444Pixel(&decoded, x, y)));
    const auto* bits = hdr.rgba_half.data() + 4U * (y * w + x);
    const auto gain = [](std::uint16_t v, float s) {
      return std::log2((ultrahdr::halfToFloat(v) + kGainOffset) / (s + kGainOffset));
    };
    return std::array{gain(bits[0], sdr.r), gain(bits[1], sdr.g), gain(bits[2], sdr.b)};
  };
  run_gain_rows(w, h, [&](std::size_t begin, std::size_t end) {
    for (auto y = begin; y < end; ++y) {
      GainStats row;
      auto pos = y * w * 3U;
      for (std::size_t x = 0; x < w; ++x) {
        for (const auto value : pixel(x, y)) {
          if (gains) gains[pos++] = value;
          row.lo = std::min(row.lo, value);
          row.hi = std::max(row.hi, value);
          row.sum += value;
        }
      }
      rows[y] = row;
    }
  });
  GainStats stats;
  for (const auto& row : rows) {
    stats.lo = std::min(stats.lo, row.lo);
    stats.hi = std::max(stats.hi, row.hi);
    stats.sum += row.sum;
  }
  if (!std::isfinite(stats.sum)) return false;
  const auto curve = gain_curve(stats, samples);
  codes.resize(samples);
  const auto quantize = [&](float v) {
    const float u = std::clamp((v - curve.lo) / (curve.hi - curve.lo), 0.0F, 1.0F);
    return static_cast<std::uint8_t>(std::pow(u, curve.gamma) * 255.0F + 0.5F);
  };
  run_gain_rows(w, h, [&](std::size_t begin, std::size_t end) {
    auto pos = begin * w * 3U;
    if (gains) {
      for (; pos < end * w * 3U; ++pos) codes[pos] = quantize(gains[pos]);
    } else {
      for (auto y = begin; y < end; ++y) {
        for (std::size_t x = 0; x < w; ++x) {
          for (const auto v : pixel(x, y)) codes[pos++] = quantize(v);
        }
      }
    }
  });
  for (unsigned c = 0; c < 3; ++c) {
    metadata.min_content_boost[c] = std::exp2(curve.lo);
    metadata.max_content_boost[c] = std::exp2(curve.hi);
    metadata.offset_sdr[c] = metadata.offset_hdr[c] = kGainOffset;
    metadata.gamma[c] = curve.gamma;
  }
  metadata.use_base_cg = 1;
  metadata.hdr_capacity_min = 1.0F;
  metadata.hdr_capacity_max = static_cast<float>(std::min(
      hdr.maximum_linear_component, 10000.0 / kUltraHdrReferenceWhiteNits));
  return true;
}

// API-4 consumes the EXIF segment from the already-compressed base image.
bool attach_software(std::vector<std::uint8_t>& jpeg, std::string_view software) {
  if (jpeg.size() < 6 || jpeg[0] != 0xff || jpeg[1] != 0xd8) return false;
  if (software.empty()) return true;
  const std::size_t at = jpeg[2] == 0xff && jpeg[3] == 0xe0
      ? 4U + 256U * jpeg[4] + jpeg[5] : 2U;
  if (at > jpeg.size()) return false;
  auto exif = jpeg_software_exif(software);
  const auto length = exif.size() + 2U;
  exif.insert(exif.begin(), {0xff, 0xe1, static_cast<std::uint8_t>(length >> 8),
                            static_cast<std::uint8_t>(length & 255U)});
  jpeg.insert(jpeg.begin() + static_cast<std::ptrdiff_t>(at), exif.begin(), exif.end());
  return true;
}

// Both setters copy their JPEG. Release the temporary images before muxing.
std::optional<Error> set_hdr_images(uhdr_codec_private_t* encoder,
                                    const UltraHdrEncodeRequest& request) {
  const auto& source = *request.linear_display_p3;
  const auto width = static_cast<std::size_t>(source.size_px.width);
  const auto height = static_cast<std::size_t>(source.size_px.height);
  const auto quality = ultra_hdr_jpeg_quality_value(request.quality);
  std::vector<std::uint8_t> base;
  {
    const auto cpu_base = source.sdr_rgba8.empty()
        ? screenshot_sdr_base(source.rgba_half) : std::vector<std::uint8_t>{};
    const auto& rgba = source.sdr_rgba8.empty() ? cpu_base : source.sdr_rgba8;
    if (rgba.size() != source.rgba_half.size()) {
      return codec_error("validate_sdr_intent");
    }
    uhdr_raw_image_t sdr{};
    sdr.fmt = UHDR_IMG_FMT_32bppRGBA8888;
    sdr.cg = UHDR_CG_DISPLAY_P3;
    sdr.ct = UHDR_CT_SRGB;
    sdr.range = UHDR_CR_FULL_RANGE;
    // The NEON converter reads 16 pixels per iteration, including the tail.
    // JPEG also reads whole 8-pixel blocks on the scalar path. Extend the
    // last colour through both tails, then encode only the visible width.
    const auto stride = ((width + 15U) / 16U) * 16U;
    std::vector<std::uint8_t> padded;
    if (stride != width) {
      padded.resize(4U * stride * height);
      for (std::size_t y = 0; y < height; ++y) {
        const auto* row = rgba.data() + y * width * 4U;
        auto* out = padded.data() + y * stride * 4U;
        std::copy_n(row, width * 4U, out);
        for (auto x = width; x < stride; ++x)
          std::copy_n(row + (width - 1U) * 4U, 4U, out + x * 4U);
      }
    }
    sdr.w = sdr.stride[0] = static_cast<unsigned int>(stride);
    sdr.h = static_cast<unsigned int>(height);
    sdr.planes[0] = padded.empty() ? const_cast<std::uint8_t*>(rgba.data()) : padded.data();
#if defined(UHDR_ENABLE_INTRINSICS) && (defined(__ARM_NEON__) || defined(__ARM_NEON))
    auto yuv = ultrahdr::convert_raw_input_to_ycbcr_neon(&sdr);
#else
    auto yuv = ultrahdr::convert_raw_input_to_ycbcr(&sdr);
#endif
    auto icc = ultrahdr::IccHelper::writeIccProfile(UHDR_CT_SRGB, UHDR_CG_DISPLAY_P3);
    if (!icc || !yuv || yuv->fmt != UHDR_IMG_FMT_24bppYCbCr444) {
      return codec_error("prepare_base");
    }
    yuv->w = static_cast<unsigned int>(width);
    ultrahdr::JpegEncoderHelper jpeg;
    const auto rc = jpeg.compressImage(yuv.get(), quality, icc->getData(), icc->getLength());
    if (!succeeded(rc)) {
      return codec_error("compress_base", &rc);
    }
    const auto j = jpeg.getCompressedImage();
    const auto* bytes = static_cast<const std::uint8_t*>(j.data);
    base.assign(bytes, bytes + j.data_sz);
    if (!attach_software(base, request.software)) {
      return codec_error("base_exif");
    }
  }

  uhdr_gainmap_metadata_t metadata{};
  std::vector<std::uint8_t> codes;
  {
    ultrahdr::JpegDecoderHelper decoder;
    const auto rc = decoder.decompressImage(base.data(), base.size(), ultrahdr::DECODE_TO_YCBCR_CS);
    if (!succeeded(rc)) {
      return codec_error("decode_base", &rc);
    }
    auto pixels = decoder.getDecompressedImage();
    if (pixels.fmt != UHDR_IMG_FMT_24bppYCbCr444 || pixels.w != width || pixels.h != height ||
        !make_gain_codes(source, pixels, codes, metadata)) {
      return codec_error("compute_gain_map");
    }
  }

  uhdr_raw_image_t map{};
  map.fmt = UHDR_IMG_FMT_24bppRGB888;
  map.w = map.stride[0] = static_cast<unsigned int>(width);
  map.h = static_cast<unsigned int>(height);
  map.planes[0] = codes.data();
  const auto alternate = ultrahdr::IccHelper::writeIccProfile(UHDR_CT_PQ, UHDR_CG_DISPLAY_P3);
  if (!alternate) {
    return codec_error("alternate_icc");
  }
  ultrahdr::JpegEncoderHelper gain_encoder;
  auto status = gain_encoder.compressImage(
      &map, quality, alternate->getData(), alternate->getLength());
  if (!succeeded(status)) {
    return codec_error("compress_gain", &status);
  }
  auto gain = gain_encoder.getCompressedImage();
  uhdr_compressed_image_t jpeg{};
  jpeg.data = base.data();
  jpeg.data_sz = jpeg.capacity = base.size();
  jpeg.cg = UHDR_CG_DISPLAY_P3;
  jpeg.ct = UHDR_CT_SRGB;
  jpeg.range = UHDR_CR_FULL_RANGE;
  status = uhdr_enc_set_compressed_image(encoder, &jpeg, UHDR_BASE_IMG);
  if (!succeeded(status)) {
    return codec_error("set_base", &status);
  }
  status = uhdr_enc_set_gainmap_image(encoder, &gain, &metadata);
  if (!succeeded(status)) {
    return codec_error("set_gain", &status);
  }
  return std::nullopt;
}

}  // namespace

Result<EncodedUltraHdrJpeg, Error> LibUltraHdrEncoder::encode(
    const UltraHdrEncodeRequest& request) {
  if (request.linear_display_p3 == nullptr ||
      !valid_ultra_hdr_jpeg_quality(request.quality) ||
      !valid_software_metadata(request.software)) {
    return Result<EncodedUltraHdrJpeg, Error>::failure(
        codec_error("validate_request"));
  }
  const auto& source = *request.linear_display_p3;
  if (source.size_px.width <= 0 || source.size_px.height <= 0 ||
      source.size_px.width > kUltraHdrMaximumDimension ||
      source.size_px.height > kUltraHdrMaximumDimension ||
      source.reference_white_nits != kUltraHdrReferenceWhiteNits ||
      !std::isfinite(source.maximum_linear_component) ||
      source.maximum_linear_component < 0.0 ||
      (source.source_visible_maximum_linear_component &&
       (!std::isfinite(*source.source_visible_maximum_linear_component) ||
        *source.source_visible_maximum_linear_component < 0.0 ||
        *source.source_visible_maximum_linear_component > source.maximum_linear_component))) {
    return Result<EncodedUltraHdrJpeg, Error>::failure(
        codec_error("validate_source_contract"));
  }
  const auto width = static_cast<std::size_t>(source.size_px.width);
  const auto height = static_cast<std::size_t>(source.size_px.height);
  if (width > std::numeric_limits<std::size_t>::max() / height / 4U ||
      source.rgba_half.size() != width * height * 4U) {
    return Result<EncodedUltraHdrJpeg, Error>::failure(
        codec_error("validate_source_shape"));
  }

  if (jpeg_output_kind(source) == JpegOutputKind::display_p3_sdr) {
    return encode_sdr_jpeg(source, request.quality, request.software);
  }

  EncoderHandle encoder{uhdr_create_encoder(), &uhdr_release_encoder};
  if (!encoder) {
    return Result<EncodedUltraHdrJpeg, Error>::failure(
        codec_error("create_encoder"));
  }
  if (auto failure = set_hdr_images(encoder.get(), request)) {
    return Result<EncodedUltraHdrJpeg, Error>::failure(std::move(*failure));
  }
  auto status = uhdr_enc_set_output_format(encoder.get(), UHDR_CODEC_JPG);
  if (!succeeded(status)) {
    return Result<EncodedUltraHdrJpeg, Error>::failure(codec_error("set_jpeg_output", &status));
  }
  status = uhdr_encode(encoder.get());
  if (!succeeded(status)) {
    return Result<EncodedUltraHdrJpeg, Error>::failure(
        codec_error("encode", &status));
  }
  const uhdr_compressed_image_t* stream = uhdr_get_encoded_stream(encoder.get());
  if (stream == nullptr || stream->data == nullptr || stream->data_sz < 4U) {
    return Result<EncodedUltraHdrJpeg, Error>::failure(
        codec_error("get_encoded_stream"));
  }
  const auto* first = static_cast<const std::uint8_t*>(stream->data);
  std::vector<std::uint8_t> bytes(first, first + stream->data_sz);
  if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    return Result<EncodedUltraHdrJpeg, Error>::failure(
        codec_error("validate_encoded_size"));
  }
  if (bytes[0] != 0xFFU || bytes[1] != 0xD8U ||
      bytes[bytes.size() - 2U] != 0xFFU || bytes.back() != 0xD9U ||
      is_uhdr_image(static_cast<void*>(bytes.data()),
                    static_cast<int>(bytes.size())) != 1) {
    return Result<EncodedUltraHdrJpeg, Error>::failure(
        codec_error("validate_encoded_stream"));
  }
  return Result<EncodedUltraHdrJpeg, Error>::success(
      EncodedUltraHdrJpeg{std::move(bytes)});
}

}  // namespace hdrshot
