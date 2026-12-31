// Loaded only into the build's synthetic decoder test processes.
#import <VideoToolbox/VideoToolbox.h>

extern "C" {
#include <libavcodec/avcodec.h>
}
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
constexpr int64_t start = 1234567, step = 16667;
thread_local bool held{}, blocked{};
bool enabled(const char* name) {
  const auto* mode = std::getenv("HDRSHOT_TEST_FAULT");
  return mode && !std::strcmp(mode, name);
}
OSStatus create_session(CFAllocatorRef allocator, CMVideoFormatDescriptionRef format,
                        CFDictionaryRef config, CFDictionaryRef buffers,
                        const VTDecompressionOutputCallbackRecord* callback,
                        VTDecompressionSessionRef* session) {
  if (enabled("startup") && CMFormatDescriptionGetMediaSubType(format) == kCMVideoCodecType_HEVC) {
    if (session) *session = nullptr;
    std::fprintf(stderr, "injected VideoToolbox session creation failure\n");
    return kVTVideoDecoderNotAvailableNowErr;
  }
  return VTDecompressionSessionCreate(allocator, format, config, buffers, callback, session);
}
int send_with_fault(AVCodecContext* ctx, const AVPacket* pkt) {
  if (pkt && pkt->pts == start + step) {
    if (enabled("mid-gop") && ctx->hw_device_ctx) {
      std::fprintf(stderr, "injected VideoToolbox failure after the initial frame\n");
      return AVERROR_EXTERNAL;
    }
    if (enabled("delayed") && !blocked) {
      blocked = true;
      std::fprintf(stderr, "injected send EAGAIN before consuming the second packet\n");
      return AVERROR(EAGAIN);
    }
  }
  return avcodec_send_packet(ctx, pkt);
}
int receive_with_fault(AVCodecContext* ctx, AVFrame* frame) {
  if (enabled("delayed") && !held) {
    held = true;
    std::fprintf(stderr, "injected receive EAGAIN with first output held\n");
    return AVERROR(EAGAIN);
  }
  const int rc = avcodec_receive_frame(ctx, frame);
  if (!rc && enabled("bad-pts")) {
    ++frame->pts;
    std::fprintf(stderr, "injected output PTS mismatch\n");
  }
  return rc;
}
}
__attribute__((used, section("__DATA,__interpose")))
static const struct { const void* replacement; const void* original; } bindings[] = {
  {reinterpret_cast<const void*>(create_session),
   reinterpret_cast<const void*>(VTDecompressionSessionCreate)},
  {reinterpret_cast<const void*>(send_with_fault), reinterpret_cast<const void*>(avcodec_send_packet)},
  {reinterpret_cast<const void*>(receive_with_fault), reinterpret_cast<const void*>(avcodec_receive_frame)},
};
