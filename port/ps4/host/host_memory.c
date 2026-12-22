/*
HOST_MEMORY.C

Guest address space for the PS4 port.

Everything the guest touches lies below 4 GB. On the PS4 that range holds
only the eboot (at 0x400000); the kernel library and the host's heap live
far above it. At start-up the host takes:

- the Xbox contiguous window at 0x80000000 (128 MB), mapped whole;
- the guest image's range right above it, mapped when the image loads,
  readable, writable and executable (system flexible memory, the only
  memory the PS4 lets an app run code from: the SSBU port's finding);
- the rest of the space below 4 GB as pools, reserved address space whose
  64 KB chunks are mapped with direct memory as they are handed out (to the
  guest's malloc arenas, thread stacks and anonymous mappings). The PS4 has
  no demand-zero memory to speak of: its anonymous (flexible) memory is a few
  hundred MB, committed when mapped; an app has ~4.5 GB of direct memory.

This file also implements guest memory write tracking (the interface of
port/linux/src/memory_watch.c): the renderer write-protects the pages behind
the textures it caches, and the fault handler here records the first write
to each. The PS4 protects memory in 16 KB pages, so a watched page is 16 KB
here (4 KB on Linux and Android): a write anywhere in it counts for all of
it. A system call cannot fault on the guest's behalf (it fails with EFAULT),
so the host makes pages writable before it reads into them
(host_memory_prepare_write).
*/

#include "host.h"
#include "host_watch_hash.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

/* libkernel, declared by hand (as the SSBU port's runtime/ps4/memory.c:
several OpenOrbis prototypes are wrong or take no parameters) */
int32_t ps4_reserve_range(void **address, size_t size, int32_t flags, size_t alignment) __asm__("sceKernelReserveVirtualRange");
int32_t ps4_map_direct(void **address, size_t size, int32_t protection, int32_t flags, off_t physical, size_t alignment) __asm__("sceKernelMapDirectMemory");
int32_t ps4_allocate_direct(off_t start, off_t end, size_t size, size_t alignment, int32_t type, off_t *physical) __asm__("sceKernelAllocateDirectMemory");
size_t ps4_direct_memory_size(void) __asm__("sceKernelGetDirectMemorySize");
int32_t ps4_available_direct(off_t start, off_t end, size_t alignment, off_t *physical, size_t *size) __asm__("sceKernelAvailableDirectMemorySize");
int32_t ps4_munmap(void *address, size_t size) __asm__("sceKernelMunmap");
int32_t ps4_mprotect(const void *address, size_t size, int32_t protection) __asm__("sceKernelMprotect");
int32_t ps4_map_system_flexible(void **address, size_t size, int32_t protection, int32_t flags, const char *name) __asm__("sceKernelMapNamedSystemFlexibleMemory");
int32_t ps4_map_flexible(void **address, size_t size, int32_t protection, int32_t flags, const char *name) __asm__("sceKernelMapNamedFlexibleMemory");

#define PS4_MAP_FIXED 0x10
#define PS4_WB_ONION 0
#define PROT_RW (PROT_READ | PROT_WRITE)
#define PROT_RWX (PROT_READ | PROT_WRITE | PROT_EXEC)

/* the guest's Linux mmap flags (port/ps4/guest/libc/arch/x32_guest) */
#define GUEST_MAP_FIXED 0x10
#define GUEST_MAP_ANONYMOUS 0x20
#define GUEST_MAP_FIXED_NOREPLACE 0x100000
#define GUEST_EINVAL 22
#define GUEST_ENOMEM 12
#define GUEST_EFAULT 14

#define LOW_LIMIT 0x100000000ULL
#define HOST_PAGE 0x4000ULL           /* what is protected */
#define CHUNK 0x10000ULL              /* what is mapped */
#define CHUNK_COUNT (LOW_LIMIT / CHUNK)
#define BLOCK (32ULL << 20)           /* what direct memory is allocated in */
#define MAXIMUM_FREE_CHUNKS 65536

