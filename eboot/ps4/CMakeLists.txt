# The OpenCE eboot: the PS4 host of OpenCE's ps4 branch (port/ps4/host in the checkout: the guest image's loader,
# memory, threads, system calls, pads, sound and OpenGL ES), the platform layer's posix_*.c files that run in the host,
# Mesa (Zink on RADV with the PS4 GL frontend, scripts/build-mesa.sh), and the PS4 layer (port/). The game itself is
# the guest image, build/ps4/halo_guest.elf in the checkout (ninja ps4), packaged beside the eboot.
# Configured by scripts/build-opence.sh with toolchain/ps4-opence.cmake and toolchain/ps4-love-style.cmake.
cmake_minimum_required(VERSION 3.20)
project(opence C CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(PORT ${CMAKE_CURRENT_SOURCE_DIR}/../port)
set(OPENCE_SRC "$ENV{HOME}/opence-build/src/OpenCE" CACHE PATH "OpenCE checkout (branch ps4)")
set(MESA_SRC "$ENV{HOME}/opence-build/src/mesa" CACHE PATH "the PS4 Mesa's source (branch opence)")
set(OPENCE_VERSION "00.00" CACHE STRING "the package's version")

set(HOST ${OPENCE_SRC}/port/ps4/host)
set(LINUX_SRC ${OPENCE_SRC}/port/linux/src)
set(THIRD_PARTY ${OPENCE_SRC}/port/third_party)
set(GENERATED ${OPENCE_SRC}/build/ps4/host)

file(GLOB HOST_SOURCES ${HOST}/*.c)

# the Vulkan renderer's host backend (the game's Vulkan renderer is
# port/linux/src/d3d8_vk.inl in the guest); the driver and the settings the
# separate guest sets are ours (host_vk_ps4.c, in HOST_SOURCES)
set(VK_SOURCES
    ${OPENCE_SRC}/port/android/host/host_vk.c
    ${OPENCE_SRC}/port/android/host/host_vk_data.c
    ${OPENCE_SRC}/port/android/host/host_vk_draw.c
    ${OPENCE_SRC}/port/android/host/host_vk_present.c
    ${OPENCE_SRC}/port/android/host/host_vk_render.c
    ${OPENCE_SRC}/port/android/host/host_vk_shaders.c
    ${OPENCE_SRC}/port/android/host/host_vk_texture.c
    ${OPENCE_SRC}/port/android/host/host_vk_visibility.c)
# the write tracking by page contents: its own unit in the old checkout (port/android/host),
# part of host_memory.c in Chupathingy's, where our port layer carries the unit
set(EXTRA_HOST_SOURCES)
if(EXISTS ${OPENCE_SRC}/port/android/host/host_watch_hash.c)
    list(APPEND EXTRA_HOST_SOURCES ${OPENCE_SRC}/port/android/host/host_watch_hash.c)
endif()

# the platform's posix units the host runs in its own process; a checkout that has dropped one
# (Chupathingy's browser DTLS, its browser play replaced) simply does not link it
set(HOST_POSIX_SOURCES)
foreach(unit posix_files posix_net posix_upnp posix_dtls posix_mcc_preview posix_browser link_register discord_register)
    if(EXISTS ${LINUX_SRC}/${unit}.c)
        list(APPEND HOST_POSIX_SOURCES ${LINUX_SRC}/${unit}.c)
    endif()
endforeach()
file(GLOB MINIUPNPC_SOURCES ${THIRD_PARTY}/miniupnpc/src/*.c)
file(GLOB MBEDTLS_SOURCES ${THIRD_PARTY}/mbedtls/library/*.c)

add_executable(eboot opence_port.cpp ${PORT}/ps4_vk_wsi.cpp ${PS4_RUNTIME_SOURCES}
    ${HOST_SOURCES} ${EXTRA_HOST_SOURCES} ${VK_SOURCES}
    ${GENERATED}/host_import_table.c
    ${HOST_POSIX_SOURCES}
    ${OPENCE_SRC}/port/console/https/console_https_roots.c
    ${MINIUPNPC_SOURCES} ${MBEDTLS_SOURCES})
target_include_directories(eboot PRIVATE
    ${HOST} ${GENERATED} ${OPENCE_SRC}/port/android/include ${OPENCE_SRC}/port/android/host ${LINUX_SRC}
    ${OPENCE_SRC}/build/ps4/third_party/SDL3/include ${MESA_SRC}/include ${MESA_SRC}/src/gallium/frontends/ps4
    ${THIRD_PARTY}/mbedtls/include ${THIRD_PARTY}/mbedtls/library
    ${THIRD_PARTY}/miniupnpc/include ${THIRD_PARTY}/miniupnpc/src)
target_compile_definitions(eboot PRIVATE OPENCE_PS4_VERSION="${OPENCE_VERSION}"
    MINIUPNP_STATICLIB MINIUPNPC_SET_SOCKET_TIMEOUT MINIUPNPC_GET_SRC_ADDR)
target_compile_options(eboot PRIVATE -Wno-everything)
set_source_files_properties(${HOST_SOURCES} PROPERTIES COMPILE_OPTIONS "-Wall;-Wno-unused-function")
set_source_files_properties(${HOST_POSIX_SOURCES} PROPERTIES COMPILE_OPTIONS "-include;${HOST}/host_posix_compat.h")
if(EXISTS ${LINUX_SRC}/posix_browser.c)
    # the game list's requests (browser.c): http over posix_net's sockets, https with Mbed TLS;
    # HALO_PS4 selects the pinned console roots (port/console/https/console_https_roots.c)
    set_source_files_properties(${LINUX_SRC}/posix_browser.c PROPERTIES COMPILE_OPTIONS
        "-include;${HOST}/host_posix_compat.h;-DHALO_GAME_BROWSER;-DHALO_PS4=1")
endif()

# Mesa: RADV as whole archives, as Mesa's own shared-library link has it: its dispatch tables refer to entry points
# through weak symbols, which don't pull archive members (they'd silently be NULL); libvulkan_radeon.a holds the
# Vulkan runtime too. Zink and Mesa's GL with the PS4 frontend as ordinary archives (Zink carries its own copy of
# the Vulkan dispatch tables, which RADV's then stand for).
set(RADV_LIBS
    src/amd/vulkan/libvulkan_radeon.a src/amd/common/libamd_common.a src/amd/compiler/libaco.a
    src/amd/addrlib/libaddrlib.a src/vulkan/util/libvulkan_util.a src/compiler/spirv/libvtn.a src/compiler/nir/libnir.a
    src/compiler/libcompiler.a src/util/libmesa_util.a src/util/libmesa_util_simd.a src/util/libmesa_util_clflush.a
    src/util/libmesa_util_clflushopt.a src/util/libparson.a src/util/libxmlconfig.a src/util/blake3/libblake3.a
    src/c11/impl/libmesa_util_c11.a)
set(GL_LIBS
    src/gallium/frontends/ps4/libps4gl.a src/gallium/drivers/zink/libzink.a src/gallium/auxiliary/libgallium.a
    src/mesa/libmesa.a src/mesa/libmesa_sse41.a src/mesa/glapi/glapi/libglapi_bridge.a src/mesa/glapi/shared-glapi/libglapi.a
    src/compiler/glsl/libglsl.a src/compiler/glsl/glcpp/libglcpp.a)
list(TRANSFORM RADV_LIBS PREPEND "${PS4_MESA_BUILD}/")
list(TRANSFORM GL_LIBS PREPEND "${PS4_MESA_BUILD}/")
target_link_libraries(eboot PRIVATE --whole-archive ${RADV_LIBS} --no-whole-archive ${GL_LIBS} ${PS4_SYSROOT}/lib/libz.a)
# the Vulkan renderer's shader compiler (glslang's C interface, built for the PS4 in the sysroot)
target_link_libraries(eboot PRIVATE ${PS4_SYSROOT}/lib/libglslang.a ${PS4_SYSROOT}/lib/libglslang-default-resource-limits.a)
target_link_libraries(eboot PRIVATE
    SceSysmodule SceSystemService SceUserService SceVideoOut SceAudioOut ScePad SceNet SceNetCtl SceImeDialog)
# the Piglet probe (host_piglet_probe.c): Sony's OpenGL ES and its shader table;
# the modules themselves are loaded from the console's own card at run time
target_link_libraries(eboot PRIVATE ScePigletv2VSH ScePrecompiledShaders)
ps4_add_eboot(eboot)
