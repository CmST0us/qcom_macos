// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Adapted from UniXNU-sheng/package/ShengEthernet.cpp. See ../UNIXNU-LICENSE.
// IOTimeSyncFamily uses the Ethernet address to form its clock identifier.

#include "QcomMacosEthernet.h"
#include "QcomMacosWifiRequest.h"
#ifdef QCOM_MACOS_BUILD_RADIO
#include "QcomMacosWifiUserRequest.h"
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#endif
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

static_assert(sizeof(IOEthernetController) == QCOM_MACOS_ETHERNET_CONTROLLER_SIZE,
              "IOEthernetController layout differs from 26C5035r");
static_assert(sizeof(IOEthernetInterface) == QCOM_MACOS_ETHERNET_INTERFACE_SIZE,
              "IOEthernetInterface layout differs from 26C5035r");

extern kmod_info_t g_kernel_kmod_info;
extern "C" void qcom_macos_ethernet_static_init(void) __asm__("__GLOBAL__sub_I_QcomMacosEthernet.cpp");
extern "C" int qcom_macos_wireless_request(unsigned long command, void *data) __attribute__((weak_import));
extern "C" int qcom_macos_wireless_unavailable(unsigned long command, void *data);

class QcomMacosEthernet;

namespace {

constexpr unsigned minFrame = 14, maxFrame = 1514, queueDepth = 32;
UInt64 lineRate = 115200; // GENI serial0 unless the radio owns this port.
bool wireless;     // The station owns the transport, including in Ethernet mode.
bool wifiFrontend; // Expose the station to the BSD Wi-Fi stack.

struct Frame {
    unsigned length;
    uint8_t bytes[maxFrame];
};

// One on-board port. The lock and frame storage outlive calls racing stop().
IOLock portLock;
bool lockReady;
QcomMacosEthernet *port;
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

#ifdef QCOM_MACOS_BUILD_RADIO
namespace {
// The inner radio handler can fill a record even if the outer IOKit copy
// subsequently fails. Count only completed transfers at this boundary.
unsigned wifiOpens, wifiClients, wifiMethods, wifiScanRows, wifiScanEnds, wifiCopyErrors;
}

extern "C" unsigned qcom_macos_wifi_client_status(char *buffer, unsigned size)
{
    if (!wifiFrontend) return 0;
    const int n = snprintf(buffer, size, "[q8b-wifi-client] open=%u clients=%u methods=%u rows=%u end=%u errors=%u",
                           __atomic_load_n(&wifiOpens, __ATOMIC_RELAXED),
                           __atomic_load_n(&wifiClients, __ATOMIC_RELAXED),
                           __atomic_load_n(&wifiMethods, __ATOMIC_RELAXED),
                           __atomic_load_n(&wifiScanRows, __ATOMIC_RELAXED),
                           __atomic_load_n(&wifiScanEnds, __ATOMIC_RELAXED),
                           __atomic_load_n(&wifiCopyErrors, __ATOMIC_RELAXED));
    return n > 0 && unsigned(n) < size ? unsigned(n) : 0;
}

// Apple80211 uses a type-0 connection for synchronous requests. In particular
// the scan iterator must see EIO at end of list, not the BSD syscall's -1.
// Events continue to arrive on the system kernel-event socket.
class QcomMacosWifiUserClient : public IOUserClient {
    OSDeclareDefaultStructors(QcomMacosWifiUserClient)
    task_t owner = TASK_NULL;
    QcomMacosWifi::Cursor cursor{};

    static bool readRequest(IOExternalMethodArguments &args, QcomMacosWifi::UserRequest &input)
    {
        if (auto *descriptor = args.structureInputDescriptor) {
            if (descriptor->getLength() != sizeof input || descriptor->prepare() != kIOReturnSuccess)
                return false;
            const auto n = descriptor->readBytes(0, &input, sizeof input);
            return descriptor->complete() == kIOReturnSuccess && n == sizeof input;
        }
        if (!args.structureInput || args.structureInputSize != sizeof input) return false;
        memcpy(&input, args.structureInput, sizeof input);
        return true;
    }

    static IOReturn reply(IOExternalMethodArguments &args, const void *data, uint32_t size)
    {
        if (auto *descriptor = args.structureOutputDescriptor) {
            if (size > args.structureOutputDescriptorSize || size > descriptor->getLength())
                return kIOReturnNoSpace;
            if (descriptor->prepare() != kIOReturnSuccess) return kIOReturnVMError;
            const auto n = descriptor->writeBytes(0, data, size);
            if (descriptor->complete() != kIOReturnSuccess || n != size) return kIOReturnVMError;
            args.structureOutputDescriptorSize = size;
        } else {
            if (!args.structureOutput || size > args.structureOutputSize) return kIOReturnNoSpace;
            memcpy(args.structureOutput, data, size);
            args.structureOutputSize = size;
        }
        return kIOReturnSuccess;
    }

