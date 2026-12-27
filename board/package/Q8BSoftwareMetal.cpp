// SPDX-License-Identifier: BSD-2-Clause-Patent
// Publish one accelerator. The optional native plugin uses its own IOKit
// transport, while XnuCpuMetal pairs each frontend with a local renderer.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/proc_private.h>
#include <sys/trust_caches.h>
#include <sys/vnode.h>
#ifdef Q8B_BUILD_ADRENO
#include "Q8BAdreno.h"
IOReturn q8b_gpu_open(IOService *, task_t, void *, UInt32, OSDictionary *, IOUserClient **);
void q8b_gpu_render_pair(int, int);
#endif

extern kmod_info_t g_kernel_kmod_info;
extern "C" void q8b_metal_static_init() __asm__("__GLOBAL__sub_I_Q8BSoftwareMetal.cpp");

// This base class adds no fields or operational overrides in the 26C5035r
// IOGraphicsFamily. The build checks its metadata and each inherited slot.
class IOAccelerator : public IOService {
    OSDeclareAbstractStructors(IOAccelerator)
};
static_assert(sizeof(IOAccelerator) == 136);

namespace {
bool nativePlugin;
const char *model = "Q8B CPU renderer (lavapipe)";
constexpr UInt32 kFrontend = 0x5138434c;
constexpr UInt32 kRenderer = 0x51385356;
constexpr UInt32 kManager = 0x51384d47;
constexpr unsigned kMaxGroups = 32;
constexpr unsigned kMaxOpenLogs = 24;
constexpr mach_vm_size_t kRingBytes = 8 * 1024 * 1024;
constexpr uid_t kWindowServerUID = 88;
constexpr char kRenderPath[] =
    "/Library/GPUBundles/XnuCpuMetal.bundle/Contents/Helpers/q8b-renderd";
constexpr char kRenderIdentifier[] = "org.unixnu.q8b.renderd";

bool windowServerCredential(kauth_cred_t cred) {
    return kauth_cred_getuid(cred) == kWindowServerUID &&
           kauth_cred_getruid(cred) == kWindowServerUID &&
           kauth_cred_getsvuid(cred) == kWindowServerUID;
}

bool validRendererCredentials() {
    constexpr uint64_t required = CS_VALID | CS_SIGNED;
    return (proc_selfcsflags() & (required | CS_DEBUGGED)) == required &&
           windowServerCredential(kauth_cred_get()) &&
           windowServerCredential(current_cached_proc_cred(nullptr));
}

// The board installs the bundle under SIP protection on the Data volume.
// Check the live executable and its trusted CDHash. Only use cached vnode names.
const char *rendererDenial(proc_t process) {
    if (!validRendererCredentials()) return "credentials";
    const char *identifier = csproc_get_identity(process);
    if (!identifier || strcmp(identifier, kRenderIdentifier)) return "signing-id";
    const uint8_t *hash = cs_get_cdhash(process);
    TrustCacheQueryToken_t token;
    if (!hash || query_trust_cache(kTCQueryTypeAll, hash, &token) != KERN_SUCCESS)
        return "trust-cache";

    vnode_t executable = proc_getexecutablevnode_noblock(process);
    if (!executable) return "executable";
    char path[256];
    size_t length = sizeof(path);
    bool matches = vnode_isreg(executable) &&
        !vn_getpath_ext(executable, nullptr, path, &length,
                        VN_GETPATH_NO_PROCROOT | VN_GETPATH_CHECK_MOVED) &&
        length == sizeof(kRenderPath) && !memcmp(path, kRenderPath, sizeof(kRenderPath));
    vnode_put(executable);
    return matches ? nullptr : "path";
}
} // namespace

class Q8BRenderUserClient;
class Q8BRenderBuffer;

class Q8BSoftwareMetal : public IOAccelerator {
    OSDeclareDefaultStructors(Q8BSoftwareMetal)
    friend class Q8BRenderUserClient;
    friend class Q8BRenderBuffer;

    IOLock *gate = nullptr;
    unsigned buffers = 0;
    unsigned managers = 0;
    unsigned openLogs = 0;
    // Borrowed only under gate. Close removes the entry before dropping its ring.
    Q8BRenderUserClient *waiting[kMaxGroups] = {};
    unsigned pending = 0;

    void removeWaiting(unsigned index);
    unsigned findWaiting(task_t renderer) const;
    IOReturn connect(Q8BRenderUserClient *client);
    IOReturn reportOpen(UInt32 type, IOReturn result, const char *stage);

public:
    bool start(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;
};

class Q8BRenderBuffer : public IOBufferMemoryDescriptor {
    OSDeclareDefaultStructors(Q8BRenderBuffer)
    friend class Q8BSoftwareMetal;
    friend class Q8BRenderUserClient;