/* the pools, in the order they are drawn from: above the image first (the
Custom Edition tag cache wants 0x40440000, Xbox build pointers) */
/* (128 MB for the guest image: 0x88000000-0x90000000; the game-browser build
is ~78 MB with its embedded overlay fonts and bss) */
#define PS4_IMAGE_RESERVE 0x08000000ULL
static const struct { uint64_t base, end; } pool_ranges[] =
{
	{ 0x90000000ULL, 0xff000000ULL },
	{ 0x42000000ULL, 0x80000000ULL },
	{ 0x20000000ULL, 0x42000000ULL },
};
#define POOL_RANGE_COUNT (sizeof(pool_ranges) / sizeof(pool_ranges[0]))

/* each 64 KB chunk below 4 GB: none of ours, reserved and free, or handed
out (then backed by direct memory, its offset / CHUNK + 1 in chunk_physical) */
enum { _chunk_none, _chunk_free, _chunk_used };
static uint8_t chunk_state[CHUNK_COUNT];
static uint32_t chunk_physical[CHUNK_COUNT];
static int pool_reserved[POOL_RANGE_COUNT];
static pthread_mutex_t memory_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t window_base, window_end;
static uint64_t image_base, image_end;

/* direct memory, handed out by chunk from blocks */
static uint64_t block_at, block_size, block_used;
static uint32_t free_physical[MAXIMUM_FREE_CHUNKS];
static uint32_t free_physical_count;
static uint64_t mapped_bytes;

static uint64_t round_up(uint64_t value, uint64_t to)
{
	return (value + to - 1) & ~(to - 1);
}

static int in_range(uint64_t address, uint64_t size, uint64_t base, uint64_t end)
{
	return address >= base && address + size <= end && address + size >= address;
}

uint64_t host_direct_memory_free(void)
{
	off_t start = 0;
	size_t size = 0;

	if (ps4_available_direct(0, (off_t)ps4_direct_memory_size(), CHUNK, &start, &size) != 0)
		return 0;
	return size;
}

/* ---------- direct memory */

#define NO_PHYSICAL 0xffffffffu

static uint32_t physical_take(void)
{
	if (free_physical_count)
		return free_physical[--free_physical_count];
	if (block_used == block_size)
	{
		off_t physical = 0;
		uint64_t size = BLOCK;

		while (ps4_allocate_direct(0, (off_t)ps4_direct_memory_size(), size, CHUNK, PS4_WB_ONION, &physical) != 0)
		{
			size /= 2;
			if (size < CHUNK)
				return NO_PHYSICAL;
		}
		block_at = (uint64_t)physical;
		block_size = size;
		block_used = 0;
	}
	block_used += CHUNK;
	return (uint32_t)((block_at + block_used - CHUNK) / CHUNK);
}

static void physical_give(uint32_t physical)
{
	if (free_physical_count < MAXIMUM_FREE_CHUNKS)
		free_physical[free_physical_count++] = physical;
}

static void reserve_back(uint64_t address, uint64_t size)
{
	void *at = (void *)(uintptr_t)address;

	ps4_reserve_range(&at, size, PS4_MAP_FIXED, 0);
}

/* backs chunk index with zeroed direct memory (under memory_lock) */
static int chunk_map(uint64_t index, int protection)
{
	uint64_t address = index * CHUNK;
	uint32_t physical = physical_take();
	void *at = (void *)(uintptr_t)address;

	if (physical == NO_PHYSICAL)
		return -1;
	/* (mapping over our own reservation fails) */
	ps4_munmap(at, CHUNK);
	if (ps4_map_direct(&at, CHUNK, PROT_RW, PS4_MAP_FIXED, (off_t)physical * (off_t)CHUNK, CHUNK) != 0 ||
		at != (void *)(uintptr_t)address)
	{
		reserve_back(address, CHUNK);
		physical_give(physical);
		return -1;
	}
	/* direct memory comes with whatever was there before */
	memset(at, 0, CHUNK);
	if (protection != PROT_RW)
		ps4_mprotect(at, CHUNK, protection);
	chunk_physical[index] = physical + 1;
	chunk_state[index] = _chunk_used;
	mapped_bytes += CHUNK;
	return 0;
}

