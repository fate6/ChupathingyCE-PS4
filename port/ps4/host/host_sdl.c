/*
HOST_SDL.C

The SDL functions the guest imports (port/android/guest/runtime/guest_sdl.c),
on the PS4's own services instead of SDL: VideoOut through Zink's
swapchain (the window and its OpenGL ES context, frontends/ps4 in the PS4
Mesa), the DualShock 4s through ScePad (one controller for each user signed
in, up to four), and sound through sceAudioOut. Windows, contexts, gamepads
and audio streams are small integer handles, as on Android; events are
written in SDL3's layout, which both ABIs share for those without pointers.
*/

#include "host.h"

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_messagebox.h>
#include <SDL3/SDL_video.h>

#include <orbis/AudioOut.h>
#include <orbis/Pad.h>
#include <orbis/UserService.h>
#include <orbis/VideoOut.h>

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ps4_gl.h"

static char last_error[256];
static pthread_mutex_t sdl_lock = PTHREAD_MUTEX_INITIALIZER;

static void set_error(const char *text)
{
	snprintf(last_error, sizeof(last_error), "%s", text);
}

int host_sdl_init(uint32_t flags)
{
	(void)flags;
	return 1;
}

int host_sdl_set_hint(const char *name, const char *value)
{
	(void)name;
	(void)value;
	return 1;
}

void host_sdl_get_error(char *buffer, uint32_t size)
{
	if (size)
		snprintf(buffer, size, "%s", last_error);
}