    // Protected by service->gate. The state is outside the mapped VM object.
    enum State : uint64_t { Waiting = 0, Paired = 1, Disconnected = 2 };
    State state = Waiting;
    Q8BSoftwareMetal *service = nullptr;

    IOReturn allocateRing(Q8BSoftwareMetal *provider);
    IOMemoryMap *makeMapping(IOMemoryDescriptor *, task_t, IOVirtualAddress,
                             IOOptionBits, IOByteCount, IOByteCount) override;
    void free() override;
};

class Q8BRenderUserClient : public IOUserClient {
    OSDeclareDefaultStructors(Q8BRenderUserClient)
    friend class Q8BSoftwareMetal;

    Q8BSoftwareMetal *service = nullptr;
    task_t ownerTask = TASK_NULL;
    int ownerPid = 0;
    UInt32 role = 0;
    bool connected = false;
    Q8BRenderBuffer *ring = nullptr;

    bool callerAllowed() const;
    bool isClosing() const;
    void disconnect();

public:
    IOReturn clientClose() override;
    void stop(IOService *) override;
    void free() override;
    IOReturn clientMemoryForType(UInt32, IOOptionBits *, IOMemoryDescriptor **) override;
    IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *,
                            OSObject *, void *) override;
};

OSDefineMetaClassAndStructors(Q8BSoftwareMetal, IOAccelerator)
OSDefineMetaClassAndStructors(Q8BRenderBuffer, IOBufferMemoryDescriptor)
OSDefineMetaClassAndStructors(Q8BRenderUserClient, IOUserClient)

bool Q8BSoftwareMetal::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    gate = IOLockAlloc();
    if (!gate || !setProperty("MetalPluginName", nativePlugin ? "NativeAdrenoMetal" : "XnuCpuMetal") ||
        !setProperty("MetalPluginClassName", nativePlugin ? "NativeAdrenoMetalDevice" : "XnuCpuMetalDevice") ||
        !setProperty("model", model)) {
        IOService::stop(provider);
        return false;
    }
    registerService();
    return true;
}

void Q8BSoftwareMetal::free() {
    if (gate) IOLockFree(gate);
    IOService::free();
}

IOReturn Q8BRenderBuffer::allocateRing(Q8BSoftwareMetal *provider) {
    IOLockLock(provider->gate);
    if (provider->buffers < kMaxGroups) {
        ++provider->buffers;
        provider->retain();
        service = provider;
    }
    IOLockUnlock(provider->gate);
    if (!service) return kIOReturnNoResources;

    // Same initializer as inTaskWithOptions. A null task and pageable storage
    // create a fresh zero-fill VM object without mapping it in the kernel.
    constexpr IOOptionBits options = IOOptionBits(kIODirectionInOut) |
                                     kIOMemoryPageable | kIOMemoryThreadSafe;
    if (!initWithPhysicalMask(TASK_NULL, options, kRingBytes, page_size, 0))
        return kIOReturnNoMemory;
    return kIOReturnSuccess;
}

IOMemoryMap *Q8BRenderBuffer::makeMapping(IOMemoryDescriptor *owner, task_t task,
                                         IOVirtualAddress request, IOOptionBits options,
                                         IOByteCount offset, IOByteCount length) {
    // In this XNU's createMappingInTask, request is an owned kernel IOMemoryMap.
    // IOUserClient::mapClientMemory64 merges user flags AFTER clientMemoryForType.
    // Only allow self-mapping with VM placement, including IOKit's reference lookup on unmap.
    auto *mapping = reinterpret_cast<IOMemoryMap *>(request);
    constexpr IOOptionBits placement = kIOMap64Bit | kIOMapAnywhere;
    if (owner != this || task != current_task() || (options & ~kIOMapReference) != placement ||
        offset || length || mapping->getSize() != kRingBytes) {
        mapping->release();
        return nullptr;
    }
    return IOBufferMemoryDescriptor::makeMapping(owner, task, request, options, offset, length);
}

void Q8BRenderBuffer::free() {
    // Mappings may outlive IOServiceClose. Keep charging the slot until the last release.
    if (service) {
        IOLockLock(service->gate);
        --service->buffers;
        IOLockUnlock(service->gate);
        service->release();
    }
    IOBufferMemoryDescriptor::free();
}

void Q8BSoftwareMetal::removeWaiting(unsigned index) {
    for (unsigned i = index + 1; i < pending; ++i) waiting[i - 1] = waiting[i];
    waiting[--pending] = nullptr;
}

unsigned Q8BSoftwareMetal::findWaiting(task_t renderer) const {
    for (unsigned i = 0; i < pending; ++i) {
        Q8BRenderUserClient *front = waiting[i];
        if (front->ownerTask != renderer && !front->isClosing()) return i;
    }
    return pending;
}

