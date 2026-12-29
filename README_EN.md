# BlurGuard for OBS Studio

[Русский](README.md) · English · [Releases](https://github.com/EgorMak1/obs-blurguard/releases)

BlurGuard is a Windows OBS Studio effect filter. It analyzes a selected window or display with NudeNet and blurs the full capture when it detects nudity. Separate scene sources such as your microphone, webcam and overlays can continue independently. The analysis runs locally using ONNX Runtime and DirectML.

## Requirements

- Windows 11 x64 and OBS Studio 33.0.3.
- Direct3D 11 and a DirectML-capable GPU. The tested configuration uses SDR and 1080p60.
- Verified NudeNet model files. 320n is the default for new filters. 640m has a larger model input and uses more compute.

## Installation

- **EXE.** Close OBS, run the matching BlurGuard installer and select your OBS folder. Select portable mode when installing into a portable copy. Supply verified local model files or allow the installer to retrieve them.
- **ZIP.** Close OBS and extract the package into the portable OBS `plugins` directory or the system `%ProgramData%/obs-studio/plugins` directory. Put verified model files under `obs-censor/data/models`. The module directory keeps its original name for compatibility. See [model sources and checksums](docs/model.md).
- **Upgrade or remove.** Use the same installer to update or uninstall. Disable the filter in OBS before removing it so it can restore a sync offset it owns. Then close OBS. For a manual installation, remove the module directory after closing OBS.

## Setup

1. Add a Window Capture or Display Capture and add **BlurGuard** as its effect filter.
2. Select a model and set blur strength. The default is 50%. The hotkey uses the saved setting. At 0%, detected content remains visible.
3. Use **Add Existing** to reuse one filtered capture in another scene. Add the webcam and overlays as separate sources and check that no separate copy of the same capture bypasses the filter.
4. Choose the movie audio source in advanced settings. Use a single application audio capture path. The current version uses OBS's audio sync offset. Verify A/V sync in a saved local recording and leave the general streaming delay disabled for this purpose.
5. Assign the manual coverage hotkey in OBS under **Settings → Hotkeys**.

Advanced controls include detection sensitivity, how long blur stays on after detection, how far it starts before detection when frames are available, and whether exposed male breasts are covered.

## Limitations

Detection can miss scenes or produce false positives. Check the filter in a short local recording before going live. An unloaded or disabled filter leaves the capture unprotected. Version 0.4.1-beta.1 addresses an OBS 33.0.3 offset issue when attaching to an application that is already playing audio. Verify A/V sync with your own capture devices and sources.

[Build instructions](docs/build.md) · [Third-party notices](docs/third-party.md) · [Changelog](CHANGELOG.md)
