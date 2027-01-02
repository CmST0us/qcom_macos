// SPDX-License-Identifier: BSD-2-Clause-Patent
// Q8B firmware display. IOBSD publishes IOSurfaceRoot after the early graphics load.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#ifdef QCOM_MACOS_BUILD_ADRENO
#include "RadxaQ8BAdreno.h"
#include "RadxaQ8BDpu.h"
#endif

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern void native_legacy_display_static_init() __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern IOService *native_legacy_display_allocate();
extern void qcom_macos_ethernet_init();
#ifdef QCOM_MACOS_BUILD_AUDIO
extern void radxa_q8b_audio_init();
#endif
#ifdef QCOM_MACOS_BUILD_VIDEO
extern void qcom_macos_video_init();
#endif
#ifdef QCOM_MACOS_BUILD_RADIO
extern void qcom_macos_radio_init();
#endif
extern bool qcom_macos_metal_init();
extern void qcom_macos_input_init();
extern void qcom_macos_console_init();
extern void radxa_q8b_usb_init();
#ifdef QCOM_MACOS_BUILD_ADRENO
extern void radxa_q8b_gpu_init();
#endif
extern volatile uint32_t native_legacy_formats[10];
extern volatile uint32_t native_legacy_panel_off;
unsigned radxa_q8b_display_generation();

static IOService *panel;
static PE_Video video;
static IOMemoryMap *scanout;
static unsigned stage, registered, opens, attempts, accepted, rejected, reason;
static unsigned copied, retired, failed, vsyncs, lastType, lastFormat, lastStage, power;
static unsigned surfaces, blanks, writing, shotNumber, shotSum;
static unsigned shutdownRefused;
static int shotStatus;
// BootLog is the sole caller. It samples these totals before export, so a
// successful shot and its attempt number first appear together next round.
static unsigned shotAttempts, shotBusy, shotChanged, shotAllocFail, shotSuccess, shotTry, shotTimeout;
static unsigned long long lastBytes, copyTicks;
static int lastClient, compositor;
static unsigned compositorStart;
static IOReturn clientStatus, lastTransfer;

static void increment(unsigned &value) {
    __atomic_fetch_add(&value, 1u, __ATOMIC_RELAXED);
}

static void step(unsigned value) {
    __atomic_store_n(&stage, value, __ATOMIC_RELEASE);
    IOLog("[Q8B] GOP stage=%u\n", value);
}

static bool supportedVideo() {
    // UEFI maps this 32-bit BGRX surface inside the Q8B splash reservation.
    return !PE_current_console(&video) && video.v_display == 1 && !video.v_rotate &&
        video.v_depth == 32 && video.v_baseAddr == 0xc6200000ULL &&
        video.v_width == 1920 && video.v_height == 1080 && video.v_rowBytes == 7680;
}

