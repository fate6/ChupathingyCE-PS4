/*
D3D8_MIRROR.H

The renderers' copy of the game's static vertex and index buffers. A buffer
the game creates without D3DUSAGE_DYNAMIC is written before its first draw
and then never changes; the Vulkan renderer copies it to the host once and
draws from there, instead of copying it into the command stream at every
draw. The registry (d3d8_resources.c) knows which buffers those are, where
they are, and whether a write after the copy has made it stale.
*/

#ifndef __D3D8_MIRROR_H
#define __D3D8_MIRROR_H

/* the static buffer that holds all of [address, address + size), as its
mirror id, the byte offset in it, and - when the buffer has not been sent
yet - the whole buffer to send (whole, whole_size); 0 if the range must be
streamed */
int halo_mirror_range(unsigned long address, unsigned long size, unsigned long *id, unsigned long *offset,
	int *needs_upload, const void **whole, unsigned long *whole_size);
/* the whole buffer of id has been sent */
void halo_mirror_uploaded(unsigned long id);
/* a write to the buffer at base: a copy already sent is stale, so draws
stream it from now on (a buffer not sent yet takes the new bytes when it
is sent) */
void halo_mirror_written(unsigned long base);
/* the buffer at base is gone (its mirror id is not reused) */
void halo_mirror_forget(unsigned long base);

/* (diagnostic) the static buffers registered, and the ones a write has taken
out of the mirror */
unsigned long halo_mirror_count(void);
unsigned long halo_mirror_disabled(void);

#endif