static uint64_t milliseconds_now(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

static uint64_t start_milliseconds;

long long host_sdl_ticks(void)
{
	if (!start_milliseconds)
		start_milliseconds = milliseconds_now();
	return (long long)(milliseconds_now() - start_milliseconds);
}

long long host_sdl_thread_id(void)
{
	return host_thread_id();
}

/* ---------- events */

#define EVENT_QUEUE 64

static SDL_Event event_queue[EVENT_QUEUE];
static int event_head, event_count;

static void push_event(const SDL_Event *event)
{
	pthread_mutex_lock(&sdl_lock);
	if (event_count < EVENT_QUEUE)
	{
		event_queue[(event_head + event_count) % EVENT_QUEUE] = *event;
		event_count++;
	}
	pthread_mutex_unlock(&sdl_lock);
}

static void pads_update(int force);

int host_sdl_poll_event(void *event)
{
	int found = 0;

	pads_update(0);
	pthread_mutex_lock(&sdl_lock);
	if (event_count)
	{
		memcpy(event, &event_queue[event_head], sizeof(SDL_Event));
		event_head = (event_head + 1) % EVENT_QUEUE;
		event_count--;
		found = 1;
	}
	pthread_mutex_unlock(&sdl_lock);
	return found;
}

/* ---------- the window and its OpenGL ES context */

static int gl_major = 3, gl_minor = 0, gl_depth = 24, gl_stencil = 8, gl_debug;
static struct ps4gl_window *gl_window;
static struct ps4gl_context *gl_context;

int sceKernelIsNeoMode(void);

static int screen_width, screen_height;

static void host_screen_size(void)
{
	int width = 0, height = 0;
	const char *wanted_width, *wanted_height;
	int neo = sceKernelIsNeoMode() == 1;
	uint32_t video_width = 0, video_height = 0;
	int handle;

	if (screen_width > 0)
		return;
	/* The SDK samples size their targets from VideoOut's current signal resolution:
	 * 4K only when it is above 1080p on a PS4 Pro, otherwise 1080p. */
	handle = sceVideoOutOpen(ORBIS_VIDEO_USER_MAIN, ORBIS_VIDEO_OUT_BUS_MAIN, 0, NULL);
	if (handle >= 0) {
		OrbisVideoOutResolutionStatus status;

		memset(&status, 0, sizeof(status));
		if (sceVideoOutGetResolutionStatus(handle, &status) == 0) {
			video_width = status.width;
			video_height = status.height;
		}
		sceVideoOutClose(handle);
	}
	wanted_width = getenv("OPENCE_SCREEN_WIDTH");
	wanted_height = getenv("OPENCE_SCREEN_HEIGHT");
	if (wanted_width && atoi(wanted_width) >= 640)
		width = atoi(wanted_width);
	if (wanted_height && atoi(wanted_height) >= 480)
		height = atoi(wanted_height);
	if (width <= 0 && height > 0)
		width = (height * 16 + 8) / 9;
	if (height <= 0 && width > 0)
		height = (width * 9 + 8) / 16;
	if (width <= 0 || height <= 0) {
		int is_4k = neo && (video_width > 1920 || video_height > 1080);
		width = is_4k ? 3840 : 1920;
		height = is_4k ? 2160 : 1080;
	}
	width = width < 640 ? 640 : width & ~1;
	height = height < 480 ? 480 : height & ~1;
	screen_width = width;
	screen_height = height;
	host_logf(HOST_LOG_INFO, "screen mode: %dx%d (video out %ux%u, %s)", width, height, video_width, video_height,
		(wanted_width || wanted_height) ? "override" : (neo && (video_width > 1920 || video_height > 1080) ? "PS4 Pro 4K" : "1080p"));
}

int host_screen_width(void)
{
	host_screen_size();
	return screen_width;
}

int host_screen_height(void)
{
	host_screen_size();
	return screen_height;
}

uint32_t host_sdl_create_window(const char *title, int width, int height, long long flags)
{
	host_logf(HOST_LOG_INFO, "window \"%s\" asked for %dx%d (flags %llx): the screen is %dx%d", title ? title : "",
		width, height, (unsigned long long)flags, host_screen_width(), host_screen_height());
	return 1;
}

void host_sdl_window_size_in_pixels(uint32_t window, int *width, int *height)
{
	(void)window;
	*width = host_screen_width();
	*height = host_screen_height();
}

int host_sdl_set_relative_mouse(uint32_t window, int enabled)
{
	(void)window;
	(void)enabled;
	return 1;
}

int host_sdl_gl_set_attribute(int attribute, int value)
{
	switch (attribute)
	{
	case SDL_GL_CONTEXT_MAJOR_VERSION: gl_major = value; break;
	case SDL_GL_CONTEXT_MINOR_VERSION: gl_minor = value; break;
	case SDL_GL_DEPTH_SIZE: gl_depth = value; break;
	case SDL_GL_STENCIL_SIZE: gl_stencil = value; break;
	case SDL_GL_CONTEXT_FLAGS: gl_debug = (value & SDL_GL_CONTEXT_DEBUG_FLAG) != 0; break;
	default: break;
	}
	return 1;
}

uint32_t host_sdl_gl_create_context(uint32_t window)
{
	(void)window;
	if (gl_context)
		return 1;
	ps4_boot_trace("gl: Zink");
	if (!ps4gl_initialize())
	{
		host_logf(HOST_LOG_ERROR, "OpenGL: %s", ps4gl_error());
		set_error(ps4gl_error());
		return 0;
	}
	if (!gl_window)
		gl_window = ps4gl_create_window(host_screen_width(), host_screen_height(), gl_depth, gl_stencil);
	if (gl_window)
		gl_context = ps4gl_create_context(gl_window, 1, gl_major, gl_minor, gl_debug);
	if (!gl_context)
	{
		host_logf(HOST_LOG_ERROR, "OpenGL ES %d.%d context: %s", gl_major, gl_minor, ps4gl_error());
		set_error(ps4gl_error());
		return 0;
	}
	host_logf(HOST_LOG_INFO, "OpenGL ES context (asked for %d.%d, depth %d, stencil %d) on Zink", gl_major, gl_minor,
		gl_depth, gl_stencil);
	ps4_boot_trace("gl: context");
	return 1;
}

/* the game asked to exit: nothing of the GPU or video session is left running
when the process ends (a process that dies with them alive is a crash to the
system: CE-34878-0) */
void host_sdl_shutdown(void)
{
	if (gl_context)
	{
		ps4gl_destroy_context(gl_context);
		gl_context = NULL;
	}
	if (gl_window)
	{
		ps4gl_destroy_window(gl_window);
		gl_window = NULL;
	}
	ps4gl_terminate();
	ps4_wsi_shutdown();
	host_logf(HOST_LOG_INFO, "exiting: the GPU and video session closed");
}

int host_sdl_gl_make_current(uint32_t window, uint32_t context)
{
	(void)window;
	if (!context)
		return ps4gl_make_current(NULL) ? 1 : 0;
	return gl_context && ps4gl_make_current(gl_context) ? 1 : 0;
}

int host_sdl_gl_set_swap_interval(int interval)
{
	ps4gl_set_swap_interval(gl_context, interval);
	return 1;
}

static uint64_t swaps;
static uint64_t last_swap_at;

int host_sdl_gl_swap_window(uint32_t window)
{
	uint64_t now;

	(void)window;
	ps4gl_swap_buffers(gl_context);
	if (++swaps == 1)
	{
		ps4_boot_trace("gl: first frame presented");
		/* the map the last run left in a cache file, read into memory now that
		the menu's own loading is done (host_resident.c) */
		host_resident_preload_newest(HOST_SAVE_ROOT "/z");
	}
	host_sdl_frame();
	/* hitches: frames of 50 ms and more, with the shaders made in them */
	now = milliseconds_now();
	if (last_swap_at)
	{
		unsigned compiled, linked;

		host_gl_frame_counts(&compiled, &linked);
		if (now - last_swap_at >= 50)
			host_logf(HOST_LOG_WARN, "hitch: frame %llu took %llu ms (%u shaders compiled, %u programs linked)",
				(unsigned long long)swaps, (unsigned long long)(now - last_swap_at), compiled, linked);
	}
	last_swap_at = now;
	return 1;
}

/* ---------- the clipboard, messages */

static char clipboard[1024];

int host_sdl_set_clipboard_text(const char *text)
{
	snprintf(clipboard, sizeof(clipboard), "%s", text ? text : "");
	return 1;
}

void host_sdl_get_clipboard_text(char *buffer, uint32_t size)
{
	if (size)
		snprintf(buffer, size, "%s", clipboard);
}

void host_sdl_scancode_name(int scancode, char *buffer, uint32_t size)
{
	(void)scancode;
	if (size)
		buffer[0] = 0;
}

int host_sdl_scancode_from_name(const char *name)
{
	(void)name;
	return 0;
}

int host_sdl_show_toast(const char *message, int duration, int gravity, int x, int y)
{
	(void)duration;
	(void)gravity;
	(void)x;
	(void)y;
	host_logf(HOST_LOG_INFO, "notice: %s", message ? message : "");
	return 1;
}

int host_sdl_show_simple_message_box(uint32_t flags, const char *title, const char *message)
{
	host_logf((flags & SDL_MESSAGEBOX_ERROR) ? HOST_LOG_ERROR : HOST_LOG_INFO, "message (%s): %s",
		title ? title : "", message ? message : "");
	ps4_boot_trace(message ? message : "message");
	return 1;
}

/* (no dialog yet: the default button, the first if none is) */
int host_sdl_show_message_box(uint32_t flags, const char *title, const char *message, int default_index,
	const char *button0, const char *button1, const char *button2)
{
	int chosen = default_index >= 0 ? default_index : 0;
	const char *buttons[3] = { button0, button1, button2 };

	host_logf(HOST_LOG_INFO, "question (%s): %s -> %s", title ? title : "", message ? message : "",
		buttons[chosen] ? buttons[chosen] : "?");
	(void)flags;
	return chosen;
}

/* the game list's profile link (sdl_platform.c): the PS4 has no call for an
 * app to open its browser, so the address goes to the log */
int host_sdl_open_url(const char *url)
{
	host_logf(HOST_LOG_INFO, "open url: %s", url ? url : "");
	return 0;
}

/* ---------- gamepads: one DualShock 4 for each user signed in */

#define PAD_COUNT 4

struct pad
{
	int user;
	int handle;
	OrbisPadData state;
	uint64_t read_at;
	uint64_t rumble_until;
};

static struct pad pads[PAD_COUNT];
static int pads_ready;
static uint64_t pads_checked_at;

static void pads_initialize(void)
{
	int index;

	if (pads_ready)
		return;
	sceUserServiceInitialize(NULL);
	scePadInit();
	for (index = 0; index < PAD_COUNT; index++)
	{
		pads[index].user = -1;
		pads[index].handle = -1;
	}
	pads_ready = 1;
}

static void pad_event(Uint32 type, int index)
{
	SDL_Event event;

	memset(&event, 0, sizeof(event));
	event.gdevice.type = type;
	event.gdevice.timestamp = (Uint64)host_sdl_ticks() * 1000000ULL;
	event.gdevice.which = (SDL_JoystickID)(index + 1);
	push_event(&event);
}

/* opens the pads of users who signed in, closes those of users who left
(once a second, or when forced) */
static void pads_update(int force)
{
	OrbisUserServiceLoginUserIdList users;
	uint64_t now = milliseconds_now();
	int index, slot;

	pthread_mutex_lock(&sdl_lock);
	pads_initialize();
	if (!force && now - pads_checked_at < 1000)
	{
		pthread_mutex_unlock(&sdl_lock);
		return;
	}
	pads_checked_at = now;
	pthread_mutex_unlock(&sdl_lock);
	memset(&users, 0xff, sizeof(users));
	if (sceUserServiceGetLoginUserIdList(&users) != 0)
		return;
	/* users gone */
	for (slot = 0; slot < PAD_COUNT; slot++)
	{
		int present = 0;

		if (pads[slot].user < 0)
			continue;
		for (index = 0; index < ORBIS_USER_SERVICE_MAX_LOGIN_USERS; index++)
			present |= users.userId[index] == pads[slot].user;
		if (!present)
		{
			host_logf(HOST_LOG_INFO, "gamepad %d: user %d signed out", slot + 1, pads[slot].user);
			scePadClose(pads[slot].handle);
			pads[slot].user = -1;
			pads[slot].handle = -1;
			pad_event(SDL_EVENT_GAMEPAD_REMOVED, slot);
		}
	}
	/* users new */
	for (index = 0; index < ORBIS_USER_SERVICE_MAX_LOGIN_USERS; index++)
	{
		int user = users.userId[index], known = 0, handle;

		if (user < 0)
			continue;
		for (slot = 0; slot < PAD_COUNT; slot++)
			known |= pads[slot].user == user;
		if (known)
			continue;
		for (slot = 0; slot < PAD_COUNT && pads[slot].user >= 0; slot++)
			;
		if (slot == PAD_COUNT)
			break;
		handle = scePadOpen(user, ORBIS_PAD_PORT_TYPE_STANDARD, 0, NULL);
		if (handle < 0)
			handle = scePadGetHandle(user, ORBIS_PAD_PORT_TYPE_STANDARD, 0);
		if (handle < 0)
		{
			host_logf(HOST_LOG_WARN, "gamepad for user %d: scePadOpen %#x", user, (unsigned)handle);
			continue;
		}
		memset(&pads[slot], 0, sizeof(pads[slot]));
		pads[slot].user = user;
		pads[slot].handle = handle;
		host_logf(HOST_LOG_INFO, "gamepad %d: user %d's DualShock 4", slot + 1, user);
		pad_event(SDL_EVENT_GAMEPAD_ADDED, slot);
	}
}

static struct pad *pad_of(uint32_t gamepad)
{
	if (gamepad < 1 || gamepad > PAD_COUNT || pads[gamepad - 1].handle < 0)
		return NULL;
	return &pads[gamepad - 1];
}

static const OrbisPadData *pad_state(struct pad *pad)
{
	uint64_t now = milliseconds_now();

	if (now - pad->read_at >= 4)
	{
		if (scePadReadState(pad->handle, &pad->state) != 0)
			memset(&pad->state, 0, sizeof(pad->state));
		pad->read_at = now;
	}
	return &pad->state;
}

void host_sdl_frame(void)
{
	uint64_t now = milliseconds_now();
	int slot;

	for (slot = 0; slot < PAD_COUNT; slot++)
	{
		if (pads[slot].handle >= 0 && pads[slot].rumble_until && now >= pads[slot].rumble_until)
		{
			OrbisPadVibeParam off = { 0, 0 };

			scePadSetVibration(pads[slot].handle, &off);
			pads[slot].rumble_until = 0;
		}
	}
}

/* whether a button is held on any signed-in pad (host_ime.c) */
int host_sdl_pad_any_button(void)
{
	int slot;

	pads_update(0);
	for (slot = 0; slot < PAD_COUNT; slot++)
	{
		if (pads[slot].handle >= 0 && scePadReadState(pads[slot].handle, &pads[slot].state) == 0 &&
			pads[slot].state.buttons != 0)
			return 1;
	}
	return 0;
}

int host_sdl_get_gamepads(uint32_t *ids, int capacity)
{
	int found = 0, slot;

	pads_update(0);
	for (slot = 0; slot < PAD_COUNT && found < capacity; slot++)
	{
		if (pads[slot].handle >= 0)
			ids[found++] = (uint32_t)(slot + 1);
	}
	return found;
}

uint32_t host_sdl_open_gamepad(uint32_t id)
{
	return pad_of(id) ? id : 0;
}

uint32_t host_sdl_gamepad_from_id(uint32_t id)
{
	return pad_of(id) ? id : 0;
}

/* 0..255 sticks (128 at rest) as SDL's -32768..32767, triggers as 0..32767 */
static int stick_axis(uint8_t value)
{
	return (int)value * 65535 / 255 - 32768;
}

int host_sdl_gamepad_axis(uint32_t gamepad, int axis)
{
	struct pad *pad = pad_of(gamepad);
	const OrbisPadData *state;

	if (!pad)
		return 0;
	state = pad_state(pad);
	switch (axis)
	{
	case SDL_GAMEPAD_AXIS_LEFTX: return stick_axis(state->leftStick.x);
	case SDL_GAMEPAD_AXIS_LEFTY: return stick_axis(state->leftStick.y);
	case SDL_GAMEPAD_AXIS_RIGHTX: return stick_axis(state->rightStick.x);
	case SDL_GAMEPAD_AXIS_RIGHTY: return stick_axis(state->rightStick.y);
	case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: return (int)state->analogButtons.l2 * 32767 / 255;
	case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: return (int)state->analogButtons.r2 * 32767 / 255;
	default: return 0;
	}
}

int host_sdl_gamepad_button(uint32_t gamepad, int button)
{
	struct pad *pad = pad_of(gamepad);
	uint32_t buttons;

	if (!pad)
		return 0;
	buttons = pad_state(pad)->buttons;
	switch (button)
	{
	case SDL_GAMEPAD_BUTTON_SOUTH: return (buttons & ORBIS_PAD_BUTTON_CROSS) != 0;
	case SDL_GAMEPAD_BUTTON_EAST: return (buttons & ORBIS_PAD_BUTTON_CIRCLE) != 0;
	case SDL_GAMEPAD_BUTTON_WEST: return (buttons & ORBIS_PAD_BUTTON_SQUARE) != 0;
	case SDL_GAMEPAD_BUTTON_NORTH: return (buttons & ORBIS_PAD_BUTTON_TRIANGLE) != 0;
	/* the touchpad's click is the Xbox controller's back */
	case SDL_GAMEPAD_BUTTON_BACK: return (buttons & ORBIS_PAD_BUTTON_TOUCH_PAD) != 0;
	case SDL_GAMEPAD_BUTTON_START: return (buttons & ORBIS_PAD_BUTTON_OPTIONS) != 0;
	case SDL_GAMEPAD_BUTTON_LEFT_STICK: return (buttons & ORBIS_PAD_BUTTON_L3) != 0;
	case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return (buttons & ORBIS_PAD_BUTTON_R3) != 0;
	case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return (buttons & ORBIS_PAD_BUTTON_L1) != 0;
	case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return (buttons & ORBIS_PAD_BUTTON_R1) != 0;
	case SDL_GAMEPAD_BUTTON_DPAD_UP: return (buttons & ORBIS_PAD_BUTTON_UP) != 0;
	case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return (buttons & ORBIS_PAD_BUTTON_DOWN) != 0;
	case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return (buttons & ORBIS_PAD_BUTTON_LEFT) != 0;
	case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return (buttons & ORBIS_PAD_BUTTON_RIGHT) != 0;
	case SDL_GAMEPAD_BUTTON_TOUCHPAD: return (buttons & ORBIS_PAD_BUTTON_TOUCH_PAD) != 0;
	default: return 0;
	}
}

int host_sdl_gamepad_type(uint32_t gamepad)
{
	return pad_of(gamepad) ? SDL_GAMEPAD_TYPE_PS4 : SDL_GAMEPAD_TYPE_UNKNOWN;
}

int host_sdl_rumble_gamepad(uint32_t gamepad, uint32_t low, uint32_t high, uint32_t milliseconds)
{
	struct pad *pad = pad_of(gamepad);
	OrbisPadVibeParam vibration;

	if (!pad)
		return 0;
	vibration.lgMotor = (uint8_t)(low >> 8);
	vibration.smMotor = (uint8_t)(high >> 8);
	scePadSetVibration(pad->handle, &vibration);
	pad->rumble_until = (low || high) && milliseconds ? milliseconds_now() + milliseconds : 0;
	return 1;
}

void host_sdl_close_gamepad(uint32_t gamepad)
{
	(void)gamepad;
}

/* ---------- audio: a stream feeds sceAudioOut from its own thread */

#define AUDIO_GRAIN 256 /* frames a sceAudioOutOutput takes */
#define AUDIO_BUFFER (64 * 1024)

struct audio_stream
{
	int used;
	uint32_t callback, userdata;
	int channels;
	int is_float;
	int bytes_per_frame;
	int running;
	int closing;
	int port;
	uint8_t buffer[AUDIO_BUFFER];
	uint32_t buffered;
	pthread_mutex_t lock;
};

#define AUDIO_STREAMS 4

static struct audio_stream audio_streams[AUDIO_STREAMS];

static struct audio_stream *audio_of(uint32_t stream)
{
	if (stream < 1 || stream > AUDIO_STREAMS || !audio_streams[stream - 1].used)
		return NULL;
	return &audio_streams[stream - 1];
}

static void *audio_main(void *context)
{
	struct audio_stream *stream = context;
	uint32_t handle = (uint32_t)(stream - audio_streams) + 1;
	uint32_t grain = (uint32_t)(AUDIO_GRAIN * stream->bytes_per_frame);
	uint8_t silence[AUDIO_GRAIN * 8 * 2];
	uint8_t samples[AUDIO_GRAIN * 8 * 2];

	memset(silence, 0, sizeof(silence));
	while (!stream->closing)
	{
		const void *output = silence;

		if (stream->running)
		{
			uint32_t buffered;

			pthread_mutex_lock(&stream->lock);
			buffered = stream->buffered;
			pthread_mutex_unlock(&stream->lock);
			/* the game's callback adds what is missing (SDL's
			additional/total), with SDL_PutAudioStreamData */
			if (buffered < grain && stream->callback)
				host_call_guest(stream->callback, stream->userdata, handle, grain - buffered, grain);
			pthread_mutex_lock(&stream->lock);
			if (stream->buffered >= grain)
			{
				memcpy(samples, stream->buffer, grain);
				memmove(stream->buffer, stream->buffer + grain, stream->buffered - grain);
				stream->buffered -= grain;
				output = samples;
			}
			pthread_mutex_unlock(&stream->lock);
		}
		/* (waits for the previous grain: the pace of the loop) */
		sceAudioOutOutput(stream->port, output);
	}
	return NULL;
}

uint32_t host_sdl_open_audio_stream(uint32_t device, const void *spec, uint32_t callback, uint32_t userdata)
{
	const struct { int32_t format; int32_t channels; int32_t frequency; } *guest_spec = spec;
	struct audio_stream *stream = NULL;
	int index, format;
	static int audio_initialized;

	if (device == SDL_AUDIO_DEVICE_DEFAULT_RECORDING || !guest_spec)
	{
		set_error("no recording device on the PS4 yet");
		return 0;
	}
	if ((guest_spec->format != SDL_AUDIO_S16LE && guest_spec->format != SDL_AUDIO_F32LE) ||
		(guest_spec->channels != 1 && guest_spec->channels != 2) || guest_spec->frequency != 48000)
	{
		host_logf(HOST_LOG_ERROR, "audio: format %#x, %d channels at %d Hz is not supported",
			(unsigned)guest_spec->format, guest_spec->channels, guest_spec->frequency);
		set_error("unsupported audio format");
		return 0;
	}
	for (index = 0; index < AUDIO_STREAMS && !stream; index++)
	{
		if (!audio_streams[index].used)
			stream = &audio_streams[index];
	}
	if (!stream)
		return 0;
	if (!audio_initialized)
	{
		sceAudioOutInit();
		audio_initialized = 1;
	}
	memset(stream, 0, sizeof(*stream));
	pthread_mutex_init(&stream->lock, NULL);
	stream->channels = guest_spec->channels;
	stream->is_float = guest_spec->format == SDL_AUDIO_F32LE;
	stream->bytes_per_frame = stream->channels * (stream->is_float ? 4 : 2);
	stream->callback = callback;
	stream->userdata = userdata;
	format = stream->is_float ?
		(stream->channels == 2 ? ORBIS_AUDIO_OUT_PARAM_FORMAT_FLOAT_STEREO : ORBIS_AUDIO_OUT_PARAM_FORMAT_FLOAT_MONO) :
		(stream->channels == 2 ? ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO : ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_MONO);
	/* (the system user: the main output) */
	stream->port = sceAudioOutOpen(0xff, ORBIS_AUDIO_OUT_PORT_TYPE_MAIN, 0, AUDIO_GRAIN, 48000, format);
	if (stream->port < 0)
	{
		host_logf(HOST_LOG_ERROR, "audio: sceAudioOutOpen %#x", (unsigned)stream->port);
		set_error("sceAudioOutOpen failed");
		return 0;
	}
	stream->used = 1;
	if (host_native_thread_create(audio_main, stream, 256 * 1024, "audio") != 0)
	{
		sceAudioOutClose(stream->port);
		stream->used = 0;
		return 0;
	}
	host_logf(HOST_LOG_INFO, "audio: %d channels of %s at 48 kHz", stream->channels, stream->is_float ? "float" : "16-bit");
	return (uint32_t)(stream - audio_streams) + 1;
}

int host_sdl_put_audio_stream_data(uint32_t handle, const void *data, int length)
{
	struct audio_stream *stream = audio_of(handle);
	uint32_t room;

	if (!stream || length < 0)
		return 0;
	pthread_mutex_lock(&stream->lock);
	room = AUDIO_BUFFER - stream->buffered;
	if ((uint32_t)length > room)
		length = (int)room;
	memcpy(stream->buffer + stream->buffered, data, (size_t)length);
	stream->buffered += (uint32_t)length;
	pthread_mutex_unlock(&stream->lock);
	return 1;
}

int host_sdl_resume_audio_stream_device(uint32_t handle)
{
	struct audio_stream *stream = audio_of(handle);

	if (!stream)
		return 0;
	stream->running = 1;
	return 1;
}

int host_sdl_get_audio_stream_data(uint32_t handle, void *data, int length)
{
	(void)handle;
	(void)data;
	(void)length;
	return 0;
}

int host_sdl_get_audio_stream_available(uint32_t handle)
{
	struct audio_stream *stream = audio_of(handle);

	return stream ? (int)stream->buffered : 0;
}

void host_sdl_destroy_audio_stream(uint32_t handle)
{
	struct audio_stream *stream = audio_of(handle);

	if (!stream)
		return;
	stream->running = 0;
	stream->closing = 1;
}