void native_legacy_display_probe() {
    if (stage) return;
    step(1);
    unsigned direct = 2;
    PE_parse_boot_argn("dpu-scanout", &direct, sizeof direct);
    if (direct != 0) {
        IOLog("[Q8B] select the board display with dpu-scanout=0\n");
        return;
    }
    if (!supportedVideo()) {
        IOLog("[Q8B] rejected GOP base=%llx display=%u w=%u h=%u row=%u depth=%u\n",
              (unsigned long long)video.v_baseAddr, (unsigned)video.v_display, (unsigned)video.v_width,
              (unsigned)video.v_height, (unsigned)video.v_rowBytes, (unsigned)video.v_depth);
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return;
    native_legacy_display_static_init();
    if (OSMetaClass::postModLoad(handle)) return;
    step(2);
    panel = native_legacy_display_allocate();
    if (!panel || !panel->init()) {
        OSSafeReleaseNULL(panel);
        return;
    }
    step(3);
}

static bool surfaceReady() {
    if (OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface")) return false;
    OSDictionary *match = IOService::serviceMatching("IOSurfaceRoot");
    if (!match) return false;
    IOService *root = IOService::waitForMatchingService(match, 5000000000ULL);
    match->release();
    if (!root) return false;
    root->release();
    return true;
}

static bool attachDisplay(IOService *nub, IOService *parent, IORegistryEntry *bus) {
    IODeviceMemory *memory = IODeviceMemory::withRange(video.v_baseAddr, video.v_rowBytes * video.v_height);
    if (!memory) return false;
    const OSObject *resources[] = {memory};
    OSArray *ranges = OSArray::withObjects(resources, 1);
    memory->release();
    if (!ranges) return false;
    nub->setDeviceMemory(ranges);
    ranges->release();
    nub->setName("NativeGOPFramebuffer");
    if (!nub->attach(parent)) return false;
    bool started = nub->start(parent);
    const char type[] = "display-subsystem";
    nub->setName("gop-display", gIODTPlane);
    bool inTree = started && nub->setProperty("device_type", (void *)type, sizeof(type)) &&
        nub->attachToParent(bus, gIODTPlane);
    SInt32 score = 0;
    bool attached = inTree && panel->probe(nub, &score) == panel && panel->attach(nub);
    if (attached) {
        step(5);
        if (panel->start(nub)) return true;
        panel->detach(nub);
    }
    if (inTree) nub->detachFromParent(bus, gIODTPlane);
    if (started) nub->stop(parent);
    nub->detach(parent);
    return false;
}

void native_legacy_display_late_probe() {
    qcom_macos_metal_init();
    qcom_macos_ethernet_init();
    qcom_macos_input_init();
    qcom_macos_console_init();
#ifdef QCOM_MACOS_BUILD_ADRENO
    // Inspect the inherited CB4 before the USB worker selects a free bank.
    if (panel && stage == 3) radxa_q8b_dpu_init(panel);
#endif
#ifdef QCOM_MACOS_BUILD_VIDEO
    // Reserve the VPU domain before the asynchronous USB and PCIe workers.
    qcom_macos_video_init();
#endif
#ifdef QCOM_MACOS_BUILD_AUDIO
    // The audio DMA domain is selected synchronously after Iris and before USB.
    radxa_q8b_audio_init();
#endif
    radxa_q8b_usb_init();
#ifdef QCOM_MACOS_BUILD_ADRENO
    radxa_q8b_gpu_init();
#endif
#ifdef QCOM_MACOS_BUILD_RADIO
    qcom_macos_radio_init();
#endif
    if (!panel || stage != 3) return;
    if (surfaceReady()) {
        step(4);
        IOService *parent = IOService::getResourceService();
        IORegistryEntry *bus = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
        IOService *nub = new IOService;
        bool started = parent && bus && nub && nub->init() && attachDisplay(nub, parent, bus);
        OSSafeReleaseNULL(bus);
        if (started) {
            // The display and its provider live until shutdown, like the console mapping.
            step(10);
            return;
        }
        OSSafeReleaseNULL(nub);
    }
    OSSafeReleaseNULL(panel);
    OSSafeReleaseNULL(scanout);
    step(8);
}

bool native_legacy_gop_mapping_observed(IOService *owner, IOMemoryMap *map, uint32_t width, uint32_t height) {
    if (owner != panel || !map || !map->getVirtualAddress() || width != video.v_width ||
        height != video.v_height || map->getPhysicalAddress() != video.v_baseAddr ||
        map->getLength() != video.v_rowBytes * video.v_height) return false;
    map->retain();
    OSSafeReleaseNULL(scanout);
    scanout = map;
    return true;
}

void native_legacy_registration_observed(IOService *service) {
    if (service == panel) increment(registered);
}

void native_legacy_client_enter(task_t task, uint32_t type) {
    proc_t process = task ? (proc_t)get_bsdtask_info(task) : nullptr;
    lastClient = process ? proc_pid(process) : 0;
    lastType = type;
    increment(attempts);
}

void native_legacy_client_observed(IOReturn status, IOUserClient *client) {
    clientStatus = status;
    if (!status && client) {
        increment(opens);
        proc_t p = current_proc();
        if (p && !strcmp(proc_best_name(p), "WindowServer")) {
            const int pid = proc_pid(p);
            if (pid != __atomic_load_n(&compositor, __ATOMIC_ACQUIRE)) {
                // A replacement WindowServer must present its own first frame.
                __atomic_store_n(&compositorStart, radxa_q8b_display_generation(), __ATOMIC_RELAXED);
                __atomic_store_n(&compositor, pid, __ATOMIC_RELEASE);
            }
        }
    }
}

void native_legacy_vsync_observed(unsigned event, unsigned) {
    if (event == 1) increment(vsyncs);
}

void native_legacy_pm_observed(unsigned, IOReturn status, unsigned long ordinal) {
    if (!status) power = (unsigned)ordinal;
}

void native_legacy_swap_validation_observed(bool valid, unsigned why, const void *, const void *) {
    increment(valid ? accepted : rejected);
    if (!valid) reason = why;
    else if (why == 0) increment(surfaces);
    else if (why == 5) increment(blanks);
}

void native_legacy_surface_rejected(uint64_t w, uint64_t h, uint32_t format, uint32_t planes,
                                    uint64_t stride, uint64_t allocation, uint64_t length) {
    if (lastFormat != format)
        IOLog("[Q8B] rejected fmt=%x planes=%u w=%llu h=%llu stride=%llu alloc=%llu length=%llu\n",
              format, planes, w, h, stride, allocation, length);
    lastFormat = format;
}

bool native_legacy_gpu_offer(void *, IOMemoryDescriptor *, uint64_t, uint32_t, uint32_t, uint32_t) {
    return false;
}

void native_legacy_gpu_fallback_observed(int) {}
void native_legacy_frame_observed(unsigned, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {}
void native_legacy_frame_colors_observed(const uint32_t *, const uint64_t *, uint64_t) {}
void native_legacy_swap_stage(unsigned value) { lastStage = value; }
bool native_legacy_prepare_scanout() {
    if (!scanout) return false;
    __atomic_store_n(&writing, 1u, __ATOMIC_RELEASE);
    return true;
}

void native_legacy_copy_timing_observed(uint64_t ticks, uint64_t) { copyTicks = ticks; }

void radxa_q8b_display_shutdown_refused(bool prepared) {
    // No transfer took place. Preserve the previous transfer's status.
    increment(shutdownRefused);
    if (prepared) __atomic_store_n(&writing, 0u, __ATOMIC_RELEASE);
}

void native_legacy_transfer_observed(IOReturn status, const void *, uint64_t bytes) {
    lastTransfer = status;
    if (status) increment(failed);
    else if (bytes) {
        lastBytes = bytes;
        __atomic_fetch_add(&copied, 1u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&writing, 0u, __ATOMIC_RELEASE);
}

void native_legacy_retirement_observed(IOService *service) {
    if (service == panel) increment(retired);
}

static unsigned directFrames() {
#ifdef QCOM_MACOS_BUILD_ADRENO
    return radxa_q8b_dpu_generation();
#else
    return 0;
#endif
}

__attribute__((noreturn)) void native_legacy_backend_guard(unsigned slot, void *, void *) {
    panic("Q8B GOP unsupported method %u at stage %u, swaps %u/%u", slot, stage, accepted, rejected);
}

unsigned radxa_q8b_display_status(char *row, unsigned cap) {
    if (!stage) return 0;
    return (unsigned)snprintf(row, cap,
        "[q8b-gop] stage=%u reg=%u open=%u/%u client=%d/%u/%x ws=%d vsync=%u power=%u "
        "swap=%u/%u reason=%u format=%x step=%u copy=%u bytes=%llu ticks=%llu fail=%u status=%x "
        "retire=%u cpu=%u/%u surface=%u blank=%u shot=%d/%u/%08x "
        "shotstat=%u/%u/%u/%u/%u/%u/%u direct=%u shutdown_refused=%u",
        stage, registered, opens, attempts, lastClient, lastType, clientStatus,
        __atomic_load_n(&compositor, __ATOMIC_ACQUIRE), vsyncs, power,
        accepted, rejected, reason, lastFormat, lastStage, copied, lastBytes, copyTicks, failed, lastTransfer,
        retired, native_legacy_formats[8], native_legacy_formats[9], surfaces, blanks,
        shotStatus, shotNumber, shotSum,
        shotAttempts, shotBusy, shotChanged, shotAllocFail, shotSuccess, shotTry, shotTimeout, directFrames(),
        __atomic_load_n(&shutdownRefused, __ATOMIC_RELAXED));
}
}

extern "C" int boot_log_export_put(uint32_t, uint32_t, uint32_t, const void *, uint32_t);

extern "C" unsigned radxa_q8b_display_generation() {
    return __atomic_load_n(&copied, __ATOMIC_ACQUIRE) + directFrames();
}

extern "C" unsigned radxa_q8b_display_ready(unsigned ws) {
    if (ws <= 1 || __atomic_load_n(&stage, __ATOMIC_ACQUIRE) != 10 ||
        unsigned(__atomic_load_n(&compositor, __ATOMIC_ACQUIRE)) != ws ||
        !__atomic_load_n(&registered, __ATOMIC_RELAXED) || !__atomic_load_n(&opens, __ATOMIC_RELAXED) ||
        !__atomic_load_n(&surfaces, __ATOMIC_RELAXED) || !__atomic_load_n(&retired, __ATOMIC_RELAXED) ||
        __atomic_load_n(&failed, __ATOMIC_RELAXED) || __atomic_load_n(&shutdownRefused, __ATOMIC_RELAXED) ||
        __atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE)) return 0;

    // A static login screen can keep the same confirmed frame indefinitely.
    const unsigned generation = radxa_q8b_display_generation();
    if (!generation || generation == __atomic_load_n(&compositorStart, __ATOMIC_RELAXED)) return 0;
#ifdef QCOM_MACOS_BUILD_ADRENO
    if (directFrames()) {
        RadxaQ8BGpuClients clients{};
        radxa_q8b_gpu_clients(clients);
        if (!radxa_q8b_gpu_native() || clients.compositor != ws || !clients.compositeDone) return 0;
        unsigned mode = 0;
        if (PE_parse_boot_argn("q8b-dpu", &mode, sizeof mode) && mode == 3 && !radxa_q8b_dpu_vblank_active()) return 0;
    }
#endif
    return unsigned(__atomic_load_n(&compositor, __ATOMIC_ACQUIRE)) == ws ? generation : 0;
}

// The console can sample only the confirmed front buffer. The DPU's holder
// excludes retirement while sampling. The GOP uses its existing generation guard.
struct DisplayRead {
    const volatile uint32_t *pixels = nullptr;
    unsigned frame = 0;
    bool direct = false;
    bool captured = false;

    DisplayRead() {
#ifdef QCOM_MACOS_BUILD_ADRENO
        if (directFrames()) {
            pixels = radxa_q8b_dpu_begin_read(&frame);
            direct = pixels != nullptr;
            if (direct || !__atomic_load_n(&copied, __ATOMIC_ACQUIRE)) return;
        }
#endif
        frame = radxa_q8b_display_generation();
        if (frame && !__atomic_load_n(&writing, __ATOMIC_ACQUIRE))
            pixels = reinterpret_cast<const volatile uint32_t *>(scanout->getVirtualAddress());
    }
    ~DisplayRead() {
#ifdef QCOM_MACOS_BUILD_ADRENO
        if (direct) radxa_q8b_dpu_end_read(captured);
#endif
    }
    bool stable() const {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return direct || (!__atomic_load_n(&writing, __ATOMIC_ACQUIRE) && frame == radxa_q8b_display_generation());
    }
};

extern "C" unsigned radxa_q8b_display_preview(uint16_t *pixels, unsigned divisor, unsigned left, unsigned top) {
    if (!pixels || __atomic_load_n(&stage, __ATOMIC_ACQUIRE) != 10 || !scanout) return 0;
    const bool detail = divisor == 1;
    if (detail) {
        if (left > 1280 || top > 720) return 0;
    } else if ((divisor != 3 && divisor != 6) || left || top) return 0;
    DisplayRead read;
    if (!read.pixels) return 0;
    const unsigned bottom = detail ? top + 360 : 1080, right = detail ? left + 640 : 1920;
    for (unsigned y = top; y < bottom; y += divisor) {
        for (unsigned x = left; x < right; x += divisor) {
            uint32_t p = read.pixels[y * 1920 + x];
            *pixels++ = (uint16_t)(((p >> 8) & 0xf800) | ((p >> 5) & 0x7e0) | ((p >> 3) & 31));
        }
    }
    return read.stable() ? read.frame : 0;
}

// Keep retries within one BootLog slot. Check the deadline between rows so
// even a slow read can be discarded without publishing a partial frame.
static uint32_t readShot(uint32_t *pixels, uint64_t deadline, unsigned &attempt) {
    constexpr unsigned maxAttempts = 3;
    constexpr unsigned retryMs = 11;
    const size_t stride = video.v_rowBytes / sizeof(*pixels);
    for (attempt = 1; attempt <= maxAttempts; ++attempt) {
        if (attempt > 1) {
            uint64_t wake;
            clock_interval_to_deadline(retryMs, NSEC_PER_MSEC, &wake);
            if (wake >= deadline) break;
            IOSleep(retryMs);
        }
        if (mach_absolute_time() >= deadline) break;
        if (!radxa_q8b_display_generation()) return 0;
        DisplayRead read;
        ++shotAttempts;
        if (!read.pixels) {
            ++shotBusy;
            continue;
        }
        for (size_t y = 0; y < video.v_height; ++y) {
            for (size_t i = y * stride; i < (y + 1) * stride; ++i) pixels[i] = read.pixels[i];
            if (mach_absolute_time() >= deadline) {
                ++shotTimeout;
                return 0;
            }
        }
        if (read.stable()) {
            read.captured = true;
            return read.frame;
        }
        if (__atomic_load_n(&writing, __ATOMIC_ACQUIRE)) ++shotBusy;
        else ++shotChanged;
    }
    if (attempt <= maxAttempts) ++shotTimeout;
    return 0;
}

// Reads the confirmed frame once on request. Release the front buffer before
// the existing BootLog export writer drains the private diagnostic snapshot.
extern "C" void radxa_q8b_display_export(unsigned now, const char *tag) {
    unsigned when = 0;
    if (shotStatus || __atomic_load_n(&stage, __ATOMIC_ACQUIRE) != 10 || !scanout ||
        !PE_parse_boot_argn("q8b-shot", &when, sizeof when) || !when || now < when ||
        strlen(tag) != 12 || strncmp(tag, "q8b-", 4)) return;

    uint64_t deadline;
    clock_interval_to_deadline(120, NSEC_PER_MSEC, &deadline);
    const uint32_t bytes = (uint32_t)(video.v_height * video.v_rowBytes);
    auto *pixels = static_cast<uint32_t *>(IOMallocData(bytes));
    if (!pixels) {
        ++shotAllocFail;
        return;
    }
    unsigned attempt;
    const uint32_t frame = readShot(pixels, deadline, attempt);
    if (!frame) {
        IOFreeData(pixels, bytes);
        return;
    }

    // One uncompressed SHOT in the same SHEXR001 format as BootDiagExport.
    struct __attribute__((packed)) {
        char magic[8];
        uint32_t raw, compressed;
        char stream[8];
        uint32_t rootLength;
        char root;
        uint32_t files, pathLength, mode, uid, gid;
        uint64_t fileLength;
        char path[17];
        char format[4];
        uint32_t width, height, stride;
    } header = {};
    const uint32_t total = (uint32_t)sizeof(header) + bytes;
    memcpy(header.magic, "SHEXR001", 8);
    header.raw = total - 16;
    memcpy(header.stream, "M2VCACH1", 8);
    header.rootLength = 1;
    header.root = '/';
    header.files = 1;
    header.pathLength = sizeof header.path;
    header.mode = 0600;
    header.fileLength = bytes + 16;
    memcpy(header.path, tag, 12);
    memcpy(header.path + 12, ".bgrx", 5);
    memcpy(header.format, "SHOT", 4);
    header.width = (uint32_t)video.v_width;
    header.height = (uint32_t)video.v_height;
    header.stride = (uint32_t)video.v_rowBytes;
    uint32_t a = 1, b = 0;
    const auto *data = reinterpret_cast<const uint8_t *>(pixels);
    for (uint32_t base = 0; base < bytes; base += 4096) {
        for (uint32_t i = base; i < bytes && i < base + 4096; ++i) {
            a += data[i];
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    shotSum = (b << 16) | a;
    shotNumber = frame;
    int rc = boot_log_export_put(frame, total, 0, &header, sizeof header);
    if (!rc) rc = boot_log_export_put(frame, total, sizeof header, pixels, bytes);
    IOFreeData(pixels, bytes);
    shotStatus = rc ? rc : 1;
    if (!rc) {
        ++shotSuccess;
        shotTry = attempt;
    }
    IOLog("[Q8B] GOP frame=%u export=%d adler32=%08x\n", frame, shotStatus, shotSum);
}