IOReturn Q8BSoftwareMetal::connect(Q8BRenderUserClient *client) {
    Q8BRenderBuffer *fresh = nullptr;
    int frontendPid = 0;
    if (client->role == kFrontend) {
        fresh = OSTypeAlloc(Q8BRenderBuffer);
        if (!fresh) return kIOReturnNoMemory;
        IOReturn result = fresh->allocateRing(this);
        if (result != kIOReturnSuccess) {
            fresh->release();
            return result;
        }
    }

    IOReturn result = kIOReturnSuccess;
    IOLockLock(gate);
    if (isInactive() || client->isClosing()) {
        result = kIOReturnOffline;
    } else if (client->role == kFrontend) {
        client->ring = fresh;
        fresh = nullptr;
        waiting[pending++] = client;
    } else if (client->role == kRenderer) {
        unsigned index = findWaiting(client->ownerTask);
        if (index == pending) {
            result = kIOReturnNotReady;
        } else {
            frontendPid = waiting[index]->ownerPid;
            client->ring = waiting[index]->ring;
            client->ring->retain();
            client->ring->state = Q8BRenderBuffer::Paired;
            removeWaiting(index);
        }
    } else if (managers < kMaxGroups) {
        ++managers;
    } else {
        result = kIOReturnNoResources;
    }
    client->connected = result == kIOReturnSuccess;
    bool logPair = frontendPid && openLogs < kMaxOpenLogs;
    IOLockUnlock(gate);
#ifdef Q8B_BUILD_ADRENO
    if (frontendPid && q8b_gpu_healthy()) q8b_gpu_render_pair(frontendPid, client->ownerPid);
#endif
    if (logPair) IOLog("[Q8B] Metal pair client=%d renderer=%d\n", frontendPid, client->ownerPid);
    OSSafeReleaseNULL(fresh);
    return result;
}

IOReturn Q8BSoftwareMetal::reportOpen(UInt32 type, IOReturn result, const char *stage) {
    IOLockLock(gate);
    bool log = openLogs < kMaxOpenLogs;
    if (log) ++openLogs;
    unsigned count = pending;
    IOLockUnlock(gate);
    if (log) IOLog("[Q8B] render open type=%#x stage=%s result=%#x pending=%u\n",
                   type, stage, result, count);
    return result;
}

IOReturn Q8BSoftwareMetal::newUserClient(task_t task, void *security, UInt32 type,
                                        OSDictionary *properties, IOUserClient **out) {
    if (!out) return kIOReturnBadArgument;
    *out = nullptr;
    if (!gate || isInactive()) return kIOReturnNotReady;
    if (!task || task != current_task() || task == kernel_task)
        return reportOpen(type, kIOReturnNotPermitted, "task");
#ifdef Q8B_BUILD_ADRENO
    if (nativePlugin) {
        const auto result = q8b_gpu_open(this, task, security, type, properties, out);
        return reportOpen(type, result, "adreno");
    }
#endif
    if (type != kFrontend && type != kRenderer && type != kManager)
        return reportOpen(type, kIOReturnUnsupported, "type");
    if (type != kFrontend) {
        proc_t process = proc_self();
        const char *denial = process ? rendererDenial(process) : "process";
        if (process) proc_rele(process);
        if (denial) return reportOpen(type, kIOReturnNotPrivileged, denial);
    }
    if (type == kRenderer) {
        IOLockLock(gate);
        bool ready = findWaiting(task) != pending;
        IOLockUnlock(gate);
        if (!ready) return reportOpen(type, kIOReturnNotReady, "empty");
    }

    auto *client = OSTypeAlloc(Q8BRenderUserClient);
    if (!client) return reportOpen(type, kIOReturnNoMemory, "allocate");
    if (!client->initWithTask(task, security, type, properties) ||
        !client->setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue) ||
        !client->setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanTrue) ||
        !client->setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanTrue)) {
        client->release();
        return reportOpen(type, kIOReturnNotOpen, "init");
    }
    task_reference(task);
    client->ownerTask = task;
    client->ownerPid = proc_selfpid();
    client->role = type;
    retain();
    client->service = this;
    bool attached = client->attach(this);
    if (!attached || !client->start(this)) {
        if (attached) client->detach(this);
        client->release();
        return reportOpen(type, kIOReturnNotOpen, "start");
    }
    IOReturn result = connect(client);
    if (result != kIOReturnSuccess) {
        client->stop(this);
        client->detach(this);
        client->release();
        return reportOpen(type, result, "connect");
    }
    *out = client;
    return reportOpen(type, result, "connected");
}

bool Q8BRenderUserClient::callerAllowed() const {
    return current_task() == ownerTask && (role == kFrontend || validRendererCredentials());
}

