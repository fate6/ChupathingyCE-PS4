/*
HOST_IME.C

The PS4's own on-screen keyboard (the IME dialog, libSceImeDialog) for the
game's menu text fields: the port's menus are the PC version's, whose text
fields take what a keyboard types, and the PS4 build has no keyboard. The
guest asks the host to show the console's keyboard in place of the keys
(platform_text_dialog_* in port/linux/src/sdl_platform.c, the host imports
host_ime_dialog_*).

The guest opens a dialog with the field's text and asks its state every
frame; the dialog is the system's, drawn over the game's frames while the
game keeps presenting them. When the player is done, the text comes back to
the guest (UTF-8; the fields keep printable ASCII, as the Xbox's do).
*/

#include "host.h"

#include <orbis/_types/ime_dialog.h>
#include <orbis/Sysmodule.h>
#include <orbis/UserService.h>

#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* libSceImeDialog's calls (orbis/ImeDialog.h declares them without their
arguments, and its sceImeDialogAbort as void) */
extern int sceImeDialogInit(const OrbisImeDialogSetting *param, const OrbisImeSettingsExtended *extended);
extern OrbisDialogStatus sceImeDialogGetStatus(void);
extern int sceImeDialogGetResult(OrbisDialogResult *result);
extern int sceImeDialogTerm(void);
extern int sceImeDialogAbort(void);
extern int sceImeDialogGetPanelSizeExtended(const OrbisImeDialogSetting *param,
	const OrbisImeSettingsExtended *extended, uint32_t *width, uint32_t *height);

/* SceImeOption bits (SIE's libime/ime_types.h; OpenOrbis's header has the
types but not these) */
#define HOST_IME_OPTION_NO_AUTO_CAPITALIZATION 0x00000002u
#define HOST_IME_OPTION_PASSWORD 0x00000004u

#define HOST_IME_MAX_TEXT 2048
/* how long the game's input stays neutral after the dialog closes if a
button is still held (the one that pressed Done or Cancel) */
#define HOST_IME_RELEASE_MS 2000

static int ime_loaded;
static int ime_running;
/* when the dialog was opened (the status can read NONE for a moment)
and when it closed */
static uint64_t ime_opened_at;
/* the dialog has closed and its result was taken; the game's input is
neutral until the pad's buttons are let go of */
static int ime_wait_release;
static uint64_t ime_release_since;

static OrbisImeDialogSetting ime_param;
/* the dialog's buffers as UTF-16 code units (the system's wchar_t):
its text, title and placeholder */
static uint16_t ime_text[HOST_IME_MAX_TEXT + 1];
static uint16_t ime_title[129];
static uint16_t ime_placeholder[65];
static char ime_result[HOST_IME_MAX_TEXT * 4 + 1];

