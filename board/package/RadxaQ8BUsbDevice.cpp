// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Native controller ABI reference: UniXNU/QcomDwc3, QcomDwc3Xdci, and
// UniXNU-sheng usb-xdci-26C5035r.json. See ../UNIXNU-LICENSE.
// Hardware references: Linux drivers/usb/dwc3/{core.h,gadget.c}, sc8280xp.dtsi
// and Radxa's 2026-06-26 "sc8280xp: Fix DWC3 core register size" patch.
#include "RadxaQ8BUsbDevice.h"
#include "RadxaQ8BUsbPorts.h"
#ifndef RADXA_Q8B_USB_DEVICE_TEST
#include "OriginalUsbXdciABI.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSContainers.h>
#include <sys/systm.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void radxa_q8b_usb_device_static_init() __asm__("__GLOBAL__sub_I_RadxaQ8BUsbDevice.cpp");
}
#endif

namespace {
constexpr unsigned portCount = sizeof(radxaUsbC) / sizeof(radxaUsbC[0]);
// All offsets are relative to the Apple window at DWC3 + 0xc000.
constexpr unsigned grxthrcfg = 0x10c, gctl = 0x110, gsts = 0x118, gsnpsid = 0x120;
constexpr unsigned hw0 = 0x140, hw1 = 0x144, hw3 = 0x14c, hw6 = 0x158, hw7 = 0x15c;
constexpr unsigned dcfg = 0x700, dctl = 0x704, dsts = 0x70c;
constexpr uint32_t runStop = 1u << 31, softReset = 1u << 30, halted = 1u << 22;
constexpr uint32_t usb3 = 0x5533, usb31 = 0x3331, usb32 = 0x3332;
// IOUSBDeviceController speed ordinals, distinct from DCFG.DevSpd.
constexpr unsigned highSpeed = 2, superSpeed = 3, superSpeedPlus = 4;

unsigned speedLimit(IOService *provider) {
    OSObject *value = provider->getProperty("maximum-speed");
    if (!value) return superSpeedPlus;
    auto *speed = OSDynamicCast(OSString, value);
    if (!speed) return 0;
    if (speed->isEqualTo("high-speed")) return highSpeed;
    if (speed->isEqualTo("super-speed")) return superSpeed;
    if (speed->isEqualTo("super-speed-plus")) return superSpeedPlus;
    return 0;
}

// IOUSBDeviceController::prepareDefaults reads a whole word or a C string
// from OSData. Require direct provider data before it can apply fallbacks.
bool assignedID(OSData *data, uint32_t &value) {
    if (!data || data->getLength() != sizeof value) return false;
    memcpy(&value, data->getBytesNoCopy(), sizeof value);
    return value && value < 0xffff;
}

bool validString(OSData *data) {
    if (!data || data->getLength() < 2) return false;
    const unsigned length = data->getLength();
    auto *bytes = static_cast<const char *>(data->getBytesNoCopy());
    return strnlen(bytes, length) == length - 1;
}

// The 26C5035r Configuration-standardBringup personality supplies exactly
// one interface. Reject a replacement or timeout fallback before pull-up.
bool standardConfiguration(OSDictionary *description) {
    auto *configs = OSDynamicCast(OSArray, description->getObject("ConfigurationDescriptors"));
    if (!configs || configs->getCount() != 1) return false;
    auto *config = OSDynamicCast(OSDictionary, configs->getObject(0));
    if (!config) return false;
    auto *interfaces = OSDynamicCast(OSArray, config->getObject("Interfaces"));
    if (!interfaces || interfaces->getCount() != 1) return false;
    auto *function = OSDynamicCast(OSString, interfaces->getObject(0));
    return function && function->isEqualTo("AppleUSBMux");
}

bool matchesNumber(OSDictionary *description, const char *key, uint32_t expected) {
    auto *number = OSDynamicCast(OSNumber, description->getObject(key));
    return number && number->unsigned64BitValue() == expected;
}

bool matchesString(OSDictionary *description, const char *key, OSData *expected) {
    auto *value = OSDynamicCast(OSString, description->getObject(key));
    return value && expected->isEqualTo(value);
}
} // namespace

class RadxaQ8BUsbXdci : public AppleUSBXDCI {
    OSDeclareDefaultStructors(RadxaQ8BUsbXdci)
    unsigned port = 0;
    uint32_t vendor = 0, product = 0;
    // Borrowed from the dedicated provider, retained by IOUSBDeviceController.
    OSData *manufacturer = nullptr, *productName = nullptr;
    bool retiring = false;

    uint32_t read(unsigned offset) const { return xdciRegisters[offset / 4]; }
    void write(unsigned offset, uint32_t value) {
        xdciRegisters[offset / 4] = value;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        (void)read(offset);
    }

    bool deviceMode() const {
        return (read(gctl) & ((3u << 12) | (1u << 11))) == (2u << 12) &&
               (read(gsts) & 3) == 0;
    }

    bool stopped() const {
        const uint32_t status = read(dsts);
        return status != UINT32_MAX && (status & halted) && !(read(dctl) & (runStop | softReset));
    }

