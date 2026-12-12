# OpenCE for PS4

**Halo: Combat Evolved, native on the PlayStation 4.** The game's own code, rebuilt from
[ChupathingyCE](https://github.com/ChupathingyCE/chupathingyce) as 32-bit x86 code, runs on a small
PS4 host that answers its system calls, pads, sound and video. It is not an emulator.

> **Unofficial fan project.** Not affiliated with, endorsed by or sponsored by Microsoft, Halo
> Studios or Sony Interactive Entertainment. Halo: Combat Evolved and its characters are
> Microsoft's; this non-commercial port uses the game's content under Microsoft's
> [Game Content Usage Rules](https://www.xbox.com/en-US/developers/rules). No game data is
> distributed: you supply your own copy. See [NOTICE](../NOTICE) and [CREDITS](../CREDITS.md).

## What it is

- **The guest**: the game, ChupathingyCE's platform layer and a small runtime, built as x32 code
  (64-bit instructions, 32-bit pointers) into one image above the Xbox's memory window.
- **The host (the eboot)**: maps that memory below 4 GB, runs the game's threads, and answers its
  imports — files, clocks, futexes, the DualShock 4s, sound, and Vulkan.
- **The renderer**: the game's own Vulkan renderer on the console's RADV (AMD Liverpool), with
  Zink/OpenGL ES as a fallback (`display.renderer = "gl"`). 1920×1080, MSAA 2x, the loading picture,
  and asynchronous shader/pipeline compilation so new content does not hitch.

## Requirements

- A PS4 with GoldHEN (tested on a PS4 Pro, firmware 9.00).
- Your own copy of Halo: Combat Evolved (its `maps/` folder).
- A way to copy files: USB, or FTP to GoldHEN's server.

## Installing

1. Install the `.pkg` with GoldHEN's package installer (or put it in `/data/pkg` and use the
   settings' installer).
2. Put your game's `maps/` folder at `/data/OpenCE/maps/` (it needs `ui.map` and the level `.map`
   files). A package built with your maps works too — never share such a package.
3. Start it from the home screen. Settings, saves and caches live in `/data/OpenCE/`
   (`config.toml`, `save/`, `opence.log`).

The first run builds shader and pipeline caches as it goes; later runs are smoother. Deleting
`/data/OpenCE/save/vk_cache` only costs that one-time work again.

## Controls

The game's own controls on a DualShock 4; no setup. The PS4's Share menu takes screenshots and
clips of the output. Console builds have no keyboard/mouse and none of the desktop port's overlay
menus — the game's own menus are used.

## Settings

`/data/OpenCE/config.toml`. Read at start; change, then restart the game.

| setting | default | |
|---|---|---|
| `display.renderer` | `"vulkan"` | `"gl"` is the OpenGL ES fallback |
| `display.resolution_limit` | `"native"` | lines drawn (1920×1080 here); `"720"`, `"900"`, any number |
| `display.anti_aliasing` | `"msaa2x"` | `"off"`, `"msaa2x"`, `"msaa4x"`, `"msaa8x"` (the GL fallback also has `fxaa`, `smaa`, `ssaa2x`) |
| `display.vk_async` | `true` | new pipelines on the compile thread; a draw waits 3 ms, then is skipped until ready |
| `display.loading_screen_campaign_seconds` | `2.0` in this port's console config | how long the loading picture is held |
| `display.stats_log` | `true` in this port's console config | a `STATS fps=…` line a second in `opence.log` |

Development switches: `debug.vk_validation`, `debug.vk_present_marker`, `debug.gpu_stats`.

## What works

Boot to the menu, the campaign (cutscenes, gameplay, profile creation, saves, checkpoints,
Save & Quit → Continue, restart), Chupathingy's loading picture (the Xbox's own `loading.tga` when your maps folder has one), and a clean exit. 1080p at 60 fps
with V-Sync. A scene visited for the first time builds its shaders and pipelines as it goes, so
entering a new area can hitch for a second or two while that happens; the cache keeps it for later
runs.

## Known limits

- **No NEO mode yet**: 1080p on every PS4. The plan is 1080p on a base/slim console and 2160p on a
  Pro once NEO works with this stack.
- The shield/health meter's **background frame** is the game's own and is visible when the meter is
  empty; it is only noticeable at 1080p (the game drew it at 480p too).
- The desktop port's overlay menus and internal-resolution screenshots are not in console builds.
- Sony's Piglet (OpenGL ES) cannot run this renderer: it is ES 2.0. See
  [docs/PIGLET-NOTES.md](docs/PIGLET-NOTES.md).

## Versions

The PS4 port has its own release numbers: **v1.00** is the first public release, then v1.01,
v1.02, … The package's version is the same two-digit form (01.00, 01.01, …). These are separate
from ChupathingyCE's releases (its `VERSION` and build identity still name the engine this port
is based on).

## Building it

See [docs/BUILDING.md](docs/BUILDING.md). Title ID `OPCE00001`.

## Credits

ChupathingyCE and OpenCE and their contributors; see [CREDITS.md](CREDITS.md). The PS4 host layer
comes from OpenCE-PS4 (AGPL-3.0); the game tree is GPL-3.0 (see [LICENSE](LICENSE)).
