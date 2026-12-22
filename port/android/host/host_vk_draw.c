/*
HOST_VK_DRAW.C

The Vulkan renderer's host half, phase 6 (port/android/VULKAN.md): the game's draws. Each VK_COMMAND_DRAW
(port/android/guest/vk_commands.h) is one self-contained record, and this file turns it into Vulkan commands: the
pipeline for its shaders and state (host_vk_shaders.c; a draw whose pipeline is not ready is skipped, counted), the
dynamic state, a descriptor set of its own (the three uniform blocks and the four textures), the vertex and index
buffers (in the upload ring, where the guest's copies were placed), and the draw.

Nothing here keeps draw state between draws but what is bound. Descriptor sets are allocated one a draw from pools that
belong to the frame and are reset when the frame's fence has passed, so a set a recorded command uses is never rewritten.
A stage with no texture gets a dummy: an opaque black 1x1 image of the type the pixel shader declares for it (2D, 3D or
cube), so the view's type always matches the shader's sampler.
*/

#include "host.h"
#include "host_vk.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define B host_vkb

/* (diagnostic: the draws' parts, cycles; rdtsc on x86, nothing elsewhere) */
#if defined(__GNUC__) && (defined(__i386__) || defined(__x86_64__))
static inline uint64_t draw_cycles(void)
{
	uint32_t lo, hi;

	__asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
}
#else
static inline uint64_t draw_cycles(void) { return 0; }
#endif
static uint64_t section_pipeline, section_data, section_textures, section_descriptors, section_record;

/* The descriptor set of a draw's four texture views/samplers and its three
uniform buffers. The uniforms are dynamic: the per-draw data is a dynamic
offset, so a material's set is made and written once a frame and bound again
with the draw's offsets, instead of allocated and rewritten every draw. */
#define DRAW_SET_CACHE_ENTRIES 512

struct draw_set_entry
{
	VkImageView views[VK_DRAW_TEXTURE_STAGES];
	VkSampler samplers[VK_DRAW_TEXTURE_STAGES];
	VkBuffer buffers[3];
	VkDescriptorSet set;
	unsigned char valid;
};

static struct draw_set_entry draw_set_cache[DRAW_SET_CACHE_ENTRIES];

static unsigned draw_set_cache_slot(const VkImageView views[VK_DRAW_TEXTURE_STAGES],
	const VkSampler samplers[VK_DRAW_TEXTURE_STAGES], const VkBuffer buffers[3])
{
	uint64_t hash = 1469598103934665603ull;
	unsigned index;

	for (index = 0; index < VK_DRAW_TEXTURE_STAGES; index++)
	{
		hash = (hash ^ (uint64_t)(uintptr_t)views[index]) * 1099511628211ull;
		hash = (hash ^ (uint64_t)(uintptr_t)samplers[index]) * 1099511628211ull;
	}
	for (index = 0; index < 3; index++)
		hash = (hash ^ (uint64_t)(uintptr_t)buffers[index]) * 1099511628211ull;
	return (unsigned)(hash & (DRAW_SET_CACHE_ENTRIES - 1));
}

/* the state bound last in the frame's command buffer: repeated values are not set again */
static VkPipeline last_pipeline;
static VkViewport last_viewport;
static VkRect2D last_scissor;
static float last_depth_bias_constant, last_depth_bias_slope;
static float last_blend_constants[4];
static uint32_t last_stencil_compare, last_stencil_write, last_stencil_reference;
static int draw_state_valid;

void host_vk_draw_state_reset(void)
{
	draw_state_valid = 0;
}

/* ---------- barriers */

/* a full barrier (all commands to all commands, memory read and write) from one layout to another, outside a rendering */
static void image_barrier(VkCommandBuffer command, VkImage image, VkImageAspectFlags aspect, uint32_t levels,
	uint32_t layers, VkImageLayout from, VkImageLayout to)
{
	VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };

	barrier.srcAccessMask = from == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	barrier.oldLayout = from;
	barrier.newLayout = to;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = image;
	barrier.subresourceRange.aspectMask = aspect;
	barrier.subresourceRange.levelCount = levels;
	barrier.subresourceRange.layerCount = layers;
	vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL,
		1, &barrier);
}

/* ---------- the dummies */

/* by the shader's sampler type minus 1: 2D, 3D, cube */
static struct
{
	VkImage image[3];
	VkDeviceMemory memory[3];
	VkImageView view[3];
	int made, failed;
} dummies;

