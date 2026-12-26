// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Adapted from UniXNU-sheng/package/ShengEthernet.cpp. See ../UNIXNU-LICENSE.
// IOTimeSyncFamily uses the Ethernet address to form its clock identifier.

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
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

namespace {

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

    IOEthernetAddress address = {};
    IONetworkInterface *interface = nullptr;

    IOReturn reportLinkDown()
    {
        return setLinkStatus(kIONetworkLinkValid, nullptr, 0) ? kIOReturnSuccess : kIOReturnError;
    }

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

    IOReturn enable(IONetworkInterface *) override { return reportLinkDown(); }
    IOReturn disable(IONetworkInterface *) override { return reportLinkDown(); }

    UInt32 outputPacket(mbuf_t packet, void *) override
    {
        // Without an output queue the interface passes this errno back to BSD.
        freePacket(packet);
        return ENETDOWN;
    }
};

OSDefineMetaClassAndStructors(Q8BEthernet, IOEthernetController)

bool Q8BEthernet::start(IOService *provider)
{
    if (!boardAddress(address)) {
        IOLog("Q8BEthernet: missing board ID\n");
        return false;
    }
    if (!IOEthernetController::start(provider)) return false;

    OSDictionary *media = OSDictionary::withCapacity(1);
    IONetworkMedium *none = IONetworkMedium::medium(kIOMediumEthernetNone, 0);
    const bool ready = media && none && IONetworkMedium::addMedium(media, none) &&
                       publishMediumDictionary(media) && setSelectedMedium(none);
    OSSafeReleaseNULL(none);
    OSSafeReleaseNULL(media);

    // The family creates its standard IOEthernetInterface. Publish only once
    // the address and inactive link are available for matching and BSD naming.
    if (!ready || !setProperty("IOBuiltin", true) || !attachInterface(&interface, false) ||
        reportLinkDown() != kIOReturnSuccess) {
        stop(provider);
        return false;
    }
    interface->registerService();
    return true;
}

void Q8BEthernet::stop(IOService *provider)
{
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

    IOService *provider = IOService::getResourceService();
    Q8BEthernet *controller = OSTypeAlloc(Q8BEthernet);
    if (!provider || !controller || !controller->init(nullptr) || !controller->attach(provider)) {
        IOLog("Q8BEthernet: controller attachment failed\n");
    } else if (!controller->start(provider)) {
        controller->detach(provider);
        IOLog("Q8BEthernet: controller start failed\n");
    } else {
        controller->registerService();
        IOLog("Q8BEthernet: registered offline Ethernet interface, link down\n");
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
