// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compile with test_radxa_q8b_adreno_client.py. Only OS services and the hardware
// peers are synthetic. The publisher, wire decoder, ring and SMMU are real.
#include "XnuMemoryFixture.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoUserClient.h"
#include "ArmSmmu4KMmio.h"
#include <atomic>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <semaphore>
#include <set>
#include <string>
#include <thread>

namespace {
constexpr unsigned CS_CDHASH_LEN = 20;
struct Process {
    int pid;
    uint64_t unique;
    const char *id;
    const char *path;
    unsigned uid, flags;
    bool trusted, platform;
    uint8_t hash[CS_CDHASH_LEN]{};
    bool staticTrust = true;
    bool missingHash = false;
};
constexpr unsigned CS_VALID = 1, CS_SIGNED = 2, CS_DEBUGGED = 4;
// proc_csflags returns p_csflags before CS_OPS_STATUS adds platform identity.
constexpr unsigned signedCode = CS_VALID | CS_SIGNED;
Process probe{101, 1001, "org.unixnu.QcomMacos.metal-test", "/Library/PrivilegedHelperTools/QcomMacosMetal",
              0, signedCode, true, false};
Process renderer{102, 1002, "org.unixnu.QcomMacos.renderd",
                 "/Library/GPUBundles/XnuCpuMetal.bundle/Contents/Helpers/QcomMacosRender",
                 88, signedCode, true, false};
Process ws{103, 1003, "com.apple.WindowServer",
           "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/WindowServer",
           88, signedCode, true, true,
           {0x47, 0xcb, 0x3a, 0x01, 0xe5, 0x3f, 0x6f, 0xe5, 0x07, 0x9d,
            0x0c, 0x51, 0x03, 0xd9, 0x54, 0x6f, 0x91, 0x2e, 0xc3, 0x5c}};
Process app{104, 1004, "com.apple.finder",
            "/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder", 501, signedCode, true, true};
Process *current = &probe;
bool online = true;
unsigned taskRefs, maps, spinLocks, clockReads, registerReads, cacheReads;
unsigned shutdownCalls, acknowledgements, sleepCount;
unsigned gmuPoint = 55, terminalPoint;
unsigned scanMode, dpuShutdownCalls;
bool restoreOk = true;
void (*releaseDisplay)();
void (*onSleep)();
const char *stopAt;
std::binary_semaphore startShutdown{0}, waitingForGate{0}, resumeShutdown{0};
std::vector<std::string> messages;
std::mutex logMutex;
thread_local bool interruptsEnabled = true;
}

bool ml_get_interrupts_enabled() { return interruptsEnabled; }
void IOLog(const char *format, ...) {
    assert(interruptsEnabled);
    char row[192];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(row, sizeof(row), format, args);
    va_end(args);
    assert(length > 0 && size_t(length) < sizeof(row) && row[length - 1] == '\n');
    if (stopAt && strstr(row, stopAt)) {
        stopAt = nullptr;
        startShutdown.release();
        waitingForGate.acquire();
    }
    std::lock_guard guard(logMutex);
    messages.emplace_back(row);
}

using proc_t = Process *;
using vnode_t = Process *;
using kauth_cred_t = Process *;
using UInt32 = uint32_t;
using IOVirtualAddress = uintptr_t;
using TrustCacheQueryToken_t = int;
constexpr auto TASK_NULL = nullptr;
constexpr int kTCQueryTypeAll = 0, kTCQueryTypeStatic = 1, KERN_SUCCESS = 0, kOSReturnSuccess = 0;
constexpr int VN_GETPATH_NO_PROCROOT = 1, VN_GETPATH_CHECK_MOVED = 2;
constexpr IOReturn kIOReturnNotOpen = 12;
constexpr IOOptionBits kIOMessageSystemWillPowerOff = 0x250, kIOMessageSystemWillRestart = 0x310;
constexpr unsigned gIOPowerPlane = 1;
bool IOLockTryLock(IOLock *lock) {
    if (lock->held) return false;
    IOLockLock(lock);
    return true;
}
void IOSleep(unsigned ms) {
    assert(ms == 1 && ++sleepCount <= 2000);
    if (onSleep) onSleep();
}
constexpr unsigned kIOMap64Bit = 0x08000000, kIOMapReference = 0x02000000, kIOMapAnywhere = 1;
constexpr unsigned kIOMapCacheMask = 0xf00;
constexpr unsigned kIOUserClientDefaultLockingKey = 1, kIOUserClientDefaultLockingSetPropertiesKey = 2;
constexpr unsigned kIOUserClientDefaultLockingSingleThreadExternalMethodKey = 3;
constexpr bool kOSBooleanTrue = true;
using IOSimpleLock = IOLock;
IOSimpleLock *IOSimpleLockAlloc() { return IOLockAlloc(); }
void IOSimpleLockFree(IOSimpleLock *l) { IOLockFree(l); }
int IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) {
    assert(interruptsEnabled);
    interruptsEnabled = false;
    IOLockLock(l);
    ++spinLocks;
    return 1;
}
void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, int flags) {
    assert(flags == 1);
    IOLockUnlock(l);
    interruptsEnabled = true;
}
void absolutetime_to_nanoseconds(uint64_t value, uint64_t *ns) { *ns = value * 1000; }
extern "C" int proc_selfpid() { return current->pid; }
proc_t proc_self() { return current; }
proc_t proc_find(int pid) {
    for (auto p : {&probe, &renderer, &ws, &app}) if (p->pid == pid) return p;
    return nullptr;
}
void proc_rele(proc_t) {}
uint64_t proc_uniqueid(proc_t p) { return p->unique; }
int proc_csflags(proc_t p, uint64_t *flags) { *flags = p->flags; return 0; }
const char *csproc_get_identity(proc_t p) { return p->id; }
bool csproc_get_platform_binary(proc_t p) { return p->platform; }
const uint8_t *cs_get_cdhash(proc_t p) { return p->missingHash ? nullptr : p->hash; }
int query_trust_cache(int kind, const uint8_t *bytes, int *) {
    for (Process *p : {current, &probe, &renderer, &ws, &app}) {
        if (bytes == p->hash)
            return p->trusted && (kind == kTCQueryTypeAll || p->staticTrust) ? 0 : 1;
    }
    return 1;
}
kauth_cred_t kauth_cred_get() { return current; }
kauth_cred_t current_cached_proc_cred(proc_t) { return current; }
unsigned kauth_cred_getuid(kauth_cred_t c) { return c->uid; }
unsigned kauth_cred_getruid(kauth_cred_t c) { return c->uid; }
unsigned kauth_cred_getsvuid(kauth_cred_t c) { return c->uid; }
vnode_t proc_getexecutablevnode_noblock(proc_t p) { return p; }
bool vnode_isreg(vnode_t node) { return node; }
void vnode_put(vnode_t) {}
int vn_getpath_ext(vnode_t node, void *, char *out, size_t *size, int) {
    size_t n = strlen(node->path) + 1;
    if (n > *size) return 1;
    memcpy(out, node->path, n);
    *size = n;
    return 0;
}
task_t hostTask() { return current; }
void task_reference(task_t) { ++taskRefs; }
void task_deallocate(task_t) { assert(taskRefs); --taskRefs; }
task_t get_task_map(task_t task) { assert(task == current); return task; }
uint64_t get_map_max(task_t) { return 1ull << 47; }

struct IOMemoryMap {
    size_t bytes;
    IOBufferMemoryDescriptor *parent = nullptr;
    explicit IOMemoryMap(size_t n) : bytes(n) { ++maps; }
    size_t getSize() const { return bytes; }
    void release() { --maps; delete this; }
};

