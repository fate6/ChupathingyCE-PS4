"""Ninja rules for the PS4 build's guest (``ninja ps4``).

The PS4 port (port/ps4/README.md) runs the game as the Android port does
(port/android/README.md): as ILP32 code, 32-bit pointers as the game's data
formats require, inside a 64-bit process. On the PS4's x86-64 that is x32
code: 64-bit instructions with 32-bit pointers, which clang compiles for
x86_64-linux-gnux32. This graph builds

- the guest image, build/ps4/halo_guest.elf: the game sources, the platform
  layer shared with the Linux port (port/linux/src) and the guest runtime the
  Android port's guest uses too (port/android/guest/runtime) with a subset of
  musl as its C library (its x32 arch in port/ps4/guest/libc), linked at a
  fixed address below 4 GB;
- the host's generated sources, build/ps4/host: its import table and the
  guest's system call numbers.

The host itself (port/ps4/host), a PS4 executable, is built with the PS4
toolchain outside this graph (port/ps4/README.md).
"""

import subprocess
import sys
from pathlib import Path
from typing import Any, Dict, List

from .android_build import (EXPAT_DIR, EXPAT_SOURCES, KCP_DIR, MONOCYPHER_DIR, MUSL_DIRECTORIES, MUSL_EXCLUDE,
                            MUSL_FILES, MUSL_SHA256, MUSL_THREAD_PREFIXES, MUSL_URL, MUSL_VERSION, SDL_COMMIT, SDL_TAG,
                            SDL_URL, TOML_DIR, VARIADIC_PROTOTYPE_FILES, ZLIB_DEFINES, ZLIB_DIR, ZLIB_SOURCES)
from .linux_build import (LINUX_PROFILE, MUSL_MATH_DIR, QRCODEGEN_DIR, STB_DIR, XDK_INCLUDE, compile_launcher,
                          game_defines_and_includes, game_sources, musl_math_sources,
                          opus_cflags, opus_sources, pgo_profile, profile_use_flags, updater_defines, xdk_headers)
from .embed_assets import hud_assets_build, hud_configure_inputs, ui_fonts_build
from .host_sources import director_sources
from .ninja_syntax import Writer

# (this tree keeps stb_vorbis beside the other third-party sources)
STB_VORBIS_SOURCE = Path("port/third_party/stb/stb_vorbis.c")


def configuration_defines(sln: Any) -> List[str]:
    """configure.py's --release define, as the native ports give it"""
    return ["-DHALO_RELEASE"] if getattr(sln, "port_release", False) else []

PORT_DIR = Path("port/ps4")
ANDROID_DIR = Path("port/android")
LINUX_DIR = Path("port/linux")
BUILD = Path("build/ps4")
THIRD_PARTY = BUILD / "third_party"
MUSL_DIR = THIRD_PARTY / f"musl-{MUSL_VERSION}"
SDL_DIR = THIRD_PARTY / "SDL3"

# The guest ABI: x32. musl is the C library; the process is the PS4's, whose
# kernel the guest never calls (its system calls go to the host).
GUEST_ABI_FLAGS = [
    "--target=x86_64-linux-gnux32",
    # the ILP32 guest's code paths, the OpenGL ES renderer's, and the
    # console's (in the port's sources, each its own macro)
    "-DHALO_X32_GUEST=1",
    # their renderer's OpenGL ES path (the old name, HALO_GLES, is gone)
    "-DHALO_GL_ES=1",
    # the game's Vulkan renderer (d3d8_vk.inl; the host backend is
    # port/android/host/host_vk*.c, boarded on the PS4 WSI), selectable at
    # start (display.renderer = "vulkan"); OpenGL ES stays the default
    "-DHALO_VULKAN=1",
    # a console's build: MCC maps and Steam content compile out (HALO_MCC 0,
    # halo_port_features.h)
    "-DHALO_CONSOLE=1",
    "-DHALO_PS4=1",
    # this port's Delta Peer platform number: PS4 (delta.h's _delta_platform_ps4;
    # without it local_platform() falls through to the Linux PC platform)
    "-DHALO_DELTA_PLATFORM=_delta_platform_ps4",
    # the PS4's AMD Jaguar (SSE4.2, AVX, F16C, no AVX2)
    "-march=btver2",
    "-nostdinc",
    "-fshort-wchar",
    "-fno-stack-protector",
    "-fno-unwind-tables",
    "-fno-asynchronous-unwind-tables",
    "-femulated-tls",
    # RIP-relative addressing: the image runs above 2 GB
    "-fPIE",
    # no fused multiply-add: the game was written for x87/SSE arithmetic
    # (as the Android guest)
    "-ffp-contract=off",
    "-O2",
]

