#pragma once
#include "application/recording_media.hpp"
#include <filesystem>

namespace hdrshot::windows_recording {
void assemble_mp4(const std::filesystem::path& video, const std::filesystem::path& destination,
                  recording_media::Time duration, recording_media::FrameIndex frames,
                  std::span<const recording_media::Track> tracks, std::span<const std::filesystem::path> aac,
                  std::span<const recording_media::Time> video_pts);
// Read the serialized layout in file order, independently of MF's stream
// enumeration. Throws on a mismatched movie or AAC presentation interval.
void verify_mp4_layout(const std::filesystem::path& destination, recording_media::Time duration,
                       recording_media::FrameIndex frames, std::span<const recording_media::Track> tracks);
}  // namespace hdrshot::windows_recording