class IOSubMemoryDescriptor : public IOMemoryDescriptor {
    unsigned refs = 1;
protected:
    IOBufferMemoryDescriptor *_parent = nullptr;
public:
    virtual ~IOSubMemoryDescriptor() { if (_parent) _parent->release(); }
    void retain() { ++refs; }
    void release() { if (!--refs) delete this; }
    bool initSubRange(IOBufferMemoryDescriptor *d, size_t start, size_t n, unsigned) {
        assert(!start && d && n && n <= d->getLength());
        _parent = d;
        d->retain();
        bytes = n;
        return true;
    }
    virtual IOMemoryMap *makeMapping(IOMemoryDescriptor *, task_t, IOVirtualAddress request,
                                     IOOptionBits, IOByteCount, IOByteCount) {
        auto *map = reinterpret_cast<IOMemoryMap *>(request);
        map->parent = _parent;
        return map;
    }
};

#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, base)
#define OSTypeAlloc(name) new name
#define OSSafeReleaseNULL(p) do { if (p) (p)->release(); (p) = nullptr; } while (0)
struct OSMetaClass {
    static void *preModLoad(const char *) { return current; }
    static int postModLoad(void *) { return 0; }
};
struct { const char *name; } g_kernel_kmod_info{"host"};
void qcom_macos_client_static_init() {}
struct OSDictionary {};
struct OSObject {};
struct IOExternalMethodDispatch {};
struct IOExternalMethodArguments {
    const void *structureInput;
    uint32_t structureInputSize;
    void *structureOutput;
    uint32_t structureOutputSize;
    unsigned scalarInputCount, scalarOutputCount, asyncWakePort, asyncReferenceCount;
    void *asyncReference, *structureInputDescriptor, *structureOutputDescriptor, *structureVariableOutputData;
    uint32_t structureOutputDescriptorSize;
};
class IOUserClient;
class IOService {
    bool inactive = false;
    bool pm = false, joined = false;
    IOService *parent = nullptr;
    bool started = false;
public:
    std::string lifecycle;
    bool failAttach = false, failStart = false;
    virtual ~IOService() = default;
    virtual const IOService *metaCast(const char *) const { return nullptr; }
    IOService *getProvider() const { return parent; }
    static IOService *getResourceService() { static IOService root; return &root; }
    virtual IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) {
        return kIOReturnUnsupported;
    }
    bool setProperty(const char *, void *, size_t n) { return n == 4; }
    bool setProperty(unsigned, bool on) { return on; }
    void setName(const char *) {}
    void registerService() {}
    bool init() { return true; }
    void PMinit() { pm = true; }
    void joinPMtree(IOService *child) { assert(child->pm); child->joined = true; }
    void PMstop() { pm = joined = false; }
    bool inPlane(unsigned plane) const { return plane == gIOPowerPlane && pm && joined; }
    virtual void systemWillShutdown(IOOptionBits) { ++acknowledgements; }
    bool attach(IOService *provider) {
        assert(!parent && provider && !provider->isInactive());
        provider->lifecycle += "attach ";
        if (provider->failAttach) return false;
        parent = provider;
        return true;
    }
    bool start(IOService *provider) {
        assert(parent == provider && !started);
        provider->lifecycle += "start ";
        started = !provider->failStart;
        return started;
    }
    void detach(IOService *provider) {
        assert(parent == provider && !started);
        provider->lifecycle += "detach ";
        parent = nullptr;
    }
    virtual void stop(IOService *provider) {
        assert(parent == provider && started);
        provider->lifecycle += "stop ";
        started = false;
    }
    virtual void free() {}
    void release() { free(); delete this; }
    void terminate() {
        inactive = true;
        if (parent) {
            stop(parent);
            detach(parent);
        }
    }
    bool isInactive() const { return inactive; }
};

class IOUserClient : public IOService {
protected:
    bool closed = false;
public:
    std::vector<IOMemoryMap *> views;
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *) {
        return task == current && security == task && type == 0x4147;
    }
    virtual IOReturn clientClose() = 0;
    virtual IOReturn clientMemoryForType(UInt32, IOOptionBits *, IOMemoryDescriptor **) = 0;
    virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch * = nullptr,
                                    OSObject * = nullptr, void * = nullptr) = 0;
    IOMemoryMap *removeMappingForDescriptor(IOBufferMemoryDescriptor *d) {
        for (auto it = views.begin(); it != views.end(); ++it) {
            if ((*it)->parent == d) {
                auto *map = *it;
                views.erase(it);
                return map;
            }
        }
        return nullptr;
    }
    ~IOUserClient() override { assert(views.empty() && !getProvider()); }
};

bool radxa_q8b_gpu_healthy() { return online; }
extern "C" boolean_t PE_parse_boot_argn(const char *key, void *value, int bytes) {
    if (strcmp(key, "q8b-dpu") || !scanMode) return false;
    assert(bytes == int(sizeof(scanMode)));
    memcpy(value, &scanMode, sizeof(scanMode));
    return true;
}
// The fixture's IOLock aborts on contention. Model a sleeping GPU gate
// for this publisher only, keeping its lock ownership assertions.
static IOLock *scanGate;
static std::mutex scanMutex;
static std::atomic<bool> queued;
static void hostLock(IOLock *lock) {
    if (lock == scanGate && !scanMutex.try_lock()) {
        queued.store(true);
        scanMutex.lock();
    }
    IOLockLock(lock);
}
static void hostUnlock(IOLock *lock) {
    IOLockUnlock(lock);
    if (lock == scanGate) scanMutex.unlock();
}
#define IOLockLock hostLock
#define IOLockUnlock hostUnlock
#define current_task hostTask
#include "../package/RadxaQ8BAdrenoClient.cpp"
#undef current_task
#undef IOLockUnlock
#undef IOLockLock

extern "C" bool radxa_q8b_dpu_shutdown() {
    assert(device->shuttingDown() && !device->gate->held);
    assert(!device->submit.outstanding() && device->stats.submit == device->stats.done);
    ++dpuShutdownCalls;
    if (restoreOk && releaseDisplay) releaseDisplay();
    return restoreOk;
}

extern "C" void radxa_q8b_gpu_point(unsigned point) {
    assert(!terminalPoint && !acknowledgements);
    terminalPoint = point;
    for (const auto &message : messages) assert(message.find(" s=safe ") == std::string::npos);
    const char *failure = radxa_q8b_gpu_shutdown_failure();
    if (shutdownCalls && gmuPoint) {
        assert(!failure && point == gmuPoint);
        return;
    }
    assert(point == 59 && failure && !device->sampleLock->held);
    assert(!device->gate->held || strstr(failure, " phase=lock "));
    assert(strstr(failure, "[q8b-gpu] mode=4 stage=59 stop=client ") == failure);
    assert(strstr(failure, " retain=1 drained=") && !strstr(failure, " rc=0 "));
    std::puts(failure);
}

extern "C" unsigned radxa_q8b_gpu_clients_stopped() {
    assert(device->shuttingDown() && !device->gate->held);
    assert(device->stats.submit == device->stats.done && !device->submit.outstanding());
    assert(!device->cp->ring.outstanding() && online);
    assert(dpuShutdownCalls == unsigned(device->scan.mode == 2));
    ++shutdownCalls;
    if (gmuPoint) radxa_q8b_gpu_point(gmuPoint);
    return gmuPoint;
}

