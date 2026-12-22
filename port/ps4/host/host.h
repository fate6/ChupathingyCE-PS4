/*
HOST.H

Internals of the PS4 port's host (the eboot). See port/ps4/README.md for the
design and port/android/include/halo_android_abi.h for the guest contract,
which the PS4's x32 guest shares with Android's.
*/

#ifndef __HALO_PS4_HOST_H
#define __HALO_PS4_HOST_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#include "halo_android_abi.h"

/* the Vulkan renderer's host backend (port/android/host/host_vk*.c), and the
settings the game sets in its own image (host_vk_ps4.c) */
#include "host_vk_api.h"

/* the package's version (set by the build) */
#ifndef OPENCE_PS4_VERSION
#define OPENCE_PS4_VERSION "00.00"
#endif

/* ---------- where the game keeps its files */

#define HOST_DATA_ROOT "/data/OpenCE"
#define HOST_SAVE_ROOT HOST_DATA_ROOT "/save"
/* the guest image and the files beside it in the package */
#define HOST_PACKAGE_ROOT "/app0"

/* ---------- logging (HOST_DATA_ROOT/host.log) */

void host_logf(int priority, const char *format, ...) __attribute__((format(printf, 2, 3)));
void host_logf_v(int priority, const char *format, va_list arguments) __attribute__((format(printf, 2, 0)));
#define HOST_LOG_INFO 4
#define HOST_LOG_WARN 5
#define HOST_LOG_ERROR 6
void host_log(int priority, const char *text);
/* guest services also used inside the host */
void host_exit(int code) __attribute__((noreturn));
void host_abort(const char *reason) __attribute__((noreturn));
int host_errno(void);

/* logs and terminates */
void host_fatal(const char *format, ...) __attribute__((format(printf, 1, 2), noreturn));

/* port/ps4_crashlog.cpp: a startup milestone in boot-trace.log */
void ps4_boot_trace(const char *stage);

/* host_piglet_probe.c: a gated probe of Sony's Piglet (OpenGL ES) - only run with
 * HOST_DATA_ROOT/piglet-probe present; it ends the app when done */
void host_piglet_probe(void);

/* ---------- guest memory (host_memory.c)

All memory the guest can address lies below 4 GB: the Xbox window and the
image at their fixed addresses, and pools for everything else (the guest's
malloc arenas, thread stacks, anonymous mappings). The PS4 has no demand-zero
anonymous memory to speak of (flexible memory is a few hundred MB): the
guest's memory is direct memory, mapped in 64 KB chunks when handed out. */

/* reserves the fixed ranges and the pools' address space; returns 0 on
success */
int host_memory_initialize(void);
/* maps the image's range [base, base + size): its first code_size bytes
(the code and the read-only data) readable, writable and executable, the rest
writable; returns 0 on success */
int host_memory_map_image(uint32_t base, uint32_t code_size, uint32_t size);
/* lists the mappings below 4 GB in the log */
void host_memory_report_low_mappings(void);
/* write tracking by page contents instead of page faults (host_watch_hash.h);
call before the guest starts */
void host_memory_watch_use_hashes(void);
/* page-granular allocations below 4 GB, zeroed; NULL on failure */
void *host_low_map(size_t size, int protection);
void host_low_unmap(void *address, size_t size);

/* ---------- the map cache files kept in memory (host_resident.c)

The game copies each map into a cache file under the save folder, then reads
it back to load the level; the copy's bytes are kept in memory as they are
written and the reads served from there. */
void host_resident_attach(int fd, const char *path, int flags);
void host_resident_write(int fd, const void *data, size_t size, off_t offset);
long host_resident_read(int fd, void *buffer, size_t size);
long host_resident_pread(int fd, void *buffer, size_t size, off_t offset);
void host_resident_close(int fd);
void host_resident_dup(int from, int to);
/* reads the newest cacheNNN.map under folder into memory on a thread */
void host_resident_preload_newest(const char *folder);
/* gives the kept files' memory back (host_exit) */
void host_resident_shutdown(void);
/* 1 if [address, address + size) was handed out by host_low_map or is one of
the fixed ranges */
int host_low_owns(uintptr_t address, size_t size);
/* the guest's mmap/munmap/mprotect (host_syscall.c), Linux flags and errors */
long host_guest_mmap(uint64_t address, uint64_t size, int protection, int flags, int fd, int64_t offset);
long host_guest_munmap(uint64_t address, uint64_t size);
long host_guest_mprotect(uint64_t address, uint64_t size, int protection);
/* makes watched pages in [address, address + size) writable before the
host (or a system call) writes there: the kernel's copies fail with EFAULT
on protected pages instead of faulting */
void host_memory_prepare_write(uint64_t address, uint64_t size);
/* the fault handlers (crash reports for everything else) */
void host_install_signal_handlers(void);
/* direct memory still free, in bytes */
uint64_t host_direct_memory_free(void);

/* waits for the large writes still being made (host_syscall.c) */
void host_syscall_flush(void);

/* ---------- the guest image (host_loader.c) */

struct host_guest_image
{
	const struct halo_guest_header *header;
	uint32_t base, end;
};

extern struct host_guest_image host_image;

/* maps the image from the ELF file in memory; returns 0 on success */
int host_load_image(const void *elf, size_t size);

/* ---------- entering guest code (host_thread.c) */

/* calls the guest function at address with up to four 32-bit arguments on
this thread, which must have been made by host_native_thread_create (giving
the thread a guest struct pthread first if it has none); returns the guest's
eax */
uint32_t host_call_guest(uint32_t function, uint32_t a, uint32_t b, uint32_t c, uint32_t d);
/* starts a thread running function(argument) with its stack in guest
memory, so that it can call guest code; the stack is freed after it exits.
Returns 0 or an errno value */
int host_native_thread_create(void *(*function)(void *), void *argument, size_t stack_size, const char *name);
/* runs the guest's __guest_start on the calling thread (one made by
host_native_thread_create); does not return */
void host_run_guest_main(uint32_t boot) __attribute__((noreturn));
/* this thread's small id, the guest's gettid() */
int host_thread_id(void);

/* ---------- the import table (generated: build/ps4/host/host_import_table.c) */

void *host_resolve_import(const char *name);

/* ---------- SDL and OpenGL (host_sdl.c, host_gl.c) */

void *host_gl_resolve(const char *name);
/* the console's screen: 1920x1080 on a base PS4, 3840x2160 on a PS4 Pro;
 * /data/OpenCE/env.txt can override with OPENCE_SCREEN_WIDTH / OPENCE_SCREEN_HEIGHT */
int host_screen_width(void);
int host_screen_height(void);
/* reads the pads once a frame (host_sdl.c), from the frame's swap */
void host_sdl_frame(void);
/* whether a button is held on any signed-in pad (host_ime.c: the game's input
 * stays neutral after the IME dialog until the pad is let go of) */
int host_sdl_pad_any_button(void);
/* the process is ending: the GL context, the window, the Vulkan device and
 * VideoOut closed (host_sdl.c) */
void host_sdl_shutdown(void);
/* the shaders compiled and programs linked since the last call (host_gl.c) */
void host_gl_frame_counts(unsigned *compiled, unsigned *linked);
/* whether GL calls run on Mesa's glthread (host_gl.c) */
int host_gl_threaded(void);

/* ---------- debugging (host_debug.c) */

void host_debug_thread_started(const char *name);
void host_debug_thread_exited(void);

#endif
