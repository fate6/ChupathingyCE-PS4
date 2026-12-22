/*
HOST_VK_PRESENT.C

The Vulkan renderer's surface and swapchain (port/android/VULKAN.md, phase 2),
on the game's window: the surface is made with vkCreateAndroidSurfaceKHR on the
window's ANativeWindow (no SDL_Vulkan_* call: SDL would load the phone's driver
beside the chosen one), the swapchain's present mode is the one the game's
V-Sync settings ask for (host_vk_present_mode: FIFO, FIFO_RELAXED, IMMEDIATE or
MAILBOX, as the surface has them) with the surface's own images' count plus one, and a frame is shown by a letterboxed blit of the game's back
buffer into the acquired image.

Android destroys the window's ANativeWindow when the app goes to the background
and makes a new one on return; SDL's lifecycle events do not reach the game's
loop (phase 0), so the loss is found from what the calls return and from the
window's ANativeWindow changing. While there is no swapchain a frame's work is
still submitted (its fence and number move on) and nothing goes to the screen.
*/

#include "host.h"
#include "host_vk.h"

#if !defined(__ORBIS__)
#include <SDL3/SDL.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define B host_vkb

#define ACQUIRE_TIMEOUT_NS 1000000000ull
/* how often (in presented frames) the surface's size is looked at */
#define EXTENT_CHECK_FRAMES 60

static uint64_t now_ns(void)
{
	struct timespec time;

	clock_gettime(CLOCK_MONOTONIC, &time);
	return (uint64_t)time.tv_sec * 1000000000ull + (uint64_t)time.tv_nsec;
}

#if defined(__ORBIS__)
/* the console's surface: the WSI's headless one on VideoOut (port/ps4_vk_wsi.cpp),
which the instance carries as its own extension; the window is the screen */
int host_vk_surface_make(int quiet)
{
	VkHeadlessSurfaceCreateInfoEXT info = { VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT };
	PFN_vkCreateHeadlessSurfaceEXT create = (PFN_vkCreateHeadlessSurfaceEXT)
		host_vk.get_instance_proc(host_vk.instance, "vkCreateHeadlessSurfaceEXT");
	VkResult result;

	if (B.surface)
		return 1;
	if (!create)
	{
		if (!quiet)
			host_logf(HOST_LOG_ERROR, "vk: the instance has no vkCreateHeadlessSurfaceEXT");
		return 0;
	}
	result = create(host_vk.instance, &info, NULL, &B.surface);
	if (result != VK_SUCCESS)
	{
		B.surface = VK_NULL_HANDLE;
		if (!quiet)
			host_vk_check(result, "vkCreateHeadlessSurfaceEXT");
		return 0;
	}
	return 1;
}
#else
/* the window's ANativeWindow as it is now (a new one after the app was away), or NULL */
static void *native_window(void)
{
	if (!host_vk_window)
		return NULL;
	return SDL_GetPointerProperty(SDL_GetWindowProperties((SDL_Window *)host_vk_window),
		SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL);
}

int host_vk_surface_make(int quiet)
{
	VkAndroidSurfaceCreateInfoKHR info = { VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR };
	void *native = native_window();
	VkResult result;

	if (B.surface)
		return 1;
	if (!native)
		return 0;
	info.window = (struct ANativeWindow *)native;
	result = host_vk.vkCreateAndroidSurfaceKHR(host_vk.instance, &info, NULL, &B.surface);
	if (result != VK_SUCCESS)
	{
		B.surface = VK_NULL_HANDLE;
		if (!quiet)
			host_vk_check(result, "vkCreateAndroidSurfaceKHR");
		return 0;
	}
	B.native_window = native;
	return 1;
}
#endif

/* ---------- the swapchain */

static const char *transform_name(VkSurfaceTransformFlagBitsKHR transform)
{
	switch (transform)
	{
	case VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR: return "identity";
	case VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR: return "rotate_90";
	case VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR: return "rotate_180";
	case VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR: return "rotate_270";
	default: return "other";
	}
}

static void swapchain_destroy(struct host_vk_swapchain *chain)
{
	uint32_t index;

	for (index = 0; index < chain->count; index++)
	{
		if (chain->render_done[index])
			vkDestroySemaphore(B.device, chain->render_done[index], NULL);
		if (chain->views[index])
			vkDestroyImageView(B.device, chain->views[index], NULL);
	}
	if (chain->handle)
		vkDestroySwapchainKHR(B.device, chain->handle, NULL);
	memset(chain, 0, sizeof(*chain));
}

/* the size the surface says its images are: its current extent, or the window's pixels where the surface leaves
it to the swapchain */
static int surface_extent(const VkSurfaceCapabilitiesKHR *caps, VkExtent2D *extent)
{
	*extent = caps->currentExtent;
	if (extent->width == 0xffffffffu)
	{
#if defined(__ORBIS__)
		/* (the console's VideoOut mode) */
		extent->width = 1920;
		extent->height = 1080;
#else
		int width = 0, height = 0;

		if (host_vk_window)
			SDL_GetWindowSizeInPixels((SDL_Window *)host_vk_window, &width, &height);
		extent->width = (uint32_t)width;
		extent->height = (uint32_t)height;
#endif
	}
	return extent->width && extent->height;
}

