#!/usr/bin/env bash
# Builds the static Mesa the eboot links: upstream Mesa 26.0.8 with the PS4 patches in
# eboot/patches/mesa-ps4 (the PS4 kit's RADV-over-GNM work, the PS4 GL frontend and the port's
# Zink/glthread fixes), RADV + Zink only, static, for the PS4.
#
#   eboot/scripts/build-mesa-ps4.sh
#
# Writes the cross file from eboot/patches/mesa-ps4-cross.ini and configures MESA_BUILD_DIR with
# the same options the port's build has. Needs: clang-21/ld.lld-21 (the sysroot's), meson, ninja,
# python mako, glslangValidator, and a libdrm for the PS4 (Crema's, in LIBDRM).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"

MESA_SRC="${MESA_SRC:-$HOME/opence-kit-mesa}"
MESA_BUILD="${MESA_BUILD_DIR:-$HOME/opence-kit-mesa-build}"
OPENORBIS="${OPENORBIS:-/opt/pacbrew/ps4/openorbis}"
PS4_SYSROOT="${PS4_SYSROOT:-$HOME/opence-build/sysroot}"
LIBDRM="${LIBDRM:-$HOME/cemups4-build/src/libdrm}"
MESA_PKGCONFIG="${MESA_PKGCONFIG:-$HOME/cemups4-build/mesa-pkgconfig}"
CLANG="${CLANG:-clang-21}"
CLANGXX="${CLANGXX:-clang++-21}"
AR="${AR:-llvm-ar-21}"
STRIP="${STRIP:-llvm-strip-21}"
LLD="${LLD:-/usr/bin/ld.lld-21}"
RADV_BUILD_ID="${RADV_BUILD_ID:-bbbf19aaa0b939755369af036b3aa3ac37d44000}"
MESA_TAG="${MESA_TAG:-mesa-26.0.8}"
MESA_URL="${MESA_URL:-https://gitlab.freedesktop.org/mesa/mesa.git}"

for tool in meson ninja "$CLANG" "$LLD"; do
    command -v "$tool" >/dev/null || { echo "missing: $tool" >&2; exit 1; }
done
command -v glslangValidator >/dev/null || echo "warning: glslangValidator not in PATH (Mesa's built-in shaders)" >&2
[ -d "$LIBDRM" ] || echo "warning: LIBDRM ($LIBDRM) is not there; RADV needs libdrm's headers" >&2

if [ ! -d "$MESA_SRC/.git" ]; then
    echo "cloning Mesa $MESA_TAG into $MESA_SRC"
    git clone -q --depth 1 --branch "$MESA_TAG" "$MESA_URL" "$MESA_SRC"
fi
if [ ! -d "$MESA_SRC/src/gallium/frontends/ps4" ]; then
    echo "applying eboot/patches/mesa-ps4"
    git -C "$MESA_SRC" -c user.name=opence -c user.email=opence@localhost am \
        "$REPO/eboot/patches/mesa-ps4/"*.patch
fi

CROSS="$MESA_BUILD/mesa-ps4-cross.ini"
mkdir -p "$MESA_BUILD"
sed -e "s|__CLANGXX__|$CLANGXX|g" -e "s|__CLANG__|$CLANG|g" -e "s|__AR__|$AR|g" \
    -e "s|__STRIP__|$STRIP|g" -e "s|__LLD__|$LLD|g" -e "s|__SYSROOT__|$PS4_SYSROOT|g" \
    -e "s|__OVERLAY__|$REPO/eboot/port/mesa-overlay|g" -e "s|__LIBDRM__|$LIBDRM|g" \
    -e "s|__PKGCONFIG__|$MESA_PKGCONFIG|g" -e "s|__ORBIS_SDK__|$OPENORBIS|g" \
    "$REPO/eboot/patches/mesa-ps4-cross.ini" > "$CROSS"

if [ ! -f "$MESA_BUILD/build.ninja" ]; then
    meson setup "$MESA_BUILD" "$MESA_SRC" --cross-file "$CROSS" \
        -Dbuildtype=release -Db_ndebug=true -Ddefault_library=static \
        -Dvulkan-drivers=amd -Dgallium-drivers=zink -Dplatforms= -Dllvm=disabled \
        -Damd-use-llvm=false -Dopengl=true -Dgles1=disabled -Dgles2=enabled -Dglx=disabled \
        -Degl=disabled -Dgbm=disabled -Dglvnd=disabled -Dzstd=disabled -Dexpat=disabled \
        -Dxmlconfig=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled \
        -Dbuild-tests=false -Dshader-cache=enabled -Dvulkan-layers= -Dtools= -Dvideo-codecs= \
        -Dspirv-tools=disabled -Dperfetto=false -Dselinux=false -Dgallium-va=disabled \
        -Dgallium-rusticl=false -Dgallium-extra-hud=false -Dps4-gl=true \
        -Dradv-build-id="$RADV_BUILD_ID"
fi
# the libraries only (Mesa's tools do not link for the PS4)
LIBS=(
    src/gallium/frontends/ps4/libps4gl.a
    src/gallium/drivers/zink/libzink.a src/gallium/auxiliary/libgallium.a src/mesa/libmesa.a
    src/mesa/libmesa_sse41.a src/mesa/glapi/glapi/libglapi_bridge.a src/mesa/glapi/shared-glapi/libglapi.a
    src/compiler/glsl/libglsl.a src/compiler/glsl/glcpp/libglcpp.a
    src/amd/vulkan/libvulkan_radeon.a src/amd/common/libamd_common.a src/amd/compiler/libaco.a
    src/amd/addrlib/libaddrlib.a src/vulkan/util/libvulkan_util.a src/vulkan/runtime/libvulkan_lite_runtime.a
    src/compiler/spirv/libvtn.a src/compiler/nir/libnir.a src/compiler/libcompiler.a
    src/util/libmesa_util.a src/util/libmesa_util_simd.a src/util/libmesa_util_clflush.a
    src/util/libmesa_util_clflushopt.a src/util/libparson.a src/util/libxmlconfig.a src/util/blake3/libblake3.a
    src/c11/impl/libmesa_util_c11.a
)
ninja -C "$MESA_BUILD" -t targets all 2>/dev/null | cut -d: -f1 > "$MESA_BUILD/.targets"
available=()
for lib in "${LIBS[@]}"; do
    if grep -qx "$lib" "$MESA_BUILD/.targets"; then available+=("$lib"); else echo "(no target $lib)"; fi
done
ninja -C "$MESA_BUILD" "${available[@]}"
echo "Mesa built: $MESA_BUILD (set MESA_SRC/MESA_BUILD_DIR for build-chupa.sh)"
