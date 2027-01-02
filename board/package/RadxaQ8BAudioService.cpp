// SPDX-License-Identifier: BSD-2-Clause-Patent
// Output-only ShengAudioAbi endpoint. The board owns playback timing.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <mach/kmod.h>
#include <sys/codesign.h>
#include <sys/proc.h>
#include "RadxaQ8BAudioRing.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void radxa_q8b_audio_static_init() __asm__("__GLOBAL__sub_I_RadxaQ8BAudioService.cpp");

namespace {
constexpr unsigned kChannels = SHENG_AUDIO_OUT_CHANNELS;
constexpr unsigned kFrames = SHENG_AUDIO_RING_FRAMES;
constexpr size_t kFrameBytes = kChannels * sizeof(int16_t);
constexpr size_t kRingBytes = kFrames * sizeof(RadxaQ8BAudioSlot);
constexpr uint64_t kTicks = 24000000 / SHENG_AUDIO_RATE;
static_assert(kChannels == 2 && kTicks == 500 && SHENG_AUDIO_RATE == 48000);

// One writer. A new connection gets fresh pages even if old mappings survive close.
// Keep bounds, timeline and run state private. The mapped control page is writable.
struct Playback {
    ShengAudioControl *control;
    RadxaQ8BAudioSlot *pairs;
    uint64_t next;
    uint64_t frames;
    unsigned late;

    unsigned writes() const {
        const auto *page = reinterpret_cast<const uint8_t *>(control);
        const auto *diag = reinterpret_cast<const ShengAudioDiag *>(page + SHENG_AUDIO_DIAG_OFFSET);
        return __atomic_load_n(&diag->writes, __ATOMIC_RELAXED);
    }
};

struct Counters {
    unsigned opens, starts, writes, late;
    uint64_t nonzero, frames;
};

IOLock audioLock;
Playback *writer;
uint64_t anchor;
bool serviceReady, running;
unsigned onlineRoutes, selectedRoute;
Counters totals;
enum class Phase : unsigned {
    None, Requested, Signed, Platform, Identified, Initialized, Attached,
    Allocated, Opened, Control, Output, Command, Streaming, Closed
};
unsigned lastPhase;

void phase(Phase value) {
    __atomic_store_n(&lastPhase, unsigned(value), __ATOMIC_RELAXED);
}

bool audioHost(task_t task, bool opening = false) {
    constexpr uint64_t required = CS_VALID | CS_SIGNED;
    if (!task || task == kernel_task || task != current_task() ||
        (proc_selfcsflags() & (required | CS_DEBUGGED)) != required) return false;
    proc_t process = proc_self();
    if (!process) return false;
    if (opening) phase(Phase::Signed);
    const char *id = csproc_get_identity(process);
    const bool platform = csproc_get_platform_binary(process);
    if (opening && platform) phase(Phase::Platform);
    const bool allowed = platform && id &&
        (!strcmp(id, "com.apple.audio.coreaudiod") ||
         !strcmp(id, "com.apple.audio.Core-Audio-Driver-Service") ||
         !strcmp(id, "com.apple.audio.Core-Audio-Driver-Service.helper"));
    proc_rele(process);
    if (opening && allowed) phase(Phase::Identified);
    return allowed;
}

void publishState() {
    unsigned state = ShengAudioOutputReady;
    if (onlineRoutes) state |= RadxaQ8BAudioOnline | (onlineRoutes << RadxaQ8BAudioRouteShift);
    state |= __atomic_load_n(&selectedRoute, __ATOMIC_RELAXED) << RadxaQ8BAudioSelectionShift;
    if (__atomic_load_n(&running, __ATOMIC_RELAXED)) state |= ShengAudioOutputRunning;
    __atomic_store_n(&writer->control->state, state, __ATOMIC_RELEASE);
}

void initializeControl(ShengAudioControl *c) {
    c->version = RADXA_Q8B_AUDIO_RING_VERSION;
    c->rate = SHENG_AUDIO_RATE;
    c->out_channels = kChannels;
    c->in_channels = 0;
    c->period_frames = SHENG_AUDIO_PERIOD_FRAMES;
    c->ring_frames = kFrames;
    c->lead_frames = 3 * SHENG_AUDIO_PERIOD_FRAMES;
    // CoreAudio requires at least 10923 frames per zero timestamp.
    c->zero_period_frames = 16384;
    c->volume_gain_q24 = 1u << 24;
    c->ticks_per_frame_q32 = kTicks << 32;
    // The anchor is published once. Start and stop never rebase sample time.
    c->out_seq = 1;
    c->out_anchor_host = anchor;
    __atomic_store_n(&c->out_seq, 2u, __ATOMIC_RELEASE);
    publishState();
    __atomic_store_n(&c->magic, SHENG_AUDIO_MAGIC, __ATOMIC_RELEASE);
}

void setRunning(bool start) {
    if (start == __atomic_load_n(&running, __ATOMIC_RELAXED)) return;
    auto *c = writer->control;
    if (start) {
        memset(writer->pairs, 0, kRingBytes);
        const uint64_t now = mach_absolute_time();
        writer->next = now > anchor ? (now - anchor) / kTicks : 0;
        __atomic_store_n(&c->out_written, writer->next, __ATOMIC_RELEASE);
        __atomic_store_n(&c->out_consumed, writer->next, __ATOMIC_RELEASE);
        ++totals.starts;
    }
    __atomic_store_n(&running, start, __ATOMIC_RELEASE);
    publishState();
}

// Retire skipped frames too. A delayed consumer must leave slots already
// belonging to a future lap untouched. Each operation spans at most one lap.
unsigned consume(Playback &p, int16_t *dest, unsigned frames, uint64_t hostTime) {
    if (hostTime < anchor) {
        const uint64_t prefix = (anchor - hostTime - 1) / kTicks + 1;
        if (prefix >= frames) return 0;
        dest += prefix * kChannels;
        frames -= unsigned(prefix);
        hostTime = anchor;
    }
    const uint64_t first = (hostTime - anchor) / kTicks;
    const uint64_t end = first + frames;
    if (end <= p.next) return 0;

    auto *c = p.control;
    const uint64_t written = __atomic_load_n(&c->out_written, __ATOMIC_ACQUIRE);
    const uint64_t oldest = written > kFrames ? written - kFrames : 0;
    const uint64_t retire = p.next > oldest ? p.next : oldest;
    const uint64_t begin = first > p.next ? first : p.next;
    const uint64_t limit = end < retire + kFrames ? end : retire + kFrames;
    unsigned nonzero = 0;
    for (uint64_t t = retire; t < limit; ++t) {
        const auto slot = __atomic_exchange_n(&p.pairs[t % kFrames], 0u, __ATOMIC_RELAXED);
        if (t < first || t >= written) continue;
        const uint32_t pair = radxa_q8b_audio_pair(slot, t);
        int16_t *out = dest + (t - first) * kChannels;
        out[0] = int16_t(pair);
        out[1] = int16_t(pair >> 16);
        nonzero += (out[0] != 0) + (out[1] != 0);
    }
    if (written < end || oldest > begin || first > p.next) {
        __atomic_store_n(&c->out_late, ++p.late, __ATOMIC_RELAXED);
        ++totals.late;
    }
    p.frames += end - begin;
    p.next = end;
    __atomic_store_n(&c->out_frames, p.frames, __ATOMIC_RELAXED);
    __atomic_store_n(&c->out_consumed, end, __ATOMIC_RELEASE);
    totals.nonzero += nonzero;
    totals.frames += end - begin;
    return nonzero;
}
} // namespace

