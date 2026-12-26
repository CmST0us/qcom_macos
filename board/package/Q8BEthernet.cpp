// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Adapted from UniXNU-sheng/package/ShengEthernet.cpp. See ../UNIXNU-LICENSE.
// IOTimeSyncFamily uses the Ethernet address to form its clock identifier.

#include "Q8BEthernet.h"
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/systm.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IONetworkMedium.h>
#pragma clang diagnostic pop

static_assert(sizeof(IOEthernetController) == Q8B_ETHERNET_CONTROLLER_SIZE,
              "IOEthernetController layout differs from 26C5035r");

extern kmod_info_t g_kernel_kmod_info;
extern "C" void q8b_ethernet_static_init(void) __asm__("__GLOBAL__sub_I_Q8BEthernet.cpp");

class Q8BEthernet;

namespace {

constexpr unsigned minFrame = 14, maxFrame = 1514, queueDepth = 32;
constexpr UInt64 lineRate = 115200; // GENI serial0, before framing overhead
struct Frame {
    unsigned length;
    uint8_t bytes[maxFrame];
};

// One on-board port. The lock and frame storage outlive calls racing stop().
IOLock portLock;
bool lockReady;
Q8BEthernet *port;
Frame frames[queueDepth];

bool tryLockPort()
{
    return __atomic_load_n(&lockReady, __ATOMIC_ACQUIRE) && IOLockTryLock(&portLock);
}

bool boardAddress(IOEthernetAddress &address)
{
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    uint64_t chip = 0;
    if (id && id->getLength() >= sizeof(chip)) {
        memcpy(&chip, id->getBytesNoCopy(), sizeof(chip));
    }
    OSSafeReleaseNULL(chosen);
    if (!chip) return false;

    // FNV-1a over the eight little-endian bytes, then force local unicast.
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (unsigned i = 0; i < sizeof(chip); ++i) {
        hash = (hash ^ ((chip >> (8 * i)) & 0xff)) * 0x100000001b3ULL;
    }
    for (unsigned i = 0; i < sizeof(address.bytes); ++i) {
        address.bytes[i] = static_cast<UInt8>(hash >> (8 * i));
    }
    address.bytes[0] = (address.bytes[0] & 0xfc) | 0x02;
    return true;
}

} // namespace

class Q8BEthernet : public IOEthernetController {
    OSDeclareDefaultStructors(Q8BEthernet)
    friend bool q8b_ethernet_link(bool);
    friend unsigned q8b_ethernet_take(uint8_t *, unsigned);
    friend bool q8b_ethernet_receive(const uint8_t *, unsigned);

    IOEthernetAddress address = {};
    IONetworkInterface *interface = nullptr;
    unsigned head = 0, count = 0;
    unsigned generation = 0;
    bool connected = false, enabled = false;
    bool active = false, reported = false, reporting = false;
    bool receiving = false;

    void setActive(bool up);
    bool updateLink();
    IOReturn setEnabled(bool on);
    UInt32 enqueueFrame(mbuf_t packet);

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;

    // Waiting for IOBSD while attaching to IOResources can deadlock matching.
    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }
    UInt32 getDebuggerLinkStatus() override { return kIONetworkLinkValid; }

    IOReturn getHardwareAddress(IOEthernetAddress *out) override
    {
        if (!out) return kIOReturnBadArgument;
        *out = address;
        return kIOReturnSuccess;
    }

    IOReturn enable(IONetworkInterface *) override { return setEnabled(true); }
    IOReturn disable(IONetworkInterface *) override { return setEnabled(false); }
    IOReturn setPromiscuousMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }
    UInt32 outputPacket(mbuf_t packet, void *) override;
};

OSDefineMetaClassAndStructors(Q8BEthernet, IOEthernetController)

void Q8BEthernet::setActive(bool up)
{
    if (up == active) return;
    __atomic_store_n(&active, up, __ATOMIC_RELEASE);
    if (!up) {
        count = 0;
        __atomic_add_fetch(&generation, 1u, __ATOMIC_RELEASE);
    }
}

