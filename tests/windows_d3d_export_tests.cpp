#include "platform/windows/windows_d3d_export.hpp"
#include "platform/windows/windows_color.hpp"
#include "platform/windows/windows_annotation_upload.hpp"
#include "domain/color/extended_p3_mapper.hpp"
#include "domain/color/pq_reference_white_mapper.hpp"
#include "domain/color/capture_edr_boundary.hpp"
#include "domain/color/display_p3_icc_profile.hpp"
#include "domain/output/screenshot_tone_map.hpp"
#include "domain/png/png_encoder.hpp"
#include "adapters/shared/libultrahdr_encoder.hpp"
#include "ultra_hdr_metadata_test_support.hpp"
#include <ultrahdr/jpegdecoderhelper.h>
#include <zlib.h>
#include "test_support.hpp"
#include "windows_mixed_clean_test_support.hpp"
#include <iostream>
#include <algorithm>
#include <bit>
#include <string_view>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>

#include "application/export_workflow.hpp"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <wrl/client.h>
#include <future>
#include <latch>
#include <mutex>

namespace hdrshot {
struct WindowsD3DExportTestAccess {
  static void install(WindowsD3DExportPixelProcessor& processor, void* context,
                      WindowsD3DExportPixelProcessor::DeviceProbe probe) {
    processor.set_probe_for_testing(context, probe);
  }
  static bool lost(HRESULT failure, HRESULT reason) {
    return WindowsD3DExportPixelProcessor::device_lost(failure, reason);
  }
};
}  // namespace hdrshot