/* the present mode for host_vk_present_mode, of those the surface has: with V-Sync FIFO (every surface has it), or
FIFO_RELAXED for adaptive (a late frame shown at once, with a tear), and without V-Sync IMMEDIATE, then MAILBOX, which
waits for no display either; FIFO where the surface has none of those */
static VkPresentModeKHR present_mode_choose(int wanted)
{
	VkPresentModeKHR modes[16];
	uint32_t count = 16, index, preference;
	const VkPresentModeKHR *order;
	uint32_t order_count;
	static const VkPresentModeKHR immediate[] = { VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR };
	static const VkPresentModeKHR adaptive[] = { VK_PRESENT_MODE_FIFO_RELAXED_KHR };

	if (wanted == HOST_VK_PRESENT_IMMEDIATE)
	{
		order = immediate;
		order_count = 2;
	}
	else if (wanted == HOST_VK_PRESENT_ADAPTIVE)
	{
		order = adaptive;
		order_count = 1;
	}
	else
		return VK_PRESENT_MODE_FIFO_KHR;
	if (!host_vk.vkGetPhysicalDeviceSurfacePresentModesKHR ||
		host_vk.vkGetPhysicalDeviceSurfacePresentModesKHR(host_vk.physical, B.surface, &count, modes) < 0)
		return VK_PRESENT_MODE_FIFO_KHR;
	for (preference = 0; preference < order_count; preference++)
	{
		for (index = 0; index < count; index++)
		{
			if (modes[index] == order[preference])
				return order[preference];
		}
	}
	return VK_PRESENT_MODE_FIFO_KHR;
}

static const char *present_mode_name(VkPresentModeKHR mode)
{
	return mode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "IMMEDIATE" : mode == VK_PRESENT_MODE_MAILBOX_KHR ? "MAILBOX" :
		mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR ? "FIFO_RELAXED" : "FIFO";
}