    bool configureCore(unsigned limit) {
        const uint32_t ip = read(gsnpsid) >> 16;
        if (ip != usb3 && ip != usb31 && ip != usb32) return false;
        const uint32_t params = read(hw0);
        const unsigned mode = params & 3;
        if ((mode != 0 && mode != 2) || !deviceMode() || !stopped()) return false;
        const uint32_t phy = read(hw3);
        const unsigned endpoints = (phy >> 12) & 63;
        const unsigned in = (phy >> 18) & 31;
        if (!((read(hw1) >> 15) & 63) || in < 2 || endpoints < in + 2) return false;
        const unsigned ss = phy & 3;
        unsigned maximum = highSpeed;
        if (ss == 1) maximum = superSpeed;
        if (ss == 2 && ip != usb3) maximum = superSpeedPlus;
        xdciMaxSpeed = limit < maximum ? limit : maximum;
        if (xdciMaxSpeed == highSpeed && !(phy & (3u << 2))) return false;

        // dwc3_mdwidth and dwc3_gadget_setup_nump. Only DWC_usb32 has
        // the extra width bits. Reserve three SETUPs and 16 bytes for CDC.
        unsigned width = (params >> 8) & 255;
        if (ip == usb32) width |= read(hw6) & 0x300;
        const unsigned fifoBytes = (read(hw7) >> 16) * width / 8;
        if (fifoBytes < 1024 + 40) return false;
        const unsigned packets = (fifoBytes - 40) / 1024;
        xdciNumP = packets > 16 ? 16 : packets;
        return true;
    }

    bool descriptionMatches() const {
        // createUSBDevice publishes the merged dictionary before the
        // family requests cable power. Check the effective values there.
        OSObject *object = copyProperty("DeviceDescription");
        auto *description = OSDynamicCast(OSDictionary, object);
        const bool valid = description && standardConfiguration(description) &&
            matchesNumber(description, "vendorID", vendor) &&
            matchesNumber(description, "productID", product) &&
            matchesString(description, "manufacturerString", manufacturer) &&
            matchesString(description, "productString", productName);
        OSSafeReleaseNULL(object);
        return valid;
    }

public:
    bool begin(IOService *provider, unsigned index) {
        port = index;
        if (!init() || !attach(provider)) return false;
        if (start(provider)) return true;
        // Native start unwinds its own initialized event sources on failure.
        detach(provider);
        return false;
    }

    bool start(IOService *provider) override {
        int type = 0;
        const unsigned limit = speedLimit(provider);
        manufacturer = OSDynamicCast(OSData, provider->getProperty("manufacturer-string"));
        productName = OSDynamicCast(OSData, provider->getProperty("product-string"));
        if (!limit || !validString(manufacturer) || !validString(productName) ||
            !assignedID(OSDynamicCast(OSData, provider->getProperty("vendor-id")), vendor) ||
            !assignedID(OSDynamicCast(OSData, provider->getProperty("product-id")), product) ||
            provider->getInterruptType(0, &type) != kIOReturnSuccess || !(type & kIOInterruptTypeLevel))
            return false;

        // The native free() owns the map at +0x448, including failed starts.
        xdciMap = provider->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
        if (!xdciMap || xdciMap->getLength() < kRadxaQ8BUsbDeviceSize ||
            xdciMap->getPhysicalAddress() != radxaUsbC[port].core + kRadxaQ8BUsbDeviceOffset)
            return false;
        xdciRegisters = reinterpret_cast<volatile uint32_t *>(xdciMap->getVirtualAddress());
        if (!xdciRegisters || !configureCore(limit)) return false;
        char configuration[] = "standardBringup";
        if (!provider->setProperty("configuration-string", configuration, sizeof configuration) ||
            !provider->setProperty("u1-init-disable", true) ||
            !provider->setProperty("u2-init-disable", true)) return false;

        // readyForHost registers the service. The native configurator and
        // function driver complete the description and join the PM tree.
        return AppleUSBXDCI::start(provider);
    }

    bool retire() {
        __atomic_store_n(&retiring, true, __ATOMIC_RELEASE);
        if (!isInactive()) {
            // Leave the event source running while the family ends transfers.
            // No PM tree exists yet if the configurator has not matched.
            if (getPowerState() || !stopped()) {
                if (changePowerStateWithOverrideTo(0, 0) != kIOReturnSuccess) return false;
                for (unsigned ms = 0; ms < 500 && (getPowerState() || !stopped()); ++ms)
                    IOSleep(1);
                if (getPowerState() || !stopped()) return false;
            }
            if (!terminate(kIOServiceSynchronous)) return false;
        }
        // Synchronous termination can time out with clients still attached.
        // Calling the native terminate twice would destroy the stack twice.
        return isInactive() && !getProvider() && stopped();
    }

