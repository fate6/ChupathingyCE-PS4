/*
HOST_VK_PS4.C

The Vulkan backend's platform openings on the PS4 (port/android/host/
host_vk*.c): the driver is the RADV linked into the eboot (opence-kit-mesa,
the PS4 winsys in port/mesa), reached through the WSI's own loader rather than
a library loaded at run time; and the settings the game sets in its own image
(present mode, the debug toggles) arrive through host_vk_set_* (host_vk_api.h).

The surface is the headless one the WSI adds on VideoOut (port/ps4_vk_wsi.cpp),
made in host_vk_present.c; the swapchain's images are registered as VideoOut
buffers there.
*/

#include "host.h"
#include "host_vk_driver.h"

extern PFN_vkGetInstanceProcAddr dxvk_ps4_vk_get_instance_proc_addr(void);
/* host_vk_render.c's, the backend's own copies */
extern int host_vk_present_marker;
extern int host_vk_self_test;
extern int host_vk_present_mode;
extern int host_vk_async_pipelines;

PFN_vkGetInstanceProcAddr host_vk_driver_open(const char *setting, char *description, size_t size)
{
	(void)setting;
	if (description && size)
		snprintf(description, size, "the console's Vulkan (RADV on the PS4 GPU, port/ps4_vk_wsi.cpp)");
	return dxvk_ps4_vk_get_instance_proc_addr();
}

int host_vk_driver_verify(char *text, size_t size)
{
	(void)text;
	(void)size;
	return 1;
}

void *host_vk_driver_library(void)
{
	return NULL;
}

uint32_t host_vk_driver_name(char *out, uint32_t size)
{
	if (out && size)
		out[0] = 0;
	return 0;
}

void host_vk_set_present_mode(int mode)
{
	host_vk_present_mode = mode;
}

void host_vk_set_debug(int marker, int self_test)
{
	host_vk_present_marker = marker;
	host_vk_self_test = self_test;
}

void host_vk_set_async(int async)
{
	host_vk_async_pipelines = async;
}