/* makes a swapchain for the surface as it is now: present_mode_choose's mode, the surface's own transform left to the compositor
(preTransform identity: Android turns the picture), the first of B8G8R8A8_UNORM or R8G8B8A8_UNORM it lists in the
sRGB-nonlinear colour space, one image more than the minimum. Returns 0 (and says why, unless quiet) if it cannot. */
static int swapchain_create(struct host_vk_swapchain *chain, VkSwapchainKHR old, int quiet, VkSurfaceTransformFlagBitsKHR *transform_out)
{
	VkSurfaceCapabilitiesKHR caps;
	VkSwapchainCreateInfoKHR info = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
	VkSurfaceFormatKHR formats[32];
	uint32_t format_count = 32, index, count;
	VkResult result;
	int chosen = -1;
	VkCompositeAlphaFlagBitsKHR alpha;
	VkExtent2D extent;
	VkFormatProperties properties;

	memset(chain, 0, sizeof(*chain));
	result = host_vk.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(host_vk.physical, B.surface, &caps);
	if (result == VK_ERROR_SURFACE_LOST_KHR)
	{
		host_vk_surface_lost("vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
		return 0;
	}
	if (result != VK_SUCCESS)
		return quiet ? 0 : host_vk_check(result, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
	result = host_vk.vkGetPhysicalDeviceSurfaceFormatsKHR(host_vk.physical, B.surface, &format_count, formats);
	if (result != VK_SUCCESS && result != VK_INCOMPLETE)
		return quiet ? 0 : host_vk_check(result, "vkGetPhysicalDeviceSurfaceFormatsKHR");
	for (index = 0; index < format_count && chosen < 0; index++)
	{
		if ((formats[index].format == VK_FORMAT_B8G8R8A8_UNORM || formats[index].format == VK_FORMAT_R8G8B8A8_UNORM) &&
			formats[index].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
			chosen = (int)index;
	}
	if (chosen < 0)
	{
		if (!quiet)
			host_logf(HOST_LOG_ERROR, "vk: the surface lists neither B8G8R8A8_UNORM nor R8G8B8A8_UNORM (sRGB nonlinear)");
		return 0;
	}
	if (!surface_extent(&caps, &extent))
	{
		if (!quiet)
			host_logf(HOST_LOG_WARN, "vk: the surface has no size yet");
		return 0;
	}
	if ((caps.supportedUsageFlags & (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) !=
		(VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
	{
		if (!quiet)
			host_logf(HOST_LOG_ERROR, "vk: the surface cannot take colour attachment and transfer destination usage");
		return 0;
	}
	/* the picture is blitted into the swapchain's images, so their format has to be a blit destination */
	host_vk.vkGetPhysicalDeviceFormatProperties(host_vk.physical, formats[chosen].format, &properties);
	if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT))
	{
		if (!quiet)
			host_logf(HOST_LOG_ERROR, "vk: the swapchain format %d is not a blit destination here", (int)formats[chosen].format);
		return 0;
	}
	count = caps.minImageCount + 1;
	if (caps.maxImageCount && count > caps.maxImageCount)
		count = caps.maxImageCount;
	/* opaque if the surface offers it, else the first of the others (this device's surface offers only inherit) */
	alpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR :
		(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) ? VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR :
		(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR) ? VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR :
		VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR;
	info.surface = B.surface;
	info.minImageCount = count;
	info.imageFormat = formats[chosen].format;
	info.imageColorSpace = formats[chosen].colorSpace;
	info.imageExtent = extent;
	info.imageArrayLayers = 1;
	info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	info.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ?
		VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
	info.compositeAlpha = alpha;
	chain->wanted_mode = host_vk_present_mode;
	chain->present_mode = present_mode_choose(chain->wanted_mode);
	info.presentMode = chain->present_mode;
	info.clipped = VK_TRUE;
	info.oldSwapchain = old;
	result = vkCreateSwapchainKHR(B.device, &info, NULL, &chain->handle);
	if (result == VK_ERROR_SURFACE_LOST_KHR || result == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR)
	{
		chain->handle = VK_NULL_HANDLE;
		host_vk_surface_lost("vkCreateSwapchainKHR");
		return 0;
	}
	if (result != VK_SUCCESS)
	{
		chain->handle = VK_NULL_HANDLE;
		return quiet ? 0 : host_vk_check(result, "vkCreateSwapchainKHR");
	}
	chain->format = info.imageFormat;
	chain->extent = info.imageExtent;
	count = HOST_VK_SWAPCHAIN_IMAGES;
	result = vkGetSwapchainImagesKHR(B.device, chain->handle, &count, chain->images);
	if (result != VK_SUCCESS && result != VK_INCOMPLETE)
	{
		host_vk_check(result, "vkGetSwapchainImagesKHR");
		swapchain_destroy(chain);
		return 0;
	}
	chain->count = count;
	for (index = 0; index < count; index++)
	{
		VkSemaphoreCreateInfo semaphore = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };

		if (!host_vk_check(vkCreateSemaphore(B.device, &semaphore, NULL, &chain->render_done[index]), "vkCreateSemaphore"))
		{
			/* the handle and the semaphores made so far */
			swapchain_destroy(chain);
			return 0;
		}
		{
			/* a view of the image for the present marker and the overlay drawn over it */
			VkImageViewCreateInfo view = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };

			view.image = chain->images[index];
			view.viewType = VK_IMAGE_VIEW_TYPE_2D;
			view.format = chain->format;
			view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			view.subresourceRange.levelCount = 1;
			view.subresourceRange.layerCount = 1;
			if (!host_vk_check(vkCreateImageView(B.device, &view, NULL, &chain->views[index]), "vkCreateImageView"))
			{
				swapchain_destroy(chain);
				return 0;
			}
		}
	}
	if (transform_out)
		*transform_out = info.preTransform;
	return 1;
}

/* the swapchain and the surface are gone: waits for the device, then destroys them */
static void present_teardown(void)
{
	if (B.device)
		vkDeviceWaitIdle(B.device);
	swapchain_destroy(&B.chain);
	if (B.surface)
		host_vk.vkDestroySurfaceKHR(host_vk.instance, B.surface, NULL);
	B.surface = VK_NULL_HANDLE;
	B.native_window = NULL;
	host_vk_presenting = 0;
}

/* the surface is gone (found by acquire, by present, or by the window's ANativeWindow changing): counted and
logged once, however many tries it takes to make another */
void host_vk_surface_lost(const char *where)
{
	if (!B.lost_at)
	{
		B.lost_at = now_ns();
		B.lost_attempts = 0;
		host_logf(HOST_LOG_INFO, "vk: the surface is lost (%s)", where);
		/* the app is going to the background, which Android may follow with the process's end */
		host_vk_pipeline_cache_save("the surface was lost");
	}
	present_teardown();
}

/* a swapchain, if there is none: on the surface there is, or on one made now. Logs the return from a loss once. */
static int ensure_swapchain(void)
{
	VkSurfaceTransformFlagBitsKHR transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
#if !defined(__ORBIS__)
	void *native = native_window();

	/* the window has a new ANativeWindow: the surface is on the old one */
	if (B.surface && native != B.native_window)
		host_vk_surface_lost(native ? "the window's ANativeWindow changed" : "the window has no ANativeWindow");
#endif
	if (B.chain.handle)
		return 1;
	if (B.lost_at)
		B.lost_attempts++;
	if (!B.surface && !host_vk_surface_make(1))
		return 0;
	if (!swapchain_create(&B.chain, VK_NULL_HANDLE, B.lost_at != 0, &transform))
		return 0;
	if (B.lost_at)
	{
		host_logf(HOST_LOG_INFO, "vk: the surface is back after %.1f ms, %u attempts: swapchain %ux%u, %u images, "
			"transform %s", (double)(now_ns() - B.lost_at) / 1e6, B.lost_attempts, B.chain.extent.width,
			B.chain.extent.height, B.chain.count, transform_name(transform));
		B.lost_at = 0;
	}
	else
	{
		host_logf(HOST_LOG_INFO, "vk: swapchain %ux%u, %u images, format %s, %s, preTransform %s", B.chain.extent.width,
			B.chain.extent.height, B.chain.count, B.chain.format == VK_FORMAT_B8G8R8A8_UNORM ? "B8G8R8A8_UNORM" :
			"R8G8B8A8_UNORM", present_mode_name(B.chain.present_mode), transform_name(transform));
	}
	return 1;
}

/* makes the swapchain again from the old one, with the device idle first; the reason and the time are logged */
static void swapchain_recreate(const char *reason)
{
	uint64_t start = now_ns();
	struct host_vk_swapchain made, retired;
	VkSurfaceTransformFlagBitsKHR transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
	int ok;

	vkDeviceWaitIdle(B.device);
	ok = swapchain_create(&made, B.chain.handle, 0, &transform);
	/* the old swapchain is retired by the new one's creation; the device is idle, so its images are not in use */
	/* (if the creation found the surface lost, host_vk_surface_lost has destroyed the old swapchain and the surface
	already, and B.chain is empty here) */
	retired = B.chain;
	memset(&B.chain, 0, sizeof(B.chain));
	swapchain_destroy(&retired);
	if (ok)
	{
		B.chain = made;
		B.counts.recreations++;
		host_logf(HOST_LOG_INFO, "vk: swapchain made again (%s): %ux%u, %u images, %s, %.2f ms", reason,
			B.chain.extent.width, B.chain.extent.height, B.chain.count, present_mode_name(B.chain.present_mode),
			(double)(now_ns() - start) / 1e6);
	}
	else
	{
		host_vk_presenting = 0;
		host_logf(HOST_LOG_WARN, "vk: the swapchain could not be made again (%s)", reason);
	}
}

/* does the surface's size differ from the swapchain's? Looked at when the driver says SUBOPTIMAL (Android says so
for the rotation of the display, which is not a reason to make the swapchain again) and every so often */
static void extent_check(void)
{
	VkSurfaceCapabilitiesKHR caps;
	VkExtent2D extent;
	VkResult result;

	result = host_vk.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(host_vk.physical, B.surface, &caps);
	if (result == VK_ERROR_SURFACE_LOST_KHR)
	{
		host_vk_surface_lost("vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
		return;
	}
	if (result != VK_SUCCESS || !surface_extent(&caps, &extent))
		return;
	if (extent.width != B.chain.extent.width || extent.height != B.chain.extent.height)
		swapchain_recreate("the surface's size changed");
}

/* ---------- the overlay (ui_overlay.c's quads over the presented picture)

The guest sends VK_COMMAND_OVERLAY before VK_COMMAND_PRESENT with ui_overlay.c's vertices
(its struct vertex: 44 bytes each) and the images it uploaded (atlas R8, icons RGBA stacked,
picture RGBA, medals RGBA premultiplied). At the present the quads are drawn over the
swapchain image after the blit, in a dynamic rendering with the overlay's shader (blending
as OpenGL's separate source-alpha one, no depth test or culling). */

struct overlay_push
{
	float cutouts[16];
	float output_encoding[4];
	float scale[2];
	float icon_count;
	float pad;
};

/* (ui_overlay.c's struct vertex) */
#define OVERLAY_VERTEX_BYTES 44

static const char overlay_vertex_source[] =
	"#version 450\n"
	"layout(location = 0) in vec2 a_position;\n"
	"layout(location = 1) in vec2 a_uv;\n"
	"layout(location = 2) in vec4 a_shape;\n"
	"layout(location = 3) in vec2 a_edge;\n"
	"layout(location = 4) in vec4 a_color;\n"
	"layout(push_constant) uniform OverlayPush { vec4 cutouts[4]; vec4 output_encoding; vec2 scale; float icon_count; float pad; } pc;\n"
	"layout(location = 0) out vec2 v_uv;\n"
	"layout(location = 1) out vec4 v_shape;\n"
	"layout(location = 2) out vec2 v_edge;\n"
	"layout(location = 3) out vec4 v_color;\n"
	"void main()\n"
	"{\n"
	"\tv_uv = a_uv;\n"
	"\tv_shape = a_shape;\n"
	"\tv_edge = a_edge;\n"
	"\tv_color = a_color;\n"
	"\tgl_Position = vec4(a_position * pc.scale - vec2(1.0, 1.0), 0.0, 1.0);\n"
	"}\n";

static const char overlay_fragment_source[] =
	"#version 450\n"
	"layout(location = 0) in vec2 v_uv;\n"
	"layout(location = 1) in vec4 v_shape;\n"
	"layout(location = 2) in vec2 v_edge;\n"
	"layout(location = 3) in vec4 v_color;\n"
	"layout(set = 0, binding = 0) uniform sampler2D atlas;\n"
	"layout(set = 0, binding = 1) uniform sampler2D icons;\n"
	"layout(set = 0, binding = 2) uniform sampler2D picture;\n"
	"layout(set = 0, binding = 3) uniform sampler2D medals;\n"
	"layout(push_constant) uniform OverlayPush { vec4 cutouts[4]; vec4 output_encoding; vec2 scale; float icon_count; float pad; } pc;\n"
	"layout(location = 0) out vec4 fragment_color;\n"
	"vec4 overlay_color()\n"
	"{\n"
	"\tfloat alpha;\n"
	"\tvec2 p = gl_FragCoord.xy;\n"
	"\tfor (int i = 0; i < 4; i++)\n"
	"\t\tif (p.x >= pc.cutouts[i].x && p.y >= pc.cutouts[i].y && p.x < pc.cutouts[i].z && p.y < pc.cutouts[i].w)\n"
	"\t\t\tdiscard;\n"
	"\tif (v_edge.x < -4.5)\n"
	"\t{\n"
	"\t\tvec4 texel = texture(medals, v_uv);\n"
	"\t\treturn vec4(texel.rgb / max(texel.a, 0.001), texel.a) * v_color;\n"
	"\t}\n"
	"\tif (v_edge.x < -2.5)\n"
	"\t\treturn texture(picture, v_uv) * v_color;\n"
	"\tif (v_edge.x < -1.5)\n"
	"\t{\n"
	"\t\tvec4 texel = texture(icons, vec2(v_uv.x, (v_uv.y + v_shape.x) / pc.icon_count));\n"
	"\t\treturn vec4(texel.rgb / max(texel.a, 0.001), texel.a) * v_color;\n"
	"\t}\n"
	"\tif (v_uv.x >= 0.0)\n"
	"\t\talpha = texture(atlas, v_uv).r;\n"
	"\telse\n"
	"\t{\n"
	"\t\tvec2 q = abs(v_shape.xy) - v_shape.zw + vec2(v_edge.x);\n"
	"\t\tfloat d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - v_edge.x;\n"
	"\t\talpha = clamp(0.5 - d, 0.0, 1.0);\n"
	"\t\tif (v_edge.y > 0.0)\n"
	"\t\t\talpha *= clamp(d + v_edge.y + 0.5, 0.0, 1.0);\n"
	"\t}\n"
	"\treturn vec4(v_color.rgb, v_color.a * alpha);\n"
	"}\n"
	"void main()\n"
	"{\n"
	"\tvec4 color = overlay_color();\n"
	"\tif (pc.output_encoding.x > 1.5)\n"
	"\t\tcolor.rgb = min(pow(max(color.rgb, vec3(0.0)), vec3(2.2)) * pc.output_encoding.z, vec3(pc.output_encoding.w)) * pc.output_encoding.y;\n"
	"\tfragment_color = color;\n"
	"}\n";

static struct
{
	int tried, init_ok, failed;
	VkFormat format;
	VkDescriptorSetLayout set_layout;
	VkPipelineLayout layout;
	VkPipeline pipeline;
	VkSampler sampler;
	VkDescriptorPool pool;
	VkDescriptorSet sets[HOST_VK_FRAMES];
	int pending;
	VkBuffer vertex_buffer;
	VkDeviceSize vertex_offset;
	uint32_t vertex_count;
	uint32_t textures[VK_OVERLAY_TEXTURES];
	float window_width, window_height, icon_count;
	float cutouts[4][4];
	float output_encoding[4];
} ov;

static VkShaderModule overlay_shader_module(const char *source, int fragment, const char *what)
{
	VkShaderModule module = VK_NULL_HANDLE;
	uint32_t *words = NULL;
	size_t count = 0;
	char message[2048];

	if (!host_vk_glslang_compile(source, fragment, &words, &count, message, sizeof(message)))
	{
		host_logf(HOST_LOG_ERROR, "vk: cannot compile the overlay %s: %s", what, message);
		return VK_NULL_HANDLE;
	}
	{
		VkShaderModuleCreateInfo info = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };

		info.codeSize = count * 4;
		info.pCode = words;
		if (!HOST_VK_CHECK(vkCreateShaderModule(B.device, &info, NULL, &module)))
			module = VK_NULL_HANDLE;
	}
	free(words);
	return module;
}

static int overlay_pipeline_make(VkFormat format)
{
	VkShaderModule vertex = overlay_shader_module(overlay_vertex_source, 0, "vertex shader");
	VkShaderModule fragment = overlay_shader_module(overlay_fragment_source, 1, "fragment shader");
	VkPipelineShaderStageCreateInfo stages[2] = { { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
		{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
	VkVertexInputBindingDescription binding;
	VkVertexInputAttributeDescription attributes[5];
	VkPipelineVertexInputStateCreateInfo vertex_input = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	VkPipelineInputAssemblyStateCreateInfo assembly = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
	VkPipelineViewportStateCreateInfo viewport = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
	VkPipelineRasterizationStateCreateInfo raster = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
	VkPipelineMultisampleStateCreateInfo multisample = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
	VkPipelineColorBlendAttachmentState blend_attachment;
	VkPipelineColorBlendStateCreateInfo blend = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
	VkDynamicState dynamic_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
	VkPipelineDynamicStateCreateInfo dynamic = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
	VkPipelineRenderingCreateInfo rendering = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
	VkGraphicsPipelineCreateInfo info = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
	VkPipeline pipeline = VK_NULL_HANDLE;

	memset(attributes, 0, sizeof(attributes));
	attributes[0].location = 0;
	attributes[0].binding = 0;
	attributes[0].format = VK_FORMAT_R32G32_SFLOAT;
	attributes[0].offset = 0;
	attributes[1].location = 1;
	attributes[1].binding = 0;
	attributes[1].format = VK_FORMAT_R32G32_SFLOAT;
	attributes[1].offset = 8;
	attributes[2].location = 2;
	attributes[2].binding = 0;
	attributes[2].format = VK_FORMAT_R32G32B32A32_SFLOAT;
	attributes[2].offset = 16;
	attributes[3].location = 3;
	attributes[3].binding = 0;
	attributes[3].format = VK_FORMAT_R32G32_SFLOAT;
	attributes[3].offset = 32;
	attributes[4].location = 4;
	attributes[4].binding = 0;
	attributes[4].format = VK_FORMAT_R8G8B8A8_UNORM;
	attributes[4].offset = 40;
	binding.binding = 0;
	binding.stride = OVERLAY_VERTEX_BYTES;
	binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = vertex;
	stages[0].pName = "main";
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = fragment;
	stages[1].pName = "main";
	vertex_input.vertexBindingDescriptionCount = 1;
	vertex_input.pVertexBindingDescriptions = &binding;
	vertex_input.vertexAttributeDescriptionCount = 5;
	vertex_input.pVertexAttributeDescriptions = attributes;
	assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	viewport.viewportCount = 1;
	viewport.scissorCount = 1;
	raster.polygonMode = VK_POLYGON_MODE_FILL;
	raster.cullMode = VK_CULL_MODE_NONE;
	raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	raster.lineWidth = 1.0f;
	multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	memset(&blend_attachment, 0, sizeof(blend_attachment));
	blend_attachment.blendEnable = VK_TRUE;
	blend_attachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
	blend_attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	blend_attachment.colorBlendOp = VK_BLEND_OP_ADD;
	blend_attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
	blend_attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	blend_attachment.alphaBlendOp = VK_BLEND_OP_ADD;
	blend_attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
		VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	blend.attachmentCount = 1;
	blend.pAttachments = &blend_attachment;
	dynamic.dynamicStateCount = 2;
	dynamic.pDynamicStates = dynamic_states;
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachmentFormats = &format;
	info.pNext = &rendering;
	info.stageCount = 2;
	info.pStages = stages;
	info.pVertexInputState = &vertex_input;
	info.pInputAssemblyState = &assembly;
	info.pViewportState = &viewport;
	info.pRasterizationState = &raster;
	info.pMultisampleState = &multisample;
	info.pColorBlendState = &blend;
	info.pDynamicState = &dynamic;
	info.layout = ov.layout;
	info.basePipelineIndex = -1;
	if (!HOST_VK_CHECK(vkCreateGraphicsPipelines(B.device, VK_NULL_HANDLE, 1, &info, NULL, &pipeline)))
		pipeline = VK_NULL_HANDLE;
	if (vertex)
		vkDestroyShaderModule(B.device, vertex, NULL);
	if (fragment)
		vkDestroyShaderModule(B.device, fragment, NULL);
	if (pipeline)
	{
		if (ov.pipeline)
			vkDestroyPipeline(B.device, ov.pipeline, NULL);
		ov.pipeline = pipeline;
		ov.format = format;
		return 1;
	}
	return 0;
}

static int overlay_init(void)
{
	if (ov.init_ok)
		return 1;
	if (ov.failed)
		return 0;
	if (!ov.tried)
	{
		VkDescriptorSetLayoutBinding bindings[4];
		VkDescriptorSetLayoutCreateInfo set_info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
		VkPushConstantRange range;
		VkPipelineLayoutCreateInfo layout_info = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
		VkSamplerCreateInfo sampler = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
		VkDescriptorPoolSize pool_size;
		VkDescriptorPoolCreateInfo pool_info = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
		VkDescriptorSetLayout layouts[HOST_VK_FRAMES];
		int index;

		ov.tried = 1;
		memset(bindings, 0, sizeof(bindings));
		for (index = 0; index < 4; index++)
		{
			bindings[index].binding = index;
			bindings[index].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			bindings[index].descriptorCount = 1;
			bindings[index].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		}
		set_info.bindingCount = 4;
		set_info.pBindings = bindings;
		if (!HOST_VK_CHECK(vkCreateDescriptorSetLayout(B.device, &set_info, NULL, &ov.set_layout)))
			goto fail;
		range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
		range.offset = 0;
		range.size = sizeof(struct overlay_push);
		layout_info.setLayoutCount = 1;
		layout_info.pSetLayouts = &ov.set_layout;
		layout_info.pushConstantRangeCount = 1;
		layout_info.pPushConstantRanges = &range;
		if (!HOST_VK_CHECK(vkCreatePipelineLayout(B.device, &layout_info, NULL, &ov.layout)))
			goto fail;
		sampler.magFilter = VK_FILTER_LINEAR;
		sampler.minFilter = VK_FILTER_LINEAR;
		sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
		sampler.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		sampler.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		sampler.maxLod = 0.0f;
		if (!HOST_VK_CHECK(vkCreateSampler(B.device, &sampler, NULL, &ov.sampler)))
			goto fail;
		pool_size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		pool_size.descriptorCount = 4 * HOST_VK_FRAMES;
		pool_info.maxSets = HOST_VK_FRAMES;
		pool_info.poolSizeCount = 1;
		pool_info.pPoolSizes = &pool_size;
		if (!HOST_VK_CHECK(vkCreateDescriptorPool(B.device, &pool_info, NULL, &ov.pool)))
			goto fail;
		for (index = 0; index < HOST_VK_FRAMES; index++)
			layouts[index] = ov.set_layout;
		{
			VkDescriptorSetAllocateInfo alloc = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };

			alloc.descriptorPool = ov.pool;
			alloc.descriptorSetCount = HOST_VK_FRAMES;
			alloc.pSetLayouts = layouts;
			if (!HOST_VK_CHECK(vkAllocateDescriptorSets(B.device, &alloc, ov.sets)))
				goto fail;
		}
	}
	ov.init_ok = 1;
	return 1;
fail:
	ov.failed = 1;
	host_logf(HOST_LOG_ERROR, "vk: the overlay's resources could not be made; the overlay is not drawn");
	return 0;
}

void host_vk_overlay_command(const struct vk_command_overlay *command)
{
	VkBuffer buffer;
	VkDeviceSize offset;
	uint32_t bytes;

	ov.pending = 0;
	if (!command->vertex_count || command->vertex_bytes != OVERLAY_VERTEX_BYTES)
		return;
	bytes = command->vertex_count * command->vertex_bytes;
	if (!host_vk_data_find(command->vertices.id, command->vertices.offset, bytes, &buffer, &offset))
		return;
	ov.vertex_buffer = buffer;
	ov.vertex_offset = offset;
	ov.vertex_count = command->vertex_count;
	memcpy(ov.textures, command->textures, sizeof(ov.textures));
	ov.window_width = command->window_width;
	ov.window_height = command->window_height;
	ov.icon_count = command->icon_count;
	memcpy(ov.cutouts, command->cutouts, sizeof(ov.cutouts));
	memcpy(ov.output_encoding, command->output_encoding, sizeof(ov.output_encoding));
	ov.pending = 1;
}

void host_vk_overlay_clear(void)
{
	ov.pending = 0;
}

static void overlay_draw(VkCommandBuffer command, uint32_t image_index, VkImageLayout *layout)
{
	struct host_vk_image *images[4];
	const uint32_t ids[4] = { ov.textures[0], ov.textures[1], ov.textures[2], ov.textures[4] };
	VkDescriptorImageInfo image_infos[4];
	VkWriteDescriptorSet writes[4];
	VkDescriptorSet set;
	VkRenderingAttachmentInfo attachment = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
	VkRenderingInfo rendering = { VK_STRUCTURE_TYPE_RENDERING_INFO };
	VkViewport viewport;
	VkRect2D scissor;
	struct overlay_push push;
	VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	int index;

	if (!ov.pending || !ov.vertex_count || !B.chain.handle || image_index >= B.chain.count || !B.chain.views[image_index])
		return;
	if (!overlay_init())
		return;
	if (!ov.pipeline || ov.format != B.chain.format)
	{
		if (!overlay_pipeline_make(B.chain.format))
		{
			ov.failed = 1;
			host_logf(HOST_LOG_ERROR, "vk: the overlay's pipeline could not be made; the overlay is not drawn");
			return;
		}
	}
	for (index = 0; index < 4; index++)
	{
		images[index] = host_vk_image_get(ids[index]);
		if (!images[index] || !images[index]->view || images[index]->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
			return;
	}
	if (*layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
	{
		barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
		barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		barrier.oldLayout = *layout;
		barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.image = B.chain.images[image_index];
		barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		barrier.subresourceRange.levelCount = 1;
		barrier.subresourceRange.layerCount = 1;
		vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL,
			0, NULL, 1, &barrier);
		*layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	}
	set = ov.sets[B.frame];
	memset(writes, 0, sizeof(writes));
	for (index = 0; index < 4; index++)
	{
		image_infos[index].sampler = ov.sampler;
		image_infos[index].imageView = images[index]->view;
		image_infos[index].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		writes[index].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[index].dstSet = set;
		writes[index].dstBinding = (uint32_t)index;
		writes[index].descriptorCount = 1;
		writes[index].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		writes[index].pImageInfo = &image_infos[index];
	}
	vkUpdateDescriptorSets(B.device, 4, writes, 0, NULL);
	attachment.imageView = B.chain.views[image_index];
	attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	rendering.renderArea.offset.x = 0;
	rendering.renderArea.offset.y = 0;
	rendering.renderArea.extent = B.chain.extent;
	rendering.layerCount = 1;
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachments = &attachment;
	host_vk_cmd_begin_rendering(command, &rendering);
	vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, ov.pipeline);
	vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, ov.layout, 0, 1, &set, 0, NULL);
	memset(&push, 0, sizeof(push));
	memcpy(push.cutouts, ov.cutouts, sizeof(push.cutouts));
	memcpy(push.output_encoding, ov.output_encoding, sizeof(push.output_encoding));
	push.scale[0] = 2.0f / ov.window_width;
	push.scale[1] = 2.0f / ov.window_height;
	push.icon_count = ov.icon_count;
	vkCmdPushConstants(command, ov.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
		sizeof(push), &push);
	viewport.x = 0.0f;
	viewport.y = 0.0f;
	viewport.width = (float)B.chain.extent.width;
	viewport.height = (float)B.chain.extent.height;
	viewport.minDepth = 0.0f;
	viewport.maxDepth = 1.0f;
	vkCmdSetViewport(command, 0, 1, &viewport);
	scissor.offset.x = 0;
	scissor.offset.y = 0;
	scissor.extent = B.chain.extent;
	vkCmdSetScissor(command, 0, 1, &scissor);
	vkCmdBindVertexBuffers(command, 0, 1, &ov.vertex_buffer, &ov.vertex_offset);
	vkCmdDraw(command, ov.vertex_count, 1, 0, 0);
	host_vk_cmd_end_rendering(command);
}

/* ---------- presenting */

static int present_blank;
/* the loading screen's picture for the next record, an image the game made */
static uint32_t present_picture, present_picture_width, present_picture_height;

void host_vk_present_blank(int blank)
{
	present_blank = blank;
}

void host_vk_present_picture(uint32_t id, uint32_t width, uint32_t height)
{
	present_picture = id;
	present_picture_width = width;
	present_picture_height = height;
}

uint32_t host_vk_present_record(VkCommandBuffer command, struct host_vk_target *back_buffer)
{
	static unsigned frames_since_check;
	VkResult result;
	uint32_t index = 0;
	struct host_vk_frame *frame = &B.frames[B.frame];
	VkImage image;
	VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	VkImageBlit blit;
	int attempt, acquired = 0;
	int64_t width, height, x, y;
	struct host_vk_image *picture;
	VkImage source_image;
	uint32_t source_width, source_height;

	/* (the loading screen's picture, or the back buffer) */
	picture = present_picture ? host_vk_image_get(present_picture) : NULL;
	if (present_picture && !picture)
		present_blank = 1;
	present_picture = 0;
	present_picture_width = present_picture_height = 0;

	if (!ensure_swapchain())
	{
		host_vk_presenting = 0;
		return UINT32_MAX;
	}
	if (++frames_since_check >= EXTENT_CHECK_FRAMES)
	{
		frames_since_check = 0;
		extent_check();
		if (!B.chain.handle)
			return UINT32_MAX;
	}
	/* (V-Sync or the present mode changed in Settings: the swapchain follows) */
	if (B.chain.wanted_mode != host_vk_present_mode)
	{
		swapchain_recreate("the present mode changed");
		if (!B.chain.handle)
			return UINT32_MAX;
	}
	for (attempt = 0; attempt < 2 && !acquired; attempt++)
	{
		result = vkAcquireNextImageKHR(B.device, B.chain.handle, ACQUIRE_TIMEOUT_NS, frame->acquired, VK_NULL_HANDLE, &index);
		if (result == VK_SUCCESS)
		{
			acquired = 1;
		}
		else if (result == VK_SUBOPTIMAL_KHR)
		{
			/* the image is acquired and its semaphore signalled: it is used; the size is looked at after the present */
			acquired = 1;
			frames_since_check = EXTENT_CHECK_FRAMES;
		}
		else if (result == VK_ERROR_OUT_OF_DATE_KHR)
		{
			swapchain_recreate("out of date");
			if (!B.chain.handle)
				return UINT32_MAX;
		}
		else if (result == VK_ERROR_SURFACE_LOST_KHR)
		{
			host_vk_surface_lost("vkAcquireNextImageKHR");
			return UINT32_MAX;
		}
		else if (result == VK_TIMEOUT || result == VK_NOT_READY)
		{
			/* with the app away nothing frees an image: the surface is as good as lost */
			host_vk_surface_lost("vkAcquireNextImageKHR timed out");
			return UINT32_MAX;
		}
		else
		{
			host_vk_check(result, "vkAcquireNextImageKHR");
			return UINT32_MAX;
		}
	}
	if (!acquired)
		return UINT32_MAX;
	image = B.chain.images[index];

	/* the back buffer (or the loading screen's picture) is read by the blit; the image is cleared black (the bars) and
	the picture blitted into it, the letterbox as d3d8_gl.c's Present works it out: the window's width, or its height,
	whichever the picture's shape fits */
	if (picture)
	{
		source_image = picture->image;
		source_width = picture->width;
		source_height = picture->height;
		host_vk_image_transfer_source(command, picture);
	}
	else
	{
		source_width = back_buffer->key.pixel_width;
		source_height = back_buffer->key.pixel_height;
		if (back_buffer->samples > 1)
		{
			host_vk_target_resolve(command, back_buffer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
			source_image = back_buffer->resolve_image;
		}
		else
		{
			source_image = back_buffer->image;
			host_vk_target_transition(command, back_buffer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		}
	}
	barrier.srcAccessMask = 0;
	barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = image;
	barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	barrier.subresourceRange.levelCount = 1;
	barrier.subresourceRange.layerCount = 1;
	vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL,
		1, &barrier);
	{
		VkClearColorValue black = { { 0.0f, 0.0f, 0.0f, 1.0f } };
		VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

		vkCmdClearColorImage(command, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
	}
	/* (the clear is a transfer write and the blit another: a barrier between them) */
	{
		VkMemoryBarrier memory = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };

		memory.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		memory.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
		vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &memory, 0, NULL,
			0, NULL);
	}
	width = B.chain.extent.width;
	height = width * (int64_t)source_height / (int64_t)source_width;
	if (height > (int64_t)B.chain.extent.height)
	{
		height = B.chain.extent.height;
		width = height * (int64_t)source_width / (int64_t)source_height;
	}
	x = ((int64_t)B.chain.extent.width - width) / 2;
	y = ((int64_t)B.chain.extent.height - height) / 2;
	if (width > 0 && height > 0 && !present_blank)
	{
		memset(&blit, 0, sizeof(blit));
		blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		blit.srcSubresource.layerCount = 1;
		blit.srcOffsets[1].x = (int32_t)source_width;
		blit.srcOffsets[1].y = (int32_t)source_height;
		blit.srcOffsets[1].z = 1;
		blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		blit.dstSubresource.layerCount = 1;
		blit.dstOffsets[0].x = (int32_t)x;
		blit.dstOffsets[0].y = (int32_t)y;
		blit.dstOffsets[1].x = (int32_t)(x + width);
		blit.dstOffsets[1].y = (int32_t)(y + height);
		blit.dstOffsets[1].z = 1;
		vkCmdBlitImage(command, source_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, B.blit_filter);
	}
	if (host_vk_present_marker && width > 0 && height > 0 && B.chain.views[index])
	{
		/* a red square at the picture's top left and a green one at its top right, so that a screenshot shows
		which way up the picture is and where its corners land. vkCmdClearColorImage clears whole subresources only,
		so the squares are cleared by vkCmdClearAttachments in a rendering on the swapchain image. */
		VkRenderingAttachmentInfo attachment = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
		VkRenderingInfo rendering = { VK_STRUCTURE_TYPE_RENDERING_INFO };
		VkClearAttachment clear;
		VkClearRect rect;
		uint32_t size = (uint32_t)(width / 16 > 16 ? width / 16 : 16);
		int square;

		if (size > (uint32_t)height)
			size = (uint32_t)height;
		barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
		barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
			NULL, 1, &barrier);
		attachment.imageView = B.chain.views[index];
		attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		rendering.renderArea.extent = B.chain.extent;
		rendering.layerCount = 1;
		rendering.colorAttachmentCount = 1;
		rendering.pColorAttachments = &attachment;
		host_vk_cmd_begin_rendering(command, &rendering);
		memset(&clear, 0, sizeof(clear));
		clear.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		memset(&rect, 0, sizeof(rect));
		rect.layerCount = 1;
		rect.rect.extent.width = size;
		rect.rect.extent.height = size;
		rect.rect.offset.y = (int32_t)y;
		for (square = 0; square < 2; square++)
		{
			clear.clearValue.color.float32[0] = square == 0 ? 1.0f : 0.0f;
			clear.clearValue.color.float32[1] = square == 0 ? 0.0f : 1.0f;
			clear.clearValue.color.float32[3] = 1.0f;
			rect.rect.offset.x = square == 0 ? (int32_t)x : (int32_t)(x + width - size);
			vkCmdClearAttachments(command, 1, &clear, 1, &rect);
		}
		host_vk_cmd_end_rendering(command);
	}
	{
		VkImageLayout layout = host_vk_present_marker && width > 0 && height > 0 && B.chain.views[index] ?
			VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

		if (width > 0 && height > 0 && !present_blank)
			overlay_draw(command, index, &layout);
		barrier.oldLayout = layout;
		barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
		barrier.dstAccessMask = 0;
		barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
		vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL,
			0, NULL, 1, &barrier);
	}
	return index;
}

void host_vk_present_queue(uint32_t image_index)
{
	VkPresentInfoKHR present = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
	VkResult result;
	static int first = 1;

	present.waitSemaphoreCount = 1;
	present.pWaitSemaphores = &B.chain.render_done[image_index];
	present.swapchainCount = 1;
	present.pSwapchains = &B.chain.handle;
	present.pImageIndices = &image_index;
	result = vkQueuePresentKHR(B.queue, &present);
	if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR)
	{
		if (first)
			host_logf(HOST_LOG_INFO, "vk: first frame presented");
		first = 0;
		host_vk_presenting = 1;
		if (result == VK_SUBOPTIMAL_KHR)
			extent_check();
	}
	else if (result == VK_ERROR_OUT_OF_DATE_KHR)
	{
		swapchain_recreate("out of date");
	}
	else if (result == VK_ERROR_SURFACE_LOST_KHR)
	{
		host_vk_surface_lost("vkQueuePresentKHR");
	}
	else
	{
		host_vk_check(result, "vkQueuePresentKHR");
		host_vk_presenting = 0;
	}
}
