# Konos

![Konos Media Player](docs/screenshot.png)

A desktop media player for videos, music, discs, and streams, built for Omarchy.

> **Early development.** Konos is a beta (`0.8.2-beta`) that changes often. Keep that in mind before relying on it.

**Konos is an overhaul of VLC.** Playback, codecs, subtitles, discs, streaming, and audio/video effects come from **libVLC 3**, made by the [VideoLAN](https://www.videolan.org/) project. Konos replaces the interface around it in C++17 and Qt 6 Widgets, inspired by [Juxtopposed](https://www.youtube.com/@juxtopposed)'s [*I Redesigned VLC After 25 Years*](https://youtu.be/ERFeOgqk324). Konos is an independent project, not affiliated with or endorsed by VideoLAN or Juxtopposed.

## Omarchy integration

- **Live theme:** Follows `~/.local/state/omarchy/current/theme/colors.toml` (light and dark palettes, full color aliases, WCAG accent foreground contrast, and automatic fallback outside Omarchy).
- **Window rounding & text size:** Follows Hyprland's `decoration:rounding` via `hyprctl` and Hyprland's event socket (`configreloaded>>`, event-driven with no polling), and reads `[font] base-size` from `~/.config/omarchy/shell.toml`.
- **Live language & RTL:** Follows `~/.config/omarchy/language` with compiled-in JSON catalogs (`src/i18n/`), locale formatting, and right-to-left mirroring.
- **Native file dialogs:** Routes all open, save, and directory pickers through `org.freedesktop.portal.FileChooser` over D-Bus.
- **MPRIS media controls:** Exports `org.mpris.MediaPlayer2.konos` for desktop media keys and Omarchy's media panel.

## Keyboard shortcuts

Every shortcut can be viewed and customized in-app by pressing `?` (or via the menu → **Keyboard Shortcuts**).

| Key | Action |
| --- | --- |
| `?` | Show keyboard shortcuts |
| `Space` | Play / pause |
| `S` | Stop playback |
| `P` / `N` | Previous / next item |
| `←` / `→` | Seek back / forward |
| `Ctrl+←` / `Ctrl+→` | Jump back / forward 1 minute |
| `↑` / `↓` | Volume up / down |
| `M` | Mute |
| `[` / `]` / `=` | Slower / faster / normal speed |
| `F` / `F11` | Toggle fullscreen |
| `Esc` | Exit fullscreen or close active panel |
| `Ctrl+\` | Hide or show interface chrome |
| `Ctrl+B` | Show or hide sidebar |
| `Ctrl+L` | Switch between library and player |
| `R` | Start or stop recording |
| `Shift+S` | Take a snapshot |
| `B` / `V` / `A` | Cycle audio track / subtitle track / aspect ratio |
| `Ctrl+Shift+B` | Add a bookmark |
| `Ctrl+O` / `Ctrl+Shift+O` | Open file / open multiple files |
| `Ctrl+F` | Open folder |
| `Ctrl+D` | Open disc (DVD, Blu-ray, audio CD, VCD) |
| `Ctrl+N` / `Ctrl+V` | Open network stream / open from clipboard |
| `Ctrl+C` | Open capture device |
| `Ctrl+Y` | Save playlist to file |
| `Ctrl+R` / `Ctrl+S` | Convert & save / stream |
| `Ctrl+P` | Settings |
| `Ctrl+Q` | Quit |

## Building and testing

### Dependencies (Arch Linux / Omarchy)

```sh
sudo pacman -S --needed base-devel cmake pkgconf qt6-base qt6-svg qt6-wayland \
  ffmpeg libvlc libpulse taglib hicolor-icon-theme xdg-desktop-portal \
  vlc-plugins-base vlc-plugin-ffmpeg vlc-plugin-dav1d vlc-plugin-matroska \
  vlc-plugin-flac vlc-plugin-opus vlc-plugin-vorbis vlc-plugin-ogg \
  vlc-plugin-pulse vlc-plugin-alsa vlc-plugin-ass vlc-plugin-freetype \
  vlc-plugin-dvd vlc-plugin-bluray vlc-plugin-cddb \
  vlc-plugin-smb vlc-plugin-sftp vlc-plugin-chromecast vlc-plugin-mdns
```

Optional runtime packages: `ffmpegthumbnailer`, `libdvdcss`, `vlc-plugin-x264`, `vlc-plugin-x265`.

### Build, test, and local install

```sh
./bin/build
./bin/test
cmake --install build --prefix ~/.local
```

`cmake --install build --prefix ~/.local` installs the `konos` binary, `konos.desktop`, `konos.svg`, and licenses into `~/.local` so Konos appears in the Omarchy app launcher (`Super + Space`). Once installed from `omarchy-pkgs`, remove any local copy with `xargs rm < build/install_manifest.txt`.

## Packaging

Konos is packaged in `omacom/omarchy-pkgs` under `pkgbuilds/konos/`. Releases are tagged as `v<version>` on [GitHub Releases](https://github.com/TheDoodAbides87/konos/releases).

## Credits & license

- **Design:** [Juxtopposed](https://www.youtube.com/@juxtopposed) (*I Redesigned VLC After 25 Years*).
- **Playback engine:** [libVLC](https://www.videolan.org/vlc/) by VideoLAN (LGPL 2.1+).
- **Toolkit & tagging:** [Qt 6](https://www.qt.io/) (LGPL 3), [TagLib](https://taglib.org/).
- **Omarchy integration patterns:** Derived from Omarchy apps (Omacut, Monologue, Folio; MIT).
- "VLC" and the VLC cone are trademarks of VideoLAN; Konos is an independent project.

Licensed under the [MIT License](LICENSE).
