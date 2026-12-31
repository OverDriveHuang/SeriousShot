// Included by macos_cast_tests.mm in its private namespace. No display involved.
namespace video_white {

constexpr int width = 16, height = 16;
using RGB = std::array<double, 3>;

double encode(double linear) {
  const auto a = std::abs(linear);
  return std::copysign(a <= .0031308 ? 12.92*a : 1.055*std::pow(a, 1./2.4)-.055, linear);
}

CastSurface frame() {
  CVPixelBufferRef pixel{};
  NSDictionary* attributes = @{(__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey: @{},
                               (__bridge NSString*)kCVPixelBufferMetalCompatibilityKey: @YES};
  HDRSHOT_CHECK(!CVPixelBufferCreate(nullptr, width, height, kCVPixelFormatType_64RGBAHalf,
                                     (__bridge CFDictionaryRef)attributes, &pixel));
  CastSurface result(pixel, CVPixelBufferRelease);
  HDRSHOT_CHECK(!CVPixelBufferLockBaseAddress(pixel, 0));
  constexpr double grey[] = {0, .18, 1, 2, 4, .997, 1.006, 110};
  constexpr RGB colors[] = {{2, 1, .5}, {-.1, 1, .1}, {.7, -.02, 2}, {.15, .003, -.02},
                            {0, 0, 4}, {3, 0, 0}, {.0032, .003, .001}, {.6, .2, .4}};
  for (int y = 0; y < height; ++y) {
    auto* row = reinterpret_cast<__fp16*>(static_cast<uint8_t*>(CVPixelBufferGetBaseAddress(pixel))
                                          + y * CVPixelBufferGetBytesPerRow(pixel));
    for (int x = 0; x < width; ++x) {
      const double g = grey[x/2];
      const auto rgb = y < 2 ? RGB{g,g,g} : colors[(x + 3*y) % 8];
      for (int c = 0; c < 3; ++c) row[4*x+c] = encode(rgb[c]);
      row[4*x+3] = x % 2;  // Alpha must not affect the image.
    }
  }
  HDRSHOT_CHECK(!CVPixelBufferUnlockBaseAddress(pixel, 0));
  return result;
}

// Independent double-precision route via D65 XYZ, starting with the actual
// half-float samples, before any quantization or 2x2 chroma subsampling.
RGB reference(const __fp16* pixel, double white) {
  const auto linear = [](double v) {
    const auto a = std::abs(v);
    return std::copysign(a <= .04045 ? a/12.92 : std::pow((a+.055)/1.055, 2.4), v);
  };
  const double r = linear(pixel[0]), g = linear(pixel[1]), b = linear(pixel[2]);
  const double X = .4865709486*r + .2656676932*g + .1982172852*b;
  const double Y = .2289745641*r + .6917385218*g + .0792869141*b;
  const double Z = .0451133819*g + 1.043944369*b;
  const auto pq = [white](double edr) {
    const auto p = std::pow(std::clamp(edr*white/10000., 0., 1.), 2610./16384.);
    return std::pow((.8359375 + 18.8515625*p) / (1. + 18.6875*p), 78.84375);
  };
  const double R = pq(1.716651188*X - .355670784*Y - .253366281*Z);
  const double G = pq(-.666684352*X + 1.616481237*Y + .015768546*Z);
  const double B = pq(.017639857*X - .042770613*Y + .942103121*Z);
  const double luma = .2627*R + .6780*G + .0593*B;
  return {64+876*luma, 512+448*(B-luma)/.9407, 512+448*(R-luma)/.7373};
}

void check_surface(CVPixelBufferRef input, CVPixelBufferRef output, int white, int step) {
  HDRSHOT_CHECK(output && CVPixelBufferGetPlaneCount(output) == 2);
  HDRSHOT_CHECK(CVPixelBufferGetPixelFormatType(output) == (step == 2
      ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_444YpCbCr10BiPlanarVideoRange));
  const auto expect = [output](CFStringRef key, CFStringRef expected) {
    CVAttachmentMode mode{};
    auto value = CVBufferCopyAttachment(output, key, &mode);
    const bool ok = value && mode == kCVAttachmentMode_ShouldPropagate && CFEqual(value, expected);
    if (value) CFRelease(value);
    HDRSHOT_CHECK(ok);
  };
  expect(kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_2020);
  expect(kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ);
  expect(kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_2020);
  if (step == 2) {
    expect(kCVImageBufferChromaLocationTopFieldKey, kCVImageBufferChromaLocation_Center);
    expect(kCVImageBufferChromaLocationBottomFieldKey, kCVImageBufferChromaLocation_Center);
  }
  HDRSHOT_CHECK(!CVPixelBufferLockBaseAddress(input, kCVPixelBufferLock_ReadOnly));
  HDRSHOT_CHECK(!CVPixelBufferLockBaseAddress(output, kCVPixelBufferLock_ReadOnly));
  const auto sample = [output](int plane, int x, int y) {
    auto* bytes = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(output, plane));
    const int word = reinterpret_cast<const uint16_t*>(bytes+y*CVPixelBufferGetBytesPerRowOfPlane(output, plane))[x];
    HDRSHOT_CHECK(!(word & 63));
    return word >> 6;
  };
  std::cout << "R=" << white << " step=" << step << " Y10(0/.18/1/2/4)=";
  for (int x = 0; x <= 8; x += 2) std::cout << sample(0,x,0) << ' ';
  std::cout << '\n';
  HDRSHOT_CHECK(sample(0,4,0) == (white == 100 ? 509 : 573));
  for (int y = 0; y < height; y += step) for (int x = 0; x < width; x += step) {
    double cb{}, cr{};
    for (int dy = 0; dy < step; ++dy) for (int dx = 0; dx < step; ++dx) {
      const auto* bytes = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(input));
      const auto* row = reinterpret_cast<const __fp16*>(bytes+(y+dy)*CVPixelBufferGetBytesPerRow(input));
      const auto codes = reference(row + 4*(x+dx), white);
      HDRSHOT_CHECK_NEAR(sample(0,x+dx,y+dy), std::round(codes[0]), 1.);
      cb += codes[1];
      cr += codes[2];
    }
    HDRSHOT_CHECK_NEAR(sample(1,2*x/step,y/step), std::round(cb/(step*step)), y < 2 ? 0. : 1.);
    HDRSHOT_CHECK_NEAR(sample(1,2*x/step+1,y/step), std::round(cr/(step*step)), y < 2 ? 0. : 1.);
  }
  HDRSHOT_CHECK(!CVPixelBufferUnlockBaseAddress(output, kCVPixelBufferLock_ReadOnly));
  HDRSHOT_CHECK(!CVPixelBufferUnlockBaseAddress(input, kCVPixelBufferLock_ReadOnly));
}

