#pragma once
#include "platform/windows/windows_cast_video_bitstream.hpp"
#include <windows.h>
#include <objbase.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <winrt/base.h>
#include <algorithm>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <utility>

namespace hdrshot::windows_cast::video_detail {

using winrt::check_hresult;
using winrt::com_ptr;

struct DecoderUnavailable {};

struct MediaRuntime {
  MediaRuntime() {
    // The rest of SeriousShot remains usable on Windows N without the media pack.
    static auto platform = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!platform || !GetProcAddress(platform, "MFStartup") ||
        !GetProcAddress(platform, "MFTEnumEx")) throw DecoderUnavailable{};
    check_hresult(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    if (FAILED(MFStartup(MF_VERSION))) {
      CoUninitialize();
      throw DecoderUnavailable{};
    }
  }
  ~MediaRuntime() {
    MFShutdown();
    CoUninitialize();
  }
  MediaRuntime(const MediaRuntime&) = delete;
  MediaRuntime& operator=(const MediaRuntime&) = delete;
};

inline com_ptr<IMFTransform> open_decoder() {
  MFT_REGISTER_TYPE_INFO input{MFMediaType_Video, MFVideoFormat_HEVC};
  IMFActivate** entries{};
  UINT32 count{};
  check_hresult(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
      MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
      &input, nullptr, &entries, &count));
  com_ptr<IMFTransform> decoder;
  for (UINT32 i = 0; i < count; ++i) {
    if (!decoder) entries[i]->ActivateObject(IID_PPV_ARGS(decoder.put()));
    entries[i]->Release();
  }
  CoTaskMemFree(entries);
  if (!decoder) throw DecoderUnavailable{};
  return decoder;
}

// Input is one HEVC access unit, output is one native picture. The callback
// borrows the locked bytes only through the synchronous upload.
struct Picture {
  const std::uint8_t* data;
  unsigned pitch, storage_height;
  bool centered;
  qint64 pts_us;
};

// One synchronous decoder, one idle caller-owned buffer. Always create a
// new sample so missing timestamps, flags and attributes stay missing.
class OutputStorage {
  com_ptr<IMFMediaBuffer> idle_;
  MFT_OUTPUT_STREAM_INFO previous_{};

 public:
  struct Output {
    com_ptr<IMFSample> sample;
    com_ptr<IMFMediaBuffer> buffer;
  };

  void reset() { idle_ = nullptr; }

  Output prepare(const MFT_OUTPUT_STREAM_INFO& info) {
    if (info.dwFlags != previous_.dwFlags || info.cbSize != previous_.cbSize ||
        info.cbAlignment != previous_.cbAlignment) reset();
    if (info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) return {};
    require(info.cbSize && info.cbSize <= 256u * 1024u * 1024u);
    Output out;
    out.buffer = std::move(idle_);
    if (!out.buffer) {
      check_hresult(MFCreateAlignedMemoryBuffer(info.cbSize, info.cbAlignment, out.buffer.put()));
    } else {
      check_hresult(out.buffer->SetCurrentLength(0));
    }
    check_hresult(MFCreateSample(out.sample.put()));
    check_hresult(out.sample->AddBuffer(out.buffer.get()));
    return out;
  }

  // Only after ProcessOutput and any synchronous upload have returned.
  // A changed sample or buffer belongs to the transform, never to this cache.
  void reclaim(Output& out, IMFSample* returned, const MFT_OUTPUT_STREAM_INFO& info) {
    if (!out.buffer || !out.sample || returned != out.sample.get() ||
        !(info.dwFlags & MFT_OUTPUT_STREAM_FIXED_SAMPLE_SIZE)) return;
    DWORD count{};
    com_ptr<IMFMediaBuffer> actual;
    if (FAILED(returned->GetBufferCount(&count)) || count != 1 ||
        FAILED(returned->GetBufferByIndex(0, actual.put())) || actual.get() != out.buffer.get()) return;
    out.sample = nullptr;
    idle_ = std::move(out.buffer);
    previous_ = info;
  }
};

