# Konos as a Flatpak

Builds Konos against `org.kde.Platform` 6.10 with libVLC 3 bundled inside the
sandbox, so it installs on any distribution that has Flatpak.

## Build and install

```sh
flatpak install flathub org.kde.Sdk//6.10 org.kde.Platform//6.10
flatpak-builder --user --install --force-clean \
    --state-dir=.flatpak-builder .flatpak-build \
    packaging/flatpak/io.gitlab.thedoodabides87.Konos.yaml
flatpak run io.gitlab.thedoodabides87.Konos
```

The first build takes a while: libVLC and the libraries its plugins use are
compiled from source. Later builds only redo the modules that changed; add
`--ccache` to speed those up.

`--state-dir` keeps the download cache and build state in the source tree.
Both directories are ignored by git (see `.gitignore`).

## What is inside

- **libVLC 3.0.24** built with `--disable-vlc` (no VLC binary, no Qt5 GUI) and
  the plugins Konos uses. Lua, skins2, ncurses, the addon manager and GStreamer
  decoding are switched off.
- **ffmpeg 7.1** built here with the full decoder set. The runtime's ffmpeg has
  no H.264 or HEVC: they are in `org.freedesktop.Platform.codecs-extra`, which
  the app would then depend on. Bundling ffmpeg keeps playback working out of
  the box, and its `ffmpeg` binary is also what Konos runs for thumbnails.
- **libass, libebml/libmatroska, libdvdread/libdvdnav/libdvdcss,
  libudfread, libbluray, libaacs** — subtitles, Matroska, DVDs and Blu-rays.
- Everything else (dav1d, taglib, libva, PulseAudio, freetype, Qt 6) comes from
  the KDE runtime.

The VLC plugin cache is generated at the end of the build, after the plugins
are stripped, so the first start does not scan `plugins/`.

## Sandbox

`--filesystem=host` and `--device=all` are needed for media files, optical
discs and capture devices, in the same spirit as VLC's own Flatpak. Settings
live in `~/.var/app/io.gitlab.thedoodabides87.Konos/config/konos`, the library
and thumbnail caches under `~/.var/app/io.gitlab.thedoodabides87.Konos/`.

## Differences from the pacman package

- The Omarchy theme is not built in (`CONFIG+=omarchy` is Arch-specific).
- `ffmpeg` for thumbnails and `pactl` for listing sound inputs are in the KDE
  runtime, so both work; `ffmpegthumbnailer` is not, so thumbnails use the
  ffmpeg path.
- Picture-in-picture through `hyprctl` is unavailable inside the sandbox.
- libbdplus (BD+ protected Blu-rays) is not bundled; AACS discs work with
  libaacs.