void convert() {
  auto input = frame();
  CVBufferSetAttachment(input.get(), kCVImageBufferColorPrimariesKey,
                        kCVImageBufferColorPrimaries_P3_D65, kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(input.get(), kCVImageBufferTransferFunctionKey,
                        kCVImageBufferTransferFunction_sRGB, kCVAttachmentMode_ShouldPropagate);
  for (auto white : {PqDiffuseWhite::nits_100, PqDiffuseWhite::nits_203}) {
    for (int trial = 0; trial < 3; ++trial) {
      ResolvedRecording mode{};
      mode.selection.local_pixels = {0,0,width,height};
      mode.format.hdr_reference_white = white;
      if (!trial) {
        mode.target = RecordingTarget::cast;
        mode.cast_settings.emplace().hdr_reference_white = white;
        mode.format = cast_format(RecordingRange::hdr, *mode.cast_settings);
      } else if (trial == 2) {
        mode.format.chroma_preference = RecordingChromaPreference::prefer_444;
        mode.chroma = RecordingChroma::yuv444;
      }
      const auto rect = CGRectMake(31,42,width,height);
      auto* config = capture_configuration(mode, rect);
      HDRSHOT_CHECK(config.pixelFormat == kCVPixelFormatType_64RGBAHalf && config.shouldBeOpaque &&
                    CFEqual(config.colorSpaceName, kCGColorSpaceExtendedDisplayP3) &&
                    config.captureDynamicRange == SCCaptureDynamicRangeHDRCanonicalDisplay &&
                    !config.capturesAudio && config.showsCursor && CGRectEqualToRect(config.sourceRect, rect));
      MetalConverter converter;
      HDRSHOT_CHECK(converter.open(mode, nullptr));
      mode.format.hdr_reference_white = white == PqDiffuseWhite::nits_203
          ? PqDiffuseWhite::nits_100 : PqDiffuseWhite::nits_203;
      CastSurface output(converter.convert(input.get()), CVPixelBufferRelease);
      check_surface(input.get(), output.get(), int(white), trial == 2 ? 1 : 2);
      HDRSHOT_CHECK(!converter.convert(output.get()));  // No PQ pass-through on fresh inputs.
    }
  }
}

void attachments() {
  ResolvedRecording mode{};
  mode.selection.local_pixels = {0,0,width,height};
  MetalConverter converter;
  HDRSHOT_CHECK(converter.open(mode, nullptr));
  auto input = frame();
  const auto set = [&](CFStringRef key, CFTypeRef value) {
    CVBufferSetAttachment(input.get(), key, value, kCVAttachmentMode_ShouldNotPropagate);
  };
  const auto accepted = [&] {
    CastSurface out(converter.convert(input.get()), CVPixelBufferRelease);
    return bool(out);
  };
  HDRSHOT_CHECK(!converter.convert(nullptr) && !accepted());
  set(kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_P3_D65);
  HDRSHOT_CHECK(!accepted());
  set(kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_sRGB);
  HDRSHOT_CHECK(accepted());
  set(kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2);
  HDRSHOT_CHECK(!accepted());
  for (auto name : {kCGColorSpaceDisplayP3, kCGColorSpaceExtendedDisplayP3,
                    kCGColorSpaceExtendedLinearDisplayP3, kCGColorSpaceSRGB}) {
    CVBufferRemoveAllAttachments(input.get());
    const bool p3 = CFEqual(name, kCGColorSpaceDisplayP3) || CFEqual(name, kCGColorSpaceExtendedDisplayP3);
    auto space = CGColorSpaceCreateWithName(name);
    HDRSHOT_CHECK(space);
    set(kCVImageBufferCGColorSpaceKey, space);
    auto profile = CGColorSpaceCopyICCData(space);
    CGColorSpaceRelease(space);
    HDRSHOT_CHECK(accepted() == p3);
    if (!profile) {
      HDRSHOT_CHECK(!CFEqual(name, kCGColorSpaceDisplayP3));
      continue;
    }
    CVBufferRemoveAllAttachments(input.get());
    set(kCVImageBufferICCProfileKey, profile);
    if (p3) std::cout << "Display P3 ICC-only bytes=" << CFDataGetLength(profile) << '\n';
    CFRelease(profile);
    HDRSHOT_CHECK(accepted() == p3);
    if (p3) {
      set(kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_Linear);
      HDRSHOT_CHECK(!accepted());
      set(kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_sRGB);
      set(kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2);
    } else {
      set(kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_P3_D65);
      set(kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_sRGB);
    }
    HDRSHOT_CHECK(!accepted());
  }
  CVBufferRemoveAllAttachments(input.get());
  set(kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_sRGB);
  HDRSHOT_CHECK(!accepted());
  set(kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_P3_D65);
  set(kCVImageBufferICCProfileKey, CFSTR("Display P3"));
  HDRSHOT_CHECK(!accepted());
  mode.selection.local_pixels.width += 2;
  MetalConverter wrong_size;
  HDRSHOT_CHECK(wrong_size.open(mode, nullptr));
  CVBufferRemoveAttachment(input.get(), kCVImageBufferICCProfileKey);
  HDRSHOT_CHECK(accepted() && !wrong_size.convert(input.get()));
  RecordingQuery query{};
  query.format.hdr_reference_white = static_cast<PqDiffuseWhite>(150);
  auto invalid = resolve_mode(query);
  HDRSHOT_CHECK(!invalid && invalid.error().code == ErrorCode::invalid_input);
  query.target = RecordingTarget::cast;
  query.cast_settings.emplace();
  query.format.hdr_reference_white = PqDiffuseWhite::nits_100;
  invalid = resolve_mode(query);
  HDRSHOT_CHECK(!invalid && invalid.error().code == ErrorCode::invalid_input);
}

void sdr() {
  auto input = frame();
  ResolvedRecording mode{};
  mode.selection.local_pixels = {0,0,width,height};
  mode.format.range = RecordingRange::sdr;
  for (auto gamut : {RecordingSdrGamut::bt709, RecordingSdrGamut::display_p3}) {
    mode.format.sdr_gamut = gamut;
    auto* config = capture_configuration(mode, CGRectMake(0,0,width,height));
    HDRSHOT_CHECK(CFEqual(config.colorSpaceName, gamut == RecordingSdrGamut::bt709
                          ? kCGColorSpaceExtendedLinearSRGB : kCGColorSpaceLinearDisplayP3));
    std::vector<uint8_t> first;
    for (auto white : {PqDiffuseWhite::nits_203, PqDiffuseWhite::nits_100}) {
      mode.format.hdr_reference_white = white;
      MetalConverter converter;
      HDRSHOT_CHECK(converter.open(mode, nullptr));
      CastSurface output(converter.convert(input.get()), CVPixelBufferRelease);
      auto pixel = output.get();
      HDRSHOT_CHECK(pixel && CVPixelBufferGetPixelFormatType(pixel) == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
      HDRSHOT_CHECK(!CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly));
      std::vector<uint8_t> codes;
      for (int plane : {0,1}) {
        auto* data = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel, plane));
        for (int y = 0; y < (height >> plane); ++y) {
          codes.insert(codes.end(), data, data+width);
          data += CVPixelBufferGetBytesPerRowOfPlane(pixel, plane);
        }
      }
      HDRSHOT_CHECK(!CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly));
      HDRSHOT_CHECK(codes[0] == 16 && codes[4] == 235 && codes[6] == 235);
      if (first.empty()) first = codes;
      else HDRSHOT_CHECK(codes == first);
    }
  }
}

}  // namespace video_white
