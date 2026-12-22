/*
HOST_MAIN.C

Entry point of the PS4 port (the eboot's main).

It reserves the guest's memory below 4 GB, loads the guest image (the game,
built as x32 code) from the package, gives it an environment describing
where the game data and saves live, and runs its main() on a thread of its
own with its stack in guest memory (host_thread.c). The main thread then
only waits: the game ends the process itself (host_exit).

Storage: the game data (the folder holding maps/) and the settings
(config.toml) are in /data/OpenCE; saves in its save/ folder. A disc image
(.iso) put there is extracted to maps/ at the first start (the platform
layer's own extraction, port/linux/src/xiso.c).
*/

#include "host.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int32_t ps4_usleep(uint32_t microseconds) __asm__("sceKernelUsleep");
/* libSceSystemService: what the system's own Close Application does */
int32_t sceSystemServiceGetAppIdOfBigApp(void) __asm__("sceSystemServiceGetAppIdOfBigApp");
int32_t sceSystemServiceKillApp(uint32_t appid, int32_t opt, int32_t method, int32_t reason)
	__asm__("sceSystemServiceKillApp");
/* libSceSystemService: dismisses the package's launch picture (pic1.png), which the system otherwise keeps
 * over the app until it says it has a picture of its own (the Vulkan WSI does it at its first flip; the GL
 * fallback does not, so it is done here, for both) */
int32_t sceSystemServiceHideSplashScreen(void) __asm__("sceSystemServiceHideSplashScreen");
/* port/ps4_net.cpp: load libSceNet and initialise its pool before any socket is used */
void ps4_net_initialize(void);

/* ---------- logging and termination */

static int log_file = -1;
static pthread_mutex_t log_file_lock = PTHREAD_MUTEX_INITIALIZER;

static void log_write(int priority, const char *text)
{
	char line[1200];
	struct timespec now;
	int length;

	clock_gettime(CLOCK_MONOTONIC, &now);
	length = snprintf(line, sizeof(line), "%5ld.%03ld %s %s\n", (long)now.tv_sec, now.tv_nsec / 1000000L,
		priority >= HOST_LOG_ERROR ? "E" : priority >= HOST_LOG_WARN ? "W" : "I", text);
	if (length < 0)
		return;
	if (length > (int)sizeof(line) - 1)
		length = (int)sizeof(line) - 1;
	pthread_mutex_lock(&log_file_lock);
	if (log_file < 0)
	{
		mkdir(HOST_DATA_ROOT, 0777);
		log_file = open(HOST_DATA_ROOT "/opence.log", O_WRONLY | O_CREAT | O_TRUNC, 0666);
	}
	if (log_file >= 0)
		write(log_file, line, (size_t)length);
	pthread_mutex_unlock(&log_file_lock);
}

void host_log(int priority, const char *text)
{
	log_write(priority, text ? text : "");
}

void host_logf_v(int priority, const char *format, va_list arguments)
{
	char message[1024];

	vsnprintf(message, sizeof(message), format, arguments);
	log_write(priority, message);
}

void host_logf(int priority, const char *format, ...)
{
	va_list arguments;

	va_start(arguments, format);
	host_logf_v(priority, format, arguments);
	va_end(arguments);
}

void host_fatal(const char *format, ...)
{
	char message[1024];
	va_list arguments;

	va_start(arguments, format);
	vsnprintf(message, sizeof(message), format, arguments);
	va_end(arguments);
	log_write(HOST_LOG_ERROR, message);
	ps4_boot_trace(message);
	_exit(1);
}

void host_abort(const char *reason)
{
	host_logf(HOST_LOG_ERROR, "guest abort: %s", reason);
	ps4_boot_trace(reason);
	abort();
}

