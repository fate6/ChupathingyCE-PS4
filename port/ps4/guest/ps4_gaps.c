/*
PS4_GAPS.C

The desktop units' functions a console build does without, which the game's
shared code still calls: the ray-traced lighting's backend (Modern Lighting's
RT, a Vulkan path posix_modern_lighting_rt.c), the self-updater
(posix_update.c), and the crash reports (posix_crash.c). Each answers as the
game does with that part away: no rays, no update, no report. The Switch's
game_console_gaps.c answers a console's other gaps the same way.

fegetenv and fesetenv are here too: msvc_crt.c's _control87 keeps the
floating point environment, and the guest's libc has no fenv subset.
*/

#include <stdio.h>

#include <fenv.h>

#include "crash_report.h"
#include "modern_lighting.h"
#include "update.h"
#include "about.h"
#include "../../linux/game/mcc_workshop.h"

/* ---------- the ray-traced lighting: not on this console */

int ml_rt_ready(void)
{
	return 0;
}

void ml_rt_world(unsigned int world)
{
	(void)world;
}

int ml_rt_level_begin(const void *key)
{
	(void)key;
	return -1;
}

void ml_rt_level_material(const void *vertices, int vertex_count, int vertex_stride, const unsigned short *triangles,
	int triangle_count, int texture, const float scale[2])
{
	(void)vertices;
	(void)vertex_count;
	(void)vertex_stride;
	(void)triangles;
	(void)triangle_count;
	(void)texture;
	(void)scale;
}

int ml_rt_level_end(void)
{
	return 0;
}

int ml_rt_texture_find(const void *key)
{
	(void)key;
	return -1;
}

int ml_rt_part(const void *key, const void *vertices, int vertex_count, int kind, const unsigned short *indices,
	int index_count, int strip)
{
	(void)key;
	(void)vertices;
	(void)vertex_count;
	(void)kind;
	(void)indices;
	(void)index_count;
	(void)strip;
	return -1;
}

void ml_rt_object(int slot, int key, const struct ml_rt_part_use *parts, int part_count, const float *matrices,
	int node_count, unsigned int custom, unsigned int mask)
{
	(void)slot;
	(void)key;
	(void)parts;
	(void)part_count;
	(void)matrices;
	(void)node_count;
	(void)custom;
	(void)mask;
}

int ml_rt_static_mesh(const void *key, const float *positions, int vertex_count, const unsigned int *indices,
	int triangle_count)
{
	(void)key;
	(void)positions;
	(void)vertex_count;
	(void)indices;
	(void)triangle_count;
	return -1;
}

int ml_rt_mesh_find(const void *key)
{
	(void)key;
	return -1;
}

int ml_rt_mesh_add(const void *key, const float *positions, int vertex_count, const unsigned int *indices,
	int triangle_count)
{
	(void)key;
	(void)positions;
	(void)vertex_count;
	(void)indices;
	(void)triangle_count;
	return -1;
}

void ml_rt_instances_begin(void)
{
}

void ml_rt_instance(int mesh, const float transform[12], unsigned int custom, unsigned int mask)
{
	(void)mesh;
	(void)transform;
	(void)custom;
	(void)mask;
}

/* ---------- the self-updater: the console's package is installed whole */

int update_download(const char *url, const char *path, unsigned long long maximum, update_progress_proc progress,
	void *context, char *error, int error_size)
{
	(void)url;
	(void)path;
	(void)maximum;
	(void)progress;
	(void)context;
	if (error && error_size > 0)
		error[0] = 0;
	return 0;
}

int update_executable_path(char *path, int size)
{
	if (path && size > 0)
		path[0] = 0;
	return 0;
}

int update_appimage_path(char *path, int size)
{
	return update_executable_path(path, size);
}

int update_replace_file(const char *path, const char *new_path, const char *old_path)
{
	(void)path;
	(void)new_path;
	(void)old_path;
	return 0;
}

int update_make_executable(const char *path)
{
	(void)path;
	return 0;
}

void update_delete_file(const char *path)
{
	(void)path;
}

int update_make_directory(const char *path)
{
	(void)path;
	return 0;
}

int update_launch(const char *path)
{
	(void)path;
	return 0;
}

int update_launch_with(const char *path, const char *argument)
{
	(void)path;
	(void)argument;
	return 0;
}

int update_start_in_place_with(const char *path, const char *argument)
{
	(void)path;
	(void)argument;
	return 0;
}

int update_can_start(const char *path, char *reason, int reason_size)
{
	(void)path;
	if (reason && reason_size > 0)
		snprintf(reason, (size_t)reason_size, "the console's package is installed whole");
	return 0;
}

int update_start_in_place(const char *path)
{
	(void)path;
	return 0;
}

int updater_restart_allowed(void)
{
	return 0;
}

/* ---------- the Guide's About page: this console keeps the game menu's About */

void about_reset(struct about_view *view)
{
	(void)view;
}

int about_input(struct about_view *view, int input)
{
	(void)view;
	(void)input;
	return 0;
}

void about_render(struct about_view *view, float left, float top, float right, float bottom)
{
	(void)view;
	(void)left;
	(void)top;
	(void)right;
	(void)bottom;
}

const char *about_a_word(const struct about_view *view)
{
	(void)view;
	return NULL;
}

/* ---------- the game list's Steam Workshop extras: no MCC on this console */

int mcc_workshop_listing(char const name[128], struct mcc_workshop_item *item)
{
	(void)name;
	if (item)
	{
		item->id[0] = 0;
		item->title[0] = 0;
	}
	return 0;
}

int mcc_workshop_map_title(char const *level, wchar_t const *catalog_name, char const *item_title, char *title,
	unsigned size)
{
	(void)level;
	(void)catalog_name;
	(void)item_title;
	(void)title;
	(void)size;
	return 0;
}

/* (the dedicated server's Steam link: no Steam on this console) */
int steam_link_progress(const char *id_text, unsigned long long *done, unsigned long long *total, char *error,
	int error_size)
{
	(void)id_text;
	(void)error;
	(void)error_size;
	if (done)
		*done = 0;
	if (total)
		*total = 0;
	return 0;
}

/* ---------- the desktop's crash reports: the PS4's crashes are the host's */

int posix_crash_install(const char *folder, const char *log_path, const char *old_folder, const char *old_log_path)
{
	(void)folder;
	(void)log_path;
	(void)old_folder;
	(void)old_log_path;
	return 0;
}

int posix_crash_pending(void)
{
	return 0;
}

void posix_crash_send(void)
{
}

void posix_crash_discard(void)
{
}

/* ---------- the console's own display of a path

missing_maps_screen.c calls this hook when the port has one (it is weak
there); the PS4's menus show the path as it is. */

void console_path_shown(const char *path, char *shown, unsigned long size)
{
	snprintf(shown, (size_t)size, "%s", path ? path : "");
}

/* ---------- the floating point environment (msvc_crt.c's _control87) */

int fegetenv(fenv_t *environment)
{
	(void)environment;
	return 0;
}

int fesetenv(const fenv_t *environment)
{
	(void)environment;
	return 0;
}
