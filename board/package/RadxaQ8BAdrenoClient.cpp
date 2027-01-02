// SPDX-License-Identifier: BSD-2-Clause-Patent
// Q8B's single A690 ring, shared by the direct and IOAccelerator opens.
#include "RadxaQ8BAdreno.h"
#include "RadxaQ8BAdrenoCp.h"
#include "RadxaQ8BAdrenoRegs.h"
#include "RadxaQ8BScanout.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoUserClient.h"
#include <IOKit/IOLib.h>
#if defined(KERNEL)
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/proc_private.h>
#include <sys/trust_caches.h>
#include <sys/vnode.h>
#include <vm/vm_protos.h>

extern "C" boolean_t pmap_valid_address(uint64_t physical);
extern kmod_info_t g_kernel_kmod_info;
extern "C" void qcom_macos_client_static_init() __asm__("__GLOBAL__sub_I_RadxaQ8BAdrenoClient.cpp");
#endif

static_assert(NativeAdrenoAbiVersion == 2);
// Returns the terminal checkpoint already sent by the GMU path, or zero.
extern "C" unsigned radxa_q8b_gpu_clients_stopped();
extern "C" bool radxa_q8b_dpu_shutdown();
extern "C" boolean_t PE_parse_boot_argn(const char *, void *, int);

extern "C" uint64_t native_adreno_now_us() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}

// Same bounded first-failure records as the pinned publisher. Callers hold the GPU lock.
extern "C" {
volatile uint64_t native_adreno_submit_rejections[16][12];
volatile uint32_t native_adreno_submit_rejection_count;
void native_adreno_submit_rejected(uint32_t stage, uint32_t index, uint32_t status,
                                   uint64_t handle, uint64_t iova, uint64_t bytes,
                                   uint64_t mappedIova, uint64_t mappedBytes, uint64_t detail) {
    const uint32_t slot = native_adreno_submit_rejection_count;
    if (slot >= 16) return;
    const uint64_t record[12] = {uint32_t(proc_selfpid()), stage, index, status, handle, iova,
                                 bytes, mappedIova, mappedBytes, detail};
    for (unsigned i = 0; i < 12; ++i) native_adreno_submit_rejections[slot][i] = record[i];
    __atomic_store_n(&native_adreno_submit_rejection_count, slot + 1, __ATOMIC_RELEASE);
}
}