// Enter and leave with portLock held. A notification may synchronously re-enter
// enable/disable or outputPacket. Only the outer caller publishes changes.
bool Q8BEthernet::updateLink()
{
    setActive(connected && enabled);
    if (reporting || active == reported) return true;
    reporting = true;
    bool ok = true;
    while (active != reported) {
        const bool next = active;
        IOLockUnlock(&portLock);
        ok = next ? setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, getSelectedMedium(), lineRate)
                  : setLinkStatus(kIONetworkLinkValid, nullptr, 0);
        IOLog("Q8BEthernet: link=%u ok=%u\n", unsigned(next), unsigned(ok));
        IOLockLock(&portLock);
        if (!ok) {
            connected = false;
            setActive(false);
            break;
        }
        reported = next;
    }
    reporting = false;
    return ok;
}

IOReturn Q8BEthernet::setEnabled(bool on)
{
    IOLockLock(&portLock);
    enabled = on && port == this;
    const bool ok = updateLink();
    IOLockUnlock(&portLock);
    return ok ? kIOReturnSuccess : kIOReturnError;
}

extern "C" bool q8b_ethernet_link(bool up)
{
    if (!__atomic_load_n(&lockReady, __ATOMIC_ACQUIRE)) return false;
    IOLockLock(&portLock);
    Q8BEthernet *device = port;
    bool ok = false;
    if (device) {
        device->retain();
        device->connected = up;
        ok = device->updateLink() && port == device && device->connected == up;
    }
    IOLockUnlock(&portLock);
    OSSafeReleaseNULL(device);
    return ok;
}

UInt32 Q8BEthernet::enqueueFrame(mbuf_t packet)
{
    if (!active) return ENETDOWN;
    const size_t length = mbuf_pkthdr_len(packet);
    if (length < minFrame || length > maxFrame) return EMSGSIZE;
    if (count == queueDepth) return ENOBUFS;

    Frame &slot = frames[(head + count) % queueDepth];
    const int error = mbuf_copydata(packet, 0, length, slot.bytes);
    if (error) return static_cast<UInt32>(error);
    slot.length = static_cast<unsigned>(length);
    ++count;
    return 0;
}

// No IOOutputQueue. The interface returns this errno directly to BSD.
UInt32 Q8BEthernet::outputPacket(mbuf_t packet, void *)
{
    if (!packet) return EINVAL;
    UInt32 result;
    if (IOLockTryLock(&portLock)) {
        result = enqueueFrame(packet);
        IOLockUnlock(&portLock);
    } else {
        result = __atomic_load_n(&active, __ATOMIC_ACQUIRE) ? ENOBUFS : ENETDOWN;
    }
    freePacket(packet);
    return result;
}

extern "C" unsigned q8b_ethernet_take(uint8_t *out, unsigned capacity)
{
    if (!out || !tryLockPort()) return 0;
    unsigned length = 0;
    if (port && port->count) {
        const Frame &slot = frames[port->head];
        if (capacity >= slot.length) {
            length = slot.length;
            memcpy(out, slot.bytes, length);
            port->head = (port->head + 1) % queueDepth;
            --port->count;
        }
    }
    IOLockUnlock(&portLock);
    return length;
}

