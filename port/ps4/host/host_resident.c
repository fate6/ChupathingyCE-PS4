/*
HOST_RESIDENT.C

The map cache files the game copies under the save folder, kept in memory.

Halo copies each map it plays from the data folder into a cache file
(save/z/cacheNNN.map, 22-291 MB), then reads that file back to load the
level. On the console that second read is the largest part of a level load:
in v01.05's warm run a restart spent 1.76 s, of which 23 reads of 256 KB took
30-207 ms each (the file had been written minutes before, but the system's
file cache does not keep it). The bytes are already in this process's hands
as the copy writes them, so they are kept here as they are written and reads
are served from them; the disk copy is still made, for the next start.

Only the save folder's .map files are kept (up to RESIDENT_LIMIT), and only
for this run: a later start reads them from the disk as before. host_low_map
gives the memory (the game's own direct-memory pools), freed again when a
file is evicted.
*/

#include "host.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define RESIDENT_FILES 8
#define RESIDENT_LIMIT (1024u << 20)
#define RESIDENT_PATH 512
#define RESIDENT_DESCRIPTORS 1024
#define RESIDENT_GROWTH_MINIMUM (1u << 20)
/* the preload is started when the first frame is presented (host_sdl.c), and
waits a little so the menu's own last work is done first */
#define RESIDENT_PRELOAD_DELAY 500000

int32_t ps4_usleep(uint32_t microseconds) __asm__("sceKernelUsleep");

struct resident_file
{
	int used;
	int busy; /* being filled by the preload thread */
	char path[RESIDENT_PATH];
	uint8_t *data;
	size_t size;
	size_t capacity;
	uint64_t last_use;
	uint64_t served; /* bytes read from memory, for the log */
};

static struct resident_file resident_files[RESIDENT_FILES];
static int resident_fd[RESIDENT_DESCRIPTORS]; /* the file's index + 1, 0 none */
static size_t resident_bytes;
static uint64_t resident_clock;
static pthread_mutex_t resident_lock = PTHREAD_MUTEX_INITIALIZER;

/* a map cache file: a .map under the save folder (the data folder's maps are
the originals, read once and kept by the system) */
static int resident_wanted(const char *path)
{
	const char *name, *dot;

	if (!strstr(path, "/save/"))
		return 0;
	name = strrchr(path, '/');
	name = name ? name + 1 : path;
	dot = strrchr(name, '.');
	if (dot && !strcmp(dot, ".map"))
		return 1;
	/* a checkpoint's saved game (20 MB), read back when it loads */
	return !strcmp(name, "savegame.bin");
}

static void resident_release(struct resident_file *file)
{
	size_t capacity = file->capacity;

	if (file->data)
		host_low_unmap(file->data, capacity);
	file->data = NULL;
	file->size = 0;
	file->capacity = 0;
	file->used = 0;
	file->path[0] = 0;
	if (resident_bytes >= capacity)
		resident_bytes -= capacity;
	else
		resident_bytes = 0;
}

static void resident_detach(struct resident_file *file)
{
	int fd, index = (int)(file - resident_files) + 1;

	for (fd = 0; fd < RESIDENT_DESCRIPTORS; fd++)
		if (resident_fd[fd] == index)
			resident_fd[fd] = 0;
}

/* frees the least recently used file that is not keep; 0 if there was none */
static int resident_evict(const struct resident_file *keep)
{
	struct resident_file *victim = NULL;
	int index;

	for (index = 0; index < RESIDENT_FILES; index++)
		if (resident_files[index].used && !resident_files[index].busy && &resident_files[index] != keep &&
			(!victim || resident_files[index].last_use < victim->last_use))
			victim = &resident_files[index];
	if (!victim)
		return 0;
	resident_detach(victim);
	resident_release(victim);
	return 1;
}

static struct resident_file *resident_find(const char *path)
{
	int index;

	for (index = 0; index < RESIDENT_FILES; index++)
		if (resident_files[index].used && !strcmp(resident_files[index].path, path))
			return &resident_files[index];
	return NULL;
}

static struct resident_file *resident_create(const char *path)
{
	struct resident_file *file = NULL;
	int index;

	for (index = 0; index < RESIDENT_FILES && !file; index++)
		if (!resident_files[index].used)
			file = &resident_files[index];
	while (!file && resident_evict(NULL))
		for (index = 0; index < RESIDENT_FILES && !file; index++)
			if (!resident_files[index].used)
				file = &resident_files[index];
	if (!file)
		return NULL;
	memset(file, 0, sizeof(*file));
	file->used = 1;
	snprintf(file->path, sizeof(file->path), "%s", path);
	return file;
}