void host_exit(int code)
{
	host_syscall_flush();
	host_resident_shutdown();
	host_logf(HOST_LOG_INFO, "the game exited (%d)", code);
	ps4_boot_trace("the game exited");
	/* Ask the system to end the app, which is what its Close Application does - and do it while
	 * the GPU and video session are still live, as Close Application finds them: the system tears
	 * it all down itself. Ending the process ourselves instead leaves the system reporting a crash
	 * (CE-34878-0): libkernel exports no sceKernelExitProcess to apps, and _exit's import thunk
	 * lives in the 0x80000000 window the guest owns, so it dies with SIGSYS once a map is loaded. */
	{
		int32_t app_id = sceSystemServiceGetAppIdOfBigApp();

		if (app_id > 0)
		{
			host_logf(HOST_LOG_INFO, "exiting: sceSystemServiceKillApp(%d)", app_id);
			ps4_boot_trace("exiting: sceSystemServiceKillApp");
			sceSystemServiceKillApp((uint32_t)app_id, 0, 0, 0);
			host_logf(HOST_LOG_WARN, "exiting: sceSystemServiceKillApp returned");
		}
		else
			host_logf(HOST_LOG_WARN, "exiting: no app id (%d)", app_id);
	}
	host_sdl_shutdown();
	ps4_boot_trace("exiting");
	/* The system's own exit. A raw _exit (Sony's libc) leaves the process in a
	 * state the system reports as a crash (CE-34878-0, exception 12, and no
	 * crash log: that code is SIGSYS, which the handler does not take), and
	 * the import resolves through a thunk in the 0x80000000 window the guest
	 * owns (issue #2). libkernel exports sceKernelExitProcess; take it by name
	 * from the module, outside that window. */
	/* The system's own end for an app, as its own Close Application does. libkernel exports no
	 * sceKernelExitProcess to apps (only _exit, whose import thunk lives in the 0x80000000 window
	 * the guest owns: once a map is loaded it holds garbage, and calling it dies with SIGSYS -
	 * exception 12 to the system). */
	host_logf(HOST_LOG_INFO, "exiting: sceSystemServiceKillLocalProcess");
	sceSystemServiceKillLocalProcess();
	host_logf(HOST_LOG_WARN, "exiting: it returned, _exit");
	_exit(code);
}

int host_errno(void)
{
	return errno;
}

/* ---------- the guest's environment */

#define ENVIRONMENT_MAXIMUM 64

struct environment
{
	char *entries[ENVIRONMENT_MAXIMUM];
	int count;
};

static void environment_set(struct environment *environment, const char *name, const char *value)
{
	size_t length = strlen(name);
	char *entry = malloc(length + strlen(value) + 2);
	int index;

	sprintf(entry, "%s=%s", name, value);
	for (index = 0; index < environment->count; index++)
	{
		if (!strncmp(environment->entries[index], name, length) && environment->entries[index][length] == '=')
		{
			free(environment->entries[index]);
			environment->entries[index] = entry;
			return;
		}
	}
	if (environment->count < ENVIRONMENT_MAXIMUM)
		environment->entries[environment->count++] = entry;
	else
		free(entry);
}

/* environment.txt in the data folder: NAME=value lines for the game's
settings' environment variables (port/linux/README.md), for tests */
static void environment_file(struct environment *environment)
{
	FILE *file = fopen(HOST_DATA_ROOT "/environment.txt", "r");
	char line[512];

	if (!file)
		return;
	while (fgets(line, sizeof(line), file))
	{
		char *equals = strchr(line, '=');
		size_t length = strlen(line);

		while (length && (line[length - 1] == '\n' || line[length - 1] == '\r'))
			line[--length] = 0;
		if (!equals || line[0] == '#')
			continue;
		*equals = 0;
		environment_set(environment, line, equals + 1);
		host_logf(HOST_LOG_INFO, "environment.txt: %s=%s", line, equals + 1);
	}
	fclose(file);
}

/* env.txt in the data folder: NAME=value lines for the host itself, before
anything reads them: Mesa's switches (GALLIUM_THREAD=0, mesa_glthread=false,
ZINK_DEBUG=...), for tests without a new package */
static void host_environment_file(void)
{
	FILE *file = fopen(HOST_DATA_ROOT "/env.txt", "r");
	char line[512];

	if (!file)
		return;
	while (fgets(line, sizeof(line), file))
	{
		char *equals = strchr(line, '=');
		size_t length = strlen(line);

		while (length && (line[length - 1] == '\n' || line[length - 1] == '\r'))
			line[--length] = 0;
		if (!equals || line[0] == '#')
			continue;
		*equals = 0;
		setenv(line, equals + 1, 1);
		host_logf(HOST_LOG_INFO, "env.txt: %s=%s", line, equals + 1);
	}
	fclose(file);
}

