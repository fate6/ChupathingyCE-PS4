/*
HOST_THREAD.C

Threads that run guest code (Android's host_thread.c, for the PS4).

Guest (x32) code keeps stack addresses in 32-bit registers, so every thread
that runs it needs its stack in guest memory: every such thread is created
here, with its stack given to pthread_create. On the PS4 that also spares the
threads the 8 MB stacks the system would take from flexible memory (the SMW
port's v00.01 ran out of it). The guest's thread pointer (its musl struct
pthread) is kept per thread in host TLS. Thread stacks are freed by a reaper
thread once the thread has fully exited.
*/

#include "host.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int32_t ps4_pthread_rename(void *thread, const char *name) __asm__("scePthreadRename");
void *ps4_pthread_self(void) __asm__("scePthreadSelf");

/* libkernel's scePthreadAttr* imports resolve to JIT thunks in the
0x80000000 window. The guest reuses that window, so the thunk for
scePthreadAttrSetstack gets overwritten while a map is loading. libkernel's
wrappers are pure userspace code: scePthreadAttrInit allocates 64 bytes and
copies a fixed template, and Setstack writes the stack address/size at
offsets 0x18/0x20. Reproduce that here so no low-window thunk is needed. */
static const unsigned char ps4_attr_template[64] =
{
	0x01, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00,
	0xbc, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static int ps4_pthread_attr_init(pthread_attr_t *attr)
{
	void *object;

	if (!attr)
		return 22;
	object = malloc(sizeof(ps4_attr_template));
	if (!object)
		return 12;
	memcpy(object, ps4_attr_template, sizeof(ps4_attr_template));
	memset(attr, 0, sizeof(*attr));
	*(void **)attr = object;
	return 0;
}

static int ps4_pthread_attr_setstack(pthread_attr_t *attr, void *stack, size_t size)
{
	unsigned char *object;

	if (!attr || !stack || size < 0x4000)
		return 22;
	object = *(unsigned char **)attr;
	if (!object)
		return 22;
	*(void **)(object + 0x18) = stack;
	*(size_t *)(object + 0x20) = size;
	return 0;
}

static int ps4_pthread_attr_destroy(pthread_attr_t *attr)
{
	void *object;

	if (!attr)
		return 22;
	object = *(void **)attr;
	if (!object)
		return 22;
	free(object);
	*(void **)attr = NULL;
	return 0;
}

#define GUARD_SIZE 0x4000
#define MINIMUM_STACK_SIZE (4 * 1024 * 1024)

static __thread uint32_t guest_tp;
static __thread int thread_id;
static int next_thread_id = 1;

uint32_t host_get_tp(void)
{
	return guest_tp;
}

void host_set_tp(uint32_t thread)
{
	guest_tp = thread;
}

int host_thread_id(void)
{
	if (!thread_id)
		thread_id = __sync_fetch_and_add(&next_thread_id, 1);
	return thread_id;
}

/* ---------- stacks */

static void *stack_allocate(size_t size, void **mapping, size_t *mapping_size)
{
	size_t total = size + GUARD_SIZE;
	void *base = host_low_map(total, PROT_READ | PROT_WRITE);

	if (!base)
		return NULL;
	/* guard page at the bottom (a PS4 page: 16 KB) */
	mprotect(base, GUARD_SIZE, PROT_NONE);
	*mapping = base;
	*mapping_size = total;
	return (char *)base + GUARD_SIZE;
}

static int on_guest_stack(void)
{
	uint64_t sp = (uint64_t)(uintptr_t)__builtin_frame_address(0);

	return sp < 0x100000000ULL;
}

/* ---------- calling into the guest */

typedef uint32_t (*guest_function)(uint32_t, uint32_t, uint32_t, uint32_t);

uint32_t host_call_guest(uint32_t function, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
	if (!on_guest_stack())
		host_fatal("guest code called on a thread without a guest stack");
	if (!guest_tp)
		((guest_function)(uintptr_t)host_image.header->thread_attach)(0, 0, 0, 0);
	return ((guest_function)(uintptr_t)function)(a, b, c, d);
}

void host_run_guest_main(uint32_t boot)
{
	((void (*)(uint32_t))(uintptr_t)host_image.header->start)(boot);
	host_fatal("the guest returned from __guest_start");
}

/* ---------- guest threads */

struct thread_start
{
	void *(*function)(void *);
	void *argument;
	void *mapping;
	size_t mapping_size;
	char name[32];
};

struct finished_thread
{
	struct finished_thread *next;
	pthread_t thread;
	void *mapping;
	size_t mapping_size;
};

static pthread_mutex_t reaper_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t reaper_condition = PTHREAD_COND_INITIALIZER;
static struct finished_thread *finished_threads;
static int reaper_started;

static void *reaper(void *unused)
{
	(void)unused;
	for (;;)
	{
		struct finished_thread *finished;

		pthread_mutex_lock(&reaper_lock);
		while (!finished_threads)
			pthread_cond_wait(&reaper_condition, &reaper_lock);
		finished = finished_threads;
		finished_threads = finished->next;
		pthread_mutex_unlock(&reaper_lock);
		pthread_join(finished->thread, NULL);
		host_low_unmap(finished->mapping, finished->mapping_size);
		free(finished);
	}
	return NULL;
}

static void *thread_main(void *context)
{
	struct thread_start start = *(struct thread_start *)context;
	struct finished_thread *finished;

	free(context);
	if (start.name[0])
		ps4_pthread_rename(ps4_pthread_self(), start.name);
	host_debug_thread_started(start.name);
	start.function(start.argument);
	/* (a thread the guest made has let its struct pthread go by now; one
	of the host's that ran guest code, the audio thread, has it still) */
	if (guest_tp)
		((guest_function)(uintptr_t)host_image.header->thread_detach)(0, 0, 0, 0);
	host_debug_thread_exited();
	guest_tp = 0;

	finished = calloc(1, sizeof(*finished));
	finished->thread = pthread_self();
	finished->mapping = start.mapping;
	finished->mapping_size = start.mapping_size;
	pthread_mutex_lock(&reaper_lock);
	finished->next = finished_threads;
	finished_threads = finished;
	pthread_cond_signal(&reaper_condition);
	pthread_mutex_unlock(&reaper_lock);
	return NULL;
}

int host_native_thread_create(void *(*function)(void *), void *argument, size_t stack_size, const char *name)
{
	struct thread_start *start = calloc(1, sizeof(*start));
	pthread_attr_t attributes;
	pthread_t thread;
	void *stack;
	int error;

	if (!start)
		return ENOMEM;
	pthread_mutex_lock(&reaper_lock);
	if (!reaper_started)
	{
		pthread_t reaper_thread;

		if (pthread_create(&reaper_thread, NULL, reaper, NULL) == 0)
			reaper_started = 1;
	}
	pthread_mutex_unlock(&reaper_lock);

	/* the PS4 runtime's pthread_create raises any smaller stack size to
	4 MB (port/ps4_runtime.cpp), which on a stack of ours would run the
	thread past its end */
	if (stack_size < MINIMUM_STACK_SIZE)
		stack_size = MINIMUM_STACK_SIZE;
	stack_size = (stack_size + 0xffff) & ~(size_t)0xffff;
	stack = stack_allocate(stack_size, &start->mapping, &start->mapping_size);
	if (!stack)
	{
		free(start);
		return EAGAIN;
	}
	start->function = function;
	start->argument = argument;
	snprintf(start->name, sizeof(start->name), "%s", name ? name : "");
	int attr_init_result = ps4_pthread_attr_init(&attributes);
	int attr_stack_result = ps4_pthread_attr_setstack(&attributes, stack, stack_size);
	if (attr_init_result || attr_stack_result)
		host_logf(HOST_LOG_ERROR, "thread attr setup for %s: init=%d setstack=%d",
			start->name, attr_init_result, attr_stack_result);
	error = pthread_create(&thread, &attributes, thread_main, start);
	ps4_pthread_attr_destroy(&attributes);
	if (error)
	{
		host_logf(HOST_LOG_ERROR, "cannot start thread %s (%d)", start->name, error);
		host_low_unmap(start->mapping, start->mapping_size);
		free(start);
	}
	return error;
}

static void *guest_thread_main(void *guest_thread)
{
	host_call_guest(host_image.header->thread_start, (uint32_t)(uintptr_t)guest_thread, 0, 0, 0);
	return NULL;
}

int host_thread_create(uint32_t guest_thread, uint32_t stack_size)
{
	return host_native_thread_create(guest_thread_main, (void *)(uintptr_t)guest_thread, stack_size, "guest");
}