# as the Linux build (tools/linux_build.py), minus what only 32-bit x86 needs
GUEST_CODE_FLAGS = [
    "-fms-extensions",
    "-fcommon",
    "-fno-strict-aliasing",
    "-fwrapv",
    "-fno-delete-null-pointer-checks",
    "-fno-omit-frame-pointer",
    *(f"-fno-builtin-{name}" for name in (
        "wcslen", "wcsnlen", "wcschr", "wcsrchr", "wcscmp", "wcsncmp", "wcscpy",
        "wcsncpy", "wcscat", "wcsncat", "wmemchr", "wmemcmp", "wmemcpy",
        "wmemmove", "wmemset",
    )),
]


def fetch_third_party() -> None:
    """Download musl and SDL3's headers (configure time, once)."""
    import hashlib
    THIRD_PARTY.mkdir(parents=True, exist_ok=True)
    if not MUSL_DIR.is_dir():
        print(f"Downloading {MUSL_URL}")
        archive = THIRD_PARTY / f"musl-{MUSL_VERSION}.tar.gz"
        subprocess.run(["curl", "-sSfL", "-o", str(archive), MUSL_URL], check=True)
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        if digest != MUSL_SHA256:
            archive.unlink()
            raise SystemExit(f"{MUSL_URL}: SHA-256 {digest}, not the pinned {MUSL_SHA256}")
        subprocess.run(["tar", "xzf", archive.name], cwd=THIRD_PARTY, check=True)
        archive.unlink()
    if not SDL_DIR.is_dir():
        print(f"Cloning SDL3 {SDL_TAG} (its headers)")
        subprocess.run(["git", "clone", "-q", "--depth", "1", "--branch", SDL_TAG, SDL_URL, str(SDL_DIR)],
                       check=True)
        commit = subprocess.run(["git", "-C", str(SDL_DIR), "rev-parse", "HEAD"], capture_output=True, text=True,
                                check=True).stdout.strip()
        if commit != SDL_COMMIT:
            raise SystemExit(f"SDL3 {SDL_TAG} is {commit}, not the pinned {SDL_COMMIT}")


def _musl_sources() -> List[Path]:
    """The Android guest's subset of musl (tools/android_build.py), from this
    build's copy."""
    src = MUSL_DIR / "src"
    result = set()
    for directory in MUSL_DIRECTORIES:
        for path in (src / directory).glob("*.c"):
            result.add(path)
    for name in MUSL_FILES:
        result.add(src / name)
    for path in (src / "thread").glob("*.c"):
        if path.name.startswith(MUSL_THREAD_PREFIXES):
            result.add(path)
    sources = []
    for path in sorted(result):
        relative = path.relative_to(src).as_posix()
        if relative in MUSL_EXCLUDE or any(relative.startswith(e + "/") for e in MUSL_EXCLUDE):
            continue
        sources.append(path)
    return sources


def ps4_configure_inputs() -> List[Path]:
    return [Path(__file__), PORT_DIR / "guest", PORT_DIR / "host", ANDROID_DIR / "guest" / "runtime",
            LINUX_DIR / "src", *hud_configure_inputs()]


