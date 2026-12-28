<div align="center">

# Konos

**A modern, Wayland-native desktop media player for videos, music, optical discs, and streams — built for [Omarchy](https://omarchy.org/).**

[![Stable Release](https://img.shields.io/badge/stable-v1.0.1-2ea043?style=flat-square)](https://github.com/ArchDaemon87/konos/releases/tag/v1.0.1)
[![Beta Release](https://img.shields.io/badge/beta-v2.0.0--beta.1-d29922?style=flat-square)](https://github.com/ArchDaemon87/konos/releases/tag/v2.0.0-beta.1)
[![Language](https://img.shields.io/badge/C%2B%2B17-Qt%206%20Widgets-00599C?style=flat-square)](CMakeLists.txt)
[![Platform](https://img.shields.io/badge/Linux-Wayland%20%7C%20Omarchy-1793D1?style=flat-square)](#omarchy--wayland-integration)
[![License](https://img.shields.io/badge/license-MIT-blue?style=flat-square)](LICENSE)

<br>

![Konos Media Player — Home Dashboard](docs/media/home-dashboard.jpg)

[Screenshots](#screenshots) · [Install](#installation-arch-linux--omarchy) · [Features](#features-konos-10-stable) · [Konos vs. VLC](#what-sets-konos-apart-from-vlc) · [Konos 2.0 Beta](#konos-20-beta-dev20) · [Dependencies](#dependencies) · [Building](#building-and-testing) · [Shortcuts](#keyboard-shortcuts)

</div>

---

## Installation (Arch Linux / Omarchy)

Pre-built `x86_64` Pacman packages (`.pkg.tar.zst`) and verified `PKGBUILD` recipes are published on [GitHub Releases](https://github.com/ArchDaemon87/konos/releases). `konos` (1.0 stable) and `konos-beta` (2.0 beta) cleanly swap with each other via `provides`/`conflicts`.

### Konos 1.0.1 (Stable — Recommended)

```sh
curl -fLO https://github.com/ArchDaemon87/konos/releases/download/v1.0.1/konos-1.0.1-1-x86_64.pkg.tar.zst
sudo pacman -U konos-1.0.1-1-x86_64.pkg.tar.zst
```

### Konos 2.0.0 Beta 1 (Zero-libVLC Testing Build)

```sh
curl -fLO https://github.com/ArchDaemon87/konos/releases/download/v2.0.0-beta.1/konos-beta-2.0.0beta1-1-x86_64.pkg.tar.zst
sudo pacman -U konos-beta-2.0.0beta1-1-x86_64.pkg.tar.zst
```

> **Build via `makepkg` (including `aarch64`):** Download the `PKGBUILD` attached to either the [`v1.0.1`](https://github.com/ArchDaemon87/konos/releases/tag/v1.0.1) or [`v2.0.0-beta.1`](https://github.com/ArchDaemon87/konos/releases/tag/v2.0.0-beta.1) release and run `makepkg -si`.
> **Local dev install note:** If you previously installed to `~/.local` via `cmake --install`, remove that copy (`xargs rm < build/install_manifest.txt`) so it does not shadow `/usr/bin/konos`.

---

## Overview

**Konos 1.0 (`v1.0.1` — Stable)** is the recommended production release on `main` and `release/1.0`. It pairs a custom C++17 / Qt 6 Widgets interface, a custom OpenGL 3.3 GPU video pipeline, and a WAL-mode SQLite media library with **libVLC 3** for battle-tested playback across local files, optical discs, and network streams.

**Konos 2.0 (`dev/2.0` — Beta)** is currently in active testing. It strips out **libVLC and every VLC plugin completely**, replacing them with Konos's own independent native playback engine built directly on **FFmpeg 9, VA-API, PipeWire, libass, libdvdnav, libbluray, and libcdio**.

The visual design was inspired by [Juxtopposed](https://www.youtube.com/@juxtopposed)'s [*I Redesigned VLC After 25 Years*](https://youtu.be/ERFeOgqk324). Konos is an independent project and is not affiliated with or endorsed by VideoLAN or Juxtopposed.

---

## Screenshots

### Music Visualizer & Spinning Vinyl
![Music playback with spinning vinyl and 60 FPS FFT visualizer](docs/media/music-visualizer.gif)

### Queue & Video Playback
![Queue management and native video playback](docs/media/queue-video-playback.gif)

### Library & Playback

| | |
| :---: | :---: |
| ![Videos Local Library with custom folder box art](docs/media/videos-box-art.jpg)<br><sub>**Videos → Local Library** with custom folder box art</sub> | ![Music Artists grid with floating Mini Player and Queue](docs/media/music-artists.jpg)<br><sub>**Music → Artists** with artist images, Queue, and floating Mini Player</sub> |
| ![Inline expandable album tracklist](docs/media/music-album-tracks.jpg)<br><sub>**Inline Album Tracklist** inside an artist's discography</sub> | ![Video player with seek-bar hover thumbnail preview](docs/media/video-seek-preview.jpg)<br><sub>**Seek-Bar Hover Preview** with compact Home sidebar and Queue</sub> |
| ![Video and disc playback](docs/media/video-playback.jpg)<br><sub>**Video & Disc Playback** with compact Series sidebar</sub> | ![Home Dashboard](docs/media/home-dashboard.jpg)<br><sub>**Home Dashboard** with Favorite Artists, Albums, Videos, Continue Watching & Listen Again</sub> |

<details>
<summary><strong>Quick Controls, Context Menu &amp; Mini Player</strong></summary>
<br>

| Audio Drawer | Subtitles Drawer | Playback Drawer |
| :---: | :---: | :---: |
| <img src="docs/media/quick-audio.png" alt="Audio Quick Settings" width="260"> | <img src="docs/media/quick-subtitles.png" alt="Subtitles Quick Settings" width="260"> | <img src="docs/media/quick-playback.png" alt="Playback Quick Settings" width="260"> |

| Right-Click Menu | Floating Mini Player |
| :---: | :---: |
| <img src="docs/media/context-menu.png" alt="Playback Context Menu" width="380"> | <img src="docs/media/mini-player.png" alt="Floating Mini Player" width="320"> |

</details>

---

## What Sets Konos Apart from VLC

| Capability | Classic VLC 3 | Konos 1.0 (Stable) | Konos 2.0 (Beta · `dev/2.0`) |
| :--- | :--- | :--- | :--- |
| **Interface & Design** | Legacy Qt 5 chrome, modal toolbars, manual menus | Modern C++17 / Qt 6 Widgets UI with sidebar navigation, overlay drawers, command-friendly workflows, and zero clutter | Same cohesive UI with lower latency and cleaner audio/video controls |
| **Desktop & Theme Integration** | Static system/custom skins | Native **Omarchy & Hyprland** integration: live `colors.toml` theming (dark & light with WCAG contrast), event-driven window rounding, `shell.toml` font scaling, XDG Portal dialogs, live i18n & RTL | Same native Omarchy integration, zero X11 dependencies |
| **GPU Video Pipeline** | Default memory/display path often falls back to CPU scaling or drops VA-API | Custom **OpenGL 3.3 Core** pipeline: planar `NV12` / 10-bit `P010` & `I0AL` / `I420` GPU YUV→RGB shaders, **Catmull-Rom** bicubic upscaling, **ACES** HDR-to-SDR tone mapping, double-buffered async PBO uploads | Native **FFmpeg 9 + VA-API** pipeline that **keeps GPU hardware decoding active even with styled ASS/SSA and bitmap subtitles enabled** |
| **Media Library** | Flat playlist / basic folder browser | Persistent **WAL-mode SQLite 3** library built for large collections: Home dashboard, Favorites, Continue Watching, Listen Again, Artists / Albums / Songs / Genres / Folders, live mounted-drive & disc detection | Same SQLite library with faster startup and deferred background probing |
| **Music Experience** | Bare audio view with basic cover | Toggleable **33⅓ RPM spinning vinyl** sleeve, toggleable **60 FPS radix-2 FFT visualizer** (`Spectrum`, `Mirror`, `Wave`) synced to your theme, waveform seek slider, tag/artwork editors, safe library removal vs. permanent drive deletion | **Zero-latency direct PipeWire PCM tap** feeding the 60 FPS FFT visualizer (no PulseAudio loopback capture needed) |
| **Subtitles** | Manual file loading & basic sync | Embedded & external SRT/VTT/ASS, visual **Subtitle Timeline**, fuzzy multi-folder auto-matching, built-in **OpenSubtitles.com** search & download | Native **libass** (with embedded MKV/MP4 fonts) + **PGS / VobSub** bitmap compositing in OpenGL without dropping VA-API |
| **Playback Engine** | libVLC 3 + ~30–100 plugin `.so` modules | libVLC 3 with a trimmed, targeted plugin set + custom GPU/FFmpeg/SQLite subsystems | **100% zero-libVLC** — independent native engine (FFmpeg 9, PipeWire 1.6, libass, libdvdnav, libbluray, libcdio) |

---

## Features (Konos 1.0 Stable)

### Video & GPU Rendering
- **Custom OpenGL 3.3 Core renderer** with zero-copy planar `NV12`, 10-bit `P010` / `I0AL`, and `I420` GPU YUV-to-RGB shaders.
- **High-quality scaling & HDR tone mapping:** Catmull-Rom bicubic upscaling, ACES filmic HDR-to-SDR tone mapping, and double-buffered asynchronous PBO texture uploads.
- **VA-API hardware acceleration** with automatic software fallback.
- **Real-time video controls:** aspect ratio cycling, cropping, rotation, horizontal/vertical flip, zoom, deinterlacing, and live color grading (hue, brightness, contrast, saturation, gamma).
- **Precision playback tools:** A–B loop, variable playback speed (`0.25×`–`4.0×`), seek-bar hover thumbnail previews, frame snapshots, live stream/video recording, and built-in **VA-API / CPU FFmpeg conversion & streaming**.
- **Per-show presets:** automatically remember preferred audio language, subtitle track, and timing offsets per series.

### Music & Audio Experience
- **Large-library SQLite 3 music index** (WAL mode) with instant search and natural collation across **Artists**, **Albums**, **Songs**, **Genres**, and **Folders**.
- **Now-playing presentation:** toggleable **33⅓ RPM spinning vinyl** record animation behind the album sleeve, clickable title/album/artist links, and a **waveform seek slider**.
- **Native 60 FPS FFT audio visualizer:** toggleable real-time radix-2 FFT visualizer with **Spectrum**, **Mirror**, and **Wave** modes rising cleanly from the bottom bar in your active theme's accent palette.
- **Full audio DSP & effects:** 10-band ISO graphic equalizer with built-in presets, dynamic range compressor, stereo widener, headphone crossfeed, room spatializer, ReplayGain, stereo channel modes, and live audio delay.
- **Library & tag management:** built-in metadata tag editor (via TagLib), custom album cover & artist image pickers, online artwork lookup, and distinct **Remove from Library** (non-destructive) vs. **Delete Permanently** (highlighted in red, with empty-folder cleanup) actions for songs, albums, and entire artists.

### Library, Discovery & Organization
- **Home dashboard:** Favorite Artists, Favorite Albums, Favorite Videos, Continue Watching (with resume position), Listen Again, and Frequently Visited Folders.
- **Collapsible Videos sidebar:** quick access to your **Local Library** (with automatic & custom folder box art and non-destructive item removal), live hot-plugged **Mounted Drives** (USBs and external storage), and inserted optical **Disks**.
- **Right-hand player panel:** **Queue** (reorderable, shuffle, repeat, save playlist), **Bookmarks**, and **Chapters**, plus a floating **Mini Player** when browsing the library.
- **Profiles:** switchable workspaces (**Movies**, **Shows**, **Music**, **Work**) with isolated playback, audio/video effects, and interface preferences.

### Subtitles
- Full parsing and playback for **SRT**, **WebVTT**, and **SSA/ASS** tracks (both embedded and external).
- **Visual Subtitle Timeline** for jumping between cues and dialing in subtitle sync/delay.
- Configurable **fuzzy auto-matching** across video folders, `Subtitles/` / `Subs/` subdirectories, and custom paths.
- Integrated **OpenSubtitles.com** search and one-click download paired per file, folder, or play queue.

### Optical Discs, Network & Capture
- **Optical media:** DVD (with interactive menus, titles, chapters, and audio/subtitle switching), Blu-ray, and Audio CD playback.
- **Network & streaming:** HTTP/HTTPS/HLS/DASH/RTSP streams, open from clipboard, RSS/Atom podcast & radio feeds, local network shares (SMB, SFTP, mDNS), and Chromecast output (Konos 1.0).
- **Capture devices:** Video4Linux2 (`v4l2://`) and PipeWire/PulseAudio input capture.

### Omarchy & Wayland Integration
- **Live Omarchy theme:** tracks `~/.local/state/omarchy/current/theme/colors.toml` in real time across light and dark themes with WCAG-verified accent foreground contrast and automatic fallback outside Omarchy.
- **Hyprland & shell integration:** follows Hyprland's `decoration:rounding` via `hyprctl` and Hyprland's event socket (`configreloaded>>` — event-driven, zero polling) and reads `[font] base-size` from `~/.config/omarchy/shell.toml`.
- **Live language & RTL support:** follows `~/.config/omarchy/language` with compiled-in JSON catalogs (`src/i18n/`: English, Danish, Arabic), locale-aware formatting, and right-to-left layout mirroring.
- **Native desktop plumbing:** routes all open/save/folder dialogs through `org.freedesktop.portal.FileChooser` (D-Bus), exports **MPRIS2** (`org.mpris.MediaPlayer2.konos`) for media keys and desktop panels, and provides screen-reader accessibility names across the UI.

---

## Konos 2.0 Beta (`dev/2.0`)

> **Status: Active Beta Testing** — Konos 2.0 lives on the [`dev/2.0`](https://github.com/ArchDaemon87/konos/tree/dev/2.0) branch while `main` and `release/1.0` remain untouched on stable **`v1.0.1`** as a fallback. Expect active polish and testing updates until 2.0 graduates to `main`.

Konos 2.0 completes the transition from a VLC overhaul into a **100% independent media player** with **zero `libvlc` linkage and zero VLC plugin dependencies**.

### What Was Stripped & Replaced

| Subsystem | Removed from Konos 1.0 (VLC) | Replaced with in Konos 2.0 (Native) |
| :--- | :--- | :--- |
| **Audio Playback & Output** | `libvlc`, `vlc-plugin-pulse`, `vlc-plugin-alsa` | `NativeAudioPlayer` + `PipeWireOut` — **FFmpeg 9** decode/resample directly into **PipeWire 1.6** with a lock-free SPSC ring buffer, hardware-delay sample clock, click-free pause/seek ramps, ReplayGain / Opus R128, and ICY stream metadata |
| **Audio DSP & Time-Stretch** | `libvlc` internal audio filter chain & `vlcvars` private plugin header hacks | `NativeAudioDsp` — live **FFmpeg `libavfilter`** graph (10-band ISO EQ, dynamic compressor, stereo widener, `bs2b` headphone crossfeed, room spatializer, `dynaudnorm` loudness normalization, and pitch-preserving `atempo` speed changes **without restarting playback**) |
| **Visualizer Audio Feed** | Direct `libpulse` monitor loopback capture thread (~250 lines) | **Direct in-process PipeWire PCM tap** — zero loopback latency, zero extra audio server connection, and `libpulse` removed from build dependencies |
| **Video Demux, Decode & Streams** | `libvlc`, `vlc-plugin-ffmpeg`, `vlc-plugin-dav1d`, `vlc-plugin-matroska`, `vlc-plugin-flac/opus/vorbis/ogg` | `NativeVideoPlayer` — multi-threaded **FFmpeg 9** demux/decode + **VA-API** hardware acceleration (`NV12`, 10-bit `P010`/`I0AL`, `I420`), automatic software fallback, on-demand `yadif` deinterlacing, live track switching, container chapters, HLS/DASH/RTSP/radio streams, `libavdevice` (`v4l2`/`pulse`) capture, and **zero-reencode live MPEG-TS recording** |
| **Subtitles & Bitmap Overlays** | `vlc-plugin-ass`, `vlc-plugin-freetype` (forced software video decode whenever subtitles were shown) | `NativeSubtitleRenderer` — native **`libass`** (styled ASS/SSA with embedded MKV/MP4 fonts) + **Blu-ray PGS** & **DVD VobSub** bitmap overlays composited directly in OpenGL **while keeping VA-API hardware decode active** |
| **Optical Discs** | `vlc-plugin-dvd`, `vlc-plugin-bluray`, `vlc-plugin-cddb` | `NativeDiscPlayer` — **`libdvdnav` + `libdvdread`** (interactive DVD menus, `btn_colit` SPU theming, titles/chapters), **`libbluray`** (titles/chapters/streams), and **`libcdio` + `libcdio_paranoia`** (Audio CD playback) |

### Key Benefits in Konos 2.0 Beta
- **Zero VLC footprint:** drops `libvlc`, `libvlccore`, `vlcvars`, `libpulse`, and all ~18 VLC plugin packages from both build and runtime.
- **Hardware decoding stays on with subtitles:** styled ASS/SSA, PGS, and VobSub tracks composite directly over VA-API frames in OpenGL.
- **Instant DSP & visualizer response:** live `libavfilter` DSP updates without restarting playback, plus a direct PCM tap driving the 60 FPS FFT visualizer with zero audio-server loopback lag.
- **Clean, verified core:** compiles with `-Wall -Wextra` at zero warnings and ships with **84 passing headless unit tests**.

### Trying the 2.0 Beta

Install the pre-built Pacman package from the [`v2.0.0-beta.1`](https://github.com/ArchDaemon87/konos/releases/tag/v2.0.0-beta.1) release:

```sh
curl -fLO https://github.com/ArchDaemon87/konos/releases/download/v2.0.0-beta.1/konos-beta-2.0.0beta1-1-x86_64.pkg.tar.zst
sudo pacman -U konos-beta-2.0.0beta1-1-x86_64.pkg.tar.zst
```

Or build directly from `dev/2.0`:

```sh
git clone https://github.com/ArchDaemon87/konos.git
cd konos
git checkout dev/2.0
./bin/build
./bin/test
cmake --install build --prefix ~/.local
```

---

## Dependencies

### Konos 1.0 (Stable — `main` / `v1.0.1`)

| Category | Packages (Arch Linux / Omarchy) | Purpose |
| :--- | :--- | :--- |
| **Build Toolchain** | `base-devel`, `cmake` (≥ 3.21), `pkgconf` | C++17 compiler, CMake build system, pkg-config discovery |
| **UI & Wayland** | `qt6-base` (≥ 6.8), `qt6-svg`, `qt6-wayland`, `hicolor-icon-theme`, `xdg-desktop-portal` | Qt 6 Widgets/OpenGLWidgets/DBus/Network, SVG icons, Wayland integration, native file portals |
| **Playback Engine** | `libvlc`, `vlc-plugins-base`, `vlc-plugin-ffmpeg`, `vlc-plugin-dav1d`, `vlc-plugin-matroska`, `vlc-plugin-flac`, `vlc-plugin-opus`, `vlc-plugin-vorbis`, `vlc-plugin-ogg`, `vlc-plugin-pulse`, `vlc-plugin-alsa`, `vlc-plugin-ass`, `vlc-plugin-freetype`, `vlc-plugin-dvd`, `vlc-plugin-bluray`, `vlc-plugin-cddb`, `vlc-plugin-smb`, `vlc-plugin-sftp`, `vlc-plugin-chromecast`, `vlc-plugin-mdns` | libVLC 3 core and curated codec, audio, subtitle, disc, network, and casting plugins |
| **Media, Library & Audio** | `ffmpeg`, `sqlite`, `taglib`, `libpulse` | FFmpeg thumbnailing/waveforms/conversion, WAL-mode SQLite library, TagLib metadata, PulseAudio monitor capture for 60 FPS FFT visualizer |
| **Optional Runtime** | `libdvdcss`, `libva-intel-driver` / `intel-media-driver` / `libva-mesa-driver`, `vlc-plugin-x264`, `vlc-plugin-zvbi` | CSS-encrypted DVDs, VA-API hardware acceleration, x264 streaming, teletext |

```sh
# Arch Linux / Omarchy — Konos 1.0 (Stable)
sudo pacman -S --needed base-devel cmake pkgconf qt6-base qt6-svg qt6-wayland \
  ffmpeg libvlc libpulse sqlite taglib hicolor-icon-theme xdg-desktop-portal \
  vlc-plugins-base vlc-plugin-ffmpeg vlc-plugin-dav1d vlc-plugin-matroska \
  vlc-plugin-flac vlc-plugin-opus vlc-plugin-vorbis vlc-plugin-ogg \
  vlc-plugin-pulse vlc-plugin-alsa vlc-plugin-ass vlc-plugin-freetype \
  vlc-plugin-dvd vlc-plugin-bluray vlc-plugin-cddb \
  vlc-plugin-smb vlc-plugin-sftp vlc-plugin-chromecast vlc-plugin-mdns
```

### Konos 2.0 (Beta — `dev/2.0`)

| Category | Packages (Arch Linux / Omarchy) | Purpose |
| :--- | :--- | :--- |
| **Build Toolchain** | `base-devel`, `cmake` (≥ 3.21), `pkgconf` | C++17 compiler, CMake build system, pkg-config discovery |
| **UI & Wayland** | `qt6-base` (≥ 6.8), `qt6-svg`, `qt6-wayland`, `hicolor-icon-theme`, `xdg-desktop-portal` | Qt 6 Widgets/OpenGLWidgets/DBus/Network, SVG icons, Wayland integration, native file portals |
| **Native Playback & Audio** | `ffmpeg`, `pipewire`, `libass` | FFmpeg 9 (`libavformat`, `libavcodec`, `libavfilter`, `libavutil`, `libavdevice`, `libswresample`, `libswscale`), PipeWire 1.6 audio output, libass styled subtitle renderer |
| **Optical Discs** | `libdvdnav`, `libdvdread`, `libbluray`, `libcdio`, `libcdio-paranoia` | Interactive DVD menus, Blu-ray playback, and Audio CD playback |
| **Library & Metadata** | `sqlite`, `taglib` | Persistent WAL-mode SQLite database and audio tag reading/editing |
| **Optional Runtime** | `libdvdcss`, `libva-intel-driver` / `intel-media-driver` / `libva-mesa-driver` | CSS-encrypted DVDs and VA-API GPU hardware decoding |

```sh
# Arch Linux / Omarchy — Konos 2.0 (Beta · dev/2.0)
sudo pacman -S --needed base-devel cmake pkgconf qt6-base qt6-svg qt6-wayland \
  ffmpeg pipewire libass libdvdnav libdvdread libbluray libcdio libcdio-paranoia \
  sqlite taglib hicolor-icon-theme xdg-desktop-portal
```

---

## Building and Testing

```sh
./bin/build
./bin/test
cmake --install build --prefix ~/.local
```

- `./bin/build` compiles a hardened, LTO-optimized Release build with `-Wall -Wextra`.
- `./bin/test` runs the headless QtTest suite under `QT_QPA_PLATFORM=offscreen` (pass `-V` for verbose output).
- `cmake --install build --prefix ~/.local` installs the `konos` binary, `konos.desktop`, `konos.svg`, and licenses into `~/.local` so Konos appears in the Omarchy app launcher (`Super + Space`). If you later install from `omarchy-pkgs`, remove the local copy with `xargs rm < build/install_manifest.txt`.

---

## Keyboard Shortcuts

Every shortcut can be viewed and customized in-app by pressing `?` (or via the menu → **Keyboard Shortcuts**).

| Key | Action |
| :--- | :--- |
| `?` | Show keyboard shortcuts |
| `Space` | Play / pause |
| `S` | Stop playback |
| `P` / `N` | Previous / next item (or chapter on discs) |
| `←` / `→` | Seek back / forward (or navigate DVD menu) |
| `Ctrl+←` / `Ctrl+→` | Jump back / forward 1 minute |
| `↑` / `↓` | Volume up / down (or navigate DVD menu) |
| `Enter` | Activate selected DVD menu button |
| `M` | Mute |
| `[` / `]` / `=` | Slower / faster / normal speed |
| `F` / `F11` | Toggle fullscreen |
| `Esc` | Exit fullscreen or close active overlay/panel |
| `Ctrl+\` | Hide or show interface chrome |
| `Ctrl+B` | Show or hide sidebar |
| `Ctrl+L` | Switch between library and player |
| `R` | Start or stop recording |
| `Shift+S` | Take a snapshot |
| `B` / `V` / `A` | Cycle audio track / subtitle track / aspect ratio |
| `Ctrl+Shift+B` | Add a bookmark |
| `Ctrl+O` / `Ctrl+Shift+O` | Open file / open multiple files |
| `Ctrl+F` | Open folder |
| `Ctrl+D` | Open disc (DVD, Blu-ray, Audio CD) |
| `Ctrl+N` / `Ctrl+V` | Open network stream / open from clipboard |
| `Ctrl+C` | Open capture device |
| `Ctrl+Y` | Save playlist to file |
| `Ctrl+R` / `Ctrl+S` | Convert & save / stream |
| `Ctrl+P` | Settings |
| `Ctrl+Q` | Quit |

---

## Packaging

Konos is structured for packaging in `omacom/omarchy-pkgs` under `pkgbuilds/konos/`. Tagged releases are published on [GitHub Releases](https://github.com/ArchDaemon87/konos/releases).

---

## Contributors, Credits & License

- **Creator & Maintainer:** [ArchDaemon87](https://github.com/ArchDaemon87)
- **AI Engineering Partner:** Antigravity / Gemini
- **Design Inspiration:** [Juxtopposed](https://www.youtube.com/@juxtopposed) (*I Redesigned VLC After 25 Years*)
- **Upstream Libraries:** [Qt 6](https://www.qt.io/) (LGPL 3), [FFmpeg](https://ffmpeg.org/), [libVLC](https://www.videolan.org/vlc/) (1.0 stable, LGPL 2.1+), [PipeWire](https://pipewire.org/), [libass](https://github.com/libass/libass), [libdvdnav](https://www.videolan.org/developers/libdvdnav.html), [libbluray](https://www.videolan.org/developers/libbluray.html), [libcdio](https://www.gnu.org/software/libcdio/), [SQLite](https://sqlite.org/), and [TagLib](https://taglib.org/)
- **Omarchy Integration Patterns:** Derived from Omarchy desktop apps (Omacut, Monologue, Folio; MIT)
- "VLC" and the VLC cone are trademarks of VideoLAN; Konos is an independent project.

Licensed under the [MIT License](LICENSE).