namespace {
constexpr UInt32 kOpenType = 0x4147;
constexpr uint32_t kDrainUs = 2000000;
constexpr uint32_t kBootFence = 2;
constexpr unsigned kRenderGroups = 32; // QcomMacosSoftwareMetal::waiting
enum class Role { Denied, Probe, Renderer, WindowServer, PlatformApp, Kernel };

// BootLog records the kernel message stream. Sort by n, group by id (the
// first n of a call). A stalled call leaves its last checkpoint in the log.
// Each role gets separate quotas, including first errors after noisy opens.
enum class ClientEvent { Open, Abi, View, Map, Unmap, Done, Close, Pair, Shutdown, Count };
constexpr const char *roleNames[] = {"deny", "probe", "render", "ws", "app", "kernel"};
constexpr const char *actionNames[] = {"open", "abi", "view", "map", "unmap", "done", "close", "pair", "shutdown"};
static_assert(sizeof(actionNames) / sizeof(actionNames[0]) == unsigned(ClientEvent::Count));
struct TraceQuota {
    uint32_t calls, errors, successes, methods, failedMethods, wsDenials;
};
TraceQuota traceQuotas[sizeof(roleNames) / sizeof(roleNames[0])][unsigned(ClientEvent::Count)];
uint32_t traceSequence;

// Return a one-based ticket, or zero after saturation. The common exhausted
// path is a load only. These counters never take either IOKit lock.
uint32_t ticket(uint32_t &counter, uint32_t limit) {
    uint32_t value = __atomic_load_n(&counter, __ATOMIC_RELAXED);
    while (value < limit) {
        if (__atomic_compare_exchange_n(&counter, &value, value + 1, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return value + 1;
    }
    return 0;
}

struct ClientTrace {
    ClientEvent action;
    Role role;
    uint32_t method, id = 0;
    int pid;
    bool sampled;
    const char *stage = "enter";
    uint64_t detail = 0, count = 0;

    TraceQuota &quota() const { return traceQuotas[unsigned(role)][unsigned(action)]; }

    bool firstMethod(uint32_t &mask) const {
        if (action != ClientEvent::Abi || !method || method > NativeAdrenoMethodSubmitManifestFlex)
            return false;
        const uint32_t bit = 1u << method;
        if (__atomic_load_n(&mask, __ATOMIC_RELAXED) & bit) return false;
        return !(__atomic_fetch_or(&mask, bit, __ATOMIC_RELAXED) & bit);
    }

    ClientTrace(ClientEvent kind, Role who, uint32_t selector = 0, int owner = proc_selfpid())
        : action(kind), role(who), method(selector), pid(owner) {
        const bool first = firstMethod(quota().methods);
        const unsigned limit = kind == ClientEvent::Abi || kind == ClientEvent::Open ? 6 : 2;
        sampled = ticket(quota().calls, limit) || first;
    }

    // Only fixed labels, process IDs, wire sizes, aggregate counts and
    // hardware fence numbers. Never pass addresses, handles or user strings.
    void emit(const char *where, IOReturn rc, uint64_t a, uint64_t b, bool first) {
        if (!ml_get_interrupts_enabled()) return;
        const uint32_t n = __atomic_add_fetch(&traceSequence, 1u, __ATOMIC_RELAXED);
        if (!id) id = n;
        IOLog("[Q8B] gpu-client n=%u id=%u pid=%d r=%s op=%s m=%u s=%s rc=%x a=%llu b=%llu first=%u\n",
              n, id, pid, roleNames[unsigned(role)], actionNames[unsigned(action)], method,
              where, uint32_t(rc), (unsigned long long)a, (unsigned long long)b, unsigned(first));
    }

    void mark(const char *where, uint64_t a = 0, uint64_t b = 0) {
        stage = where;
        if (sampled) emit(where, kIOReturnSuccess, a, b, false);
    }

    IOReturn finish(IOReturn result, const char *where = nullptr, uint64_t a = 0, uint64_t b = 0) {
        auto &q = quota();
        const auto error = result ? ticket(q.errors, action == ClientEvent::Open ? 8 : 3) : 0;
        const bool firstFailure = result && firstMethod(q.failedMethods);
        const bool success = !result && action != ClientEvent::Abi && ticket(q.successes, 3);
        // Other frontends can reach the renderer long before WindowServer.
        const bool ws = result && where && !strncmp(where, "ws-", 3) && ticket(q.wsDenials, 6);
        if (sampled || error || firstFailure || success || ws)
            emit(where ? where : result ? stage : "out", result, a, b, error == 1 || firstFailure);
        return result;
    }
};

struct Identity {
    Role role;
    const char *step;
};

bool serverCredentials(kauth_cred_t credential) {
    return credential && kauth_cred_getuid(credential) == 88 &&
           kauth_cred_getruid(credential) == 88 && kauth_cred_getsvuid(credential) == 88;
}

bool executablePath(proc_t process, char *path, size_t capacity) {
    vnode_t node = proc_getexecutablevnode_noblock(process);
    if (!node) return false;
    size_t length = capacity;
    const bool match = vnode_isreg(node) &&
        !vn_getpath_ext(node, nullptr, path, &length, VN_GETPATH_NO_PROCROOT | VN_GETPATH_CHECK_MOVED) &&
        length > 1 && length <= capacity && path[length - 1] == 0;
    vnode_put(node);
    return match;
}

Identity identify(proc_t process) {
    constexpr uint64_t required = CS_VALID | CS_SIGNED;
    uint64_t flags = 0;
    if (proc_csflags(process, &flags)) return {Role::Denied, "csflags"};
    if ((flags & (required | CS_DEBUGGED)) != required) return {Role::Denied, "signature"};
    const char *identifier = csproc_get_identity(process);
    char path[512];
    if (!identifier) return {Role::Denied, "identity"};
    if (!executablePath(process, path, sizeof(path))) return {Role::Denied, "vnode"};
    // kern_exec.c filters the saved p_csflags. Like CS_OPS_STATUS in
    // kern_proc.c, obtain platform identity from the executable's cs_blob.
    const bool platform = csproc_get_platform_binary(process);
    const uint8_t *hash = cs_get_cdhash(process);
    TrustCacheQueryToken_t token{};
    if (!strcmp(identifier, "com.apple.WindowServer")) {
        // 26C5035r arm64e, original 141-22233-021 system trust module,
        // zero-based entry 5114. The launch job's Resources link resolves to A.
        static constexpr uint8_t windowServerHash[] = {
            0x47, 0xcb, 0x3a, 0x01, 0xe5, 0x3f, 0x6f, 0xe5, 0x07, 0x9d,
            0x0c, 0x51, 0x03, 0xd9, 0x54, 0x6f, 0x91, 0x2e, 0xc3, 0x5c
        };
        static_assert(sizeof(windowServerHash) == CS_CDHASH_LEN);
        if (strcmp(path, "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/WindowServer"))
            return {Role::Denied, "ws-path"};
        if (!platform) return {Role::Denied, "ws-blob"};
        if (!hash || memcmp(hash, windowServerHash, sizeof(windowServerHash)))
            return {Role::Denied, "ws-hash"};
        if (query_trust_cache(kTCQueryTypeStatic, hash, &token) != KERN_SUCCESS)
            return {Role::Denied, "ws-trust"};
        return {Role::WindowServer, "auth"};
    }
    if (!strncmp(identifier, "com.apple.", 10)) {
        constexpr char suffix[] = ".app/Contents/MacOS";
        const char *last = strrchr(path, '/');
        if (!last || !last[1] || size_t(last - path) < sizeof(suffix) - 1 ||
            memcmp(last - (sizeof(suffix) - 1), suffix, sizeof(suffix) - 1))
            return {Role::Denied, "app-path"};
        if (!platform) return {Role::Denied, "app-blob"};
        if (!hash || query_trust_cache(kTCQueryTypeStatic, hash, &token) != KERN_SUCCESS)
            return {Role::Denied, "app-trust"};
        return {Role::PlatformApp, "auth"};
    }

    if (!hash || query_trust_cache(kTCQueryTypeAll, hash, &token) != KERN_SUCCESS)
        return {Role::Denied, "trust"};
    if (!strcmp(identifier, "org.unixnu.QcomMacos.metal-test")) {
        if (strcmp(path, "/Library/PrivilegedHelperTools/QcomMacosMetal"))
            return {Role::Denied, "probe-path"};
        return {Role::Probe, "auth"};
    }
    if (!strcmp(identifier, "org.unixnu.QcomMacos.renderd")) {
        if (strcmp(path, "/Library/GPUBundles/XnuCpuMetal.bundle/Contents/Helpers/QcomMacosRender"))
            return {Role::Denied, "render-path"};
        return {Role::Renderer, "auth"};
    }
    return {Role::Denied, "signer"};
}

Identity caller(task_t task, uint64_t *unique = nullptr) {
    if (!task || task == kernel_task || current_task() != task) return {Role::Denied, "task"};
    proc_t process = proc_self();
    if (!process) return {Role::Denied, "process"};
    const Identity identity = identify(process);
    if (unique) *unique = proc_uniqueid(process);
    proc_rele(process);
    if (identity.role == Role::Renderer && (!serverCredentials(kauth_cred_get()) ||
        !serverCredentials(current_cached_proc_cred(nullptr)))) return {Role::Denied, "render-user"};
    return identity;
}

struct Frontend {
    Role role;
    uint32_t pid;
};

struct RenderPair {
    uint64_t worker;
    Frontend frontend;
};

uint32_t probePid;

// The ABI exposes hardware fence numbers. Retain a run per change of VM so a
// wait can only name one of this connection's own previous submissions.
struct FenceRun {
    uint32_t first, last;
    Frontend frontend;
    FenceRun *older;
};

struct Connection {
    NativeAdrenoUserClient core;
    NativeAdrenoProcessVm *space = nullptr;
    Connection *next = nullptr;
    FenceRun *runs = nullptr;
    uint64_t base = 0;
    int pid = 0;
    uint64_t unique = 0;
    Role role = Role::Denied;
    Frontend frontend{};
    // The latest bounded pass and pipeline notes for this connection.
    NativeAdrenoAbiNote notes[2]{};
    bool opened = false;
    bool closing = false;
    bool quarantined = false;

    const FenceRun *findFence(uint64_t fence) const {
        for (auto *r = runs; r; r = r->older) {
            if (fence >= r->first) return fence <= r->last ? r : nullptr;
        }
        return nullptr;
    }

    ~Connection() {
        while (runs) {
            auto *old = runs;
            runs = old->older;
            delete old;
        }
    }
};

constexpr unsigned kScanPages = 1920 * 1080 * 4 / 4096;
constexpr unsigned kScanBackingPages = (kScanPages + 3) & ~3u;

// A BGRA image has 2025 visible leaves. The pinned allocation can include
// three more leaves for the last 16 KiB host page.
uint32_t scanIdentity(const NativeAdrenoMemory &memory, const uint64_t *expected) {
    uint32_t hash = 2166136261u;
    unsigned index = 0;
    for (size_t i = 0; i < memory.spanCount(); ++i) {
        const auto &span = memory.spans()[i];
        if (!span.physical || !span.bytes || span.offset != uint64_t(index) * 4096 ||
            ((span.physical | span.bytes) & 4095u)) return 0;
        for (uint64_t off = 0; off < span.bytes; off += 4096) {
            const uint64_t page = span.physical + off;
            if (page >> 44 || (expected && page != expected[index])) return 0;
            hash = qcom_macos_scan_hash_page(hash, page);
            if (++index == kScanPages) return hash ? hash : 1u;
        }
    }
    return 0;
}

// Keep a VM-local mapping identity, never a borrowed BO pointer across calls.
// A connection's queue range is unique for the lifetime of this GPU.
struct ScanWriter {
    uint64_t base = 0, handle = 0;
    uint64_t submittedUs = 0, completedUs = 0;
    uint32_t pid = 0, fence = 0, fingerprint = 0;
    bool completed = false;
    uint32_t serial = 0;
    const uint64_t *leasedPages = nullptr;
    NativeAdrenoPhysPageIndex index;

    void clear() {
        index.release();
        *this = {};
    }

    bool indexPages(const NativeAdrenoMemory &memory) {
        if (!index.reserve(kScanPages)) return false;
        unsigned n = 0;
        for (size_t i = 0; i < memory.spanCount(); ++i) {
            const auto &span = memory.spans()[i];
            for (uint64_t off = 0; off < span.bytes; off += 4096) {
                const uint64_t ppn = (span.physical + off) >> 12;
                if (index.addPage(ppn, 0, nullptr) != NativeAdrenoPhysPageIndex::InsertedUnique)
                    return false;
                if (++n == kScanPages) return true;
            }
        }
        return false;
    }

    bool overlaps(const NativeAdrenoMemory &memory, uint64_t first, uint64_t end) const {
        for (size_t i = 0; i < memory.spanCount(); ++i) {
            const auto &span = memory.spans()[i];
            if (span.offset >= end) break;
            if (span.offset + span.bytes <= first) continue;
            const uint64_t start = first > span.offset ? first - span.offset : 0;
            for (uint64_t off = start; off < span.bytes && span.offset + off < end; off += 4096) {
                if (index.findPage((span.physical + off) >> 12, nullptr, nullptr)) return true;
            }
        }
        return false;
    }
};

struct Scanout {
    unsigned mode = 0;
    unsigned samples = 0, fullSamples = 0, completions = 0;
    uint32_t lastSerial = 0, lastTarget = 0;
    bool blocked = false;
    ScanWriter writers[8]{};
    unsigned misses = 0, pending = 0, conflicts = 0, partial = 0, incomplete = 0;
    unsigned gateOwner = 0, frames = 0, slow = 0;
    uint64_t maxWait = 0;
    bool retrying = false;

    // Pre-submit checks protect both the current and the pending frame.
    // Invalidate stale evidence only on a successful submit, including
    // partial writes and aliases imported by another process.
    bool checkWrite(const NativeAdrenoMemory &memory, uint64_t first, uint64_t end, uint32_t fence) {
        for (auto &entry : writers) {
            if (!entry.fence || entry.fence == fence) continue;
            if (!fence && !entry.serial) continue;
            if (!entry.overlaps(memory, first, end)) continue;
            if (entry.serial) {
                if (conflicts++ < 4)
                    IOLog("[Q8B] gpu-scan blocked=%u target=%u fp=%08x\n",
                          entry.serial, entry.fence, entry.fingerprint);
                blocked = true;
                return false;
            }
            entry.clear();
        }
        return true;
    }

    void record(const Connection &owner, uint64_t handle, const NativeAdrenoMemory &memory,
                unsigned offset, unsigned pages, uint32_t fence, unsigned method) {
        const unsigned total = unsigned(memory.bytes() >> 12);
        const bool candidate = total >= kScanPages && total <= kScanBackingPages;
        const bool covers = candidate && !offset && pages >= kScanPages && pages <= total;
        const uint32_t fingerprint = covers ? scanIdentity(memory, nullptr) : 0;
        if (samples < 12 || (fingerprint && fullSamples < 8)) {
            ++samples;
            if (fingerprint) ++fullSamples;
            IOLog("[Q8B] gpu-scan ws=%d type=%u fence=%u bytes=%llu spans=%u write=%u/%u full=%u fp=%08x\n",
                  owner.pid, method, fence, (unsigned long long)memory.bytes(),
                  unsigned(memory.spanCount()), offset, pages, unsigned(fingerprint != 0), fingerprint);
        }
        if (!fingerprint) {
            if (candidate && partial++ < 4)
                IOLog("[Q8B] gpu-scan partial=%u write=%u/%u pages=%u\n", fence, offset, pages, total);
            return;
        }
        ScanWriter *slot = nullptr;
        for (auto &entry : writers) {
            if (entry.serial) continue;
            if (entry.base == owner.base && entry.handle == handle) {
                slot = &entry;
                break;
            }
            if (!slot || entry.fence < slot->fence) slot = &entry;
        }
        if (!slot) return;
        slot->clear();
        if (mode == 2 && !slot->indexPages(memory)) {
            slot->clear();
            return;
        }
        slot->base = owner.base;
        slot->handle = handle;
        slot->pid = uint32_t(owner.pid);
        slot->fence = fence;
        slot->fingerprint = fingerprint;
        slot->submittedUs = native_adreno_now_us();
    }

    void complete(uint64_t base, uint32_t fence) {
        for (auto &entry : writers) {
            if (entry.base != base || entry.fence != fence) continue;
            entry.completed = true;
            entry.completedUs = native_adreno_now_us();
            if (completions < 8) {
                ++completions;
                IOLog("[Q8B] gpu-scan ws=%u retired=%u fp=%08x\n", entry.pid, fence, entry.fingerprint);
            }
        }
    }

    bool leased() const {
        for (const auto &entry : writers) if (entry.serial) return true;
        return false;
    }

};

struct Device {
    RadxaQ8BAdrenoCp *cp = nullptr;
    NativeAdrenoGpuContext *context = nullptr;
    NativeAdrenoSubmit submit;
    NativeAdrenoStatus status;
    NativeAdrenoTimer timer;
    NativeAdrenoAbiDeviceInfo info{};
    IOLock *gate = nullptr;
    IOSimpleLock *sampleLock = nullptr;
    Connection *connections = nullptr;
    unsigned mode = 0;
    // One worker per SoftwareMetal render group, indexed by process lifetime.
    RenderPair pairs[kRenderGroups]{};
    unsigned nextPair = 0;
    uint32_t nextClient = 1;
    uint32_t stopping = 0;
    RadxaQ8BGpuClients stats{}, sample{};
    Scanout scan;

    // A single atomic sample identifies the operation observed on arrival.
    // It carries no object or task addresses and never requires the gate.
    void lock(const ClientTrace &trace) {
        IOLockLock(gate);
        if (scan.mode == 2) {
            const unsigned owner = ((unsigned(trace.action) + 1) << 16) |
                                   (unsigned(trace.role) << 8) | trace.method;
            __atomic_store_n(&scan.gateOwner, owner, __ATOMIC_RELEASE);
        }
    }

    void unlock() {
        if (scan.mode == 2) __atomic_store_n(&scan.gateOwner, 0u, __ATOMIC_RELEASE);
        IOLockUnlock(gate);
    }

    // PM sets stopping before taking the gate. Check admission under the gate,
    // then let mount and collect finish while shutdownDrain waits for it.
    bool shuttingDown() const { return __atomic_load_n(&stopping, __ATOMIC_ACQUIRE) != 0; }

    void snapshot() {
        auto flags = IOSimpleLockLockDisableInterrupt(sampleLock);
        sample = stats;
        IOSimpleLockUnlockEnableInterrupt(sampleLock, flags);
    }

    void observe(Frontend front) {
        if (front.role == Role::WindowServer && stats.compositor != front.pid) {
            stats.compositor = front.pid;
            stats.compositeDone = 0;
        }
        if (front.role == Role::Probe && !stats.probePid) {
            const auto expected = __atomic_load_n(&probePid, __ATOMIC_ACQUIRE);
            if (!expected || expected == front.pid) stats.probePid = front.pid;
        }
    }

    bool healthy() {
        if (!radxa_q8b_gpu_healthy() || cp->ring.poisoned() || submit.poisoned()) {
            if (!status.faults()) status.noteFault();
            return false;
        }
        return true;
    }

    IOReturn record(uint32_t method, IOReturn result) {
        if (result && result != kIOReturnBusy &&
            !(method == NativeAdrenoMethodWaitFence && result == kIOReturnTimeout)) {
            ++stats.failed;
            stats.method = method;
            stats.result = uint32_t(result);
        }
        snapshot();
        return result;
    }

    IOReturn mount(Connection *c, ClientTrace &trace) {
        if (!healthy() || !nextClient) return kIOReturnNotReady;
        trace.mark("vm", context->inputBits(), context->outputBits());
        IOReturn result = context->createVm(&c->space);
        if (result) return result;
        trace.mark("core", context->liveVms(), NativeAdrenoAbiVersion);
        result = c->core.open(NativeAdrenoAbiVersion, c->space->vm(), &submit, &cp->ring,
                              context->inputBits(), context->outputBits());
        c->opened = !result;
        c->base = uint64_t(nextClient) * NativeAdrenoQueueRange;
        if (!result) {
            trace.mark("scope", nextClient, submit.tableMode());
            result = c->core.setScope(c->base, info.va_start, info.va_size);
        }
        if (!result) {
            trace.stage = "timer";
            result = c->core.attachTimer(&timer);
        }
        if (!result) {
            trace.stage = "info";
            result = c->core.attachDeviceInfo(&info);
        }
        if (!result) {
            trace.stage = "status";
            result = c->core.attachStatus(&status);
        }
        if (result) {
            if (c->opened) c->core.releaseAll(&cp->clock, 0);
            context->destroyVm(c->space);
            return result;
        }
        ++nextClient;
        const bool server = c->role == Role::WindowServer;
        c->core.setRenderServer(server);
        c->core.setStatsSlot(server ? 0 : 4);
        c->frontend = {c->role, uint32_t(c->pid)};
        if (mode == 3 && c->role == Role::Renderer) {
            for (const auto &pair : pairs) {
                if (pair.worker == c->unique) c->frontend = pair.frontend;
            }
        }
        observe(c->frontend);
        c->next = connections;
        connections = c;
        ++stats.opens;
        return kIOReturnSuccess;
    }

    // Leave a failing VM and all device-held references reachable. A later
    // completion can finish a timed-out close without recycling a live ASID.
    IOReturn drain(Connection *c) {
        if (!healthy()) return kIOReturnNotReady;
        if (c->opened) {
            IOReturn result = c->core.releaseAll(&cp->clock, kDrainUs);
            if (result) return result;
            c->opened = false;
        }
        IOReturn result = submit.forgetVm(c->space->vm(), &cp->clock, kDrainUs);
        if (result) return result;
        return context->destroyVm(c->space);
    }

    IOReturn collect(Connection *closing = nullptr) {
        if (!healthy()) return kIOReturnNotReady;
        IOReturn result = submit.retireCompleted();
        if (result) return result;
        for (auto **p = &connections; *p;) {
            Connection *c = *p;
            if (!c->closing || c->quarantined || (c != closing && submit.outstanding())) {
                p = &c->next;
                continue;
            }
            result = drain(c);
            if (result) {
                c->quarantined = result != kIOReturnTimeout && result != kIOReturnBusy;
                if (c == closing || !healthy()) return result;
                record(0, result);
                p = &c->next;
                continue;
            }
            *p = c->next;
            for (auto &entry : scan.writers)
                if (!entry.serial && entry.base == c->base) entry.clear();
            ++stats.closes;
            delete c;
        }
        return kIOReturnSuccess;
    }
};

Device *device;

// One deadline covers lock acquisition, all jobs on RB0, and GX idle.
// The iteration cap also bounds a stuck clock. No table or BO is freed here.
struct ShutdownBudget {
    uint64_t start = native_adreno_now_us();
    unsigned sleeps = 0;

    bool expired() const { return native_adreno_now_us() - start >= kDrainUs; }
    bool pause() {
        if (expired() || sleeps >= kDrainUs / 1000) return false;
        ++sleeps;
        IOSleep(1);
        return !expired();
    }
};

IOReturn shutdownDrain(Device &d, ShutdownBudget &budget, ClientTrace &trace) {
    using namespace RadxaQ8BA690;
    auto &cp = *d.cp;
    auto &ring = cp.ring;
    trace.stage = "state";
    if (!d.healthy() || d.status.faults() || !cp.gpu || !cp.gmu || cp.error ||
        !d.context->vm() || d.context->vm()->poisoned() ||
        ring.preemption() || d.submit.tableMode() != 1) return kIOReturnNotReady;
    for (auto *c = d.connections; c; c = c->next) {
        const auto *vm = c->space ? c->space->vm() : nullptr;
        if (c->quarantined || !vm || vm->poisoned() || vm->unusable())
            return kIOReturnNotReady;
    }
    const uint32_t target = ring.lastSubmitted();
    trace.detail = target;
    if (target < kBootFence || target - kBootFence != d.stats.submit) return kIOReturnIOError;
    trace.mark("fence", target, d.submit.outstanding());
    uint32_t seen = 0;
    for (;;) {
        if (budget.expired()) return kIOReturnTimeout;
        if (!d.healthy()) return kIOReturnNotReady;
        const auto result = ring.wait(target, nullptr, 0, &seen);
        trace.count = seen;
        if (result == NativeAdrenoRingFenceComplete && seen == target) break;
        if (result != NativeAdrenoRingFenceTimeout) return kIOReturnIOError;
        if (!budget.pause()) return kIOReturnTimeout;
    }
    trace.mark("idle", target, seen);
    for (;;) {
        if (!d.healthy() || (cp.gmu[GMU_SPTPRAC_PWR_CLK_STATUS] & 0xc0u) ||
            (cp.gmu[GMU_AHB_FENCE_STATUS] & 1u)) return kIOReturnNotReady;
        const auto idle = ring.idle(&cp.clock, 0);
        if (idle == kIOReturnSuccess) break;
        if (idle != kIOReturnTimeout) return idle;
        if (!budget.pause()) return kIOReturnTimeout;
    }
    // Use the same fatal indications as RadxaQ8BAdrenoCp::start().
    if (!d.healthy() || cp.gpu[CP_RB_WPTR] != ring.writePointer() ||
        ring.readPointer() != ring.writePointer() || cp.gpu[CP_HW_FAULT] ||
        (cp.gpu[RBBM_STATUS3] & (1u << 24)) || (cp.gpu[RBBM_INT_0_STATUS] & 0x03c00242u) ||
        (cp.gpu[CP_INTERRUPT_STATUS] & 0xf7u)) return kIOReturnIOError;
    trace.mark("retire", d.stats.submit, d.stats.done);
    if (budget.expired()) return kIOReturnTimeout;
    const IOReturn retired = d.submit.retireCompleted();
    if (retired) return retired;
    trace.count = d.stats.done;
    if (d.submit.outstanding() || d.stats.submit != d.stats.done || ring.outstanding() ||
        ring.fenceValue(&seen) || seen != target || !d.healthy()) return kIOReturnIOError;
    return budget.expired() ? kIOReturnTimeout : kIOReturnSuccess;
}

int timerRead(void *cookie, uint32_t offset, uint32_t *value) {
    if (!value || !radxa_q8b_gpu_healthy() || (offset != NativeAdrenoTimer::gmuLowOffset() &&
                                        offset != NativeAdrenoTimer::gmuHighOffset())) return -1;
    *value = static_cast<RadxaQ8BAdrenoCp *>(cookie)->gmu[offset / 4];
    return 0;
}

IOReturn switchTable(void *cookie, uint64_t ttbr0) {
    if (!radxa_q8b_gpu_healthy()) return kIOReturnNotReady;
    return static_cast<NativeAdrenoGpuContext *>(cookie)->writeTtbr0(ttbr0);
}

bool submission(uint32_t method) {
    return method == NativeAdrenoMethodSubmit || method == NativeAdrenoMethodSubmitManifest ||
           method == NativeAdrenoMethodSubmitManifestFlex;
}

IOReturn importMemory(Connection *c, task_t task, const void *input, void *output, ClientTrace &trace) {
    NativeAdrenoAbiBoImport request;
    memcpy(&request, input, sizeof(request));
    auto map = get_task_map(task);
    if (!map) return kIOReturnNotPermitted;
    const uint64_t limit = get_map_max(map);
    if (!request.address || !request.bytes || request.address >= limit ||
        request.bytes > limit - request.address || request.bytes > c->core.boLimit() ||
        ((request.address | request.bytes) & 4095)) return kIOReturnBadArgument;

    NativeAdrenoPreparedImport pages{};
    trace.mark("pin", request.bytes);
    IOReturn result = NativeAdrenoMemory::prepareImport(task, request.address, request.bytes,
                                                       c->core.outputBits(), c->core.boLimit(), &pages);
    trace.detail = pages.stage;
    trace.count = pages.span_count;
    if (!result && (!pages.held() || !pages.span_count ||
                    NativeAdrenoMemory::ownsAnyPage(pages.spans, pages.span_count)))
        result = kIOReturnNotPermitted;
    for (size_t i = 0; !result && i < pages.span_count; ++i) {
        const auto &span = pages.spans[i];
        for (uint64_t off = 0; off < span.bytes; off += 4096) {
            if (!pmap_valid_address(span.physical + off)) {
                result = kIOReturnNotPermitted;
                break;
            }
        }
    }
    NativeAdrenoAbiBoAllocReply reply{};
    if (!result) {
        trace.mark("import", request.bytes, pages.span_count);
        result = c->core.importBo(&request, task, &reply, &pages);
    }
    NativeAdrenoMemory::discardImport(&pages);
    if (!result) memcpy(output, &reply, sizeof(reply));
    return result;
}

IOReturn dispatch(Connection *c, uint32_t method, IOExternalMethodArguments *args, ClientTrace &trace,
                  bool &cancelled) {
    const void *in = args->structureInput;
    void *out = args->structureOutput;
    const size_t size = args->structureInputSize;
    const size_t capacity = args->structureOutputSize;
    trace.stage = "wire";
    trace.detail = size;
    trace.count = capacity;
    if ((size && !in) || (capacity && !out)) return kIOReturnBadArgument;
    if (method == NativeAdrenoMethodSetPriority) {
        NativeAdrenoAbiPriority request;
        if (size != sizeof(request) || capacity) return kIOReturnBadArgument;
        memcpy(&request, in, sizeof(request));
        if (request.foreground > 5 || request.background > 5) return kIOReturnBadArgument;
        return c->core.setPriority(request.foreground, request.background);
    }
    if (method == NativeAdrenoMethodNote) {
        NativeAdrenoAbiNote note;
        if (size != sizeof(note) || capacity) return kIOReturnBadArgument;
        memcpy(&note, in, sizeof(note));
        if ((note.kind != NativeAdrenoNotePass && note.kind != NativeAdrenoNotePipeline) ||
            note.count > NativeAdrenoNoteWords) return kIOReturnBadArgument;
        auto &last = c->notes[note.kind - NativeAdrenoNotePass];
        last = {};
        last.kind = note.kind;
        last.count = note.count;
        memcpy(last.words, note.words, sizeof(uint32_t) * note.count);
        return kIOReturnSuccess;
    }
    const size_t expected = NativeAdrenoUserClient::inputSize(method);
    if (expected == SIZE_MAX) return kIOReturnUnsupported;
    if (capacity != NativeAdrenoUserClient::outputSize(method)) return kIOReturnBadArgument;
    if (size != expected &&
        !(method == NativeAdrenoMethodSubmit && size == sizeof(NativeAdrenoAbiSubmitScoped)) &&
        !(method == NativeAdrenoMethodSubmitManifestFlex && size >= expected &&
          size <= NativeAdrenoAbiMaxManifestFlexWireBytes)) return kIOReturnBadArgument;
    if (method == NativeAdrenoMethodBoImport) return importMemory(c, current_task(), in, out, trace);
    if (method == NativeAdrenoMethodBoAlloc) {
        NativeAdrenoAbiBoAlloc request;
        memcpy(&request, in, sizeof(request));
        trace.mark("alloc", request.bytes, request.align_log2);
    } else if (method == NativeAdrenoMethodWaitFence) {
        NativeAdrenoAbiWaitFence request;
        memcpy(&request, in, sizeof(request));
        trace.stage = "owner";
        if (!c->findFence(request.fence)) return kIOReturnBadArgument;
        trace.mark("wait", request.fence, device->stats.done);
    } else if (method == NativeAdrenoMethodBoCpuUnmap) {
        NativeAdrenoAbiBoCpuUnmap request;
        memcpy(&request, in, sizeof(request));
        trace.mark("cpu-unmap", c->core.mappingLeases(request.token));
    } else {
        switch (method) {
        case NativeAdrenoMethodQuery: trace.mark("query", size, capacity); break;
        case NativeAdrenoMethodGetDeviceInfo: trace.mark("info", size, capacity); break;
        case NativeAdrenoMethodGetTimestamp: trace.mark("timer"); break;
        case NativeAdrenoMethodGetStatus: trace.mark("status"); break;
        case NativeAdrenoMethodBoMap: trace.mark("gpu-map"); break;
        case NativeAdrenoMethodBoCpuMap: trace.mark("cpu-map"); break;
        case NativeAdrenoMethodCreateQueue: trace.mark("queue"); break;
        default: trace.stage = "dispatch"; break;
        }
    }

    if (!submission(method)) {
        const IOReturn rc = c->core.dispatch(method, in, size, out, capacity, &device->cp->clock);
        if (rc || !trace.sampled) return rc;
        if (method == NativeAdrenoMethodQuery) {
            NativeAdrenoAbiParams reply;
            memcpy(&reply, out, sizeof(reply));
            trace.detail = reply.abi_version;
            trace.count = reply.flags;
        } else if (method == NativeAdrenoMethodGetDeviceInfo) {
            NativeAdrenoAbiDeviceInfo reply;
            memcpy(&reply, out, sizeof(reply));
            trace.detail = reply.chip_id;
            trace.count = reply.gmem_bytes;
        } else if (method == NativeAdrenoMethodBoAlloc) {
            trace.detail = c->core.liveObjects();
            trace.count = 0;
        } else if (method == NativeAdrenoMethodBoCpuMap) {
            NativeAdrenoAbiBoCpuMapReply reply;
            memcpy(&reply, out, sizeof(reply));
            trace.detail = reply.bytes;
            trace.count = c->core.mappingLeases(reply.token);
        }
        return rc;
    }
    const size_t offset = method == NativeAdrenoMethodSubmitManifestFlex ?
        offsetof(NativeAdrenoAbiSubmitManifestFlexHdr, wait_fence) :
        offsetof(NativeAdrenoAbiSubmit, wait_fence);
    uint64_t dependency;
    memcpy(&dependency, static_cast<const uint8_t *>(in) + offset, sizeof(dependency));
    if (dependency && !c->findFence(dependency)) return kIOReturnBadArgument;

    // Reserve tracking before WPTR can move. The fence itself comes from
    // NativeAdrenoSubmit, including when earlier boot work used the same ring.
    const uint32_t previous = device->cp->ring.lastSubmitted();
    if (previous == UINT32_MAX) return kIOReturnNoResources;
    FenceRun *run = nullptr;
    if (!c->runs || c->runs->last != previous || c->runs->frontend.pid != c->frontend.pid ||
        c->runs->frontend.role != c->frontend.role) {
        run = new FenceRun{0, 0, c->frontend, c->runs};
        if (!run) return kIOReturnNoMemory;
    }
    NativeAdrenoAbiSubmitReply reply{};
    trace.mark("submit", previous, c->frontend.pid);
    if (device->shuttingDown()) {
        delete run;
        cancelled = true;
        return kIOReturnNotReady;
    }
    const unsigned rejected = native_adreno_submit_rejection_count;
    const IOReturn result = c->core.dispatch(method, in, size, &reply, sizeof(reply), &device->cp->clock);
    if (result) {
        trace.detail = rejected < native_adreno_submit_rejection_count ?
            native_adreno_submit_rejections[rejected][1] : 0;
        trace.count = previous;
        delete run;
        return result;
    }
    if (run) {
        run->first = uint32_t(reply.fence);
        c->runs = run;
    }
    c->runs->last = uint32_t(reply.fence);
    trace.detail = reply.fence;
    trace.count = c->frontend.pid;
    trace.mark("issued", reply.fence, c->frontend.pid);
    memcpy(out, &reply, sizeof(reply));
    ++device->stats.submit;
    if (c->frontend.role == Role::Probe && device->stats.probePid == c->frontend.pid)
        ++device->stats.probeSubmit;
    return kIOReturnSuccess;
}
} // namespace

// The decoder has already resolved handles and bounds. Both calls are under
// device->gate. The second call runs only after the ring accepted the job.
extern "C" bool radxa_q8b_gpu_scan_writes(const NativeAdrenoVm &vm, uint64_t base,
                                    const NativeAdrenoSubmitManifest *manifest,
                                    const NativeAdrenoSubmitImport *imports, size_t count,
                                    uint32_t fence) {
    if (!device || !device->scan.mode) return true;
    auto &scan = device->scan;
    if (!fence && (scan.mode != 2 || !scan.leased())) return true;
    auto *owner = device->connections;
    while (owner && owner->base != base) owner = owner->next;
    const bool ws = owner && owner->role == Role::WindowServer && owner->space->vm() == &vm;
    auto write = [&](uint64_t handle, unsigned offset, unsigned pages) {
        const auto *memory = vm.qcomMacosWritableImport(handle);
        if (!memory) return true;
        if (!pages) pages = unsigned(memory->bytes() >> 12);
        const uint64_t first = uint64_t(offset) << 12;
        const uint64_t end = first + (uint64_t(pages) << 12);
        if (scan.mode == 2 && !scan.checkWrite(*memory, first, end, fence)) return false;
        if (fence && ws) scan.record(*owner, handle, *memory, offset, pages, fence, manifest ? 1 : 2);
        return true;
    };
    if (manifest && manifest->complete) {
        for (unsigned i = 0; i < manifest->count; ++i) {
            const auto &entry = manifest->entries[i];
            if ((entry.access & 2u) && !write(entry.vm_handle, entry.offset_pages, entry.page_count))
                return false;
        }
    } else if (imports) {
        for (size_t i = 0; i < count; ++i) {
            if ((imports[i].mode & 2u) && !write(imports[i].handle, 0, 0)) return false;
        }
    } else {
        if (fence && ws && scan.incomplete++ < 4)
            IOLog("[Q8B] gpu-scan ws=%d unknown=%u count=%u reasons=%x\n", owner->pid, fence,
                  manifest ? manifest->count : 0, manifest ? manifest->reasons : 0);
        // Legacy unscoped submits and truncated manifests can write any
        // writable import of this VM. They never prove a producer identity.
        if (scan.mode == 2)
            return vm.qcomMacosVisitWritableImports([&](const NativeAdrenoMemory &memory) {
                return scan.checkWrite(memory, 0, memory.bytes(), fence);
            });
    }
    return true;
}

// NativeAdrenoSubmit calls here while holding the device lock, after acquire.
extern "C" void radxa_q8b_gpu_job_done(int32_t pid, uint64_t queue, uint32_t fence) {
    if (!device || queue < NativeAdrenoQueueRange || fence <= kBootFence) return;
    for (auto *c = device->connections; c; c = c->next) {
        if (c->pid != pid || queue - c->base >= NativeAdrenoQueueRange) continue;
        const auto *run = c->findFence(fence);
        if (!run) return;
        const Frontend front = run->frontend;
        if (device->scan.mode) device->scan.complete(c->base, fence);
        auto &stats = device->stats;
        ++stats.done;
        if (front.role == Role::Probe && stats.probePid == front.pid) ++stats.probeDone;
        if (front.role == Role::WindowServer && stats.compositor == front.pid) ++stats.compositeDone;
        if (front.role == Role::PlatformApp) ++stats.appDone;
        ClientTrace(ClientEvent::Done, front.role, 0, pid).finish(kIOReturnSuccess, "retired", fence, front.pid);
        return;
    }
}

class NativeAdrenoGpuPublished : public IOService {
    OSDeclareDefaultStructors(NativeAdrenoGpuPublished)
public:
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;
    void systemWillShutdown(IOOptionBits specifier) override;
};

// XNU merges user map flags after clientMemoryForType. Enforce the target task
// and cache attribute at the descriptor, including the reference lookup on unmap.
class RadxaQ8BAdrenoView : public IOSubMemoryDescriptor {
    OSDeclareDefaultStructors(RadxaQ8BAdrenoView)
public:
    uint32_t token = 0;
    Role role = Role::Denied;
    RadxaQ8BAdrenoView *next = nullptr;
    auto *backing() const { return _parent; }
    IOMemoryMap *makeMapping(IOMemoryDescriptor *owner, task_t task, IOVirtualAddress request,
                             IOOptionBits options, IOByteCount offset, IOByteCount length) override {
        auto *map = reinterpret_cast<IOMemoryMap *>(request);
        const bool unmap = options & kIOMapReference;
        ClientTrace trace(unmap ? ClientEvent::Unmap : ClientEvent::Map, role);
        const auto size = map->getSize();
        constexpr IOOptionBits allowed = kIOMap64Bit | kIOMapAnywhere | kIOMapReference | kIOMapCacheMask;
        const auto cache = options & kIOMapCacheMask;
        const char *denial = nullptr;
        if (device->shuttingDown()) denial = "shutdown";
        else if (owner != this || task != current_task() || task == kernel_task) denial = "task";
        else if ((options & ~allowed) || !(options & kIOMap64Bit)) denial = "flags";
        else if (cache && cache != kIOMapWriteCombineCache) denial = "cache";
        else if (offset || length || size != getLength()) denial = "range";
        if (denial) {
            map->release();
            trace.finish(kIOReturnNotPermitted, denial, size, options & allowed);
            return nullptr;
        }
        trace.mark("begin", size, options & allowed);
        auto *result = IOSubMemoryDescriptor::makeMapping(owner, task, request, options, offset, length);
        trace.finish(result ? kIOReturnSuccess : kIOReturnIOError, "out", size, options & allowed);
        return result;
    }
};

class RadxaQ8BAdrenoClient : public IOUserClient {
    OSDeclareDefaultStructors(RadxaQ8BAdrenoClient)
    friend IOReturn radxa_q8b_gpu_open(IOService *, task_t, void *, UInt32, OSDictionary *, IOUserClient **);

    task_t owner = TASK_NULL;
    Role admittedRole = Role::Denied;
    int admittedPid = 0;
    Connection *connection = nullptr;
    RadxaQ8BAdrenoView *views = nullptr;
    bool active() const {
        return connection && !isInactive() && !__atomic_load_n(&closed, __ATOMIC_ACQUIRE);
    }
    unsigned dropViews(uint32_t token);
    IOReturn disconnect();

public:
    IOReturn clientMemoryForType(UInt32, IOOptionBits *, IOMemoryDescriptor **) override;
    IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *,
                            OSObject *, void *) override;
    IOReturn clientClose() override;
    void stop(IOService *) override;
    void free() override;
};

OSDefineMetaClassAndStructors(NativeAdrenoGpuPublished, IOService)
OSDefineMetaClassAndStructors(RadxaQ8BAdrenoView, IOSubMemoryDescriptor)
OSDefineMetaClassAndStructors(RadxaQ8BAdrenoClient, IOUserClient)

static NativeAdrenoGpuPublished *published;

// Caller owns the wired display pages. Once frozen, the page index and
// fence survive GPU unmap/client close until this exact ticket is released.
static int reserveLocked(Device &d, const uint64_t *pages, QcomMacosScanTicket &ticket) {
    auto &scan = d.scan;
    if (d.shuttingDown() || scan.mode != 2) return -2;
    if (!d.healthy() || d.status.faults() || d.cp->ring.preemption()) return -3;
    ScanWriter *match = nullptr;
    if (ticket.serial) {
        for (auto &entry : scan.writers)
            if (entry.serial == ticket.serial) match = &entry;
        if (!match || match->leasedPages != pages || match->pid != ticket.writer ||
            match->fence != ticket.target || match->fingerprint != ticket.fingerprint) return -1;
    } else {
        if (ticket.writer || ticket.target || ticket.done || ticket.fingerprint) return -1;
        const uint32_t fp = qcom_macos_scan_fingerprint(pages, kScanPages);
        if (!fp) return -1;
        unsigned candidates = 0, live = 0;
        for (auto &entry : scan.writers) {
            if (entry.serial || entry.fence <= scan.lastTarget || entry.fingerprint != fp ||
                entry.pid != d.stats.compositor) continue;
            ++candidates;
            auto *c = d.connections;
            while (c && c->base != entry.base) c = c->next;
            if (!c || c->closing || c->quarantined || c->role != Role::WindowServer ||
                !c->findFence(entry.fence)) continue;
            auto *vm = c->space->vm();
            if (!vm || vm->poisoned() || vm->unusable()) return -3;
            const auto *memory = vm->qcomMacosWritableImport(entry.handle);
            if (!memory) continue;
            ++live;
            if (scanIdentity(*memory, pages) == fp && (!match || entry.fence > match->fence)) match = &entry;
        }
        if (!match) {
            if (++scan.misses <= 3 || scan.misses == 64)
                IOLog("[Q8B] gpu-scan miss=%u fp=%08x hash/live=%u/%u last=%u issued=%u\n",
                      scan.misses, fp, candidates, live, scan.lastTarget, d.cp->ring.lastSubmitted());
            return 1;
        }
        if (scan.lastSerial == UINT32_MAX) return -4;
        match->serial = ++scan.lastSerial;
        match->leasedPages = pages;
        ticket = {match->pid, match->serial, match->fence, 0, match->fingerprint, match->submittedUs, 0};
    }
    auto &ring = d.cp->ring;
    uint32_t seen = 0;
    if (ring.fenceValue(&seen) || seen < kBootFence || seen > ring.lastSubmitted() ||
        seen < ticket.done || ticket.target <= kBootFence || ticket.target > ring.lastSubmitted())
        return -3;
    ticket.done = seen;
    if (seen < ticket.target) {
        if (++scan.pending <= 3)
            IOLog("[Q8B] gpu-scan pending=%u target=%u done=%u\n", ticket.serial, ticket.target, seen);
        return 1;
    }
    // This non-waiting sweep performs the normal import acquire and invokes
    // radxa_q8b_gpu_job_done. Never call collect(), which can drain closing VMs.
    if (!match->completed) {
        const IOReturn rc = d.submit.retireCompleted();
        d.snapshot();
        if (rc || !match->completed) return -3;
    }
    if (!d.healthy() || d.shuttingDown()) return -2;
    ticket.completedUs = match->completedUs;
    if (ticket.target > scan.lastTarget) scan.lastTarget = ticket.target;
    return 0;
}

extern "C" int radxa_q8b_gpu_scan_reserve(const uint64_t *pages, unsigned count, QcomMacosScanTicket *ticket) {
    if (!pages || count != kScanPages || !ticket) return -1;
    if (!__atomic_load_n(&published, __ATOMIC_ACQUIRE)) return 1;
    if (device->shuttingDown() || device->scan.mode != 2) return -2;
    // Display lock -> GPU gate. A contended XNU mutex donates priority to
    // its holder. Polling TryLock from the workloop can starve behind submits.
    // GPU writers drop this gate before waiting for a display lease. The GOP
    // fence wake only signals an event source and PM restores outside the gate.
    auto &scan = device->scan;
    const uint64_t start = native_adreno_now_us();
    const unsigned owner = __atomic_load_n(&scan.gateOwner, __ATOMIC_ACQUIRE);
    IOLockLock(device->gate);
    const uint64_t elapsed = native_adreno_now_us() - start;
    const bool first = !ticket->serial && !scan.retrying;
    const int result = reserveLocked(*device, pages, *ticket);
    scan.retrying = result == 1 && !ticket->serial;
    bool report = false;
    if (first) {
        ++scan.frames;
        if (elapsed > scan.maxWait) scan.maxWait = elapsed;
        if (elapsed >= 10000) ++scan.slow;
        report = scan.frames <= 3 || (elapsed >= 10000 && scan.slow <= 8) || result < 0;
    }
    const unsigned frame = scan.frames;
    IOLockUnlock(device->gate);
    if (report) {
        const char *op = owner ? actionNames[(owner >> 16) - 1] : "idle";
        const char *role = owner ? roleNames[(owner >> 8) & 255u] : "none";
        IOLog("[Q8B] gpu-scan gate frame=%u us=%llu op=%s r=%s m=%u rc=%d serial=%u target=%u\n",
              frame, (unsigned long long)elapsed, op, role, owner & 255u, result, ticket->serial, ticket->target);
    }
    return result;
}

extern "C" void radxa_q8b_gpu_scan_release(const QcomMacosScanTicket *ticket) {
    if (!ticket || !ticket->serial || !__atomic_load_n(&published, __ATOMIC_ACQUIRE)) return;
    IOLockLock(device->gate);
    for (auto &entry : device->scan.writers) {
        if (entry.serial == ticket->serial && entry.pid == ticket->writer &&
            entry.fence == ticket->target && entry.fingerprint == ticket->fingerprint) {
            entry.clear();
            break;
        }
    }
    IOLockUnlock(device->gate);
}

static const char *shutdownFailure;

extern "C" const char *radxa_q8b_gpu_shutdown_failure() {
    return __atomic_load_n(&shutdownFailure, __ATOMIC_ACQUIRE);
}

// The single PM owner freezes the last published sample even on gate timeout.
// Point 59 reads this row synchronously and also requests the real DPU status.
static void reportShutdownFailure(const ClientTrace &trace, IOReturn result) {
    static char row[256];
    RadxaQ8BGpuClients clients{};
    radxa_q8b_gpu_clients(clients);
    snprintf(row, sizeof row, "[q8b-gpu] mode=%u stage=59 stop=client phase=%s rc=%x retain=1"
             " drained=%u/%u errors=%u last=%u/%x detail=%llu/%llu",
             device->mode, trace.stage, uint32_t(result), clients.submit, clients.done,
             clients.failed, clients.method, clients.result,
             (unsigned long long)trace.detail, (unsigned long long)trace.count);
    __atomic_store_n(&shutdownFailure, row, __ATOMIC_RELEASE);
    radxa_q8b_gpu_point(59);
}

void NativeAdrenoGpuPublished::systemWillShutdown(IOOptionBits specifier) {
    const bool halt = specifier == kIOMessageSystemWillPowerOff || specifier == kIOMessageSystemWillRestart;
    if (halt && this == __atomic_load_n(&published, __ATOMIC_ACQUIRE) &&
        !__atomic_exchange_n(&device->stopping, 1u, __ATOMIC_ACQ_REL)) {
        ClientTrace trace(ClientEvent::Shutdown, Role::Kernel, 0, 0);
        ShutdownBudget budget;
        trace.mark("lock");
        IOReturn result = kIOReturnTimeout;
        while (!budget.expired()) {
            if (IOLockTryLock(device->gate)) {
                trace.mark("held");
                result = shutdownDrain(*device, budget, trace);
                device->record(0, result);
                IOLockUnlock(device->gate);
                break;
            }
            if (!budget.pause()) break;
        }
        if (!result && !radxa_q8b_gpu_healthy()) {
            trace.stage = "health";
            result = kIOReturnNotReady;
        }
        if (!result && device->scan.mode == 2) {
            // Restore the firmware buffer outside the GPU gate. A successful
            // restore releases the display's leases back through this gate.
            trace.mark("display", trace.detail, trace.count);
            const bool restored = radxa_q8b_dpu_shutdown();
            IOLockLock(device->gate);
            const auto &scan = device->scan;
            IOLog("[Q8B] gpu-scan stop frames=%u slow=%u max-us=%llu miss=%u pending=%u blocked=%u\n",
                  scan.frames, scan.slow, (unsigned long long)scan.maxWait, scan.misses,
                  scan.pending, scan.conflicts);
            const bool leased = scan.leased();
            if (!restored || leased || !device->healthy()) {
                if (restored) trace.stage = leased ? "lease" : "health";
                result = device->record(0, kIOReturnIOError);
            } else {
                for (auto &entry : device->scan.writers) entry.clear();
            }
            IOLockUnlock(device->gate);
        }
        unsigned terminal = 0;
        if (!result) {
            trace.stage = "gmu";
            terminal = radxa_q8b_gpu_clients_stopped();
            if (terminal != 55) result = kIOReturnIOError;
        }
        if (result && !terminal) reportShutdownFailure(trace, result);
        trace.finish(result, result ? trace.stage : "safe", trace.detail, trace.count);
    }
    IOService::systemWillShutdown(specifier);
}

// Both providers pass their own IOServiceOpen receiver. The shared GPU
// publisher owns the ring and PM state independently of the client parent.
IOReturn radxa_q8b_gpu_open(IOService *provider, task_t task, void *security, UInt32 type,
                      OSDictionary *properties, IOUserClient **out) {
    ClientTrace trace(ClientEvent::Open, Role::Denied);
    trace.mark("enter", type == kOpenType);
    if (!out) return trace.finish(kIOReturnBadArgument, "output");
    *out = nullptr;
    if (type != kOpenType) return trace.finish(kIOReturnUnsupported, "type");
    auto *service = __atomic_load_n(&published, __ATOMIC_ACQUIRE);
    if (!provider || !service || service->isInactive() || provider->isInactive() ||
        device->shuttingDown() || !radxa_q8b_gpu_healthy())
        return trace.finish(kIOReturnNotReady, "service");
    if (device->mode == 3 ? provider != service : !provider->metaCast("IOAccelerator"))
        return trace.finish(kIOReturnUnsupported, "provider", device->mode);
    uint64_t unique = 0;
    const auto identity = caller(task, &unique);
    const Role role = identity.role;
    if (role == Role::Denied) return trace.finish(kIOReturnNotPermitted, identity.step);
    trace.role = role;
    trace.sampled = ticket(trace.quota().calls, 3);
    trace.mark("auth");
    auto *client = OSTypeAlloc(RadxaQ8BAdrenoClient);
    if (!client) return trace.finish(kIOReturnNoMemory, "client");
    if (!client->initWithTask(task, security, type, properties) ||
        !client->setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue) ||
        !client->setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanTrue) ||
        !client->setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanTrue)) {
        client->release();
        return trace.finish(kIOReturnNotOpen, "init");
    }
    task_reference(task);
    client->owner = task;
    client->admittedRole = role;
    client->admittedPid = trace.pid;
    const bool attached = client->attach(provider);
    if (!attached || !client->start(provider)) {
        if (attached) client->detach(provider);
        client->release();
        return trace.finish(kIOReturnNotOpen, attached ? "start" : "attach");
    }
    trace.mark("provider", device->mode, client->getProvider() == provider);
    trace.mark("context", sizeof(Connection));
    auto *c = new Connection;
    IOReturn result = kIOReturnNoMemory;
    if (c) {
        c->role = role;
        c->pid = proc_selfpid();
        c->unique = unique;
        trace.mark("lock");
        device->lock(trace);
        trace.mark("held");
        result = provider->isInactive() || client->isInactive() || client->getProvider() != provider ||
                 device->shuttingDown()
            ? kIOReturnNotReady : device->record(0, device->mount(c, trace));
        if (!result) client->connection = c;
        device->unlock();
    }
    if (result) {
        delete c;
        client->stop(provider);
        client->detach(provider);
        client->release();
        return trace.finish(result);
    }
    *out = client;
    return trace.finish(kIOReturnSuccess);
}

