#!/bin/bash
# Builds the files a release is made of, into dist/:
#
#   konos-<version>-1-x86_64.pkg.tar.zst          the plain player
#   konos-omarchy-<version>-1-x86_64.pkg.tar.zst  the Omarchy-theme build
#   konos.db / konos.files (+ .tar.gz)            the [konos] pacman repository
#   Konos-<version>-x86_64.AppImage               for other distributions
#   version.json                                  what the update check reads
#
# The tag pipeline publishes dist/ with GitLab Pages, so the pacman repository
# and the AppImage are served from one place:
#
#   [konos]
#   SigLevel = Optional TrustAll
#   Server = https://thedoodabides87.gitlab.io/konos
#
#   packaging/release.sh               build from HEAD (used by CI on a tag)
#   packaging/release.sh --build-only  build from the working tree, uncommitted
#                                      changes included (for testing)
#   NO_APPIMAGE=1 packaging/release.sh leave the AppImage out
#
# Needs: base-devel (makepkg), pacman (repo-add), git, curl
# (build-appimage.sh).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ARCH_DIR="$ROOT/packaging/arch"
DIST="$ROOT/dist"
VERSION="$(sed -n 's/^#define KONOS_VERSION "\(.*\)"/\1/p' "$ROOT/src/version.h")"
CHANNEL="$(sed -n 's/^#define KONOS_CHANNEL "\(.*\)"/\1/p' "$ROOT/src/version.h")"
PROJECT_PATH="$(sed -n 's/^#define KONOS_PROJECT_PATH "\(.*\)"/\1/p' "$ROOT/src/version.h")"
DOWNLOAD_URL="$(sed -n 's/^#define KONOS_DOWNLOAD_URL "\(.*\)"/\1/p' "$ROOT/src/version.h")"
PKGVER="$VERSION${CHANNEL}"   # 0.4.0beta: pacman sorts it before 0.4.0
VERSION_LABEL="$VERSION${CHANNEL:+-$CHANNEL}"
BUILD_ONLY=0
[ "${1:-}" = "--build-only" ] && BUILD_ONLY=1

if [ -n "${CI_COMMIT_TAG:-}" ] && [ "$CI_COMMIT_TAG" != "$VERSION_LABEL" ]; then
    echo "Tag $CI_COMMIT_TAG does not match src/version.h ($VERSION_LABEL)." >&2
    echo "Bump the version and the PKGBUILD before tagging." >&2
    exit 1
fi

cd "$ROOT"
export MAKEFLAGS="${MAKEFLAGS:--j$(nproc)}"
if [ "$(sed -n 's/^pkgver=//p' "$ARCH_DIR/PKGBUILD")" != "$PKGVER" ]; then
    echo "packaging/arch/PKGBUILD has pkgver=$(sed -n 's/^pkgver=//p' "$ARCH_DIR/PKGBUILD"); src/version.h says $PKGVER." >&2
    echo "Set pkgver=$PKGVER (and pkgrel=1) in the PKGBUILD and commit it." >&2
    exit 1
fi
if [ $BUILD_ONLY = 0 ] && [ -n "$(git status --porcelain)" ]; then
    echo "Commit or stash your changes first: the package is built from HEAD." >&2
    exit 1
fi

if [ $BUILD_ONLY = 1 ] && [ -n "$(git status --porcelain)" ]; then
    # A test build of uncommitted work: the files git knows about or would add.
    echo ">> source archive of the working tree (uncommitted changes included)"
    git ls-files -z --cached --others --exclude-standard | grep -zv '^VLC Redesign (Community)/' |
        tar --null -T - --ignore-failed-read --transform "s,^,konos-$PKGVER/," -czf "$ARCH_DIR/konos-$PKGVER.tar.gz"
else
    echo ">> source archive of HEAD"
    git archive --format=tar.gz --prefix="konos-$PKGVER/" -o "$ARCH_DIR/konos-$PKGVER.tar.gz" HEAD
fi

echo ">> makepkg"
mkdir -p "$DIST"
find "$DIST" -mindepth 1 -maxdepth 1 -exec rm -rf {} +
(cd "$ARCH_DIR" && PKGDEST="$DIST" makepkg --force --cleanbuild --clean)
# The split package yields konos and konos-omarchy from the same tarball.
mapfile -t PKGS < <(find "$DIST" -maxdepth 1 -name "konos*-$PKGVER-*.pkg.tar.zst" | sort)
if [ "${#PKGS[@]}" -ne 2 ]; then
    echo "Expected konos and konos-omarchy in $DIST, found ${#PKGS[@]} package(s)." >&2
    exit 1
fi

echo ">> repository database"
repo-add "$DIST/konos.db.tar.gz" "${PKGS[@]}"
# repo-add makes konos.db / konos.files symlinks; the Pages upload must be real files.
for f in konos.db konos.files; do
    cp --remove-destination "$(readlink -f "$DIST/$f")" "$DIST/$f"
done
for p in "${PKGS[@]}"; do echo ">> built: $p"; done

APPIMAGE=""
if [ -z "${NO_APPIMAGE:-}" ]; then
    echo ">> AppImage"
    "$ROOT/packaging/build-appimage.sh"
    APPIMAGE="$(find "$DIST" -maxdepth 1 -name "Konos-*-x86_64.AppImage" | head -n1)"
fi

echo ">> version.json"
{
    printf '{\n  "version": "%s",\n  "page": "https://gitlab.com/%s/-/releases"' "$VERSION_LABEL" "$PROJECT_PATH"
    if [ -n "$APPIMAGE" ]; then
        printf ',\n  "appimage": {\n    "url": "%s/%s",\n    "size": %s,\n    "sha256": "%s"\n  }' \
            "$DOWNLOAD_URL" "$(basename "$APPIMAGE")" "$(stat -c %s "$APPIMAGE")" "$(sha256sum "$APPIMAGE" | cut -d' ' -f1)"
    fi
    printf '\n}\n'
} > "$DIST/version.json"

echo
echo "Built into $DIST:"
printf '  %s\n' "${PKGS[@]##*/}" konos.db konos.db.tar.gz konos.files konos.files.tar.gz ${APPIMAGE:+"$(basename "$APPIMAGE")"} version.json
echo
echo "To release, tag this commit and push the tag to your GitLab remote; CI"
echo "builds the same files and publishes them with GitLab Pages:"
echo "  git tag $VERSION_LABEL && git push <gitlab-remote> $VERSION_LABEL"
