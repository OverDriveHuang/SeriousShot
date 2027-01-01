# SeriousShot

最后更新：2027-01-01 21:21:21 CST

[简体中文](README.md) · English

Use SeriousShot on macOS and Windows to capture, annotate, record, and share part of your screen over a local network. It preserves HDR highlights and converts SDR screenshots to Display P3 with an embedded ICC profile.

[Download SeriousShot 0.3.1](https://github.com/OverDriveHuang/SeriousShot/releases/tag/v0.3.1) · Windows x64 ZIP and macOS arm64 DMG

- **[Capture magnifier](#capture-magnifier)** — Zoom in as you select an area. Check pixel coordinates, linear P3 values, and readings in nits.
- **[Capture and annotate](#capture-and-annotate)** — Draw, write, or add shapes before you copy, save, or pin a screenshot.
- **[Analyzer](#analyzer)** — Move samples, compare colors, and inspect the waveform, histogram, and vectorscope.
- **[Screen recording](#screen-recording)** — Record HDR or SDR video with separate tracks for the mix, system audio, and microphone.
- **[PNG and Ultra HDR JPEG](#sdr-and-hdr-output)** — Choose PNG for high precision or a gain-map JPEG with an SDR base image for ordinary viewers.
- **[LAN casting](#lan-casting)** — Share an HDR or SDR region with one or more viewers you approve.

## LAN casting

Install SeriousShot 0.3.1 on both computers and connect them to the same local network. Macs and Windows PCs can both host and watch a session.

Open **Settings → Cast → Sharing** to choose a priority and a frame rate limit. The defaults are **Prioritize motion** and **Up to 30 fps**. You can also choose **Prioritize quality** or **Up to 60 fps**. Both priorities use 4:2:0. The quality, chroma and frame rate settings under Recording apply only to recordings.

<img src="docs/images/settings-cast-en-20261231-173908.png" alt="Cast settings, with the invitation and name above the priority, frame rate limit and estimated video bitrates" width="860">

| Priority | 1080p reference video bitrate | 4K reference video bitrate | When bandwidth is limited |
| --- | ---: | ---: | --- |
| Prioritize motion | 4 Mbps | 8 Mbps | Increase compression first to keep motion smooth |
| Prioritize quality | 8 Mbps | 16 Mbps | Lower the frame rate first to keep text and lines sharp |

Still images usually use less bandwidth. The 60 fps option uses the same bandwidth budget. The host encodes the video once and sends a copy to each approved viewer, along with a single audio mix when sound is on. SeriousShot adjusts to the available upload capacity and viewer feedback. If bandwidth runs low, new requests may have to wait. They still need your approval when capacity returns. Existing connections can pause audio and video and resume automatically.

1. Open the [recording panel](#screen-recording), select an area, choose HDR or SDR and click **Start sharing**. System audio and the microphone start off. You can toggle each source before or during sharing. Click **Copy invitation** and send the invitation to the intended viewer through a private channel. It contains the host IP and a session key.
2. On the same local network, open **Settings → Cast**, paste the invitation, check your name and click **Connect**. The host sees your name and IP. Wait for the host to approve this connection.
3. The viewer list opens when someone requests access and closes shortly after you handle the last request. Click the viewer count to reopen the list or remove someone. Viewers can mute playback. Their choice persists when the host turns audio back on.
4. Use **Rejoin** to request access again while the same session is active. The app keeps the last successful invitation in memory. Each new connection needs approval.

Use the mouse wheel or pinch to zoom. Drag a zoomed image to pan. Choose **Fit** to see the entire image or **1:1** to view it at its original pixel size.

In full screen, move the pointer to the top edge of the picture and pause briefly to reveal the toolbar. It stays open while you use it and hides when you move away. On a Mac, you can also pause just below the menu bar. Press `Esc` to return to the window or click × to leave the session.

<img src="docs/images/cast-viewer-en-20270101-211901.png" alt="Full-screen viewer controls from left to right: Fit, 1:1, drag handle, HDR to SDR, mute, pin, collapse, exit full screen and leave the session" width="860">

This example shows an HDR stream with audio. The tone mapping and speaker controls appear when available.

System audio includes sounds from apps outside the shared region. Turning on the microphone selects the system default input. Once approved, new viewers may first see the most recent frame from that same region. Their audio starts after approval.

Sharing does not save a video. Stop it from the orange toolbar. A session without viewers ends after ten minutes. Allow local network access only on a network you trust.

## Capture and format choices

macOS 26 can save [HDR screenshots as HEIF](https://support.apple.com/en-au/102646) on supported Macs. SeriousShot offers PNG and Ultra HDR JPEG for workflows that already use those formats. On Windows it also offers those formats for HDR workflows that use JXR (JPEG XR).

For SDR, SeriousShot converts pixels to standard Display P3 and embeds the matching matrix-shaper ICC profile. A color-managed viewer can interpret the pixels using the embedded profile.

HDR rendering depends on your display, system, and viewer. HDR PNG requires PQ support. Ultra HDR JPEG requires a gain-map-aware viewer for HDR playback, and ordinary JPEG viewers can display the SDR base image.

## Capture and annotate

Press the capture shortcut (`Ctrl+Shift+2` on Windows or `Command+Shift+2` on macOS by default) and drag to select a region. To capture a window, hover over it until the outline snaps into place, then click. This also works on the SeriousShot Settings window.

Add rectangles, ellipses, lines, arrows, text, or freehand strokes in seven colors. Move or resize annotations, change their color or thickness, and undo or redo edits. To rotate a rectangle or ellipse, press `A`, select the shape and drag just outside its bounding box.

With Rectangle, Ellipse, Line or Arrow active, drag an existing annotation to move it. Click once to select it or click empty space to clear the selection. The drawing tool stays active. To start a new shape on top of an existing one, hold `⌥ Option` on Mac or `Alt` on Windows before dragging.

With Text active, click empty space to add text or drag to size the text box. Drag existing text to move it, or click once to select it and again to edit. While editing, drag to select characters. If you use an input method, finish choosing the characters before pressing `Enter` to confirm the text.

Press `Esc` to cancel the current action, such as composing text with an input method, editing a text box, or dragging an annotation. If a blue outline remains, press `Esc` again to clear it. When nothing is active or selected, `Esc` exits capture even if the Text tool is still selected.

<img src="docs/images/annotation-toolbar-20261231-173835.png" alt="Brush selected with a seven-color palette and stroke width above the annotation, undo, redo, analysis, save, copy and pin controls" width="700">

Click the green chart icon to **Analyze** or the pushpin to **Pin screenshot**. You can also save, choose Save As, or copy. By default, press `Enter` outside the text editor to copy the screenshot. With a shape tool active, you can also double-click empty space inside the selection to copy.

### Multi-display capture and shortcuts

Drag one rectangle across displays to capture a single image with the desktop layout intact. When pixel densities differ, SeriousShot enlarges the less dense areas to preserve detail on the denser displays. JPEG and Ultra HDR JPEG support up to 24,576 pixels on either axis. After opening the recording panel, move to any display. Pressing the mouse button to draw a rectangle or select a window chooses that display. The area stops at its edges, even if you drag onto another display.

Press `R` to select the last capture region. Press again to cycle through the five most recent regions across all displays. History stores region boundaries and the display information needed to restore them. It does not save screen content or annotations. Use `Shift+R` to retrace your steps. If a display is disconnected, SeriousShot restores the connected part of a region and skips layouts that break into separate pieces or meet only at a corner. Annotations that extend beyond a recalled region disappear until they fit again. Check any redactions before copying or saving.

Press `A` for the selection pointer. Keys `1` through `6` select rectangle, ellipse, line, arrow, text, and brush in that order. Hover over a toolbar button to see its current shortcut.

After saving an image or video, hover over the notification to keep it visible. Moving away restarts the 1.5-second timer. Click **Open Folder** to select the saved file in Finder or File Explorer.

### Capture magnifier

The magnifier follows your pointer before you select a region and while you drag or adjust the selection. Its crosshair marks one pixel in the frozen capture. The top left shows physical pixel coordinates on the current display. The top right shows the zoom level. The magnifier hides when you finish selecting and start annotating.

<img src="docs/images/magnifier-en-20261231-174018.png" alt="The 8× magnifier over the SeriousShot icon, with the crosshair on pixel (32, 32) and linear P3 and YRGB readings below" width="260">

The magnifier is on by default at **8×**. **Linear P3 · EDR** shows the source RGB values. **Linear YRGB / nit · P3** uses the analysis reference white. At the default 203 nit reference white, the green channel shown above reads 0.0720, or about 14.62 nits. These values describe the image signal. Measuring the light emitted by your screen requires a meter.

In **Settings → Analysis → Capture magnifier**, choose 4×, 8×, 12×, or 16×. Combine any of 13 reading groups, including sRGB, BT.2020-PQ, Lab D65, ITP, and ICtCp. SDR-only readings show `--` for HDR pixels.

## Screen recording

1. **Select an area.** Press the recording shortcut (`Ctrl+Shift+9` on Windows or `Command+Shift+9` on macOS by default), or choose **Open recording panel** from the SeriousShot icon in the Windows system tray or macOS menu bar. Drag to select an area, or hover over a window and click when the red outline snaps to it. The recording area stays fixed on screen once recording starts.
2. **Choose a mode.** Select **HDR · BT.2020-PQ** or **SDR (clipped)** on the toolbar. HDR is the initial default when both modes are available. SeriousShot remembers the last mode you explicitly selected. When the selected display is in SDR mode, HDR is grayed out and marked with a prohibition symbol. An automatic switch to SDR preserves your preference.
3. **Choose audio sources.** System audio and the microphone start off. Use the speaker and microphone buttons before recording, during recording, or while paused. A slash means the source is off. Five segments show the level of each active source. Audio from preview and pauses stays out of the file.
4. **Start and stop.** Click **Start recording** or press the recording shortcut again. While the toolbar says **Waiting**, click **×** or press `Esc` to cancel. You can pause and resume during recording. Click **Stop and save** or press the shortcut again to finish. SeriousShot saves a hardware-encoded H.265 MP4 in the `Recordings` subfolder of your default save folder.

In **Settings → Recording**, check the full save path, change the shortcut, or adjust quality and chroma preferences. The default is 4:2:0. If you choose **Prefer 4:4:4** and it is unavailable for a recording, SeriousShot lets you know and tries 4:2:0. The SDR gamut defaults to BT.709 (BT.709-sRGB). You can choose Display P3 (P3-sRGB) instead. Your choice persists across restarts. Set the frame rate limit to 30, 60, or 120 fps. Actual frame rate depends on how often the screen changes and how fast the hardware can process it.

<img src="docs/images/settings-recording-en-20261231-173908.png" alt="Recording settings on macOS with shortcut, chroma, frame rate, quality, gamut and recording folder" width="860">

### Audio tracks and meters

Selecting both sources saves three tracks named `Mix`, `System`, and `Microphone`. The file marks `Mix` as the default. Some Windows players select `System` first. Switch to `Mix` to hear both sources.

The tracks reflect the sources you actually turned on while recording. With both sources off throughout, the file contains only video. Using one source adds its track. Using both adds all three tracks, even if the sources were on at different times. A track is silent before you turn it on and whenever it is off or unavailable. An active but quiet source still counts. Previewing a source, using it only during a pause or waiting for permission adds no track.

If one source fails, the video and the other source keep recording. Check the message on the affected button and click to retry when ready. If the microphone disconnects, the app will not switch devices automatically. Choose the default input in system settings, then turn the microphone back on.

### Windows recording requirements and limitations

The GPU connected to the selected display must support hardware H.265 encoding for the chosen format. SeriousShot supports NVIDIA NVENC and AMD AMF. It does not switch GPUs automatically. Intel Quick Sync Video support is experimental and requires a driver with a oneVPL 2.x hardware runtime. Intel uses 4:2:0 with 8-bit SDR or 10-bit HDR. HDR requires HEVC Main 10. A recording stopped unexpectedly on one Intel system running an earlier release candidate. The cause is still unknown.

To record HDR, first enable HDR for the selected display in Windows and show HDR content. On Windows 11, SeriousShot can hide the system capture border with permission. Recording still works without that permission. Very short sounds at the start of a Windows recording may be lost. Start recording before playing an opening sound effect.

## Pin a screenshot and recover from a capture failure

Pin multiple screenshots to the desktop. New windows stay above ordinary windows by default, even when you switch apps. Pan or zoom each image, fit it to the window, or view it at 1:1. You can copy, save, or open it in the Analyzer. The arrow next to Save offers Save As. Collapse a window to a thumbnail and hover over it to preview the screenshot.

Use a Mac trackpad or a Windows Precision Touchpad to pan with two fingers or pinch to zoom around the pointer. Lift your fingers to switch gestures. If you pan too far, the image springs back along the affected axis. With system animations disabled, it returns immediately.

Use the mouse wheel to zoom. Drag with the left mouse button to move the window when the whole image fits, or to pan when part of the image extends beyond the window.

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

Choose **Analyze** on the capture toolbar or **Open in Analyzer** in a pinned window. The upper left shows the source and readings, with pinned swatches below. Toggle the three scopes on the right independently. Drag the dividers to resize panels, or zoom and pan within a scope.

![Analyzer showing a rectangular mask, hover and mask readings, two paired swatches, a waveform, an RGB histogram and a Lab vectorscope](docs/images/analyzer-en-20261231-173908.png)

### Sample and compare colors

1. **Pin a sample.** Select the eyedropper. Use the arrow beside it to choose one of six sample sizes from 1×1 to 101×101 pixels and select the readings to show. Click the source to pin a sample. In the example, `#1` is a single pixel and `#2` is the average of a 31×31 area.
2. **Move or copy a sample.** With the eyedropper active, drag a pin, box edge, or number. The sample keeps its number and pairings. Use the copy button on a swatch to copy its readings.
3. **Compare colors.** Drag **Δ** from the first swatch to the second, or click **Δ** on each in order. The comparison at the bottom of the second card shows the total color difference, ΔE00 for SDR or ΔE_ITP for HDR. The next row shows ΔL (SDR lightness) or ΔI (HDR intensity), ΔH (hue), and ΔC (chroma). Signs indicate the direction from the first sample to the second. The signed angle beside ΔH reads (—) when either color is near neutral.

Use **Analysis Mask** to draw a rectangle or ellipse around the area to analyze. Below the source, the hover readings and mask mean share channel columns and show four decimal places. The hover sample includes only pixels inside the mask. The mask mean covers the whole mask. Pinned samples keep their own sampling areas.

### Inspect scopes and export

- **Waveform and Parade.** Inspect Y′ in SDR, I in HDR, or the individual RGB channels across the image. Add reference lines to check highlights and shadows.
- **Histogram.** View Y′ or I, RGB, and hue distributions. HDR working spaces also offer Adobe-style views that separate SDR and HDR ranges.
- **Vectorscope.** View Y′CbCr in either mode, Lab D65 a\*b\* in SDR, or the ITP T–P plane in HDR. The plot shows the working-gamut boundary. Both Lab axes mark −128 and +127.
- **False Color.** Inspect exposure without changing the data used by the other scopes.

In **Working Space**, choose sRGB / sRGB or Display P3 / sRGB for SDR, or Display P3 / PQ or BT.2020 / PQ for HDR. Set the reference white to 100 or 203 nits and adjust Blur. Type a value from 0.1 to 3 in **Gain** and press Enter to adjust the trace intensity of Waveform, Parade, and Vectorscope only.

Use the arrows beside the save and copy buttons at the top right to choose **Original** or **Analysis**. The analysis image supports HDR and includes visible pinned samples and color comparisons. It omits temporary hover markers.

## Settings

These screenshots show Settings on macOS. [Recording](#screen-recording) and [Cast](#lan-casting) have separate tabs. At the bottom you can check for updates, enable verbose logging, or open the log folder.

In **General → Capture and output**, set **PQ HDR reference white** to 100 or 203 nits. The default is 203 nits. This setting applies to HDR PNGs, HDR recordings, and HDR casts. The Analyzer and capture magnifier use a separate analysis reference white. In General, you can also choose whether to launch at login and where to save files.

<img src="docs/images/settings-general-en-20261231-173908.png" alt="General settings with PQ HDR reference white, launch at login, and save folder" width="860">

The interface supports Simplified Chinese and English. Until you choose a language, SeriousShot uses Simplified Chinese for Chinese system languages and English for all other languages. Choose **中** or **EN** at the top right of Settings to save your preference. Click the restart message beside the buttons and confirm to restart the app and apply the language.

**Launch at login** is off by default. When enabled, SeriousShot starts in the Windows notification area or macOS menu bar with both shortcuts ready. Opening the app manually shows Settings. Quitting preserves the next-login preference. If Windows has disabled the startup entry, turn SeriousShot on in Windows **Settings → Apps → Startup**. The checkbox refreshes when you return to the app.

In **Screenshot**, choose a capture shortcut, the actions for Enter and double-click, and the output format. Set HDR precision for PNG or image quality for JPEG. Changes take effect immediately.

<img src="docs/images/settings-screenshot-en-20261231-173908.png" alt="Screenshot shortcut, completion actions, output format, and HDR PNG settings" width="860">

In **Analysis**, set the capture magnifier, default readings, HDR and SDR working spaces, reference white, Blur, and the sample area and readings for the Analyzer eyedropper. The magnifier and the Analyzer eyedropper have separate default readings.

<img src="docs/images/settings-analysis-en-20261231-173908.png" alt="Analysis settings for the capture magnifier, working spaces, reference white, and Analyzer eyedropper" width="860">

In **Pinned**, set whether new windows stay on top and their initial short edge. Choose 450 to 800 DIP, with 500 DIP as the default. DIP are logical pixels that follow display scaling. You can still adjust each window after opening it.

<img src="docs/images/settings-pinned-en-20261231-173908.png" alt="Pinned settings with always-on-top and default short edge" width="860">

## Getting started

### Windows

Download the [Windows x64 ZIP for 0.3.1](https://github.com/OverDriveHuang/SeriousShot/releases/tag/v0.3.1). Quit the previous version, extract the entire ZIP to a writable folder, and run `SeriousShot.exe`. The app and updater are unsigned.

### macOS

Download the [macOS arm64 DMG for 0.3.1](https://github.com/OverDriveHuang/SeriousShot/releases/tag/v0.3.1). It requires an Apple silicon Mac running macOS 15.5 or later.

1. Open the DMG and drag **SeriousShot.app** into **Applications**.
2. Launch SeriousShot from Applications and set the capture shortcut and output format.
3. Press the capture shortcut. When prompted, allow SeriousShot in **System Settings → Privacy & Security → Screen & System Audio Recording**. Some macOS versions call this **Screen Recording**. Follow any system prompt to quit and reopen the app.
4. Press the shortcut again, select an area, and add any annotations. Copy or save the result, or open the Analyzer.

**Updating from 0.2.8 or earlier?** Replace the app manually once to install 0.3.1. Versions 0.1.5 and later can download the installer from Settings. For older versions, download the DMG from the releases page. Quit the old app, drag the new one to Applications, and choose **Replace**. If you have several copies, check which one you launch.

Starting with 0.2.9, SeriousShot downloads and verifies the full installer in the background. Choose **Install and Restart** to let Sparkle update the app in place and reopen it. Choose **Later** or close the prompt to keep this version, even when you quit. Finish any recording or other active work first. macOS may ask for permission. If installation fails, check for updates again or download the full DMG from the releases page.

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
.\SeriousShot.exe --capture --display $id
.\SeriousShot.exe --capture 100 80 900 680
```

On macOS, grant screen recording access in the app before running `--list-displays` or `--capture`. Run the executable inside the app bundle.

```sh
/Applications/SeriousShot.app/Contents/MacOS/SeriousShot --help
/Applications/SeriousShot.app/Contents/MacOS/SeriousShot --list-displays
/Applications/SeriousShot.app/Contents/MacOS/SeriousShot --capture
```

`--list-displays` prints display IDs, the primary display flag, and desktop coordinates and dimensions in logical points. `--capture` defaults to the primary display. Use `--display ID` to select another display and optionally append `x1 y1 x2 y2` for a rectangle. Coordinates increase to the right and down. A display to the left of or above the primary display can have negative coordinates. Only the portion inside the target display is captured. The command fails if the rectangle does not intersect that display.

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

Some Windows 10 systems can produce captures that are too bright, dark, or washed out. On affected Windows 10 21H2 systems, capture values were approximately twice the expected linear values. If this happens, enable **Win 10 brightness fix** in **Settings → General → Capture and output**. It is off by default and applies to new screenshots, recordings, and casts. You can adjust scRGB gain (0–3, default 0.5) and choose whether to skip SDRWhiteLevel normalization for HDR capture independently. The tested Windows 11 systems did not need this setting.

## Development and feedback

See the [build instructions](docs/BUILDING.md) to build from source. When reporting a problem, include the OS version, whether the display is built in or external, the HDR setting, and steps to reproduce. Remove private information from screenshots before sharing them.

## License

SeriousShot’s own source code is available under the [MIT License](LICENSE). Copyright (c) 2026 OverDrive. Modification, distribution, and commercial use are permitted under the license, with the copyright and license notices retained.

Third-party components have their own licenses. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

The cast module includes modified Moonlight code under GPLv3. Both viewers use FFmpeg shared libraries under LGPL 2.1 or later. [Cast component sources and build instructions](https://github.com/OverDriveHuang/SeriousShot/releases/download/v0.3.1/SeriousShot-0.3.1-cast-sources.tar.xz).
