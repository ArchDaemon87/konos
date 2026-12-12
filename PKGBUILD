# Maintainer: Vincent Graves <TheDoodVibes87@pm.me>
# Ready for omacom/omarchy-pkgs under pkgbuilds/konos/PKGBUILD once tagged on GitHub.

pkgname=konos
pkgver=0.8.2
pkgrel=1
pkgdesc='A modern desktop media player for videos, music, discs, and streams, built for Omarchy'
arch=('x86_64' 'aarch64')
url='https://github.com/TheDoodAbides87/konos'
license=('MIT')
depends=(
  'qt6-base'
  'qt6-svg'
  'qt6-wayland'
  'ffmpeg'
  'libvlc'
  'libpulse'
  'taglib'
  'hicolor-icon-theme'
  'xdg-desktop-portal'
  'vlc-plugins-base'
  'vlc-plugin-ffmpeg'
  'vlc-plugin-dav1d'
  'vlc-plugin-matroska'
  'vlc-plugin-flac'
  'vlc-plugin-opus'
  'vlc-plugin-vorbis'
  'vlc-plugin-ogg'
  'vlc-plugin-pulse'
  'vlc-plugin-alsa'
  'vlc-plugin-ass'
  'vlc-plugin-freetype'
  'vlc-plugin-dvd'
  'vlc-plugin-bluray'
  'vlc-plugin-cddb'
  'vlc-plugin-smb'
  'vlc-plugin-sftp'
  'vlc-plugin-chromecast'
  'vlc-plugin-mdns'
)
makedepends=(
  'cmake'
  'pkgconf'
)
checkdepends=(
  'dbus'
)
optdepends=(
  'ffmpegthumbnailer: faster video thumbnails in the library'
  'libdvdcss: playback of encrypted DVDs'
  'vlc-plugin-x264: H.264 transcoding in Convert & Save'
  'vlc-plugin-x265: HEVC transcoding in Convert & Save'
)
source=("${pkgname}-${pkgver}.tar.gz::${url}/archive/refs/tags/v${pkgver}.tar.gz")
sha256sums=('SKIP')

build() {
  cmake -B "${pkgname}-${pkgver}/build" -S "${pkgname}-${pkgver}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr
  cmake --build "${pkgname}-${pkgver}/build" --parallel
}

check() {
  QT_QPA_PLATFORM=offscreen dbus-run-session -- \
    ctest --test-dir "${pkgname}-${pkgver}/build" --output-on-failure --no-tests=error
}

package() {
  DESTDIR="${pkgdir}" cmake --install "${pkgname}-${pkgver}/build"
}