IOReturn NativeAdrenoQueryCpuPages(NativeAdrenoCpuState *cpu) {
    *cpu = {(2ull << 14) | (1ull << 30), 0, 0x10004000, 1, 16384, 16384};
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMaintainOwnedPages(void *, size_t, NativeAdrenoCacheOperation) {
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t, size_t, NativeAdrenoCacheOperation) {
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *, size_t, bool) {
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *, size_t, uint32_t *) {
    return kIOReturnSuccess;
}

namespace {
alignas(8) uint32_t smmu[0x20000 / 4]{}, gpu[0x1000]{}, gmu[0x34000 / 4]{};
uint32_t *ringWords, *fenceWords;
RadxaQ8BAdrenoCp cp;

uint64_t ttbr() {
    uint64_t value = 0;
    memcpy(&value, smmu + 0x10020 / 4, sizeof(value));
    return value;
}

uint64_t translate(uint64_t table, uint64_t va) {
    constexpr uint64_t mask = 0x0000fffffffff000ULL;
    for (int shift : {39, 30, 21, 12}) {
        auto found = std::find_if(fixture.live.begin(), fixture.live.end(),
            [table](auto *d) { return d->physical_base == (table & mask); });
        assert(found != fixture.live.end());
        auto *entries = static_cast<uint64_t *>((*found)->raw);
        table = entries[(va >> shift) & 511];
        if (!(table & 1)) return 0;
    }
    return table & mask;
}

void finish(uint32_t fence) {
    // Publish only what CACHE_FLUSH_TS on the real ring requested.
    const uint32_t end = gpu[0x807];
    assert(end > gpu[0x806] && end >= 7 && end < GpuRingBytes / 4);
    const uint32_t trailer[] = {0x48088501, fence, 0x70460004, 0x80000004, 0x300004, 0, fence};
    assert(!memcmp(ringWords + end - 7, trailer, sizeof(trailer)));
    if (fence > 2) {
        const uint32_t header[] = {0x70460001, 0x31, 0x70460001, 0x18, 0x70460001, 0x19,
                                   0x70bf8003, 0, 1, 1};
        assert(!memcmp(ringWords + end - 17, header, sizeof(header)));
    }
    gpu[0x806] = end;
    fenceWords[1] = fence;
}

void boot() {
    fixture.cpu_page_bytes = 16384;
    fixture.mode = ScatterUnlessContiguous;
    smmu[0] = 0x406;
    smmu[0x20 / 4] = (1u << 30) | (1u << 27) | (12u << 9) | 10;
    smmu[0x24 / 4] = 0x3000000a;
    smmu[0x28 / 4] = 0x5511;
    for (unsigned i = 0; i < 10; ++i) smmu[0xc00 / 4 + i] = 0x007220ff;
    NativeAdrenoGmuContextReport report{};
    assert(!NativeAdrenoGpuContextBringup(reinterpret_cast<volatile uint8_t *>(smmu), sizeof(smmu),
                                         0, 2, 0, 0, 1, 1, nullptr, &report));
    const auto *ctx = NativeAdrenoGpuContextObject();
    assert(ctx && ctx->inputBits() == 48 && ctx->outputBits() == 36);
    cp.gpu = gpu;
    cp.gmu = gmu;
    cp.clock = {nullptr, [](void *) -> uint64_t { return uint64_t(++clockReads) * 100000; }, nullptr};
    NativeAdrenoRingIo io{nullptr,
        [](void *, uint32_t r, uint32_t v) { assert(r < 0x1000); gpu[r] = v; return 0; },
        [](void *, uint32_t r, uint32_t *v) {
            assert(r < 0x1000);
            ++registerReads;
            *v = gpu[r];
            return 0;
        }, [](void *) { return 0; }, nullptr, nullptr};
    NativeAdrenoRingCache cache{nullptr,
        [](void *, const volatile uint32_t *, size_t) { return 0; },
        [](void *, volatile uint32_t *, size_t) { ++cacheReads; return 0; }};
    ringWords = static_cast<uint32_t *>(ctx->buffer(1).mapping());
    fenceWords = static_cast<uint32_t *>(ctx->buffer(2).mapping());
    cp.ring.useA6xxFence();
    assert(!cp.ring.attach(&io, &cache, ringWords, GpuRingBytes, GpuRingIova,
                           fenceWords, GpuPageBytes, GpuMemptrsIova));
    uint32_t nop = 0x70108000;
    for (unsigned n : {1u, 2u}) {
        assert(!cp.ring.submit(&nop, 1, &cp.fence) && cp.fence == n);
        finish(n);
        assert(cp.ring.wait(n, &cp.clock, 0, &cp.seen) == NativeAdrenoRingFenceComplete);
    }
    cp.stage = 89;
}

RadxaQ8BGpuClients sample() {
    const auto before = clockReads + cacheReads + registerReads;
    const auto locks = spinLocks;
    IOLockLock(device->gate);
    RadxaQ8BGpuClients result{};
    radxa_q8b_gpu_clients(result);
    IOLockUnlock(device->gate);
    assert(clockReads + cacheReads + registerReads == before && spinLocks == locks + 1);
    return result;
}

IOReturn call(IOUserClient *c, uint32_t selector, const void *in = nullptr, uint32_t bytes = 0,
              void *out = nullptr, uint32_t capacity = 0) {
    IOExternalMethodArguments args{};
    args.structureInput = in;
    args.structureInputSize = bytes;
    args.structureOutput = out;
    args.structureOutputSize = capacity;
    return c->externalMethod(selector, &args);
}

class HostAccelerator : public IOService {
public:
    const IOService *metaCast(const char *name) const override {
        return !strcmp(name, "IOAccelerator") ? this : nullptr;
    }
    IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties,
                           IOUserClient **out) override {
        return radxa_q8b_gpu_open(this, task, security, type, properties, out);
    }
};
HostAccelerator accelerator;

IOService *clientProvider() {
    if (device->mode == 3) return published;
    return &accelerator;
}

IOUserClient *openClient(Process &process) {
    current = &process;
    IOUserClient *client = nullptr;
    auto *provider = clientProvider();
    provider->lifecycle.clear();
    auto result = provider->newUserClient(current, current, 0x4147, nullptr, &client);
    assert(!result && client && client->getProvider() == provider);
    assert(provider->lifecycle == "attach start ");
    return client;
}

void admission() {
    IOUserClient *client = nullptr;
    auto *provider = clientProvider();
    assert(provider->newUserClient(current, current, 0, nullptr, &client) == kIOReturnUnsupported);
    assert(provider->newUserClient(current, current, 0x41470001, nullptr, &client) == kIOReturnUnsupported);
    assert(provider->newUserClient(kernel_task, current, 0x4147, nullptr, &client) == kIOReturnNotPermitted);
    assert(provider->newUserClient(&renderer, current, 0x4147, nullptr, &client) == kIOReturnNotPermitted);
    auto denied = [&](Process fake) {
        current = &fake;
        assert(provider->newUserClient(current, current, 0x4147, nullptr, &client) == kIOReturnNotPermitted);
        assert(!client);
        current = &probe;
    };
    auto bad = probe;
    bad.flags |= CS_DEBUGGED;
    denied(bad);
    bad = probe;
    bad.trusted = false;
    denied(bad);
    bad = renderer;
    bad.uid = 0;
    denied(bad);
    bad = renderer;
    bad.path = probe.path;
    denied(bad);
    bad = ws;
    bad.path = probe.path;
    denied(bad);
    bad = ws;
    bad.hash[CS_CDHASH_LEN - 1] ^= 1;
    denied(bad);
    bad = ws;
    bad.staticTrust = false;
    denied(bad);
    bad = ws;
    bad.missingHash = true;
    denied(bad);
    bad = ws;
    bad.flags |= CS_DEBUGGED;
    denied(bad);
    bad = ws;
    bad.platform = false;
    denied(bad);
    bad = app;
    bad.platform = false;
    denied(bad);
    bad = app;
    bad.staticTrust = false;
    denied(bad);
    bad = app;
    bad.path = "/usr/libexec/helper";
    denied(bad);
    bad.id = "private-test-input";
    denied(bad);
    assert(!sample().opens && !sample().submit && !sample().done && !taskRefs);
}

void providerFailures() {
    current = &probe;
    auto *provider = clientProvider();
    IOService *other = &accelerator;
    if (provider == other) other = published;
    IOUserClient *client = nullptr;
    assert(radxa_q8b_gpu_open(nullptr, current, current, 0x4147, nullptr, &client) == kIOReturnNotReady);
    IOService inactive;
    inactive.terminate();
    assert(radxa_q8b_gpu_open(&inactive, current, current, 0x4147, nullptr, &client) == kIOReturnNotReady);
    assert(other->newUserClient(current, current, 0x4147, nullptr, &client) == kIOReturnUnsupported);
    assert(!client && other->lifecycle.empty());

    const auto before = sample();
    auto fail = [&](IOReturn expected, const char *events) {
        provider->lifecycle.clear();
        assert(provider->newUserClient(current, current, 0x4147, nullptr, &client) == expected);
        assert(!client && !taskRefs && provider->lifecycle == events);
        assert(!device->connections && !device->context->liveVms());
        assert(sample().opens == before.opens && sample().closes == before.closes);
    };
    provider->failAttach = true;
    fail(kIOReturnNotOpen, "attach ");
    provider->failAttach = false;
    provider->failStart = true;
    fail(kIOReturnNotOpen, "attach start detach ");
    provider->failStart = false;
    const auto next = device->nextClient;
    device->nextClient = 0;
    fail(kIOReturnNotReady, "attach start stop detach ");
    assert(sample().failed == before.failed + 1 && !sample().method && sample().result == kIOReturnNotReady);
    device->nextClient = next;

    // XNU closes the newly created client before returning a failed MACF
    // verdict to the caller. No ABI method has had a chance to run.
    auto *server = openClient(ws);
    assert(!server->clientClose());
    server->release();
    assert(provider->lifecycle == "attach start stop detach ");
    assert(!taskRefs && !device->connections && !device->context->liveVms());
    const auto after = sample();
    assert(after.opens == before.opens + 1 && after.closes == before.closes + 1);
    assert(after.submit == before.submit && after.done == before.done);
}

uint64_t newBo(IOUserClient *c, bool checkReserved = true) {
    NativeAdrenoAbiBoAlloc alloc{4096, 12, 0};
    NativeAdrenoAbiBoAllocReply reply{};
    assert(!call(c, 2, &alloc, sizeof(alloc), &reply, sizeof(reply)) && reply.handle);
    NativeAdrenoAbiBoMap request{reply.handle, GpuRingIova, 3, 0, 2, 0};
    NativeAdrenoAbiBoMapReply mapped{};
    if (checkReserved)
        assert(call(c, 3, &request, sizeof(request), &mapped, sizeof(mapped)) == kIOReturnBadArgument);
    request.iova = GpuClientVaStart;
    assert(!call(c, 3, &request, sizeof(request), &mapped, sizeof(mapped)));
    assert(mapped.iova == GpuClientVaStart);
    NativeAdrenoAbiMetadata meta{reply.handle, 4, 0, "test"}, got{};
    assert(!call(c, 9, &meta, sizeof(meta)));
    assert(!call(c, 10, &meta, sizeof(meta), &got, sizeof(got)));
    assert(got.handle == reply.handle && got.bytes == 4 && !memcmp(meta.text, got.text, 4));
    return reply.handle;
}

void mapping(IOUserClient *c, uint64_t handle, bool leaveOpen) {
    IOOptionBits options = 0;
    IOMemoryDescriptor *memory = nullptr;
    assert(c->clientMemoryForType(UINT32_MAX, &options, &memory) && !memory);
    assert(c->clientMemoryForType(NativeAdrenoStatusPageType, &options, &memory) && !memory);
    NativeAdrenoAbiBoCpuMap request{handle};
    NativeAdrenoAbiBoCpuMapReply a{}, b{};
    assert(!call(c, 13, &request, sizeof(request), &a, sizeof(a)) && a.bytes == 4096);
    assert(!call(c, 13, &request, sizeof(request), &b, sizeof(b)) && a.token == b.token);
    assert(!c->clientMemoryForType(a.token, &options, &memory));
    auto *view = static_cast<RadxaQ8BAdrenoView *>(memory);
    assert(view && options == (kIOMapAnywhere | kIOMapWriteCombineCache));
    assert(view->backing()->bytes == 16384 && view->backing()->unmapped);
    auto map = [&](task_t target, unsigned flags) {
        auto *m = new IOMemoryMap(a.bytes);
        return view->makeMapping(view, target, reinterpret_cast<uintptr_t>(m), flags | kIOMap64Bit, 0, 0);
    };
    assert(!map(kernel_task, options) && !map(&app, options) && !map(current, 0x200));
    auto *ref = map(current, kIOMapAnywhere | kIOMapReference);
    assert(ref && ref->parent == view->backing());
    ref->release();
    auto *m = map(current, options);
    assert(m && m->parent == view->backing());
    c->views.push_back(m);
    view->release();
    assert(!c->clientMemoryForType(a.token, &options, &memory) && memory == view);
    view->release();
    if (leaveOpen) return;
    NativeAdrenoAbiBoFree freeBo{handle};
    assert(call(c, 4, &freeBo, sizeof(freeBo)) == kIOReturnBusy);
    NativeAdrenoAbiBoCpuUnmap unmap{handle, a.token, 0};
    assert(!call(c, 14, &unmap, sizeof(unmap)) && !c->views.empty());
    assert(!call(c, 14, &unmap, sizeof(unmap)) && c->views.empty());
    assert(c->clientMemoryForType(a.token, &options, &memory) && !memory);
}

void importChecks(IOUserClient *c) {
    NativeAdrenoAbiBoImport request{0x10000000, 16384};
    NativeAdrenoAbiBoAllocReply reply{};
    auto attempt = [&]() { return call(c, 16, &request, sizeof(request), &reply, sizeof(reply)); };
    auto *saved = current;
    current = &app;
    assert(attempt() == kIOReturnNotPermitted);
    current = saved;
    request.address = UINT64_MAX - 4095;
    assert(attempt() == kIOReturnBadArgument);
    request.address = 0x10000000;
    auto next = fixture.next_physical;
    fixture.next_physical = NativeAdrenoGpuContextObject()->buffer(1).spans()[0].physical;
    assert(attempt() == kIOReturnNotPermitted && !fixture.imports_live);
    fixture.next_physical = next;
    gPhysSize = next;
    assert(attempt() == kIOReturnNotPermitted && !fixture.imports_live);
    gPhysSize = 1ull << 36;
    assert(!attempt() && reply.handle && fixture.imports_live == 1);
    NativeAdrenoAbiBoMap import{reply.handle, GpuClientVaStart + 0x10000, 3, 0, 2, 0};
    NativeAdrenoAbiBoMapReply mapped{};
    assert(!call(c, 3, &import, sizeof(import), &mapped, sizeof(mapped)));
    NativeAdrenoAbiSurfaceGenQuery query{reply.handle};
    NativeAdrenoAbiSurfaceGenReply gen{};
    assert(!call(c, 20, &query, sizeof(query), &gen, sizeof(gen)));
    NativeAdrenoAbiBoCpuMap map{reply.handle};
    NativeAdrenoAbiBoCpuMapReply token{};
    assert(call(c, 13, &map, sizeof(map), &token, sizeof(token)) == kIOReturnUnsupported);
    NativeAdrenoAbiBoFree release{reply.handle};
    assert(!call(c, 4, &release, sizeof(release)) && !fixture.imports_live);
}

IOReturn wait(IOUserClient *c, uint64_t fence) {
    NativeAdrenoAbiWaitFence request{fence, 0};
    return call(c, 6, &request, sizeof(request));
}

void abi(IOUserClient *c) {
    NativeAdrenoAbiParams params{};
    assert(!call(c, 1, nullptr, 0, &params, sizeof(params)));
    assert(params.abi_version == 2 && params.input_bits == 48 && params.output_bits == 36);
    assert(params.flags & NativeAdrenoParamsHostImport);
    assert(!(params.flags & (NativeAdrenoParamsStatusPage | NativeAdrenoParamsOwnedCoherent)));
    NativeAdrenoAbiDeviceInfo info{};
    assert(!call(c, 15, nullptr, 0, &info, sizeof(info)));
    assert(info.chip_id == 0x06090000 && info.gmem_bytes == 4194304 && info.highest_bank_bit == 16);
    assert(info.va_start == GpuClientVaStart && info.va_start + info.va_size == (1ull << 48));
    assert(info.ubwc_swizzle == 6 && info.ubwc_version == 4 && info.macrotile_mode == 1);
    NativeAdrenoAbiTimestamp time{};
    gmu[0x14220 / 4] = 42;
    gmu[0x14224 / 4] = 9;
    assert(!call(c, 7, nullptr, 0, &time, sizeof(time)) && time.ticks == (9ull << 32) + 42);
    uint32_t raw = 0;
    assert(timerRead(&cp, 0, &raw) && timerRead(&cp, 0x14228, &raw));
    assert(call(c, 0xC0DE) == kIOReturnUnsupported && call(c, 0) == kIOReturnUnsupported);
    assert(call(c, 15, nullptr, 0, &info, sizeof(info) - 1) == kIOReturnBadArgument);
    IOExternalMethodArguments args{};
    args.structureInputDescriptor = c;
    assert(c->externalMethod(1, &args) == kIOReturnBadArgument);
    args = {};
    args.scalarInputCount = 1;
    assert(c->externalMethod(1, &args) == kIOReturnBadArgument);
    NativeAdrenoAbiPriority priority{1, 2};
    assert(!call(c, 17, &priority, sizeof(priority)));
    priority.foreground = 6;
    assert(call(c, 17, &priority, sizeof(priority)) == kIOReturnBadArgument);
    NativeAdrenoAbiNote note{};
    note.kind = NativeAdrenoNotePass;
    note.count = 1;
    note.words[0] = 0x690;
    assert(!call(c, 18, &note, sizeof(note)));
    assert(device->connections->notes[0].words[0] == 0x690);
    note.count = NativeAdrenoNoteWords + 1;
    assert(call(c, 18, &note, sizeof(note)) == kIOReturnBadArgument);
    assert(wait(c, 1) == kIOReturnBadArgument && wait(c, 2) == kIOReturnBadArgument);
}

void sessions(unsigned mode) {
    radxa_q8b_gpu_client_probe(probe.pid, true);
    current = &renderer;
    if (mode == 3) {
        radxa_q8b_gpu_render_pair(app.pid, renderer.pid);
        assert(!sample().compositor);
        ws.staticTrust = false;
        radxa_q8b_gpu_render_pair(ws.pid, renderer.pid);
        ws.staticTrust = true;
        assert(!sample().compositor);
        radxa_q8b_gpu_render_pair(probe.pid, renderer.pid);
    }
    Process &first = mode == 3 ? renderer : probe;
    auto *a = openClient(first);
    abi(a);
    const uint64_t firstHandle = newBo(a);
    mapping(a, firstHandle, false);
    importChecks(a);
    NativeAdrenoAbiQueue queue{};
    NativeAdrenoAbiQueueReply created{};
    assert(!call(a, 11, &queue, sizeof(queue), &created, sizeof(created)) && created.queue);
    queue.queue = created.queue;
    NativeAdrenoAbiSubmit request{};
    request.buffer_count = 1;
    request.queue = queue.queue;
    request.buffers[0] = {firstHandle, GpuClientVaStart, 4};
    NativeAdrenoAbiSubmitReply reply{};
    auto send = [&](IOUserClient *c) {
        return call(c, 5, &request, sizeof(request), &reply, sizeof(reply));
    };
    request.buffers[0].handle = 0xee;
    assert(send(a) && native_adreno_submit_rejection_count && cp.ring.lastSubmitted() == 2);
    request.buffers[0].handle = firstHandle;
    assert(!send(a) && reply.fence == 3 && wait(a, 3) == kIOReturnTimeout);
    assert(call(a, 12, &queue, sizeof(queue)) == kIOReturnBusy);
    assert(sample().submit == 1 && sample().probeSubmit == 1 && !sample().done);
    const uint64_t tableA = ttbr(), pa = translate(tableA, GpuClientVaStart);
    assert(pa && (tableA >> 48) >= 16);
    if (mode == 3) radxa_q8b_gpu_render_pair(ws.pid, renderer.pid);
    finish(3);
    assert(!sample().done); // UART only reads the last publication.
    assert(!wait(a, 3) && !wait(a, 3));
    assert(!call(a, 12, &queue, sizeof(queue)));
    request.queue = 0;
    assert(sample().probePid == 101 && sample().probeDone == 1 && sample().done == 1);
    assert(wait(a, (1ull << 32) + 3) == kIOReturnBadArgument);

    auto *b = openClient(ws);
    assert(NativeAdrenoGpuContextObject()->liveVms() == 2);
    assert(wait(b, 3) == kIOReturnBadArgument && wait(a, 3) == kIOReturnNotPermitted);
    const uint64_t secondHandle = newBo(b);
    mapping(b, secondHandle, true);
    request.buffers[0].handle = secondHandle;
    request.wait_fence = 3;
    assert(send(b) == kIOReturnBadArgument && cp.ring.lastSubmitted() == 3);
    request.wait_fence = 0;
    NativeAdrenoAbiSubmitManifest manifest{};
    manifest.base = request;
    assert(!call(b, 19, &manifest, sizeof(manifest), &reply, sizeof(reply)) && reply.fence == 4);
    const uint64_t tableB = ttbr(), pb = translate(tableB, GpuClientVaStart);
    assert(pb && pa != pb && tableB != tableA && (tableA >> 48) != (tableB >> 48));
    assert(translate(tableA, GpuClientVaStart) == pa);
    current = &first;
    request.buffers[0].handle = firstHandle;
    assert(send(a) == kIOReturnTimeout && ttbr() == tableB && sample().submit == 2);
    finish(4);
    struct Flex {
        NativeAdrenoAbiSubmitManifestFlexHdr header;
        NativeAdrenoAbiSubmitBuffer buffer;
    } flex{};
    flex.header.buffer_count = 1;
    flex.buffer = request.buffers[0];
    assert(call(a, 21, &flex, sizeof(flex) - 1, &reply, sizeof(reply)) == kIOReturnBadArgument);
    assert(!call(a, 21, &flex, sizeof(flex), &reply, sizeof(reply)) && reply.fence == 5);
    assert(ttbr() == tableA && sample().compositor == 103 && sample().compositeDone == 1);
    assert(wait(a, 4) == kIOReturnBadArgument);
    finish(5);
    assert(!wait(a, 5));
    assert(sample().done == 3 && sample().probeDone == (mode == 3 ? 1u : 2u));
    assert(sample().compositeDone == (mode == 3 ? 2u : 1u));
    if (mode == 3) radxa_q8b_gpu_render_pair(probe.pid, renderer.pid);
    NativeAdrenoAbiSubmitScoped scoped{};
    scoped.buffer_count = 1;
    scoped.buffers[0] = request.buffers[0];
    scoped.wait_fence = 5;
    assert(!call(a, 5, &scoped, sizeof(scoped), &reply, sizeof(reply)) && reply.fence == 6);
    assert(a->clientClose() == kIOReturnTimeout);
    a->release();
    assert(NativeAdrenoGpuContextObject()->liveVms() == 2 && !sample().closes);
    finish(6);
    current = &ws;
    assert(!wait(b, 4) && sample().done == 4 && sample().closes == 1);
    assert(sample().probeSubmit == sample().probeDone && sample().submit == 4);
    assert(!b->clientClose());
    b->release();
    assert(!maps && !taskRefs && !fixture.imports_live && !NativeAdrenoGpuContextObject()->liveVms());
    assert(ttbr() == NativeAdrenoGpuContextVm()->ttbr0());
    radxa_q8b_gpu_client_probe(probe.pid, false);
    assert(sample().opens == 2 && sample().closes == 2 && sample().probePid == 101);

    auto *ordinary = openClient(app);
    app.flags |= CS_DEBUGGED;
    NativeAdrenoAbiStatus status{};
    assert(call(ordinary, 8, nullptr, 0, &status, sizeof(status)) == kIOReturnNotPermitted);
    app.flags = signedCode;
    online = false;
    assert(!call(ordinary, 8, nullptr, 0, &status, sizeof(status)) && status.faults == 1);
    const auto failures = sample().failed;
    assert(call(ordinary, 7) == kIOReturnNotReady && sample().done == 4);
    assert(sample().failed == failures + 1 && sample().method == 7 && sample().result == kIOReturnNotReady);
    online = true;
    ordinary->stop(clientProvider());
    ordinary->detach(clientProvider());
    ordinary->release();
    assert(clientProvider()->lifecycle == "attach start stop detach ");
    assert(!taskRefs && sample().closes == 3);
}

void traces(unsigned mode) {
    const auto contains = [](const char *text) {
        return std::any_of(messages.begin(), messages.end(), [text](const auto &row) {
            return row.find(text) != std::string::npos;
        });
    };
    assert(contains("op=open m=0 s=ws-path") && contains("op=open m=0 s=ws-hash"));
    assert(contains("op=open m=0 s=ws-trust") && contains("r=ws op=open m=0 s=out"));
    assert(contains("op=open m=0 s=ws-blob"));
    assert(contains(mode == 3 ? "r=ws op=open m=0 s=provider rc=0 a=3 b=1"
                              : "r=ws op=open m=0 s=provider rc=0 a=4 b=1"));
    if (mode == 3) assert(contains("op=pair m=0 s=ws-trust"));
    assert(contains("op=abi m=1 s=query") && contains("op=abi m=15 s=info"));
    assert(contains("op=abi m=7 s=timer") && contains("op=abi m=11 s=queue"));
    assert(contains("s=vm") && contains("s=alloc") && contains("s=submit") && contains("s=issued"));
    assert(contains("op=map m=0 s=out") && contains("op=unmap m=0 s=out"));
    assert(contains("op=done m=0 s=retired rc=0 a=3 b=101"));
    assert(contains("first=1") && !contains("private-test-input") && !contains("/Library/"));

    const auto before = messages.size();
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([i] {
            for (int j = 0; j < 1000; ++j) {
                ClientTrace trace(ClientEvent::Abi, Role::Denied, 7, 200 + i);
                trace.mark("lock");
                trace.finish(kIOReturnSuccess);
            }
        });
    }
    for (auto &t : threads) t.join();
    assert(messages.size() - before >= 12 && messages.size() - before <= 14);
    const auto after = messages.size();
    ClientTrace(ClientEvent::Abi, Role::Denied, 7, 208).finish(kIOReturnIOError);
    assert(messages.size() == after + 1 && messages.back().find("first=1") != std::string::npos);
    std::set<unsigned> sequences;
    for (const auto &row : messages) {
        unsigned seq = 0, id = 0;
        assert(sscanf(row.c_str(), "[Q8B] gpu-client n=%u id=%u", &seq, &id) == 2);
        assert(id && id <= seq && sequences.insert(seq).second);
    }
    assert(*sequences.rbegin() == messages.size());
}

