/*
GUEST_SDL_PS4.C

The SDL3 functions the game's platform layer calls on the PS4 that the
Android guest runtime's guest_sdl.c does not answer: the desktop paths the
port takes (the settings beside the data folder, the disc image's
extraction, the display modes, the settings' file dialogs).

The PS4 is a console with one fixed screen, no mouse, no keyboard, no file
dialog and no SDL renderer (the extraction then shows no progress window).
The calls that need the host (the window's size, the OpenGL context) go
through guest_host.h's host_sdl_* imports, as guest_sdl.c's do; the rest
answer here.
*/

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <SDL3/SDL.h>

#include "guest_host.h"

/* ---------- atomics, mutexes, threads */

int SDL_GetAtomicInt(SDL_AtomicInt *atomic)
{
	return __atomic_load_n(&atomic->value, __ATOMIC_SEQ_CST);
}

int SDL_SetAtomicInt(SDL_AtomicInt *atomic, int value)
{
	return __atomic_exchange_n(&atomic->value, value, __ATOMIC_SEQ_CST);
}

SDL_Mutex *SDL_CreateMutex(void)
{
	pthread_mutex_t *mutex = malloc(sizeof(*mutex));

	if (mutex)
		pthread_mutex_init(mutex, NULL);
	return (SDL_Mutex *)mutex;
}

void SDL_LockMutex(SDL_Mutex *mutex)
{
	if (mutex)
		pthread_mutex_lock((pthread_mutex_t *)mutex);
}

void SDL_UnlockMutex(SDL_Mutex *mutex)
{
	if (mutex)
		pthread_mutex_unlock((pthread_mutex_t *)mutex);
}

void SDL_DestroyMutex(SDL_Mutex *mutex)
{
	if (mutex)
	{
		pthread_mutex_destroy((pthread_mutex_t *)mutex);
		free(mutex);
	}
}

/* SDL's thread: the guest's own pthreads (guest_thread.c) */
struct ps4_thread
{
	pthread_t thread;
	SDL_ThreadFunction function;
	void *data;
	int result;
};

static void *ps4_thread_main(void *argument)
{
	struct ps4_thread *thread = argument;

	thread->result = thread->function(thread->data);
	return NULL;
}

SDL_Thread *SDL_CreateThreadRuntime(SDL_ThreadFunction function, const char *name, void *data,
	SDL_FunctionPointer begin, SDL_FunctionPointer end)
{
	struct ps4_thread *thread = calloc(1, sizeof(*thread));

	(void)name;
	(void)begin;
	(void)end;
	if (!thread)
		return NULL;
	thread->function = function;
	thread->data = data;
	if (pthread_create(&thread->thread, NULL, ps4_thread_main, thread))
	{
		free(thread);
		return NULL;
	}
	return (SDL_Thread *)thread;
}

void SDL_WaitThread(SDL_Thread *handle, int *status)
{
	struct ps4_thread *thread = (struct ps4_thread *)handle;

	if (!thread)
		return;
	pthread_join(thread->thread, NULL);
	if (status)
		*status = thread->result;
	free(thread);
}

void SDL_DetachThread(SDL_Thread *handle)
{
	struct ps4_thread *thread = (struct ps4_thread *)handle;

	/* (the struct stays: the thread frees nothing of its own) */
	if (thread)
		pthread_detach(thread->thread);
}

Uint64 SDL_GetTicksNS(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (Uint64)now.tv_sec * 1000000000ull + (Uint64)now.tv_nsec;
}

void SDL_DelayPrecise(Uint64 nanoseconds)
{
	struct timespec duration;

	duration.tv_sec = (time_t)(nanoseconds / 1000000000ull);
	duration.tv_nsec = (long)(nanoseconds % 1000000000ull);
	nanosleep(&duration, NULL);
}

/* ---------- properties: none kept */

bool SDL_GetBooleanProperty(SDL_PropertiesID properties, const char *name, bool default_value)
{
	(void)properties;
	(void)name;
	return default_value;
}

float SDL_GetFloatProperty(SDL_PropertiesID properties, const char *name, float default_value)
{
	(void)properties;
	(void)name;
	return default_value;
}

/* ---------- the screen: one display, one mode, the window always on it */

