/*
GUEST_SDL_PS4.C

The rest of the SDL3 functions the platform layer calls on the PS4. The
Android guest's guest_sdl.c bridges those that Android's code paths use;
the PS4 takes the desktop paths (the settings beside the game, the disc
image's extraction, the display modes), whose SDL functions are answered here,
in the guest, for a console with one fixed screen, no mouse, no keyboard,
no file dialog and no SDL renderer (the extraction then shows no progress
window).
*/

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <SDL3/SDL.h>

#include "guest_host.h"

/* ---------- atomics, mutexes, threads */

int SDL_AddAtomicInt(SDL_AtomicInt *atomic, int value)
{
	return __atomic_fetch_add(&atomic->value, value, __ATOMIC_SEQ_CST);
}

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

bool SDL_GetHintBoolean(const char *name, bool default_value)
{
	(void)name;
	return default_value;
}

/* ---------- properties: none kept */

SDL_PropertiesID SDL_CreateProperties(void)
{
	return 1;
}

void SDL_DestroyProperties(SDL_PropertiesID properties)
{
	(void)properties;
}

bool SDL_SetBooleanProperty(SDL_PropertiesID properties, const char *name, bool value)
{
	(void)properties;
	(void)name;
	(void)value;
	return true;
}

bool SDL_SetNumberProperty(SDL_PropertiesID properties, const char *name, Sint64 value)
{
	(void)properties;
	(void)name;
	(void)value;
	return true;
}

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
	/* (one allocation, as SDL's: the pointers, then the mode) */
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

bool SDL_GetDisplayUsableBounds(SDL_DisplayID display, SDL_Rect *rect)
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

bool SDL_HasScreenKeyboardSupport(void)
{
	return false;
}

bool SDL_StartTextInputWithProperties(SDL_Window *window, SDL_PropertiesID properties)
{
	(void)window;
	(void)properties;
	return false;
}

bool SDL_StopTextInput(SDL_Window *window)
{
	(void)window;
	return true;
}

bool SDL_TextInputActive(SDL_Window *window)
{
	(void)window;
	return false;
}

SDL_Keycode SDL_GetKeyFromScancode(SDL_Scancode scancode, SDL_Keymod modstate, bool key_event)
{
	(void)scancode;
	(void)modstate;
	(void)key_event;
	return SDLK_UNKNOWN;
}

/* ---------- events */

void SDL_PumpEvents(void)
{
}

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

SDL_AudioDeviceID *SDL_GetAudioPlaybackDevices(int *count)
{
	SDL_AudioDeviceID *devices = calloc(2, sizeof(*devices));

	if (count)
		*count = 0;
	return devices;
}

SDL_AudioDeviceID *SDL_GetAudioRecordingDevices(int *count)
{
	return SDL_GetAudioPlaybackDevices(count);
}

const char *SDL_GetAudioDeviceName(SDL_AudioDeviceID device)
{
	(void)device;
	return "PS4";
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

/* no file dialog: the disc image goes in the data folder (sdl_platform.c's
data_find_image finds it there) */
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
