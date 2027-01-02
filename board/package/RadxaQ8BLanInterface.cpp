// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Late IOKit registration adapted from QcomMacosEthernet.cpp. See ../UNIXNU-LICENSE.

#include "RadxaQ8BLanInterface.h"
#ifndef RADXA_Q8B_LAN_INTERFACE_TEST
#include "QcomMacosEthernet.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/OSKextLib.h>
#include <sys/errno.h>
#include <sys/systm.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#pragma clang diagnostic pop

static_assert(sizeof(IOEthernetController) == QCOM_MACOS_ETHERNET_CONTROLLER_SIZE,
              "IOEthernetController layout differs from 26C5035r");
static_assert(sizeof(IOEthernetInterface) == QCOM_MACOS_ETHERNET_INTERFACE_SIZE,
              "IOEthernetInterface layout differs from 26C5035r");

extern kmod_info_t g_kernel_kmod_info;
extern "C" void radxa_q8b_lan_static_init() __asm__("__GLOBAL__sub_I_RadxaQ8BLanInterface.cpp");
#endif

class RadxaQ8BLanController;

namespace {

constexpr unsigned minFrame = 14, maxFrame = 1514, queueDepth = 256;
constexpr IOMediumType duplex = kIOMediumOptionFullDuplex;
constexpr struct {
    unsigned mbps;
    IOMediumType type;
} modes[] = {
    {0, kIOMediumEthernetAuto},
    {10, kIOMediumEthernet10BaseT | duplex},
    {100, kIOMediumEthernet100BaseTX | duplex},
    {1000, kIOMediumEthernet1000BaseT | duplex},
    {2500, kIOMediumEthernet2500BaseT | duplex},
};
constexpr unsigned modeCount = sizeof(modes) / sizeof(modes[0]);
constexpr UInt64 bitsPerMbps = 1000000;

// Only the slot outlives stop(). Its generation also covers a replacement
// controller published while a worker is copying a frame outside the lock.
struct alignas(128) Port { // keep the two hot locks on separate cache lines
    IOSimpleLock lock;
    RadxaQ8BLanController *device;
    unsigned generation;
};
Port ports[2];
bool ready;

Port *findPort(unsigned index)
{
    if (index >= 2 || !__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) return nullptr;
    return &ports[index];
}

// This mutex serializes the two publications only. No data or link callback
// takes it, including callbacks made synchronously by registerService().
IOLock *publicationLock()
{
    static IOLock *lock;
    IOLock *existing = __atomic_load_n(&lock, __ATOMIC_ACQUIRE);
    if (existing) return existing;
    IOLock *created = IOLockAlloc();
    if (!created) return nullptr;
    if (__atomic_compare_exchange_n(&lock, &existing, created, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return created;
    IOLockFree(created);
    return existing;
}

bool registerClass()
{
    static bool constructed;
    if (__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) return true;
    if (constructed || !qcom_macos_load_network_family()) return false;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return false;
    constructed = true;
    radxa_q8b_lan_static_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) {
        IOLog("[q8b-lan] class registration failed\n");
        return false;
    }
    for (auto &port : ports) IOSimpleLockInit(&port.lock);
    __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
    return true;
}

} // namespace

class RadxaQ8BLanInterface : public IOEthernetInterface {
    OSDeclareDefaultStructors(RadxaQ8BLanInterface)

public:
    IOReturn attachToDataLinkLayer(IOOptionBits options, void *parameter) override
    {
        const IOReturn result = IOEthernetInterface::attachToDataLinkLayer(options, parameter);
        if (result == kIOReturnSuccess) setProperty(kIOPrimaryInterface, getUnitNumber() == 0);
        return result;
    }
};

OSDefineMetaClassAndStructors(RadxaQ8BLanInterface, IOEthernetInterface)

class RadxaQ8BLanController : public IOEthernetController {
    OSDeclareDefaultStructors(RadxaQ8BLanController)
    friend bool radxa_q8b_lan_link(unsigned, unsigned, unsigned *);
    friend unsigned radxa_q8b_lan_take(unsigned, uint8_t *, unsigned);
    friend bool radxa_q8b_lan_receive(unsigned, const uint8_t *, unsigned);

    Port *port = nullptr;
    IOEthernetAddress address = {};
    IONetworkInterface *interface = nullptr;
    const IONetworkMedium *media[modeCount] = {}; // retained by the published dictionary
    mbuf_t head = nullptr, tail = nullptr;
    unsigned queued = 0;
    unsigned negotiated = 0, active = 0, reported = 0;
    bool enabled = false, reporting = false, receiving = false;

