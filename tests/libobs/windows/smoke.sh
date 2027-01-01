#!/usr/bin/env bash
# Runs the plugin in OBS Studio for Windows, on Linux. Needs Docker, curl and unzip.
#
# Usage: smoke.sh [PACKAGE.zip]
#   PACKAGE.zip   a Windows x64 package, of a release or of the CI. Without it,
#                 the plugin is built from this source tree with MinGW.
#
# The libraries of OBS are the published ones, with their own w32-pthreads.dll.
# The container has no network, so the plugin finds no real device.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
obs_version=${OBS_VERSION:-$(sed -n '/"obs-studio"/,/}/s/.*"version": "\(.*\)".*/\1/p' "$root/buildspec.json")}
python_version=3.12.10
cache=${XDG_CACHE_HOME:-$HOME/.cache}/c64stream-windows-smoke/$obs_version

# fetch NAME URL: unpacks a zip file to $cache/NAME once.
fetch() {
    [[ -d $cache/$1 ]] && return
    rm -rf "$cache/$1.part"
    mkdir -p "$cache/$1.part"
    echo "Downloading $2"
    curl -sSfL -o "$cache/$1.zip" "$2"
    unzip -qo "$cache/$1.zip" -d "$cache/$1.part"
    rm "$cache/$1.zip"
    mv "$cache/$1.part" "$cache/$1"
}

github=https://github.com/obsproject/obs-studio
fetch obs "$github/releases/download/$obs_version/OBS-Studio-$obs_version-Windows-x64.zip"
fetch python "https://www.python.org/ftp/python/$python_version/python-$python_version-embed-amd64.zip"
# This Python takes its module path only from this file.
printf '%s\n' python312.zip . 'Z:\src\tests\libobs' >"$cache/python/python312._pth"

mounts=(-v "$root:/src:ro" -v "$cache:/cache:ro")
if [[ $# -gt 0 ]]; then
    package=$(mktemp -d)
    trap 'rm -rf "$package"' EXIT
    unzip -qo "$1" -d "$package"
    mounts+=(-v "$package:/package:ro")
elif [[ ! -d $cache/source ]]; then
    echo "Downloading the headers of OBS Studio $obs_version"
    rm -rf "$cache/source.part"
    mkdir -p "$cache/source.part"
    curl -sSfL "$github/archive/refs/tags/$obs_version.tar.gz" | tar xz -C "$cache/source.part" --strip-components=1 \
        --wildcards '*/libobs/*' '*/deps/w32-pthreads/*' '*/frontend/api/*'
    mv "$cache/source.part" "$cache/source"
fi

docker build -q -t c64stream-windows-smoke "$root/tests/libobs/windows" >/dev/null
docker run --rm --network none --init -e JOBS "${mounts[@]}" c64stream-windows-smoke \
    bash /src/tests/libobs/windows/build_and_run.sh
