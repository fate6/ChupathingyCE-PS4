# Building OpenCE for PS4

The port is one repository: the game (guest), the PS4 host (eboot), the toolchain files and the
scripts that make a package. This is the fast path; the same steps are what the release packages use.

## Pieces

- **The guest** — the game as x32 code, configured by `configure.py --console-port port/ps4` and
  built by `ninja ps4` (`port/ps4/build.py`), linked at 0x88000000 with musl.
- **The eboot** — the PS4 host (`port/ps4/host`), the platform layer, the Vulkan backend
  (`eboot/port`) and the game's Vulkan renderer, built by CMake (`eboot/ps4/CMakeLists.txt`) with
  the PacBrew OpenOrbis toolchain, and linked against static Mesa (RADV + Zink) and glslang.
- **The package** — `eboot/scripts/make-pkg.sh` with the OpenOrbis tools.

## Prerequisites

- Ubuntu (WSL is what the port was built on).
- **OpenOrbis** (PacBrew's PS4 toolchain) at `/opt/pacbrew/ps4/openorbis` with its sysroot, and the
  PS4 libc sysroot the port uses at `~/opence-build/sysroot`.
- **clang-22**, `ld.lld-22`, `llvm-ar-22`, `llvm-nm-22` for the x32 guest.
- `cmake`, `ninja`, `git`, `python3`.
- **Mesa for the PS4**: RADV over GNM, Zink and the PS4 GL frontend
  (`src/gallium/frontends/ps4`), built as static libraries. The eboot links them from
  `MESA_BUILD_DIR`; `eboot/scripts/build-mesa.sh` is the port-era recipe, and the PS4 frontend and
  swapchain patches are the kit Mesa the port was developed with. `build-chupa.sh` does not build
  Mesa, it expects `$MESA_BUILD_DIR/src/gallium/frontends/ps4/libps4gl.a` to exist.

## Build

```sh
git clone https://github.com/fate6/ChupathingyCE-PS4.git
cd ChupathingyCE-PS4
OPENCE_VERSION=01.00 bash eboot/scripts/build-chupa.sh
```

A fresh checkout has no `build.ninja`: the script configures the guest itself (it downloads musl and
SDL3's headers once). The result is `eboot/out/OpenCE-v01.00.pkg`.

Useful environment variables:

| variable | |
|---|---|
| `OPENCE_VERSION` | required; `XX.YY`, the package's version |
| `OPENCE_MAPS` | a maps folder to put in the package (empty: none; the console's own `/data/OpenCE/maps` is used). A package with your maps is yours alone |
| `MESA_SRC`, `MESA_BUILD_DIR` | the Mesa tree and its build (default `~/opence-kit-mesa`, `~/opence-kit-mesa-build`) |
| `OPENCE_EBOOT_BUILD` | the eboot's CMake build directory (default `~/chupa-eboot`) |
| `OPENCE_EBOOT_ONLY=1` | skip the guest build |
| `SFO_STYLE`, `PS4_PAID`, `PS4_ATTRIBUTE` | package metadata (the RetroArch SFO for the Piglet probe, NEO's attribute bit, …) |
| `NO_MODULES=0` | include the toolchain's sample modules in the package (off by default; they are not needed) |

## Home-screen art

The package needs `sce_sys/icon0.png` and `sce_sys/pic1.png`. With Pillow installed,
`scripts/make-art.py` draws them from your own `art/background.png` (ignored by git). Without it,
a pair kept in `scripts/art` is used; a checkout without one gets a plain placeholder
(`make-placeholder-art.py`, no game art).

## Install and debug

Copy the `.pkg` to the console (FTP: `put out/OpenCE-vXX.YY.pkg /data/pkg/`), install it with
GoldHEN, and start it. Logs are in `/data/OpenCE/opence.log` (the host's) and
`/data/OpenCE/logs/debug.txt` (the game's). `display.stats_log = true` adds a frame-rate line a
second. `debug.vk_validation` turns on Vulkan validation when the build carries the layer.

## License

The game tree is GPL-3.0; the PS4 eboot and scripts are AGPL-3.0 (`eboot/LICENSE`). See `NOTICE`.