IOReturn NativeAdrenoGpuPublished::newUserClient(task_t task, void *security, UInt32 type,
                                                 OSDictionary *properties, IOUserClient **out) {
    return radxa_q8b_gpu_open(this, task, security, type, properties, out);
}

// Called by SoftwareMetal after a successful worker handshake. A pairing
// labels subsequent submissions only. Admission always checks the worker.
void radxa_q8b_gpu_render_pair(int frontendPid, int rendererPid) {
    if (!__atomic_load_n(&published, __ATOMIC_ACQUIRE) || device->mode != 3 || device->shuttingDown() ||
        frontendPid <= 1 || rendererPid <= 1 || frontendPid == rendererPid ||
        proc_selfpid() != rendererPid || !radxa_q8b_gpu_healthy()) return;
    uint64_t worker = 0;
    const auto renderer = caller(current_task(), &worker);
    if (renderer.role != Role::Renderer || !worker) {
        ClientTrace(ClientEvent::Pair, Role::Denied).finish(kIOReturnNotPermitted, renderer.step, uint32_t(frontendPid));
        return;
    }
    proc_t front = proc_find(frontendPid);
    const auto identity = front ? identify(front) : Identity{Role::Denied, "front-proc"};
    const Role role = identity.role;
    if (front) proc_rele(front);
    ClientTrace trace(ClientEvent::Pair, role);
    const bool known = role == Role::Probe || role == Role::WindowServer;
    const Frontend label = known ? Frontend{role, uint32_t(frontendPid)}
                                 : Frontend{Role::Renderer, uint32_t(rendererPid)};
    trace.mark("lock", uint32_t(frontendPid));
    device->lock(trace);
    trace.mark("held", uint32_t(frontendPid));
    RenderPair *slot = nullptr;
    for (auto &pair : device->pairs) {
        if (pair.worker == worker) slot = &pair;
    }
    if (!slot && known) slot = &device->pairs[device->nextPair++ % kRenderGroups];
    if (slot) *slot = known ? RenderPair{worker, label} : RenderPair{};
    for (auto *c = device->connections; c; c = c->next) {
        if (!c->closing && c->role == Role::Renderer && c->unique == worker)
            c->frontend = label;
    }
    device->observe(label);
    device->snapshot();
    device->unlock();
    trace.finish(role == Role::Denied ? kIOReturnNotPermitted : kIOReturnSuccess,
                 known ? "paired" : role == Role::Denied ? identity.step : "other", uint32_t(frontendPid));
}