static void chunk_unmap(uint64_t index)
{
	uint64_t address = index * CHUNK;

	if (chunk_physical[index])
	{
		ps4_munmap((void *)(uintptr_t)address, CHUNK);
		reserve_back(address, CHUNK);
		physical_give(chunk_physical[index] - 1);
		chunk_physical[index] = 0;
		mapped_bytes -= CHUNK;
	}
	chunk_state[index] = _chunk_free;
}

/* ---------- the fixed ranges and the pools */

int host_memory_initialize(void)
{
	off_t physical = 0;
	void *at;
	unsigned index;
	int result;

	/* the Xbox window, whole */
	at = (void *)(uintptr_t)HALO_GUEST_WINDOW_BASE;
	result = ps4_allocate_direct(0, (off_t)ps4_direct_memory_size(), HALO_GUEST_WINDOW_SIZE, 2 << 20, PS4_WB_ONION,
		&physical);
	if (result != 0)
	{
		host_logf(HOST_LOG_ERROR, "no direct memory for the Xbox window (%#x)", (unsigned)result);
		return -1;
	}
	result = ps4_map_direct(&at, HALO_GUEST_WINDOW_SIZE, PROT_RW, PS4_MAP_FIXED, physical, 2 << 20);
	if (result != 0 || at != (void *)(uintptr_t)HALO_GUEST_WINDOW_BASE)
	{
		host_logf(HOST_LOG_ERROR, "cannot map the Xbox window at %08x (%#x, got %p)", HALO_GUEST_WINDOW_BASE,
			(unsigned)result, at);
		return -1;
	}
	memset(at, 0, HALO_GUEST_WINDOW_SIZE);
	window_base = HALO_GUEST_WINDOW_BASE;
	window_end = window_base + HALO_GUEST_WINDOW_SIZE;

	/* the image's range, address space only until the image loads */
	at = (void *)(uintptr_t)HALO_GUEST_IMAGE_BASE;
	result = ps4_reserve_range(&at, PS4_IMAGE_RESERVE, PS4_MAP_FIXED, 0);
	if (result != 0 || at != (void *)(uintptr_t)HALO_GUEST_IMAGE_BASE)
	{
		host_logf(HOST_LOG_ERROR, "cannot reserve the guest image range at %08x (%#x)", HALO_GUEST_IMAGE_BASE,
			(unsigned)result);
		return -1;
	}

	/* the pools */
	for (index = 0; index < POOL_RANGE_COUNT; index++)
	{
		uint64_t base = pool_ranges[index].base, end = pool_ranges[index].end, chunk;

		at = (void *)(uintptr_t)base;
		result = ps4_reserve_range(&at, end - base, PS4_MAP_FIXED, 0);
		if (result != 0 || at != (void *)(uintptr_t)base)
		{
			host_logf(HOST_LOG_WARN, "guest pool %08llx-%08llx not reserved (%#x, got %p)",
				(unsigned long long)base, (unsigned long long)end, (unsigned)result, at);
			continue;
		}
		pool_reserved[index] = 1;
		for (chunk = base / CHUNK; chunk < end / CHUNK; chunk++)
			chunk_state[chunk] = _chunk_free;
		host_logf(HOST_LOG_INFO, "guest pool %08llx-%08llx (%llu MB)", (unsigned long long)base,
			(unsigned long long)end, (unsigned long long)((end - base) >> 20));
	}
	host_logf(HOST_LOG_INFO, "direct memory: %llu MB total, %llu MB free",
		(unsigned long long)(ps4_direct_memory_size() >> 20), (unsigned long long)(host_direct_memory_free() >> 20));
	host_logf(HOST_LOG_INFO, "Xbox window %08x-%08x, image range %08x-%08x; direct memory free %llu MB",
		HALO_GUEST_WINDOW_BASE, HALO_GUEST_WINDOW_BASE + HALO_GUEST_WINDOW_SIZE, HALO_GUEST_IMAGE_BASE,
		HALO_GUEST_IMAGE_BASE + PS4_IMAGE_RESERVE, (unsigned long long)(host_direct_memory_free() >> 20));
	return 0;
}

