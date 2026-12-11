/*
HOST_PIGLET_PROBE.C

One launch's answer to "would Sony's OpenGL ES do?": with the file
/data/OpenCE/piglet-probe present, the eboot loads libScePigletv2VSH.sprx
(and libScePrecompiledShaders.sprx when the card has it), makes an EGL
context on VideoOut, writes what the driver says (versions, renderer and the
whole extension list, plus the ones the game's OpenGL renderer needs) to
piglet-probe.log and opence.log, and ends the app. Without the file nothing
here runs and the game starts as usual.

Two system facts this probe established (2026-12-11):
- The shell's Piglet only hands out a display to an app with a system PAID and
  RetroArch's SFO (APP_TYPE 0, ATTRIBUTE 0x20814016, CATEGORY gde,
  ATTRIBUTE2 0x6, FORMAT obs, SYSTEM_VER 0x3fc). With the game's plain SFO,
  eglGetDisplay returns EGL_NO_DISPLAY.
- Piglet's eglGetProcAddress resolves extension entry points only; the core
  ones (glGetString, glGetIntegerv, ...) come from sceKernelDlsym on the
  module handle. Direct calls would bind to Mesa's linked GL instead.

The modules are the system's, never in a package: on this console they are in
/data/self/system/common/lib (the OpenOrbis sample asks for
/<sandbox word>/common/lib, so that is tried too). ShaccVSH compiles GLSL and
is Piglet's dependency; it is loaded first when it is there.
*/

#include "host.h"

#include <stdbool.h> /* (the Piglet header's bool) */

#include <orbis/Pigletv2VSH.h>
#include <orbis/libkernel.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* (ES 2 headers carry no glGetStringi) */
typedef const unsigned char *(*piglet_get_string)(unsigned name);
typedef const unsigned char *(*piglet_get_string_i)(unsigned name, unsigned index);
typedef void (*piglet_get_integer)(unsigned name, int *value);

#define PIGLET_GL_VERSION 0x1F02
#define PIGLET_GL_VENDOR 0x1F00
#define PIGLET_GL_RENDERER 0x1F01
#define PIGLET_GL_EXTENSIONS 0x1F03
#define PIGLET_GL_SHADING_LANGUAGE_VERSION 0x8B8C
#define PIGLET_GL_NUM_EXTENSIONS 0x821D

/* (what the EGL header makes of a window: the OpenOrbis one wraps OrbisPglWindow,
 * Mesa's is a void*; the layout is the same either way) */
typedef struct
{
	uint32_t id;
	uint32_t width;
	uint32_t height;
	uint32_t padding;
} piglet_window;

static FILE *probe_file;

static void probe(const char *format, ...)
{
	va_list arguments;

	va_start(arguments, format);
	host_logf_v(HOST_LOG_INFO, format, arguments);
	va_end(arguments);
	if (probe_file)
	{
		va_start(arguments, format);
		vfprintf(probe_file, format, arguments);
		va_end(arguments);
		fputc('\n', probe_file);
		fflush(probe_file);
	}
}

/* the console's own modules: the ports put them in /data/self/system/common/lib
(the Super Mario 64 port's instructions, and what the other ports check); the
SDK's sandbox-word path is tried too, as OpenOrbis's sample loads them */
static uint32_t load_module(const char *name)
{
	static const char *const folders[] = {
		"/data/self/system/common/lib",
		"/system/common/lib",
	};
	const char *word = sceKernelGetFsSandboxRandomWord();
	char path[512];
	uint32_t handle = 0x80000000u;
	unsigned folder;

	for (folder = 0; folder < sizeof(folders) / sizeof(folders[0]); folder++)
	{
		snprintf(path, sizeof(path), "%s/%s", folders[folder], name);
		handle = sceKernelLoadStartModule(path, 0, NULL, 0, NULL, NULL);
		if (handle < 0x80000000u)
		{
			probe("piglet probe: %s: loaded from %s", name, path);
			return handle;
		}
		probe("piglet probe: %s: %s failed (%#x)", name, path, handle);
	}
	if (word)
	{
		snprintf(path, sizeof(path), "/%s/common/lib/%s", word, name);
		handle = sceKernelLoadStartModule(path, 0, NULL, 0, NULL, NULL);
		probe("piglet probe: %s: %s %s (%#x)", name, path, handle < 0x80000000u ? "loaded" : "failed", handle);
		return handle < 0x80000000u ? handle : 0;
	}
	return 0;
}