static SDL_DisplayMode screen_mode(void)
{
	SDL_DisplayMode mode;
	int width = 1920, height = 1080;

	host_sdl_window_size_in_pixels(1, &width, &height);
	memset(&mode, 0, sizeof(mode));
	mode.displayID = 1;
	mode.format = SDL_PIXELFORMAT_ABGR8888;
	mode.w = width;
	mode.h = height;
	mode.pixel_density = 1.0f;
	mode.refresh_rate = 60.0f;
	mode.refresh_rate_numerator = 60;
	mode.refresh_rate_denominator = 1;
	return mode;
}

static SDL_DisplayMode current_mode;

SDL_DisplayID SDL_GetPrimaryDisplay(void)
{
	return 1;
}

SDL_DisplayID SDL_GetDisplayForWindow(SDL_Window *window)
{
	(void)window;
	return 1;
}

const SDL_DisplayMode *SDL_GetDesktopDisplayMode(SDL_DisplayID display)
{
	(void)display;
	current_mode = screen_mode();
	return &current_mode;
}

const SDL_DisplayMode *SDL_GetCurrentDisplayMode(SDL_DisplayID display)
{
	return SDL_GetDesktopDisplayMode(display);
}

SDL_DisplayMode **SDL_GetFullscreenDisplayModes(SDL_DisplayID display, int *count)
{
	SDL_DisplayMode **modes = malloc(2 * sizeof(SDL_DisplayMode *) + sizeof(SDL_DisplayMode));

	(void)display;
	if (!modes)
		return NULL;
	modes[0] = (SDL_DisplayMode *)(modes + 2);
	*modes[0] = screen_mode();
	modes[1] = NULL;
	if (count)
		*count = 1;
	return modes;
}

bool SDL_GetClosestFullscreenDisplayMode(SDL_DisplayID display, int w, int h, float refresh_rate,
	bool include_high_density_modes, SDL_DisplayMode *closest)
{
	(void)display;
	(void)w;
	(void)h;
	(void)refresh_rate;
	(void)include_high_density_modes;
	*closest = screen_mode();
	return true;
}

bool SDL_GetDisplayBounds(SDL_DisplayID display, SDL_Rect *rect)
{
	SDL_DisplayMode mode = screen_mode();

	(void)display;
	rect->x = rect->y = 0;
	rect->w = mode.w;
	rect->h = mode.h;
	return true;
}

const char *SDL_GetCurrentVideoDriver(void)
{
	return "ps4";
}

SDL_WindowFlags SDL_GetWindowFlags(SDL_Window *window)
{
	(void)window;
	return SDL_WINDOW_FULLSCREEN | SDL_WINDOW_OPENGL | SDL_WINDOW_INPUT_FOCUS;
}

SDL_PropertiesID SDL_GetWindowProperties(SDL_Window *window)
{
	(void)window;
	return 1;
}

bool SDL_GetWindowSize(SDL_Window *window, int *w, int *h)
{
	return SDL_GetWindowSizeInPixels(window, w, h);
}

bool SDL_SetWindowSize(SDL_Window *window, int w, int h)
{
	(void)window;
	(void)w;
	(void)h;
	return true;
}

bool SDL_SetWindowFullscreen(SDL_Window *window, bool fullscreen)
{
	(void)window;
	(void)fullscreen;
	return true;
}

bool SDL_SetWindowFullscreenMode(SDL_Window *window, const SDL_DisplayMode *mode)
{
	(void)window;
	(void)mode;
	return true;
}

void SDL_DestroyWindow(SDL_Window *window)
{
	(void)window;
}

SDL_Window *SDL_GetKeyboardFocus(void)
{
	return (SDL_Window *)1;
}

SDL_WindowID SDL_GetWindowID(SDL_Window *window)
{
	(void)window;
	return 1;
}

bool SDL_GetWindowRelativeMouseMode(SDL_Window *window)
{
	(void)window;
	return false;
}

/* ---------- no mouse, no keyboard */

bool SDL_SetWindowMouseGrab(SDL_Window *window, bool grabbed)
{
	(void)window;
	(void)grabbed;
	return true;
}

void SDL_WarpMouseInWindow(SDL_Window *window, float x, float y)
{
	(void)window;
	(void)x;
	(void)y;
}

bool SDL_HideCursor(void)
{
	return true;
}

bool SDL_ShowCursor(void)
{
	return true;
}

