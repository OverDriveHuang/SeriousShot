#pragma once

namespace hdrshot::update {

// A local integration host must never compete with a running release for
// Sparkle's per-bundle installer services. No override exists in release builds.
#ifdef HDRSHOT_SPARKLE_TEST_ID
#if !HDRSHOT_UPDATE_TESTING
#error "An isolated bundle identifier requires testing trust"
#endif
inline constexpr char macos_update_bundle_id[] = HDRSHOT_SPARKLE_TEST_ID;
#else
inline constexpr char macos_update_bundle_id[] = "dev.hdrshot.desktop";
#endif

} // namespace hdrshot::update
