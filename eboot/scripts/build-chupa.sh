#!/usr/bin/env bash
# OpenCE for the PS4, Chupathingy base: the guest image (the game as x32 code: `ninja ps4` in the
# Chupathingy checkout, branch ps4 = the console port port/ps4) and the eboot (ps4/CMakeLists.txt: the
# host, Mesa's Zink on RADV, the PS4 layer), packaged as OPCE00001.
#   OPENCE_VERSION=01.00 scripts/build-chupa.sh          -> out/OpenCE-v01.00.pkg
#   OPENCE_MAPS=<folder>: the maps folder of YOUR copy of the game, put in the package (/app0/maps);
#     OPENCE_MAPS= (empty) for a package without them, which then reads /data/OpenCE/maps.
#     A package with the maps is yours alone: never share it.
#   OPENCE_EBOOT_ONLY=1: skip the guest build (it is already there)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
source "$HERE/ps4-env.sh"
VERSION="${OPENCE_VERSION:?OPENCE_VERSION=XX.YY}"
# (a checkout of this repository: the script lives in eboot/scripts)
SRC="${OPENCE_SRC:-$(cd "$HERE/../.." && pwd)}"
MESA="${MESA_SRC:-$HOME/opence-kit-mesa}"
MESA_BUILD="${MESA_BUILD_DIR:-$HOME/opence-kit-mesa-build}"
BUILD="${OPENCE_EBOOT_BUILD:-$HOME/chupa-eboot}"
mkdir -p "$PS4_BUILD_ROOT/logs"
[ -f "$MESA_BUILD/src/gallium/frontends/ps4/libps4gl.a" ] || { echo "build Mesa first" >&2; exit 1; }

# the guest image (and the host's generated sources)
if [ "${OPENCE_EBOOT_ONLY:-0}" != 1 ]; then
    # (a fresh checkout has no build.ninja: configure the guest first)
    if [ ! -f "$SRC/build.ninja" ]; then
        ( cd "$SRC" && python3 configure.py --console-port port/ps4 --release \
            --ps4-gl-include "$MESA/include" --ps4-guest-cc clang-22 \
            --ps4-guest-ld ld.lld-22 --ps4-guest-ar llvm-ar-22 )
    fi
    ( cd "$SRC" && LLVM_NM=/usr/bin/llvm-nm-22 ninja ps4 )
fi
[ -f "$SRC/build/ps4/halo_guest.elf" ] || { echo "no guest image" >&2; exit 1; }
[ -f "$SRC/build/ps4/host/host_import_table.c" ] || { echo "no generated host import table" >&2; exit 1; }

# the eboot
ps4_cmake -S "$HERE/../ps4" -B "$BUILD" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$HERE/../toolchain/ps4-opence.cmake" \
    "-DCMAKE_PROJECT_opence_INCLUDE=$HERE/../toolchain/ps4-love-style.cmake" \
    -DPS4_PAID="${PS4_PAID:-0x3800000000000035}" -DPS4_MESA_BUILD="$MESA_BUILD" \
    -DOPENCE_SRC="$SRC" -DMESA_SRC="$MESA" -DOPENCE_VERSION="$VERSION" > /dev/null
rm -f "$BUILD/eboot_eboot/eboot.bin" "$BUILD/eboot"
ninja -C "$BUILD"
EBOOT="$BUILD/eboot_eboot/eboot.bin"
[ -f "$EBOOT" ] || { echo "no eboot.bin" >&2; exit 1; }

STAGE="$PS4_BUILD_ROOT/build/opence-chupa-stage"
rm -rf "$STAGE"
mkdir -p "$STAGE/sce_sys"
cp "$EBOOT" "$STAGE/eboot.bin"
cp "$SRC/build/ps4/halo_guest.elf" "$STAGE/halo_guest.elf"
cp "$SRC/build/ps4/brokers.txt" "$STAGE/brokers.txt"
# the home screen art: from art/ with Pillow (the player's own ui.map), else a pair kept in
# scripts/art beside the script (a local one, not in the repository), else a plain placeholder
# that carries no game art (make-placeholder-art.py), so a fresh clone builds
if python3 -c 'import PIL' 2>/dev/null; then
    python3 "$HERE/make-art.py" "$HERE/../art" "$STAGE/sce_sys"
elif [ -f "$HERE/art/icon0.png" ] && [ -f "$HERE/art/pic1.png" ]; then
    cp "$HERE/art/icon0.png" "$HERE/art/pic1.png" "$STAGE/sce_sys/"
    echo "art: scripts/art (Pillow is not installed here)"
else
    python3 "$HERE/make-placeholder-art.py" "$STAGE/sce_sys"
fi
MAPS="${OPENCE_MAPS-/mnt/e/OpenCE-data/Halo - Combat Evolved/maps}"
if [ -n "$MAPS" ] && [ -f "$MAPS/ui.map" ]; then
    mkdir -p "$PS4_BUILD_ROOT/data-stage/maps"
    rsync -a --delete "$MAPS/" "$PS4_BUILD_ROOT/data-stage/maps/"
    cp -al "$PS4_BUILD_ROOT/data-stage/maps" "$STAGE/maps"
    echo "maps: $(ls "$STAGE/maps" | wc -l) files from $MAPS in the package"
fi
echo "$VERSION" > "$STAGE/version.txt"
find "$STAGE" -type d -empty -delete
# SFO_STYLE: plain (the game's own) or retroarch (RetroArch's APP_TYPE/CATEGORY,
# which the shell's Piglet wants before it hands out an EGL display)
PKG="$(SFO_STYLE="${SFO_STYLE:-plain}" NO_RIGHT_SPRX=1 NO_MODULES="${NO_MODULES:-1}" DOLPHIN_PS4_MODULES_DIR=/nonexistent "$HERE/make-pkg.sh" "$STAGE" OPCE00001 "Halo: Combat Evolved" "$VERSION" OPENCEPS4 "$PS4_BUILD_ROOT/out" | tail -1)"
mkdir -p "$HERE/../out" "$PS4_BUILD_ROOT/oelf"
NAME="OpenCE-v$VERSION.pkg"
cp "$PKG" "$HERE/../out/$NAME"
cp "$BUILD/eboot_eboot/eboot.oelf" "$PS4_BUILD_ROOT/oelf/v$VERSION.oelf"
cp "$BUILD/eboot" "$PS4_BUILD_ROOT/oelf/v$VERSION.elf"
cp "$SRC/build/ps4/halo_guest.elf" "$PS4_BUILD_ROOT/oelf/v$VERSION.guest.elf"
ls -la "$HERE/../out/$NAME"