IOReturn RadxaQ8BAdrenoClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                              IOMemoryDescriptor **memory) {
    ClientTrace trace(ClientEvent::View, admittedRole);
    trace.mark("enter");
    if (!options || !memory) return trace.finish(kIOReturnBadArgument, "output");
    *memory = nullptr;
    if (device->shuttingDown()) return trace.finish(kIOReturnNotReady, "shutdown");
    const auto identity = caller(owner);
    const Role role = identity.role;
    if (role == Role::Denied) return trace.finish(kIOReturnNotPermitted, identity.step);
    trace.mark("lock");
    device->lock(trace);
    trace.mark("held");
    IOReturn result = kIOReturnNotOpen;
    if (!device->shuttingDown() && active() && role == connection->role &&
        connection->pid == proc_selfpid() && device->healthy()) {
        auto *bo = connection->core.memoryForToken(type);
        result = kIOReturnBadArgument;
        trace.stage = "lease";
        if (bo && !bo->imported() && !bo->quarantined() && bo->descriptor() && !bo->poolGrant()) {
            trace.detail = bo->bytes();
            trace.count = connection->core.mappingLeases(type);
            auto *view = views;
            while (view && view->token != type) view = view->next;
            if (!view) {
                trace.mark("alloc", trace.detail, trace.count);
                view = OSTypeAlloc(RadxaQ8BAdrenoView);
                if (view && view->initSubRange(bo->descriptor(), 0, bo->bytes(), kIODirectionInOut)) {
                    view->role = role;
                    view->token = type;
                    view->next = views;
                    views = view;
                } else {
                    OSSafeReleaseNULL(view);
                }
            }
            result = kIOReturnNoMemory;
            if (view && view->backing() == bo->descriptor()) {
                view->retain();
                *memory = view;
                *options = kIOMapAnywhere | kIOMapWriteCombineCache;
                result = kIOReturnSuccess;
            }
        }
    }
    device->unlock();
    return trace.finish(result, nullptr, trace.detail, trace.count);
}