    IOReturn perform(IOExternalMethodArguments &args, QcomMacosWifi::UserRequest &input)
    {
        const uint32_t room = args.structureOutputDescriptor
            ? args.structureOutputDescriptorSize : args.structureOutputSize;
        if (!readRequest(args, input) || !input.prepare(room)) {
            __atomic_add_fetch(&wifiCopyErrors, 1u, __ATOMIC_RELAXED);
            return kIOReturnBadArgument;
        }
        auto &request = input.request;
        const auto capacity = request.length;
        const bool result = input.command == QcomMacosWifi::Get && request.type == QcomMacosWifi::Result;
        // External methods serialize on this client. Commit GET11 progress
        // only after the record was copied out, or the iterator reached EIO.
        auto next = cursor;
        const int rc = qcom_macos_wireless_kernel_request(input.command, &request, input.payload, &next);
        if (result && rc == EIO) {
            cursor = next;
            __atomic_add_fetch(&wifiScanEnds, 1u, __ATOMIC_RELAXED);
        }
        if (rc) return static_cast<IOReturn>(rc);
        if (input.command == QcomMacosWifi::Set) {
            cursor = next;
            args.structureOutputSize = 0;
            args.structureOutputDescriptorSize = 0;
            return kIOReturnSuccess;
        }
        const uint32_t size = request.length < capacity ? request.length : capacity;
        const auto status = capacity ? reply(args, input.payload, size)
                                     : reply(args, &request.value, sizeof request.value);
        if (status) __atomic_add_fetch(&wifiCopyErrors, 1u, __ATOMIC_RELAXED);
        else if (result) {
            cursor = next;
            __atomic_add_fetch(&wifiScanRows, 1u, __ATOMIC_RELAXED);
        }
        return status;
    }

public:
    bool initWithTask(task_t task, void *security, UInt32 type) override
    {
        if (!task || type || task != current_task() ||
            clientHasPrivilege(security, kIOClientPrivilegeAdministrator) != kIOReturnSuccess ||
            !IOUserClient::initWithTask(task, security, type) ||
            !setProperty(kIOUserClientEntitlementsKey, "com.apple.private.wifid.interface.management") ||
            !setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue) ||
            !setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanTrue) ||
            !setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanTrue))
            return false;
        task_reference(task);
        owner = task;
        return true;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override
    {
        if (!args) return kIOReturnBadArgument;
        if (isInactive() || owner != current_task()) return kIOReturnNotPermitted;
        if (selector == 1 || selector == 5 || selector == 7) {
            // Synchronous requests, no event pipe, no DriverKit transport.
            const uint8_t supported = selector == 1;
            return reply(*args, &supported, sizeof supported);
        }
        if (selector != 0) return kIOReturnUnsupported;
        __atomic_add_fetch(&wifiMethods, 1u, __ATOMIC_RELAXED);
        using QcomMacosWifi::UserRequest;
        auto *input = static_cast<UserRequest *>(IOMallocData(sizeof(UserRequest)));
        if (!input) return kIOReturnNoMemory;
        const IOReturn rc = perform(*args, *input);
        // The same envelope also carries a system association request.
        memset_s(input, sizeof *input, 0, sizeof *input);
        IOFreeData(input, sizeof *input);
        return rc;
    }

    IOReturn clientClose() override
    {
        terminate();
        return kIOReturnSuccess;
    }

    void free() override
    {
        if (owner) task_deallocate(owner);
        IOUserClient::free();
    }
};
OSDefineMetaClassAndStructors(QcomMacosWifiUserClient, IOUserClient)
#endif

