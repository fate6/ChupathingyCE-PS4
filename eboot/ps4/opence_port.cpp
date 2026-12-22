// The OpenCE port's hooks into the PS4 layer (port/): where the Vulkan window system's lines go, Zink's Vulkan entry
// point (the PS4 Mesa's frontends/ps4/ps4_gl.h), Mesa's settings, and the profiler hook the runtime calls for each
// new thread (this port has no profiler).
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../port/ps4_vk_wsi.h"

extern "C" void host_log(int priority, const char* text);  // port/ps4/host/host_main.c (the checkout)
extern "C" int sceKernelIsNeoMode(void);  // libkernel: 1 on a PS4 Pro

void opence::ps4::wsi_log(const char* line) {
    host_log(4, line);
}

extern "C" void* zink_ps4_vk_get_instance_proc_addr(void) {
    return opence::ps4::vk_get_instance_proc_addr();
}

extern "C" void ps4_profile_thread_begin() {}

// The crash log's guest part (port/ps4_crashlog.cpp): the guest's own report is in /data/OpenCE/opence.log (its
// fault handler, port/ps4/host/host_debug.c, writes it first).
extern "C" void ps4_crash_guest_info() {}

// Mesa's C++ refers to the GL context's thread-local pointer (a C __thread variable) through its C++ "TLS init"
// function, as a weak symbol nothing defines; create-fself takes an undefined symbol for an import from a system
// module and refuses the eboot. The variable needs no initialisation.
extern "C" void _ZTH23_mesa_glapi_tls_Context() {}

namespace {

// The port's switches, the convention the other ports share: /data/OpenCE/env.txt, one KEY=VALUE per
// line, '#' comments, CRLF tolerated. Read before Mesa starts, because Mesa reads its settings from
// the environment then, and caches them. The GPU identity follows the console: a PS4 Pro selects
// the canonical Neo model automatically unless env.txt overrides PS4_RASTER.
void apply_env_file(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return;
    char line[512], note[600];
    while (fgets(line, sizeof line, f)) {
        char* p = line;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p || *p == '#') continue;
        char* eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char* key = p;
        char* value = eq + 1;
        char* end = value + strlen(value);
        while (end > value && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) *--end = '\0';
        if (!*key) continue;
        setenv(key, value, 1);
        snprintf(note, sizeof note, "env: %s=%s", key, value);
        host_log(4, note);
    }
    fclose(f);
}

// Before main: Mesa reads its settings from the environment when it starts.
__attribute__((constructor(103))) void mesa_settings() {
    mkdir("/data/OpenCE", 0777);
    apply_env_file("/data/OpenCE/env.txt");
    if (!getenv("PS4_RASTER")) {
        if (sceKernelIsNeoMode() == 1) {
            setenv("PS4_RASTER", "9", 1);
            host_log(4, "radv: PS4 Pro detected, PS4_RASTER=9 (Neo model)");
        }
    }
    // the GPU code of every shader (RADV's) and Zink's pipelines, kept between runs: on this CPU a shader takes the
    // driver a good part of a second
    mkdir("/data/OpenCE", 0777);
    mkdir("/data/OpenCE/mesa", 0777);
    setenv("MESA_SHADER_CACHE_DIR", "/data/OpenCE/mesa", 0);
    setenv("MESA_DISK_CACHE_SINGLE_FILE", "1", 0);
    // Zink's own log next to ours
    setenv("MESA_LOG_FILE", "/data/OpenCE/mesa.log", 0);
    // Mesa's plain fprintf(stderr) diagnostics, the disk cache's hit/miss counts among them, never reached
    // MESA_LOG_FILE: give fd 2 a file of its own (a run's worth, rewritten each start)
    {
        int fd = open("/data/OpenCE/mesa.err.log", O_WRONLY | O_CREAT | O_TRUNC, 0666);

        if (fd >= 0) {
            dup2(fd, 2);
            close(fd);
        }
    }
}

}  // namespace