bool Q8BRenderUserClient::isClosing() const {
    // XNU marks the IOUserClient closed before invoking clientClose or handling death.
    return isInactive() || __atomic_load_n(&closed, __ATOMIC_ACQUIRE);
}

IOReturn Q8BRenderUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                 IOMemoryDescriptor **memory) {
    if (!memory || !options) return kIOReturnBadArgument;
    *memory = nullptr;
    if (type || role == kManager) return kIOReturnUnsupported;
    if (!callerAllowed()) return kIOReturnNotPermitted;
    IOLockLock(service->gate);
    if (ring && !isClosing()) {
        ring->retain();
        *memory = ring;
        *options = kIOMapAnywhere;
    }
    IOLockUnlock(service->gate);
    return *memory ? kIOReturnSuccess : kIOReturnNotOpen;
}

IOReturn Q8BRenderUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                            IOExternalMethodDispatch *, OSObject *, void *) {
    if (selector != (role == kManager ? 1u : 0u)) return kIOReturnUnsupported;
    if (!args || args->scalarInputCount || args->scalarOutputCount != 1 || !args->scalarOutput ||
        args->asyncWakePort || args->asyncReference || args->asyncReferenceCount ||
        args->structureInputSize || args->structureOutputSize || args->structureInputDescriptor ||
        args->structureOutputDescriptor || args->structureOutputDescriptorSize ||
        args->structureVariableOutputData) return kIOReturnBadArgument;
    if (!callerAllowed()) return kIOReturnNotPermitted;
    IOLockLock(service->gate);
    bool active = connected && !isClosing();
    if (active && role == kManager) {
        uint64_t count = 0;
        for (unsigned i = 0; i < service->pending; ++i) {
            if (!service->waiting[i]->isClosing()) ++count;
        }
        args->scalarOutput[0] = count;
    } else if (active) {
        args->scalarOutput[0] = ring->state;
    }
    IOLockUnlock(service->gate);
    return active ? kIOReturnSuccess : kIOReturnNotOpen;
}

void Q8BRenderUserClient::disconnect() {
    if (!service) return;
    IOLockLock(service->gate);
    Q8BRenderBuffer *old = ring;
    if (old) {
        if (old->state == Q8BRenderBuffer::Waiting) {
            for (unsigned i = 0; i < service->pending; ++i) {
                if (service->waiting[i] == this) {
                    service->removeWaiting(i);
                    break;
                }
            }
        }
        old->state = Q8BRenderBuffer::Disconnected;
        ring = nullptr;
    } else if (connected && role == kManager) {
        --service->managers;
    }
    connected = false;
    IOLockUnlock(service->gate);
    OSSafeReleaseNULL(old);
}

IOReturn Q8BRenderUserClient::clientClose() {
    disconnect();
    terminate();
    return kIOReturnSuccess;
}

void Q8BRenderUserClient::stop(IOService *provider) {
    disconnect();
    IOUserClient::stop(provider);
}

void Q8BRenderUserClient::free() {
    disconnect();
    if (ownerTask) task_deallocate(ownerTask);
    OSSafeReleaseNULL(service);
    IOUserClient::free();
}

extern "C" bool q8b_metal_init() {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("q8b-metal", &enabled, sizeof enabled)) return false;
#ifdef Q8B_BUILD_ADRENO
    unsigned gpu = 0;
    PE_parse_boot_argn("q8b-gpu", &gpu, sizeof gpu);
    if (enabled == 2 && q8b_gpu_native()) {
        nativePlugin = true;
        model = "Qualcomm Adreno 690";
    } else if (enabled == 1 && gpu == 3) {
        model = "Qualcomm Adreno 690 (Turnip)";
    }
#endif
    if (enabled != 1 && !nativePlugin) return false;

    const OSReturn result = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
    const OSSymbol *name = OSSymbol::withCString("IOAccelerator");
    bool available = name && OSMetaClass::getMetaClassWithName(name);
    OSSafeReleaseNULL(name);
    if (!available) {
        IOLog("[Q8B] IOAccelerator unavailable, IOGraphicsFamily=%#x\n", result);
        return false;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return false;
    q8b_metal_static_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) {
        IOLog("[Q8B] Metal class registration failed\n");
        return false;
    }
    IOService *root = IOService::getResourceService();
    Q8BSoftwareMetal *service = OSTypeAlloc(Q8BSoftwareMetal);
    bool registered = false;
    if (!root || !service || !service->init() || !service->attach(root)) {
        IOLog("[Q8B] Metal provider unavailable\n");
    } else if (!service->start(root)) {
        service->detach(root);
        IOLog("[Q8B] Metal start failed\n");
    } else {
        registered = true;
        IOLog("[Q8B] IOAccelerator registered %s\n", nativePlugin ? "NativeAdrenoMetal" : "XnuCpuMetal");
    }
    OSSafeReleaseNULL(service);
    return registered;
}
