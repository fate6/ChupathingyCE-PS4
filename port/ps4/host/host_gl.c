/*
HOST_GL.C

OpenGL ES for the guest, on the PS4: Mesa's, Zink on RADV, linked into the
eboot (frontends/ps4 in the PS4 Mesa). The guest's generated entry points
(guest_gl.c) import hostgl_<function>, resolved here to Mesa's dispatch
functions (looked up by name: its public entry points miss some of OpenGL
ES's); the arguments already have host types by then. The helpers are Android's
(port/android/host/host_gl.c).
*/

#include "host.h"

#include <GLES3/gl32.h>
#include <stdlib.h>
#include <string.h>

#include "ps4_gl.h"

/* shader compiles and program links, counted for the hitch log (host_sdl.c) */
static void (*real_compile_shader)(GLuint);
static void (*real_link_program)(GLuint);
static volatile unsigned shaders_compiled, programs_linked;

static void counted_compile_shader(GLuint shader)
{
	__sync_fetch_and_add(&shaders_compiled, 1);
	real_compile_shader(shader);
}

static void counted_link_program(GLuint program)
{
	__sync_fetch_and_add(&programs_linked, 1);
	real_link_program(program);
}

void host_gl_frame_counts(unsigned *compiled, unsigned *linked)
{
	*compiled = __sync_lock_test_and_set(&shaders_compiled, 0);
	*linked = __sync_lock_test_and_set(&programs_linked, 0);
}

int host_gl_threaded(void)
{
	const char *setting = getenv("mesa_glthread");

	return !setting || (strcmp(setting, "false") && strcmp(setting, "0"));
}

void *host_gl_resolve(const char *name)
{
	/* the base-vertex extensions' entry points are the core function's */
	if (!strcmp(name, "glDrawElementsBaseVertexEXT") || !strcmp(name, "glDrawElementsBaseVertexOES"))
		name = "glDrawElementsBaseVertex";
	if (!strcmp(name, "glCompileShader"))
	{
		real_compile_shader = ps4gl_get_proc_address(name);
		return real_compile_shader ? (void *)counted_compile_shader : NULL;
	}
	if (!strcmp(name, "glLinkProgram"))
	{
		real_link_program = ps4gl_get_proc_address(name);
		return real_link_program ? (void *)counted_link_program : NULL;
	}
	return ps4gl_get_proc_address(name);
}

void host_gl_get_string(uint32_t name, int index, char *buffer, uint32_t size)
{
	const GLubyte *text = index >= 0 ? glGetStringi(name, (GLuint)index) : glGetString(name);

	if (!size)
		return;
	buffer[0] = 0;
	if (text)
	{
		strncpy(buffer, (const char *)text, size - 1);
		buffer[size - 1] = 0;
	}
}

int host_gl_has_extension(const char *name)
{
	GLint count = 0, index;

	glGetIntegerv(GL_NUM_EXTENSIONS, &count);
	for (index = 0; index < count; index++)
	{
		const char *extension = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)index);

		if (extension && !strcmp(extension, name))
			return 1;
	}
	return 0;
}

/* copies size bytes of a buffer object (the snapshots of the visibility
tests' counters, d3d8_gl.c) */
void host_gl_read_buffer(uint32_t buffer, uint32_t offset, uint32_t size, void *data)
{
	const void *mapping;

	host_memory_prepare_write((uint64_t)(uintptr_t)data, size);
	glBindBuffer(GL_COPY_READ_BUFFER, buffer);
	mapping = glMapBufferRange(GL_COPY_READ_BUFFER, offset, size, GL_MAP_READ_BIT);
	if (mapping)
	{
		memcpy(data, mapping, size);
		glUnmapBuffer(GL_COPY_READ_BUFFER);
	}
	else
	{
		memset(data, 0, size);
	}
	glBindBuffer(GL_COPY_READ_BUFFER, 0);
}

/* a ring of fences, one for each frame's streamed vertices and indices
(as Android's) */
#define FRAME_FENCE_SLOTS 8

static GLsync frame_fences[FRAME_FENCE_SLOTS];

void host_gl_fence_frame(uint32_t slot)
{
	if (slot >= FRAME_FENCE_SLOTS)
		return;
	if (frame_fences[slot])
		glDeleteSync(frame_fences[slot]);
	frame_fences[slot] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
}

void host_gl_wait_frame(uint32_t slot)
{
	if (slot >= FRAME_FENCE_SLOTS || !frame_fences[slot])
		return;
	/* at most a second: a lost device must not hang the game */
	glClientWaitSync(frame_fences[slot], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
	glDeleteSync(frame_fences[slot]);
	frame_fences[slot] = NULL;
}

/* an unsynchronized write into the buffer bound to target (as Android's: no
GL_MAP_INVALIDATE_RANGE_BIT, whose cost per call was ruinous on Adreno) */
void host_gl_buffer_write(uint32_t target, uint32_t offset, uint32_t size, const void *data)
{
	void *mapping;

	/* under glthread a mapping waits for its thread to catch up, where
	glBufferSubData is queued with a copy of the data (the driver then writes
	the range behind the GPU's work, as its threaded context does) */
	if (host_gl_threaded())
	{
		glBufferSubData(target, offset, size, data);
		return;
	}
	mapping = glMapBufferRange(target, offset, size, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);

	if (!mapping)
	{
		glBufferSubData(target, offset, size, data);
		return;
	}
	memcpy(mapping, data, size);
	glUnmapBuffer(target);
}