unsigned RadxaQ8BAdrenoClient::dropViews(uint32_t token) {
    unsigned removed = 0;
    for (auto **p = &views; *p;) {
        auto *view = *p;
        if (token && view->token != token) {
            p = &view->next;
            continue;
        }
        *p = view->next;
        // IOSubMemoryDescriptor delegates the actual mapping to its parent.
        while (auto *map = removeMappingForDescriptor(view->backing())) {
            map->release();
            ++removed;
        }
        view->release();
        if (token) break;
    }
    return removed;
}

IOReturn RadxaQ8BAdrenoClient::externalMethod(uint32_t method, IOExternalMethodArguments *args,
                                         IOExternalMethodDispatch *dispatchTable, OSObject *target,
                                         void *reference) {
    ClientTrace trace(ClientEvent::Abi, admittedRole, method);
    trace.mark("enter", args ? args->structureInputSize : 0, args ? args->structureOutputSize : 0);
    if (device->shuttingDown()) return trace.finish(kIOReturnNotReady, "shutdown");
    if (method < NativeAdrenoMethodQuery || method > NativeAdrenoMethodSubmitManifestFlex)
        return trace.finish(kIOReturnUnsupported, "selector");
    if (!args || dispatchTable || target || reference || args->scalarInputCount || args->scalarOutputCount ||
        args->asyncWakePort || args->asyncReference || args->asyncReferenceCount ||
        args->structureInputDescriptor || args->structureOutputDescriptor ||
        args->structureOutputDescriptorSize || args->structureVariableOutputData)
        return trace.finish(kIOReturnBadArgument, "shape");
    const auto identity = caller(owner);
    const Role role = identity.role;
    if (role == Role::Denied) return trace.finish(kIOReturnNotPermitted, identity.step);
    trace.mark("lock");
    device->lock(trace);
    trace.mark("held");
    IOReturn result = kIOReturnNotOpen;
    if (device->shuttingDown()) {
        result = kIOReturnNotReady;
        trace.stage = "shutdown";
    } else if (active() && role == connection->role && connection->pid == proc_selfpid()) {
        const bool refresh = submission(method) || method == NativeAdrenoMethodWaitFence;
        bool cancelled = false;
        result = device->healthy() || method == NativeAdrenoMethodGetStatus ? kIOReturnSuccess : kIOReturnNotReady;
        if (!result && refresh) {
            trace.mark("collect", device->stats.submit, device->stats.done);
            result = device->collect();
        }
        if (!result) {
            const auto base = connection->base;
            uint64_t start = 0;
            for (unsigned retry = 0; ; ++retry) {
                device->scan.blocked = false;
                result = dispatch(connection, method, args, trace, cancelled);
                if (result != kIOReturnBusy || !device->scan.blocked) break;
                // No WPTR write was made. Drop the lock and the tentative
                // FenceRun before waiting. Another VM can submit in between.
                if (!retry) start = native_adreno_now_us();
                if (retry == 100 || native_adreno_now_us() - start >= 100000) {
                    trace.stage = "scan-busy";
                    break;
                }
                device->unlock();
                IOSleep(1);
                device->lock(trace);
                cancelled = device->shuttingDown();
                if (cancelled || !device->healthy() || !active() ||
                    connection->base != base || connection->role != role ||
                    connection->pid != proc_selfpid()) {
                    result = kIOReturnNotReady;
                    break;
                }
            }
        }
        if (!result && refresh) {
            // An accepted submission already has a fence. Preserve that reply
            // even if a later completion pass discovers a device failure.
            trace.mark("retire", device->stats.submit, device->stats.done);
            const IOReturn progress = device->collect();
            if (progress) {
                device->record(0, progress);
                trace.finish(progress, "retire");
            }
            if (method == NativeAdrenoMethodWaitFence) {
                trace.detail = device->stats.submit;
                trace.count = device->stats.done;
            }
        }
        if (!result && method == NativeAdrenoMethodBoCpuUnmap) {
            NativeAdrenoAbiBoCpuUnmap request;
            memcpy(&request, args->structureInput, sizeof(request));
            trace.detail = connection->core.mappingLeases(request.token);
            trace.count = 0;
            if (!trace.detail) trace.count = dropViews(request.token);
        }
        // A real device failure can also return NotReady. Only an explicit
        // shutdown cancellation skips error accounting, even if PM raced us.
        if (cancelled) {
            trace.stage = "shutdown";
            device->snapshot();
        } else {
            device->record(method, result);
        }
    }
    device->unlock();
    return trace.finish(result, nullptr, trace.detail, trace.count);
}

