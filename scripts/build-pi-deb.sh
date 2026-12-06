#!/usr/bin/env bash
set -euo pipefail

usage() {
    printf 'Usage: %s trixie\n' "${0##*/}"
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

if [[ $(dpkg --print-architecture) != arm64 ]]; then
    printf 'Run this script in an arm64 Debian or Raspberry Pi OS build environment.\n' >&2
    exit 1
fi

. /etc/os-release
if [[ ${VERSION_CODENAME:-} != "$release" ]]; then
    printf 'The target is %s, but this build environment reports %s.\n' \
        "$release" "${VERSION_CODENAME:-unknown}" >&2
    exit 1
fi

for tool in cmake cpack dpkg-shlibdeps file; do
    if ! command -v "$tool" >/dev/null; then
        printf 'Missing %s. Install the build dependencies listed in README.md.\n' "$tool" >&2
        exit 1
    fi
done

if [[ ! -f "$repo/third_party/ffmpeg/configure" ||
      ! -f "$repo/third_party/libdatachannel/deps/libjuice/CMakeLists.txt" ||
      ! -f "$repo/third_party/opus/CMakeLists.txt" ]]; then
    printf 'Initialize the build dependencies from the repository root:\n' >&2
    printf '  git submodule update --init --recursive third_party/ffmpeg third_party/libdatachannel third_party/opus\n' >&2
    exit 1
fi

mkdir -p -- "$output"
staging=$(mktemp -d "$output/.build.XXXXXXXX")
trap 'find "$staging" -depth -delete' EXIT

build="$repo/build-pi-$release"
cmake -S "$repo" -B "$build" -DCMAKE_BUILD_TYPE=Release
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