class Decoder final {
  MediaRuntime runtime_;
  com_ptr<IMFTransform> decoder_{open_decoder()};
  OutputStorage storage_;
  Format format_;
  std::deque<LONGLONG> times_;
  std::optional<bool> centered_;
  LONGLONG last_{-1};
  unsigned storage_width_{}, storage_height_{};
  bool finished_{};

  void select_output() {
    const auto& f = format_;
    const auto& subtype = f.full_chroma ? (f.ten ? MFVideoFormat_Y410 : MFVideoFormat_AYUV)
                                       : (f.ten ? MFVideoFormat_P010 : MFVideoFormat_NV12);
    for (DWORD i = 0; i < 64; ++i) {
      com_ptr<IMFMediaType> type;
      const HRESULT hr = decoder_->GetOutputAvailableType(0, i, type.put());
      if (hr == MF_E_NO_MORE_TYPES) break;
      check_hresult(hr);
      GUID actual{};
      check_hresult(type->GetGUID(MF_MT_SUBTYPE, &actual));
      if (actual != subtype) continue;
      check_hresult(decoder_->SetOutputType(0, type.get(), 0));
      type = nullptr;
      check_hresult(decoder_->GetOutputCurrentType(0, type.put()));
      check_hresult(type->GetGUID(MF_MT_SUBTYPE, &actual));
      require(actual == subtype);
      check_hresult(MFGetAttributeSize(type.get(), MF_MT_FRAME_SIZE, &storage_width_, &storage_height_));
      require(storage_width_ >= f.width && storage_width_ <= f.width + 127 &&
              storage_height_ >= f.height && storage_height_ <= f.height + 127);
      // Alignment padding is not visible content. Unspecified or shifted
      // apertures on a padded surface must not silently show another region.
      if (storage_width_ != f.width || storage_height_ != f.height) {
        MFVideoArea area{};
        if (FAILED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                reinterpret_cast<BYTE*>(&area), sizeof(area), nullptr))) {
          check_hresult(type->GetBlob(MF_MT_GEOMETRIC_APERTURE,
              reinterpret_cast<BYTE*>(&area), sizeof(area), nullptr));
        }
        require(!area.OffsetX.value && !area.OffsetX.fract &&
                !area.OffsetY.value && !area.OffsetY.fract &&
                area.Area.cx == static_cast<LONG>(f.width) &&
                area.Area.cy == static_cast<LONG>(f.height));
      }
      return;
    }
    throw DecoderUnavailable{};
  }

  using OnFrame = std::function<void(const Picture&)>;
  void output(IMFSample* sample, const OnFrame& on_frame) {
    LONGLONG pts{};
    check_hresult(sample->GetSampleTime(&pts));
    require(!times_.empty() && times_.front() == pts);
    com_ptr<IMFMediaBuffer> buffer;
    check_hresult(sample->ConvertToContiguousBuffer(buffer.put()));
    BYTE* data{};
    DWORD length{};
    check_hresult(buffer->Lock(&data, nullptr, &length));
    struct Unlock {
      IMFMediaBuffer* buffer;
      ~Unlock() { if (buffer) buffer->Unlock(); }
    } unlock{buffer.get()};
    // The Windows HEVC extension can report width (pixels) as
    // MF_MT_DEFAULT_STRIDE for AYUV/Y410 and a fictitious NV12 sample size.
    // Infer the byte stride from the packed output, never from that hint.
    const auto rows = format_.full_chroma ? storage_height_ : storage_height_ * 3u / 2u;
    const auto bytes = format_.full_chroma ? 4u : format_.ten ? 2u : 1u;
    const auto pitch = length / rows;
    require(data && !(length % rows) && pitch >= storage_width_ * bytes &&
            pitch <= storage_width_ * bytes + 4096 && pitch % bytes == 0);
    on_frame({data, pitch, storage_height_, *centered_, pts / 10});
    unlock.buffer = nullptr;
    check_hresult(buffer->Unlock());
    times_.pop_front();
  }

  void pump(const OnFrame& on_frame) {
    unsigned changes{}, events_only{};
    for (;;) {
      MFT_OUTPUT_STREAM_INFO info{};
      check_hresult(decoder_->GetOutputStreamInfo(0, &info));
      MFT_OUTPUT_DATA_BUFFER item{};
      auto out = storage_.prepare(info);
      item.pSample = out.sample.get();
      DWORD status{};
      const HRESULT hr = decoder_->ProcessOutput(0, 1, &item, &status);
      if (item.pEvents) item.pEvents->Release();
      if (!out.sample && item.pSample) out.sample.attach(item.pSample);
      if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
        storage_.reclaim(out, item.pSample, info);
        return;
      }
      if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        require(++changes <= 4);
        storage_.reset();
        select_output();
        continue;
      }
      check_hresult(hr);
      if (item.dwStatus == MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE) {
        require(++events_only <= 16);
        continue;
      }
      require(out.sample && item.pSample == out.sample.get());
      output(out.sample.get(), on_frame);
      storage_.reclaim(out, item.pSample, info);
    }
  }

 public:
  explicit Decoder(const Format& f) : format_(f) {
    com_ptr<IMFMediaType> type;
    check_hresult(MFCreateMediaType(type.put()));
    check_hresult(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    check_hresult(type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_HEVC));
    check_hresult(MFSetAttributeSize(type.get(), MF_MT_FRAME_SIZE, f.width, f.height));
    check_hresult(MFSetAttributeRatio(type.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
    check_hresult(type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
    // eAVEncH265VProfile constants for the four supported layouts.
    check_hresult(type->SetUINT32(MF_MT_MPEG2_PROFILE,
        f.full_chroma ? (f.ten ? 7u : 6u) : (f.ten ? 2u : 1u)));
    com_ptr<IMFAttributes> attributes;
    if (SUCCEEDED(decoder_->GetAttributes(attributes.put())))
      attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
    check_hresult(decoder_->SetInputType(0, type.get(), 0));
    select_output();
    check_hresult(decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
    check_hresult(decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
  }

  void push(qint64 pts_us, bool key, const QByteArray& au, const OnFrame& on_frame) {
    require(!finished_ && times_.size() < 16 && pts_us >= 0 &&
            pts_us <= std::numeric_limits<LONGLONG>::max() / 10);
    const auto stamp = pts_us * 10;
    require(stamp > last_);
    const auto location = validate_access_unit(
        {reinterpret_cast<const std::uint8_t*>(au.constData()), static_cast<size_t>(au.size())},
        format_, last_ < 0, key);
    if (location) {
      require(!centered_ || *centered_ == *location);
      centered_ = location;
    }
    require(centered_.has_value());
    const auto size = static_cast<DWORD>(au.size());
    com_ptr<IMFMediaBuffer> buffer;
    check_hresult(MFCreateMemoryBuffer(size, buffer.put()));
    BYTE* data{};
    check_hresult(buffer->Lock(&data, nullptr, nullptr));
    std::memcpy(data, au.constData(), size);
    check_hresult(buffer->Unlock());
    check_hresult(buffer->SetCurrentLength(size));
    com_ptr<IMFSample> sample;
    check_hresult(MFCreateSample(sample.put()));
    check_hresult(sample->AddBuffer(buffer.get()));
    check_hresult(sample->SetSampleTime(stamp));
    if (last_ >= 0) check_hresult(sample->SetSampleDuration(stamp - last_));
    if (key) check_hresult(sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE));
    check_hresult(decoder_->ProcessInput(0, sample.get(), 0));
    times_.push_back(stamp);
    last_ = stamp;
    pump(on_frame);
  }

  void drain(const OnFrame& on_frame) {
    if (finished_) return;
    check_hresult(decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0));
    check_hresult(decoder_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0));
    pump(on_frame);
    require(times_.empty());
    check_hresult(decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0));
    storage_.reset();
    finished_ = true;
  }
};

}  // namespace hdrshot::windows_cast::video_detail