class RadxaQ8BAudioBuffer : public IOBufferMemoryDescriptor {
    OSDeclareDefaultStructors(RadxaQ8BAudioBuffer)
public:
    static RadxaQ8BAudioBuffer *allocate(size_t bytes) {
        constexpr IOOptionBits flags = IOOptionBits(kIODirectionInOut) | kIOMemoryKernelUserShared;
        auto *buffer = OSTypeAlloc(RadxaQ8BAudioBuffer);
        if (!buffer) return nullptr;
        if (!buffer->initWithPhysicalMask(kernel_task, flags, bytes, page_size, 0) ||
            !buffer->getBytesNoCopy()) {
            buffer->release();
            return nullptr;
        }
        memset(buffer->getBytesNoCopy(), 0, bytes);
        return buffer;
    }

    // XNU merges caller map flags after clientMemoryForType. Enforce self-only
    // VM placement here, including the reference-only lookup during unmap.
    IOMemoryMap *makeMapping(IOMemoryDescriptor *owner, task_t task, IOVirtualAddress request,
                             IOOptionBits options, IOByteCount offset, IOByteCount length) override {
        auto *mapping = reinterpret_cast<IOMemoryMap *>(request);
        constexpr IOOptionBits placement = kIOMap64Bit | kIOMapAnywhere;
        if (owner != this || task != current_task() || task == kernel_task ||
            (options & ~kIOMapReference) != placement || offset || length ||
            mapping->getSize() != getLength()) {
            mapping->release();
            return nullptr;
        }
        return IOBufferMemoryDescriptor::makeMapping(owner, task, request, options, offset, length);
    }
};