    bool XDCI_KEEP_CONFIGURATIONS() override { return false; } // no IOPort transport
    bool XDCI_TRANSPORT_ACTIVE() override {
        return !__atomic_load_n(&retiring, __ATOMIC_ACQUIRE) && !isInactive();
    }
    uint32_t XDCI_DESIRED_POWER() override {
        return XDCI_TRANSPORT_ACTIVE() ? AppleUSBXDCI::XDCI_DESIRED_POWER() : 0;
    }
    IOReturn XDCI_POWER_ON() override {
        if (!XDCI_TRANSPORT_ACTIVE() || !deviceMode()) return kIOReturnOffline;
        if (!descriptionMatches()) {
            IOLog("[q8b-xdci] C%u refused unmatched USB description\n", port);
            return kIOReturnNotPermitted;
        }
        return kIOReturnSuccess;
    }
    IOReturn XDCI_POWER_OFF() override {
        // The connector worker owns the rails until the child has detached.
        return stopped() ? kIOReturnSuccess : kIOReturnBusy;
    }
    void XDCI_PARAMETERS() override {
        xdciInterrupters = 1;
        xdciPowerDownScale = read(gctl) >> 19;
    }
    IOReturn XDCI_CONTROLLER_RESET() override {
        if (!XDCI_TRANSPORT_ACTIVE() || !deviceMode()) return kIOReturnOffline;
        const IOReturn result = AppleUSBXDCI::XDCI_CONTROLLER_RESET();
        if (result != kIOReturnSuccess) return result;
        if (!deviceMode() || !XDCI_TRANSPORT_ACTIVE()) return kIOReturnOffline;
        xdciPowerDownScale = read(gctl) >> 19;
        // Use DCFG.NumP, not a receive threshold left by the preceding host.
        const unsigned select = (read(gsnpsid) >> 16) == usb3 ? 29 : 26;
        const uint32_t threshold = read(grxthrcfg);
        if (threshold & (1u << select)) write(grxthrcfg, threshold & ~(1u << select));
        const uint32_t speed = xdciMaxSpeed == highSpeed ? 0 : xdciMaxSpeed + 1;
        write(dcfg, (read(dcfg) & ~7u) | speed);
        return (read(dcfg) & 7) == speed ? kIOReturnSuccess : kIOReturnNotReady;
    }
    uint32_t XDCI_PERIODIC_USAGE() override { return AppleUSBXDCI::XDCI_PERIODIC_ACTIVE(); }
    // The Q8B keeps a fixed interconnect vote throughout a role.
    void XDCI_PERIODIC_SET(uint32_t) override {}
};
OSDefineMetaClassAndStructors(RadxaQ8BUsbXdci, AppleUSBXDCI)

namespace {
// Only the three worker entry points use this lock. Native callbacks never
// take it, including callbacks made synchronously by start and terminate.
IOLock *workerLock;
RadxaQ8BUsbXdci *controllers[portCount];
bool ready, constructed;

bool loadController() {
    if (constructed) return ready;
    const OSReturn result = OSKextLoadKextWithIdentifier("com.apple.driver.AppleUSBXDCI");
    if (result != kOSReturnSuccess) return false;
    const OSSymbol *name = OSSymbol::withCString("AppleUSBXDCI");
    if (!name) return false;
    const auto *base = OSMetaClass::getMetaClassWithName(name);
    name->release();
    if (base != &AppleUSBXDCI::gMetaClass || base->getClassSize() != sizeof(AppleUSBXDCI))
        return false;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return false;
    constructed = true;
    radxa_q8b_usb_device_static_init();
    return OSMetaClass::postModLoad(handle) == kOSReturnSuccess;
}
} // namespace

extern "C" bool radxa_q8b_usb_device_init(void) {
    IOLock *lock = __atomic_load_n(&workerLock, __ATOMIC_ACQUIRE);
    if (!lock) {
        IOLock *created = IOLockAlloc();
        if (!created) return false;
        if (__atomic_compare_exchange_n(&workerLock, &lock, created, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) lock = created;
        else IOLockFree(created);
    }
    IOLockLock(lock);
    ready = loadController();
    const bool loaded = ready;
    IOLockUnlock(lock);
    if (!loaded) IOLog("[q8b-xdci] AppleUSBXDCI load or registration failed\n");
    return loaded;
}

extern "C" IOService *radxa_q8b_usb_device_start(IOService *provider, unsigned index) {
    IOLock *lock = __atomic_load_n(&workerLock, __ATOMIC_ACQUIRE);
    if (!lock || !provider || index >= portCount) return nullptr;
    IOLockLock(lock);
    RadxaQ8BUsbXdci *device = nullptr;
    if (ready && !controllers[index] && !provider->isInactive()) {
        device = OSTypeAlloc(RadxaQ8BUsbXdci);
        if (device && !device->begin(provider, index)) OSSafeReleaseNULL(device);
        controllers[index] = device;
    }
    IOLockUnlock(lock);
    return device;
}

extern "C" bool radxa_q8b_usb_device_stop(IOService *device) {
    IOLock *lock = __atomic_load_n(&workerLock, __ATOMIC_ACQUIRE);
    if (!lock || !device) return false;
    IOLockLock(lock);
    bool done = false;
    for (auto &controller : controllers) {
        if (controller != device) continue;
        done = controller->retire();
        if (done) OSSafeReleaseNULL(controller);
        break;
    }
    IOLockUnlock(lock);
    return done;
}