class QcomMacosWifiInterface : public IOEthernetInterface {
    OSDeclareDefaultStructors(QcomMacosWifiInterface)

protected:
    SInt32 performCommand(IONetworkController *controller, unsigned long command,
                          void *ifnet, void *data) override
    {
        if (command != QcomMacosWifi::Set && command != QcomMacosWifi::Get)
            return IOEthernetInterface::performCommand(controller, command, ifnet, data);
        if (!wifiFrontend) return ENXIO;
        if (!data) return EINVAL;
        return qcom_macos_wireless_request(command, data);
    }

public:
#ifdef QCOM_MACOS_BUILD_RADIO
    IOReturn newUserClient(task_t task, void *security, UInt32 type, IOUserClient **out) override
    {
        if (type) return IOEthernetInterface::newUserClient(task, security, type, out);
        if (!out) return kIOReturnBadArgument;
        *out = nullptr;
        if (!wifiFrontend || isInactive()) return kIOReturnNotReady;
        __atomic_add_fetch(&wifiOpens, 1u, __ATOMIC_RELAXED);
        auto *client = OSTypeAlloc(QcomMacosWifiUserClient);
        if (!client) return kIOReturnNoMemory;
        if (!client->initWithTask(task, security, type)) {
            client->release();
            return kIOReturnNotPrivileged;
        }
        if (!client->attach(this)) {
            client->release();
            return kIOReturnNotAttached;
        }
        if (!client->start(this)) {
            client->detach(this);
            client->release();
            return kIOReturnError;
        }
        *out = client;
        __atomic_add_fetch(&wifiClients, 1u, __ATOMIC_RELAXED);
        return kIOReturnSuccess;
    }
#endif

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
            setProperty(kIOPrimaryInterface, getUnitNumber() == 0);
            const auto flags = getFlags();
            IOLog("[q8b-wlan] attach up=%u running=%u\n",
                  unsigned(!!(flags & IFF_UP)), unsigned(!!(flags & IFF_RUNNING)));
        }
        if (result != kIOReturnSuccess) removeProperty("IOInterfaceName");
        return result;
    }
};

OSDefineMetaClassAndStructors(QcomMacosWifiInterface, IOEthernetInterface)