    const char *transport() const { return port == &ports[0] ? "TC9563-0" : "TC9563-1"; }
    bool publishMedia();
    void setActive(unsigned mode);
    bool updateLink();
    IOReturn setEnabled(bool on);
    IONetworkInterface *createInterface() override;

public:
    static bool publish(unsigned index, const uint8_t *mac);
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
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

OSDefineMetaClassAndStructors(RadxaQ8BLanController, IOEthernetController)

bool RadxaQ8BLanController::publishMedia()
{
    OSDictionary *dict = OSDictionary::withCapacity(modeCount);
    if (!dict) return false;
    bool ok = true;
    for (unsigned i = 0; ok && i < modeCount; ++i) {
        const UInt64 rate = (i ? modes[i].mbps : modes[modeCount - 1].mbps) * bitsPerMbps;
        auto *medium = IONetworkMedium::medium(modes[i].type, rate, 0, i);
        ok = medium && IONetworkMedium::addMedium(dict, medium);
        media[i] = medium;
        OSSafeReleaseNULL(medium);
    }
    ok = ok && publishMediumDictionary(dict) && setSelectedMedium(media[0]);
    dict->release();
    return ok;
}

IONetworkInterface *RadxaQ8BLanController::createInterface()
{
    auto *nic = OSTypeAlloc(RadxaQ8BLanInterface);
    if (nic && (!nic->init(this) || !nic->setProperty(kIOBuiltin, true) ||
                !nic->setProperty("QcomMacosTransport", transport()))) OSSafeReleaseNULL(nic);
    return nic;
}

bool RadxaQ8BLanController::start(IOService *provider)
{
    if (!port || !IOEthernetController::start(provider)) return false;
    if (!publishMedia() || !setProperty(kIOBuiltin, true) ||
        !setProperty("QcomMacosTransport", transport()) || !attachInterface(&interface, false) ||
        !setLinkStatus(kIONetworkLinkValid, nullptr, 0)) {
        stop(provider);
        return false;
    }
    IOSimpleLockLock(&port->lock);
    port->device = this;
    IOSimpleLockUnlock(&port->lock);
    interface->registerService();
    return true;
}

void RadxaQ8BLanController::stop(IOService *provider)
{
    IOSimpleLockLock(&port->lock);
    if (port->device == this) {
        port->device = nullptr;
        enabled = false;
        negotiated = 0;
        updateLink();
    }
    IOSimpleLockUnlock(&port->lock);
    if (interface) {
        detachInterface(interface);
        OSSafeReleaseNULL(interface);
    }
    IOEthernetController::stop(provider);
}

bool RadxaQ8BLanController::publish(unsigned index, const uint8_t *mac)
{
    Port &slot = ports[index];
    IOSimpleLockLock(&slot.lock);
    auto *current = slot.device;
    const bool same = current && !memcmp(current->address.bytes, mac, sizeof(address.bytes));
    IOSimpleLockUnlock(&slot.lock);
    if (current) return same;

    IOService *provider = IOService::getResourceService();
    auto *device = OSTypeAlloc(RadxaQ8BLanController);
    bool ok = false;
    if (provider && device && device->init(nullptr)) {
        device->port = &slot;
        memcpy(device->address.bytes, mac, sizeof(address.bytes));
        // IOResources is shared. Distinguish the two sibling registry paths.
        device->setLocation(index ? "1" : "0");
        if (device->attach(provider)) {
            ok = device->start(provider);
            if (ok) device->registerService();
            else device->detach(provider);
        }
    }
    OSSafeReleaseNULL(device);
    return ok;
}

bool radxa_q8b_lan_publish(unsigned port, const uint8_t address[6])
{
    constexpr uint8_t zero[6] = {};
    if (port >= 2 || !address || (address[0] & 1) || !memcmp(address, zero, sizeof zero)) return false;
    IOLock *lock = publicationLock();
    if (!lock) return false;
    IOLockLock(lock);
    const bool ok = registerClass() && RadxaQ8BLanController::publish(port, address);
    IOLockUnlock(lock);
    return ok;
}

// Enter and leave with the port lock held. Drop the whole FIFO in O(1)
// and run any mbuf destructors only after releasing the spin lock.
void RadxaQ8BLanController::setActive(unsigned mode)
{
    if (active == mode) return;
    active = mode;
    if (active) return;
    __atomic_add_fetch(&port->generation, 1u, __ATOMIC_RELEASE);
    mbuf_t stale = head;
    head = tail = nullptr;
    queued = 0;
    if (stale) {
        IOSimpleLockUnlock(&port->lock);
        mbuf_freem_list(stale);
        IOSimpleLockLock(&port->lock);
    }
}

// setLinkStatus can synchronously re-enter enable/disable. Only the outer
// notifier publishes changes, including renegotiation with carrier still up.
bool RadxaQ8BLanController::updateLink()
{
    setActive(enabled ? negotiated : 0);
    if (reporting) return true;
    while (active != reported) {
        const unsigned next = active;
        reporting = true;
        IOSimpleLockUnlock(&port->lock);
        const bool ok = next
            ? setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, media[next],
                            modes[next].mbps * bitsPerMbps)
            : setLinkStatus(kIONetworkLinkValid, nullptr, 0);
        IOSimpleLockLock(&port->lock);
        reporting = false;
        if (!ok) {
            reported = modeCount; // force a retry, even for a failed down notification
            setActive(0);
            return false;
        }
        reported = next;
        if (port->device != this) break;
    }
    return true;
}

IOReturn RadxaQ8BLanController::setEnabled(bool on)
{
    IOSimpleLockLock(&port->lock);
    const bool attached = port->device == this;
    enabled = on && attached;
    const bool ok = attached ? updateLink() : !on;
    if (!ok) enabled = false;
    IOSimpleLockUnlock(&port->lock);
    return ok ? kIOReturnSuccess : kIOReturnError;
}

bool radxa_q8b_lan_link(unsigned index, unsigned mbps, unsigned *activeMbps)
{
    if (activeMbps) *activeMbps = 0;
    Port *port = findPort(index);
    if (!port) return false;
    unsigned mode = 0;
    while (mode < modeCount && modes[mode].mbps != mbps) ++mode;
    if (mode == modeCount) return false;
    IOSimpleLockLock(&port->lock);
    auto *device = port->device;
    bool ok = false;
    if (device) {
        device->retain();
        device->negotiated = mode;
        ok = device->updateLink() && port->device == device && device->negotiated == mode;
        if (ok && activeMbps) *activeMbps = modes[device->active].mbps;
    }
    IOSimpleLockUnlock(&port->lock);
    OSSafeReleaseNULL(device);
    return ok;
}

// Direct BSD output. Queue the original mbuf chain and copy once, when the
// hardware worker has space. Only packet links and counters touch the lock.
UInt32 RadxaQ8BLanController::outputPacket(mbuf_t packet, void *)
{
    if (!packet) return EINVAL;
    const size_t length = mbuf_pkthdr_len(packet);
    UInt32 error = 0;
    IOSimpleLockLock(&port->lock);
    if (!active) error = ENETDOWN;
    else if (length < minFrame || length > maxFrame) error = EMSGSIZE;
    else if (queued == queueDepth) error = ENOBUFS;
    else {
        mbuf_setnextpkt(packet, nullptr);
        if (tail) mbuf_setnextpkt(tail, packet);
        else head = packet;
        tail = packet;
        ++queued;
    }
    IOSimpleLockUnlock(&port->lock);
    if (error) freePacket(packet);
    return error;
}

unsigned radxa_q8b_lan_take(unsigned index, uint8_t *out, unsigned capacity)
{
    Port *port = findPort(index);
    if (!port || !out) return 0;
    IOSimpleLockLock(&port->lock);
    auto *device = port->device;
    mbuf_t packet = device ? device->head : nullptr;
    const unsigned length = packet ? static_cast<unsigned>(mbuf_pkthdr_len(packet)) : 0;
    if (!packet || capacity < length) {
        IOSimpleLockUnlock(&port->lock);
        return 0;
    }
    const unsigned generation = __atomic_load_n(&port->generation, __ATOMIC_RELAXED);
    device->head = mbuf_nextpkt(packet);
    if (!device->head) device->tail = nullptr;
    --device->queued;
    mbuf_setnextpkt(packet, nullptr);
    IOSimpleLockUnlock(&port->lock);

    const int error = mbuf_copydata(packet, 0, length, out);
    mbuf_freem(packet);
    if (error || generation != __atomic_load_n(&port->generation, __ATOMIC_ACQUIRE)) return 0;
    return length;
}

bool radxa_q8b_lan_receive(unsigned index, const uint8_t *frame, unsigned length)
{
    Port *port = findPort(index);
    if (!port || !frame || length < minFrame || length > maxFrame) return false;
    IOSimpleLockLock(&port->lock);
    auto *device = port->device;
    if (!device || !device->active || __atomic_test_and_set(&device->receiving, __ATOMIC_ACQUIRE)) {
        IOSimpleLockUnlock(&port->lock);
        return false;
    }
    const unsigned generation = __atomic_load_n(&port->generation, __ATOMIC_RELAXED);
    IONetworkInterface *nic = device->interface;
    device->retain();
    nic->retain();
    IOSimpleLockUnlock(&port->lock);

    mbuf_t packet = device->allocatePacketNoWait(length);
    bool delivered = false;
    constexpr UInt32 mask = kIONetworkInterfaceRegisteredState | kIONetworkInterfaceDisabledState;
    if (packet && !mbuf_copyback(packet, 0, length, frame, MBUF_DONTWAIT) &&
        (nic->getInterfaceState() & mask) == kIONetworkInterfaceRegisteredState &&
        generation == __atomic_load_n(&port->generation, __ATOMIC_ACQUIRE)) {
        // inputPacket takes ownership even when it reports zero deliveries.
        delivered = nic->inputPacket(packet, length) != 0;
    } else if (packet) {
        device->freePacket(packet);
    }
    __atomic_clear(&device->receiving, __ATOMIC_RELEASE);
    nic->release();
    device->release();
    return delivered;
}