/* the code (and the read-only data after it) in executable flexible memory,
the writable data and bss in direct memory chunks */
int host_memory_map_image(uint32_t base, uint32_t code_size, uint32_t size)
{
	uint64_t code_length = round_up(code_size, CHUNK), length = round_up(size, CHUNK), chunk;
	void *at = (void *)(uintptr_t)base;
	int result;

	if (base != HALO_GUEST_IMAGE_BASE || length > PS4_IMAGE_RESERVE || code_length > length)
	{
		host_logf(HOST_LOG_ERROR, "the guest image (%08x, %u bytes) does not fit its range", base, size);
		return -1;
	}
	ps4_munmap(at, code_length);
	result = ps4_map_system_flexible(&at, code_length, PROT_RWX, PS4_MAP_FIXED, "opence guest code");
	if (result != 0 || at != (void *)(uintptr_t)base)
	{
		host_logf(HOST_LOG_WARN, "guest image: no executable system flexible memory (%#x), trying flexible memory",
			(unsigned)result);
		at = (void *)(uintptr_t)base;
		result = ps4_map_flexible(&at, code_length, PROT_RWX, PS4_MAP_FIXED, "opence guest code");
	}
	if (result != 0 || at != (void *)(uintptr_t)base)
	{
		host_logf(HOST_LOG_ERROR, "cannot map the guest code at %08x (%#x, got %p)", base, (unsigned)result, at);
		reserve_back(base, code_length);
		return -1;
	}
	memset(at, 0, code_length);
	pthread_mutex_lock(&memory_lock);
	for (chunk = (base + code_length) / CHUNK; chunk < (base + length) / CHUNK; chunk++)
	{
		chunk_state[chunk] = _chunk_free;
		if (chunk_map(chunk, PROT_RW) != 0)
		{
			pthread_mutex_unlock(&memory_lock);
			host_logf(HOST_LOG_ERROR, "no direct memory for the guest image's data");
			return -1;
		}
	}
	pthread_mutex_unlock(&memory_lock);
	image_base = base;
	image_end = base + length;
	host_logf(HOST_LOG_INFO, "guest image: %llu KB of code at %08x, %llu KB of data", (unsigned long long)(code_length >> 10),
		base, (unsigned long long)((length - code_length) >> 10));
	return 0;
}

void host_memory_report_low_mappings(void)
{
	unsigned index;

	host_logf(HOST_LOG_INFO, "below 4 GB: window %08llx-%08llx, image %08llx-%08llx, %llu MB of pool chunks mapped",
		(unsigned long long)window_base, (unsigned long long)window_end, (unsigned long long)image_base,
		(unsigned long long)image_end, (unsigned long long)(mapped_bytes >> 20));
	for (index = 0; index < POOL_RANGE_COUNT; index++)
		host_logf(HOST_LOG_INFO, "  pool %08llx-%08llx %s", (unsigned long long)pool_ranges[index].base,
			(unsigned long long)pool_ranges[index].end, pool_reserved[index] ? "reserved" : "unavailable");
}

/* ---------- pools */

/* the first run of count free chunks, in pool order; 0 if none */
static uint64_t chunks_find(uint64_t count)
{
	unsigned range;

	for (range = 0; range < POOL_RANGE_COUNT; range++)
	{
		uint64_t first = pool_ranges[range].base / CHUNK, end = pool_ranges[range].end / CHUNK, chunk, run = 0;

		if (!pool_reserved[range])
			continue;
		for (chunk = first; chunk < end; chunk++)
		{
			if (chunk_state[chunk] != _chunk_free)
			{
				run = 0;
				continue;
			}
			if (++run == count)
				return chunk + 1 - count;
		}
	}
	return 0;
}

static int chunks_map(uint64_t first, uint64_t count, int protection)
{
	uint64_t chunk;

	for (chunk = first; chunk < first + count; chunk++)
	{
		if (chunk_map(chunk, protection) != 0)
		{
			while (chunk > first)
				chunk_unmap(--chunk);
			return -1;
		}
	}
	return 0;
}

