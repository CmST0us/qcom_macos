// SPDX-License-Identifier: GPL-2.0-or-later
// One unprivileged local renderer per Metal device. The worker only accepts
// commands from its assigned IOAccelerator channel. Paths are fixed at build.
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/mman.h>
#include "qcom_macos_render_channel.h"
#include "render_worker.inc"

#ifndef QCOM_MACOS_RENDER_CONTENTS
#define QCOM_MACOS_RENDER_CONTENTS "/Library/GPUBundles/XnuCpuMetal.bundle/Contents"
#endif
#define QCOM_MACOS_FRAMEWORKS QCOM_MACOS_RENDER_CONTENTS "/Frameworks/"
#define QCOM_MACOS_RENDERD QCOM_MACOS_RENDER_CONTENTS "/Helpers/QcomMacosRender"

static Xm2vDevice *open_renderer(void) {
#if QCOM_MACOS_TURNIP
    void *driver = dlopen(QCOM_MACOS_FRAMEWORKS "libvulkan_freedreno.dylib", RTLD_NOW | RTLD_LOCAL);
#else
    // Mirror Mesa's os_jit_allowed probe to distinguish a refused JIT
    // allocation from a real Vulkan device or host allocation failure.
    size_t page = (size_t)getpagesize();
    void *probe = mmap(NULL, page, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (probe == MAP_FAILED) {
        os_log_error(OS_LOG_DEFAULT, "Q8B renderer: MAP_JIT errno=%d", errno);
    } else {
        munmap(probe, page);
        os_log(OS_LOG_DEFAULT, "Q8B renderer: Mesa JIT mapping available");
    }
    void *driver = dlopen(QCOM_MACOS_FRAMEWORKS "libvulkan_lvp.dylib", RTLD_NOW | RTLD_LOCAL);
#endif
    if (!driver) {
        os_log_error(OS_LOG_DEFAULT, "Q8B renderer: driver failed %{public}s", dlerror());
        return NULL;
    }
    int32_t (*negotiate)(uint32_t *) = dlsym(driver, "vk_icdNegotiateLoaderICDInterfaceVersion");
    void *get_instance = dlsym(driver, "vk_icdGetInstanceProcAddr");
    uint32_t version = 7;
    if (!negotiate || negotiate(&version) || version < 7 || !get_instance) return NULL;
    const char *cache = getenv("MESA_SHADER_CACHE_DIR");
    Xm2vDevice *device = xm2v_device_open_direct(QCOM_MACOS_FRAMEWORKS "libvulkan.1.dylib", get_instance, NULL, cache);
    if (!device && cache) {
        os_log_error(OS_LOG_DEFAULT, "Q8B renderer: retrying without the shared shader cache");
        device = xm2v_device_open_direct(QCOM_MACOS_FRAMEWORKS "libvulkan.1.dylib", get_instance, NULL, NULL);
    }
    if (device) {
        os_log(OS_LOG_DEFAULT, "Q8B renderer: device ready pid=%d", getpid());
    } else {
        os_log_error(OS_LOG_DEFAULT, "Q8B renderer: initialization failed %{public}s", xm2v_last_error());
    }
    return device;
}

#ifndef QCOM_MACOS_RENDER_HOST_TEST
static volatile sig_atomic_t g_stopping;

static void on_sigterm(int sig) {
    (void)sig;
    g_stopping = 1;
}

static int supervise(void) {
    if (geteuid() == 0) return 1;
    // During launchd shutdown, keep active workers alive until WindowServer
    // and other Metal clients disconnect so WindowServer does not lose its
    // renderer mid-teardown.
    signal(SIGTERM, on_sigterm);
    io_connect_t manager;
    if (render_open(kRenderManager, &manager) != KERN_SUCCESS) {
        os_log_error(OS_LOG_DEFAULT, "Q8B renderer: manager open failed");
        return 1;
    }
    os_log(OS_LOG_DEFAULT, "Q8B renderer: manager active uid=%d", getuid());
    // Only the RAM trial job opts in. The manager creates one private directory
    // for its workers. Mesa places its own database in a subdirectory.
    char cache_env[] = "MESA_SHADER_CACHE_DIR=/private/var/tmp/q8b-render.XXXXXX";
    const char *request = getenv("QCOM_MACOS_TRIAL_CACHE");
    bool cache = request && !strcmp(request, "1") && mkdtemp(cache_env + sizeof("MESA_SHADER_CACHE_DIR=") - 1);
    char *env[] = {
        "PATH=/usr/bin:/bin", "LP_NUM_THREADS=3", "MESA_SHADER_CACHE_MAX_SIZE=64M",
        "XNU_CPU_METAL_CACHE_MAX_MB=32", cache ? "MESA_SHADER_CACHE_DISABLE=false" : "MESA_SHADER_CACHE_DISABLE=true",
        cache ? cache_env : NULL, NULL
    };
    unsigned active = 0;
    uint64_t pending;
    while (render_query(manager, 1, &pending)) {
        int status;
        pid_t exited;
        while ((exited = waitpid(-1, &status, WNOHANG)) > 0) {
            if (active) --active;
            if (status) os_log_error(OS_LOG_DEFAULT, "Q8B renderer: worker %d exit=%#x", exited, status);
        }
        if (g_stopping) {
            if (!active) {
                IOServiceClose(manager);
                return 0;
            }
            usleep(25000);
            continue;
        }
        if (pending && active < 32) {
            pid_t child;
            char *argv[] = {QCOM_MACOS_RENDERD, "--worker", NULL};
            int rc = posix_spawn(&child, argv[0], NULL, NULL, argv, env);
            if (rc) {
                os_log_error(OS_LOG_DEFAULT, "Q8B renderer: posix_spawn failed %d", rc);
                usleep(250000);
            } else {
                ++active;
            }
        }
        usleep(pending ? 50000 : 25000);
    }
    IOServiceClose(manager);
    return 1;
}
#endif

int main(int argc, char **argv) {
#ifndef QCOM_MACOS_RENDER_HOST_TEST
    if (argc == 1) return supervise();
    if (argc != 2 || strcmp(argv[1], "--worker") || geteuid() == 0) return 1;
    // Exit cleanly on client channel EOF rather than dropping Metal clients on SIGTERM.
    signal(SIGTERM, SIG_IGN);
#endif
    if (!render_connect(kRenderWorker)) return 1;
    serve();
    return 0;
}
