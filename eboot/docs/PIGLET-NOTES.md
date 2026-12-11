# Piglet (PS4 OpenGL ES) — what we learned

Written 2026-12-11 while probing Sony's OpenGL ES for OpenCE. Kept because it applies to any
PS4 homebrew that might want Piglet, not just this port.

## What it is

`libScePigletv2VSH` is Sony's OpenGL ES + EGL implementation (the browser and system apps use it).
It is a normal system module, loaded at run time; it is never shipped in a package. It talks to
GNM/VideoOut itself, so it is an alternative to Mesa/Zink or RADV, not a layer over them.

**Bottom line for a modern GL renderer: Piglet is OpenGL ES 2.0 only.** An ES 3 context request is
not an error — Piglet silently returns an ES 2.0 context (`GL_VERSION "OpenGL ES 2.0 Piglet"`,
`GL_SHADING_LANGUAGE_VERSION "OpenGL ES GLSL ES 2.0"`). Anything that uses ES 3 core (VAOs,
`glMapBufferRange`, `glDrawBuffers`, instanced arrays as core, integer textures, MRT, …) cannot run
on it. It is still useful for ES 2 ports (the SM64 port is the in-the-wild proof).

## Modules and paths

On a retail/GoldHEN console they live in:

```
/data/self/system/common/lib/libScePigletv2VSH.sprx    <- GLES + EGL
/data/self/system/common/lib/libSceShaccVSH.sprx       <- GLSL compiler, load first
```

`libScePrecompiledShaders.sprx` was **not** on this console's card, but `sceKernelLoadStartModule`
still loads it from the sandbox-word path the OpenOrbis sample uses:

```
/<sandbox word>/common/lib/libScePrecompiledShaders.sprx   <- e.g. /BWTtJxwc20/...
```

So try, in order: `/data/self/system/common/lib/<name>`, `/system/common/lib/<name>`, then
`/<sceKernelGetFsSandboxRandomWord()>/common/lib/<name>`. A failed load returns
`0x80020002`; treat PrecompiledShaders as optional, Piglet and Shacc as required.

Load them with `sceKernelLoadStartModule(path, 0, NULL, 0, NULL, NULL)` and keep the returned
handle — it is needed for `sceKernelDlsym` (below).

## The gate: it only runs for system-authority apps

This is the part that wastes a day if unknown. With an ordinary homebrew SFO/PAID:

- `scePigletSetConfigurationVSH()` **succeeds**;
- `eglGetDisplay(EGL_DEFAULT_DISPLAY)` returns `EGL_NO_DISPLAY`, and `eglGetError()` is `0x3000`
  (EGL_SUCCESS) — no error, no display;
- the system log (klog) shows `[PIG]C-pglInitializeLibrary ... Failed to initialize platform layer`
  and `[PIG]E-eglGetDisplay ... Out of memory`.

Piglet checks the **process authority (PAID) and the app's SFO**. The known-good combination is
what the Super Mario 64 PS4 port uses (US: `UP0001-CUSA64001`):

| SFO entry | Value |
|---|---|
| `APP_TYPE` | `0` |
| `ATTRIBUTE` | `0x20814016` |
| `ATTRIBUTE2` | `0x6` |
| `CATEGORY` | `gde` |
| `FORMAT` | `obs` |
| `SYSTEM_VER` | `0x3fc` |