void *host_low_map(size_t size, int protection)
{
	uint64_t count = round_up(size, CHUNK) / CHUNK, first;
	void *result = NULL;

	if (!count)
		return NULL;
	/* (PROT_NONE reservations are backed too: the PS4 cannot fault pages in
	later, and the guest makes them accessible with mprotect) */
	if (protection == PROT_NONE)
		protection = PROT_RW;
	pthread_mutex_lock(&memory_lock);
	first = chunks_find(count);
	if (first && chunks_map(first, count, protection) == 0)
		result = (void *)(uintptr_t)(first * CHUNK);
	pthread_mutex_unlock(&memory_lock);
	if (!result)
		host_logf(HOST_LOG_ERROR, "guest memory: %llu KB could not be mapped (%llu MB mapped, %llu MB direct free)",
			(unsigned long long)(count * CHUNK >> 10), (unsigned long long)(mapped_bytes >> 20),
			(unsigned long long)(host_direct_memory_free() >> 20));
	return result;
}

void host_low_unmap(void *address, size_t size)
{
	uint64_t first = (uint64_t)(uintptr_t)address / CHUNK;
	uint64_t end = round_up((uint64_t)(uintptr_t)address + size, CHUNK) / CHUNK, chunk;

	if (end > CHUNK_COUNT)
		return;
	pthread_mutex_lock(&memory_lock);
	for (chunk = first; chunk < end; chunk++)
	{
		if (chunk_state[chunk] == _chunk_used)
			chunk_unmap(chunk);
	}
	pthread_mutex_unlock(&memory_lock);
}

int host_low_owns(uintptr_t address, size_t size)
{
	uint64_t chunk, end;

	if (in_range(address, size, window_base, window_end) || in_range(address, size, image_base, image_end))
		return 1;
	if ((uint64_t)address + size > LOW_LIMIT || !size)
		return 0;
	end = round_up((uint64_t)address + size, CHUNK) / CHUNK;
	for (chunk = address / CHUNK; chunk < end; chunk++)
	{
		if (chunk_state[chunk] != _chunk_used)
			return 0;
	}
	return 1;
}

/* ---------- the guest's memory system calls */

/* makes [address, address + length) of the pools fresh zeroed memory, mapped
where it was not; -errno on failure */
static long pool_replace(uint64_t address, uint64_t length, int protection, int replace)
{
	uint64_t first = address / CHUNK, end = round_up(address + length, CHUNK) / CHUNK, chunk;
	long result = 0;

	if (protection == PROT_NONE)
		protection = PROT_RW;
	pthread_mutex_lock(&memory_lock);
	for (chunk = first; chunk < end; chunk++)
	{
		if (chunk_state[chunk] == _chunk_none || (chunk_state[chunk] == _chunk_used && !replace))
		{
			result = -GUEST_EINVAL;
			break;
		}
	}
	for (chunk = first; chunk < end && !result; chunk++)
	{
		if (chunk_state[chunk] == _chunk_free && chunk_map(chunk, protection) != 0)
			result = -GUEST_ENOMEM;
	}
	pthread_mutex_unlock(&memory_lock);
	if (!result)
	{
		ps4_mprotect((void *)(uintptr_t)(address & ~(HOST_PAGE - 1)), round_up(address + length, HOST_PAGE) -
			(address & ~(HOST_PAGE - 1)), PROT_RW);
		memset((void *)(uintptr_t)address, 0, length);
		if (protection != PROT_RW)
			ps4_mprotect((void *)(uintptr_t)address, length, protection);
	}
	return result;
}

static void window_written(uint64_t address, uint64_t size);

