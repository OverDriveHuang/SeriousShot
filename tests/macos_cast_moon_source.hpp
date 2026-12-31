#pragma once

#include <fcntl.h>
#include <unistd.h>

namespace hdrshot {
namespace {

// The fixed file contains the native encoder's motion pattern at its original
// bitrate, cadence and random-access points. The clock below replays its
// encoded AUs at their original PTS, with one AU per scheduled submission.
struct MoonSource {
  struct Unit {
    qint64 pts;
    bool key;
    QByteArray bytes;
    qint64 submitted{-1};

    std::span<const std::uint8_t> view() const {
      return {reinterpret_cast<const std::uint8_t*>(bytes.constData()),
              static_cast<std::size_t>(bytes.size())};
    }
  };

  Trial opts;
  std::vector<Unit> units;
  std::shared_ptr<CastQueue> queue = std::make_shared<CastQueue>();
  qint64 bytes{};
  std::size_t cursor{};
  quint64 generation{}, reported_revision{};

  bool load(QStringView preset, const QString& fixture_directory) {
    const bool pq = preset == u"p60";
    if (!pq && preset != u"s30") return false;
    opts.dynamic = true;
    opts.rate = pq ? 60 : 30;
    opts.seconds = pq ? 6 : 5;
    opts.preference = pq ? "quality" : "smooth";
    opts.media = {{3840, 2160}, pq ? 10 : 8, 420, pq ? "pq" : "709", false, true, true};

    if (!QDir::isAbsolutePath(fixture_directory)) return false;
    const auto directory = QDir::cleanPath(fixture_directory);
    const auto dir_info = QFileInfo(directory);
    if (!dir_info.isDir() || dir_info.canonicalFilePath() != directory) return false;
    const auto dir = QFile::encodeName(directory);
    const int dir_fd = ::open(dir.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir_fd < 0) return false;
    // Open only the preset basename and anchor it to the selected directory.
    // A FIFO, device, symlink or unexpectedly large file never supplies media.
    const int fd = ::openat(dir_fd, pq ? "p60v2.ssau" : "s30v2.ssau",
                            O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    ::close(dir_fd);
    if (fd < 0) return false;
    QFile file;
    if (!file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
      ::close(fd);
      return false;
    }
    const qint64 length = pq ? 12117576 : 5006949;
    struct stat info{};
    if (::fstat(file.handle(), &info) || !S_ISREG(info.st_mode) || info.st_size != length) return false;
    const auto digest = pq ? "e86efcc517f3c5bcbb03b7208835726ae46ba032f4dcb359723a4c7b7e991fde" :
                             "0997a78d78db94b528aba12822d49016a44b930f15ac9bb1700a5ac9f01def29";
    const auto capture = file.read(length + 1);
    if (capture.size() != length) return false;
    if (QCryptographicHash::hash(capture, QCryptographicHash::Sha256).toHex() != digest) return false;

    // SSAU little-endian: magic, length, frame, IDR, reserved, three source
    // host-clock values, original PTS. Only the PTS is part of this trial.
    constexpr qsizetype header_size = 52;
    qsizetype offset = 0;
    for (int frame = 0; frame < opts.rate * opts.seconds; ++frame) {
      if (capture.size() - offset < header_size) return false;
      const auto* header = capture.constData() + offset;
      const auto size = qFromLittleEndian<quint32>(header + 4);
      const auto pts = qFromLittleEndian<qint64>(header + 44);
      const bool key = frame % opts.rate == 0;
      offset += header_size;
      if (std::memcmp(header, "SSAU", 4) || qFromLittleEndian<quint32>(header + 8) != unsigned(frame) ||
          qFromLittleEndian<quint32>(header + 12) != unsigned(key) || pts != qint64(frame) * 1'000'000 / opts.rate ||
          !size || size > 827640 || size > capture.size() - offset) return false;
      units.push_back({pts, key, capture.sliced(offset, size)});
      bytes += size;
      offset += size;
    }
    return offset == capture.size();
  }

  QJsonObject prime() {
    const auto mode = opts.mode();
    const auto& settings = *mode.cast_settings;
    const auto size = opts.media.size;
    CastQueue warm;
    if (units.empty() ||
        !warm.configure_video(size.width(), size.height(), settings.preference, settings.frame_rate) ||
        !queue->configure_video(size.width(), size.height(), settings.preference, settings.frame_rate) ||
        !warm.video(warm.video_plan(), 0, true, units.front().view(), 0)) return {};
    // The verified preflight IDR primes a separate queue. It cannot reach a
    // viewer, change the stream's clock, or take the admitted IDR's place.
    return Access::handoff(warm, *queue, opts.media, mode, false);
  }

  bool submit(qint64 now) {
    const auto plan = queue->video_plan();
    auto& au = units[cursor];
    if (!plan.moonlight || plan.suspended || plan.probe || !plan.admission_revision ||
        plan.generation < 2 || (generation && plan.generation != generation) ||
        !queue->video(plan, au.pts, au.key, au.view(), plan.admission_revision)) return false;
    generation = plan.generation;
    if (reported_revision != plan.revision) {
      queue->video_applied({plan.revision, plan.generation, plan.target_bps, plan.peak_bps,
                            plan.fps, au.pts, CastVideoStatus::applied});
      reported_revision = plan.revision;
    }
    au.submitted = now;
    ++cursor;
    return true;
  }

  const Unit* at(qint64 pts) const {
    if (pts < 0 || pts > units.back().pts) return nullptr;
    const auto index = static_cast<std::size_t>((pts * opts.rate + 999999) / 1'000'000);
    return index < units.size() && units[index].pts == pts ? &units[index] : nullptr;
  }
};

}  // namespace
}  // namespace hdrshot
