#!/usr/bin/env bash
# Runs in the container of smoke.sh. /src: this repository, /cache: downloads and
# build results, /package: the plugin to test, if it is not to be built here.
set -euo pipefail

obs=/cache/obs
plugin=/package/c64stream

if [[ ! -d /package ]]; then
    cc=x86_64-w64-mingw32-gcc-posix
    out=$(mktemp -d)
    plugin=$out/c64stream
    mkdir -p "$out/lib" "$out/include" "$out/objects" "$plugin/bin/64bit"
    cp -r /src/data "$plugin/data"
    for dll in obs obs-frontend-api w32-pthreads libcurl; do
        (cd "$out/lib" && gendef "$obs/bin/64bit/$dll.dll" 2>/dev/null &&
            x86_64-w64-mingw32-dlltool -d "$dll.def" -D "$dll.dll" -l "lib${dll#lib}.a")
    done
    ln -s /usr/include/x86_64-linux-gnu/curl /usr/include/simde "$out/include/"
    touch "$out/include/obsconfig.h"

    mapfile -t sources < <(grep -oE '^ +src/[a-z0-9/-]+\.c$' /src/CMakeLists.txt | sort -u)
    includes=(-I"$out/include" -I/cache/source/deps/w32-pthreads -I/cache/source/libobs -I/cache/source/frontend/api)
    while read -r directory; do
        includes+=(-I"$directory")
    done < <(find /src/src -type d)
    sed 's/@CMAKE_PROJECT_NAME@/c64stream/; s/@CMAKE_PROJECT_VERSION@/0.0.0/' \
        /src/src/plugin-support.c.in >"$out/plugin-support.c"
    echo "Building ${#sources[@]} source files for Windows"
    printf '%s\n' "${sources[@]/#*src\//\/src\/src\/}" "$out/plugin-support.c" |
        xargs -P "${JOBS:-4}" -I{} sh -c 'file=$1; out=$2; shift 2
            "$@" -c "$file" -o "$out/objects/$(echo "$file" | tr / _).o"' _ {} "$out" \
            "$cc" -O2 -std=gnu17 -w -include /src/tests/libobs/windows/msvc_compat.h "${includes[@]}" \
            -DENABLE_FRONTEND_API -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0A00 \
            -DC64_VERSION_TAG='"smoke"' -DC64_GIT_HASH='"smoke"' -DC64_BUILD_TIME='"smoke"'
    "$cc" -shared -static-libgcc -o "$plugin/bin/64bit/c64stream.dll" "$out"/objects/*.o -L"$out/lib" \
        -lobs -lobs-frontend-api -lw32-pthreads -lcurl -liphlpapi -lws2_32 -lwinmm -lshell32 -lole32 -luuid
    cp /usr/x86_64-w64-mingw32/lib/libwinpthread-1.dll "$plugin/bin/64bit/" # for its clock functions
fi

export WINEPREFIX=/tmp/wine WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml="
wine=$(command -v wine || command -v wine64 || echo /usr/lib/wine/wine64)
"$wine" wineboot -i >/dev/null 2>&1
"$wine" /cache/python/python.exe 'Z:\src\tests\libobs\smoke.py' --libobs "Z:$obs/bin/64bit/obs.dll" \
    --plugin "Z:$plugin/bin/64bit/c64stream.dll" --data "Z:$plugin/data" | tr -d '\r'