/* the core GL entry points: Piglet's eglGetProcAddress answers extension ones
(and answered nothing for these), so ask the module itself */
static void *module_symbol(uint32_t handle, const char *name)
{
	void *address = NULL;
	int32_t result = sceKernelDlsym((int32_t)handle, name, &address);

	probe("piglet probe: dlsym %s %s (%#x)", name, result >= 0 && address ? "yes" : "no", result);
	return result >= 0 ? address : NULL;
}

void host_piglet_probe(void)
{
	static OrbisPglConfig configuration;
	static piglet_window window = { 0, 1920, 1080, 0 };
	static const EGLint window_attributes[] = { EGL_RENDER_BUFFER, EGL_BACK_BUFFER, EGL_NONE };
	static const EGLint config_attributes[] = {
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
		EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0, EGL_SAMPLE_BUFFERS, 0, EGL_SAMPLES, 0,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_NONE };
	static const EGLint context2_attributes[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	static const EGLint context3_attributes[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
	uint32_t piglet_module;
	EGLDisplay display;
	EGLConfig config;
	EGLContext context = EGL_NO_CONTEXT;
	EGLSurface surface = EGL_NO_SURFACE;
	EGLint count = 0, major = 0, minor = 0;
	EGLint red = 0, green = 0, blue = 0, alpha = 0, depth = 0, stencil = 0, samples = 0;
	piglet_get_string get_string;
	piglet_get_string_i get_string_i;
	piglet_get_integer get_integer;
	const unsigned char *text;
	const char *extensions = NULL;
	int extension_count = 0, value = 0, index;

	probe_file = fopen(HOST_DATA_ROOT "/piglet-probe.log", "w");
	probe("piglet probe: start");

	/* (ShaccVSH compiles GLSL and is a dependency of Piglet; load it first when
	it is there, so a missing dependency is not what fails) */
	load_module("libSceShaccVSH.sprx");
	piglet_module = load_module("libScePigletv2VSH.sprx");
	if (!piglet_module)
		goto done;
	/* (not on this console's card: /data/self/system/common/lib has Piglet and
	Shacc only; Piglet may not need it, so it is not fatal) */
	load_module("libScePrecompiledShaders.sprx");

	memset(&configuration, 0, sizeof(configuration));
	configuration.size = sizeof(configuration);
	configuration.flags = ORBIS_PGL_FLAGS_USE_COMPOSITE_EXT | ORBIS_PGL_FLAGS_USE_FLEXIBLE_MEMORY | 0x60;
	configuration.processOrder = 1;
	configuration.systemSharedMemorySize = 250ull * 1024 * 1024;
	configuration.videoSharedMemorySize = 512ull * 1024 * 1024;
	configuration.maxMappedFlexibleMemory = 170ull * 1024 * 1024;
	configuration.drawCommandBufferSize = 1u * 1024 * 1024;
	configuration.lcueResourceBufferSize = 1u * 1024 * 1024;
	configuration.dbgPosCmd_0x40 = 1920;
	configuration.dbgPosCmd_0x44 = 1080;
	configuration.dbgPosCmd_0x48 = 0;
	configuration.dbgPosCmd_0x4C = 0;
	configuration.unk_0x5C = 2;
	if (!scePigletSetConfigurationVSH(&configuration))
	{
		probe("piglet probe: scePigletSetConfigurationVSH failed");
		goto done;
	}
	probe("piglet probe: scePigletSetConfigurationVSH accepted");

	display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (display == EGL_NO_DISPLAY)
	{
		probe("piglet probe: eglGetDisplay failed (%#x)", (unsigned)eglGetError());
		goto done;
	}
	if (!eglInitialize(display, &major, &minor))
	{
		probe("piglet probe: eglInitialize failed (%#x)", (unsigned)eglGetError());
		goto done;
	}
	probe("piglet probe: EGL %d.%d", major, minor);
	get_string = (piglet_get_string)module_symbol(piglet_module, "glGetString");
	get_string_i = (piglet_get_string_i)module_symbol(piglet_module, "glGetStringi");
	get_integer = (piglet_get_integer)module_symbol(piglet_module, "glGetIntegerv");
	if (!get_string)
		get_string = (piglet_get_string)eglGetProcAddress("glGetString");
	if (!get_integer)
		get_integer = (piglet_get_integer)eglGetProcAddress("glGetIntegerv");
	if (!get_string_i)
		get_string_i = (piglet_get_string_i)eglGetProcAddress("glGetStringi");
	if (!get_string || !get_integer)
	{
		probe("piglet probe: no glGetString/glGetIntegerv");
		goto done;
	}
	if (!eglBindAPI(EGL_OPENGL_ES_API))
	{
		probe("piglet probe: eglBindAPI failed (%#x)", (unsigned)eglGetError());
		goto done;
	}
	eglSwapInterval(display, 0);
	if (!eglChooseConfig(display, config_attributes, &config, 1, &count) || count < 1)
	{
		probe("piglet probe: eglChooseConfig failed (%#x, %d)", (unsigned)eglGetError(), count);
		goto done;
	}
	surface = eglCreateWindowSurface(display, config, (EGLNativeWindowType)&window, window_attributes);
	if (surface == EGL_NO_SURFACE)
	{
		probe("piglet probe: eglCreateWindowSurface failed (%#x)", (unsigned)eglGetError());
		goto done;
	}
	/* ES 3.0 first, the version the game's renderer wants; ES 2 if the
	driver refuses it */
	context = eglCreateContext(display, config, EGL_NO_CONTEXT, context3_attributes);
	if (context == EGL_NO_CONTEXT)
	{
		probe("piglet probe: eglCreateContext(3) failed (%#x)", (unsigned)eglGetError());
		context = eglCreateContext(display, config, EGL_NO_CONTEXT, context2_attributes);
	}
	if (context == EGL_NO_CONTEXT)
	{
		probe("piglet probe: eglCreateContext(2) failed (%#x)", (unsigned)eglGetError());
		goto done;
	}
	if (!eglMakeCurrent(display, surface, surface, context))
	{
		probe("piglet probe: eglMakeCurrent failed (%#x)", (unsigned)eglGetError());
		goto done;
	}

	text = get_string(PIGLET_GL_VERSION);
	probe("piglet probe: GL_VERSION %s", text ? (const char *)text : "?");
	text = get_string(PIGLET_GL_RENDERER);
	probe("piglet probe: GL_RENDERER %s", text ? (const char *)text : "?");
	text = get_string(PIGLET_GL_VENDOR);
	probe("piglet probe: GL_VENDOR %s", text ? (const char *)text : "?");
	text = get_string(PIGLET_GL_SHADING_LANGUAGE_VERSION);
	probe("piglet probe: GL_SHADING_LANGUAGE_VERSION %s", text ? (const char *)text : "?");

	eglGetConfigAttrib(display, config, EGL_RED_SIZE, &red);
	eglGetConfigAttrib(display, config, EGL_GREEN_SIZE, &green);
	eglGetConfigAttrib(display, config, EGL_BLUE_SIZE, &blue);
	eglGetConfigAttrib(display, config, EGL_ALPHA_SIZE, &alpha);
	eglGetConfigAttrib(display, config, EGL_DEPTH_SIZE, &depth);
	eglGetConfigAttrib(display, config, EGL_STENCIL_SIZE, &stencil);
	eglGetConfigAttrib(display, config, EGL_SAMPLES, &samples);
	probe("piglet probe: config RGBA %d%d%d%d depth %d stencil %d samples %d", red, green, blue, alpha, depth, stencil,
		samples);

#define LIMIT(queried, name) do { value = 0; get_integer(queried, &value); probe("piglet probe: %s %d", name, value); } while (0)
	LIMIT(GL_MAX_TEXTURE_SIZE, "GL_MAX_TEXTURE_SIZE");
	LIMIT(GL_MAX_CUBE_MAP_TEXTURE_SIZE, "GL_MAX_CUBE_MAP_TEXTURE_SIZE");
	LIMIT(GL_MAX_RENDERBUFFER_SIZE, "GL_MAX_RENDERBUFFER_SIZE");
	LIMIT(GL_MAX_VERTEX_ATTRIBS, "GL_MAX_VERTEX_ATTRIBS");
	LIMIT(GL_MAX_VERTEX_UNIFORM_VECTORS, "GL_MAX_VERTEX_UNIFORM_VECTORS");
	LIMIT(GL_MAX_FRAGMENT_UNIFORM_VECTORS, "GL_MAX_FRAGMENT_UNIFORM_VECTORS");
	LIMIT(GL_MAX_TEXTURE_IMAGE_UNITS, "GL_MAX_TEXTURE_IMAGE_UNITS");
	LIMIT(GL_MAX_VARYING_VECTORS, "GL_MAX_VARYING_VECTORS");
#undef LIMIT

	/* the extensions, one a line; then the ones the renderer looks for */
	if (get_string_i)
	{
		extension_count = 0;
		get_integer(PIGLET_GL_NUM_EXTENSIONS, &extension_count);
		for (index = 0; index < extension_count; index++)
		{
			text = get_string_i(PIGLET_GL_EXTENSIONS, (unsigned)index);
			probe("piglet probe: extension %s", text ? (const char *)text : "?");
		}
	}
	else
	{
		extensions = (const char *)get_string(PIGLET_GL_EXTENSIONS);
		if (extensions)
		{
			char *copy = strdup(extensions), *token, *save = NULL;

			for (token = strtok_r(copy, " ", &save); token; token = strtok_r(NULL, " ", &save))
				probe("piglet probe: extension %s", token);
			free(copy);
		}
	}

	{
		static const char *const wanted[] = {
			"GL_EXT_texture_compression_s3tc", "GL_EXT_texture_filter_anisotropic",
			"GL_EXT_texture_border_clamp", "GL_OES_texture_border_clamp", "GL_EXT_copy_image", "GL_OES_copy_image",
			"GL_EXT_draw_elements_base_vertex", "GL_OES_draw_elements_base_vertex", "GL_EXT_texture_storage",
			"GL_EXT_sRGB", "GL_EXT_disjoint_timer_query", "GL_EXT_occlusion_query_boolean",
			"GL_EXT_multisampled_render_to_texture", "GL_KHR_parallel_shader_compile"};
		unsigned wanted_index;

		for (wanted_index = 0; wanted_index < sizeof(wanted) / sizeof(wanted[0]); wanted_index++)
		{
			int found = 0;

			if (get_string_i)
			{
				for (index = 0; index < extension_count && !found; index++)
				{
					text = get_string_i(PIGLET_GL_EXTENSIONS, (unsigned)index);
					found = text && !strcmp((const char *)text, wanted[wanted_index]);
				}
			}
			else if (extensions)
			{
				const char *at = strstr(extensions, wanted[wanted_index]);
				size_t length = strlen(wanted[wanted_index]);

				found = at && (at[length] == 0 || at[length] == ' ');
			}
			probe("piglet probe: has %s %s", wanted[wanted_index], found ? "yes" : "no");
		}
	}

done:
	probe("piglet probe: done");
	if (probe_file)
	{
		fclose(probe_file);
		probe_file = NULL;
	}
}
