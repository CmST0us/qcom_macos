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
#include <net/if.h>
#include <net/kpi_interface.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/systm.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#pragma clang diagnostic pop

static_assert(sizeof(IOEthernetController) == Q8B_ETHERNET_CONTROLLER_SIZE,
              "IOEthernetController layout differs from 26C5035r");
static_assert(sizeof(IOEthernetInterface) == Q8B_ETHERNET_INTERFACE_SIZE,
              "IOEthernetInterface layout differs from 26C5035r");

extern kmod_info_t g_kernel_kmod_info;
extern "C" void q8b_ethernet_static_init(void) __asm__("__GLOBAL__sub_I_Q8BEthernet.cpp");
extern "C" int q8b_wireless_request(unsigned long command, void *data) __attribute__((weak_import));
extern "C" int q8b_wireless_unavailable(unsigned long command, void *data);

class Q8BEthernet;

namespace {

constexpr unsigned minFrame = 14, maxFrame = 1514, queueDepth = 32;
UInt64 lineRate = 115200; // GENI serial0 unless the radio owns this port.
bool wireless;     // MT7925 owns the transport, including in Ethernet mode.
bool wifiFrontend; // Expose the station to the BSD Wi-Fi stack.
constexpr unsigned long setApple80211 = 0x802869c8UL; // _IOW('i', 200, struct apple80211req)
constexpr unsigned long getApple80211 = 0xc02869c9UL; // _IOWR('i', 201, struct apple80211req)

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

class Q8BWifiInterface : public IOEthernetInterface {
    OSDeclareDefaultStructors(Q8BWifiInterface)

protected:
    SInt32 performCommand(IONetworkController *controller, unsigned long command,
                          void *ifnet, void *data) override
    {
        if (command != setApple80211 && command != getApple80211)
            return IOEthernetInterface::performCommand(controller, command, ifnet, data);
        if (!wifiFrontend) return ENXIO;
        if (!data) return EINVAL;
        return q8b_wireless_request(command, data);
    }

public:
    IOReturn attachToDataLinkLayer(IOOptionBits options, void *parameter) override
    {
        // IONetworkStack has assigned the unit. The family consumes the subtype
        // while creating the ifnet, which may immediately trigger discovery.
        // airportd samples the administrative flag on the first BSD attach.
        // Only the station's authorized link may drive RUNNING and carrier.
        if (!setInterfaceSubType(IFNET_SUBFAMILY_WIFI) || !setFlags(IFF_UP)) return kIOReturnError;
        char name[IFNAMSIZ];
        snprintf(name, sizeof(name), "%s%u", getNamePrefix(), unsigned(getUnitNumber()));
        if (!setProperty("IOInterfaceName", name)) return kIOReturnNoMemory;
        const IOReturn result = IOEthernetInterface::attachToDataLinkLayer(options, parameter);
        if (result == kIOReturnSuccess) {
            const auto flags = getFlags();
            IOLog("[q8b-wlan] attach up=%u running=%u\n",
                  unsigned(!!(flags & IFF_UP)), unsigned(!!(flags & IFF_RUNNING)));
        }
        if (result != kIOReturnSuccess) removeProperty("IOInterfaceName");
        return result;
    }
};

OSDefineMetaClassAndStructors(Q8BWifiInterface, IOEthernetInterface)

class Q8BEthernet : public IOEthernetController {
    OSDeclareDefaultStructors(Q8BEthernet)
    friend bool q8b_ethernet_link(bool);
    friend bool q8b_wireless_name(char *, unsigned);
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
    IONetworkInterface *createInterface() override;

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void inputWireless(mbuf_t packet);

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

IONetworkInterface *Q8BEthernet::createInterface()
{
    if (!wifiFrontend) return IOEthernetController::createInterface();
    auto *wifi = OSTypeAlloc(Q8BWifiInterface);
    if (wifi && (!wifi->init(this) || !wifi->setProperty("IO80211InterfaceRole", "Infrastructure"))) {
        OSSafeReleaseNULL(wifi);
    }
    return wifi;
}

bool Q8BEthernet::start(IOService *provider)
{
    if (!boardAddress(address)) {
        IOLog("Q8BEthernet: missing board ID\n");
        return false;
    }
    if (!IOEthernetController::start(provider)) return false;
    if (wifiFrontend) {
        IORegistryEntry *wlan = IORegistryEntry::fromPath("/arm-io/wlan", gIODTPlane);
        const bool published = wlan && wlan->setProperty("local-mac-address", address.bytes, sizeof address.bytes);
        IOLog("[q8b-wlan] dt=%u\n", unsigned(published));
        OSSafeReleaseNULL(wlan);
    }

    OSDictionary *media = OSDictionary::withCapacity(1);
    const IOMediumType type = wifiFrontend ? IOMediumType(kIOMediumIEEE80211Auto)
                                          : IOMediumType(kIOMediumEthernetAuto);
    IONetworkMedium *medium = IONetworkMedium::medium(type, lineRate);
    const bool ready = media && medium && IONetworkMedium::addMedium(media, medium) &&
                       publishMediumDictionary(media) && setSelectedMedium(medium);
    OSSafeReleaseNULL(medium);
    OSSafeReleaseNULL(media);

    // SystemConfiguration reads the controller's network class at matching.
    // Publish the single port with its board address and an inactive link.
    if (!ready || !setProperty("IOBuiltin", true) ||
        (wifiFrontend && !setProperty("IOClassNameOverride", "IO80211Controller")) ||
        !attachInterface(&interface, false) || !setLinkStatus(kIONetworkLinkValid, nullptr, 0)) {
        stop(provider);
        return false;
    }
    IOLockLock(&portLock);
    port = this;
    IOLockUnlock(&portLock);
    interface->registerService();
    return true;
}

void Q8BEthernet::inputWireless(mbuf_t packet)
{
    // The WFDMA callback owns the received mbuf, including packets that
    // spent several ticks in a Block Ack reorder window.
    IOLockLock(&portLock);
    IONetworkInterface *target = active && port == this ? interface : nullptr;
    if (target) target->retain();
    IOLockUnlock(&portLock);
    if (target) {
        target->inputPacket(packet, static_cast<UInt32>(mbuf_pkthdr_len(packet)));
        target->release();
    } else {
        freePacket(packet);
    }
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

bool familyClassAvailable(const char *className)
{
    const OSSymbol *name = OSSymbol::withCString(className);
    const bool available = name && OSMetaClass::getMetaClassWithName(name);
    OSSafeReleaseNULL(name);
    return available;
}

void publishController()
{
    const OSReturn result = OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
    if (result != kOSReturnSuccess && result != kOSKextReturnStartStopError) {
        IOLog("Q8BEthernet: family load failed (%#x)\n", result);
        return;
    }

    // The late initializer registers both subclasses, even on a UART boot.
    if (!familyClassAvailable(kIOEthernetControllerClass) || !familyClassAvailable(kIOEthernetInterfaceClass)) {
        IOLog("Q8BEthernet: Ethernet family classes unavailable (%#x)\n", result);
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

extern "C" bool q8b_wireless_address(uint8_t mac[6])
{
    IOEthernetAddress address;
    if (!wireless || !boardAddress(address)) return false;
    memcpy(mac, address.bytes, sizeof(address.bytes));
    return true;
}

extern "C" bool q8b_wireless_name(char *name, unsigned capacity)
{
    if (!wifiFrontend || !name || !capacity || !__atomic_load_n(&lockReady, __ATOMIC_ACQUIRE)) return false;
    IOLockLock(&portLock);
    auto *interface = port ? port->interface : nullptr;
    if (interface) interface->retain();
    IOLockUnlock(&portLock);
    if (!interface) return false;
    auto *property = interface->copyProperty("IOInterfaceName");
    auto *bsd = OSDynamicCast(OSString, property);
    bool ok = bsd && !interface->isInactive() && bsd->getLength() < capacity;
    if (ok) strlcpy(name, bsd->getCStringNoCopy(), capacity);
    OSSafeReleaseNULL(property);
    interface->release();
    return ok;
}

extern "C" void *q8b_wireless_port()
{
    if (!wireless || !__atomic_load_n(&lockReady, __ATOMIC_ACQUIRE)) return nullptr;
    IOLockLock(&portLock);
    Q8BEthernet *device = port;
    if (device) device->retain();
    IOLockUnlock(&portLock);
    if (device) device->setProperty("Q8BTransport", "MT7925-PCIe");
    return device;
}

extern "C" void q8b_wireless_set_transport(void *context, const char *name)
{
    if (context && name && name[0])
        static_cast<Q8BEthernet *>(context)->setProperty("Q8BTransport", name);
}

extern "C" mbuf_t q8b_wireless_allocate(void *context, uint32_t length)
{
    return static_cast<Q8BEthernet *>(context)->allocatePacketNoWait(length);
}

extern "C" void q8b_wireless_receive(void *context, mbuf_t packet)
{
    static_cast<Q8BEthernet *>(context)->inputWireless(packet);
}

extern "C" void q8b_wireless_release(void *context)
{
    static_cast<Q8BEthernet *>(context)->release();
}

extern "C" void q8b_ethernet_init(void)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("ethernet", &enabled, sizeof(enabled)) || enabled != 1) return;

    // The late C++ constructors may run only once, even across concurrent calls.
    static bool scheduled = false;
    if (__atomic_exchange_n(&scheduled, true, __ATOMIC_RELAXED)) return;
    unsigned radio = 0;
    wireless = PE_parse_boot_argn("q8b-radio", &radio, sizeof radio) && radio == 1;
    if (wireless) lineRate = 54000000;
    unsigned wlan = 0;
    wifiFrontend = wireless && PE_parse_boot_argn("q8b-wlan", &wlan, sizeof wlan) && wlan == 1 &&
                   q8b_wireless_request && q8b_wireless_request != q8b_wireless_unavailable;
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        __atomic_store_n(&scheduled, false, __ATOMIC_RELAXED);
        IOLog("Q8BEthernet: worker creation failed\n");
    }
}