long host_guest_mmap(uint64_t address, uint64_t size, int protection, int flags, int fd, int64_t offset)
{
	uint64_t length = round_up(size, HOST_PAGE);
	long result;

	if (!length)
		return -GUEST_EINVAL;
	protection &= PROT_RWX;
	if (flags & (GUEST_MAP_FIXED | GUEST_MAP_FIXED_NOREPLACE))
	{
		if (address + length > LOW_LIMIT)
			return -GUEST_ENOMEM;
		/* (the range is the guest's, 4 KB at a time: a block may end exactly at the
		window's end without leaving it, though rounding its length to a 16 KB host
		page would cross into the image) */
		if (in_range(address, size, window_base, window_end))
		{
			/* the window stays mapped and writable (16 KB host pages hold four
			of the guest's): a fresh block is zeroed, a freed one left as it is */
			window_written(address, size);
			if (protection != PROT_NONE)
				memset((void *)(uintptr_t)address, 0, size);
			result = (long)address;
		}
		else if (in_range(address, length, image_base, image_end))
		{
			return -GUEST_EINVAL;
		}
		else
		{
			result = pool_replace(address, length, protection, !(flags & GUEST_MAP_FIXED_NOREPLACE));
			if (result == 0)
				result = (long)address;
		}
	}
	else
	{
		void *mapped = host_low_map(length, protection);

		if (!mapped)
			return -GUEST_ENOMEM;
		result = (long)(uintptr_t)mapped;
	}
	/* a file mapping: a private copy of the file's bytes */
	if (result > 0 && !(flags & GUEST_MAP_ANONYMOUS) && fd >= 0)
	{
		uint64_t done = 0;

		ps4_mprotect((void *)(uintptr_t)(result & ~(HOST_PAGE - 1)), round_up((uint64_t)result + length, HOST_PAGE) -
			((uint64_t)result & ~(HOST_PAGE - 1)), PROT_RW);
		while (done < size)
		{
			ssize_t got = pread(fd, (char *)(uintptr_t)result + done, size - done, offset + (off_t)done);

			if (got <= 0)
				break;
			done += (uint64_t)got;
		}
		if (protection != PROT_RW && protection != PROT_NONE)
			ps4_mprotect((void *)(uintptr_t)result, length, protection);
	}
	return result;
}

long host_guest_munmap(uint64_t address, uint64_t size)
{
	uint64_t length = round_up(size, HOST_PAGE);

	if (address + length > LOW_LIMIT)
		return -GUEST_EINVAL;
	if (in_range(address, length, window_base, window_end))
	{
		window_written(address, size);
		return 0;
	}
	if (in_range(address, length, image_base, image_end))
		return -GUEST_EINVAL;
	host_low_unmap((void *)(uintptr_t)address, length);
	return 0;
}

long host_guest_mprotect(uint64_t address, uint64_t size, int protection)
{
	uint64_t start = address & ~(HOST_PAGE - 1), end = round_up(address + size, HOST_PAGE);

	if (end > LOW_LIMIT)
		return -GUEST_EINVAL;
	/* the window's protection belongs to the write tracking: the guest's
	4 KB pages share the PS4's 16 KB ones */
	if (in_range(address, size, window_base, window_end))
		return 0;
	if (!host_low_owns(start, end - start))
		return -GUEST_ENOMEM;
	if (protection == PROT_NONE && (address & (HOST_PAGE - 1) || size & (HOST_PAGE - 1)))
		return 0;
	return ps4_mprotect((void *)(uintptr_t)start, end - start, protection & PROT_RWX) ? -GUEST_EINVAL : 0;
}

/* ---------- write tracking (port/linux/src/memory_watch.c) */

#define WATCH_PAGE HOST_PAGE
#define WATCH_PAGE_COUNT (HALO_GUEST_WINDOW_SIZE / WATCH_PAGE)