/* (a USB keyboard's keys, as SDL's default US layout names them: the
letters and digits as their characters, the rest by scancode; the modifiers
change nothing, as the PS4 reads text from its own events) */
SDL_Keycode SDL_GetKeyFromScancode(SDL_Scancode scancode, SDL_Keymod modstate, bool key_event)
{
	(void)modstate;
	(void)key_event;
	if (scancode >= SDL_SCANCODE_A && scancode <= SDL_SCANCODE_Z)
		return (SDL_Keycode)('a' + (scancode - SDL_SCANCODE_A));
	if (scancode >= SDL_SCANCODE_1 && scancode <= SDL_SCANCODE_9)
		return (SDL_Keycode)('1' + (scancode - SDL_SCANCODE_1));
	switch (scancode)
	{
	case SDL_SCANCODE_0: return SDLK_0;
	case SDL_SCANCODE_RETURN: return SDLK_RETURN;
	case SDL_SCANCODE_ESCAPE: return SDLK_ESCAPE;
	case SDL_SCANCODE_BACKSPACE: return SDLK_BACKSPACE;
	case SDL_SCANCODE_TAB: return SDLK_TAB;
	case SDL_SCANCODE_SPACE: return SDLK_SPACE;
	case SDL_SCANCODE_GRAVE: return SDLK_GRAVE;
	case SDL_SCANCODE_UNKNOWN: return SDLK_UNKNOWN;
	default: return SDL_SCANCODE_TO_KEYCODE(scancode);
	}
}

SDL_Scancode SDL_GetScancodeFromKey(SDL_Keycode key, SDL_Keymod *modstate)
{
	(void)modstate;
	if (key >= 'a' && key <= 'z')
		return (SDL_Scancode)(SDL_SCANCODE_A + (key - 'a'));
	if (key >= 'A' && key <= 'Z')
		return (SDL_Scancode)(SDL_SCANCODE_A + (key - 'A'));
	if (key >= '1' && key <= '9')
		return (SDL_Scancode)(SDL_SCANCODE_1 + (key - '1'));
	switch (key)
	{
	case SDLK_0: return SDL_SCANCODE_0;
	case SDLK_RETURN: return SDL_SCANCODE_RETURN;
	case SDLK_ESCAPE: return SDL_SCANCODE_ESCAPE;
	case SDLK_BACKSPACE: return SDL_SCANCODE_BACKSPACE;
	case SDLK_TAB: return SDL_SCANCODE_TAB;
	case SDLK_SPACE: return SDL_SCANCODE_SPACE;
	case SDLK_GRAVE: return SDL_SCANCODE_GRAVE;
	default: return SDL_SCANCODE_UNKNOWN;
	}
}

/* ---------- events */

/* (only the menus' Quit pushes one: the game ends, as on Android) */
bool SDL_PushEvent(SDL_Event *event)
{
	if (event && event->type == SDL_EVENT_QUIT)
		exit(EXIT_SUCCESS);
	return true;
}

/* ---------- no renderer (the extraction draws no progress window) */

SDL_Renderer *SDL_CreateRenderer(SDL_Window *window, const char *name)
{
	(void)window;
	(void)name;
	return NULL;
}

void SDL_DestroyRenderer(SDL_Renderer *renderer)
{
	(void)renderer;
}

bool SDL_SetRenderVSync(SDL_Renderer *renderer, int vsync)
{
	(void)renderer;
	(void)vsync;
	return false;
}

bool SDL_SetRenderDrawColor(SDL_Renderer *renderer, Uint8 r, Uint8 g, Uint8 b, Uint8 a)
{
	(void)renderer;
	(void)r;
	(void)g;
	(void)b;
	(void)a;
	return false;
}

bool SDL_SetRenderScale(SDL_Renderer *renderer, float x, float y)
{
	(void)renderer;
	(void)x;
	(void)y;
	return false;
}

bool SDL_RenderClear(SDL_Renderer *renderer)
{
	(void)renderer;
	return false;
}

bool SDL_RenderFillRect(SDL_Renderer *renderer, const SDL_FRect *rect)
{
	(void)renderer;
	(void)rect;
	return false;
}

bool SDL_RenderDebugText(SDL_Renderer *renderer, float x, float y, const char *text)
{
	(void)renderer;
	(void)x;
	(void)y;
	(void)text;
	return false;
}

bool SDL_RenderPresent(SDL_Renderer *renderer)
{
	(void)renderer;
	return false;
}

/* ---------- audio devices: the console's output */