static int dummy_make(int which)
{
	VkImageCreateInfo info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	VkImageViewCreateInfo view = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	VkMemoryRequirements requirements;
	VkMemoryAllocateInfo allocation = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	VkClearColorValue black;
	VkImageSubresourceRange range;
	VkCommandBuffer command;
	uint32_t layers = which == 2 ? 6 : 1;

	info.imageType = which == 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
	info.flags = which == 2 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
	info.format = VK_FORMAT_R8G8B8A8_UNORM;
	info.extent.width = info.extent.height = info.extent.depth = 1;
	info.mipLevels = 1;
	info.arrayLayers = layers;
	info.samples = VK_SAMPLE_COUNT_1_BIT;
	info.tiling = VK_IMAGE_TILING_OPTIMAL;
	info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (!HOST_VK_CHECK(vkCreateImage(B.device, &info, NULL, &dummies.image[which])))
		return 0;
	vkGetImageMemoryRequirements(B.device, dummies.image[which], &requirements);
	allocation.allocationSize = requirements.size;
	allocation.memoryTypeIndex = host_vk_memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (allocation.memoryTypeIndex == UINT32_MAX || !HOST_VK_CHECK(vkAllocateMemory(B.device, &allocation, NULL,
		&dummies.memory[which])) || !HOST_VK_CHECK(vkBindImageMemory(B.device, dummies.image[which], dummies.memory[which], 0)))
		return 0;
	view.image = dummies.image[which];
	view.viewType = which == 1 ? VK_IMAGE_VIEW_TYPE_3D : which == 2 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
	view.format = info.format;
	view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	view.subresourceRange.levelCount = 1;
	view.subresourceRange.layerCount = layers;
	if (!HOST_VK_CHECK(vkCreateImageView(B.device, &view, NULL, &dummies.view[which])))
		return 0;
	command = host_vk_frame_command();
	image_barrier(command, dummies.image[which], VK_IMAGE_ASPECT_COLOR_BIT, 1, layers, VK_IMAGE_LAYOUT_UNDEFINED,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	memset(&black, 0, sizeof(black));
	black.float32[3] = 1.0f;
	memset(&range, 0, sizeof(range));
	range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	range.levelCount = 1;
	range.layerCount = layers;
	vkCmdClearColorImage(command, dummies.image[which], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
	image_barrier(command, dummies.image[which], VK_IMAGE_ASPECT_COLOR_BIT, 1, layers, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	return 1;
}

/* the three dummies, made when the first draw needs one (outside a rendering: the one open is ended) */
static int dummies_ensure(void)
{
	int which;

	if (dummies.made)
		return 1;
	if (dummies.failed)
		return 0;
	host_vk_rendering_end();
	for (which = 0; which < 3; which++)
	{
		if (!dummy_make(which))
		{
			dummies.failed = 1;
			host_logf(HOST_LOG_ERROR, "vk: the dummy textures could not be made; draws are not made");
			return 0;
		}
	}
	dummies.made = 1;
	return 1;
}

/* ---------- samplers: one VkSampler for each distinct state */

struct sampler_entry
{
	struct vk_sampler_state state;
	VkSampler sampler;
	struct sampler_entry *next;
};

#define SAMPLER_BUCKETS 256

static struct sampler_entry *sampler_buckets[SAMPLER_BUCKETS];
static unsigned sampler_count;

static VkSampler sampler_get(const struct vk_sampler_state *state)
{
	unsigned bucket = (unsigned)(vk_hash_mix(vk_hash_init(), state, sizeof(*state)) % SAMPLER_BUCKETS);
	struct sampler_entry *entry;
	VkSamplerCreateInfo info = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	unsigned alpha = state->border_color >> 24;
	unsigned luminance = (((state->border_color >> 16) & 0xff) + ((state->border_color >> 8) & 0xff) +
		(state->border_color & 0xff)) / 3;

	for (entry = sampler_buckets[bucket]; entry; entry = entry->next)
	{
		if (!memcmp(&entry->state, state, sizeof(*state)))
			return entry->sampler;
	}
	entry = calloc(1, sizeof(*entry));
	if (!entry)
		return VK_NULL_HANDLE;
	entry->state = *state;
	info.magFilter = state->mag_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
	info.minFilter = state->min_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
	info.mipmapMode = state->mip_mode == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
	info.addressModeU = (VkSamplerAddressMode)state->address[0];
	info.addressModeV = (VkSamplerAddressMode)state->address[1];
	info.addressModeW = (VkSamplerAddressMode)state->address[2];
	info.mipLodBias = state->lod_bias;
	if (state->mip_mode)
	{
		info.minLod = state->min_lod;
		info.maxLod = 1000.0f;
	}
	else
	{
		/* no mipmapping: the base level only */
		info.minLod = 0.0f;
		info.maxLod = 0.25f;
	}
	if (B.sampler_anisotropy && state->anisotropy > 1.0f)
	{
		float limit = host_vk.properties.limits.maxSamplerAnisotropy;

		info.anisotropyEnable = VK_TRUE;
		info.maxAnisotropy = state->anisotropy < limit ? state->anisotropy : limit;
	}
	/* Vulkan's three fixed border colours: the nearest of them (the game sets a border colour rarely) */
	info.borderColor = alpha < 128 ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK :
		luminance > 127 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
	if (!HOST_VK_CHECK(vkCreateSampler(B.device, &info, NULL, &entry->sampler)))
	{
		free(entry);
		return VK_NULL_HANDLE;
	}
	entry->next = sampler_buckets[bucket];
	sampler_buckets[bucket] = entry;
	sampler_count++;
	return entry->sampler;
}

/* ---------- descriptor sets */

#define POOL_SETS 512

void host_vk_draw_frame_reset(struct host_vk_frame *frame)
{
	unsigned index;

	draw_state_valid = 0;
	memset(draw_set_cache, 0, sizeof(draw_set_cache));

	for (index = 0; index < frame->pool_count; index++)
		HOST_VK_CHECK(vkResetDescriptorPool(B.device, frame->pools[index], 0));
	host_vk_texture_frame_reset((unsigned)(frame - B.frames));
	frame->pool_current = 0;
}

/* a descriptor set of the draws' layout, from the frame's pools (a new one when they are full) */
static VkDescriptorSet set_allocate(struct host_vk_frame *frame)
{
	for (;;)
	{
		if (frame->pool_current < frame->pool_count)
		{
			VkDescriptorSetAllocateInfo info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
			VkDescriptorSet set = VK_NULL_HANDLE;
			VkResult result;

			info.descriptorPool = frame->pools[frame->pool_current];
			info.descriptorSetCount = 1;
			info.pSetLayouts = &B.draw_set_layout;
			result = vkAllocateDescriptorSets(B.device, &info, &set);
			if (result == VK_SUCCESS)
				return set;
			if (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL)
			{
				HOST_VK_CHECK(result);
				return VK_NULL_HANDLE;
			}
			frame->pool_current++;
		}
		else
		{
			VkDescriptorPoolSize sizes[2];
			VkDescriptorPoolCreateInfo info = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
			VkDescriptorPool pool;

			sizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			sizes[0].descriptorCount = 3 * POOL_SETS;
			sizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			sizes[1].descriptorCount = 4 * POOL_SETS;
			info.maxSets = POOL_SETS;
			info.poolSizeCount = 2;
			info.pPoolSizes = sizes;
			if (!HOST_VK_CHECK(vkCreateDescriptorPool(B.device, &info, NULL, &pool)))
				return VK_NULL_HANDLE;
			if (frame->pool_count == frame->pool_capacity)
			{
				unsigned capacity = frame->pool_capacity ? frame->pool_capacity * 2 : 8;
				VkDescriptorPool *pools = realloc(frame->pools, sizeof(*pools) * capacity);

				if (!pools)
				{
					vkDestroyDescriptorPool(B.device, pool, NULL);
					return VK_NULL_HANDLE;
				}
				frame->pools = pools;
				frame->pool_capacity = capacity;
			}
			frame->pools[frame->pool_count++] = pool;
		}
	}
}

/* ---------- render targets as textures, and the mip composite */

/* the colour target bound last at an address: what a texture whose data is a render target's samples (xgpu_render_target_find in
d3d8_gl.c: the one last rendered to) */
struct host_vk_target *host_vk_target_at(uint32_t data)
{
	struct host_vk_target *target, *best = NULL;
	unsigned bucket;

	for (bucket = 0; bucket < HOST_VK_TARGET_BUCKETS; bucket++)
	{
		for (target = B.buckets[bucket]; target; target = target->next_in_bucket)
		{
			if (target->key.data == data && target->key.kind == VK_SURFACE_COLOR && (!best || target->bound > best->bound))
				best = target;
		}
	}
	return best;
}

struct composite
{
	uint32_t data, width, height, levels;
	uint32_t level_data[VK_COMPOSITE_LEVELS];
	VkImage image;
	VkDeviceMemory memory;
	VkImageView view;
	VkImageLayout layout[VK_COMPOSITE_LEVELS];
	/* the newest `bound` of the level targets when it was last copied; 0: never */
	uint64_t stamp;
	struct composite *next;
};

static struct composite *composites;

static unsigned dimension(unsigned base, unsigned level)
{
	unsigned value = base >> level;

	return value ? value : 1;
}

static void level_barrier(VkCommandBuffer command, struct composite *composite, unsigned level, VkImageLayout to)
{
	VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };

	if (composite->layout[level] == to)
		return;
	barrier.srcAccessMask = composite->layout[level] == VK_IMAGE_LAYOUT_UNDEFINED ? 0 :
		VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	barrier.oldLayout = composite->layout[level];
	barrier.newLayout = to;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = composite->image;
	barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	barrier.subresourceRange.baseMipLevel = level;
	barrier.subresourceRange.levelCount = 1;
	barrier.subresourceRange.layerCount = 1;
	vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL,
		1, &barrier);
	composite->layout[level] = to;
}

static struct composite *composite_find(uint32_t data, uint32_t width, uint32_t height, uint32_t levels)
{
	struct composite *composite;

	for (composite = composites; composite; composite = composite->next)
	{
		if (composite->data == data && composite->width == width && composite->height == height && composite->levels == levels)
			return composite;
	}
	return NULL;
}

void host_vk_composite_command(const struct vk_command_composite *command)
{
	struct composite *composite;
	VkImageCreateInfo info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	VkImageViewCreateInfo view = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	VkMemoryRequirements requirements;
	VkMemoryAllocateInfo allocation = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	unsigned index;

	if (!command->width || !command->height || command->levels < 2 || command->levels > VK_COMPOSITE_LEVELS ||
		composite_find(command->data, command->width, command->height, command->levels))
		return;
	composite = calloc(1, sizeof(*composite));
	if (!composite)
		return;
	composite->data = command->data;
	composite->width = command->width;
	composite->height = command->height;
	composite->levels = command->levels;
	memcpy(composite->level_data, command->level_data, sizeof(composite->level_data));
	for (index = 0; index < VK_COMPOSITE_LEVELS; index++)
		composite->layout[index] = VK_IMAGE_LAYOUT_UNDEFINED;
	info.imageType = VK_IMAGE_TYPE_2D;
	info.format = B.color_format;
	info.extent.width = command->width;
	info.extent.height = command->height;
	info.extent.depth = 1;
	info.mipLevels = command->levels;
	info.arrayLayers = 1;
	info.samples = VK_SAMPLE_COUNT_1_BIT;
	info.tiling = VK_IMAGE_TILING_OPTIMAL;
	info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (!HOST_VK_CHECK(vkCreateImage(B.device, &info, NULL, &composite->image)))
		goto fail;
	vkGetImageMemoryRequirements(B.device, composite->image, &requirements);
	allocation.allocationSize = requirements.size;
	allocation.memoryTypeIndex = host_vk_memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (allocation.memoryTypeIndex == UINT32_MAX || !HOST_VK_CHECK(vkAllocateMemory(B.device, &allocation, NULL,
		&composite->memory)) || !HOST_VK_CHECK(vkBindImageMemory(B.device, composite->image, composite->memory, 0)))
		goto fail;
	view.image = composite->image;
	view.viewType = VK_IMAGE_VIEW_TYPE_2D;
	view.format = info.format;
	view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	view.subresourceRange.levelCount = command->levels;
	view.subresourceRange.layerCount = 1;
	if (!HOST_VK_CHECK(vkCreateImageView(B.device, &view, NULL, &composite->view)))
		goto fail;
	composite->next = composites;
	composites = composite;
	return;
fail:
	if (composite->view)
		vkDestroyImageView(B.device, composite->view, NULL);
	if (composite->memory)
		vkFreeMemory(B.device, composite->memory, NULL);
	if (composite->image)
		vkDestroyImage(B.device, composite->image, NULL);
	free(composite);
}

/* the composite's view, its levels copied from the targets the game drew them in when one has been bound since the last copy
(mip_composite_get in d3d8_gl.c copies at every bind), the levels below the last drawn made by halving; NULL if no level has a
target. Outside a rendering: the one open is ended when a copy is made. */
static VkImageView composite_sampled(struct composite *composite)
{
	struct host_vk_target *targets[VK_COMPOSITE_LEVELS];
	unsigned level, rendered = 0;
	uint64_t newest = 0;
	VkCommandBuffer command;

	for (level = 0; level < composite->levels; level++)
	{
		unsigned width = dimension(composite->width, level), height = dimension(composite->height, level);
		struct host_vk_target *target = host_vk_target_at(composite->level_data[level]);

		if (!target || target->key.width != width || target->key.height != height || target->key.pixel_width != width ||
			target->key.pixel_height != height)
			break;
		targets[level] = target;
		if (target->bound > newest)
			newest = target->bound;
		rendered++;
	}
	if (!rendered)
		return VK_NULL_HANDLE;
	if (composite->stamp == newest && composite->layout[0] == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
		return composite->view;
	host_vk_rendering_end();
	command = host_vk_frame_command();
	for (level = 0; level < composite->levels; level++)
		level_barrier(command, composite, level, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	for (level = 0; level < rendered; level++)
	{
		VkImageCopy copy;

		host_vk_target_transition(command, targets[level], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		memset(&copy, 0, sizeof(copy));
		copy.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		copy.srcSubresource.layerCount = 1;
		copy.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		copy.dstSubresource.mipLevel = level;
		copy.dstSubresource.layerCount = 1;
		copy.extent.width = dimension(composite->width, level);
		copy.extent.height = dimension(composite->height, level);
		copy.extent.depth = 1;
		vkCmdCopyImage(command, targets[level]->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, composite->image,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
	}
	/* the levels the game did not render come from the last it did, halved */
	for (level = rendered; level < composite->levels; level++)
	{
		VkImageBlit blit;

		level_barrier(command, composite, level - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		memset(&blit, 0, sizeof(blit));
		blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		blit.srcSubresource.mipLevel = level - 1;
		blit.srcSubresource.layerCount = 1;
		blit.srcOffsets[1].x = (int32_t)dimension(composite->width, level - 1);
		blit.srcOffsets[1].y = (int32_t)dimension(composite->height, level - 1);
		blit.srcOffsets[1].z = 1;
		blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		blit.dstSubresource.mipLevel = level;
		blit.dstSubresource.layerCount = 1;
		blit.dstOffsets[1].x = (int32_t)dimension(composite->width, level);
		blit.dstOffsets[1].y = (int32_t)dimension(composite->height, level);
		blit.dstOffsets[1].z = 1;
		vkCmdBlitImage(command, composite->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, composite->image,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, B.blit_filter);
	}
	for (level = 0; level < composite->levels; level++)
		level_barrier(command, composite, level, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	composite->stamp = newest;
	return composite->view;
}

/* ---------- a draw */

static void skipped(unsigned *counter, const char *why)
{
	static unsigned said;

	(*counter)++;
	if (said++ < 4)
		host_logf(HOST_LOG_WARN, "vk: a draw is skipped: %s", why);
}

/* ---------- hang bisect (debug.vk_hang_bisect): the state and the helpers, defined at the end of this
file; declared here because a draw is recorded (and scanned, clamped, substituted) before they appear */

static int bisect_state; /* 0 not asked, 1 on, -1 off */
static VkQueryPool bisect_pools[HOST_VK_FRAMES]; /* one a frame slot: a slot being recorded must not clear the
markers of the submission that hung */
static unsigned bisect_this_frame[HOST_VK_FRAMES], bisect_all;
static unsigned bisect_frames; /* every frame seen, bisect or not: the debug gates count like the log does */
static unsigned bisect_from;
static int bisect_from_read;
static int bisect_armed[HOST_VK_FRAMES];
static VkBuffer substitute_buffers[HOST_VK_FRAMES];
static VkDeviceMemory substitute_memories[HOST_VK_FRAMES];
static uint16_t *substitute_mapped[HOST_VK_FRAMES];
static void scan_geometry(const struct vk_command_draw *draw, unsigned count);
static int substitute_ready(unsigned slot, unsigned count, uint32_t max_index, unsigned *repeats);

void host_vk_command_draw(const struct vk_command_draw *draw, uint32_t size)
{
	struct host_vk_frame *frame = &B.frames[B.frame];
	VkPipeline pipeline;
	VkCommandBuffer command;
	VkBuffer buffers[VK_DRAW_STREAMS], uniform_buffers[3], index_buffer = VK_NULL_HANDLE;
	VkDeviceSize offsets[VK_DRAW_STREAMS], uniform_offsets[3], index_offset = 0;
	VkDescriptorSet set;
	VkDescriptorBufferInfo buffer_infos[3];
	VkDescriptorImageInfo image_infos[VK_DRAW_TEXTURE_STAGES];
	VkImageView views[VK_DRAW_TEXTURE_STAGES];
	int textured[VK_DRAW_TEXTURE_STAGES];
	VkWriteDescriptorSet writes[7];
	VkSampler samplers[VK_DRAW_TEXTURE_STAGES];
	uint64_t at;
	VkViewport viewport;
	VkRect2D scissor;
	int64_t x0, y0, x1, y1;
	unsigned index;
	unsigned count;
	int dummy_only = 0;
	float depth_min, depth_max;

	(void)size;
	count = draw->count;
	{
		static unsigned limit, limit_from, scan_min, substitute, substitute_min;
		static int read_done;

		if (!read_done)
		{
			const char *v;

			v = getenv("debug.vk_draw_count_limit");
			limit = v ? (unsigned)strtoul(v, NULL, 0) : 0;
			v = getenv("debug.vk_draw_count_limit_from");
			/* -1 (the default) means "every frame"; when set, earlier frames are left untouched, so a
			 * clamped build still reaches the frame under test the way the unclamped one does */
			limit_from = v ? (unsigned)strtoul(v, NULL, 0) : 0;
			v = getenv("debug.vk_geometry_scan_min");
			scan_min = v ? (unsigned)strtoul(v, NULL, 0) : 128;
			v = getenv("debug.vk_index_substitute");
			substitute = v && *v && *v != '0' ? 1 : 0;
			v = getenv("debug.vk_index_substitute_min");
			substitute_min = v ? (unsigned)strtoul(v, NULL, 0) : 256;
			read_done = 1;
		}
		if (limit && count > limit && (bisect_frames - 1) >= limit_from)
		{
			unsigned was = count;

			count = limit;
			if (host_vk_bisect_enabled())
				host_logf(HOST_LOG_INFO, "bisect:   count clamped %u -> %u (frame %u)", draw->count, count,
					bisect_frames - 1);
			(void)was;
		}
		if (draw->indexed && host_vk_bisect_enabled() && count >= scan_min)
			scan_geometry(draw, count);
	}
	if (draw->state.binding_count > VK_DRAW_STREAMS)
	{
		skipped(&B.counts.draws_skipped_other, "more bindings than a draw can have");
		return;
	}
	{
		uint64_t at = draw_cycles();
		struct vk_pipeline_state state = draw->state;

		state.samples = B.color ? B.color->samples : (B.depth ? B.depth->samples : 1);
		pipeline = host_vk_pipeline_find(draw->vertex_shader, draw->pixel_shader, &state);
		section_pipeline += draw_cycles() - at;
	}
	if (!pipeline)
		return;
	if (!B.color && !B.depth)
	{
		B.counts.draws_skipped_target++;
		return;
	}
	/* a pipeline must match the rendering it is used in: the attachments it has are the ones bound */
	if ((draw->state.color_format != 0) != (B.color != NULL) || (draw->state.depth_format != 0) != (B.depth != NULL))
	{
		skipped(&B.counts.draws_skipped_other, "its attachments are not the ones bound");
		return;
	}
	if (draw->viewport[2] <= 0.0f || draw->viewport[3] <= 0.0f)
	{
		B.counts.draws_skipped_other++;
		return;
	}
	at = draw_cycles();
	if (!host_vk_data_find(draw->vertex_constants.id, draw->vertex_constants.offset, sizeof(struct vk_vertex_constants),
			&uniform_buffers[0], &uniform_offsets[0]) ||
		!host_vk_data_find(draw->vertex_parameters.id, draw->vertex_parameters.offset, sizeof(struct vk_vertex_parameters),
			&uniform_buffers[1], &uniform_offsets[1]) ||
		!host_vk_data_find(draw->pixel_parameters.id, draw->pixel_parameters.offset, sizeof(struct vk_pixel_parameters),
			&uniform_buffers[2], &uniform_offsets[2]))
	{
		B.counts.draws_skipped_data++;
		return;
	}
	for (index = 0; index < draw->state.binding_count; index++)
	{
		if (!host_vk_data_find(draw->vertex_buffers[index].id, draw->vertex_buffers[index].offset, 1, &buffers[index],
			&offsets[index]))
		{
			B.counts.draws_skipped_data++;
			return;
		}
	}
	if (draw->indexed && !host_vk_data_find(draw->index_data.id, draw->index_data.offset, draw->count * 2, &index_buffer,
		&index_offset))
	{
		B.counts.draws_skipped_data++;
		return;
	}
	section_data += draw_cycles() - at;
	/* the textures written since are made readable first: outside a rendering */
	at = draw_cycles();
	host_vk_textures_flush();
	if (!dummies_ensure())
	{
		B.counts.draws_skipped_other++;
		return;
	}
	/* what each stage samples: its image, a render target (made readable, which ends the rendering), a mip composite, or a
	dummy of the shader's type when there is none (counted when a texture was asked for) */
	{
		static int no_textures = -1;
		static unsigned no_textures_from;

		if (no_textures < 0)
		{
			const char *value = getenv("debug.vk_no_textures");

			no_textures = value && *value && *value != '0' ? 1 : 0;
			value = getenv("debug.vk_no_textures_from");
			no_textures_from = value ? (unsigned)strtoul(value, NULL, 0) : 0;
		}
		if (no_textures && (bisect_frames - 1) >= no_textures_from)
			dummy_only = 1;
	}
	for (index = 0; index < VK_DRAW_TEXTURE_STAGES; index++)
	{
		const struct vk_draw_texture *texture = &draw->textures[index];
		int type = texture->sampler_type >= 1 && texture->sampler_type <= 3 ? (int)texture->sampler_type - 1 : 0;

		views[index] = dummies.view[type];
		if (dummy_only)
			continue;
		if (texture->kind == VK_TEXTURE_IMAGE)
		{
			const struct host_vk_image *image = host_vk_image_get(texture->id);

			if (image && image->kind == texture->sampler_type)
				views[index] = image->view;
		}
		else if (texture->kind == VK_TEXTURE_TARGET && texture->sampler_type == 1)
		{
			VkImageView view = VK_NULL_HANDLE;

			if (texture->levels > 1)
			{
				struct composite *composite = composite_find(texture->id, texture->width, texture->height, texture->levels);

				if (composite)
					view = composite_sampled(composite);
			}
			else
			{
				struct host_vk_target *target = host_vk_target_at(texture->id);

				/* the target being drawn into cannot be sampled in the same rendering */
				if (target && target != B.color)
				{
					if (target->samples > 1)
					{
						if (target->key.kind == VK_SURFACE_DEPTH)
						{
							/* (Vulkan resolves no depth: a multisampled screen depth buffer cannot be sampled) */
							static int said;

							if (!said)
							{
								said = 1;
								host_logf(HOST_LOG_WARN, "vk: a multisampled depth target is sampled; the draw reads the dummy");
							}
						}
						else
						{
							host_vk_rendering_end();
							view = host_vk_target_resolve(host_vk_frame_command(), target,
								VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
						}
					}
					else
					{
						if (target->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
						{
							host_vk_rendering_end();
							host_vk_target_transition(host_vk_frame_command(), target, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
						}
						view = target->view;
					}
				}
			}
			if (view)
				views[index] = view;
		}
		textured[index] = views[index] != dummies.view[type];
		if (texture->kind != VK_TEXTURE_NONE && !textured[index])
			B.counts.draws_texture_missing++;
	}
	section_textures += draw_cycles() - at;
	at = draw_cycles();
	if (!host_vk_rendering_begin())
	{
		B.counts.draws_skipped_target++;
		return;
	}
	command = host_vk_frame_command();
	host_vk_bisect_here(command, (unsigned)(frame - B.frames), "draw setup start");
	/* a visibility test being made counts this draw's samples */
	host_vk_visibility_draw(command);
	section_record += draw_cycles() - at;
	at = draw_cycles();
	{
		struct draw_set_entry *entry;
		unsigned slot;
		int same = 0;

		for (index = 0; index < VK_DRAW_TEXTURE_STAGES; index++)
		{
			const struct vk_draw_texture *texture = &draw->textures[index];
			struct vk_sampler_state none;

			memset(&none, 0, sizeof(none));
			samplers[index] = sampler_get(textured[index] ? &texture->sampler : &none);
			if (!samplers[index])
			{
				B.counts.draws_skipped_other++;
				return;
			}
		}
		slot = draw_set_cache_slot(views, samplers, uniform_buffers);
		entry = &draw_set_cache[slot];
		if (entry->valid)
		{
			same = 1;
			for (index = 0; index < VK_DRAW_TEXTURE_STAGES; index++)
				if (entry->views[index] != views[index] || entry->samplers[index] != samplers[index])
					same = 0;
			for (index = 0; index < 3; index++)
				if (entry->buffers[index] != uniform_buffers[index])
					same = 0;
		}
		if (same)
			set = entry->set;
		else
		{
			set = set_allocate(frame);
			if (!set)
			{
				B.counts.draws_skipped_other++;
				return;
			}
			memset(writes, 0, sizeof(writes));
			for (index = 0; index < 3; index++)
			{
				buffer_infos[index].buffer = uniform_buffers[index];
				buffer_infos[index].offset = 0;
				buffer_infos[index].range = index == 0 ? sizeof(struct vk_vertex_constants) :
					index == 1 ? sizeof(struct vk_vertex_parameters) : sizeof(struct vk_pixel_parameters);
				writes[index].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
				writes[index].dstSet = set;
				writes[index].dstBinding = VK_BINDING_VERTEX_CONSTANTS + index;
				writes[index].descriptorCount = 1;
				writes[index].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
				writes[index].pBufferInfo = &buffer_infos[index];
			}
			for (index = 0; index < VK_DRAW_TEXTURE_STAGES; index++)
			{
				image_infos[index].sampler = samplers[index];
				image_infos[index].imageView = views[index];
				image_infos[index].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
				writes[3 + index].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
				writes[3 + index].dstSet = set;
				writes[3 + index].dstBinding = VK_BINDING_TEXTURE0 + index;
				writes[3 + index].descriptorCount = 1;
				writes[3 + index].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
				writes[3 + index].pImageInfo = &image_infos[index];
			}
			vkUpdateDescriptorSets(B.device, 7, writes, 0, NULL);
			for (index = 0; index < VK_DRAW_TEXTURE_STAGES; index++)
			{
				entry->views[index] = views[index];
				entry->samplers[index] = samplers[index];
			}
			for (index = 0; index < 3; index++)
				entry->buffers[index] = uniform_buffers[index];
			entry->set = set;
			entry->valid = 1;
		}
	}
	section_descriptors += draw_cycles() - at;

	at = draw_cycles();
	if (!draw_state_valid || pipeline != last_pipeline)
	{
		vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
		last_pipeline = pipeline;
	}
	{
		uint32_t dynamic_offsets[3];

		dynamic_offsets[0] = (uint32_t)uniform_offsets[0];
		dynamic_offsets[1] = (uint32_t)uniform_offsets[1];
		dynamic_offsets[2] = (uint32_t)uniform_offsets[2];
		vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, B.draw_layout, 0, 1, &set, 3,
			dynamic_offsets);
	}

	/* the viewport in the target's pixels with a negative height (y from the bottom of its rectangle, the height negated:
	Vulkan 1.1's rule): the one place the picture is turned, since the shaders make Direct3D's clip space. Set with the
	scissor at every draw. Direct3D's half pixel is the vertex shaders', not added here. */
	depth_min = draw->viewport[4] < 0.0f ? 0.0f : draw->viewport[4] > 1.0f ? 1.0f : draw->viewport[4];
	depth_max = draw->viewport[5] < 0.0f ? 0.0f : draw->viewport[5] > 1.0f ? 1.0f : draw->viewport[5];
	viewport.x = draw->viewport[0];
	viewport.y = draw->viewport[1] + draw->viewport[3];
	viewport.width = draw->viewport[2];
	viewport.height = -draw->viewport[3];
	viewport.minDepth = depth_min;
	viewport.maxDepth = depth_max;
	if (!draw_state_valid || memcmp(&viewport, &last_viewport, sizeof(viewport)))
	{
		vkCmdSetViewport(command, 0, 1, &viewport);
		last_viewport = viewport;
	}
	/* the scissor follows the viewport, within the render area; one with no area is as GL has it, off */
	x0 = draw->scissor[0];
	y0 = draw->scissor[1];
	x1 = x0 + draw->scissor[2];
	y1 = y0 + draw->scissor[3];
	if (draw->scissor[2] <= 0 || draw->scissor[3] <= 0)
	{
		x0 = y0 = 0;
		x1 = B.area_width;
		y1 = B.area_height;
	}
	if (x0 < 0)
		x0 = 0;
	if (y0 < 0)
		y0 = 0;
	if (x1 > (int64_t)B.area_width)
		x1 = B.area_width;
	if (y1 > (int64_t)B.area_height)
		y1 = B.area_height;
	if (x1 < x0)
		x1 = x0;
	if (y1 < y0)
		y1 = y0;
	scissor.offset.x = (int32_t)x0;
	scissor.offset.y = (int32_t)y0;
	scissor.extent.width = (uint32_t)(x1 - x0);
	scissor.extent.height = (uint32_t)(y1 - y0);
	if (!draw_state_valid || memcmp(&scissor, &last_scissor, sizeof(scissor)))
	{
		vkCmdSetScissor(command, 0, 1, &scissor);
		last_scissor = scissor;
	}
	if (!draw_state_valid || draw->depth_bias_constant != last_depth_bias_constant ||
		draw->depth_bias_slope != last_depth_bias_slope)
	{
		vkCmdSetDepthBias(command, draw->depth_bias_constant, 0.0f, draw->depth_bias_slope);
		last_depth_bias_constant = draw->depth_bias_constant;
		last_depth_bias_slope = draw->depth_bias_slope;
	}
	if (!draw_state_valid || memcmp(draw->blend_constants, last_blend_constants, sizeof(last_blend_constants)))
	{
		vkCmdSetBlendConstants(command, draw->blend_constants);
		memcpy(last_blend_constants, draw->blend_constants, sizeof(last_blend_constants));
	}
	if (!draw_state_valid || draw->stencil_compare_mask != last_stencil_compare)
	{
		vkCmdSetStencilCompareMask(command, VK_STENCIL_FACE_FRONT_AND_BACK, draw->stencil_compare_mask);
		last_stencil_compare = draw->stencil_compare_mask;
	}
	if (!draw_state_valid || draw->stencil_write_mask != last_stencil_write)
	{
		vkCmdSetStencilWriteMask(command, VK_STENCIL_FACE_FRONT_AND_BACK, draw->stencil_write_mask);
		last_stencil_write = draw->stencil_write_mask;
	}
	if (!draw_state_valid || draw->stencil_reference != last_stencil_reference)
	{
		vkCmdSetStencilReference(command, VK_STENCIL_FACE_FRONT_AND_BACK, draw->stencil_reference);
		last_stencil_reference = draw->stencil_reference;
	}
	draw_state_valid = 1;

	{
		static int substitute, read_done;
		static unsigned substitute_min;

		if (!read_done)
		{
			const char *v = getenv("debug.vk_index_substitute");

			substitute = v && *v && *v != '0' ? 1 : 0;
			v = getenv("debug.vk_index_substitute_min");
			substitute_min = v ? (unsigned)strtoul(v, NULL, 0) : 256;
			read_done = 1;
		}
		if (substitute && draw->indexed && count >= substitute_min && count <= 65535)
		{
			uint32_t avail = 0;
			const uint16_t *idx = host_vk_mirror_data(draw->index_data.id, draw->index_data.offset, count * 2,
				&avail);

			if (idx)
			{
				uint32_t mx = 0;
				unsigned i, repeats = 0;

				for (i = 0; i < count; i++)
					if (idx[i] != 0xffff && idx[i] > mx)
						mx = idx[i];
				if (substitute_ready((unsigned)(frame - B.frames), count, mx, &repeats))
				{
					index_buffer = substitute_buffers[(unsigned)(frame - B.frames)];
					index_offset = 0;
					host_logf(HOST_LOG_INFO, "bisect:   indices substituted: %u entries of (i %% %u)", count,
						repeats);
				}
			}
		}
	}
	host_vk_bisect_here(command, (unsigned)(frame - B.frames), "draw about to be issued");
	vkCmdBindVertexBuffers(command, 0, draw->state.binding_count, buffers, offsets);
	if (draw->indexed)
	{
		vkCmdBindIndexBuffer(command, index_buffer, index_offset, VK_INDEX_TYPE_UINT16);
		vkCmdDrawIndexed(command, count, 1, 0, draw->vertex_offset, 0);
	}
	else
	{
		vkCmdDraw(command, count, 1, 0, 0);
	}
	host_vk_bisect_after_draw(command, draw, (unsigned)(frame - B.frames));
	B.counts.draws_made++;
	section_record += draw_cycles() - at;
}

/* ---------- hang bisect (debug.vk_hang_bisect)

A GPU hang names no draw. With debug.vk_hang_bisect=1 every recorded draw is followed by an end-of-pipe
timestamp written into that frame slot's query pool, and the draw's record is logged; when a submission's
fence times out the pool says how many of its draws the GPU finished, so the logged line after that is the
draw whose state hung it. Boot-time tool only: a PS partial flush a draw, so it serialises the frame. */


#define BISECT_QUERIES 4096

int host_vk_bisect_enabled(void)
{
	if (!bisect_state)
	{
		const char *value = getenv("debug.vk_hang_bisect");

		bisect_state = value && *value && *value != '0' ? 1 : -1;
	}
	return bisect_state > 0;
}

/* a new frame's command buffer, outside any rendering: that slot's markers start clear */
void host_vk_bisect_frame_start(VkCommandBuffer command, unsigned slot)
{
	VkQueryPoolCreateInfo info = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };

	if (!bisect_from_read)
	{
		const char *from = getenv("debug.vk_hang_bisect_from");

		bisect_from = from ? (unsigned)strtoul(from, NULL, 0) : 0;
		bisect_from_read = 1;
	}
	bisect_frames++; /* all frames, bisect or not: the frame gates below count the same way as the log */
	if (slot < HOST_VK_FRAMES)
		bisect_armed[slot] = 0;
	if (!host_vk_bisect_enabled() || slot >= HOST_VK_FRAMES)
		return;
	if (bisect_frames - 1 < bisect_from)
		return;
	bisect_armed[slot] = 1;
	if (!bisect_pools[slot])
	{
		info.queryType = VK_QUERY_TYPE_TIMESTAMP;
		info.queryCount = BISECT_QUERIES;
		if (!HOST_VK_CHECK(vkCreateQueryPool(B.device, &info, NULL, &bisect_pools[slot])))
		{
			host_logf(HOST_LOG_WARN, "bisect: cannot make the markers' query pool");
			return;
		}
	}
	vkCmdResetQueryPool(command, bisect_pools[slot], 0, BISECT_QUERIES);
	bisect_this_frame[slot] = 0;
	host_logf(HOST_LOG_INFO, "bisect: frame %u slot %u mark 0 frame start", bisect_frames - 1, slot);
	vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, bisect_pools[slot], 0);
	bisect_this_frame[slot] = 1;
}

/* Read a draw's indices from the static mirror and check every vertex they name: NaN / Inf / |value| >
 * a million in the first floats of each bound stream, and whether the range each stream has to cover
 * is inside what was actually uploaded. Passive: logging only, the draw is not changed. Used to tell
 * "the draw's data is broken" from "the draw's size/shape is too much for 16 RBs". */
static void scan_geometry(const struct vk_command_draw *draw, unsigned count)
{
	uint32_t avail = 0;
	const uint16_t *idx;
	uint32_t i, lo = 0xffff, hi = 0;
	unsigned resets = 0;
	unsigned negative = 0;
	char line[900];
	int at;
	unsigned b;

	idx = host_vk_mirror_data(draw->index_data.id, draw->index_data.offset, count * 2, &avail);
	if (!idx)
	{
		host_logf(HOST_LOG_INFO, "bisect:   scan: the indices are not in a mirror (not readable here)");
		return;
	}
	for (i = 0; i < count; i++)
	{
		if (idx[i] == 0xffff) /* the Xbox's primitive-restart index */
		{
			resets++;
			continue;
		}
		if (idx[i] > hi)
			hi = idx[i];
		if (idx[i] < lo)
			lo = idx[i];
		if ((int32_t)idx[i] + draw->vertex_offset < 0)
			negative++;
	}
	at = snprintf(line, sizeof line, "bisect:   scan: %u indices, %u..%u, %u restart, %u negative", count, lo, hi,
		resets, negative);

	for (b = 0; b < draw->state.binding_count && b < VK_DRAW_STREAMS; b++)
	{
		uint32_t have = 0, received = 0;
		const unsigned char *base = host_vk_data_pointer(draw->vertex_buffers[b].id,
			draw->vertex_buffers[b].offset, 0, &have, &received);
		unsigned stride = draw->state.bindings[b].stride;
		unsigned instance_rate = draw->state.bindings[b].rate != 0;
		unsigned nan = 0, inf = 0, huge = 0, seen = 0;
		uint64_t need = instance_rate ? stride : (uint64_t)(hi + 1) * stride;

		if (!base || !stride)
		{
			at += snprintf(line + at, sizeof line - at, " | s%u %s", b, !base ? "not readable" : "no stride");
			continue;
		}
		for (i = 0; i < count; i++)
		{
			int64_t v = instance_rate ? 0 : (int64_t)idx[i] + draw->vertex_offset;
			uint64_t pos;
			const float *f;

			if (!instance_rate && (idx[i] == 0xffff || v < 0))
				continue;
			pos = (uint64_t)v * stride;
			if (pos + stride > have)
				continue;
			f = (const float *)(base + pos);
			seen++;
			if (isnan(f[0]) || isnan(f[1]) || isnan(f[2]))
				nan++;
			if (isinf(f[0]) || isinf(f[1]) || isinf(f[2]))
				inf++;
			if (fabsf(f[0]) > 1e6f || fabsf(f[1]) > 1e6f || fabsf(f[2]) > 1e6f)
				huge++;
		}
		at += snprintf(line + at, sizeof line - at,
			" | s%u %s stride %u need %llu have %u recv %u seen %u nan %u inf %u huge %u",
			b, instance_rate ? "inst" : "vert", stride, (unsigned long long)need, have, received, seen, nan, inf,
			huge);
	}
	host_log(HOST_LOG_INFO, line);
}

/* A substitute index buffer for one draw (debug.vk_index_substitute): the same count and vertex range,
 * with a pattern instead of the guest's indices (i % (max_index + 1)), so "the specific indices" can be
 * told from "the count/shape". One buffer a frame slot; the slot's fence has passed before it is
 * rewritten. */

static int substitute_ready(unsigned slot, unsigned count, uint32_t max_index, unsigned *repeats)
{
	VkDeviceSize size = (VkDeviceSize)count * sizeof(uint16_t);
	unsigned i;

	if (slot >= HOST_VK_FRAMES || !count || count > 65535 || max_index == 0xffff)
		return 0;
	if (!substitute_buffers[slot])
	{
		if (!host_vk_buffer_make(size, VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
			&substitute_buffers[slot], &substitute_memories[slot], (void **)&substitute_mapped[slot]))
			return 0;
	}
	for (i = 0; i < count; i++)
		substitute_mapped[slot][i] = (uint16_t)(i % (max_index + 1));
	*repeats = max_index + 1;
	return 1;
}

/* a marker inside a draw's own recording: where in the draw the GPU stopped */
void host_vk_bisect_here(VkCommandBuffer command, unsigned slot, const char *what)
{
	if (!host_vk_bisect_enabled() || slot >= HOST_VK_FRAMES || !bisect_armed[slot] || !bisect_pools[slot] ||
	    bisect_this_frame[slot] >= BISECT_QUERIES)
		return;
	host_logf(HOST_LOG_INFO, "bisect: frame %u slot %u mark %u %s", bisect_frames - 1, slot,
		bisect_this_frame[slot], what);
	vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, bisect_pools[slot], bisect_this_frame[slot]);
	bisect_this_frame[slot]++;
	bisect_all++;
}

/* the draw was recorded: its record in the log, then a timestamp after it */
void host_vk_bisect_after_draw(VkCommandBuffer command, const struct vk_command_draw *draw, unsigned slot)
{
	if (!host_vk_bisect_enabled() || slot >= HOST_VK_FRAMES || !bisect_armed[slot] || !bisect_pools[slot] ||
	    bisect_this_frame[slot] >= BISECT_QUERIES)
		return;
	host_logf(HOST_LOG_INFO, "bisect: frame %u slot %u draw %u count %u indexed %u vp %.0f,%.0f %.0fx%.0f "
		"vs %08x ps %08x", bisect_frames - 1, slot, bisect_this_frame[slot], draw->count, draw->indexed,
		draw->viewport[0], draw->viewport[1], draw->viewport[2], draw->viewport[3], draw->vertex_shader,
		draw->pixel_shader);
	{
		char line[700];
		int at = snprintf(line, sizeof line, "bisect:   ib %u+%u vb", draw->index_data.id,
			draw->index_data.offset);
		unsigned i;

		for (i = 0; i < draw->state.binding_count && i < VK_DRAW_STREAMS; i++)
			at += snprintf(line + at, sizeof line - at, " %u+%u", draw->vertex_buffers[i].id,
				draw->vertex_buffers[i].offset);
		at += snprintf(line + at, sizeof line - at, " tex");
		for (i = 0; i < VK_DRAW_TEXTURE_STAGES; i++)
			at += snprintf(line + at, sizeof line - at, " %u/%u/%u/%ux%u", draw->textures[i].kind,
				draw->textures[i].id, draw->textures[i].levels, draw->textures[i].width,
				draw->textures[i].height);
		at += snprintf(line + at, sizeof line - at, " target %ux%u depth %ux%u", B.color ? B.color->key.width : 0,
			B.color ? B.color->key.height : 0, B.depth ? B.depth->key.width : 0,
			B.depth ? B.depth->key.height : 0);
		host_log(HOST_LOG_INFO, line);
		if (draw->indexed)
		{
			uint32_t avail = 0;
			const uint16_t *idx = host_vk_mirror_data(draw->index_data.id, draw->index_data.offset,
				draw->count * 2, &avail);

			if (idx)
			{
				uint32_t i, lo = 0xffff, hi = 0;
				unsigned resets = 0;

				for (i = 0; i < draw->count; i++)
				{
					if (idx[i] < lo)
						lo = idx[i];
					/* 0xffff is the Xbox's primitive-restart index */
					if (idx[i] != 0xffff)
					{
						if (idx[i] > hi)
							hi = idx[i];
					}
					else
						resets++;
				}
				{
					unsigned a = draw->count > 5 ? 5 : draw->count - 1;
					unsigned b = draw->count > 7 ? 7 : draw->count - 1;

					host_logf(HOST_LOG_INFO, "bisect:   indices %u..%u of %u, %u restart, first %u %u %u %u %u %u",
						lo, hi, draw->count, resets, idx[0], idx[1], idx[2], idx[3], idx[a], idx[b]);
				}
			}
			else if (!(draw->index_data.id & VK_DATA_MIRROR))
				host_logf(HOST_LOG_INFO, "bisect:   indices in the frame ring (not readable here)");
		}
		if (draw->state.binding_count)
		{
			unsigned b;

			for (b = 0; b < draw->state.binding_count && b < VK_DRAW_STREAMS; b++)
			{
				uint32_t avail = 0;
				const float *v = host_vk_mirror_data(draw->vertex_buffers[b].id,
					draw->vertex_buffers[b].offset, 32, &avail);

				if (v)
					host_logf(HOST_LOG_INFO, "bisect:   stream %u stride %u first %g %g %g %g %g %g %g %g", b,
						draw->state.bindings[b].stride, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
			}
			{
				char attrs[400];
				int at = 0;
				unsigned a;

				for (a = 0; a < 8 && draw->state.attributes[a].format; a++)
					at += snprintf(attrs + at, sizeof attrs - at, " f%u/b%u/o%u", draw->state.attributes[a].format,
						draw->state.attributes[a].binding, draw->state.attributes[a].offset);
				host_logf(HOST_LOG_INFO, "bisect:   blend %u depth %u/%u/%u cull %u topo %u attrs%s",
					draw->state.blend_enable, draw->state.depth_test, draw->state.depth_write,
					draw->state.depth_compare_op, draw->state.cull_mode, draw->state.topology, attrs);
			}
		}
	}
	vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, bisect_pools[slot], bisect_this_frame[slot]);
	bisect_this_frame[slot]++;
	bisect_all++;
}

/* a mark after a command that is not a draw (a target, clear, upload, composite, visibility boundary...): the
command the GPU never finished is the one after the last completed mark */
void host_vk_bisect_command(unsigned type, unsigned size)
{
	unsigned slot = (unsigned)B.frame;
	VkCommandBuffer command;

	if (!host_vk_bisect_enabled() || slot >= HOST_VK_FRAMES || !bisect_armed[slot] || !bisect_pools[slot] ||
	    bisect_this_frame[slot] >= BISECT_QUERIES)
		return;
	command = host_vk_frame_command();
	host_logf(HOST_LOG_INFO, "bisect: frame %u slot %u mark %u command %u size %u", bisect_frames - 1, slot,
		bisect_this_frame[slot], type, size);
	vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, bisect_pools[slot], bisect_this_frame[slot]);
	bisect_this_frame[slot]++;
	bisect_all++;
}

/* a slot's fence timed out: which of its marks the GPU finished (an untouched timestamp is TIMESTAMP_NOT_READY) */
void host_vk_bisect_report(unsigned slot)
{
	static uint64_t values[BISECT_QUERIES];
	unsigned count, done = 0, index;

	if (!host_vk_bisect_enabled() || slot >= HOST_VK_FRAMES || !bisect_armed[slot] || !bisect_pools[slot])
		return;
	count = bisect_this_frame[slot];
	if (!count)
		return;
	memset(values, 0, sizeof(uint64_t) * count);
	if (vkGetQueryPoolResults(B.device, bisect_pools[slot], 0, count, sizeof(uint64_t) * count, values,
			sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_PARTIAL_BIT) != VK_SUCCESS)
	{
		host_logf(HOST_LOG_WARN, "bisect: cannot read the slot %u markers back", slot);
		return;
	}
	for (index = 0; index < count; index++)
	{
		if (values[index] != 0 && values[index] != ~0ull)
			done = index + 1;
	}
	host_logf(HOST_LOG_WARN, "bisect: frame %u slot %u: the GPU finished %u of %u marks (%u recorded in all frames); the "
		"command after mark %u is the one that hung", bisect_frames - 1, slot, done, count, bisect_all,
		done ? done - 1 : 0);
}

/* the draws' sections, as log_statistics's line: their shares of the draw work since the last call, then reset */
void host_vk_draw_section_statistics(char *text, size_t size)
{
	uint64_t total = section_pipeline + section_data + section_textures + section_descriptors + section_record;

	if (total)
		snprintf(text, size, "pipeline %.0f%%, data %.0f%%, textures %.0f%%, descriptors %.0f%%, record %.0f%%",
			100.0 * (double)section_pipeline / (double)total, 100.0 * (double)section_data / (double)total,
			100.0 * (double)section_textures / (double)total, 100.0 * (double)section_descriptors / (double)total,
			100.0 * (double)section_record / (double)total);
	else
		text[0] = 0;
	section_pipeline = section_data = section_textures = section_descriptors = section_record = 0;
}