using namespace hdrshot;
namespace {
std::unique_ptr<WindowsD3DExportPixelProcessor> gpu;
CanonicalFrameView frame(std::initializer_list<float> values) {
  CanonicalFrameView out{};
  out.size_px={static_cast<int>(values.size()),1};
  out.encoding=WindowsColor::linear_p3_encoding();
  for(auto v:values) { auto h=ExtendedP3Mapper::encode_binary16(v); out.rgba_half.insert(out.rgba_half.end(),{h,h,h,0x3c00}); }
  return out;
}
AnnotationPixelPlan plan(PixelSize size) {
  AnnotationPixelPlan p{0,size,{},{}};
  for(int y=0;y<size.height;++y) p.source_visible_spans.push_back({y,0,size.width});
  return p;
}
// Manual high-memory regression. The physical ROI starts at (3,1) in a
// wider allocation. A bad offset or stride consumes the guard value.
void large_empty_export() {
  constexpr int width=5000, height=2900, stride=width+5;
  CanonicalFrameView backing{};
  backing.size_px={stride,height+2};
  backing.encoding=WindowsColor::linear_p3_encoding();
  backing.rgba_half.assign(4ULL*stride*(height+2),0x4400);
  for (int y=1;y<=height;++y)
    std::fill_n(backing.rgba_half.begin()+4LL*(y*stride+3),4*width,std::uint16_t{0x3800});
  auto roi=FrameCropper::view(backing);
  roi.first_sample_offset=(stride+3)*4;
  roi.source_rect_px={3,1,width,height};
  roi.size_px={width,height};
  auto empty=plan(roi.size_px);
  const auto before=gpu->annotation_index_bytes();
  {
    auto png=gpu->process({&roi,&empty,{},PqDiffuseWhite::nits_203,HdrPqPrecision::bits_10});
    HDRSHOT_CHECK(png && png.value().rgb_u16.size()==3ULL*width*height);
    const int expected=ExtendedP3Mapper::quantize_unorm16(ExtendedP3Mapper::encode_extended_srgb(.5F));
    for (auto code : png.value().rgb_u16) HDRSHOT_CHECK(std::abs(int(code)-expected)<=2);
  }
  HDRSHOT_CHECK(gpu->annotation_index_bytes()==before+4);
  auto jpeg=gpu->render({&roi,&empty});
  HDRSHOT_CHECK(jpeg && jpeg.value().maximum_linear_component==.5F);
  HDRSHOT_CHECK(jpeg.value().source_visible_maximum_linear_component==.5F);
  HDRSHOT_CHECK(gpu->annotation_index_bytes()==before+8);
  std::cout<<"empty_5k png_indices_bytes=4 jpeg_indices_bytes=4 pixels="<<width*height<<'\n';
}
void empty_coverage_uses_constant_storage() {
  for (int width : {1, 17}) {
    auto source = frame({0.5F});
    source.size_px.width = width;
    source.rgba_half.resize(4*width, source.rgba_half.front());
    auto roi = FrameCropper::view(source);
    auto empty = plan(source.size_px);
    const auto before = gpu->annotation_index_bytes();
    auto png = gpu->process({&roi,&empty,{},PqDiffuseWhite::nits_203,HdrPqPrecision::bits_10});
    HDRSHOT_CHECK(png && png.value().rgb_u16.size() == 3U*width);
    auto jpeg = gpu->render({&roi,&empty});
    HDRSHOT_CHECK(jpeg && jpeg.value().maximum_linear_component == .5F);
    HDRSHOT_CHECK(gpu->annotation_index_bytes() == before + 2*sizeof(std::uint32_t));
    // A source-only plan must still cover the entire ROI without gaps.
    empty.source_visible_spans.clear();
    HDRSHOT_CHECK(!gpu->render({&roi,&empty}));
    HDRSHOT_CHECK(gpu->annotation_index_bytes() == before + 2*sizeof(std::uint32_t));
  }
  const auto empty = plan({5000,2900});
  const auto original = prepare_annotation_gpu_upload(empty);
  const auto current = prepare_windows_annotation_upload(empty);
  HDRSHOT_CHECK(original && current);
  const auto bytes = original.value().indices.size()*sizeof(std::uint32_t);
  HDRSHOT_CHECK(bytes == 58000000U && current.value().indices.size() == 1);
  std::cout << "empty_5k_reference_bytes=" << bytes
            << " placeholder_bytes=" << current.value().indices.size()*sizeof(std::uint32_t) << '\n';
}
void sdr_encoding_and_no_clli() {
  auto source=frame({0,0.003F,0.18F,0.5F,1.0F,-0.2F});
  auto roi=FrameCropper::view(source); auto coverage=plan(source.size_px);
  const auto result=gpu->process({&roi,&coverage,{},PqDiffuseWhite::nits_203,HdrPqPrecision::bits_10});
  HDRSHOT_CHECK(result.has_value());
  HDRSHOT_CHECK(!result.value().content_light);
  for(std::size_t i=0;i<6;++i) {
    const auto linear=ExtendedP3Mapper::decode_binary16(source.rgba_half[i*4]).value();
    const auto expected=ExtendedP3Mapper::quantize_unorm16(ExtendedP3Mapper::encode_extended_srgb(linear));
    HDRSHOT_CHECK_NEAR(result.value().rgb_u16[i*3],expected,2);
  }
}
void mixed_native_clean_export_uses_constants_offsets_and_source_once() {
  auto fixture = test::windows_mixed_clean_fixture();
  const auto before=gpu->annotation_index_bytes();
  const auto rendered = gpu->render({&fixture.roi, &fixture.plan});
  HDRSHOT_CHECK(rendered.has_value());
  const auto encoded = gpu->process({&fixture.roi, &fixture.plan,
      {OutputClass::hdr, EncodingIntent::hdr_pq, 16, "test"},
      PqDiffuseWhite::nits_203, HdrPqPrecision::bits_16});
  HDRSHOT_CHECK(encoded.has_value());
  HDRSHOT_CHECK(gpu->annotation_index_bytes() == before + 8ULL*fixture.roi.size_px.width*fixture.roi.size_px.height);
  for (std::size_t p = 0; p < test::WindowsMixedCleanFixture::expected.size(); ++p)
    for (std::size_t c = 0; c < 3; ++c) {
      const auto expected = test::WindowsMixedCleanFixture::expected[p][c];
      HDRSHOT_CHECK_NEAR(ExtendedP3Mapper::decode_binary16(
          rendered.value().rgba_half[p * 4 + c]).value(), expected, .001);
      const auto pq = PqReferenceWhiteMapper::map_linear_edr(
          expected, 203, HdrPqPrecision::bits_16).value().png_u16;
      HDRSHOT_CHECK_NEAR(encoded.value().rgb_u16[p * 3 + c], pq, 8);
    }
  HDRSHOT_CHECK_NEAR(*rendered.value().source_visible_maximum_linear_component, .75, 2e-6);
  HDRSHOT_CHECK_NEAR(rendered.value().maximum_linear_component, 2.75, 2e-6);
}
void hdr_pq_precision_and_clli() {
  auto source=frame({0,0.18F,0.5F,1.0F,2.0F,5.0F,64.0F});
  auto roi=FrameCropper::view(source); auto coverage=plan(source.size_px);
  const OutputPlan output{OutputClass::hdr,EncodingIntent::hdr_pq,16,"test"};
  for(auto white:{PqDiffuseWhite::nits_100,PqDiffuseWhite::nits_203}) {
    for(auto bits:{HdrPqPrecision::bits_10,HdrPqPrecision::bits_12,HdrPqPrecision::bits_16}) {
      const auto result=gpu->process({&roi,&coverage,output,white,bits});
      HDRSHOT_CHECK(result.has_value());
      for(std::size_t i=0;i<7;++i) {
        const auto linear=ExtendedP3Mapper::decode_binary16(source.rgba_half[i*4]).value();
        const auto expected=PqReferenceWhiteMapper::map_linear_edr(linear,pq_diffuse_white_nits(white),bits).value().png_u16;
        const double tolerance=bits==HdrPqPrecision::bits_10?65:(bits==HdrPqPrecision::bits_12?17:8);
        HDRSHOT_CHECK_NEAR(result.value().rgb_u16[i*3],expected,tolerance);
      }
      HDRSHOT_CHECK(result.value().content_light->pixel_count==7);
      const auto expected_max=content_light_units(64*pq_diffuse_white_nits(white));
      HDRSHOT_CHECK_NEAR(result.value().content_light->max_cll_x10000,expected_max,16);
      HDRSHOT_CHECK(result.value().luminance_clip.clipped_pixel_count==(white==PqDiffuseWhite::nits_203?1:0));
    }
  }
}
void clli_carry_and_partial_workgroup() {
  auto source=frame({30}); source.size_px={257,1}; source.rgba_half.resize(257*4,0x4f80);
  auto roi=FrameCropper::view(source); auto coverage=plan(source.size_px);
  const auto result=gpu->process({&roi,&coverage,{OutputClass::hdr,EncodingIntent::hdr_pq,16,"test"},PqDiffuseWhite::nits_203,HdrPqPrecision::bits_16});
  HDRSHOT_CHECK(result.has_value());
  HDRSHOT_CHECK(result.value().content_light->pixel_count==257);
  const auto expected=static_cast<std::uint64_t>(content_light_units(30*203))*257;
  HDRSHOT_CHECK_NEAR(static_cast<double>(result.value().content_light->luminance_sum_x10000),static_cast<double>(expected),257*16);
}
void uhdr_aa_ownership_and_invalid_source() {
  auto source=frame({0.5F,2.0F,std::numeric_limits<float>::quiet_NaN()});
  source.display_dynamic_range=DisplayDynamicRange::hdr;
  auto roi=FrameCropper::view(source);
  AnnotationPixelPlan coverage{0,{3,1},{{0,0,1}},
      {{0,1,1,ObjectId{1},0xff0000,{{{0.4F,0,0,0.5F}}}}, {0,2,1,ObjectId{2},0xffffff,{}}}};
  auto result=gpu->render({&roi,&coverage});
  HDRSHOT_CHECK(result.has_value());
  HDRSHOT_CHECK_NEAR(*result.value().source_visible_maximum_linear_component,0.5,1e-6);
  HDRSHOT_CHECK_NEAR(result.value().maximum_linear_component,1.4,1e-6);
  HDRSHOT_CHECK(jpeg_output_kind(result.value())==JpegOutputKind::display_p3_sdr);
  HDRSHOT_CHECK(result.value().sdr_rgba8.empty());
  HDRSHOT_CHECK_NEAR(ExtendedP3Mapper::decode_binary16(result.value().rgba_half[4]).value(),1.4,0.001);
  coverage.annotation_owned_spans[1].edge_samples={{{0.1F,0,0,0.5F}}};
  HDRSHOT_CHECK(!gpu->render({&roi,&coverage}));
  roi.encoding.transfer=TransferFunction::extended_srgb;
  HDRSHOT_CHECK(!gpu->render({&roi,&coverage}));
}
void frozen_sdr_jpeg_clamps_output_and_statistics() {
  for (const float excursion : {1.0040311F, 1.5F}) {
    CanonicalFrameView source{};
    source.size_px={2,1};
    source.encoding=WindowsColor::linear_p3_encoding();
    source.display_dynamic_range=DisplayDynamicRange::sdr;
    source.rgba_float.assign({1.0F,1.0F,excursion,1.0F,
                              2.0F,2.0F,2.0F,1.0F});
    const auto before=source.rgba_float;
    auto roi=FrameCropper::view(source);
    AnnotationPixelPlan coverage{0,{2,1},{{0,0,1}},
        {{0,1,1,ObjectId{1},0xff0000,{{{0.4F,0,0,0.5F}}}}}};
    const auto jpeg=gpu->render({&roi,&coverage});
    HDRSHOT_CHECK(jpeg.has_value());
    HDRSHOT_CHECK(jpeg_output_kind(jpeg.value())==JpegOutputKind::display_p3_sdr);
    HDRSHOT_CHECK(jpeg.value().sdr_rgba8.empty());
    HDRSHOT_CHECK_NEAR(jpeg.value().maximum_linear_component,1.0,0);
    HDRSHOT_CHECK_NEAR(*jpeg.value().source_visible_maximum_linear_component,1.0,0);
    for(std::size_t p=0;p<2;++p) for(std::size_t c=0;c<3;++c)
      HDRSHOT_CHECK(ExtendedP3Mapper::decode_binary16(jpeg.value().rgba_half[p*4+c]).value()<=1.0F);
    HDRSHOT_CHECK(source.rgba_float==before);
    // The PNG path independently clips the same frozen SDR source.
    const auto png=gpu->process({&roi,&coverage,{},PqDiffuseWhite::nits_203,HdrPqPrecision::bits_10});
    HDRSHOT_CHECK(png && !png.value().content_light);
    HDRSHOT_CHECK(png.value().rgb_u16[2]==65535U);
    HDRSHOT_CHECK(source.rgba_float==before);
  }
  CanonicalFrameView rounded{};
  rounded.size_px={1,1};
  rounded.encoding=WindowsColor::linear_p3_encoding();
  rounded.display_dynamic_range=DisplayDynamicRange::sdr;
  rounded.rgba_float.assign({0.9999F,0.0F,-0.2F,1.0F});
  auto roi=FrameCropper::view(rounded);
  auto ownership=plan(rounded.size_px);
  const auto quantized=gpu->render({&roi,&ownership});
  HDRSHOT_CHECK(quantized.has_value());
  const auto stored=ExtendedP3Mapper::decode_binary16(quantized.value().rgba_half[0]).value();
  HDRSHOT_CHECK_NEAR(quantized.value().maximum_linear_component,stored,0);
  HDRSHOT_CHECK_NEAR(*quantized.value().source_visible_maximum_linear_component,stored,0);
  HDRSHOT_CHECK(stored>0.0F && stored<=1.0F);
  HDRSHOT_CHECK(quantized.value().rgba_half[2]==0U);
}
void captured_hdr_jpeg_threshold() {
  auto source=frame({1.0F});
  source.display_dynamic_range=DisplayDynamicRange::hdr;
  auto coverage=plan(source.size_px);
  auto roi=FrameCropper::view(source);
  const auto white=gpu->render({&roi,&coverage});
  HDRSHOT_CHECK(white && jpeg_output_kind(white.value())==JpegOutputKind::display_p3_sdr);
  HDRSHOT_CHECK(white.value().sdr_rgba8.empty());
  source=frame({1.25F});
  source.display_dynamic_range=DisplayDynamicRange::hdr;
  roi=FrameCropper::view(source);
  const auto extended=gpu->render({&roi,&coverage});
  HDRSHOT_CHECK(extended && jpeg_output_kind(extended.value())==JpegOutputKind::ultra_hdr);
  HDRSHOT_CHECK_NEAR(*extended.value().source_visible_maximum_linear_component,1.25,0);
}
void uhdr_gpu_base_matches_portable_reference() {
  // A partial final threadgroup, K=103, repeated levels, zero-fill, partial
  // ties at the cut and several strengths of the +6 percentage-point boost.
  constexpr unsigned pixels=101U*101U;
  for (unsigned hot : {1U,8U,32U,103U,260U,pixels}) {
    CanonicalFrameView source{};
    source.size_px={101,101};
    source.encoding=WindowsColor::linear_p3_encoding();
    source.display_dynamic_range=DisplayDynamicRange::hdr;
    source.rgba_half.reserve(pixels*4U);
    for (unsigned i=0;i<pixels;++i) {
      const float v=i<hot ? (i==0 ? 4.0F : i%4==0 ? 2.0F : 1.5F) : 1.0F;
      const auto h=ExtendedP3Mapper::encode_binary16(v);
      std::array<std::uint16_t,4> pixel{0x3800,0x3000,0,0x3c00};
      pixel[i%3]=h;
      source.rgba_half.insert(source.rgba_half.end(),pixel.begin(),pixel.end());
    }
    const auto roi=FrameCropper::view(source);
    const auto ownership=plan(source.size_px);
    const auto result=gpu->render({&roi,&ownership});
    HDRSHOT_CHECK(result && jpeg_output_kind(result.value())==JpegOutputKind::ultra_hdr);
    HDRSHOT_CHECK(result.value().rgba_half==source.rgba_half);
    const auto expected=screenshot_sdr_base(source.rgba_half);
    const auto& actual=result.value().sdr_rgba8;
    HDRSHOT_CHECK(actual.size()==pixels*4U && actual.size()==expected.size());
    for (std::size_t i=0;i<actual.size();++i) {
      if (i%4==3) HDRSHOT_CHECK(actual[i]==255);
      else HDRSHOT_CHECK_NEAR(actual[i],expected[i],1);
    }
  }
}
CanonicalFrameView fp32_capture(float maximum) {
  CanonicalFrameView source{};
  source.size_px={32,32};
  source.encoding=WindowsColor::linear_p3_encoding();
  source.display_dynamic_range=DisplayDynamicRange::hdr;
  source.capture_sdr_tolerance=true;
  source.rgba_float.resize(32U*32U*4U);
  for(std::size_t p=0;p<32U*32U;++p) {
    source.rgba_float[p*4]=maximum;
    source.rgba_float[p*4+1]=maximum;
    source.rgba_float[p*4+2]=maximum;
    source.rgba_float[p*4+3]=1.0F;
  }
  return source;
}
void save_evidence(const std::string& name, const std::vector<std::uint8_t>& bytes) {
  const char* root=std::getenv("HDRSHOT_CAPTURE_EVIDENCE_DIR");
  if(!root) return;
  std::filesystem::create_directories(root);
  std::ofstream file(std::filesystem::path(root)/name,std::ios::binary);
  file.write(reinterpret_cast<const char*>(bytes.data()),static_cast<std::streamsize>(bytes.size()));
  HDRSHOT_CHECK(file.good());
}
// Decode actual PNG IDAT and filters rather than trusting the render array.
std::vector<std::uint16_t> decode_png_rgb16(const std::vector<std::uint8_t>& bytes,
    PixelSize size, bool expect_hdr) {
  auto be32=[&](std::size_t p) { return (std::uint32_t(bytes[p])<<24U)|
      (std::uint32_t(bytes[p+1])<<16U)|(std::uint32_t(bytes[p+2])<<8U)|bytes[p+3]; };
  std::vector<std::uint8_t> compressed;
  bool cicp=false, icc=false, clli=false;
  for(std::size_t p=8;p<bytes.size();) {
    const auto count=be32(p); HDRSHOT_CHECK(p+12U+count<=bytes.size());
    const std::string type(reinterpret_cast<const char*>(bytes.data()+p+4),4);
    if(type=="IDAT") compressed.insert(compressed.end(),bytes.begin()+p+8,bytes.begin()+p+8+count);
    if(type=="cICP") {
      HDRSHOT_CHECK(count==4 && bytes[p+8]==12 && bytes[p+9]==(expect_hdr?16:13) &&
          bytes[p+10]==0 && bytes[p+11]==1); cicp=true;
    }
    if(type=="iCCP") icc=true;
    if(type=="cLLI") clli=true;
    p+=12U+count;
  }
  HDRSHOT_CHECK(cicp && (expect_hdr || icc) && clli==expect_hdr);
  const auto row=static_cast<std::size_t>(size.width)*6U;
  std::vector<std::uint8_t> filtered((row+1U)*size.height), raw(row*size.height);
  uLongf count=static_cast<uLongf>(filtered.size());
  HDRSHOT_CHECK(uncompress(filtered.data(),&count,compressed.data(),static_cast<uLong>(compressed.size()))==Z_OK);
  HDRSHOT_CHECK(count==filtered.size());
  for(int y=0;y<size.height;++y) for(std::size_t x=0;x<row;++x) {
    const int a=x>=6?raw[std::size_t(y)*row+x-6]:0;
    const int b=y?raw[(std::size_t(y)-1)*row+x]:0;
    const int c=y && x>=6?raw[(std::size_t(y)-1)*row+x-6]:0;
    const int p=a+b-c, da=std::abs(p-a), db=std::abs(p-b), dc=std::abs(p-c);
    const int filter=filtered[std::size_t(y)*(row+1)];
    HDRSHOT_CHECK(filter>=0 && filter<=4);
    const int predictor=filter==0?0:filter==1?a:filter==2?b:filter==3?(a+b)/2:
        da<=db && da<=dc?a:db<=dc?b:c;
    raw[std::size_t(y)*row+x]=static_cast<std::uint8_t>(filtered[std::size_t(y)*(row+1)+x+1]+predictor);
  }
  std::vector<std::uint16_t> samples(raw.size()/2);
  for(std::size_t i=0;i<samples.size();++i) samples[i]=static_cast<std::uint16_t>((raw[2*i]<<8U)|raw[2*i+1]);
  return samples;
}
void capture_sdr_actual_files_clip_and_source_stays_immutable() {
  LibUltraHdrEncoder encoder;
  WindowsLinearP3RangeProbe range;
  for(const float maximum:{1.001F,kCaptureSdrMaximumEdr}) {
    auto source=fp32_capture(maximum), clipped=fp32_capture(1.0F);
    const auto before=source.rgba_float;
    auto roi=FrameCropper::view(source), reference=FrameCropper::view(clipped);
    const auto ownership=plan(source.size_px);
    const auto fit=range.probe(roi,ownership,{});
    HDRSHOT_CHECK(fit && fit.value().fits_sdr);
    const auto rendered=gpu->render({&roi,&ownership});
    const auto rendered_reference=gpu->render({&reference,&ownership});
    HDRSHOT_CHECK(rendered && rendered_reference && rendered.value().capture_sdr_tolerance);
    HDRSHOT_CHECK(ExtendedP3Mapper::decode_binary16(rendered.value().rgba_half[0]).value()>1.0F);
    HDRSHOT_CHECK_NEAR(*rendered.value().source_visible_maximum_linear_component,maximum,0);
    HDRSHOT_CHECK_NEAR(rendered.value().maximum_linear_component,maximum,0);
    for(const auto quality:{UltraHdrJpegQuality::maximum,UltraHdrJpegQuality::balanced,UltraHdrJpegQuality::compact}) {
      auto encoded=encoder.encode({&rendered.value(),quality});
      auto expected=encoder.encode({&rendered_reference.value(),quality});
      HDRSHOT_CHECK(encoded && expected && encoded.value().kind==JpegOutputKind::display_p3_sdr);
      HDRSHOT_CHECK(encoded.value().bytes==expected.value().bytes);
      HDRSHOT_CHECK(is_uhdr_image(encoded.value().bytes.data(),static_cast<int>(encoded.value().bytes.size()))==0);
      ultrahdr::JpegDecoderHelper decoder;
      HDRSHOT_CHECK(decoder.decompressImage(encoded.value().bytes.data(),encoded.value().bytes.size(),
          ultrahdr::DECODE_TO_RGB_CS).error_code==UHDR_CODEC_OK);
      HDRSHOT_CHECK(decoder.getXMPSize()==0 && decoder.getIsoMetadataSize()==0);
      uhdr_mem_block_t block{}; block.data=encoded.value().bytes.data(); block.data_sz=encoded.value().bytes.size();
      HDRSHOT_CHECK(std::ranges::equal(test::jpeg_icc(&block),DisplayP3IccProfile::bytes()));
      const auto image=decoder.getDecompressedImage();
      const auto* rgb=static_cast<const std::uint8_t*>(image.planes[UHDR_PLANE_PACKED]);
      const unsigned channels=image.fmt==UHDR_IMG_FMT_24bppRGB888?3U:4U;
      for(unsigned y=0;y<32;++y) for(unsigned x=0;x<32;++x) for(unsigned c=0;c<3;++c)
        HDRSHOT_CHECK(rgb[(y*image.stride[UHDR_PLANE_PACKED]+x)*channels+c]==255);
      save_evidence("sdr_"+std::to_string(std::bit_cast<std::uint32_t>(maximum))+"_q"+
          std::to_string(ultra_hdr_jpeg_quality_value(quality))+".jpg",encoded.value().bytes);
    }
    for(const auto white:{PqDiffuseWhite::nits_100,PqDiffuseWhite::nits_203}) {
      const auto pixels=gpu->process({&roi,&ownership,{},white,HdrPqPrecision::bits_16});
      const auto expected=gpu->process({&reference,&ownership,{},white,HdrPqPrecision::bits_16});
      HDRSHOT_CHECK(pixels && expected && !pixels.value().content_light);
      HDRSHOT_CHECK(pixels.value().rgb_u16==expected.value().rgb_u16);
      const auto metadata=PngColorMetadata{kDisplayP3SrgbFullRange,
          IccProfilePayload{"Display P3",DisplayP3IccProfile::bytes()}};
      const auto png=PngEncoder::encode_16bit({32,32,PngColorType::rgb,pixels.value().rgb_u16,metadata});
      const auto reference_png=PngEncoder::encode_16bit({32,32,PngColorType::rgb,expected.value().rgb_u16,metadata});
      HDRSHOT_CHECK(png && reference_png && png.value().bytes==reference_png.value().bytes);
      const auto decoded=decode_png_rgb16(png.value().bytes,source.size_px,false);
      for(const auto code:decoded) HDRSHOT_CHECK(code==65535U);
      save_evidence("sdr_"+std::to_string(std::bit_cast<std::uint32_t>(maximum))+"_w"+
          std::to_string(int(pq_diffuse_white_nits(white)))+".png",png.value().bytes);
    }
    HDRSHOT_CHECK(std::memcmp(before.data(),source.rgba_float.data(),before.size()*sizeof(float))==0);
    std::cout<<"Capture SDR clip: FP32="<<maximum<<" half>1; JPEG q100/95/85 equals preclipped bytes, decoded RGB8=255; PNG w100/203 equals preclipped bytes, decoded RGB16=65535; source bitwise unchanged\n";
  }
}
void capture_fp32_neighbors_and_hdr_near_white_preserved() {
  LibUltraHdrEncoder encoder;
  for(const float maximum:{kCaptureSdrMaximumEdr,std::bit_cast<float>(kCaptureSdrMaximumEdrBits+1U)}) {
    auto source=fp32_capture(1.001F);
    source.rgba_float[0]=maximum;
    source.rgba_float[1]=0.1F; source.rgba_float[2]=-0.2F;
    const auto before=source.rgba_float;
    auto roi=FrameCropper::view(source); const auto ownership=plan(source.size_px);
    const auto rendered=gpu->render({&roi,&ownership});
    HDRSHOT_CHECK(rendered.has_value());
    HDRSHOT_CHECK_NEAR(*rendered.value().source_visible_maximum_linear_component,maximum,0);
    const auto expected=source_requires_hdr(maximum,true)?JpegOutputKind::ultra_hdr:JpegOutputKind::display_p3_sdr;
    HDRSHOT_CHECK(jpeg_output_kind(rendered.value())==expected);
    HDRSHOT_CHECK(rendered.value().sdr_rgba8.empty()==(expected==JpegOutputKind::display_p3_sdr));
    HDRSHOT_CHECK(rendered.value().rgba_half[4]==ExtendedP3Mapper::encode_binary16(1.001F));
    auto encoded=encoder.encode({&rendered.value(),UltraHdrJpegQuality::maximum});
    HDRSHOT_CHECK(encoded && encoded.value().kind==expected);
    HDRSHOT_CHECK(std::memcmp(before.data(),source.rgba_float.data(),before.size()*sizeof(float))==0);
    std::cout<<"Capture neighbor bits="<<std::bit_cast<std::uint32_t>(maximum)<<" half="<<rendered.value().rgba_half[0]<<" kind="<<int(expected)<<'\n';
  }
  auto source=fp32_capture(1.001F); source.rgba_float[0]=4.0F;
  const auto before=source.rgba_float;
  auto roi=FrameCropper::view(source); const auto ownership=plan(source.size_px);
  const auto rendered=gpu->render({&roi,&ownership});
  HDRSHOT_CHECK(rendered && jpeg_output_kind(rendered.value())==JpegOutputKind::ultra_hdr);
  HDRSHOT_CHECK_NEAR(rendered.value().maximum_linear_component,4.0,0);
  for(std::size_t p=1;p<32U*32U;++p) for(std::size_t c=0;c<3;++c)
    HDRSHOT_CHECK(rendered.value().rgba_half[p*4+c]==ExtendedP3Mapper::encode_binary16(1.001F));
  auto encoded=encoder.encode({&rendered.value(),UltraHdrJpegQuality::maximum});
  HDRSHOT_CHECK(encoded && encoded.value().kind==JpegOutputKind::ultra_hdr);
  std::unique_ptr<uhdr_codec_private_t,decltype(&uhdr_release_decoder)> decoder{uhdr_create_decoder(),&uhdr_release_decoder};
  uhdr_compressed_image_t input{}; input.data=encoded.value().bytes.data(); input.data_sz=input.capacity=encoded.value().bytes.size();
  HDRSHOT_CHECK(uhdr_dec_set_image(decoder.get(),&input).error_code==UHDR_CODEC_OK);
  HDRSHOT_CHECK(uhdr_dec_probe(decoder.get()).error_code==UHDR_CODEC_OK);
  test::check_dual_metadata(decoder.get()); test::check_p3_base_and_alternate(decoder.get());
  HDRSHOT_CHECK_NEAR(uhdr_dec_get_gainmap_metadata(decoder.get())->hdr_capacity_max,4.0,1e-5);
  save_evidence("hdr_single_pixel_and_near_white.jpg",encoded.value().bytes);
  for(const auto white:{PqDiffuseWhite::nits_100,PqDiffuseWhite::nits_203}) {
    auto clipped=fp32_capture(1.0F); clipped.rgba_float[0]=4.0F;
    auto clipped_roi=FrameCropper::view(clipped);
    const auto clipped_pixels=gpu->process({&clipped_roi,&ownership,
        {OutputClass::hdr,EncodingIntent::hdr_pq,16,"test"},white,HdrPqPrecision::bits_16});
    HDRSHOT_CHECK(clipped_pixels.has_value());
    const auto png_pixels=gpu->process({&roi,&ownership,
        {OutputClass::hdr,EncodingIntent::hdr_pq,16,"test"},white,HdrPqPrecision::bits_16});
    HDRSHOT_CHECK(png_pixels && png_pixels.value().content_light.has_value());
    const auto levels=finalize_content_light(*png_pixels.value().content_light);
    HDRSHOT_CHECK(levels.has_value());
    const auto png=PngEncoder::encode_16bit({32,32,PngColorType::rgb,png_pixels.value().rgb_u16,
        PngColorMetadata{kDisplayP3PqFullRange,std::nullopt,levels}});
    HDRSHOT_CHECK(png.has_value());
    const auto decoded=decode_png_rgb16(png.value().bytes,source.size_px,true);
    const auto near_white=PqReferenceWhiteMapper::map_linear_edr(1.001F,pq_diffuse_white_nits(white),HdrPqPrecision::bits_16).value().png_u16;
    const auto clipped_white=PqReferenceWhiteMapper::map_linear_edr(1.0F,pq_diffuse_white_nits(white),HdrPqPrecision::bits_16).value().png_u16;
    HDRSHOT_CHECK(near_white>clipped_white);
    // GPU PQ's established approximation tolerance is eight UNORM16 codes.
    for(std::size_t i=3;i<decoded.size();++i) HDRSHOT_CHECK_NEAR(decoded[i],near_white,8);
    HDRSHOT_CHECK(decoded[3]>clipped_pixels.value().rgb_u16[3]);
    HDRSHOT_CHECK(decoded[0]>decoded[3]);
    save_evidence("hdr_single_pixel_and_near_white_w"+std::to_string(int(pq_diffuse_white_nits(white)))+".png",png.value().bytes);
  }
  HDRSHOT_CHECK(std::memcmp(before.data(),source.rgba_float.data(),before.size()*sizeof(float))==0);
}

// Keep each COM object alive so a reused address cannot look like the same device.
// The original device stays faulty for every attempt made against it.
struct DeviceFault {
  using Device = Microsoft::WRL::ComPtr<ID3D11Device>;
  WindowsD3DExportPixelProcessor& processor;
  std::mutex mutex;
  std::vector<Device> reads, creations;
  HRESULT original{DXGI_ERROR_DEVICE_REMOVED}, second{S_OK}, creation{S_OK};