bool SDL_GetAudioDeviceFormat(SDL_AudioDeviceID device, SDL_AudioSpec *spec, int *sample_frames)
{
	(void)device;
	if (spec)
	{
		memset(spec, 0, sizeof(*spec));
		spec->format = SDL_AUDIO_S16LE;
		spec->channels = 2;
		spec->freq = 48000;
	}
	if (sample_frames)
		*sample_frames = 1024;
	return true;
}

/* ---------- gamepads: one, the console's own pads */

SDL_JoystickID SDL_GetGamepadID(SDL_Gamepad *gamepad)
{
	return (SDL_JoystickID)(uintptr_t)gamepad;
}

Uint16 SDL_GetGamepadVendor(SDL_Gamepad *gamepad)
{
	(void)gamepad;
	return 0x054c; /* Sony */
}

Uint16 SDL_GetGamepadProduct(SDL_Gamepad *gamepad)
{
	(void)gamepad;
	return 0x05c4; /* DualShock 4 */
}

const char *SDL_GetGamepadName(SDL_Gamepad *gamepad)
{
	(void)gamepad;
	return "Wireless Controller";
}

SDL_Joystick *SDL_GetGamepadJoystick(SDL_Gamepad *gamepad)
{
	return (SDL_Joystick *)gamepad;
}

bool SDL_GetJoystickButton(SDL_Joystick *joystick, int button)
{
	(void)joystick;
	(void)button;
	return false;
}

int SDL_GetNumJoystickButtons(SDL_Joystick *joystick)
{
	(void)joystick;
	return 16;
}

void SDL_CloseGamepad(SDL_Gamepad *gamepad)
{
	(void)gamepad;
}

/* ---------- SDL's own calls the platform layer makes */

bool SDL_InitSubSystem(SDL_InitFlags flags)
{
	(void)flags;
	return true;
}

void SDL_Quit(void)
{
}

int SDL_GetVersion(void)
{
	return SDL_VERSION;
}

const char *SDL_getenv(const char *name)
{
	return getenv(name);
}

int SDL_strcasecmp(const char *a, const char *b)
{
	return strcasecmp(a, b);
}

void SDL_SetLogOutputFunction(SDL_LogOutputFunction callback, void *userdata)
{
	(void)callback;
	(void)userdata;
}

void SDL_SetLogPriority(int category, SDL_LogPriority priority)
{
	(void)category;
	(void)priority;
}

SDL_PowerState SDL_GetPowerInfo(int *seconds, int *percent)
{
	if (seconds)
		*seconds = -1;
	if (percent)
		*percent = -1;
	return SDL_POWERSTATE_UNKNOWN;
}

/* ---------- OpenGL: the context is the host's (guest_sdl.c makes it) */

bool SDL_GL_GetAttribute(SDL_GLAttr attr, int *value)
{
	switch (attr)
	{
	case SDL_GL_DOUBLEBUFFER: *value = 1; break;
	case SDL_GL_DEPTH_SIZE: *value = 24; break;
	case SDL_GL_STENCIL_SIZE: *value = 8; break;
	case SDL_GL_RED_SIZE:
	case SDL_GL_GREEN_SIZE:
	case SDL_GL_BLUE_SIZE:
	case SDL_GL_ALPHA_SIZE: *value = 8; break;
	default: *value = 0; break;
	}
	return true;
}

void SDL_GL_ResetAttributes(void)
{
}

bool SDL_GL_DestroyContext(SDL_GLContext context)
{
	(void)context;
	return true;
}

/* ---------- files */

/* the data folder (HALO_DATA_ROOT, /data/OpenCE), where a desktop game
keeps its settings beside the executable */
const char *SDL_GetBasePath(void)
{
	static char path[512];

	if (!path[0])
	{
		const char *root = getenv("HALO_DATA_ROOT");

		snprintf(path, sizeof(path), "%s/", root && *root ? root : ".");
	}
	return path;
}

bool SDL_GetPathInfo(const char *path, SDL_PathInfo *info)
{
	struct stat information;

	if (stat(path, &information) != 0)
		return false;
	if (info)
	{
		memset(info, 0, sizeof(*info));
		info->type = S_ISDIR(information.st_mode) ? SDL_PATHTYPE_DIRECTORY :
			S_ISREG(information.st_mode) ? SDL_PATHTYPE_FILE : SDL_PATHTYPE_OTHER;
		info->size = (Uint64)information.st_size;
		info->modify_time = (SDL_Time)information.st_mtime * 1000000000;
		info->access_time = (SDL_Time)information.st_atime * 1000000000;
		info->create_time = (SDL_Time)information.st_ctime * 1000000000;
	}
	return true;
}