class QcomMacosEthernet : public IOEthernetController {
    OSDeclareDefaultStructors(QcomMacosEthernet)
    friend bool qcom_macos_ethernet_link(bool);
    friend bool qcom_macos_wireless_name(char *, unsigned);
    friend unsigned qcom_macos_ethernet_take(uint8_t *, unsigned);
    friend bool qcom_macos_ethernet_receive(const uint8_t *, unsigned);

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

OSDefineMetaClassAndStructors(QcomMacosEthernet, IOEthernetController)

void QcomMacosEthernet::setActive(bool up)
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
bool QcomMacosEthernet::updateLink()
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
        IOLog("QcomMacosEthernet: link=%u ok=%u\n", unsigned(next), unsigned(ok));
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

IOReturn QcomMacosEthernet::setEnabled(bool on)
{
    IOLockLock(&portLock);
    enabled = on && port == this;
    const bool ok = updateLink();
    IOLockUnlock(&portLock);
    return ok ? kIOReturnSuccess : kIOReturnError;
}

extern "C" bool qcom_macos_ethernet_link(bool up)
{
    if (!__atomic_load_n(&lockReady, __ATOMIC_ACQUIRE)) return false;
    IOLockLock(&portLock);
    QcomMacosEthernet *device = port;
    bool ok = false;
    if (device && (!wifiFrontend || !up || device->enabled)) {
        device->retain();
        device->connected = up;
        ok = device->updateLink() && port == device && device->connected == up;
        if (wifiFrontend) ok = ok && !device->reporting && device->reported == up;
    } else device = nullptr;
    IOLockUnlock(&portLock);
    OSSafeReleaseNULL(device);
    return ok;
}

UInt32 QcomMacosEthernet::enqueueFrame(mbuf_t packet)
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
UInt32 QcomMacosEthernet::outputPacket(mbuf_t packet, void *)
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

extern "C" unsigned qcom_macos_ethernet_take(uint8_t *out, unsigned capacity)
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

extern "C" bool qcom_macos_ethernet_receive(const uint8_t *frame, unsigned length)
{
    if (!frame || length < minFrame || length > maxFrame || !tryLockPort()) return false;
    QcomMacosEthernet *device = port;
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

IONetworkInterface *QcomMacosEthernet::createInterface()
{
    if (!wifiFrontend) {
        auto *nic = IOEthernetController::createInterface();
        if (nic && !nic->setProperty("IOBuiltin", true)) {
            OSSafeReleaseNULL(nic);
        }
        return nic;
    }
    auto *wifi = OSTypeAlloc(QcomMacosWifiInterface);
    if (wifi && (!wifi->init(this) ||
                 !wifi->setProperty("IOBuiltin", true) ||
                 !wifi->setProperty("IO80211InterfaceRole", "Infrastructure"))) {
        OSSafeReleaseNULL(wifi);
    }
#ifdef QCOM_MACOS_BUILD_RADIO
    // Bind this port's native provider to the system Wi-Fi manager. The
    // client also requires administrator privilege and its Apple entitlement.
    if (wifi && !wifi->setProperty("NativeSandboxGrantProcess", "airportd")) OSSafeReleaseNULL(wifi);
#endif
    return wifi;
}

bool QcomMacosEthernet::start(IOService *provider)
{
    if (!boardAddress(address)) {
        IOLog("QcomMacosEthernet: missing board ID\n");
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

void QcomMacosEthernet::inputWireless(mbuf_t packet)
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

void QcomMacosEthernet::stop(IOService *provider)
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

} // namespace

bool qcom_macos_load_network_family()
{
    const OSReturn result = OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
    if (result != kOSReturnSuccess && result != kOSKextReturnStartStopError) {
        IOLog("QcomMacosEthernet: family load failed (%#x)\n", result);
        return false;
    }

    if (!familyClassAvailable(kIOEthernetControllerClass) || !familyClassAvailable(kIOEthernetInterfaceClass)) {
        IOLog("QcomMacosEthernet: Ethernet family classes unavailable (%#x)\n", result);
        return false;
    }
    return true;
}

namespace {

void publishController()
{
    if (!qcom_macos_load_network_family()) return;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("QcomMacosEthernet: preModLoad failed\n");
        return;
    }
    qcom_macos_ethernet_static_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) {
        IOLog("QcomMacosEthernet: class registration failed\n");
        return;
    }

    IOLockInlineInit(&portLock);
    __atomic_store_n(&lockReady, true, __ATOMIC_RELEASE);
    IOService *provider = IOService::getResourceService();
    QcomMacosEthernet *controller = OSTypeAlloc(QcomMacosEthernet);
    if (!provider || !controller || !controller->init(nullptr) || !controller->attach(provider)) {
        IOLog("QcomMacosEthernet: controller attachment failed\n");
    } else if (!controller->start(provider)) {
        controller->detach(provider);
        IOLog("QcomMacosEthernet: controller start failed\n");
    } else {
        controller->registerService();
        IOLog("QcomMacosEthernet: registered=1\n");
    }
    OSSafeReleaseNULL(controller);
}

void worker(void *, wait_result_t)
{
    publishController();
    thread_terminate(current_thread());
}

} // namespace

bool qcom_macos_board_address(uint8_t mac[6])
{
    IOEthernetAddress address;
    if (!boardAddress(address)) return false;
    memcpy(mac, address.bytes, sizeof(address.bytes));
    return true;
}

extern "C" bool qcom_macos_wireless_address(uint8_t mac[6])
{
    return wireless && qcom_macos_board_address(mac);
}

extern "C" bool qcom_macos_wireless_name(char *name, unsigned capacity)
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

extern "C" void *qcom_macos_wireless_port()
{
    if (!wireless || !__atomic_load_n(&lockReady, __ATOMIC_ACQUIRE)) return nullptr;
    IOLockLock(&portLock);
    QcomMacosEthernet *device = port;
    if (device) device->retain();
    IOLockUnlock(&portLock);
    if (device) device->setProperty("QcomMacosTransport", "MT7925-PCIe");
    return device;
}

extern "C" void qcom_macos_wireless_set_transport(void *context, const char *name)
{
    if (context && name && name[0])
        static_cast<QcomMacosEthernet *>(context)->setProperty("QcomMacosTransport", name);
}

extern "C" mbuf_t qcom_macos_wireless_allocate(void *context, uint32_t length)
{
    return static_cast<QcomMacosEthernet *>(context)->allocatePacketNoWait(length);
}

extern "C" void qcom_macos_wireless_receive(void *context, mbuf_t packet)
{
    static_cast<QcomMacosEthernet *>(context)->inputWireless(packet);
}

extern "C" void qcom_macos_wireless_release(void *context)
{
    static_cast<QcomMacosEthernet *>(context)->release();
}

extern "C" void qcom_macos_ethernet_init(void)
{
    unsigned enabled = 0, radio = 0;
    const bool station = PE_parse_boot_argn("q8b-radio", &radio, sizeof radio) && radio == 1;
    if (!station && (!PE_parse_boot_argn("ethernet", &enabled, sizeof enabled) || enabled != 1)) return;

    // The late C++ constructors may run only once, even across concurrent calls.
    static bool scheduled = false;
    if (__atomic_exchange_n(&scheduled, true, __ATOMIC_RELAXED)) return;
    wireless = station;
    if (wireless) lineRate = 54000000;
    unsigned wlan = 0;
    wifiFrontend = wireless && PE_parse_boot_argn("q8b-wlan", &wlan, sizeof wlan) && wlan == 1 &&
                   qcom_macos_wireless_request && qcom_macos_wireless_request != qcom_macos_wireless_unavailable;
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        __atomic_store_n(&scheduled, false, __ATOMIC_RELAXED);
        IOLog("QcomMacosEthernet: worker creation failed\n");
    }
}