/* copies argv and the environment into guest memory */
static uint32_t make_boot(const struct environment *environment)
{
	size_t size = 0x10000;
	char *memory = host_low_map(size, 3);
	struct halo_guest_boot *boot = (struct halo_guest_boot *)memory;
	uint32_t *argv = (uint32_t *)(memory + sizeof(*boot));
	uint32_t *environ_list = argv + 2;
	char *strings = (char *)(environ_list + ENVIRONMENT_MAXIMUM + 1);
	int index;

	if (!memory)
		host_fatal("cannot allocate the guest's environment");
	strcpy(strings, HOST_DATA_ROOT "/halo");
	argv[0] = (uint32_t)(uintptr_t)strings;
	argv[1] = 0;
	strings += strlen(strings) + 1;
	for (index = 0; index < environment->count; index++)
	{
		size_t length = strlen(environment->entries[index]) + 1;

		if (strings + length > memory + size)
			break;
		memcpy(strings, environment->entries[index], length);
		environ_list[index] = (uint32_t)(uintptr_t)strings;
		strings += length;
	}
	environ_list[index] = 0;
	boot->argc = 1;
	boot->argv = (uint32_t)(uintptr_t)argv;
	boot->environment = (uint32_t)(uintptr_t)environ_list;
	/* the PS4's pages, which musl's allocator then rounds its mappings to */
	boot->page_size = 0x4000;
	/* the Xbox window the host mapped, and the image where it was linked: the guest
	reads these when built with HALO_WINDOW_REBASE (it is not, but a boot struct
	that disagrees with the host is worse than one nothing reads) */
	boot->contiguous_base = HALO_GUEST_WINDOW_BASE;
	boot->image_shift = 0;
	boot->contiguous_size = HALO_GUEST_WINDOW_SIZE;
	return (uint32_t)(uintptr_t)boot;
}

static void *read_file(const char *path, size_t *size)
{
	int fd = open(path, O_RDONLY);
	struct stat information;
	char *data;
	size_t done = 0;

	if (fd < 0)
		return NULL;
	if (fstat(fd, &information) != 0 || information.st_size <= 0)
	{
		close(fd);
		return NULL;
	}
	data = malloc((size_t)information.st_size);
	while (data && done < (size_t)information.st_size)
	{
		ssize_t got = read(fd, data + done, (size_t)information.st_size - done);

		if (got <= 0)
		{
			free(data);
			data = NULL;
			break;
		}
		done += (size_t)got;
	}
	close(fd);
	*size = done;
	return data;
}

/* copies a file of the package beside the data (the internet play's
brokers) */
static void copy_file(const char *from, const char *to)
{
	size_t size = 0;
	void *data = read_file(from, &size);
	int fd;

	if (!data)
		return;
	fd = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd >= 0)
	{
		write(fd, data, size);
		close(fd);
	}
	free(data);
}

/* POSIX TZ for the console's offset (the guest's musl has no zone database) */
static void time_zone(char *buffer, size_t size)
{
	time_t now = time(NULL);
	struct tm local, universal;
	long offset;

	localtime_r(&now, &local);
	gmtime_r(&now, &universal);
	offset = -(long)difftime(mktime(&local), mktime(&universal));
	snprintf(buffer, size, "<L>%s%ld:%02ld", offset < 0 ? "-" : "", labs(offset) / 3600, (labs(offset) / 60) % 60);
}

/* ---------- main */

#define MAIN_STACK_SIZE (16 * 1024 * 1024)

/* the package's version (version.txt, beside the guest image): the menus' watermark and the
 * build identity say it, in place of the build's own "dev" */
static int package_version(char *text, size_t size)
{
	int fd = open(HOST_PACKAGE_ROOT "/version.txt", O_RDONLY);
	ssize_t length;

	if (fd < 0)
		return 0;
	length = read(fd, text, size - 1);
	close(fd);
	if (length <= 0)
		return 0;
	while (length > 0 && (text[length - 1] == '\n' || text[length - 1] == '\r' || text[length - 1] == ' '))
		length--;
	text[length] = 0;
	return length > 0;
}

