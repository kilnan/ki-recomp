#!/usr/bin/env bash
# Builds the Windows x64 release of ki_play: dist/KIRecompiled-Windows-x64.zip
# with ki_play.exe, SDL2.dll, README.md, LICENSE and LICENSES.txt. Nothing else:
# no game data ever goes into the zip (checked at the end).
#
# - On macOS or Linux it cross-compiles with mingw-w64 (macOS: brew install
#   mingw-w64) through tools/windows/mingw-w64-x86_64.cmake.
# - In an MSYS2 MINGW64/UCRT64 shell on Windows (as in
#   .github/workflows/windows.yml) it builds natively with the same compiler.
# - SDL2's official mingw development package is downloaded into
#   build-win/deps/ (ignored by Git) and its SDL2.dll is the one shipped.
# - The game is recompiled from the build machine's game files as usual
#   (data/, see README); the zip contains the recompiled code but no game data.
#
# usage: tools/package_windows.sh [version]
#   KI_CMAKE_ARGS="-DKI_OVERRIDES=... -DKI_EXTRA_ENTRIES=..."  extra configure arguments
#   KI_JOBS=6                                                  parallel compile jobs
set -euo pipefail

VERSION=${1:-0.1.0}
SDL2_VERSION=2.32.10
SDL2_SHA256=83a5d74012311edc3c0d40ea6faecbe57ad692aa033fa5dc273cc937e3938ff2

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD=$ROOT/build-win
DEPS=$BUILD/deps
DIST=$ROOT/dist
NAME=KIRecompiled-Windows-x64
STAGE=$DIST/$NAME
SDL2=$DEPS/SDL2-$SDL2_VERSION/x86_64-w64-mingw32

sha256() { if command -v sha256sum > /dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1; }

# ---- dependencies ----
if [[ ! -f "$SDL2/bin/SDL2.dll" ]]; then
    mkdir -p "$DEPS"
    archive=$DEPS/SDL2-devel-$SDL2_VERSION-mingw.tar.gz
    [[ -f "$archive" ]] || curl -fsSL -o "$archive" \
        "https://github.com/libsdl-org/SDL/releases/download/release-$SDL2_VERSION/SDL2-devel-$SDL2_VERSION-mingw.tar.gz"
    if [[ "$(sha256 "$archive")" != "$SDL2_SHA256" ]]; then
        echo "error: $archive does not have the expected SHA256" >&2
        exit 1
    fi
    tar -xzf "$archive" -C "$DEPS"
fi

# ---- build ----
configure=(-S "$ROOT" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$SDL2" -DKI_BUILD_TRACE=OFF)
if [[ -n "${MSYSTEM:-}" ]]; then
    STRIP=strip
    OBJDUMP=objdump
else
    configure+=(-DCMAKE_TOOLCHAIN_FILE="$ROOT/tools/windows/mingw-w64-x86_64.cmake")
    STRIP=x86_64-w64-mingw32-strip
    OBJDUMP=x86_64-w64-mingw32-objdump
fi
# shellcheck disable=SC2086
cmake "${configure[@]}" ${KI_CMAKE_ARGS:-}
cmake --build "$BUILD" --target ki_play -j "${KI_JOBS:-6}"

# ---- stage ----
rm -rf "$STAGE" "$DIST/$NAME.zip"
mkdir -p "$STAGE"
cp "$BUILD/ki_play.exe" "$SDL2/bin/SDL2.dll" "$ROOT/README.md" "$ROOT/LICENSE" "$STAGE/"
"$STRIP" "$STAGE/ki_play.exe"

# Licenses of everything compiled into or shipped with the program.
CHDR=$BUILD/_deps/libchdr-src
{
    printf 'Killer Instinct Recompiled %s\n\n' "$VERSION"
    printf 'Unofficial fan project, not affiliated with or endorsed by Rare, Midway, Nintendo or Microsoft.\n'
    printf "No game data is included; the program needs the player's own MAME 'kinst' set.\n\n"
    while IFS='|' read -r title file; do
        printf '==== %s ====\n\n' "$title"
        cat "$file"
        printf '\n'
    done <<EOF
ki-recomp (MIT)|$ROOT/LICENSE
ADSP-2105 core, derived from MAME (BSD-3-Clause)|$ROOT/third_party/adsp2100/LICENSE
libchdr (BSD-3-Clause)|$CHDR/LICENSE.txt
LZMA SDK (public domain)|$CHDR/deps/lzma-26.02/LICENSE
Zstandard decompressor (BSD)|$ROOT/tools/macos/LICENSE-zstd.txt
SDL2 (zlib)|$DEPS/SDL2-$SDL2_VERSION/LICENSE.txt
EOF
    printf '==== miniz (MIT) ====\n\n'
    sed -n '2,24p' "$CHDR/deps/miniz-3.1.2/miniz.c"
    printf '\n==== GCC runtime libraries, mingw-w64 runtime and winpthreads (linked into ki_play.exe) ====\n\n'
    printf 'libgcc and libstdc++: GPL-3.0 with the GCC Runtime Library Exception 3.1.\n'
    printf 'mingw-w64 runtime: public domain / Zope Public License 2.1. winpthreads: MIT and BSD-3-Clause.\n'
    printf 'https://gcc.gnu.org/onlinedocs/libstdc++/manual/license.html  https://www.mingw-w64.org/\n'
} > "$STAGE/LICENSES.txt"

# ---- checks ----
# The executable may load only SDL2.dll and DLLs that are part of Windows 10+.
imports=$("$OBJDUMP" -p "$STAGE/ki_play.exe" | awk '/DLL Name:/ {print $3}' | sort -fu)
echo "ki_play.exe imports:" $imports
for dll in $imports; do
    shopt -s nocasematch
    case "$dll" in
        SDL2.dll | KERNEL32.dll | USER32.dll | GDI32.dll | SHELL32.dll | OPENGL32.dll | msvcrt.dll | api-ms-win-crt-*.dll) ;;
        *)
            echo "error: ki_play.exe needs $dll, which is not in the zip" >&2
            exit 1
            ;;
    esac
    shopt -u nocasematch
done
# Exactly these files, nothing from data/.
expected=$'LICENSE\nLICENSES.txt\nREADME.md\nSDL2.dll\nki_play.exe'
if [[ "$(cd "$STAGE" && find . -type f | sed 's|^\./||' | LC_ALL=C sort)" != "$expected" ]]; then
    echo "error: unexpected files in $STAGE" >&2
    exit 1
fi

# ---- zip ----
(cd "$DIST" && zip -r -9 -q "$NAME.zip" "$NAME")
echo "built $DIST/$NAME.zip (version $VERSION)"
(cd "$DIST" && unzip -l "$NAME.zip")