extern "C" bool q8b_ethernet_receive(const uint8_t *frame, unsigned length)
{
    if (!frame || length < minFrame || length > maxFrame || !tryLockPort()) return false;
    Q8BEthernet *device = port;
    if (!device || !device->active || __atomic_test_and_set(&device->receiving, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(&portLock);
        return false;
    }
    const unsigned generation = __atomic_load_n(&device->generation, __ATOMIC_RELAXED);
    IONetworkInterface *target = device->interface;
    device->retain();
    target->retain();
    IOLockUnlock(&portLock);

    mbuf_t packet = device->allocatePacketNoWait(length);
    bool delivered = false;
    // Drop a frame prepared across a suspend or a disconnect/reconnect.
    constexpr UInt32 stateMask = kIONetworkInterfaceRegisteredState | kIONetworkInterfaceDisabledState;
    if (packet && !mbuf_copyback(packet, 0, length, frame, MBUF_DONTWAIT) &&
        (target->getInterfaceState() & stateMask) == kIONetworkInterfaceRegisteredState &&
        __atomic_load_n(&device->generation, __ATOMIC_ACQUIRE) == generation) {
        // inputPacket consumes the mbuf even when it reports zero.
        delivered = target->inputPacket(packet, length) != 0;
    } else if (packet) {
        device->freePacket(packet);
    }
    __atomic_clear(&device->receiving, __ATOMIC_RELEASE);
    target->release();
    device->release();
    return delivered;
}

bool Q8BEthernet::start(IOService *provider)
{
    if (!boardAddress(address)) {
        IOLog("Q8BEthernet: missing board ID\n");
        return false;
    }
    if (!IOEthernetController::start(provider)) return false;

    OSDictionary *media = OSDictionary::withCapacity(1);
    IONetworkMedium *medium = IONetworkMedium::medium(kIOMediumEthernetAuto, lineRate);
    const bool ready = media && medium && IONetworkMedium::addMedium(media, medium) &&
                       publishMediumDictionary(media) && setSelectedMedium(medium);
    OSSafeReleaseNULL(medium);
    OSSafeReleaseNULL(media);

    // The family creates its standard IOEthernetInterface. Publish only once
    // the address and inactive link are available for matching and BSD naming.
    if (!ready || !setProperty("IOBuiltin", true) || !attachInterface(&interface, false) ||
        !setLinkStatus(kIONetworkLinkValid, nullptr, 0)) {
        stop(provider);
        return false;
    }
    IOLockLock(&portLock);
    port = this;
    IOLockUnlock(&portLock);
    interface->registerService();
    return true;
}

void Q8BEthernet::stop(IOService *provider)
{
    IOLockLock(&portLock);
    if (port == this) port = nullptr;
    connected = enabled = false;
    updateLink();
    IOLockUnlock(&portLock);
    if (interface) {
        detachInterface(interface);
        OSSafeReleaseNULL(interface);
    }
    IOEthernetController::stop(provider);
}

namespace {

void publishController()
{
    const OSReturn result = OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
    if (result != kOSReturnSuccess && result != kOSKextReturnStartStopError) {
        IOLog("Q8BEthernet: family load failed (%#x)\n", result);
        return;
    }

    // The family has no matching hardware on this board. Its constructors
    // must run before the subclass metaclass can refer to its superclass.
    const OSSymbol *name = OSSymbol::withCString(kIOEthernetControllerClass);
    const bool available = name && OSMetaClass::getMetaClassWithName(name);
    OSSafeReleaseNULL(name);
    if (!available) {
        IOLog("Q8BEthernet: IOEthernetController unavailable (%#x)\n", result);
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("Q8BEthernet: preModLoad failed\n");
        return;
    }
    q8b_ethernet_static_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) {
        IOLog("Q8BEthernet: class registration failed\n");
        return;
    }

    IOLockInlineInit(&portLock);
    __atomic_store_n(&lockReady, true, __ATOMIC_RELEASE);
    IOService *provider = IOService::getResourceService();
    Q8BEthernet *controller = OSTypeAlloc(Q8BEthernet);
    if (!provider || !controller || !controller->init(nullptr) || !controller->attach(provider)) {
        IOLog("Q8BEthernet: controller attachment failed\n");
    } else if (!controller->start(provider)) {
        controller->detach(provider);
        IOLog("Q8BEthernet: controller start failed\n");
    } else {
        controller->registerService();
        IOLog("Q8BEthernet: registered=1\n");
    }
    OSSafeReleaseNULL(controller);
}

void worker(void *, wait_result_t)
{
    publishController();
    thread_terminate(current_thread());
}

} // namespace

extern "C" void q8b_ethernet_init(void)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("ethernet", &enabled, sizeof(enabled)) || enabled != 1) return;

    // The late C++ constructors may run only once, even across concurrent calls.
    static bool scheduled = false;
    if (__atomic_exchange_n(&scheduled, true, __ATOMIC_RELAXED)) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        __atomic_store_n(&scheduled, false, __ATOMIC_RELAXED);
        IOLog("Q8BEthernet: worker creation failed\n");
    }
}