/* (each page: 0 not watched, 1 watched and read-only, 2 made writable by a
watched write; as Android's host_memory.c) */
static uint8_t page_protected[WATCH_PAGE_COUNT];
static uint32_t page_generation[WATCH_PAGE_COUNT];
static volatile uint32_t current_generation = 1;
static int watch_active;
static int watch_hashing;
static uint8_t page_hash_watched[HALO_GUEST_WINDOW_SIZE / WATCH_HASH_PAGE_SIZE];
static uint64_t page_hash[HALO_GUEST_WINDOW_SIZE / WATCH_HASH_PAGE_SIZE];
static uint32_t page_hashed_frame[HALO_GUEST_WINDOW_SIZE / WATCH_HASH_PAGE_SIZE];
static uint32_t page_hash_generation[HALO_GUEST_WINDOW_SIZE / WATCH_HASH_PAGE_SIZE];
static struct watch_hash page_hashes =
{
	.base = (const uint8_t *)(uintptr_t)HALO_GUEST_WINDOW_BASE,
	.page_count = HALO_GUEST_WINDOW_SIZE / WATCH_HASH_PAGE_SIZE,
	.watched = page_hash_watched,
	.hash = page_hash,
	.hashed_frame = page_hashed_frame,
	.generation = page_hash_generation,
	.current_generation = &current_generation,
	.frame = 1,
};

static int in_window(uint64_t address)
{
	return address >= HALO_GUEST_WINDOW_BASE && address - HALO_GUEST_WINDOW_BASE < HALO_GUEST_WINDOW_SIZE;
}

static uint64_t watch_page(uint64_t address)
{
	return (address - HALO_GUEST_WINDOW_BASE) / WATCH_PAGE;
}

static void mark_written(uint64_t page)
{
	page_generation[page] = __sync_add_and_fetch(&current_generation, 1);
	page_protected[page] = 2;
	ps4_mprotect((void *)(uintptr_t)(HALO_GUEST_WINDOW_BASE + page * WATCH_PAGE), WATCH_PAGE, PROT_RW);
}

/* [first, last] of the watch pages of a range clipped to the window; 0 if
none */
static int watch_pages(uint64_t address, uint64_t size, uint64_t *first, uint64_t *last)
{
	uint64_t start = address, end = address + size;

	if (!size || end <= HALO_GUEST_WINDOW_BASE || start >= (uint64_t)HALO_GUEST_WINDOW_BASE + HALO_GUEST_WINDOW_SIZE)
		return 0;
	if (start < HALO_GUEST_WINDOW_BASE)
		start = HALO_GUEST_WINDOW_BASE;
	if (end > (uint64_t)HALO_GUEST_WINDOW_BASE + HALO_GUEST_WINDOW_SIZE)
		end = (uint64_t)HALO_GUEST_WINDOW_BASE + HALO_GUEST_WINDOW_SIZE;
	*first = watch_page(start);
	*last = watch_page(end - 1);
	return 1;
}

/* a remapped or freed block of the window: treat its pages as written and
unwatched */
static void window_written(uint64_t address, uint64_t size)
{
	uint64_t first, last, page;

	if (!watch_pages(address, size, &first, &last))
		return;
	if (watch_hashing)
	{
		watch_hash_forget(&page_hashes, (uint32_t)((address - HALO_GUEST_WINDOW_BASE) / WATCH_HASH_PAGE_SIZE),
			(uint32_t)((address + size - 1 - HALO_GUEST_WINDOW_BASE) / WATCH_HASH_PAGE_SIZE));
		return;
	}
	for (page = first; page <= last; page++)
	{
		if (page_protected[page] == 1)
			ps4_mprotect((void *)(uintptr_t)(HALO_GUEST_WINDOW_BASE + page * WATCH_PAGE), WATCH_PAGE, PROT_RW);
		page_protected[page] = 0;
		page_generation[page] = __sync_add_and_fetch(&current_generation, 1);
	}
}

void host_memory_prepare_write(uint64_t address, uint64_t size)
{
	uint64_t first, last, page;

	if (!watch_active || watch_hashing || !watch_pages(address, size, &first, &last))
		return;
	for (page = first; page <= last; page++)
	{
		if (page_protected[page] == 1)
			mark_written(page);
	}
}

static struct sigaction previous_segv, previous_bus;

