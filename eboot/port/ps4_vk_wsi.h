// The swapchain uses the host's console screen size (host_screen_width/height in host.h):
// 1920x1080 on a base PS4, 3840x2160 on a PS4 Pro (overridable through /data/OpenCE/env.txt).
#pragma once

#include <cstdint>

namespace opence::ps4 {

// vkGetInstanceProcAddr of the statically linked RADV with the PS4 surface and swapchain (VK_EXT_headless_surface +
// VK_KHR_swapchain on VideoOut) added. A PFN_vkGetInstanceProcAddr.
void* vk_get_instance_proc_addr();

// Flips submitted so far (the first one hides the system's splash screen).
uint64_t vk_flips();

// Opens VideoOut and its flip event queue (once; the swapchain does it too). Call it early on the main thread, as SMW's
// boot screen does.
bool video_out_open();

// Where the WSI's lines go (defined by the app).
void wsi_log(const char* line);

}  // namespace opence::ps4
