# Third-party notices

最后更新：2026-12-31 17:52:13 CST

SeriousShot currently uses the following third-party components.
Release bundles must include this notice and the referenced license texts.

SeriousShot's own code is licensed under the [MIT License](LICENSE),
Copyright (c) 2026 OverDrive. Third-party components retain their respective
licenses; the project license does not replace or relicense them.

## Local network casting

The casting process uses CPython, OpenSSL, aioquic, attrs, certifi, cffi,
cryptography, pyOpenSSL, pycparser, pylsqpack and service-identity. Keep their
license texts with the runtime. Python package notices are under
`cast/packages/*.dist-info/licenses/`. The macOS bundle places `cast/` under
`Contents/Resources/` and includes the native dependencies' versions, package
URLs and licenses in `conda-notices.json` and `licenses/`. The version and
digest lists for Apple silicon are in `cmake/cast/`.

The PQ-to-SDR cast viewer uses a fixed adaptation of Skia's RWTMO gain
curve from [SkHdrAgtm.cpp](https://skia.googlesource.com/skia/+/d256d1a363553d7360e03aa4b0826c7e08e6de9d/src/codec/SkHdrAgtm.cpp).
Copyright 2025 Google LLC. Keep `Skia-RWTMO-LICENSE.txt` with both
viewers. The adaptation uses a 203 nit reference white, a 1000 nit peak
and an SDR target.

The Moonlight cast module links [Opus 1.6.1](https://downloads.xiph.org/releases/opus/opus-1.6.1.tar.gz)
statically for shared stereo audio. Include `Opus-COPYING.txt` in builds
that contain this module. Both license files are in `assets/licenses/`
in the source tree and `licenses/` in the packaged resources.

### Casting with Moonlight, Opus and FFmpeg

The SeriousShot 0.3.0 installers contain a casting worker that loads
`hdrshot_cast_moon`. The combined Moonlight-based casting component is
distributed under the GNU General Public License version 3, without warranty.
The MIT grant for the project's own source files remains available. When
redistributing the combined component, retain its notices, follow the GPLv3
terms, and provide the corresponding source. The GPLv3 text is included with
the casting licenses.

- [Source for SeriousShot 0.3.0](https://github.com/OverDriveHuang/SeriousShot/tree/v0.3.0)
  includes the worker, bridge, patch and build files.
- [Corresponding casting sources and build instructions](https://github.com/OverDriveHuang/SeriousShot/releases/download/v0.3.0/SeriousShot-0.3.0-cast-sources.tar.xz)
  are available alongside the binaries without charge. The archive includes
  the pinned upstream inputs, license texts and the platform build settings.
- [moonlight-common-c at b9260364](https://github.com/moonlight-stream/moonlight-common-c/tree/b9260364ceec3cdf41cd617aab11a7a0bdbdbc6c)
  supplies video depacketization, the RTP video queue, byte buffers and queue
  support. SeriousShot adapted the HEVC depacketizer for the SSC2 receiver
  on 2026-12-31. See `src/cast/moon/depacketizer.patch` and `cmake/cast/moon.cmake`.
  The bridge also uses [nanors including its bundled OBL sources](https://github.com/sleepybishop/nanors/tree/5c1685d972b1b8c9d1d11891d13b446b38d37415)
  (MIT, copyright 2021 Joseph Calderon) and
  [ENet headers](https://github.com/cgutman/enet/tree/dc2b340ad5014bdda041b331a118410569475e04)
  (MIT, copyright 2002–2020 Lee Salzman).
- Both viewers use shared libraries from [FFmpeg](https://ffmpeg.org/),
  licensed under the GNU Lesser General Public License version 2.1 or later.
  macOS uses libavcodec and libavutil from FFmpeg 9.1 with VideoToolbox.
  Windows uses FFmpeg [946fcce0](https://github.com/FFmpeg/FFmpeg/tree/946fcce07b6dcd0331c8cc609192aeff5e1924f8)
  with the [DXVA HEVC patch and build scripts from moonlight-qt-deps v19](https://github.com/moonlight-stream/moonlight-qt-deps/tree/79621271459ebb945343f58d7acd6ad24d402c38).
  The three signed Windows DLLs come from [Moonlight Portable x64 6.2.0](https://github.com/moonlight-stream/moonlight-qt/releases/tag/v6.2.0).
  The Windows build also ships dav1d 1.5.4 (BSD 2-Clause, copyright 2018–2025
  VideoLAN and dav1d authors). The packages include the applicable library
  license texts. You may modify the libraries and reverse engineer the
  application to debug those modifications. Build a local copy to use
  modified libraries with platform-specific signing requirements.

## Windows recording

The Windows build links the [Intel Video Processing Library dispatcher
2.17.0](https://github.com/intel/libvpl/tree/v2.17.0) statically for Intel
Quick Sync Video. The graphics driver supplies the GPU runtime. The MIT license
is in `assets/licenses/Intel-libvpl-LICENSE.txt` in the source tree and
`licenses/Intel-libvpl-LICENSE.txt` in the Windows package. At build time,
SeriousShot adjusts the dispatcher's initial version probe to use the same
DXGI adapter as the recording session.

The source includes the NVIDIA Video Codec SDK 13.0 encoder API header and the
AMD Advanced Media Framework 1.4.35 HEVC interface headers. The Windows backend
loads the hardware runtimes from the installed graphics driver. The original
notices are retained in the headers under `src/platform/windows`.

Copyright (c) 2010-2024 NVIDIA Corporation

Copyright (c) 2017, 2018, 2019 Advanced Micro Devices, Inc. All rights reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.

## Qt and bundled FreeType

- The 0.3.0 packages dynamically link Qt 6.11.2, including Core, Gui,
  Widgets and their platform plugins, under the GNU Lesser General Public
  License version 3. The packages include the LGPLv3 and GPLv3 texts.
  See [Qt licensing](https://doc.qt.io/qt-6/licensing.html) and the
  platform SBOM for the modules and their third-party components.
- [Download the Qt sources and build instructions for this release](https://github.com/OverDriveHuang/SeriousShot/releases/download/v0.3.0/SeriousShot-0.3.0-qt-sources.tar.xz)
  at no charge. The archive includes qtbase, qtsvg, qttools and qttranslations.
  Qt uses [qtbase ef55f427](https://github.com/qt/qtbase/tree/ef55f427f2c8b410d34f8a7681020a3000cf6866)
  and [qtsvg 17ca512f](https://github.com/qt/qtsvg/tree/17ca512f903f935282ebeca496aac5d11ba4199a).
  You may replace or relink Qt and reverse engineer the application to debug
  your modifications. To run a modified version, build the matching Qt modules
  locally, point CMake at that SDK, then rebuild and deploy using the
  [build instructions](docs/BUILDING.md). Sign your local app copy when
  required by the operating system. No release signing keys are needed.
- Qt 6.11.2 includes FreeType 2.14.3 under the FreeType Project License.
  This software is based in part on the work of the FreeType Team.
  See the [license and attribution](https://github.com/qt/qtbase/blob/ef55f427f2c8b410d34f8a7681020a3000cf6866/src/3rdparty/freetype/docs/FTL.TXT)
  in the corresponding qtbase source.

## Qt Translations

SeriousShot embeds the `qtbase_en.qm` and `qtbase_zh_CN.qm` catalogs from
[Qt Translations 6.11.2](https://github.com/qt/qttranslations/tree/v6.11.2)
into its application resources. These catalogs are distributed under
BSD-3-Clause. The copyright notice and full terms are included in each
release bundle as `licenses/Qt-Translations-BSD-3-Clause.txt` and in the source
tree at [assets/licenses/Qt-Translations-BSD-3-Clause.txt](assets/licenses/Qt-Translations-BSD-3-Clause.txt).

## zlib

PNG encoding links the zlib selected by CMake (`find_package(ZLIB)`); the
Windows development setup currently uses 1.3.1, while macOS may use the system
SDK. Preserve the matching distribution's notice. See [zlib license](https://zlib.net/zlib_license.html).

## libultrahdr

- Project: [Google libultrahdr](https://github.com/google/libultrahdr)
- Version: v2.0.2, commit `e5f5a022fe96fc4dc2ee35c19f733a50df807abe`
- Copyright: 2022 The Android Open Source Project
- License: dual MIT and Apache License 2.0
- Required notice: “This product includes Gain Map technology under license by Adobe.”

The build copies libultrahdr's combined `LICENSE` and Adobe gain-map `NOTICE`
from the pinned source tree into `SeriousShot.app/Contents/Resources/licenses/`.

Local modification: `cmake/libultrahdr_p3_alternate.cmake` generates a modified
`lib/src/jpegr.cpp` and `lib/src/icc.cpp` at build time. It retains the alternate
ICC with ISO metadata (including the historical ISO+XMP path), selects upstream P3/PQ for the alternate intent, fixes an
inverted B-curve write error check, and serializes canonical Display P3 matrix
parameters with the equivalent sRGB parametric type-3 curve for the base.
The upstream descriptions and copyright are retained. No Apple ICC or
image-specific Adaptive Gain Curve is bundled. No source-pixel, gain-map or
image tone-map algorithm is changed; the PQ ICC LUT is now actually written.

Additional ICC correction (2026-09-06): in that same SHA-checked generated
`icc.cpp`, A2B0 CLUT construction uses `pqInvOetf` (PQ EOTF) instead of
`pqOetf`. It retains the subsequent ICC tone mapping, RGB-to-PCS conversion,
17-cubed grid and 16-bit serialization. This is correct PQ decoding plus the
existing SDR rendering, NOT a pure HDR/passthrough ICC. The fix is unconditional
for macOS and Windows; downloaded upstream sources remain unmodified.

Additional local modification: `cmake/libultrahdr_gainmap.cmake` removes the
HDR-only API's unconditional realtime-preset override in the same SHA-checked
generated `jpegr.cpp`. The shared adapter selects upstream BEST_QUALITY,
three-channel gain maps and both ISO 21496-1 and XMP metadata, preserving upstream two-pass
Min/Max, Gamma/Offset and tone-map mathematics. No fetched source is modified.

Additional local modification: `cmake/libultrahdr_ycbcr.cmake` generates a
modified `lib/src/dsp/arm/gainmapmath_neon.cpp`. It fixes swapped gamut cases
and uses BT.601 JPEG coefficients for Display P3, matching the scalar encoder
and decoder. SIMD and 4:4:4 remain enabled. This changes SDR base encoding,
not RGB primaries, input brightness, tone mapping, or gain-map mathematics.
The generated source retains the upstream dual-license header.

## libjpeg-turbo

This software is based in part on the work of the Independent JPEG Group.

- Project: [libjpeg-turbo](https://github.com/libjpeg-turbo/libjpeg-turbo)
- Version: 3.1.0, commit `20ade4dea9589515a69793e447a6c6220b464535`
- License: BSD-style, IJG and zlib licenses as enumerated in upstream
  `LICENSE.md`

The build copies that complete license file into the release bundle. This is a
static transitive dependency of libultrahdr.

## Compact ICC Profiles — DisplayP3-v4.icc

- Project: [Compact ICC Profiles](https://github.com/saucecontrol/Compact-ICC-Profiles)
- Commit: `bdd84663061bc4ae95ca70decff54f581e27f702`
- License: CC0 1.0 Universal
- Local notice and license: `assets/color_profiles/README.md` and
  `assets/color_profiles/CC0-1.0.txt`

## Noto Sans SC

- License: SIL Open Font License 1.1
- Local notice and license: `assets/fonts/README.md` and
  `assets/fonts/OFL.txt`

## Automatic updater dependencies

The updater statically links libsodium 1.0.22 (ISC license) for Ed25519 verification,
and libarchive 3.8.9 (BSD/ISC license texts in COPYING) for bounded ZIP decoding.
Qt Network remains dynamically linked under the same Qt 6.11.2 terms as Widgets.
Include `assets/licenses/libsodium-LICENSE.txt` and
`assets/licenses/libarchive-COPYING.txt` in every distributed bundle.
Pinned upstream source archive SHA-256 values:

- libsodium-1.0.22.tar.gz: `adbdd8f16149e81ac6078a03aca6fc03b592b89ef7b5ed83841c086191be3349`
- libarchive-3.8.9.tar.xz: `888c934f9d95648ecb9163dc8e23ab80a476ecb81a8f1154704a227b5b676dde`

See `scripts/build_update_dependencies.py` for source acquisition/build.

On macOS, the desktop application embeds [Sparkle 2.11.1](https://github.com/sparkle-project/Sparkle/releases/tag/2.11.1)
for signed full-image installation and relaunch. Its MIT license, copyright
notices and bundled component licenses are included in
`Contents/Resources/licenses/Sparkle-LICENSE.txt` from the official archive.
The SHA-256 of `Sparkle-2.11.1.tar.xz` is
`d1ab0b72bb04127d1bc3c530a65521a69399149c772d18937e4b5a18a73ade98`.
