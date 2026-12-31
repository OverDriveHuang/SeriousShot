// Standalone synthetic consumer. The original fixed scenarios take I/V/A.
// --dynamic also takes framed SSC2 viewer controls. --route-index and --neighbor
// read only local tables. No packets, UI or audio device.
#include "platform/qt/cast_lan.hpp"
#include "platform/windows/windows_cast_audio.hpp"
#include "platform/windows/windows_cast_video_decoder.hpp"
#include "windows_cast_recovery.hpp"
#include "windows_cast_wall.hpp"
#include "windows_cast_pipe_dynamic.hpp"

#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtEndian>
#include <fcntl.h>
#include <io.h>
#include <cstdio>

namespace {
using namespace hdrshot;
using namespace windows_cast::video_detail;

constexpr unsigned width = 320, height = 180, fps = 60;

lan::Local route(const QString& local, const QString& peer, int prefix) {
  const QHostAddress source(local), remote(peer);
  const auto valid = [](const QHostAddress& ip, const QString& text) {
    return lan::unicast(ip) && ip.toString() == text;
  };
  if (prefix >= 1 && prefix <= 32 && local != peer && valid(source, local) && valid(remote, peer)) {
    const auto selected = lan::choose(peer);
    if (selected.index && selected.ip == local && selected.prefix == prefix) return selected;
  }
  return {};
}

// Only on a worker's neighbor request. No probes, resolution or cache writes.
void neighbor(const QString& local, const QString& peer, int prefix, unsigned expected) {
  const auto selected = route(local, peer, prefix);
  const lan::Local pinned{local, prefix, expected ? expected : selected.index};
  const auto result = lan::neighbor(pinned, selected);
  const bool changed = result.changed || lan::choose(peer) != selected;
  dynamic_pipe::send_line({{"changed", changed}, {"resolved", !changed && result.resolved}});
}

// Canonical bytes match PyAV yuv{420,444}p[10le]. Omit row and aperture
// padding, strip P010 packing bits and split chroma before hashing.
QByteArray planar(const Picture& frame, const Format& format) {
  const unsigned step = format.full_chroma ? 1 : 2;
  const unsigned bytes = format.ten ? 2 : 1;
  const unsigned y_size = width * height * bytes, c_size = y_size / (step * step);
  QByteArray buf(y_size + 2 * c_size, Qt::Uninitialized);
  auto* y = reinterpret_cast<uchar*>(buf.data());
  auto* u = y + y_size;
  auto* v = u + c_size;
  const auto put = [bytes](uchar*& dest, unsigned sample) {
    *dest++ = static_cast<uchar>(sample & 255);
    if (bytes == 2) *dest++ = static_cast<uchar>(sample >> 8);
  };
  for (unsigned row = 0; row < height; ++row) {
    auto* src = frame.data + row * frame.pitch;
    for (unsigned x = 0; x < width; ++x) {
      if (format.full_chroma) {
        if (format.ten) {
          const auto word = qFromLittleEndian<quint32>(src + x * 4);
          put(y, (word >> 10) & 1023);
          put(u, word & 1023);
          put(v, (word >> 20) & 1023);
        } else {
          put(y, src[x * 4 + 2]);
          put(u, src[x * 4 + 1]);
          put(v, src[x * 4]);
        }
      } else {
        put(y, format.ten ? qFromLittleEndian<quint16>(src + x * 2) >> 6 : src[x]);
      }
    }
  }
  if (!format.full_chroma) {
    for (unsigned row = 0; row < height / 2; ++row) {
      auto* src = frame.data + (frame.storage_height + row) * frame.pitch;
      for (unsigned x = 0; x < width; x += 2) {
        put(u, format.ten ? qFromLittleEndian<quint16>(src + x * 2) >> 6 : src[x]);
        put(v, format.ten ? qFromLittleEndian<quint16>(src + x * 2 + 2) >> 6 : src[x + 1]);
      }
    }
  }
  return buf;
}

bool next_packet(QByteArray& packet) {
  quint32 size{};
  const auto count = std::fread(&size, 1, sizeof(size), stdin);
  if (!count && std::feof(stdin) && !std::ferror(stdin)) return false;
  require(count == sizeof(size));
  size = qFromBigEndian(size);
  require(size > 9 && size <= 16 * 1024 * 1024);
  packet.resize(size);
  require(std::fread(packet.data(), 1, size, stdin) == size);
  return true;
}

void verify(const QString& color, int chroma, int seconds, int av_height = 0, int gop = 30) {
  require(seconds >= 1 && seconds <= 3600);
  const bool timed = av_height != 0;
  if (timed) {
    require((color == "pq" || color == "709") && chroma == 420 && seconds == 6);
    require((av_height == 1080 || av_height == 2160) && (gop == 30 || gop == 60));
  }
  const QSize size = timed ? QSize(av_height * 16 / 9, av_height) : QSize(width, height);
  const Format format(CastMedia{size, color == "pq" ? 10 : 8, chroma, color, true});
  Decoder decoder(format);
  windows_cast::Audio audio([](void*, const windows_cast::Audio::Pull&) { return false; });
  audio.mute(true);
  QCryptographicHash image(QCryptographicHash::Sha256), sound(QCryptographicHash::Sha256),
      pixels(QCryptographicHash::Sha256);
  const int expected_video = seconds * int(fps);
  int video = 0, pcm = 0, decoded = 0, keys = 0;
  QElapsedTimer clock;
  qint64 last_output_ns = 0, last_pts_us = 0, elapsed_ns = 0;
  auto on_frame = [&](const Picture& frame) {
    require(decoded < expected_video && frame.pts_us == decoded * 1'000'000LL / fps);
    if (timed) {
      // Use the actual MFT output callback, not the time the input was queued.
      // The full-resolution source does not contain the small chart barcode.
      last_output_ns = clock.nsecsElapsed();
      last_pts_us = frame.pts_us;
      ++decoded;
      return;
    }
    const auto bytes = planar(frame, format);
    unsigned marker = 0;
    for (unsigned bit = 0; bit < 8; ++bit) {
      const auto pos = 20 * width + bit * 40 + 20;
      const bool on = format.ten ? qFromLittleEndian<quint16>(bytes.constData() + pos * 2) > 512
                                 : static_cast<uchar>(bytes[pos]) > 128;
      if (on) marker |= 1u << bit;
    }
    require(marker == std::min(unsigned(decoded) % (2 * fps), fps));
    pixels.addData(bytes);
    ++decoded;
  };
  QByteArray packet;
  while (next_packet(packet)) {
    if (timed && !clock.isValid()) {
      require(packet[0] == 'I');
      clock.start();
    }
    const auto pts = qFromBigEndian<qint64>(packet.constData() + 1);
    const auto body = packet.sliced(9);
    if (packet[0] == 'A') {
      require(pcm < seconds * 100 && pts == pcm * 10'000LL && body.size() == 1920);
      const int amplitude = pcm % 50 ? 0 : 1200;
      for (int i = 0; i < 480; ++i) {
        const auto* sample = body.constData() + 4 * i;
        require(qFromLittleEndian<qint16>(sample) == amplitude &&
                qFromLittleEndian<qint16>(sample + 2) == -amplitude);
      }
      require(audio.push(pts, body));
      sound.addData(packet);
      ++pcm;
    } else {
      const bool key = video % gop == 0;
      require(video < expected_video && packet[0] == (key ? 'I' : 'V'));
      require(pts == video * 1'000'000LL / fps);
      // The product decoder validates IDRs, SPS dimensions, bit depth, chroma,
      // VUI colour fields and output subtype before delivering each picture.
      decoder.push(pts, key, body, on_frame);
      if (key) ++keys;
      image.addData(packet);
      ++video;
      // Fixed-duration test: release any buffered final picture immediately.
      // A sender's post-roll or delayed pipe closure must not inflate MFT lag.
      if (timed && video == expected_video) decoder.drain(on_frame);
    }
    if (timed) elapsed_ns = clock.nsecsElapsed();
  }
  if (!timed) decoder.drain(on_frame);
  require(audio.healthy() && video == expected_video && pcm == seconds * 100 && decoded == video);
  require(keys == expected_video / gop);
  const auto digest = [](QCryptographicHash& hash) { return QString::fromLatin1(hash.result().toHex()); };
  QJsonObject result{{"video", video}, {"audio", pcm}, {"decoded", decoded},
                     {"video_sha256", digest(image)}, {"audio_sha256", digest(sound)}};
  if (timed) {
    result.insert("keys", keys);
    result.insert("elapsed_ms", double(elapsed_ns) / 1'000'000.);
    result.insert("last_output_ms", double(last_output_ns) / 1'000'000.);
    result.insert("last_output_lag_ms", double(last_output_ns - last_pts_us * 1000) / 1'000'000.);
  } else {
    result.insert("pixels_sha256", digest(pixels));
  }
  std::puts(QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}
}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc >= 2 && QByteArray(argv[1]) == "--route-index") {
      if (argc != 5) return 2;
      const auto selected = route(QString::fromLatin1(argv[2]), QString::fromLatin1(argv[3]),
                                  QByteArray(argv[4]).toInt());
      dynamic_pipe::send_line({{"index", qint64(selected.index)}});
      return 0;
    }
    if (argc >= 2 && QByteArray(argv[1]) == "--neighbor") {
      if (argc != 5 && argc != 6) return 2;
      unsigned expected{};
      if (argc == 6) {
        const QByteArray index(argv[5]);
        expected = index.toUInt();
        if (!expected || index != QByteArray::number(expected)) return 2;
      }
      neighbor(QString::fromLatin1(argv[2]), QString::fromLatin1(argv[3]),
               QByteArray(argv[4]).toInt(), expected);
      return 0;
    }
    if (argc == 6 && QByteArray(argv[1]) == "--dynamic") {
      require(_setmode(_fileno(stdin), _O_BINARY) != -1);
      dynamic_pipe::run(QByteArray(argv[2]).toInt(), QByteArray(argv[3]).toInt(),
                        QString::fromLatin1(argv[4]), QString::fromLatin1(argv[5]), next_packet);
      return 0;
    }
    if (argc == 2 && (QByteArray(argv[1]) == "--wall-4k" || QByteArray(argv[1]) == "--pixels-4k")) {
      require(_setmode(_fileno(stdin), _O_BINARY) != -1);
      std::vector<QByteArray> cycle(360);
      QCryptographicHash video(QCryptographicHash::Sha256);
      QByteArray packet;
      for (int i = 0; i < 360; ++i) {
        require(next_packet(packet) && packet[0] == (i % 60 ? 'V' : 'I'));
        require(qFromBigEndian<qint64>(packet.constData() + 1) == recovery::stamp(i));
        video.addData(packet);
        cycle[i] = packet.sliced(9);
      }
      require(!next_packet(packet));
      const auto digest = QString::fromLatin1(video.result().toHex());
      if (QByteArray(argv[1]) == "--pixels-4k") {
        // Keep hashing off the timed playback path. Exclude stride and aperture padding.
        Decoder decoder(Format{CastMedia{{3840, 2160}, 10, 420, "pq", false}});
        QCryptographicHash pixels(QCryptographicHash::Sha256);
        int decoded{};
        auto receive = [&](const Picture& frame) {
          require(decoded < 360 && frame.pts_us == recovery::stamp(decoded) && frame.centered);
          const auto rows = [&](unsigned start, unsigned count) {
            for (unsigned i = 0; i < count; ++i) {
              const auto* row = frame.data + (start + i) * frame.pitch;
              pixels.addData(QByteArrayView(reinterpret_cast<const char*>(row), 3840 * 2));
            }
          };
          rows(0, 2160);
          rows(frame.storage_height, 1080);
          ++decoded;
        };
        for (int i = 0; i < 360; ++i)
          decoder.push(recovery::stamp(i), i % 60 == 0, cycle[i], receive);
        decoder.drain(receive);
        require(decoded == 360);
        const QJsonObject result{{"video_sha256", digest}, {"decoded", decoded},
                                 {"p010_sha256", QString::fromLatin1(pixels.result().toHex())}};
        std::puts(QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
        return 0;
      }
      for (bool slow : {false, true}) {
        auto result = recovery::wall::run(cycle, slow);
        result.insert("video_sha256", digest);
        std::puts(QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
        std::fflush(stdout);
      }
      return 0;
    }
    if (argc == 3 && QByteArray(argv[1]) == "--recovery") {
      require(_setmode(_fileno(stdin), _O_BINARY) != -1);
      std::vector<QByteArray> cycle(120);
      for (auto& au : cycle) require(next_packet(au));
      QByteArray extra;
      require(!next_packet(extra));
      recovery::run(QString::fromLatin1(argv[2]), cycle);
      return 0;
    }
    const bool timed = argc == 8 && QByteArray(argv[4]) == "--av-height" &&
                       (QByteArray(argv[5]) == "1080" || QByteArray(argv[5]) == "2160") &&
                       QByteArray(argv[6]) == "--gop";
    if (argc != 4 && !timed) {
      std::fputs("usage: windows_cast_pipe_tests pq|709|p3 420|444 seconds < media.bin\n"
                 "       windows_cast_pipe_tests pq|709 420 6 --av-height 1080|2160 --gop 30|60\n"
                 "       windows_cast_pipe_tests --dynamic width height pq|709 A|B\n"
                 "       windows_cast_pipe_tests --route-index local peer prefix\n"
                 "       windows_cast_pipe_tests --neighbor local peer prefix [expected-index]\n", stderr);
      return 2;
    }
    require(_setmode(_fileno(stdin), _O_BINARY) != -1);
    verify(QString::fromLatin1(argv[1]), QByteArray(argv[2]).toInt(), QByteArray(argv[3]).toInt(),
           timed ? QByteArray(argv[5]).toInt() : 0, timed ? QByteArray(argv[7]).toInt() : 30);
  } catch (const DecoderUnavailable&) {
    std::fputs("System HEVC decoder unavailable for this format\n", stderr);
    return 77;
  } catch (const winrt::hresult_error& error) {
    std::fprintf(stderr, "Video HRESULT %08x\n", static_cast<unsigned>(error.code()));
    return 1;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}