class RadxaQ8BAudio : public IOService {
    OSDeclareDefaultStructors(RadxaQ8BAudio)
};

class RadxaQ8BAudioUserClient : public IOUserClient {
    OSDeclareDefaultStructors(RadxaQ8BAudioUserClient)
    task_t owner = TASK_NULL;
    RadxaQ8BAudioBuffer *control = nullptr;
    RadxaQ8BAudioBuffer *output = nullptr;
    Playback playback = {};

    bool active() const {
        return writer == &playback && !isInactive() && !__atomic_load_n(&closed, __ATOMIC_ACQUIRE);
    }

    void disconnect() {
        if (!owner) return;
        IOLockLock(&audioLock);
        if (writer == &playback) {
            setRunning(false);
            totals.writes += playback.writes();
            __atomic_store_n(&selectedRoute, RadxaQ8BAudioSourceAuto, __ATOMIC_RELEASE);
            __atomic_store_n(&playback.control->state, 0u, __ATOMIC_RELEASE);
            writer = nullptr;
        }
        IOLockUnlock(&audioLock);
    }

public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override {
        phase(Phase::Requested);
        // IOService::initialized refers to power management on this new client.
        if (type || !__atomic_load_n(&serviceReady, __ATOMIC_ACQUIRE) || !audioHost(task, true) ||
            !IOUserClient::initWithTask(task, security, type, properties) ||
            !setProperty(kIOUserClientEntitlementsKey, "com.apple.private.audio.driver-host") ||
            !setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue) ||
            !setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanTrue) ||
            !setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanTrue))
            return false;
        task_reference(task);
        owner = task;
        phase(Phase::Initialized);
        return true;
    }

    bool start(IOService *provider) override {
        if (!OSDynamicCast(RadxaQ8BAudio, provider) || !owner) return false;
        phase(Phase::Attached);
        control = RadxaQ8BAudioBuffer::allocate(page_size);
        output = RadxaQ8BAudioBuffer::allocate(kRingBytes);
        if (!control || !output || !IOUserClient::start(provider)) return false;
        phase(Phase::Allocated);
        playback.control = static_cast<ShengAudioControl *>(control->getBytesNoCopy());
        playback.pairs = static_cast<RadxaQ8BAudioSlot *>(output->getBytesNoCopy());
        IOLockLock(&audioLock);
        const bool available = !writer;
        if (available) {
            writer = &playback;
            initializeControl(playback.control);
            ++totals.opens;
            phase(Phase::Opened);
        }
        IOLockUnlock(&audioLock);
        return available;
    }

    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        if (!memory || !options) return kIOReturnBadArgument;
        *memory = nullptr;
        if (type != ShengAudioMemoryControl && type != ShengAudioMemoryOutput) return kIOReturnUnsupported;
        if (!audioHost(owner)) return kIOReturnNotPermitted;
        IOLockLock(&audioLock);
        if (active()) {
            *options = kIOMapAnywhere;
            *memory = type == ShengAudioMemoryControl ? control : output;
            (*memory)->retain();
            phase(type == ShengAudioMemoryControl ? Phase::Control : Phase::Output);
        }
        IOLockUnlock(&audioLock);
        return *memory ? kIOReturnSuccess : kIOReturnNotOpen;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
#ifdef QCOM_MACOS_DISPLAY_AUDIO
        const bool selecting = selector == RadxaQ8BAudioSelectOutput;
#else
        constexpr bool selecting = false;
#endif
        if (!selecting) phase(Phase::Command);
        if (!selecting && selector != ShengAudioStartOutput && selector != ShengAudioStopOutput)
            return kIOReturnUnsupported;
        if (!args || args->scalarInputCount != (selecting ? 1u : 0u) || (selecting && !args->scalarInput) ||
            args->scalarOutputCount || args->asyncWakePort ||
            args->asyncReference || args->asyncReferenceCount || args->structureInputSize ||
            args->structureOutputSize || args->structureInputDescriptor || args->structureOutputDescriptor ||
            args->structureOutputDescriptorSize || args->structureVariableOutputData) return kIOReturnBadArgument;
        if (!audioHost(owner)) return kIOReturnNotPermitted;
        IOLockLock(&audioLock);
        IOReturn result = kIOReturnSuccess;
        if (!active()) {
            result = kIOReturnNotOpen;
        } else if (selecting && !radxa_q8b_audio_source_available(args->scalarInput[0], onlineRoutes)) {
            result = kIOReturnBadArgument;
        } else if (selecting) {
            __atomic_store_n(&selectedRoute, unsigned(args->scalarInput[0]), __ATOMIC_RELEASE);
            publishState();
        } else {
            setRunning(selector == ShengAudioStartOutput);
            phase(selector == ShengAudioStartOutput ? Phase::Streaming : Phase::Opened);
        }
        IOLockUnlock(&audioLock);
        return result;
    }

    IOReturn clientClose() override {
        phase(Phase::Closed);
        disconnect();
        terminate();
        return kIOReturnSuccess;
    }

    void stop(IOService *provider) override {
        disconnect();
        IOUserClient::stop(provider);
    }

    void free() override {
        disconnect();
        OSSafeReleaseNULL(control);
        OSSafeReleaseNULL(output);
        if (owner) task_deallocate(owner);
        IOUserClient::free();
    }
};