IOReturn RadxaQ8BAdrenoClient::disconnect() {
    if (!owner || device->shuttingDown()) return kIOReturnSuccess;
    ClientTrace trace(ClientEvent::Close, admittedRole, 0, admittedPid);
    trace.mark("lock");
    device->lock(trace);
    trace.mark("held");
    IOReturn result = kIOReturnSuccess;
    if (connection && !device->shuttingDown()) {
        trace.detail = dropViews(0);
        auto *c = connection;
        trace.count = c->core.liveObjects();
        trace.mark("drain", trace.detail, trace.count);
        c->closing = true;
        connection = nullptr;
        result = device->record(0, device->collect(c));
    }
    device->unlock();
    return trace.finish(result, nullptr, trace.detail, trace.count);
}

IOReturn RadxaQ8BAdrenoClient::clientClose() {
    const IOReturn result = disconnect();
    terminate();
    return result;
}

void RadxaQ8BAdrenoClient::stop(IOService *provider) {
    disconnect();
    IOUserClient::stop(provider);
}

void RadxaQ8BAdrenoClient::free() {
    disconnect();
    if (owner) task_deallocate(owner);
    IOUserClient::free();
}

void radxa_q8b_gpu_clients(RadxaQ8BGpuClients &stats) {
    stats = {};
    if (!__atomic_load_n(&published, __ATOMIC_ACQUIRE)) return;
    // BootLog and UART may run while a submission is stalled or at shutdown.
    auto flags = IOSimpleLockLockDisableInterrupt(device->sampleLock);
    stats = device->sample;
    IOSimpleLockUnlockEnableInterrupt(device->sampleLock, flags);
    if (!stats.probePid) stats.probePid = __atomic_load_n(&probePid, __ATOMIC_ACQUIRE);
}