// Let PM publish stopping at an existing trace point, then keep its first
// gate retry asleep until the client has returned. No timing assumptions.
void shutdownDuring(const char *checkpoint, auto operation) {
    const auto before = sample();
    assert(!before.failed && !before.method && !before.result);
    stopAt = checkpoint;
    onSleep = [] {
        assert(device->shuttingDown() && device->gate->held);
        waitingForGate.release();
        resumeShutdown.acquire();
        onSleep = nullptr;
    };
    std::thread pm([] {
        startShutdown.acquire();
        published->systemWillShutdown(kIOMessageSystemWillRestart);
    });
    operation();
    assert(!stopAt && device->shuttingDown() && !device->gate->held);
    resumeShutdown.release();
    pm.join();
    const auto after = sample();
    assert(acknowledgements == 1 && shutdownCalls == 1 && after.done == after.submit);
    assert(after.failed == before.failed && after.method == before.method && after.result == before.result);
}

void shutdownTest(const std::string &scenario) {
    assert(published->inPlane(gIOPowerPlane));
    if (scenario == "stop-open") {
        shutdownDuring("op=open m=0 s=held ", [] {
            IOUserClient *client = nullptr;
            assert(clientProvider()->newUserClient(current, current, 0x4147, nullptr, &client) == kIOReturnNotReady);
            assert(!client && !taskRefs && !device->connections && !device->context->liveVms());
        });
        return;
    }
    auto *user = openClient(probe);
    if (scenario == "stop-close") {
        shutdownDuring("op=close m=0 s=held ", [&] {
            assert(!user->clientClose());
            assert(device->connections && !device->connections->closing && !sample().closes);
        });
        user->release();
        assert(!taskRefs);
        return;
    }
    NativeAdrenoAbiSubmit request{};
    request.buffer_count = 1;
    // Start shutdown with a clean heartbeat, without the deliberate bad map.
    request.buffers[0] = {newBo(user, false), GpuClientVaStart, 4};
    NativeAdrenoAbiSubmitReply reply{};
    auto submit = [&]() { return call(user, 5, &request, sizeof(request), &reply, sizeof(reply)); };
    if (scenario == "stop-submit" || scenario == "stop-issued" || scenario == "stop-collect") {
        if (scenario == "stop-submit") {
            shutdownDuring(" s=submit ", [&] {
                assert(submit() == kIOReturnNotReady && !reply.fence && cp.ring.lastSubmitted() == 2);
            });
        } else if (scenario == "stop-issued") {
            shutdownDuring(" s=issued ", [&] {
                assert(!submit() && reply.fence == 3 && sample().submit == 1);
                finish(3);
            });
        } else {
            assert(!submit() && reply.fence == 3);
            finish(3);
            shutdownDuring(" s=collect ", [&] { assert(!wait(user, 3) && sample().done == 1); });
        }
        assert(submit() == kIOReturnNotReady && cp.ring.lastSubmitted() == 2 + sample().submit);
        assert(!user->clientClose());
        user->release();
        assert(!taskRefs);
        return;
    }
    assert(!submit() && reply.fence == 3 && !sample().done);
    if (scenario == "pending") {
        onSleep = [] {
            assert(device->shuttingDown() && device->gate->held);
            if (sleepCount == 2) finish(3);
        };
    } else if (scenario != "fence") {
        finish(3);
    }
    if (scenario == "gmu-failed") gmuPoint = 59;
    if (scenario == "gmu-skipped") gmuPoint = 0;
    const bool drained = scenario == "idle" || scenario == "pending" || gmuPoint != 55;
    assert(!sample().failed);
    if (scenario == "busy") gpu[RadxaQ8BA690::RBBM_STATUS] = 2;
    if (scenario == "fault") gpu[RadxaQ8BA690::CP_HW_FAULT] = 1;
    if (scenario == "offline") online = false;
    if (scenario == "gate") IOLockLock(device->gate);
    if (scenario == "pointer") ++gpu[RadxaQ8BA690::CP_RB_WPTR];
    if (scenario == "gx") gmu[RadxaQ8BA690::GMU_SPTPRAC_PWR_CLK_STATUS] = 0x80;
    if (scenario == "vm") {
        // A stream readback mismatch invalidates the table even with a good fence.
        smmu[0x800 / 4] ^= 1u << 26;
        NativeAdrenoMemory extra;
        uint64_t handle = 0;
        auto *vm = NativeAdrenoGpuContextVm();
        assert(!extra.allocate(4096, 36, false, 4096));
        assert(vm->map(&extra, 0, GpuClientVaStart, 3, 0, 2, &handle) == kIOReturnIOError);
        assert(!handle && vm->poisoned() && !extra.release());
    }
    const auto heldPages = fixture.live.size();
    const auto reads = registerReads;
    published->systemWillShutdown(scenario == "pending" ? kIOMessageSystemWillPowerOff :
                                  kIOMessageSystemWillRestart);
    if (scenario == "gate") IOLockUnlock(device->gate);
    if (scenario == "gate" || scenario == "offline" || scenario == "gx" || scenario == "vm")
        assert(reads == registerReads);
    if (scenario == "fence" || scenario == "gate" || scenario == "busy") assert(sleepCount == 2000);
    assert(acknowledgements == 1 && shutdownCalls == unsigned(drained));
    assert(sample().failed == unsigned(!drained && scenario != "gate"));
    assert(sample().done == unsigned(drained) && fixture.live.size() == heldPages);
    assert(terminalPoint == (drained && gmuPoint ? gmuPoint : 59));
    assert((messages.back().find(" s=safe ") != std::string::npos) == (terminalPoint == 55));
    if (scenario == "gate") assert(strstr(radxa_q8b_gpu_shutdown_failure(), " phase=lock rc=8 retain=1 drained=1/0 "));
    if (scenario == "fence") assert(strstr(radxa_q8b_gpu_shutdown_failure(), " phase=fence rc=8 "));
    if (scenario == "busy") assert(strstr(radxa_q8b_gpu_shutdown_failure(), " phase=idle rc=8 "));
    if (scenario == "gmu-skipped") assert(strstr(radxa_q8b_gpu_shutdown_failure(), " phase=gmu "));
    assert(submit() == kIOReturnNotReady && cp.ring.lastSubmitted() == 3);
    IOUserClient *newUser = nullptr;
    assert(clientProvider()->newUserClient(current, current, 0x4147, nullptr, &newUser) == kIOReturnNotReady);
    assert(!newUser);
    published->systemWillShutdown(kIOMessageSystemWillRestart);
    assert(acknowledgements == 2 && shutdownCalls == unsigned(drained));
    assert(!user->clientClose());
    user->release();
    assert(!taskRefs && fixture.live.size() == heldPages);
}

