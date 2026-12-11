/*
HOST_LOADER.C

Loads the guest image: a statically linked x32 ELF executable (ELFCLASS32,
x86-64 code, built by tools/ps4_build.py) whose segments are copied to the
addresses it was linked at, below 4 GB, in memory the PS4 lets an app run
code from (host_memory_map_image). The image starts with a struct
halo_guest_header naming its import table, which is filled with the host
functions of the same names. (Android's host_loader.c, for this ELF class.)
*/

#include "host.h"

#include <string.h>

/* (spelled out: the PS4's headers have no 32-bit ELF types) */
struct elf32_header
{
	unsigned char ident[16];
	uint16_t type;
	uint16_t machine;
	uint32_t version;
	uint32_t entry;
	uint32_t program_header_offset;
	uint32_t section_header_offset;
	uint32_t flags;
	uint16_t header_size;
	uint16_t program_header_size;
	uint16_t program_header_count;
	uint16_t section_header_size;
	uint16_t section_header_count;
	uint16_t section_names_index;
};

struct elf32_program_header
{
	uint32_t type;
	uint32_t offset;
	uint32_t virtual_address;
	uint32_t physical_address;
	uint32_t file_size;
	uint32_t memory_size;
	uint32_t flags;
	uint32_t alignment;
};

#define ELF_CLASS_32 1
#define ELF_TYPE_EXECUTABLE 2
#define ELF_MACHINE_X86_64 62
#define ELF_SEGMENT_LOAD 1
#define ELF_SEGMENT_EXECUTABLE 1
#define ELF_SEGMENT_WRITABLE 2

struct host_guest_image host_image;

static void missing_import(void)
{
	host_fatal("the guest called a host function that is not available");
}

int host_load_image(const void *file, size_t size)
{
	const struct elf32_header *elf = file;
	const struct elf32_program_header *segments;
	uint64_t low = ~0ULL, high = 0;
	uint64_t code_end = 0;
	const struct halo_guest_header *header;
	uint64_t *table;
	const char *name;
	uint32_t count, index;
	int missing = 0;

	if (size < sizeof(*elf) || memcmp(elf->ident, "\177ELF", 4) || elf->ident[4] != ELF_CLASS_32 ||
		elf->machine != ELF_MACHINE_X86_64 || elf->type != ELF_TYPE_EXECUTABLE ||
		(uint64_t)elf->program_header_offset + (uint64_t)elf->program_header_count * sizeof(*segments) > size)
	{
		host_logf(HOST_LOG_ERROR, "the guest image is not an x32 executable");
		return -1;
	}
	segments = (const struct elf32_program_header *)((const char *)file + elf->program_header_offset);
	for (index = 0; index < elf->program_header_count; index++)
	{
		if (segments[index].type != ELF_SEGMENT_LOAD)
			continue;
		if (segments[index].virtual_address < low)
			low = segments[index].virtual_address;
		if ((uint64_t)segments[index].virtual_address + segments[index].memory_size > high)
			high = (uint64_t)segments[index].virtual_address + segments[index].memory_size;
		/* the code and read-only data come first (port/ps4/guest/guest.ld),
		then the writable data at a 64 KB boundary */
		if (segments[index].flags & ELF_SEGMENT_EXECUTABLE || !(segments[index].flags & ELF_SEGMENT_WRITABLE) ||
			segments[index].virtual_address == HALO_GUEST_IMAGE_BASE)
		{
			uint64_t end = (uint64_t)segments[index].virtual_address + segments[index].memory_size;

			if (end > code_end)
				code_end = end;
		}
	}
	low &= ~0xfffULL;
	high = (high + 0xfff) & ~0xfffULL;
	if (low != HALO_GUEST_IMAGE_BASE || high > 0x100000000ULL)
	{
		host_logf(HOST_LOG_ERROR, "the guest image spans %llx-%llx", (unsigned long long)low, (unsigned long long)high);
		return -1;
	}
	if (host_memory_map_image((uint32_t)low, (uint32_t)(code_end - low), (uint32_t)(high - low)) != 0)
		return -1;
	for (index = 0; index < elf->program_header_count; index++)
	{
		const struct elf32_program_header *segment = &segments[index];

		if (segment->type != ELF_SEGMENT_LOAD)
			continue;
		if ((uint64_t)segment->offset + segment->file_size > size)
			return -1;
		memcpy((void *)(uintptr_t)segment->virtual_address, (const char *)file + segment->offset, segment->file_size);
	}

	header = (const struct halo_guest_header *)(uintptr_t)low;
	if (header->magic != HALO_GUEST_MAGIC || header->abi_version != HALO_GUEST_ABI_VERSION)
	{
		host_logf(HOST_LOG_ERROR, "the guest image header does not match this host");
		return -1;
	}
	host_image.header = header;
	host_image.base = (uint32_t)low;
	host_image.end = (uint32_t)high;

	table = (uint64_t *)(uintptr_t)header->import_table;
	name = (const char *)(uintptr_t)header->import_names;
	count = *(const uint32_t *)(uintptr_t)header->import_count;
	for (index = 0; index < count; index++)
	{
		void *function = host_resolve_import(name);

		if (!function && !strncmp(name, "hostgl_", 7))
			function = host_gl_resolve(name + 7);
		if (!function)
		{
			host_logf(HOST_LOG_WARN, "guest import %s is not available", name);
			function = (void *)missing_import;
			missing++;
		}
		table[index] = (uint64_t)(uintptr_t)function;
		name += strlen(name) + 1;
	}
	host_logf(HOST_LOG_INFO, "guest image %08llx-%08llx, %u imports (%d unavailable)",
		(unsigned long long)low, (unsigned long long)high, count, missing);
	return 0;
}
