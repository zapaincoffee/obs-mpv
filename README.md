# OBS MPV Source Plugin

![Build Status](https://img.shields.io/github/actions/workflow/status/zapaincoffee/obs-mpv/push.yaml?style=flat-square)
![Release](https://img.shields.io/github/v/release/zapaincoffee/obs-mpv?style=flat-square&color=blue)
![License](https://img.shields.io/github/license/zapaincoffee/obs-mpv?style=flat-square)

A powerful, high-performance media source plugin for OBS Studio powered by `libmpv`. This plugin offers superior format support, optional hardware decoding, and advanced playback controls compared to the standard VLC or Media Source.

## Key Features

*   **Advanced Format Support**: Leverages the power of `libmpv` to play almost any media format (MKV, MP4, MOV, AVI, etc.).
*   **Playlist Management**: Dedicated dock with a playlist table, drag-and-drop support, and detailed metadata.
*   **Auto-Match OBS FPS**: Automatically switch OBS global frame rate to match the currently playing video for perfectly smooth playback.
*   **Detailed Metadata**: View video FPS and audio channel count directly in the playlist.
*   **Smooth Transitions**: Fixed frame flickering/blackout issues when switching between files in a playlist.
*   **Cross-Platform**: Fully compatible with **Windows**, **macOS**, and **Linux**.
*   **Audio Flexibility**: Professional audio handling via FIFO/Named Pipes for low-latency synchronization.
*   **Subtitle Support**: Full support for internal and external subtitles with advanced styling settings.
*   **Consistent Picture Size**: Files of any resolution and aspect ratio are fitted to the OBS canvas (or fill it, or keep their own size; see *Picture Size* in the source properties).
*   **HDR to SDR**: HDR10 and HLG files are converted to SDR (BT.709) automatically. Highlights are rolled off instead of clipped.
*   **Phone videos and photos**: Files recorded in portrait are turned upright automatically, including HDR and the emergency still (JPEG).
*   **Hardware Decoding**: Used when available, with a fallback to software. It can be turned off in the source properties.

## Installation

### Windows
1. Close OBS and download the latest `windows-x64.zip` from the [Releases](https://github.com/zapaincoffee/obs-mpv/releases) page.
2. Extract it to `%ProgramData%\obs-studio\plugins`, so that the folder `obs-mpv-source` is directly inside `plugins`. `libmpv` is included.

### macOS
1. Download the `.pkg` installer from the [Releases](https://github.com/zapaincoffee/obs-mpv/releases) page.
2. Close OBS, run the installer and follow the instructions. An Apple Silicon Mac with macOS 15 or later is required; `libmpv` is included.
3. The package is not notarized by Apple. If macOS blocks it, allow it in **System Settings -> Privacy & Security -> Open Anyway**.

### Linux
1. Download the `.deb` package (built for Ubuntu 24.04 and OBS from the official PPA) or the source tarball.
2. Install it: `sudo apt install ./obs-mpv-source-*-x86_64-linux-gnu.deb`.

## Usage

1. Open OBS Studio.
2. Go to **View -> Docks -> MPV Controls and Playlist** to enable the control panel.
3. Add a new **MPV Source** to your scene.
4. Drag and drop files into the playlist, or use **Add**.

### Running a show

*   **Play next** puts the item in the green *Next* card on the screen. Leaving a film with more than a minute left has to be confirmed by a second press.
*   Double-click an item (or press **Set as next**) to choose what comes next. This never starts playback.
*   Stills and OBS scenes stay until *Play next*. Everything else continues with the next item. Change it with **Setup -> At end**.
*   **Add -> Switch to OBS scene** adds a step that switches OBS to one of your scenes, for example with a camera, a capture card or a browser. The next file switches back.
*   Each file has its own subtitle offset in **Setup -> Selected item**. The offset in **Subtitle style** is added to all files.
*   **Emergency still** pauses and covers the picture with the image chosen in Setup, or with black.
*   **Lock editing** protects the playlist, setup, seeking and *Stop* during the show.
*   Keyboard shortcuts for all of this are in **OBS Settings -> Hotkeys**, under the name of the source.
*   **Match OBS FPS to the file** changes the frame rate of OBS. OBS does not allow this while streaming, recording or using the virtual camera.

### Picture quality

*   Set **Picture Processing** in the source properties to *High quality scaling* when the computer is fast enough. It scales better, dithers 10-bit files and converts wide gamut colors.
*   Set the OBS canvas to the resolution of the projector, and the projector to a refresh rate that suits the film (24 Hz for 24 fps, 50 Hz for 25 fps).
*   The output is 8-bit SDR in BT.709. HDR files are converted; Dolby Vision without an HDR10 base layer (profile 5) is not supported.
*   HDR in 4K needs several times more processor time than SDR. Try it on the computer you will use.

### Several sources and scenes

Every MPV source has its own playlist, saved in the OBS scene collection. *Add Existing* (or *Paste (Reference)*) shows the same source, playlist and playback in another scene.

### Older computers

The defaults (hardware decoding when available, *Light* picture processing) are meant for them. Use a canvas of 1920x1080 or less. *High quality scaling* in the source properties needs a fast CPU.

## Building from Source

### Prerequisites
*   CMake (3.28+)
*   Qt 5 or Qt 6
*   libmpv development files
*   libobs development files

### Steps
```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
sudo cmake --install build
```

## Credits

Developed with passion for the open-source community.

**Open Stream via Gemini** 🤖

## License
GNU General Public License v2.0 or later.