// The fixture pins alternating 4 KiB pages. Reusing an interior PA through
// another task exercises a real cross-VM alias with different endpoints.
uint64_t scanImport(IOUserClient *client, uint64_t address, uint64_t iova, unsigned pages,
                    uint64_t alias = 0) {
    NativeAdrenoAbiBoImport request{address, uint64_t(pages) << 12};
    NativeAdrenoAbiBoAllocReply reply{};
    // Alias the user pages only. Page-table allocations during map need
    // their own fresh backing from the host fixture.
    const auto next = fixture.next_physical;
    if (alias) fixture.next_physical = alias;
    assert(!call(client, 16, &request, sizeof(request), &reply, sizeof(reply)));
    if (alias) fixture.next_physical = next;
    NativeAdrenoAbiBoMap map{reply.handle, iova, 3, 0, 2, 0};
    NativeAdrenoAbiBoMapReply mapped{};
    assert(!call(client, 3, &map, sizeof(map), &mapped, sizeof(mapped)));
    return reply.handle;
}

QcomMacosScanTicket frontTicket{};
void scanoutTest(const std::string &scenario) {
    assert(device->scan.mode == (scanMode == 3 ? 2u : scanMode));
    auto *server = openClient(ws);
    const auto ib = newBo(server);
    constexpr uint64_t imageVa = GpuClientVaStart + 0x1000000;
    constexpr unsigned backing = 8306688 / 4096;
    static_assert(backing == 2028 && kScanPages == 2025);
    uint64_t a[kScanPages], b[kScanPages];
    auto import = [&](unsigned index, uint64_t *pages) {
        const uint64_t base = fixture.next_physical;
        for (unsigned i = 0; i < kScanPages; ++i) pages[i] = base + 8192ull * i;
        const uint64_t offset = index * 0x1000000ull;
        return scanImport(server, 0x10000000 + offset, imageVa + offset, backing);
    };
    const uint64_t first = import(0, a);
    const uint64_t second = import(1, b);
    constexpr unsigned flags = NativeAdrenoManifestFlagHasManifest |
                               NativeAdrenoManifestFlagComplete | NativeAdrenoManifestFlagHasCpuTags;
    constexpr unsigned write = NativeAdrenoAccessFlagWrite;
    struct Flex {
        NativeAdrenoAbiSubmitManifestFlexHdr header;
        NativeAdrenoAbiSubmitBuffer ib;
        NativeAdrenoAbiSubmitAccess access;
    } flex{};
    flex.header.buffer_count = flex.header.access_count = 1;
    flex.header.manifest_flags = flags;
    flex.ib = {ib, GpuClientVaStart, 4};
    flex.access = {first, 0, backing | write, 0};
    NativeAdrenoAbiSubmitReply reply{};
    auto send = [&](IOUserClient *client) {
        return call(client, 21, &flex, sizeof(flex), &reply, sizeof(reply));
    };
    assert(!send(server) && reply.fence == 3);
    QcomMacosScanTicket ticket{};
    auto reserve = [&]() { return radxa_q8b_gpu_scan_reserve(a, kScanPages, &ticket); };
    if (scanMode == 1) {
        assert(reserve() == -2 && !ticket.serial);
        finish(3);
        assert(!wait(server, 3) && device->scan.completions == 1);
        assert(device->scan.writers[0].fingerprint == qcom_macos_scan_fingerprint(a, kScanPages));
        assert(!server->clientClose());
        server->release();
        return;
    }
    assert(radxa_q8b_gpu_scan_reserve(a, kScanPages - 1, &ticket) == -1);
    assert(radxa_q8b_gpu_scan_reserve(b, kScanPages, &ticket) == 1 && !ticket.serial);
    std::swap(a[17], a[18]);
    assert(reserve() == 1 && !ticket.serial);
    std::swap(a[17], a[18]);
    scanGate = device->gate;
    device->scan.retrying = false;
    ClientTrace holder(ClientEvent::Abi, Role::PlatformApp, NativeAdrenoMethodWaitFence);
    device->lock(holder);
    const auto sleeps = sleepCount;
    std::thread display([&] { assert(reserve() == 1); });
    while (!queued.load()) std::this_thread::yield();
    device->unlock();
    display.join();
    scanGate = nullptr;
    assert(sleepCount == sleeps && ticket.serial && ticket.target == 3 && ticket.done == 2);
    assert(messages.back().find("op=abi r=app m=6 rc=1 serial=1 target=3") != std::string::npos);
    const auto frames = device->scan.frames;
    assert(ticket.writer == unsigned(ws.pid) && ticket.fingerprint == qcom_macos_scan_fingerprint(a, kScanPages));
    const auto serial = ticket.serial;
    finish(3);
    assert(!reserve() && ticket.done == 3 && ticket.serial == serial && sample().done == 1);
    assert(device->scan.frames == frames);
    assert(!wait(server, 3) && sample().done == 1);
    auto forged = ticket;
    ++forged.target;
    radxa_q8b_gpu_scan_release(&forged);
    assert(send(server) == kIOReturnBusy && cp.ring.lastSubmitted() == 3);

    NativeAdrenoAbiSubmitScoped scoped{};
    scoped.buffer_count = 1;
    scoped.buffers[0] = flex.ib;
    scoped.reserved = NativeAdrenoSubmitScopedImports | 1u;
    scoped.buffers[1] = {first, 0, NativeAdrenoScopedImportReadWrite};
    auto submitScoped = [&]() { return call(server, 5, &scoped, sizeof(scoped), &reply, sizeof(reply)); };
    assert(submitScoped() == kIOReturnBusy);
    scoped.buffers[1].handle = second;
    scoped.buffers[1].bytes = NativeAdrenoScopedImportScanoutWrite;
    assert(!submitScoped() && reply.fence == 4);
    finish(4);
    assert(!wait(server, 4));
    QcomMacosScanTicket other{};
    assert(!radxa_q8b_gpu_scan_reserve(b, kScanPages, &other));
    assert(other.target == 4 && other.serial != serial && other.fingerprint == qcom_macos_scan_fingerprint(b, kScanPages));
    assert(!reserve() && ticket.target == 3 && ticket.done == 4);
    NativeAdrenoAbiSubmitManifest manifest{};
    manifest.base.buffer_count = 1;
    manifest.base.buffers[0] = flex.ib;
    manifest.manifest_flags = flags;
    manifest.access_count = 1;
    manifest.accesses[0] = {second, 5, 1u | write, 0};
    auto submitManifest = [&]() { return call(server, 19, &manifest, sizeof(manifest), &reply, sizeof(reply)); };
    assert(submitManifest() == kIOReturnBusy);
    manifest.manifest_flags = 0;
    manifest.access_count = 0;
    assert(submitManifest() == kIOReturnBusy);
    assert(call(server, 5, &manifest.base, sizeof(manifest.base), &reply, sizeof(reply)) == kIOReturnBusy);
    scoped.buffers[1].bytes = NativeAdrenoScopedImportRead;
    assert(!submitScoped() && reply.fence == 5);
    finish(5);
    assert(!wait(server, 5));

    auto *alias = openClient(app);
    flex.ib.handle = newBo(alias);
    flex.access = {scanImport(alias, 0x20000000, imageVa, 1, a[517]), 0, write | 1u, 0};
    assert(send(alias) == kIOReturnBusy && cp.ring.lastSubmitted() == 5);
    assert(!alias->clientClose());
    alias->release();
    current = &ws;
    frontTicket = ticket;
    onSleep = [] {
        assert(!device->gate->held);
        radxa_q8b_gpu_scan_release(&frontTicket);
        onSleep = nullptr;
    };
    manifest.manifest_flags = flags;
    manifest.access_count = 1;
    manifest.accesses[0] = {first, 0, kScanPages | write, 0};
    assert(!submitManifest() && !onSleep && reply.fence == 6);
    finish(6);
    assert(reserve() == -1);
    ticket = {};
    assert(!reserve() && ticket.target == 6 && ticket.serial != serial);
    radxa_q8b_gpu_scan_release(&frontTicket);
    assert(submitManifest() == kIOReturnBusy);
    radxa_q8b_gpu_scan_release(&other);
    // A short WRITE after release cannot inherit the last frame's proof.
    manifest.accesses[0] = {second, 5, 1u | write, 0};
    assert(!submitManifest() && reply.fence == 7);
    finish(7);
    assert(!wait(server, 7));
    other = {};
    assert(radxa_q8b_gpu_scan_reserve(b, kScanPages, &other) == 1 && !other.serial);
    // The display still owns a full ordered page index after GPU unmap.
    NativeAdrenoAbiBoFree drop{first};
    assert(!call(server, 4, &drop, sizeof(drop)));
    assert(!reserve() && ticket.target == 6 && ticket.done == 7);
    manifest.accesses[0] = {scanImport(server, 0x13000000, imageVa + 0x3000000, 1, a[617]), 0, write | 1u, 0};
    assert(submitManifest() == kIOReturnBusy && cp.ring.lastSubmitted() == 7);
    frontTicket = ticket;
    if (scenario != "scan-leased") releaseDisplay = [] { radxa_q8b_gpu_scan_release(&frontTicket); };
    const bool released = restoreOk && releaseDisplay;
    const auto before = sample();
    if (scenario == "scan-stop") {
        onSleep = [] {
            assert(!device->gate->held);
            onSleep = nullptr;
            published->systemWillShutdown(kIOMessageSystemWillRestart);
        };
        assert(submitManifest() == kIOReturnNotReady && !onSleep && cp.ring.lastSubmitted() == 7);
    } else {
        published->systemWillShutdown(kIOMessageSystemWillRestart);
    }
    assert(sample().failed == before.failed + unsigned(!released));
    assert(acknowledgements == 1 && dpuShutdownCalls == 1 && shutdownCalls == unsigned(released));
    assert(device->scan.leased() == !released && reserve() == -2);
    assert(terminalPoint == (released ? 55u : 59u));
    if (!released) {
        assert(strstr(radxa_q8b_gpu_shutdown_failure(), restoreOk ? " phase=lease " : " phase=display "));
        published->systemWillShutdown(kIOMessageSystemWillPowerOff);
        assert(acknowledgements == 2 && dpuShutdownCalls == 1 && !shutdownCalls && device->scan.leased());
    }
    assert(!server->clientClose());
    server->release();
}
} // namespace