/* a glob of * and ? (what the platform layer's patterns are) */
static int glob_match(const char *pattern, const char *name, int ignore_case)
{
	for (;;)
	{
		if (*pattern == '*')
		{
			pattern++;
			if (!*pattern)
				return 1;
			for (; *name; name++)
			{
				if (glob_match(pattern, name, ignore_case))
					return 1;
			}
			return 0;
		}
		if (!*name)
			return !*pattern;
		if (*pattern != '?')
		{
			int a = (unsigned char)*pattern, b = (unsigned char)*name;

			if (ignore_case)
			{
				a = a >= 'A' && a <= 'Z' ? a + 32 : a;
				b = b >= 'A' && b <= 'Z' ? b + 32 : b;
			}
			if (a != b)
				return 0;
		}
		pattern++;
		name++;
	}
}

/* the names in path matching pattern: one allocation (the pointers, then
the strings), as SDL's */
char **SDL_GlobDirectory(const char *path, const char *pattern, SDL_GlobFlags flags, int *count)
{
	DIR *directory = opendir(path);
	struct dirent *entry;
	size_t pointers = 0, bytes = 0;
	char **result;
	char *strings;
	int found = 0;

	if (count)
		*count = 0;
	if (!directory)
		return NULL;
	while ((entry = readdir(directory)) != NULL)
	{
		if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
			continue;
		if (pattern && !glob_match(pattern, entry->d_name, (flags & SDL_GLOB_CASEINSENSITIVE) != 0))
			continue;
		pointers++;
		bytes += strlen(entry->d_name) + 1;
	}
	result = malloc((pointers + 1) * sizeof(char *) + bytes);
	if (!result)
	{
		closedir(directory);
		return NULL;
	}
	strings = (char *)(result + pointers + 1);
	rewinddir(directory);
	while ((entry = readdir(directory)) != NULL && (size_t)found < pointers)
	{
		size_t length;

		if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
			continue;
		if (pattern && !glob_match(pattern, entry->d_name, (flags & SDL_GLOB_CASEINSENSITIVE) != 0))
			continue;
		length = strlen(entry->d_name) + 1;
		memcpy(strings, entry->d_name, length);
		result[found++] = strings;
		strings += length;
	}
	result[found] = NULL;
	closedir(directory);
	if (count)
		*count = found;
	return result;
}

bool SDL_CreateDirectory(const char *path)
{
	return mkdir(path, 0777) == 0 || errno == EEXIST;
}

/* ---------- SDL's data streams: the guest's own files */

struct ps4_io
{
	FILE *file;
	const unsigned char *memory;
	size_t size;
	size_t position;
};

SDL_IOStream *SDL_IOFromFile(const char *file, const char *mode)
{
	FILE *handle = fopen(file, mode);
	struct ps4_io *stream;

	if (!handle)
		return NULL;
	stream = calloc(1, sizeof(*stream));
	if (!stream)
	{
		fclose(handle);
		return NULL;
	}
	stream->file = handle;
	return (SDL_IOStream *)stream;
}

SDL_IOStream *SDL_IOFromConstMem(const void *memory, size_t size)
{
	struct ps4_io *stream = calloc(1, sizeof(*stream));

	if (!stream)
		return NULL;
	stream->memory = memory;
	stream->size = size;
	return (SDL_IOStream *)stream;
}

size_t SDL_ReadIO(SDL_IOStream *handle, void *pointer, size_t size)
{
	struct ps4_io *stream = (struct ps4_io *)handle;

	if (!stream)
		return 0;
	if (stream->file)
		return fread(pointer, 1, size, stream->file);
	if (stream->position >= stream->size)
		return 0;
	if (size > stream->size - stream->position)
		size = stream->size - stream->position;
	memcpy(pointer, stream->memory + stream->position, size);
	stream->position += size;
	return size;
}

size_t SDL_WriteIO(SDL_IOStream *handle, const void *pointer, size_t size)
{
	struct ps4_io *stream = (struct ps4_io *)handle;

	if (!stream || !stream->file)
		return 0;
	return fwrite(pointer, 1, size, stream->file);
}

