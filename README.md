# Konos

![Konos Media Player](docs/screenshot.png)

A modern desktop media player for videos, music, discs, and streams, built for Omarchy.

**Konos 2.0** runs on its own native C++17 playback engine powered by **FFmpeg 9**, **VA-API**, **PipeWire**, **libass**, **libdvdnav**, **libbluray**, **libcdio**, **SQLite 3**, **TagLib**, and **Qt 6 Widgets**—with zero libVLC dependency. The interface design was inspired by [Juxtopposed](https://www.youtube.com/@juxtopposed)'s [*I Redesigned VLC After 25 Years*](https://youtu.be/ERFeOgqk324). Konos is an independent project, not affiliated with or endorsed by VideoLAN or Juxtopposed.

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
  ffmpeg pipewire libpulse libass libcdio libcdio-paranoia libdvdnav libdvdread \
  libbluray sqlite taglib hicolor-icon-theme xdg-desktop-portal
```

Optional runtime packages: `libdvdcss` (CSS-encrypted DVDs), `libva-intel-driver` / `intel-media-driver` / `libva-mesa-driver` (VA-API hardware video decoding).

### Build, test, and local install

```sh
./bin/build
./bin/test
cmake --install build --prefix ~/.local
```

`cmake --install build --prefix ~/.local` installs the `konos` binary, `konos.desktop`, `konos.svg`, and licenses into `~/.local` so Konos appears in the Omarchy app launcher (`Super + Space`). Once installed from `omarchy-pkgs`, remove any local copy with `xargs rm < build/install_manifest.txt`.

## Packaging

Konos is packaged in `omacom/omarchy-pkgs` under `pkgbuilds/konos/`. Releases are tagged as `v<version>` on [GitHub Releases](https://github.com/ArchDaemon87/konos/releases).

## Credits & license

- **Design:** Inspired by [Juxtopposed](https://www.youtube.com/@juxtopposed) (*I Redesigned VLC After 25 Years*).
- **Native playback stack:** [FFmpeg](https://ffmpeg.org/), [PipeWire](https://pipewire.org/), [libass](https://github.com/libass/libass), [libdvdnav](https://www.videolan.org/developers/libdvdnav.html), [libbluray](https://www.videolan.org/developers/libbluray.html), [libcdio](https://www.gnu.org/software/libcdio/).
- **Toolkit & storage:** [Qt 6](https://www.qt.io/) (LGPL 3), [SQLite](https://sqlite.org/), [TagLib](https://taglib.org/).
- **Omarchy integration patterns:** Derived from Omarchy apps (Omacut, Monologue, Folio; MIT).

Licensed under the [MIT License](LICENSE).
