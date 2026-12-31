# BlurGuard for OBS Studio

[Русский](README.md) · English · [Releases](https://github.com/EgorMak1/obs-blurguard/releases)

BlurGuard is a Windows OBS Studio effect filter. It analyzes a selected window or display with NudeNet and blurs the full capture when it detects nudity. Separate scene sources such as your microphone, webcam and overlays can continue independently. The analysis runs locally using ONNX Runtime and DirectML.

## Requirements

- Windows 11 x64 and OBS Studio 33.0.3.
- Direct3D 11 and a DirectML-capable GPU. The tested configuration uses SDR and 1080p60.
- Verified NudeNet model files. 320n is the default for new filters. 640m has a larger model input and uses more compute.

## Update checks

Scroll to the installed version under **Docks → BlurGuard → Statistics** to check manually or disable startup checks. By default one background request retrieves up to 100 public releases from GitHub per OBS launch. GitHub sees your network address. No screen data, device details, settings or diagnostics are sent. Only stable versions are considered. Install betas manually. Offline use remains available.

**0.6.2-beta.1** can check for releases. In-plugin installer downloads are disabled until a publisher certificate is pinned. Update this beta manually with the EXE or ZIP. The plugin never exits OBS or launches an installer.

## BlurGuard dock

Open **Docks → BlurGuard** to see whether manual cover is enabled for the active scene and what the selected filter is showing. If there are multiple filters, choose a source from the list. The manual blur button and detection toggle use the same controls as the global BlurGuard hotkeys. Resuming detection affects filters set to automatic mode. **Statistics** shows the selected filter’s session counters and provides controls to record diagnostics, open their folder, save a report or reset the counters. OBS saves the dock layout.

### Preflight check

With the source visible in OBS, select its filter in the BlurGuard dock and choose **Check protection**. The report shows the filter and detector state, model file integrity, DirectML assignment, shader availability, video buffer and linked audio offset. Use a local recording to evaluate detection accuracy and actual audio sync.

Under **Statistics**, **Reset filter settings** restores the selected filter's defaults after confirmation. Set custom model paths and the audio source again if needed. Confirm model availability before returning to automatic protection.

## Installation

- **EXE.** Close OBS, run the BlurGuard installer and confirm the detected OBS folder. If the field is empty or you need a different copy, browse to the folder containing `bin/64bit/obs64.exe`. Check the portable option when installing into a portable copy. Supply verified local model files or allow the installer to retrieve them.
- **Offline.** Setup verifies 320n by default and offers 640m separately. If a model is unavailable you can finish without it. Select manual mode and use a blur hotkey. Automatic protection requires the selected model and blocks video when it is missing. Close OBS and run Setup again later to retry.
- **ZIP.** Close OBS. Move any previous module folder outside the plugins directory first, preserving its weights. Extract into the portable OBS `plugins` directory or the system `%ProgramData%/obs-studio/plugins` directory. Verify the path `obs-censor/obs-censor.dll`. For automatic mode, create `obs-censor/data/models`, copy verified 320n or 640m weights there and select the installed model in the filter. To roll back, restore the saved directory while OBS is closed. See [model sources and checksums](docs/model.md).
- **Upgrade or remove.** Use the same installer to update or uninstall. Disable the filter in OBS before removing it so it can restore a sync offset it owns. Then close OBS. For a manual installation, remove the module directory after closing OBS.

## Setup

1. Add a Window Capture or Display Capture and add **BlurGuard** as its effect filter.
2. Set blur strength. The default is 50%. New filters use 320n and start at 85 sensitivity. Existing 640m selections are preserved. If the selected model fails to load, its file field appears. At 0%, detected content remains visible.
3. Use **Add Existing** to reuse one filtered capture in another scene. Add the webcam and overlays as separate sources and check that no separate copy of the same capture bypasses the filter.
4. Choose the movie audio source in advanced settings. Use a single application audio capture path. Avoid duplicates through Desktop Audio or monitoring. Automatic detection adds 2000 ms to the selected source's offset (+80 becomes +2080 ms). Exactly +2000 ms is treated as existing compensation. Offsets outside the mixer's supported range are left unchanged. Blurring keeps audio playing.
5. **Manual mode needs no extra 2000 ms.** When the last linked automatic filter stops, BlurGuard restores the previous value unless you edited it. If you entered +2000 ms solely for BlurGuard, switch to manual mode and restore your original calibration (usually 0 ms) in Advanced Audio Properties. Adjust calibration with detection off. Leave the microphone, webcam and stream delay alone. Verify sync in a local recording.
5. In **Settings → Hotkeys**, scroll to the **BlurGuard** group and assign **Toggle manual blur in the active scene**. Clear any text left in the filter box. It covers sources with BlurGuard enabled in the current program scene. Press again to resume the configured modes. A preview-only scene is unaffected unless it shares the same source. The optional detection pause and manual command are also available under **Tools → BlurGuard**.

Advanced controls include detection sensitivity, how long blur stays on after detection, how far it starts before detection when frames are available, and whether exposed male breasts are covered.

## Limitations

To investigate performance, open the BlurGuard filter and select **Start diagnostics**. Reproduce the issue, then select **Stop diagnostics**. CSV logging is off by default. The local ZIP includes timing and resource CSVs, a JSON summary and a Russian Markdown report. Nothing is uploaded. [File locations and field descriptions (Russian)](docs/diagnostics.md).

BlurGuard follows the OBS interface language. Russian and English are supported. Other locales use English. The installer reads the selected OBS installation's language, falling back to the Windows display language when OBS has no saved preference. Native Windows dialog controls follow Windows.

Detection can miss scenes or produce false positives. Check the filter in a short local recording before going live. An unloaded or disabled filter leaves the capture unprotected. Version 0.4.1-beta.1 addresses an OBS 33.0.3 offset issue when attaching to an application that is already playing audio. Verify A/V sync with your own capture devices and sources.

[Build instructions](docs/build.md) · [Third-party notices](docs/third-party.md) · [Changelog](CHANGELOG.md)