Sint64 SDL_SeekIO(SDL_IOStream *handle, Sint64 offset, SDL_IOWhence whence)
{
	struct ps4_io *stream = (struct ps4_io *)handle;
	int origin;

	if (!stream)
		return -1;
	origin = whence == SDL_IO_SEEK_SET ? SEEK_SET : whence == SDL_IO_SEEK_CUR ? SEEK_CUR : SEEK_END;
	if (stream->file)
	{
		if (fseek(stream->file, (long)offset, origin))
			return -1;
		return (Sint64)ftell(stream->file);
	}
	if (whence == SDL_IO_SEEK_SET)
		stream->position = (size_t)offset;
	else if (whence == SDL_IO_SEEK_CUR)
		stream->position = (size_t)((Sint64)stream->position + offset);
	else
		stream->position = (size_t)((Sint64)stream->size + offset);
	return (Sint64)stream->position;
}

Sint64 SDL_TellIO(SDL_IOStream *handle)
{
	struct ps4_io *stream = (struct ps4_io *)handle;

	if (!stream)
		return -1;
	if (stream->file)
		return (Sint64)ftell(stream->file);
	return (Sint64)stream->position;
}

Sint64 SDL_GetIOSize(SDL_IOStream *handle)
{
	struct ps4_io *stream = (struct ps4_io *)handle;
	long here, end;

	if (!stream)
		return -1;
	if (!stream->file)
		return (Sint64)stream->size;
	here = ftell(stream->file);
	if (here < 0 || fseek(stream->file, 0, SEEK_END))
		return -1;
	end = ftell(stream->file);
	fseek(stream->file, here, SEEK_SET);
	return (Sint64)end;
}

bool SDL_CloseIO(SDL_IOStream *handle)
{
	struct ps4_io *stream = (struct ps4_io *)handle;

	if (!stream)
		return false;
	if (stream->file)
		fclose(stream->file);
	free(stream);
	return true;
}

void *SDL_LoadFile(const char *file, size_t *datasize)
{
	FILE *handle = fopen(file, "rb");
	long length;
	void *data;

	if (!handle)
		return NULL;
	if (fseek(handle, 0, SEEK_END) || (length = ftell(handle)) < 0 || fseek(handle, 0, SEEK_SET))
	{
		fclose(handle);
		return NULL;
	}
	data = malloc((size_t)length + 1);
	if (!data || fread(data, 1, (size_t)length, handle) != (size_t)length)
	{
		free(data);
		fclose(handle);
		return NULL;
	}
	fclose(handle);
	((char *)data)[length] = 0;
	if (datasize)
		*datasize = (size_t)length;
	return data;
}

bool SDL_SaveFile(const char *file, const void *data, size_t datasize)
{
	FILE *handle = fopen(file, "wb");
	bool ok;

	if (!handle)
		return false;
	ok = fwrite(data, 1, datasize, handle) == datasize;
	fclose(handle);
	return ok;
}

/* ---------- no file dialog: the disc image goes in the data folder
(sdl_platform.c's data_find_image finds it there) */
void SDL_ShowOpenFileDialog(SDL_DialogFileCallback callback, void *userdata, SDL_Window *window,
	const SDL_DialogFileFilter *filters, int nfilters, const char *default_location, bool allow_many)
{
	(void)window;
	(void)filters;
	(void)nfilters;
	(void)default_location;
	(void)allow_many;
	callback(userdata, NULL, -1);
}

void SDL_ShowOpenFolderDialog(SDL_DialogFileCallback callback, void *userdata, SDL_Window *window,
	const char *default_location, bool allow_many)
{
	(void)window;
	(void)default_location;
	(void)allow_many;
	callback(userdata, NULL, -1);
}

/* (the launcher's and the game list's keyboard modifiers: no keyboard) */
SDL_Keymod SDL_GetModState(void)
{
	return 0;
}

void SDL_UpdateGamepads(void)
{
}

char *SDL_GetCurrentDirectory(void)
{
	char *buffer = malloc(4096);

	if (buffer && !getcwd(buffer, 4096))
	{
		free(buffer);
		buffer = NULL;
	}
	return buffer;
}

/* ---------- no shared libraries (vrr.c's X11, on the desktop) */

void *dlopen(const char *file, int mode)
{
	(void)file;
	(void)mode;
	return NULL;
}

void *dlsym(void *handle, const char *name)
{
	(void)handle;
	(void)name;
	return NULL;
}