static uint64_t ime_now_ms(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

static size_t utf8_to_utf16(uint16_t *out, size_t capacity, const char *in)
{
	size_t used = 0;
	const unsigned char *at = (const unsigned char *)(in ? in : "");

	while (*at && used + 1 < capacity)
	{
		uint32_t code;

		if (at[0] < 0x80)
		{
			code = at[0];
			at += 1;
		}
		else if ((at[0] & 0xe0) == 0xc0 && (at[1] & 0xc0) == 0x80)
		{
			code = ((uint32_t)(at[0] & 0x1f) << 6) | (at[1] & 0x3f);
			at += 2;
		}
		else if ((at[0] & 0xf0) == 0xe0 && (at[1] & 0xc0) == 0x80 && (at[2] & 0xc0) == 0x80)
		{
			code = ((uint32_t)(at[0] & 0x0f) << 12) | ((uint32_t)(at[1] & 0x3f) << 6) | (at[2] & 0x3f);
			at += 3;
		}
		else if ((at[0] & 0xf8) == 0xf0 && (at[1] & 0xc0) == 0x80 && (at[2] & 0xc0) == 0x80 &&
			(at[3] & 0xc0) == 0x80)
		{
			code = ((uint32_t)(at[0] & 0x07) << 18) | ((uint32_t)(at[1] & 0x3f) << 12) |
				((uint32_t)(at[2] & 0x3f) << 6) | (at[3] & 0x3f);
			at += 4;
		}
		else
		{
			code = '?';
			at += 1;
		}
		if (code < 0x10000)
			out[used++] = (uint16_t)code;
		else if (used + 2 < capacity)
		{
			code -= 0x10000;
			out[used++] = (uint16_t)(0xd800 + (code >> 10));
			out[used++] = (uint16_t)(0xdc00 + (code & 0x3ff));
		}
	}
	out[used] = 0;
	return used;
}

static size_t utf16_to_utf8(char *out, size_t capacity, const uint16_t *in)
{
	size_t used = 0;

	while (*in)
	{
		uint32_t code = *in++;
		unsigned char bytes[4];
		size_t count;

		if (code >= 0xd800 && code <= 0xdbff && *in >= 0xdc00 && *in <= 0xdfff)
			code = 0x10000 + ((code - 0xd800) << 10) + (*in++ - 0xdc00);
		if (code < 0x80)
		{
			bytes[0] = (unsigned char)code;
			count = 1;
		}
		else if (code < 0x800)
		{
			bytes[0] = (unsigned char)(0xc0 | (code >> 6));
			bytes[1] = (unsigned char)(0x80 | (code & 0x3f));
			count = 2;
		}
		else if (code < 0x10000)
		{
			bytes[0] = (unsigned char)(0xe0 | (code >> 12));
			bytes[1] = (unsigned char)(0x80 | ((code >> 6) & 0x3f));
			bytes[2] = (unsigned char)(0x80 | (code & 0x3f));
			count = 3;
		}
		else
		{
			bytes[0] = (unsigned char)(0xf0 | (code >> 18));
			bytes[1] = (unsigned char)(0x80 | ((code >> 12) & 0x3f));
			bytes[2] = (unsigned char)(0x80 | ((code >> 6) & 0x3f));
			bytes[3] = (unsigned char)(0x80 | (code & 0x3f));
			count = 4;
		}
		if (used + count + 1 > capacity)
			break;
		memcpy(out + used, bytes, count);
		used += count;
	}
	out[used] = 0;
	return used;
}

/* the dialog's centre in the system's coordinates: 1920x1080 space by
default; on a 4K screen the panel comes in 4K coordinates when the system
reports it that way, which asks for the over-2K option */
static void ime_position(uint32_t *option, float *x, float *y)
{
	uint32_t width = 0, height = 0;

	*x = 960.0f;
	*y = 540.0f;
	if (host_screen_width() <= 1920)
		return;
	/* (the panel's size, if the system gives it: >= 1280 wide is 4K
	coordinates, a 1080p panel is about 800) */
	if (sceImeDialogGetPanelSizeExtended(&ime_param, NULL, &width, &height) == 0 && width > 0)
	{
		host_logf(HOST_LOG_INFO, "ime: panel %ux%u at screen %dx%d", (unsigned)width, (unsigned)height,
			host_screen_width(), host_screen_height());
		if (width >= 1280)
		{
			*option |= 0x00004000u; /* SCE_IME_OPTION_USE_OVER_2K_COORDINATES */
			*x = (float)host_screen_width() * 0.5f;
			*y = (float)host_screen_height() * 0.5f;
		}
	}
}

int host_ime_dialog_open(const char *title, const char *placeholder, const char *initial, int maximum, int password)
{
	int32_t user = -1;
	uint32_t option;
	float x, y;
	int result;

	if (ime_running)
		return -1;
	if (!ime_loaded)
	{
		result = (int)sceSysmoduleLoadModule(ORBIS_SYSMODULE_IME_DIALOG);
		host_logf(HOST_LOG_INFO, "ime: load module = %#x", (unsigned)result);
		ime_loaded = 1;
		if (result != 0)
			return -1;
	}
	if (maximum < 1)
		maximum = 1;
	if (maximum > HOST_IME_MAX_TEXT - 1)
		maximum = HOST_IME_MAX_TEXT - 1;
	if (sceUserServiceGetInitialUser(&user) != 0 || user < 0)
	{
		OrbisUserServiceLoginUserIdList users;
		int index;

		memset(&users, 0xff, sizeof(users));
		if (sceUserServiceGetLoginUserIdList(&users) == 0)
		{
			for (index = 0; index < ORBIS_USER_SERVICE_MAX_LOGIN_USERS; index++)
			{
				if (users.userId[index] >= 0)
				{
					user = users.userId[index];
					break;
				}
			}
		}
	}
	if (user < 0)
		user = 0;
	utf8_to_utf16(ime_text, sizeof(ime_text) / sizeof(ime_text[0]), initial);
	ime_text[maximum] = 0;
	utf8_to_utf16(ime_title, sizeof(ime_title) / sizeof(ime_title[0]), title);
	utf8_to_utf16(ime_placeholder, sizeof(ime_placeholder) / sizeof(ime_placeholder[0]), placeholder);
	memset(&ime_param, 0, sizeof(ime_param));
	ime_param.userId = (uint32_t)user;
	/* (a password dialog takes only the basic Latin type: the default type
	is refused with 0x80bc0030, SCE_IME_ERROR_INVALID_PARAM) */
	if (password)
	{
		ime_param.type = ORBIS_TYPE_BASIC_LATIN;
		option = HOST_IME_OPTION_PASSWORD;
	}
	else
	{
		ime_param.type = ORBIS_TYPE_DEFAULT;
		option = HOST_IME_OPTION_NO_AUTO_CAPITALIZATION;
	}
	ime_param.supportedLanguages = 0;
	ime_param.enterLabel = ORBIS_BUTTON_LABEL_DEFAULT;
	ime_param.inputMethod = ORBIS__DEFAULT;
	ime_param.filter = NULL;
	ime_param.option = option;
	ime_param.maxTextLength = (uint32_t)maximum;
	ime_param.inputTextBuffer = (wchar_t *)ime_text;
	ime_param.horizontalAlignment = ORBIS_H_CENTER;
	ime_param.verticalAlignment = ORBIS_V_CENTER;
	ime_param.placeholder = placeholder && *placeholder ? (const wchar_t *)ime_placeholder : NULL;
	ime_param.title = title && *title ? (const wchar_t *)ime_title : NULL;
	ime_position(&option, &x, &y);
	ime_param.option = option;
	ime_param.posx = x;
	ime_param.posy = y;
	result = sceImeDialogInit(&ime_param, NULL);
	host_logf(HOST_LOG_INFO, "ime: open = %#x (user %d, type %d, option %#x, max %d, %s, at %.0f,%.0f)", (unsigned)result,
		(int)user, (int)ime_param.type, (unsigned)option, maximum, password ? "password" : "text", x, y);
	if (result != 0)
		return -1;
	ime_running = 1;
	ime_wait_release = 0;
	ime_opened_at = ime_now_ms();
	return 0;
}

/* 0 while the dialog runs; 1 when the player finished (text holds the
text); 2 when they cancelled (or it ended abnormally) */
int host_ime_dialog_poll(char *text, unsigned int size)
{
	OrbisDialogStatus status;
	OrbisDialogResult result;
	int got;

	if (!ime_running)
		return 0;
	status = sceImeDialogGetStatus();
	if (status == ORBIS_DIALOG_STATUS_NONE)
	{
		/* (the status can read NONE for a moment right after Init) */
		if (ime_now_ms() - ime_opened_at < 1000)
			return 0;
		ime_running = 0;
		ime_wait_release = 1;
		ime_release_since = ime_now_ms();
		return 2;
	}
	if (status == ORBIS_DIALOG_STATUS_RUNNING)
		return 0;
	memset(&result, 0, sizeof(result));
	got = sceImeDialogGetResult(&result);
	ime_running = 0;
	ime_wait_release = 1;
	ime_release_since = ime_now_ms();
	sceImeDialogTerm();
	host_logf(HOST_LOG_INFO, "ime: finished (result %#x, end %d)", (unsigned)got, (int)result.endstatus);
	if (got != 0 || result.endstatus != ORBIS_DIALOG_OK)
		return 2;
	if (text && size)
	{
		size_t length;

		utf16_to_utf8(ime_result, sizeof(ime_result), ime_text);
		length = strlen(ime_result);
		if (length >= size)
			length = size - 1;
		memcpy(text, ime_result, length);
		text[length] = 0;
	}
	return 1;
}

void host_ime_dialog_cancel(void)
{
	OrbisDialogResult result;
	int tries;

	if (!ime_running)
		return;
	sceImeDialogAbort();
	for (tries = 0; tries < 100 && sceImeDialogGetStatus() == ORBIS_DIALOG_STATUS_RUNNING; tries++)
		usleep(1000);
	memset(&result, 0, sizeof(result));
	sceImeDialogGetResult(&result);
	sceImeDialogTerm();
	ime_running = 0;
	ime_wait_release = 1;
	ime_release_since = ime_now_ms();
	host_logf(HOST_LOG_INFO, "ime: aborted");
}

/* whether the dialog is up, or its result has just been taken and the pad's
buttons are still held (the game's input stays neutral meanwhile) */
int host_ime_dialog_active(void)
{
	if (ime_running)
		return 1;
	if (ime_wait_release)
	{
		if (host_sdl_pad_any_button() && ime_now_ms() - ime_release_since < HOST_IME_RELEASE_MS)
			return 1;
		ime_wait_release = 0;
	}
	return 0;
}