// A memory-backed MMU-500. The context fault register is write-one-to-clear.
extern "C" ArmSmmu4KStatus ArmSmmu4KBindMmio(ArmSmmu4KMmio *m, ArmSmmu4KIo *out) {
    assert(m->mapping == reinterpret_cast<volatile uint8_t *>(smmu));
    *out = {smmu, sizeof(smmu),
        [](void *, size_t at, uint32_t *v) { *v = smmu[at / 4]; return 0; },
        [](void *, size_t at, uint64_t *v) { memcpy(v, smmu + at / 4, 8); return 0; },
        [](void *, size_t at, uint32_t v) {
            if (at == 0x10058) smmu[at / 4] &= ~v;
            else smmu[at / 4] = v;
            return 0;
        },
        [](void *, size_t at, uint64_t v) { memcpy(smmu + at / 4, &v, 8); return 0; },
        [](void *) { return 0; }};
    return ArmSmmu4KSuccess;
}

int main(int argc, char **argv) {
    assert(argc == 2 || argc == 3);
    const unsigned mode = unsigned(std::atoi(argv[1]));
    const std::string scenario = argc == 3 ? argv[2] : "";
    if (scenario == "scan-probe") scanMode = 1;
    if (scenario == "scan" || scenario == "scan-failed" || scenario == "scan-stop") scanMode = 2;
    if (scenario == "scan-vblank" || scenario == "scan-leased") scanMode = 3;
    restoreOk = scenario != "scan-failed";
    boot();
    assert(!radxa_q8b_gpu_publish(cp, 2, 48) && !radxa_q8b_gpu_publish(cp, mode, 36));
    fenceWords[1] = 1;
    assert(!radxa_q8b_gpu_publish(cp, mode, 48));
    fenceWords[1] = 2;
    assert(radxa_q8b_gpu_publish(cp, mode, 48) && !radxa_q8b_gpu_publish(cp, mode, 48));
    assert(device->submit.tableMode() == 1 && !cp.ring.preemption());
    if (argc == 3) {
        if (scanMode) {
            scanoutTest(scenario);
            std::printf("PASS Q8B %s, GPU scanout identity and leases\n", argv[2]);
            return 0;
        }
        shutdownTest(argv[2]);
        std::printf("PASS Q8B shutdown %s\n", argv[2]);
        return 0;
    }
    admission();
    const size_t initial = fixture.live.size();
    sessions(mode);
    providerFailures();
    traces(mode);
    assert(fixture.live.size() == initial);
    std::printf("PASS Q8B mode %u, provider lifecycle, ABI 2, VM isolation, WC leases, owner import, fences 3-6, PID snapshots\n", mode);
}