OSDefineMetaClassAndStructors(RadxaQ8BAudioBuffer, IOBufferMemoryDescriptor)
OSDefineMetaClassAndStructors(RadxaQ8BAudio, IOService)
OSDefineMetaClassAndStructors(RadxaQ8BAudioUserClient, IOUserClient)

// Link the late object with __mod_init_func removed and the initializer above
// globalized. The board calls this once during its late probe.
extern "C" int radxa_q8b_audio_service_start(void) {
    static bool attempted;
    if (__atomic_exchange_n(&attempted, true, __ATOMIC_ACQ_REL))
        return __atomic_load_n(&serviceReady, __ATOMIC_ACQUIRE) ? 0 : -1;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return -1;
    radxa_q8b_audio_static_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) return -2;

    IOService *root = IOService::getResourceService();
    auto *service = OSTypeAlloc(RadxaQ8BAudio);
    if (!root || !service || !service->init() ||
        !service->setProperty(kIOUserClientClassKey, "RadxaQ8BAudioUserClient") || !service->attach(root)) {
        OSSafeReleaseNULL(service);
        return -3;
    }
    if (!service->start(root)) {
        service->detach(root);
        service->release();
        return -4;
    }
    IOLockInlineInit(&audioLock);
    anchor = mach_absolute_time();
    __atomic_store_n(&serviceReady, true, __ATOMIC_RELEASE);
    service->registerService();
    service->release();
    return 0;
}

extern "C" bool radxa_q8b_audio_running(void) {
    return __atomic_load_n(&running, __ATOMIC_ACQUIRE);
}

// Called from the playback worker. Serialize with close and short status reads
// so sampling the counters cannot drop an otherwise ready period.
extern "C" unsigned radxa_q8b_audio_pull(int16_t *dest, unsigned frames, uint64_t hostTime) {
    if (!frames || !dest) return 0;
    memset(dest, 0, size_t(frames) * kFrameBytes);
    if (!radxa_q8b_audio_running()) return 0;
    IOLockLock(&audioLock);
    unsigned result = 0;
    if (writer && radxa_q8b_audio_running()) result = consume(*writer, dest, frames, hostTime);
    IOLockUnlock(&audioLock);
    return result;
}

extern "C" unsigned radxa_q8b_audio_selection(void) {
    return __atomic_load_n(&selectedRoute, __ATOMIC_ACQUIRE);
}

extern "C" void radxa_q8b_audio_routes(unsigned routes) {
    if (!__atomic_load_n(&serviceReady, __ATOMIC_ACQUIRE)) return;
    routes &= RadxaQ8BAudioPortMask;
    IOLockLock(&audioLock);
    if (onlineRoutes != routes) {
        onlineRoutes = routes;
        // A lost selection falls back to automatic, even if the port reconnects.
        __atomic_fetch_and(&selectedRoute, routes, __ATOMIC_RELEASE);
        if (writer) publishState();
    }
    IOLockUnlock(&audioLock);
}

// Opens / starts / HAL writes / nonzero samples / consumed frames / late batches.
extern "C" void radxa_q8b_audio_service_status(char *row, unsigned cap) {
    if (!row || !cap) return;
    Counters snapshot = {};
    if (__atomic_load_n(&serviceReady, __ATOMIC_ACQUIRE)) {
        IOLockLock(&audioLock);
        snapshot = totals;
        if (writer) snapshot.writes += writer->writes();
        IOLockUnlock(&audioLock);
    }
    snprintf(row, cap, "%u/%u/%u/%llu/%llu/%u client=%u", snapshot.opens, snapshot.starts,
             snapshot.writes, snapshot.nonzero, snapshot.frames, snapshot.late,
             __atomic_load_n(&lastPhase, __ATOMIC_RELAXED));
}
