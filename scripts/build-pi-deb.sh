#!/usr/bin/env bash
set -euo pipefail

usage() {
    printf 'Usage: %s trixie\nBuilds an arm64 package, using Docker on amd64.\n' "${0##*/}"
}

if [[ ${1:-} == --help && $# -eq 1 ]]; then
    usage
    exit 0
fi
if [[ $# -ne 1 || $1 != trixie ]]; then
    usage >&2
    exit 2
fi
release=$1

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
output="$repo/build-pi-packages"

if [[ ! -f "$repo/third_party/ffmpeg/configure" ||
      ! -f "$repo/third_party/libdatachannel/deps/libjuice/CMakeLists.txt" ||
      ! -f "$repo/third_party/opus/CMakeLists.txt" ||
      ! -f "$repo/third_party/webrtc-audio-processing/meson.build" ]]; then
    printf 'Initialize the build dependencies from the repository root:\n' >&2
    printf '  git submodule update --init --recursive\n' >&2
    exit 1
fi

architecture=$(dpkg --print-architecture)
if [[ $architecture == amd64 ]]; then
    if ! command -v docker >/dev/null; then
        printf 'An amd64 build requires Docker and ARM64 emulation. See README.md.\n' >&2
        exit 1
    fi
    # Install dependencies as container root, then build as the checkout owner.
    docker run --rm --platform linux/arm64 \
        --mount "type=bind,source=$repo,target=/workspace" --workdir /workspace \
        --env "JOBS=${JOBS:-4}" --env ROVERVISION_ENABLE_H264 --env DEBIAN_FRONTEND=noninteractive \
        debian:trixie-slim bash -ec '
            apt-get update
            apt-get install -y --no-install-recommends \
                build-essential cmake meson ninja-build dpkg-dev file git libx11-dev libsdl3-dev libssl-dev libabsl-dev \
                libvpx-dev libx264-dev libmicrohttpd-dev libasound2-dev pkg-config libgpiod-dev
            exec setpriv --reuid "$1" --regid "$2" --clear-groups \
                env HOME=/tmp ./scripts/build-pi-deb.sh "$3"
        ' bash "${SUDO_UID:-$(id -u)}" "${SUDO_GID:-$(id -g)}" "$release"
    printf 'Package directory on the host: %s\n' "$output"
    exit 0
fi
if [[ $architecture != arm64 ]]; then
    printf 'Supported build architectures are amd64 and arm64. Found %s.\n' "$architecture" >&2
    exit 1
fi

. /etc/os-release
if [[ ${VERSION_CODENAME:-} != "$release" ]]; then
    printf 'The target is %s, but this build environment reports %s.\n' \
        "$release" "${VERSION_CODENAME:-unknown}" >&2
    exit 1
fi

for tool in cmake cpack dpkg-shlibdeps file meson ninja; do
    if ! command -v "$tool" >/dev/null; then
        printf 'Missing %s. Install the build dependencies listed in README.md.\n' "$tool" >&2
        exit 1
    fi
done

mkdir -p -- "$output"
staging=$(mktemp -d "$output/.build.XXXXXXXX")
trap 'find "$staging" -depth -delete' EXIT

build="$repo/build-pi-$release-ninja"
cmake -S "$repo" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DROVERVISION_FFMPEG_JOBS="${JOBS:-4}" \
    -DROVERVISION_ENABLE_H264="${ROVERVISION_ENABLE_H264:-ON}"
cmake --build "$build" --parallel "${JOBS:-4}"
(cd "$build" && cpack -G DEB -B "$staging")

packages=("$staging"/rovervision-preview_*_arm64.deb)
if [[ ${#packages[@]} -ne 1 || ! -f "${packages[0]}" ]]; then
    printf 'Expected one arm64 Debian package.\n' >&2
    exit 1
fi
filename=${packages[0]##*/}
filename=${filename%_arm64.deb}_${release}_arm64.deb
install -m 0644 -- "${packages[0]}" "$staging/$filename"
mv -f -- "$staging/$filename" "$output/$filename"
printf 'Created %s\n' "$output/$filename"