  explicit DeviceFault(WindowsD3DExportPixelProcessor& owner) : processor(owner) {
    WindowsD3DExportTestAccess::install(owner, this, probe);
  }
  ~DeviceFault() { WindowsD3DExportTestAccess::install(processor, nullptr, nullptr); }
  static std::int32_t probe(void* context, ID3D11Device* device, bool creating) {
    auto& self = *static_cast<DeviceFault*>(context);
    const std::scoped_lock lock(self.mutex);
    if (creating) {
      self.creations.emplace_back(device);
      return self.creation;
    }
    self.reads.emplace_back(device);
    if (device == self.reads.front().Get()) return self.original;
    return device == self.reads[1].Get() ? self.second : S_OK;
  }
  void check_replacement(std::size_t attempts) const {
    HDRSHOT_CHECK(creations.size() == 1 && reads.size() == attempts);
    HDRSHOT_CHECK(reads.front() && creations.front() && reads.front().Get() != creations.front().Get());
    for (std::size_t i = 1; i < attempts; ++i)
      HDRSHOT_CHECK(reads[i].Get() == creations.front().Get());
  }
};

// Count publications independently of encoder chunking. Never use a system destination.
struct Destination final : ClipboardPort, FileStorePort, ClockPort {
  int copies{}, opens{}, commits{}, aborts{};
  std::vector<std::uint8_t> bytes;
  LocalDateTime now_local() const override { return {2026, 12, 12, 12, 0, 0, 480}; }
  Result<ClipboardReceipt, Error> write(const ClipboardWriteRequest& request) override {
    ++copies;
    bytes.assign(request.bytes.begin(), request.bytes.end());
    return Result<ClipboardReceipt, Error>::success({bytes.size(), request.mime_types});
  }
  Result<FileReceipt, Error> write(const WriteFileRequest&) override {
    test::fail("unexpected non-atomic file write");
  }
  struct Sink final : AtomicFileSink {
    Destination& owner;
    std::string path;
    Sink(Destination& destination, std::string name) : owner(destination), path(std::move(name)) {}
    Result<std::size_t, Error> write(std::span<const std::uint8_t> data) override {
      owner.bytes.insert(owner.bytes.end(), data.begin(), data.end());
      return Result<std::size_t, Error>::success(data.size());
    }
    Result<FileReceipt, Error> commit() override {
      ++owner.commits;
      return Result<FileReceipt, Error>::success({path, owner.bytes.size()});
    }
    void abort() noexcept override { ++owner.aborts; }
  };
  Result<std::unique_ptr<AtomicFileSink>, Error> open_atomic(const OpenAtomicFileRequest& request) override {
    ++opens;
    return Result<std::unique_ptr<AtomicFileSink>, Error>::success(
        std::make_unique<Sink>(*this, request.exact_path));
  }
  Result<ExportReceipt, Error> run(const ExportSnapshot& snapshot, bool copy) {
    LibUltraHdrEncoder encoder;
    WindowsLinearP3RangeProbe range;
    auto result = copy
        ? ExportWorkflow::copy(snapshot, *this, nullptr, gpu.get(), gpu.get(), &encoder, &range)
        : ExportWorkflow::save_default(snapshot, *this, *this, nullptr, gpu.get(), gpu.get(), &encoder, &range);
    HDRSHOT_CHECK(opens == (copy ? 0 : 1));
    HDRSHOT_CHECK(copies == (copy && result ? 1 : 0));
    HDRSHOT_CHECK(commits == (!copy && result ? 1 : 0));
    HDRSHOT_CHECK(aborts == (!copy && !result ? 1 : 0));
    HDRSHOT_CHECK(bytes.empty() == !result);
    return result;
  }
};

ExportSnapshot recovery_snapshot(SaveFormat format, DisplayDynamicRange range) {
  constexpr LogicalRect bounds{0, 0, 32, 32};
  auto image = fp32_capture(range == DisplayDynamicRange::hdr ? 4.0F : .75F);
  for (std::size_t p = 0; p < 32U * 32U; ++p)
    image.rgba_float[4 * p + 1] = static_cast<float>(p % 32) / 32.0F;
  CanonicalFrameSegment segment{DisplayId{1}, bounds, 1.0, image.size_px,
      PixelFormat::rgba32_float, image.encoding, range, {}, std::move(image.rgba_float)};
  auto desktop = std::make_shared<const FrozenDesktop>(FrozenDesktop{FrameId{1}, 2, bounds, {segment}});
  return {SessionId{8}, OperationId{9}, desktop, SelectionSnapshot{3, PixelRect{0, 0, 32, 32}},
      AnnotationDocument::empty().snapshot(), nullptr, "/Pictures/SeriousShot", DisplayId{1}, format};
}

void export_recovers_and_publishes_once() {
  for (auto format : {SaveFormat::ultra_hdr_jpeg, SaveFormat::png_display_p3_dual_range})
    for (auto range : {DisplayDynamicRange::hdr, DisplayDynamicRange::sdr}) {
      const auto input = recovery_snapshot(format, range);
      Destination healthy;
      const auto reference = healthy.run(input, true);
      HDRSHOT_CHECK(reference.has_value());
      HDRSHOT_CHECK(reference.value().output_encoding.transfer ==
          (range == DisplayDynamicRange::hdr ? TransferFunction::pq : TransferFunction::srgb));
      for (bool copy : {true, false}) {
        const auto before = gpu->annotation_index_bytes();
        DeviceFault fault(*gpu);
        Destination recovered, next;
        HDRSHOT_CHECK(recovered.run(input, copy).has_value());
        fault.check_replacement(2);
        HDRSHOT_CHECK(recovered.bytes == healthy.bytes);
        HDRSHOT_CHECK(next.run(input, copy).has_value());
        fault.check_replacement(3);
        HDRSHOT_CHECK(next.bytes == healthy.bytes);
        HDRSHOT_CHECK(gpu->annotation_index_bytes() == before + 3 * sizeof(std::uint32_t));
      }
    }
}

void check_d3d_error(const Error& error, std::string_view stage, HRESULT hr) {
  HDRSHOT_CHECK(error.module == "WindowsD3DExport");
  HDRSHOT_CHECK(error.safe_context.at("reason") == stage);
  HDRSHOT_CHECK(error.safe_context.at("hresult") == std::to_string(static_cast<std::uint32_t>(hr)));
}

void failed_recovery_does_not_publish_and_next_request_recovers() {
  for (bool fail_creation : {false, true})
    for (bool copy : {true, false}) {
      const auto input = recovery_snapshot(copy ? SaveFormat::ultra_hdr_jpeg : SaveFormat::png_display_p3_dual_range,
                                           DisplayDynamicRange::hdr);
      DeviceFault fault(*gpu);
      if (fail_creation) fault.creation = E_OUTOFMEMORY;
      else fault.second = DXGI_ERROR_DEVICE_RESET;
      Destination failed, next;
      const auto result = failed.run(input, copy);
      HDRSHOT_CHECK(!result);
      check_d3d_error(result.error(), fail_creation ? "recreate_device_or_shader" : "compute_or_readback",
                      fail_creation ? fault.creation : fault.second);
      fault.check_replacement(fail_creation ? 1 : 2);
      fault.creation = S_OK;
      HDRSHOT_CHECK(next.run(input, copy).has_value());
      HDRSHOT_CHECK(fault.creations.size() == 2 && fault.reads.size() == (fail_creation ? 2U : 3U));
      HDRSHOT_CHECK(fault.reads.back().Get() == fault.creations.back().Get());
      HDRSHOT_CHECK(fault.creations.front().Get() != fault.creations.back().Get());
    }
}

void ordinary_failure_and_invalid_request_do_not_rebuild() {
  for (auto code : {DXGI_ERROR_DEVICE_REMOVED, DXGI_ERROR_DEVICE_HUNG,
                    DXGI_ERROR_DEVICE_RESET, DXGI_ERROR_DRIVER_INTERNAL_ERROR})
    HDRSHOT_CHECK(WindowsD3DExportTestAccess::lost(code, S_OK));
  HDRSHOT_CHECK(WindowsD3DExportTestAccess::lost(E_FAIL, DXGI_ERROR_DEVICE_RESET));
  HDRSHOT_CHECK(!WindowsD3DExportTestAccess::lost(E_INVALIDARG, S_OK));
  HDRSHOT_CHECK(WindowsD3DExportTestAccess::lost(E_OUTOFMEMORY, DXGI_ERROR_DEVICE_REMOVED));
  HDRSHOT_CHECK(!WindowsD3DExportTestAccess::lost(E_OUTOFMEMORY, S_OK));

  DeviceFault fault(*gpu);
  fault.original = E_INVALIDARG;
  const auto source = frame({.5F});
  const auto roi = FrameCropper::view(source);
  auto coverage = plan(source.size_px);
  coverage.source_visible_spans.clear();
  HDRSHOT_CHECK(!gpu->process({&roi, &coverage}));
  HDRSHOT_CHECK(!gpu->render({}));
  HDRSHOT_CHECK(fault.reads.empty() && fault.creations.empty());
  coverage = plan(source.size_px);
  const auto result = gpu->render({&roi, &coverage});
  HDRSHOT_CHECK(!result);
  check_d3d_error(result.error(), "compute_or_readback", E_INVALIDARG);
  HDRSHOT_CHECK(fault.reads.size() == 1 && fault.creations.empty());
  fault.original = E_OUTOFMEMORY;
  const auto exhausted = gpu->process({&roi, &coverage});
  HDRSHOT_CHECK(!exhausted);
  check_d3d_error(exhausted.error(), "allocation_failed", E_OUTOFMEMORY);
  HDRSHOT_CHECK(fault.creations.empty() && fault.reads.size() == 2);
  fault.original = S_OK;
  HDRSHOT_CHECK(gpu->process({&roi, &coverage}).has_value());
  HDRSHOT_CHECK(fault.creations.empty() && fault.reads.size() == 3);
  HDRSHOT_CHECK(fault.reads.front().Get() == fault.reads.back().Get());
}

void concurrent_exports_share_replacement_and_preserve_annotations() {
  const auto fixture = test::windows_mixed_clean_fixture();
  const ExportPixelProcessRequest png{&fixture.roi, &fixture.plan,
      {OutputClass::hdr, EncodingIntent::hdr_pq, 16, "test"},
      PqDiffuseWhite::nits_100, HdrPqPrecision::bits_12};
  const UltraHdrInputRenderRequest jpeg{&fixture.roi, &fixture.plan};
  const auto expected_png = gpu->process(png);
  const auto expected_jpeg = gpu->render(jpeg);
  HDRSHOT_CHECK(expected_png && expected_png.value().content_light && expected_jpeg);
  DeviceFault fault(*gpu);
  fault.original = DXGI_ERROR_DEVICE_HUNG;
  std::latch ready(2);
  auto worker = std::async(std::launch::async, [&] {
    ready.arrive_and_wait();
    return gpu->process(png);
  });
  ready.arrive_and_wait();
  const auto rendered = gpu->render(jpeg);
  const auto encoded = worker.get();
  HDRSHOT_CHECK(rendered && encoded);
  fault.check_replacement(3);
  HDRSHOT_CHECK(encoded.value().rgb_u16 == expected_png.value().rgb_u16);
  HDRSHOT_CHECK(encoded.value().content_light == expected_png.value().content_light);
  HDRSHOT_CHECK(encoded.value().luminance_clip == expected_png.value().luminance_clip);
  HDRSHOT_CHECK(rendered.value().rgba_half == expected_jpeg.value().rgba_half);
  HDRSHOT_CHECK(rendered.value().maximum_linear_component == expected_jpeg.value().maximum_linear_component);
  HDRSHOT_CHECK(rendered.value().source_visible_maximum_linear_component ==
                expected_jpeg.value().source_visible_maximum_linear_component);
}
}
int main(int argc, char **argv) {
  auto result=WindowsD3DExportPixelProcessor::create();
  if(!result) {
    for(auto& [k,v]:result.error().safe_context) std::cerr<<k<<'='<<v<<' ';
    std::cerr<<'\n'; return 1;
  }
  gpu=std::move(result.value());
  if (argc==2 && std::string_view(argv[1])=="--empty-5k")
    return test::run({{"5K empty export at odd offset",large_empty_export}});
  return hdrshot::test::run({
      {"device removal recovers PNG/JPEG copy and save once",export_recovers_and_publishes_once},
      {"failed recovery aborts output and permits next request",failed_recovery_does_not_publish_and_next_request_recovers},
      {"ordinary errors and invalid input do not rebuild",ordinary_failure_and_invalid_request_do_not_rebuild},
      {"concurrent requests share a replacement and preserve annotated pixels",concurrent_exports_share_replacement_and_preserve_annotations},
      {"constant storage for empty coverage",empty_coverage_uses_constant_storage},
      {"SDR transfer and no cLLI",sdr_encoding_and_no_clli},
      {"mixed native clean export constant offset and single composition",mixed_native_clean_export_uses_constants_offsets_and_source_once},
      {"HDR precision and clipping",hdr_pq_precision_and_clli},
      {"cLLI 64-bit carry and partial group",clli_carry_and_partial_workgroup},
      {"UHDR AA coverage and nonfinite rejection",uhdr_aa_ownership_and_invalid_source},
      {"frozen SDR JPEG range and PNG consistency",frozen_sdr_jpeg_clamps_output_and_statistics},
      {"captured HDR JPEG threshold",captured_hdr_jpeg_threshold},
      {"UHDR D3D base against portable tone map",uhdr_gpu_base_matches_portable_reference},
      {"capture SDR actual PNG JPEG clipping",capture_sdr_actual_files_clip_and_source_stays_immutable},
      {"capture FP32 neighbors and HDR near-white",capture_fp32_neighbors_and_hdr_near_white_preserved}});
}
