/*
D3D8_MIRROR.H

The renderer's copy of the game's static vertex and index data. The map's
geometry and the models' vertices live in the contiguous window, written
before their first draw and then never changed; the Vulkan renderer copies a
range of them to the host once and draws from there, instead of copying it
into the command stream at every draw. The cache here (d3d8_resources.c)
knows which ranges have been copied; a map's start empties it. Ranges in the
game's dynamic buffers are never offered: those are rewritten every frame.
*/

#ifndef __D3D8_MIRROR_H
#define __D3D8_MIRROR_H

/* the one host buffer the ranges live in; the guest's offsets into it */
/* (1 GiB: the first level fills 512 MiB after about nine minutes of play; the host
has 4.4 GiB of direct memory free at boot.) */
#define HALO_MIRROR_ARENA_SIZE (1024UL * 1024 * 1024)

/* [address, address + size) as a mirror range: its offset in the arena, and
whether the caller must send its bytes first (halo_mirror_uploaded after);
0 if it must be streamed */
int halo_mirror_range(unsigned long address, unsigned long size, unsigned long *offset, int *needs_upload);
/* the bytes of a range that asked for an upload have been sent */
void halo_mirror_uploaded(unsigned long address, unsigned long size, unsigned long offset);
/* a map's geometry is new: forget every range (the host's copies stay, as
their ids are never reused) */
void halo_mirror_new_map(void);
/* bumped at each map's start, for caches that must not cross maps */
extern unsigned long halo_map_generation;

/* whether an address is in an index buffer the game made as dynamic
(D3DUSAGE_DYNAMIC: rewritten every frame; d3d8_resources.c) */
int d3d8_dynamic_index_data(unsigned long address);

#endif