static void chain(struct sigaction *previous, int signal_number, siginfo_t *information, void *context)
{
	sigaction(signal_number, previous, NULL);
	if (previous->sa_flags & SA_SIGINFO)
	{
		if (previous->sa_sigaction)
			previous->sa_sigaction(signal_number, information, context);
	}
	else if (previous->sa_handler != SIG_DFL && previous->sa_handler != SIG_IGN)
	{
		previous->sa_handler(signal_number);
	}
	/* returning re-executes the faulting instruction under the previous
	(or default) handler */
}

void host_debug_report_fault(int signal_number, siginfo_t *information, void *context);

/* a write to a watched page; nonzero if it was one */
static int watch_fault(uint64_t address)
{
	if (watch_active && !watch_hashing && in_window(address))
	{
		uint64_t page = watch_page(address);

		if (page_protected[page] == 1)
		{
			mark_written(page);
			return 1;
		}
		/* made writable by another thread meanwhile: the write is made again */
		if (page_protected[page] == 2)
			return 1;
	}
	return 0;
}

static void segv_handler(int signal_number, siginfo_t *information, void *context)
{
	if (watch_fault((uint64_t)(uintptr_t)information->si_addr))
		return;
	host_debug_report_fault(signal_number, information, context);
	chain(&previous_segv, signal_number, information, context);
}

static void bus_handler(int signal_number, siginfo_t *information, void *context)
{
	/* (the PS4 reports some protection faults as SIGBUS) */
	if (watch_fault((uint64_t)(uintptr_t)information->si_addr))
		return;
	host_debug_report_fault(signal_number, information, context);
	chain(&previous_bus, signal_number, information, context);
}

void host_install_signal_handlers(void)
{
	struct sigaction action;

	memset(&action, 0, sizeof(action));
	action.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK;
	sigemptyset(&action.sa_mask);
	action.sa_sigaction = segv_handler;
	sigaction(SIGSEGV, &action, &previous_segv);
	action.sa_sigaction = bus_handler;
	sigaction(SIGBUS, &action, &previous_bus);
}

void host_memory_watch_initialize(void)
{
	watch_active = 1;
}

void host_memory_watch_use_hashes(void)
{
	watch_hashing = 1;
}

void host_memory_watch_protect(uint32_t address, uint32_t size)
{
	uint64_t first, last, page;

	if (!watch_active || !watch_pages(address, size, &first, &last))
		return;
	if (watch_hashing)
	{
		watch_hash_protect(&page_hashes, (uint32_t)(((uint64_t)address - HALO_GUEST_WINDOW_BASE) / WATCH_HASH_PAGE_SIZE),
			(uint32_t)(((uint64_t)address + size - 1 - HALO_GUEST_WINDOW_BASE) / WATCH_HASH_PAGE_SIZE));
		return;
	}
	for (page = first; page <= last; page++)
	{
		if (page_protected[page] != 1)
		{
			page_protected[page] = 1;
			ps4_mprotect((void *)(uintptr_t)(HALO_GUEST_WINDOW_BASE + page * WATCH_PAGE), WATCH_PAGE, PROT_READ);
		}
	}
}

uint32_t host_memory_watch_serial(void)
{
	return current_generation;
}

uint32_t host_memory_watch_generation(uint32_t address, uint32_t size)
{
	uint64_t first, last, page;
	uint32_t newest = 0;

	if (!watch_pages(address, size, &first, &last))
		return 0;
	if (watch_hashing)
		return watch_hash_generation(&page_hashes,
			(uint32_t)(((uint64_t)address - HALO_GUEST_WINDOW_BASE) / WATCH_HASH_PAGE_SIZE),
			(uint32_t)(((uint64_t)address + size - 1 - HALO_GUEST_WINDOW_BASE) / WATCH_HASH_PAGE_SIZE));
	for (page = first; page <= last; page++)
	{
		if (page_generation[page] > newest)
			newest = page_generation[page];
	}
	return newest;
}

void host_memory_watch_prepare_write(uint32_t address, uint32_t size)
{
	host_memory_prepare_write(address, size);
}

void host_memory_watch_forget(uint32_t address, uint32_t size)
{
	window_written(address, size);
}

void host_memory_watch_begin_frame(void)
{
	if (watch_hashing)
		watch_hash_begin_frame(&page_hashes);
}