void radxa_q8b_gpu_client_probe(int pid, bool started) {
    if (pid <= 1 || !started) return;
    uint32_t empty = 0;
    __atomic_compare_exchange_n(&probePid, &empty, uint32_t(pid), false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

bool radxa_q8b_gpu_publish(RadxaQ8BAdrenoCp &cp, unsigned mode, unsigned bits) {
    if ((mode != 3 && mode != 4) || bits <= 32 || bits > 48 || bits != NativeAdrenoGpuContextInputBits() ||
        !radxa_q8b_gpu_healthy() || !cp.clock.now_us || !cp.gmu || cp.error || cp.stage != 89 ||
        cp.seen != kBootFence || cp.fence != kBootFence || cp.ring.poisoned() ||
        cp.ring.lastSubmitted() != kBootFence || cp.ring.completedFence() != kBootFence ||
        __atomic_load_n(&published, __ATOMIC_ACQUIRE)) return false;
    uint32_t hardware = 0;
    if (cp.ring.fenceValue(&hardware) || hardware != kBootFence) return false;

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return false;
    qcom_macos_client_static_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) return false;
    auto *root = IOService::getResourceService();
    auto *service = OSTypeAlloc(NativeAdrenoGpuPublished);
    auto *d = new Device;
    bool attached = false;
    bool ready = false;
    if (root && d && service) {
        d->cp = &cp;
        d->mode = mode;
        unsigned scanMode = 0;
        if (mode == 4 && PE_parse_boot_argn("q8b-dpu", &scanMode, sizeof scanMode) &&
            scanMode >= 1 && scanMode <= 3) {
            // Both flip policies use the same exclusive producer leases.
            d->scan.mode = scanMode == 1 ? 1 : 2;
        }
        d->context = NativeAdrenoGpuContextObject();
        d->gate = IOLockAlloc();
        d->sampleLock = IOSimpleLockAlloc();
        d->info = {0x06090000, 0x400000, 0, 0x1fffffffff000ULL,
                   GpuClientVaStart, (1ULL << bits) - GpuClientVaStart,
                   16, 6, 1, 4, NativeAdrenoDeviceClientIova, 0};
        uint32_t vendor = 0x5143;
        const NativeAdrenoTimeIo io{&cp, timerRead};
        attached = d->gate && d->sampleLock && d->context && d->context->outputBits() &&
            !d->timer.attach(&io, NativeAdrenoTimeGmu) &&
            !d->submit.attach(d->context->vm(), &cp.ring) && !d->context->enableSwitching() &&
            !d->submit.setTableSwitching(1, switchTable, d->context) &&
            service->init() && service->setProperty("vendor-id", &vendor, sizeof(vendor)) &&
            service->setProperty("device-id", &d->info.chip_id, sizeof(d->info.chip_id)) &&
            service->attach(root);
        ready = attached && service->start(root);
        if (ready) {
            // The PM root enumerates only power-plane members for halt/restart.
            service->PMinit();
            root->joinPMtree(service);
            if (!service->inPlane(gIOPowerPlane)) {
                service->PMstop();
                service->stop(root);
                ready = false;
            }
        }
    }
    if (!ready) {
        if (attached) service->detach(root);
        OSSafeReleaseNULL(service);
        if (d && d->gate) IOLockFree(d->gate);
        if (d && d->sampleLock) IOSimpleLockFree(d->sampleLock);
        delete d;
        return false;
    }
    device = d;
    service->setName("NativeAdrenoGpu");
    __atomic_store_n(&published, service, __ATOMIC_RELEASE);
    service->registerService();
    return true;
}
