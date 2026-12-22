# SeriousShot

Last updated: 2026-12-23 00:21:36 CST

[简体中文](README.md) · English

**Capture HDR and wide-gamut screens, annotate the selection, and preserve the color. Open the Analyzer when you need a closer look.**

SeriousShot is a screenshot and screen recording tool for macOS and Windows. It focuses on HDR capture, SDR color management, and predictable color when sharing images.

- **Annotate in the selection.** Add rectangles, ellipses, lines, arrows, text, or freehand strokes in seven colors. Move and resize annotations, change their color or thickness, and undo or redo edits.
- **Color management for HDR and SDR.** Exports preserve HDR information and the corresponding color metadata.
- **Two screenshot formats.** Use PNG to preserve detail. Ultra HDR JPEG uses an ISO 21496-1 gain map for HDR playback and opens in ordinary JPEG viewers.
- **Analyze a capture immediately.** Inspect the Waveform, Histogram, Vectorscope, or individual readings. Use an eyedropper, an analysis mask, or False Color.
- **[Record a region](#screen-recording).** Capture HDR or SDR video with separate tracks for the mix, system audio, and microphone.

## Capture and format choices

macOS 26 can save [HDR screenshots as HEIF](https://support.apple.com/en-au/102646) on supported Macs. SeriousShot offers PNG and Ultra HDR JPEG for workflows that already use those formats. On Windows it also offers those formats for HDR workflows that use JXR (JPEG XR).

For SDR, SeriousShot converts pixels to standard Display P3 and embeds the matching matrix-shaper ICC profile. A color-managed viewer can interpret the pixels using the embedded profile.

HDR rendering depends on your display, system, and viewer. HDR PNG requires PQ support. Ultra HDR JPEG requires a gain-map-aware viewer for HDR playback, and ordinary JPEG viewers can display the SDR base image.

[Download SeriousShot 0.2.8](https://github.com/OverDriveHuang/SeriousShot/releases/tag/v0.2.8) · Windows x64 ZIP and macOS arm64 DMG

## Capture, annotate, and share

Start a capture and drag to select an area, or hover over a window and click to select it. This includes the SeriousShot Settings window. Add rectangles, ellipses, lines, arrows, text, or freehand strokes in the selection. Move, resize, recolor, or change the thickness of annotations. Then copy the result, save it, choose Save As, or open the Analyzer.

<img src="docs/images/annotation-toolbar-20261029-150731.png" alt="SeriousShot 0.1.9 annotation toolbar with line and brush tools, a seven-color palette, and stroke widths in DIP" width="700">

## Screen recording

1. **Select an area.** Press the recording shortcut (`Ctrl+Shift+9` on Windows or `Command+Shift+9` on macOS by default), or choose **Open recording panel** from the SeriousShot icon in the Windows system tray or macOS menu bar. Drag to select an area, or hover over a window and click when the red outline snaps to it. The recording area stays fixed on screen once recording starts.
2. **Choose a mode.** Select **HDR · BT.2020-PQ** or **SDR (clipped)** on the toolbar. HDR is the initial default when both modes are available. SeriousShot remembers the last mode you explicitly selected. When the selected display is in SDR mode, HDR is grayed out and marked with a prohibition symbol. An automatic switch to SDR preserves your preference.
3. **Choose audio sources.** The panel opens with **No Audio** selected. Choose **System Audio**, **Microphone**, or both. While SeriousShot checks the inputs, the toolbar keeps the current settings visible and **Start recording** is temporarily disabled. Allow microphone access if prompted.
4. **Start and stop.** Click **Start recording** or press the recording shortcut again. While the toolbar says **Waiting**, click **×** or press `Esc` to cancel. You can pause and resume during recording. Click **Stop and save** or press the shortcut again to finish. SeriousShot saves a hardware-encoded H.265 MP4 in the `Recordings` subfolder of your default save folder.

In **Settings → Recording**, check the full save path, change the shortcut, or adjust quality and chroma preferences. The SDR gamut defaults to BT.709 (BT.709-sRGB). You can choose Display P3 (P3-sRGB) instead. Your choice persists across restarts. Set the frame rate limit to 30, 60, or 120 fps. Actual frame rate depends on how often the screen changes and how fast the hardware can process it.

<img src="docs/images/settings-recording-en-20261218-190515.png" alt="Recording settings on macOS with shortcut, chroma, frame rate, quality, gamut and recording folder" width="860">

### Audio tracks and meters

Selecting both sources saves three tracks named `Mix`, `System`, and `Microphone`. The file marks `Mix` as the default. Some Windows players select `System` first. Switch to `Mix` to hear both sources.

If an audio source drops out during recording, its meter turns red. Silence fills the gap until the original input returns. The other source continues on its own track and in the mix. Video keeps recording even if both sources drop out. Ordinary silence does not turn the meter red. On macOS, changing microphones or revoking access during a recording will not switch the recording to another microphone.

### Windows recording requirements and limitations

The GPU connected to the selected display must support hardware H.265 encoding for the chosen format. SeriousShot supports NVIDIA NVENC and AMD AMF. It does not switch GPUs automatically. Intel Quick Sync Video support is experimental and requires a driver with a oneVPL 2.x hardware runtime. Intel uses 4:2:0 with 8-bit SDR or 10-bit HDR. HDR requires HEVC Main 10. A recording stopped unexpectedly on one Intel system running an earlier release candidate. The cause is still unknown.

To record HDR, first enable HDR for the selected display in Windows and show HDR content. On Windows 11, SeriousShot can hide the system capture border with permission. Recording still works without that permission. Very short sounds at the start of a Windows recording may be lost. Start recording before playing an opening sound effect.

## Pin a screenshot and recover from a capture failure

Pin multiple screenshots to the desktop. Pan or zoom each pinned window, fit the image to the window, or view it at 1:1. You can save, copy, or open it in the Analyzer. Collapse a window to a thumbnail and hover to preview it before expanding. With Always on Top enabled, pinned screenshots stay above ordinary windows when you switch apps.

If no new valid screen frame arrives for two seconds, SeriousShot reports a capture timeout. Retry with the capture shortcut or menu. When the system is still finishing the previous capture, the app asks you to wait. Detailed logs show the capture stage and the underlying error.

## SDR and HDR output

The editor and Analyzer use the same SDR or HDR classification when you save a captured selection as PNG or JPEG. A display confirmed to be in SDR mode at capture time produces SDR output. An SDR selection on an HDR display can also produce SDR output because SeriousShot checks the source pixels in that selection.

### PNG

- **SDR.** Display P3 pixels with an embedded ICC profile for color-managed viewers.
- **HDR.** Display P3 with PQ and embedded color and luminance metadata. Choose 10-, 12-, or 16-bit precision.

### Ultra HDR JPEG

For HDR content, the JPEG contains an SDR base image and a gain map with ISO 21496-1 and XMP metadata. Ordinary viewers display the SDR image. Gain-map-aware viewers can reconstruct HDR. SDR captures are saved as ordinary JPEGs with an embedded ICC profile.

SeriousShot uses highlight brightness and coverage to tone map the SDR base. A few bright pixels have little effect on the rest of the screenshot. Larger bright areas get more room for highlight detail. The encoder decodes the compressed SDR base, compares each channel with the original linear HDR pixels and adapts gain map precision to the distribution of gains.

## Analyzer

![SeriousShot Analyzer with the source image and color samples on the left and waveform, histogram, and vectorscope on the right](docs/images/analyzer-en-20261220-025324.png)

- **Waveform and Parade.** Inspect luminance and channel distributions across the image. Add reference lines to check highlights and shadows.
- **Histogram.** View luminance, RGB, and hue distributions, including an Adobe Style view with separate SDR and HDR ranges.
- **Vectorscope.** View the distribution and working-gamut boundary in Y′CbCr, Lab, or ITP. In SDR Lab, the a* and b* axes mark −128 and +127 as reference ticks.
- **Eyedropper and Swatches.** Click to pin a pixel or an area average. Check the mean and distribution in the scopes. With the eyedropper active, drag a pin, box edge, or number to move the sample and keep its number and pairings.
- **Compare two colors.** Drag Δ from the first swatch to the second. The first row of the second card shows the total color difference. The second row shows ΔL (SDR lightness) or ΔI (HDR intensity), ΔH (hue), and ΔC (chroma). Signs indicate the direction from the first sample to the second. The signed angle beside ΔH reads (—) when either color is near neutral.
- **Compare a local sample with the mask average.** Hover readings and the mask average share channel columns and display four decimal places. With a mask active, the hover sample covers only the overlap with the mask. The average covers the entire mask.
- **Mask and False Color.** Limit the analysis area or inspect luminance with False Color. Changing the False Color view leaves the data used by the other scopes intact.

The Analyzer offers four working spaces based on Display P3, sRGB, and BT.2020, 100 or 203 nit reference white, Blur, and display Gain. Drag the splitters to arrange panels. Zoom and pan the scopes. You can save or copy the current Analyzer view as an image, including in HDR.

## Settings

The examples below show macOS. In **General**, choose whether to launch at login and where to save files. The [Recording](#screen-recording) tab has separate video settings.

<img src="docs/images/settings-general-en-20261218-190515.png" alt="General settings with the language switch, launch at login, and save folder" width="860">

The interface supports Simplified Chinese and English. Until you choose a language, SeriousShot uses Simplified Chinese for Chinese system languages and English for all other languages. Choose **中** or **EN** at the top right of Settings to save your preference. Click the restart message beside the buttons and confirm to restart the app and apply the language.

**Launch at login** is off by default. When enabled, SeriousShot starts in the Windows notification area or macOS menu bar with both shortcuts ready. Opening the app manually shows Settings. Quitting preserves the next-login preference. If Windows has disabled the startup entry, turn SeriousShot on in Windows **Settings → Apps → Startup**. The checkbox refreshes when you return to the app.

In **Screenshot**, set the capture shortcut (`Ctrl+Shift+2` on Windows or `Command+Shift+2` on macOS by default), actions for Enter and double-click, and the output format. PNG offers HDR precision and reference white settings. JPEG has its own quality setting. Windows also offers capture brightness compatibility for Windows 10. These settings take effect immediately.

<img src="docs/images/settings-screenshot-en-20261220-025324.png" alt="Screenshot shortcut, completion actions, output format, and HDR PNG settings" width="860">

In **Analysis**, set the capture magnifier, default readings, HDR and SDR working spaces, reference white, Blur, and the sample area and readings for the Analyzer eyedropper. The magnifier places Y or Y′ beside the group name, aligns RGB values in three columns, and shows four decimal places.

<img src="docs/images/settings-analysis-en-20261220-025324.png" alt="Analysis settings for the capture magnifier, working spaces, reference white, and Analyzer eyedropper" width="860">

In **Pinned**, set whether new windows stay on top and their initial short edge. Choose 450 to 800 DIP, with 500 DIP as the default. DIP are logical pixels that follow display scaling. You can still adjust each window after opening it.

<img src="docs/images/settings-pinned-en-20261218-190515.png" alt="Pinned settings with always-on-top and default short edge" width="860">

## Getting started

### Windows

Download the [Windows x64 ZIP for 0.2.8](https://github.com/OverDriveHuang/SeriousShot/releases/tag/v0.2.8). Quit the previous version, extract the entire ZIP to a writable folder, and run `SeriousShot.exe`. The app and updater are unsigned.

### macOS

Download the [macOS arm64 DMG for 0.2.8](https://github.com/OverDriveHuang/SeriousShot/releases/tag/v0.2.8). It requires an Apple silicon Mac running macOS 15.5 or later.

1. Open the DMG and drag **SeriousShot.app** into **Applications**.
2. Launch SeriousShot from Applications and set the capture shortcut and output format.
3. Press the capture shortcut. When prompted, allow SeriousShot in **System Settings → Privacy & Security → Screen & System Audio Recording**. Some macOS versions call this **Screen Recording**. Follow any system prompt to quit and reopen the app.
4. Press the shortcut again, select an area, and add any annotations. Copy or save the result, or open the Analyzer.

SeriousShot 0.1.5 and later can check for updates and download and verify the installer. Open the downloaded DMG, quit SeriousShot, then drag the new app into Applications and choose **Replace**. To upgrade from 0.1.4 or earlier, download the current installer manually. If you installed an old copy elsewhere, remove it before launching the replacement.

The macOS app and DMG are signed with Apple Developer ID and notarized. If screen capture stops working after replacing the app and macOS still lists SeriousShot as allowed, follow these steps to renew the permission.

1. Start the replacement app and press the capture shortcut to trigger the permission prompt.
2. In the system screen recording settings, select SeriousShot and click **−** below the list to remove the old entry.
3. Return to the app and press the shortcut to request permission again.
4. Turn the SeriousShot permission on in System Settings.
5. When prompted, quit and reopen SeriousShot, then retry the capture.

### Command-line capture

On Windows, run these commands from the extracted app folder.

```powershell
.\SeriousShot.exe --help
.\SeriousShot.exe --list-displays
.\SeriousShot.exe --capture
$id = Read-Host 'Enter a display ID from --list-displays'
.\SeriousShot.exe --capture --display $id 100 80 900 680
```

On macOS, run the executable inside the app bundle.

```sh
/Applications/SeriousShot.app/Contents/MacOS/SeriousShot --help
/Applications/SeriousShot.app/Contents/MacOS/SeriousShot --list-displays
/Applications/SeriousShot.app/Contents/MacOS/SeriousShot --capture
```

`--list-displays` prints display IDs, the primary display flag, and desktop coordinates and dimensions in logical points. `--capture` defaults to the primary display. Use `--display ID` to select another display and optionally append `x1 y1 x2 y2` for a rectangle. Coordinates increase to the right and down. A display to the left of or above the primary display can have negative coordinates. The rectangle is clipped to the target display.

The output uses the captured physical resolution and the app's saved export settings. A successful capture prints the full file path to standard output and exits with code 0. Invalid usage exits with code 2. Capture failure exits with code 1.

## System support

| System | Minimum | Scope |
| --- | --- | --- |
| macOS | **15.5** | Apple silicon. Capture, annotations, Analyzer, and screen recording. See tested displays below. |
| Windows | **Windows 11**, with limited compatibility for **Windows 10 21H2** | x64. Capture, annotations, Analyzer, and [screen recording](#windows-recording-requirements-and-limitations). The Windows 10 observations below cover screenshots only. |

The maintainer observed the following capture results on specific devices.

| System and display | Test conditions | Observed result |
| --- | --- | --- |
| Windows 10 21H2 | scRGB gain **0.5** and SDRWhiteLevel normalization disabled for HDR capture. Tested in HDR and Legacy wide-gamut modes. | No issues observed in those modes |
| Windows 11 26H2 | ACM, Legacy, and HDR modes | No issues observed in those modes |
| Windows 11 25H2 | ACM, Legacy, and HDR modes in an earlier trial | No issues observed in those modes |
| macOS 15.5, built-in non-XDR display | Maximum EDR about **2** | No issues observed |
| macOS 15.5, one external third-party HDR display | External HDR capture | **Known issue. Captures were overexposed.** |
| macOS 26 and 27, built-in and external XDR displays | **Reference Mode** | No issues observed in the tested combinations |
| Other OS versions, display combinations, and modes | Untested | Unconfirmed |

HDR previews require a compatible display and system configuration. On Windows, color handling differs across Legacy SDR, Auto Color Management (ACM), and HDR. Legacy SDR uses the display's ICC profile for pixel conversion. Unrecognized display modes use the Legacy path. Systems without borderless capture use the bordered capture API.

Some Windows 10 systems can produce captures that are too bright, dark, or washed out. On affected Windows 10 21H2 systems, capture values were approximately twice the expected linear values. The Windows 10 capture brightness compatibility setting is off by default. Enabling both options sets scRGB gain to **0.5** and bypasses SDRWhiteLevel normalization for HDR capture. The tested Windows 11 systems did not need this setting.

## Development and feedback

See the [build instructions](docs/BUILDING.md) to build from source. When reporting a problem, include the OS version, whether the display is built in or external, the HDR setting, and steps to reproduce. Remove private information from screenshots before sharing them.

## License

SeriousShot is available under the [MIT License](LICENSE). Copyright (c) 2026 OverDrive. Modification, distribution, and commercial use are permitted under the license, with the copyright and license notices retained.

Third-party components have their own licenses. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
