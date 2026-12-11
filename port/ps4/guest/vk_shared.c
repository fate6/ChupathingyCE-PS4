/*
VK_SHARED.C

The Vulkan renderer's settings the game keeps for itself in a build where the
game and the backend are one library (the Android app). Here the backend is
the eboot and the game is the guest image, so each keeps its own: this file is
the guest's copy (the same variables host_vk_render.c defines in the eboot).
host_renderer_vulkan is the switch sdl_platform.c sets; host_vk_window is the
game's window, set by d3d8_vk.inl.

The settings the backend must see (present mode, the debug toggles) are not
variables here: host_vk_api.h's host_vk_set_* carry them to the eboot
(host_vk_ps4.c).
*/

int host_renderer_vulkan;
void *host_vk_window;