/* makes the file's buffer hold need bytes; 0 on success */
static int resident_grow(struct resident_file *file, size_t need)
{
	size_t capacity = file->capacity ? file->capacity : RESIDENT_GROWTH_MINIMUM;
	void *data;

	if (need > RESIDENT_LIMIT)
		return -1;
	while (capacity < need)
		capacity += capacity / 2;
	if (capacity > RESIDENT_LIMIT)
		capacity = RESIDENT_LIMIT;
	while (resident_bytes - file->capacity + capacity > RESIDENT_LIMIT)
		if (!resident_evict(file))
			return -1;
	data = host_low_map(capacity, 3); /* PROT_READ | PROT_WRITE */
	if (!data)
		return -1;
	if (file->data)
	{
		memcpy(data, file->data, file->size);
		host_low_unmap(file->data, file->capacity);
	}
	resident_bytes += capacity - file->capacity;
	file->data = data;
	file->capacity = capacity;
	return 0;
}

void host_resident_attach(int fd, const char *path, int flags)
{
	struct resident_file *file;

	struct stat information;

	if (fd < 0 || fd >= RESIDENT_DESCRIPTORS || !resident_wanted(path))
		return;
	/* (the save folder has small .map files of its own: the profile's hdmu.map) */
	if (stat(path, &information) != 0 || !S_ISREG(information.st_mode) ||
		information.st_size < (off_t)RESIDENT_GROWTH_MINIMUM)
		return;
	pthread_mutex_lock(&resident_lock);
	file = resident_find(path);
	if (!file && (flags & (O_WRONLY | O_RDWR)))
		file = resident_create(path);
	if (file)
	{
		if (flags & O_TRUNC)
			file->size = 0;
		if (file->size)
			host_logf(HOST_LOG_INFO, "resident: %s: %llu MB in memory", file->path,
				(unsigned long long)(file->size >> 20));
		file->last_use = ++resident_clock;
		resident_fd[fd] = (int)(file - resident_files) + 1;
	}
	pthread_mutex_unlock(&resident_lock);
}

void host_resident_write(int fd, const void *data, size_t size, off_t offset)
{
	struct resident_file *file;
	int index;

	if (fd < 0 || fd >= RESIDENT_DESCRIPTORS || offset < 0 || !size)
		return;
	pthread_mutex_lock(&resident_lock);
	index = resident_fd[fd];
	if (index)
	{
		file = &resident_files[index - 1];
		if (file->used && (size_t)offset + size <= RESIDENT_LIMIT &&
			resident_grow(file, (size_t)offset + size) == 0)
		{
			memcpy(file->data + offset, data, size);
			if ((size_t)offset + size > file->size)
				file->size = (size_t)offset + size;
			file->last_use = ++resident_clock;
		}
	}
	pthread_mutex_unlock(&resident_lock);
}

/* serves up to size bytes from the file's memory at offset; 0 if none */
static size_t resident_copy(int fd, void *buffer, size_t size, off_t offset)
{
	struct resident_file *file;
	size_t served = 0;
	int index;

	if (fd < 0 || fd >= RESIDENT_DESCRIPTORS || offset < 0 || !size)
		return 0;
	pthread_mutex_lock(&resident_lock);
	index = resident_fd[fd];
	if (index)
	{
		file = &resident_files[index - 1];
		if (file->used && (size_t)offset < file->size)
		{
			served = file->size - (size_t)offset;
			if (served > size)
				served = size;
			uint64_t before = file->served;

			memcpy(buffer, file->data + offset, served);
			file->served += served;
			if (file->served / (64u << 20) != before / (64u << 20))
				host_logf(HOST_LOG_INFO, "resident: %s: %llu MB served from memory", file->path,
					(unsigned long long)(file->served >> 20));
			file->last_use = ++resident_clock;
		}
	}
	pthread_mutex_unlock(&resident_lock);
	return served;
}

long host_resident_read(int fd, void *buffer, size_t size)
{
	off_t offset = lseek(fd, 0, SEEK_CUR);
	size_t served;
	ssize_t rest;

	if (offset < 0 || !size)
		return -1;
	served = resident_copy(fd, buffer, size, offset);
	if (!served)
		return -1;
	if (lseek(fd, (off_t)served, SEEK_CUR) < 0)
		return -1;
	if (served == size)
		return (long)size;
	rest = read(fd, (uint8_t *)buffer + served, size - served);
	if (rest < 0)
		return served ? (long)served : -1;
	return (long)(served + (size_t)rest);
}

long host_resident_pread(int fd, void *buffer, size_t size, off_t offset)
{
	size_t served = resident_copy(fd, buffer, size, offset);
	ssize_t rest;

	if (!served)
		return -1;
	if (served == size)
		return (long)size;
	rest = pread(fd, (uint8_t *)buffer + served, size - served, offset + (off_t)served);
	if (rest < 0)
		return served ? (long)served : -1;
	return (long)(served + (size_t)rest);
}

void host_resident_close(int fd)
{
	int index;

	if (fd < 0 || fd >= RESIDENT_DESCRIPTORS)
		return;
	pthread_mutex_lock(&resident_lock);
	index = resident_fd[fd];
	resident_fd[fd] = 0;
	if (index)
	{
		struct resident_file *file = &resident_files[index - 1];

		if (file->used && file->served >= (16u << 20))
			host_logf(HOST_LOG_INFO, "resident: %s: %llu MB served from memory",
				file->path, (unsigned long long)(file->served >> 20));
	}
	pthread_mutex_unlock(&resident_lock);
}