static void *game_main(void *unused)
{
	struct environment environment = { { 0 }, 0 };
	char zone[64];
	size_t image_size = 0;
	void *image;
	struct stat information;

	(void)unused;
	mkdir(HOST_DATA_ROOT, 0777);
	mkdir(HOST_SAVE_ROOT, 0777);
	environment_set(&environment, "HOME", HOST_SAVE_ROOT);
	environment_set(&environment, "HALO_DATA_ROOT", HOST_DATA_ROOT);
	environment_set(&environment, "HALO_SAVE_ROOT", HOST_SAVE_ROOT);
	/* 480 lines in the TV's 16:9 shape (d3d8_gl.c), as Android does for its
	display */
	environment_set(&environment, "HALO_DISPLAY_WIDTH", "854");
	{
		char version[32];

		if (package_version(version, sizeof(version)))
		{
			/* (01.04 reads 1.04: the port's own release number) */
			environment_set(&environment, "HALO_VERSION", version[0] == '0' ? version + 1 : version);
			environment_set(&environment, "HALO_CHANNEL", "release");
		}
	}
	time_zone(zone, sizeof(zone));
	environment_set(&environment, "TZ", zone);
	environment_file(&environment);
	copy_file(HOST_PACKAGE_ROOT "/brokers.txt", HOST_DATA_ROOT "/brokers.txt");
	if (stat(HOST_PACKAGE_ROOT "/maps/ui.map", &information) != 0 && stat(HOST_DATA_ROOT "/maps/ui.map", &information) != 0)
		host_logf(HOST_LOG_INFO, "no maps in the package or %s yet: a disc image (.iso) there is extracted", HOST_DATA_ROOT);

	ps4_boot_trace("loading the game image");
	image = read_file(HOST_PACKAGE_ROOT "/halo_guest.elf", &image_size);
	if (!image)
		host_fatal("cannot read the game image " HOST_PACKAGE_ROOT "/halo_guest.elf");
	if (host_load_image(image, image_size) != 0)
	{
		host_memory_report_low_mappings();
		host_fatal("cannot load the game image; see " HOST_DATA_ROOT "/opence.log");
	}
	free(image);
	host_logf(HOST_LOG_INFO, "write tracking: page protection (16 KB pages)");
	ps4_boot_trace("starting the game");
	host_run_guest_main(make_boot(&environment));
}

int main(int argc, char *argv[])
{
	int fd;

	(void)argc;
	(void)argv;
	/* The guest's standard output and error are the host's log
	(host_syscall.c sends its descriptors 1 and 2 there): a file opened for
	it must never be given those numbers, which a PS4 process need not have
	open. */
	mkdir(HOST_DATA_ROOT, 0777);
	for (fd = 0; fd <= 2; fd++)
	{
		if (fcntl(fd, F_GETFD) == -1)
			open(HOST_DATA_ROOT "/stdio.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
	}
	host_logf(HOST_LOG_INFO, "OpenCE for PS4 starting");
	ps4_boot_trace("OpenCE " OPENCE_PS4_VERSION " starting");
	{
		int32_t hidden = sceSystemServiceHideSplashScreen();

		host_logf(hidden == 0 ? HOST_LOG_INFO : HOST_LOG_WARN, "launch splash hidden (%d)", hidden);
	}
	/* One launch of Sony's OpenGL ES, when a file asks for it and nothing else:
	 * the answer decides whether a Piglet backend is worth building. */
	if (access(HOST_DATA_ROOT "/piglet-probe", F_OK) == 0)
	{
		host_logf(HOST_LOG_INFO, "piglet probe: requested by " HOST_DATA_ROOT "/piglet-probe");
		host_piglet_probe();
		host_exit(0);
	}
	host_environment_file();
	if (host_memory_initialize() != 0)
	{
		host_memory_report_low_mappings();
		host_fatal("cannot reserve the game's memory below 4 GB; see " HOST_DATA_ROOT "/opence.log");
	}
	host_install_signal_handlers();
	ps4_net_initialize();
	if (host_native_thread_create(game_main, NULL, MAIN_STACK_SIZE, "game") != 0)
		host_fatal("cannot start the game thread");
	/* the game ends the process itself (host_exit) */
	for (;;)
		ps4_usleep(1000000);
}