and PAID `0x3100000000000002` (RetroArch's, as used by love-ps4) in the fake SELF header, e.g. with
OpenOrbis `create-fself --paid 0x3100000000000002`. With that, `eglGetDisplay` works and
`eglInitialize` returns EGL 1.4 on this console (FW 13.52). The browser's PAID
`0x3800000000000035` got past `eglGetDisplay` in flat_z's writeup but then failed at
`eglCreateContext` with a compositor out-of-memory, so prefer the RetroArch values.

## Calling GL: core names are not in eglGetProcAddress

`eglGetProcAddress` resolves **extension** entry points only; it returned NULL for `glGetString`,
`glGetIntegerv`, `glGetStringi`. Resolve the core ones from the loaded module:

```c
void *p = NULL;
sceKernelDlsym((int32_t)piglet_handle, "glGetString", &p);
```

Do this rather than calling `glGetString` directly in an executable that also links Mesa's GL
(our eboot does): the direct symbol binds to Mesa's copy at link time and goes through a dispatch
table with no Piglet context.

## Configuration / EGL sequence that works

Exactly the OpenOrbis sample's values:

```c
OrbisPglConfig c = {0};
c.size = sizeof c;
c.flags = ORBIS_PGL_FLAGS_USE_COMPOSITE_EXT | ORBIS_PGL_FLAGS_USE_FLEXIBLE_MEMORY | 0x60;
c.processOrder = 1;
c.systemSharedMemorySize  = 250ull << 20;
c.videoSharedMemorySize   = 512ull << 20;
c.maxMappedFlexibleMemory = 170ull << 20;
c.drawCommandBufferSize   = 1 << 20;
c.lcueResourceBufferSize  = 1 << 20;
c.dbgPosCmd_0x40 = 1920; c.dbgPosCmd_0x44 = 1080;
c.unk_0x5C = 2;
scePigletSetConfigurationVSH(&c);

display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
eglInitialize(display, &major, &minor);          // 1.4 here
eglBindAPI(EGL_OPENGL_ES_API);
eglChooseConfig(... EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_WINDOW_BIT ...);
surface = eglCreateWindowSurface(display, config, &window, window_attrs); // window = {id,1920,1080}
context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctx_attrs);   // ES2
eglMakeCurrent(display, surface, surface, context);
```

The EGL window is a plain `{uint32_t id, width, height, padding}`; `EGLNativeWindowType` is either
that struct or `void *` depending on which EGL headers win the include order, so pass its address.

## What the probe measured on FW 13.52 (PS4 Pro)

```
GL_VERSION   OpenGL ES 2.0 Piglet
GL_RENDERER  Piglet
GL_VENDOR    Sony Interactive Entertainment Inc.
GLSL          OpenGL ES GLSL ES 2.0
config        RGBA8888, depth 16, stencil 8, samples 0
limits        tex 4096, cube 2048, renderbuffer 4096, attribs 16,
              vertex uniform vectors 256, fragment uniform vectors 224,
              texture units 16, varying vectors 15
```

Extensions:

```
GL_EXT_texture_compression_s3tc, _dxt1, _dxt3, _dxt5, _latc, _rgtc   (S3TC yes)
GL_ARB_texture_compression_bptc
GL_OES_texture_npot
GL_EXT_texture_filter_anisotropic
GL_EXT_texture_rg
GL_EXT_texture_storage
GL_OES_rgb8_rgba8, GL_OES_depth_texture, GL_OES_depth32, GL_OES_fbo_render_mipmap
GL_OES_texture_stencil8
GL_EXT_texture_format_BGRA8888, GL_EXT_read_format_bgra
GL_OES_texture_float, GL_OES_texture_half_float, GL_EXT_color_buffer_float,
GL_EXT_color_buffer_half_float, GL_OES_texture_float_linear, GL_OES_texture_half_float_linear
GL_OES_vertex_half_float, GL_OES_element_index_uint
GL_OES_compressed_ETC1_RGB8_texture
GL_OES_standard_derivatives, GL_EXT_shader_texture_lod
GL_EXT_debug_marker, GL_EXT_draw_instanced, GL_EXT_instanced_arrays
GL_SCE_piglet_shader_binary, GL_SCE_orbis_canvas_texture, GL_SCE_texture_resource,
GL_SCE_commandbuffer_inject
GL_EXT_disjoint_timer_query
```

**Not present** (checked): `EXT/OES_texture_border_clamp`, `EXT/OES_copy_image`,
`EXT/OES_draw_elements_base_vertex`, `EXT_sRGB`, `EXT_occlusion_query_boolean`,
`EXT_multisampled_render_to_texture`, `KHR_parallel_shader_compile`, and no
`OES_vertex_array_object` or `map_buffer_range` — i.e. no ES 3 path.

## Exit path gotcha

With `APP_TYPE 0` the app is not a "big app": `sceSystemServiceGetAppIdOfBigApp()` returns `-1`, so
the usual `sceSystemServiceKillApp(id, …)` exit is unavailable. Falling back to `_exit` makes the
system report **CE-34878-0** even though the app ended cleanly. If a Piglet app must exit without
that report, find the right kill path for non-big apps (RetroArch's approach) before shipping.

## Reference implementation

`host_piglet_probe.c` in the PS4 host (`port/ps4/host/`) does all of the above and logs the whole
answer to `/data/OpenCE/piglet-probe.log`. It runs only when `/data/OpenCE/piglet-probe` exists,
then ends the app, so it can live in a normal build. Build it with RetroArch's SFO/PAID:

```bash
OPENCE_VERSION=01.18 OPENCE_MAPS= OPENCE_EBOOT_ONLY=1 \
  SFO_STYLE=retroarch PS4_PAID=0x3100000000000002 bash scripts/build-chupa.sh
```

Upstream references: `/opt/pacbrew/ps4/openorbis/samples/piglet`, and flat_z's
"OpenGL ES for PS4" writeup (2018) for the config struct and the PAID experiment.
