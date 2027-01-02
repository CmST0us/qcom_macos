// SPDX-License-Identifier: GPL-2.0-or-later
// Two single-producer/single-consumer streams per Metal device.
#ifndef QCOM_MACOS_RENDER_CHANNEL_H
#define QCOM_MACOS_RENDER_CHANNEL_H

#include <errno.h>
#include <fcntl.h>
#include <os/log.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#if defined(QCOM_MACOS_RENDER_HOST_TEST)
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#else
#include <IOKit/IOKitLib.h>
#endif

enum {
    kRenderClient = 0x5138434c, kRenderWorker = 0x51385356, kRenderManager = 0x51384d47,
    kRingBytes = 4 << 20, kStreamCapacity = kRingBytes - 128,
};

struct RenderStream {
    _Alignas(64) _Atomic uint64_t posted;
    _Alignas(64) _Atomic uint64_t taken;
    _Alignas(64) unsigned char bytes[kStreamCapacity];
};

struct RenderChannel {
    struct RenderStream commands;
    struct RenderStream replies;
};
_Static_assert(sizeof(struct RenderChannel) == 2 * kRingBytes, "Q8B graphics channel size");
_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2, "Shared cursors require native atomics");

static struct RenderStream *outgoing, *incoming;

#if defined(QCOM_MACOS_RENDER_HOST_TEST)
static bool render_connected(void) { return true; }

static bool render_connect(unsigned role) {
    const char *path = getenv("QCOM_MACOS_TEST_MEMORY");
    if (!path) return false;
    int fd = open(path, O_RDWR);
    if (fd < 0) return false;
    struct stat st;
    size_t size = sizeof(struct RenderChannel);
    bool ok = !fstat(fd, &st) && st.st_size == (off_t)size;
    struct RenderChannel *channel = ok ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    close(fd);
    if (channel == MAP_FAILED) return false;
#else
static io_connect_t render_port;

static kern_return_t render_open(unsigned type, io_connect_t *connection) {
    io_service_t gpu = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("QcomMacosSoftwareMetal"));
    if (!gpu) return kIOReturnNotFound;
    kern_return_t kr = IOServiceOpen(gpu, mach_task_self(), type, connection);
    IOObjectRelease(gpu);
    return kr;
}

static bool render_query(io_connect_t port, unsigned op, uint64_t *value) {
    uint32_t n = 1;
    return IOConnectCallScalarMethod(port, op, NULL, 0, value, &n) == KERN_SUCCESS && n == 1;
}

static bool render_connected(void) {
    uint64_t state;
    return render_query(render_port, 0, &state) && state == 1;
}

static bool render_connect(unsigned role) {
    kern_return_t kr = render_open(role, &render_port);
    if (kr != KERN_SUCCESS) {
        os_log_error(OS_LOG_DEFAULT, "Q8B renderer: open type=%x result=%x", role, kr);
        return false;
    }
    mach_vm_address_t addr = 0;
    mach_vm_size_t size = 0;
    kr = IOConnectMapMemory64(render_port, 0, mach_task_self(), &addr, &size, kIOMapAnywhere);
    if (kr != KERN_SUCCESS || size != sizeof(struct RenderChannel)) {
        os_log_error(OS_LOG_DEFAULT, "Q8B renderer: map type=%x result=%x size=%llu", role, kr, size);
        if (kr == KERN_SUCCESS) IOConnectUnmapMemory64(render_port, 0, mach_task_self(), addr);
        IOServiceClose(render_port);
        return false;
    }

    // The first client may arrive while launchd is still starting the manager.
    uint64_t state = 0;
    for (unsigned tries = 0; tries < 900; ++tries) {
        if (!render_query(render_port, 0, &state) || state != 0) break;
        usleep(20000);
    }
    if (state != 1) {
        os_log_error(OS_LOG_DEFAULT, "Q8B renderer: peer not ready (state=%llu)", state);
        IOConnectUnmapMemory64(render_port, 0, mach_task_self(), addr);
        IOServiceClose(render_port);
        return false;
    }
    struct RenderChannel *channel = (struct RenderChannel *)(uintptr_t)addr;
#endif
    outgoing = role == kRenderWorker ? &channel->replies : &channel->commands;
    incoming = role == kRenderWorker ? &channel->commands : &channel->replies;
    return true;
}

static bool render_pause(unsigned *empty) {
    // Keep synchronous replies responsive, then back off for quiet clients.
    if (((*empty)++ % 64) == 0 && !render_connected()) {
        errno = EPIPE;
        return false;
    }
    if (*empty < 16) __asm__ volatile("yield");
    else usleep(*empty < 64 ? 40 : *empty < 256 ? 250 : 2000);
    return true;
}

static ssize_t render_read(void *buffer, size_t length) {
    if (!length) return 0;
    unsigned empty = 0;
    uint64_t start = atomic_load_explicit(&incoming->taken, memory_order_relaxed);
    uint64_t count;
    while (!(count = atomic_load_explicit(&incoming->posted, memory_order_acquire) - start)) {
        if (!render_pause(&empty)) return -1;
    }
    if (count > kStreamCapacity) { errno = EPROTO; return -1; }
    size_t offset = start % kStreamCapacity;
    if (length > count) length = count;
    if (length > kStreamCapacity - offset) length = kStreamCapacity - offset;
    memcpy(buffer, incoming->bytes + offset, length);
    atomic_store_explicit(&incoming->taken, start + length, memory_order_release);
    return (ssize_t)length;
}

static ssize_t render_write(const void *buffer, size_t length) {
    if (!length) return 0;
    unsigned full = 0;
    uint64_t start = atomic_load_explicit(&outgoing->posted, memory_order_relaxed);
    uint64_t used;
    while ((used = start - atomic_load_explicit(&outgoing->taken, memory_order_acquire)) == kStreamCapacity) {
        if (!render_pause(&full)) return -1;
    }
    if (used > kStreamCapacity) { errno = EPROTO; return -1; }
    size_t offset = start % kStreamCapacity;
    if (length > kStreamCapacity - used) length = kStreamCapacity - used;
    if (length > kStreamCapacity - offset) length = kStreamCapacity - offset;
    memcpy(outgoing->bytes + offset, buffer, length);
    atomic_store_explicit(&outgoing->posted, start + length, memory_order_release);
    return (ssize_t)length;
}
#endif
