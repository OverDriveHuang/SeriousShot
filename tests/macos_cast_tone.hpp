// Included by macos_cast_tests.mm in its private namespace.
namespace cast_tone {

using RGB = std::array<double, 3>;
using Code = std::array<int, 3>;

// Reconstruct the eight knots from the E21 quadratic Bezier in double
// precision. The reference never reads or parses the production shader.
double gain(double x) {
  if (x <= 1.) return .5;
  if (x >= 1000. / 203.) return 1. / x;
  struct Knot { double x, log_gain, slope; };
  const auto knot = [](int index) {
    const double t = index / 7., u = 1. - t;
    const double input = u*u + 2*u*t*1.65 + t*t*1000./203.;
    const double output = .5*u*u + 2*u*t*.825 + t*t;
    const double slope = (.325*u + .175*t) / (.65*u + (1000./203. - 1.65)*t);
    return Knot{input, std::log2(output/input), (slope/output - 1./input) / std::log(2.)};
  };
  auto a = knot(0);
  for (int i = 1; i <= 7; ++i) {
    const auto b = knot(i);
    if (x <= b.x) {
      const double h = b.x - a.x, t = (x-a.x)/h, u = 1.-t;
      return std::exp2((1.+2.*t)*u*u*a.log_gain + t*u*u*h*a.slope +
                       (1.+2.*u)*t*t*b.log_gain - t*t*u*h*b.slope);
    }
    a = b;
  }
  test::fail("RWTMO reference outside curve");
}

RGB reference(Code code, bool edr, bool mapping) {
  const double y = (code[0] - 64.) / 876.;
  const double r = y + 2.*(1.-.2627)*(code[2]-512.)/896.;
  const double b = y + 2.*(1.-.0593)*(code[1]-512.)/896.;
  const double g = (y-.2627*r-.0593*b)/.6780;
  const auto decode = [](double value) {
    const double p = std::pow(std::clamp(value, 0., 1.), 32./2523.);
    return 10000./203. * std::pow(std::max(0., p-3424./4096.) /
                                   (2413./128.-2392./128.*p), 16384./2610.);
  };
  const double R = decode(r), G = decode(g), B = decode(b);
  const double scale = mapping && !edr ? gain(std::max({R,G,B})) : 1.;
  RGB p3{1.34357825*R - .28217967*G - .06139858*B,
         -.06529745*R + 1.07578792*G - .01049046*B,
         .00282179*R - .01959849*G + 1.01677671*B};
  if (!edr) for (auto& channel : p3) channel = std::clamp(channel*scale, 0., 1.);
  return p3;
}

void offscreen() {
  // One legal PQ ramp, then eight constant patches sampled far from seams.
  // Include all three maxRGB channels, a peak above 1000 and out-of-P3 colors.
  constexpr int width = 1024, height = 16;
  constexpr Code patches[]{{509,550,584}, {452,424,632}, {512,420,430}, {512,600,480},
                           {560,512,780}, {760,430,560}, {940,64,960}, {420,960,64}};
  const CastMedia media{{width, height}, 10, 420, "pq", false};
  const auto make_image = [&](const CastMedia& format) {
    CVPixelBufferRef pixel{};
    NSDictionary* attributes = @{(id)kCVPixelBufferIOSurfacePropertiesKey:@{},
                                 (id)kCVPixelBufferMetalCompatibilityKey:@YES};
    HDRSHOT_CHECK(CVPixelBufferCreate(nullptr, width, height, mac_cast::pixel_type(format),
        (__bridge CFDictionaryRef)attributes, &pixel) == kCVReturnSuccess);
    return mac_cast::Image(pixel, CFRelease);
  };
  const auto image = make_image(media);
  auto pixel = image.get();
  HDRSHOT_CHECK(!CVPixelBufferLockBaseAddress(pixel, 0));
  for (int plane = 0; plane < 2; ++plane) {
    auto* data = static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel, plane));
    const auto stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, plane);
    for (int y = 0; y < (height >> plane); ++y) {
      auto* row = reinterpret_cast<std::uint16_t*>(data + y*stride);
      for (int x = 0; x < width; ++x) {
        const auto code = y < (height/2 >> plane) ? Code{std::clamp(x,64,940),512,512}
                                                  : patches[x/128];
        row[x] = std::uint16_t(code[plane ? 1+x%2 : 0] << 6);
      }
    }
  }
  HDRSHOT_CHECK(!CVPixelBufferUnlockBaseAddress(pixel, 0));

  auto device = MTLCreateSystemDefaultDevice();
  mac_cast::Renderer renderer;
  HDRSHOT_CHECK(device && renderer.open(device));
  auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
      width:width height:height mipmapped:NO];
  desc.usage = MTLTextureUsageRenderTarget;
  desc.storageMode = MTLStorageModeShared;
  auto target = [device newTextureWithDescriptor:desc];
  HDRSHOT_CHECK(target != nil);
  const auto draw = [&](const mac_cast::Image& source, const CastMedia& format, bool edr, bool mapping) {
    auto command = renderer.render(source, target, format, edr, mapping,
        QRectF(0, 0, target.width, target.height));
    HDRSHOT_CHECK(command != nil);
    [command commit];
    [command waitUntilCompleted];
    HDRSHOT_CHECK(command.status == MTLCommandBufferStatusCompleted);
  };
  for (bool edr : {false, true}) for (bool mapping : {false, true}) {
    draw(image, media, edr, mapping);
    __fp16 rgba[4*width]{};
    double peak_error{};
    const auto check = [&](int x, Code code) {
      const auto expected = reference(code, edr, mapping);
      HDRSHOT_CHECK(rgba[4*x+3] == 1);
      for (int c = 0; c < 3; ++c) {
        const double value = rgba[4*x+c];
        HDRSHOT_CHECK(std::isfinite(value));
        peak_error = std::max(peak_error, std::abs(value - expected[c]));
        // FP16 readback. Extended output can exceed 64.0 in saturated reds.
        HDRSHOT_CHECK_NEAR(value, expected[c], .001 * std::max(1., std::abs(expected[c])));
      }
    };
    [target getBytes:rgba bytesPerRow:8*width fromRegion:MTLRegionMake2D(0,4,width,1) mipmapLevel:0];
    for (int x = 64; x <= 940; ++x) check(x, {x,512,512});
    [target getBytes:rgba bytesPerRow:8*width fromRegion:MTLRegionMake2D(0,12,width,1) mipmapLevel:0];
    for (int i = 0; i < 8; ++i) check(i*128+64, patches[i]);
    std::cout << "PQ to linear P3 edr=" << edr << " mapping=" << mapping
              << " 877 neutrals + 8 patches, max abs error=" << peak_error << '\n';
  }

  // SDR 1/13/1 and legacy P3 use different matrices. Neither is tone mapped.
  const CastMedia sdr{{width, height}, 8, 420, "709", false};
  const auto sdr_image = make_image(sdr);
  HDRSHOT_CHECK(!CVPixelBufferLockBaseAddress(sdr_image.get(), 0));
  for (int plane = 0; plane < 2; ++plane) {
    auto* data = static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(sdr_image.get(), plane));
    const auto stride = CVPixelBufferGetBytesPerRowOfPlane(sdr_image.get(), plane);
    for (int y = 0; y < (height >> plane); ++y) {
      for (int x = 0; x < width; ++x) data[y*stride+x] = plane ? (x%2 ? 158 : 106) : 113;
    }
  }
  HDRSHOT_CHECK(!CVPixelBufferUnlockBaseAddress(sdr_image.get(), 0));
  for (bool p3 : {false, true}) {
    auto format = sdr;
    if (p3) format.color = "p3";
    const auto expected = p3 ? RGB{.38503, .13191, .05526} : RGB{.34009, .14031, .06644};
    for (bool mapping : {false, true}) {
      draw(sdr_image, format, false, mapping);
      __fp16 pixel_sdr[4]{};
      [target getBytes:pixel_sdr bytesPerRow:8 fromRegion:MTLRegionMake2D(8,8,1,1) mipmapLevel:0];
      HDRSHOT_CHECK(pixel_sdr[3] == 1);
      for (int c = 0; c < 3; ++c) {
        HDRSHOT_CHECK(std::isfinite(double(pixel_sdr[c])));
        HDRSHOT_CHECK_NEAR(pixel_sdr[c], expected[c], .001);
      }
    }
  }
}

}  // namespace cast_tone