def generate_ps4_build(n: Writer, sln: Any) -> None:
    gl_include_root = getattr(sln, "ps4_gl_include", None)
    config_path = LINUX_DIR / "port.json"
    if not gl_include_root or not config_path.is_file():
        n.comment("PS4 build: pass --ps4-gl-include (the Khronos OpenGL ES headers, such as Mesa's include/)")
        return
    gl_include_root = Path(gl_include_root)
    if not (gl_include_root / "GLES3" / "gl32.h").is_file():
        print(f"PS4 build disabled: no GLES3/gl32.h in {gl_include_root}", file=sys.stderr)
        return
    try:
        fetch_third_party()
    except (subprocess.CalledProcessError, OSError) as error:
        print(f"PS4 build disabled: cannot fetch musl/SDL3 ({error})", file=sys.stderr)
        return
    import json
    config: Dict[str, Any] = json.loads(config_path.read_text(encoding="utf-8"))

    guest_cc = getattr(sln, "ps4_guest_cc", None) or "clang"
    guest_dir = BUILD / "guest"
    obj_dir = guest_dir / "obj"
    gen_dir = guest_dir / "gen"
    host_gen = BUILD / "host"
    libc_include = guest_dir / "libc_include"
    libc_internal = guest_dir / "libc_internal"
    arch = PORT_DIR / "guest" / "libc" / "arch" / "x32_guest"
    runtime_dir = ANDROID_DIR / "guest" / "runtime"
    semantics_header = Path("build/linux/halo_msvc_semantics.h")
    platform_semantics_header = Path("build/linux/platform_msvc_semantics.h")
    prefix_header = LINUX_DIR / "include" / "halo_linux_prefix.h"
    image = BUILD / "halo_guest.elf"
    python = "$python"

    n.comment("PS4 build (ninja ps4): the guest image; see port/ps4/README.md")
    n.variable("ps4_guest_cc", guest_cc)
    n.variable("ps4_guest_ld", getattr(sln, "ps4_guest_ld", None) or "ld.lld")
    n.variable("ps4_guest_ar", getattr(sln, "ps4_guest_ar", None) or "llvm-ar")

    # ---------- generated headers and sources

    alltypes = libc_include / "bits" / "alltypes.h"
    syscall_h = libc_include / "bits" / "syscall.h"
    version_h = libc_internal / "version.h"
    n.rule(name="ps4_alltypes", command=f"sed -f {MUSL_DIR}/tools/mkalltypes.sed $in > $out",
           description="PS4 MUSL $out")
    n.build(outputs=alltypes, rule="ps4_alltypes",
            inputs=[arch / "bits" / "alltypes.h.in", MUSL_DIR / "include" / "alltypes.h.in"])
    n.rule(name="ps4_syscall_h", command="cp $in $out && sed -n -e s/__NR_/SYS_/p < $in >> $out",
           description="PS4 MUSL $out")
    n.build(outputs=syscall_h, rule="ps4_syscall_h", inputs=arch / "bits" / "syscall.h.in")
    # the same numbers for the host, which translates them (port/ps4/host/host_syscall.c), named apart from
    # its own system's
    host_syscall_h = host_gen / "guest_syscall_numbers.h"
    n.rule(name="ps4_host_syscall_h", command="sed -n -e 's/^#define __NR_/#define GUEST_SYS_/p' < $in > $out",
           description="PS4 HOST $out")
    n.build(outputs=host_syscall_h, rule="ps4_host_syscall_h", inputs=arch / "bits" / "syscall.h.in")
    n.rule(name="ps4_version_h", command=f"echo '#define VERSION \"{MUSL_VERSION}\"' > $out",
           description="PS4 MUSL $out")
    n.build(outputs=version_h, rule="ps4_version_h")

    gl32 = gl_include_root / "GLES3" / "gl32.h"
    gl2ext = gl_include_root / "GLES2" / "gl2ext.h"
    guest_gl_c = gen_dir / "guest_gl.c"
    gl_imports = gen_dir / "gl_imports.list"
    n.rule(
        name="ps4_gl_stubs",
        # (six integer argument registers on x86-64)
        command=(f"{python} tools/android_gl_stubs.py --integer-registers 6 {LINUX_DIR}/src/gl.h {gl32} {gl2ext} "
                 f"{guest_gl_c} {gl_imports}"),
        description="PS4 GL STUBS",
    )
    n.build(outputs=[guest_gl_c, gl_imports], rule="ps4_gl_stubs",
            implicit=[Path("tools/android_gl_stubs.py"), LINUX_DIR / "src" / "gl.h"])

    guest_posix_c = gen_dir / "guest_posix.c"
    posix_imports = gen_dir / "posix_imports.list"
    n.rule(name="ps4_posix_stubs",
           command=f"{python} tools/android_posix_stubs.py {LINUX_DIR}/src/posix.h {LINUX_DIR}/src/browser_http.h {guest_posix_c} {posix_imports}",
           description="PS4 POSIX STUBS")
    n.build(outputs=[guest_posix_c, posix_imports], rule="ps4_posix_stubs",
            implicit=[Path("tools/android_posix_stubs.py"), LINUX_DIR / "src" / "posix.h",
                      LINUX_DIR / "src" / "browser_http.h"])

    imports_s = gen_dir / "imports.s"
    host_table_c = host_gen / "host_import_table.c"
    n.rule(
        name="ps4_imports",
        command=f"{python} tools/android_imports.py --arch x86_64 --host-table {host_table_c} {imports_s} $in",
        description="PS4 IMPORTS",
    )
    n.build(outputs=[imports_s, host_table_c], rule="ps4_imports",
            inputs=[PORT_DIR / "host_imports.list", posix_imports, gl_imports],
            implicit=[Path("tools/android_imports.py")])

    generated_headers = [*xdk_headers(), alltypes, syscall_h, version_h, semantics_header, platform_semantics_header]

    # ---------- guest compilation

    n.rule(
        name="ps4_guest_cc",
        command=f"{compile_launcher(sln)}$ps4_guest_cc -MMD -MF $out.d $cflags -c $in -o $out",
        description="PS4 CC $out",
        depfile="$out.d",
        deps="gcc",
    )
    n.rule(name="ps4_guest_as", command="$ps4_guest_cc --target=x86_64-linux-gnux32 -c $in -o $out",
           description="PS4 AS $out")

    # clang's own headers after musl's: the x86 intrinsics (opus includes
    # xmmintrin.h where SSE is available)
    resource_dir = subprocess.run([guest_cc, "-print-resource-dir"], capture_output=True, text=True).stdout.strip()
    libc_includes = [
        f"-isystem {libc_include}", f"-isystem {arch}", f"-isystem {MUSL_DIR}/arch/generic",
        f"-isystem {MUSL_DIR}/include", *([f"-idirafter {resource_dir}/include"] if resource_dir else []),
    ]
    guest_abi = " ".join(GUEST_ABI_FLAGS + [
        f"-DHALO_CONSOLE_PLAYERS={int(getattr(sln, 'console_players', 16) or 16)}",
        "-DHALO_CUSTOM_EDITION", "-DHALO_MAP_LIST",
        # the PC port's game list and Chupathingy online menus (ONLINE GAMES, ONLINE
        # CO-OP, SELECT MAP, GAME SETUP, the hosted lobby; HALO_GAME_BROWSER)
        "-DHALO_GAME_BROWSER"]
                         + configuration_defines(sln))
    guest_code = " ".join(GUEST_CODE_FLAGS)
    # profile-guided optimisation with the Linux build's profile (as the
    # Android guest: the game and platform code are the same). (No link-time
    # optimisation: ld.lld takes x32 bitcode for 64-bit ELF.)
    profile = pgo_profile(sln, None, [LINUX_PROFILE], guest_cc)
    profile_flags = " ".join(profile_use_flags(profile) + ["-Wno-backend-plugin"])
    lto_flags = ""

    def guest_object(source: Path, cflags: str, prefix: str = "") -> Path:
        obj = obj_dir / prefix / Path(str(source).lstrip("/")).with_suffix(".o")
        if str(source).startswith(str(BUILD)):
            obj = obj_dir / prefix / source.relative_to(BUILD).with_suffix(".o")
        n.build(outputs=obj, rule="ps4_guest_cc", inputs=source,
                implicit=generated_headers + ([profile] if profile and "-fprofile-use" in cflags else []),
                variables={"cflags": cflags})
        return obj

    # musl
    musl_cflags = " ".join([
        guest_abi, "-std=c99", "-ffreestanding", "-fno-common", "-D_XOPEN_SOURCE=700", "-w",
        f"-I{arch}", f"-I{MUSL_DIR}/arch/generic", f"-I{libc_internal}",
        f"-I{MUSL_DIR}/src/include", f"-I{MUSL_DIR}/src/internal", f"-I{libc_include}", f"-I{MUSL_DIR}/include",
    ])
    musl_objects = [guest_object(source, musl_cflags, "musl") for source in _musl_sources()]
    libguestc = guest_dir / "libguestc.a"
    n.rule(name="ps4_ar", command="rm -f $out && $ps4_guest_ar rcs $out @$out.rsp", description="PS4 AR $out",
           rspfile="$out.rsp", rspfile_content="$in_newline")
    n.build(outputs=libguestc, rule="ps4_ar", inputs=musl_objects)

    # the game
    objects: List[Path] = []
    game_flags = [
        "-std=gnu89", "-D__STRICT_ANSI__", "-w",
        "-Wno-error=incompatible-pointer-types",
        "-Wno-error=incompatible-function-pointer-types",
        "-Wno-error=int-conversion",
        "-Wno-error=implicit-function-declaration",
        "-Wno-error=implicit-int",
        "-Wno-error=return-type",
    ]
    game_cflags = " ".join([
        guest_abi, guest_code, " ".join(game_flags), profile_flags, lto_flags,
        f"-include {prefix_header}", f"-include {semantics_header}",
        f"-I{LINUX_DIR}/include",
        f"-iquote {Path(config['game_sources'])}",
        game_defines_and_includes(config), *libc_includes, f"-idirafter {XDK_INCLUDE}",
    ])
    for source in game_sources(config):
        cflags = game_cflags
        if source.as_posix() == "source/main/main.c":
            cflags += " " + updater_defines(getattr(sln, "port_release", False))
        if source.as_posix() in VARIADIC_PROTOTYPE_FILES:
            # (x86-64 passes floats and variadic arguments as AArch64 does not
            # for 32-bit x86: the same prototypes the Android guest needs)
            cflags += f" -include {ANDROID_DIR}/include/halo_android_variadic_prototypes.h"
        objects.append(guest_object(source, cflags))
    for source in sorted(Path(config["game_sources"]).glob("*.c")):
        objects.append(guest_object(source, game_cflags))

    # the dedicated server's director, with the game browser (port/linux/host)
    for source in director_sources():
        objects.append(guest_object(source, game_cflags))

    # the platform layer shared with Linux, and the guest runtime
    platform_cflags = " ".join([
        guest_abi, guest_code, "-std=gnu11", "-D_GNU_SOURCE", "-DHALO_LINUX_PLATFORM_LAYER", "-w", profile_flags, lto_flags,
        f"-include {prefix_header}", f"-include {platform_semantics_header}",
        f"-I{LINUX_DIR}/src", f"-I{LINUX_DIR}/include", f"-I{runtime_dir}",
        f"-I{ANDROID_DIR}/include", f"-I{ANDROID_DIR}/host", f"-I{TOML_DIR}", f"-I{EXPAT_DIR}", f"-I{KCP_DIR}", f"-I{QRCODEGEN_DIR}",
        f"-I{MONOCYPHER_DIR}", f"-I{STB_DIR}", f"-I{ZLIB_DIR}", "-Isource -Isource/cseries",
        f"-I{SDL_DIR}/include", f"-I{gl_include_root}", *libc_includes, f"-idirafter {XDK_INCLUDE}",
    ])
    guest_host_only = {"memory_watch.c"}  # replaced by guest_memory_watch.c
    # (the overlay's fonts: stb_truetype; their data, tools/embed_assets.py --fonts)
    guest_posix = {"posix_ui_font.c": f"-I{STB_DIR}"}
    for source in sorted((LINUX_DIR / "src").glob("*.c")):
        if source.name in guest_posix:
            objects.append(guest_object(source, f"{platform_cflags} {guest_posix[source.name]}"))
            continue
        if source.name.startswith("posix_") or source.name in guest_host_only:
            continue
        objects.append(guest_object(source, platform_cflags))
    for source in (hud_assets_build(n, "ps4", gen_dir / "hud_hires_assets.c")
                   + ui_fonts_build(n, "ps4", gen_dir / "ui_fonts.c", sln)):
        objects.append(guest_object(source, platform_cflags))
    # Link Profile's QR code (port/third_party/qrcodegen; browser.c)
    objects.append(guest_object(QRCODEGEN_DIR / "qrcodegen.c", platform_cflags))
    objects.append(guest_object(TOML_DIR / "tomlc17.c", platform_cflags))
    for name in EXPAT_SOURCES:
        objects.append(guest_object(EXPAT_DIR / name, platform_cflags))
    objects.append(guest_object(KCP_DIR / "ikcp.c", platform_cflags))
    for source in opus_sources():
        objects.append(guest_object(source, " ".join([opus_cflags(guest_abi), *libc_includes])))
    for name in ("monocypher.c", "monocypher-ed25519.c"):
        objects.append(guest_object(MONOCYPHER_DIR / name, platform_cflags))
    for name in ZLIB_SOURCES:
        objects.append(guest_object(ZLIB_DIR / name, " ".join([platform_cflags, *ZLIB_DEFINES])))
    musl_math_cflags = " ".join([
        guest_abi, "-std=gnu11", "-w", *libc_includes, f"-I{MUSL_MATH_DIR}/include",
        f"-include {MUSL_MATH_DIR}/include/libm.h",
    ])
    for source in musl_math_sources():
        objects.append(guest_object(source, musl_math_cflags))
    runtime_internal_cflags = " ".join([
        guest_abi, "-std=c99", "-ffreestanding", "-fno-common", "-D_XOPEN_SOURCE=700", "-D_GNU_SOURCE",
        f"-I{runtime_dir}", f"-I{ANDROID_DIR}/include",
        f"-I{arch}", f"-I{MUSL_DIR}/arch/generic", f"-I{libc_internal}",
        f"-I{MUSL_DIR}/src/include", f"-I{MUSL_DIR}/src/internal", f"-I{libc_include}", f"-I{MUSL_DIR}/include",
    ])
    runtime_cflags = " ".join([
        guest_abi, guest_code, "-std=gnu11", "-D_GNU_SOURCE",
        f"-I{runtime_dir}", f"-I{ANDROID_DIR}/include", f"-I{LINUX_DIR}/src",
        f"-I{SDL_DIR}/include", f"-I{gl_include_root}", *libc_includes,
    ])
    for source in sorted(runtime_dir.glob("*.c")):
        if source.name in ("guest_thread.c", "guest_start.c"):
            objects.append(guest_object(source, runtime_internal_cflags))
        elif source.name == "guest_memory_watch.c":
            objects.append(guest_object(source, platform_cflags))
        else:
            objects.append(guest_object(source, runtime_cflags))
    # the guest's SDL functions the runtime's guest_sdl.c does not answer, and the
    # desktop units' gaps (port/ps4/guest; the Switch's guest_sdl_switch.c and
    # game_console_gaps.c are the same shape)
    for source in sorted((PORT_DIR / "guest").glob("*.c")):
        objects.append(guest_object(source, runtime_cflags))
    objects.append(guest_object(guest_gl_c, runtime_cflags))
    objects.append(guest_object(guest_posix_c, runtime_cflags))
    imports_o = obj_dir / "gen" / "imports.o"
    n.build(outputs=imports_o, rule="ps4_guest_as", inputs=imports_s)
    objects.append(imports_o)

    # ---------- the guest image

    linker_script = PORT_DIR / "guest" / "guest.ld"
    n.rule(
        name="ps4_guest_link",
        command=(f"$ps4_guest_ld -m elf32_x86_64 -static -nostdlib -T {linker_script} "
                 f"-O2 -Map $out.map -o $out @$out.rsp {libguestc}"),
        description="PS4 LINK $out",
        rspfile="$out.rsp",
        rspfile_content="$in_newline",
    )
    n.build(outputs=image, rule="ps4_guest_link", inputs=objects, implicit=[libguestc, linker_script])

    # the internet play's brokers, beside the image for the package
    staged_brokers = BUILD / "brokers.txt"
    n.rule(name="ps4_copy", command="cp $in $out", description="PS4 STAGE $out")
    n.build(outputs=staged_brokers, rule="ps4_copy", inputs=Path("port/assets/network/brokers.txt"))
    n.build(outputs="ps4", rule="phony",
            inputs=[image, host_table_c, host_syscall_h, staged_brokers])
    n.newline()