void host_resident_dup(int from, int to)
{
	if (from < 0 || from >= RESIDENT_DESCRIPTORS || to < 0 || to >= RESIDENT_DESCRIPTORS)
		return;
	pthread_mutex_lock(&resident_lock);
	resident_fd[to] = resident_fd[from];
	pthread_mutex_unlock(&resident_lock);
}

/* gives the resident files' memory back at the end, so the system's teardown
has no large mapping of ours to walk (a preload still filling its file is
left alone: the system frees it with the process) */
void host_resident_shutdown(void)
{
	int index;

	pthread_mutex_lock(&resident_lock);
	for (index = 0; index < RESIDENT_FILES; index++)
		if (resident_files[index].used && !resident_files[index].busy)
			resident_release(&resident_files[index]);
	pthread_mutex_unlock(&resident_lock);
}

/* ---------- the preload

A launch reads the map it last played from its cache file (cacheNNN.map),
and that file is not written again this run. So the newest one is read into
memory on a thread of its own while the menu loads (a 291 MB map takes 1.7 s,
the menu 2.6 s), and a load that starts later is served from memory. The
game's reads may arrive while it fills: the bytes before file->size are
already there, and the rest come from the disk as usual. */

static void *preload_thread(void *argument);

void host_resident_preload(const char *path)
{
	struct stat information;
	struct resident_file *file;
	uint8_t *data;
	size_t total, done = 0;
	int fd;

	if (!resident_wanted(path) || stat(path, &information) != 0 || !S_ISREG(information.st_mode))
		return;
	if (information.st_size <= 0 || (size_t)information.st_size > RESIDENT_LIMIT)
		return;
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return;
	pthread_mutex_lock(&resident_lock);
	file = resident_find(path);
	if (file && file->busy)
		file = NULL;
	else if (!file)
		file = resident_create(path);
	if (!file || resident_grow(file, (size_t)information.st_size) != 0)
	{
		pthread_mutex_unlock(&resident_lock);
		close(fd);
		return;
	}
	file->busy = 1;
	file->size = 0;
	data = file->data;
	total = (size_t)information.st_size;
	host_logf(HOST_LOG_INFO, "resident: preloading %s (%lu MB)", path, (unsigned long)(total >> 20));
	pthread_mutex_unlock(&resident_lock);

	while (done < total)
	{
		size_t chunk = total - done;
		ssize_t got;

		if (chunk > (4u << 20))
			chunk = 4u << 20;
		got = pread(fd, data + done, chunk, (off_t)done);
		if (got <= 0)
			break;
		done += (size_t)got;
		pthread_mutex_lock(&resident_lock);
		file->size = done;
		pthread_mutex_unlock(&resident_lock);
	}
	close(fd);
	pthread_mutex_lock(&resident_lock);
	file->busy = 0;
	host_logf(HOST_LOG_INFO, "resident: preloaded %s (%lu MB)", path, (unsigned long)(file->size >> 20));
	pthread_mutex_unlock(&resident_lock);
}

struct preload_job
{
	char path[RESIDENT_PATH];
};

static void *preload_thread(void *argument)
{
	struct preload_job *job = argument;

	ps4_usleep(RESIDENT_PRELOAD_DELAY);
	host_resident_preload(job->path);
	/* the checkpoint's saved game too, after the map */
	{
		char savegame[RESIDENT_PATH];

		snprintf(savegame, sizeof(savegame), "%.*s/savegame.bin",
			(int)(strlen(job->path) - strlen(strrchr(job->path, '/'))), job->path);
		host_resident_preload(savegame);
	}
	free(job);
	return NULL;
}

/* reads the newest cacheNNN.map under folder into memory on a thread */
void host_resident_preload_newest(const char *folder)
{
	char path[RESIDENT_PATH], newest[RESIDENT_PATH] = {0};
	struct stat newest_information;
	struct preload_job *job;
	pthread_t thread;
	int index;

	memset(&newest_information, 0, sizeof(newest_information));
	for (index = 0; index < 8; index++)
	{
		struct stat information;

		snprintf(path, sizeof(path), "%s/cache%03d.map", folder, index);
		if (stat(path, &information) != 0 || !S_ISREG(information.st_mode) || information.st_size <= 0)
			continue;
		if (!newest[0] || information.st_mtime > newest_information.st_mtime ||
			(information.st_mtime == newest_information.st_mtime && information.st_size > newest_information.st_size))
		{
			snprintf(newest, sizeof(newest), "%s", path);
			newest_information = information;
		}
	}
	if (!newest[0])
		return;
	job = malloc(sizeof(*job));
	if (!job)
		return;
	snprintf(job->path, sizeof(job->path), "%s", newest);
	if (pthread_create(&thread, NULL, preload_thread, job) != 0)
	{
		free(job);
		return;
	}
	pthread_detach(thread);
}
