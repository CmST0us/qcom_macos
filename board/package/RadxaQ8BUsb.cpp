// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. See ../UNIXNU-LICENSE.
// Host glue adapted from UniXNU/QcomDwc3 (61dec8a7) and UniXNU-sheng's
// UsbProbe. Each controller has its own SPI, bus number and DMA domain.
#include "OriginalUsbXhciABI.h"
#include "RadxaQ8BUsbHardware.h"
#include "RadxaQ8BUsbDma.h"
#include "RadxaQ8BUsbTree.h"
#include "RadxaQ8BUsbControl.h"
#ifdef QCOM_MACOS_BUILD_TYPEC
#include <IOKit/IODeviceTreeSupport.h>
#include "RadxaQ8BTypeCPins.h"
#include "RadxaQ8BTypeCPhy.h"
#include "RadxaQ8BTypeCSession.h"
#include "RadxaQ8BTypeCDp.h"
#include "RadxaQ8BUsbDevice.h"
extern "C" unsigned radxa_q8b_typec_status(unsigned, char *, unsigned);
#ifdef QCOM_MACOS_BUILD_AUDIO
#include "RadxaQ8BDpAudio.h"
#endif
extern "C" void radxa_q8b_adsp_start(void);
extern "C" void radxa_q8b_adsp_stop(void);
#endif
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void radxa_q8b_usb_static_init() __asm__("__GLOBAL__sub_I_RadxaQ8BUsb.cpp");
IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
IOReturn armcpu_spi_mask(uint32_t, bool);
}

class RadxaQ8BUsbNub;

namespace {
RadxaQ8BUsbControl control;
unsigned requested, retire, workerDone;
uint64_t stormWindow;
bool retiring() { return __atomic_load_n(&retire, __ATOMIC_ACQUIRE); }

// ArmCpu keeps each IRQ route for the lifetime of the boot. A stable context
// switches to the new provider only after the old child's events have drained.
struct Controller {
    RadxaQ8BUsbHardware hw;
    RadxaQ8BUsbDma dma;
    const RadxaQ8BUsbPort *port;
    IOSimpleLock *gate;
    RadxaQ8BUsbNub *active;
    bool attached, peripheral, highSpeedOnly;
    unsigned stopping, irqCount, transfers, registered, storms;
    unsigned polls, slowestPollUs;

    bool halted() const { return __atomic_load_n(&stopping, __ATOMIC_ACQUIRE); }
    bool stop() {
        __atomic_store_n(&stopping, 1u, __ATOMIC_RELEASE);
        if (attached) armcpu_spi_mask(port->irq, true);
        return peripheral ? hw.haltPeripheral() : hw.halt();
    }
    void point(unsigned n) const {
        if (!port->typeC()) radxa_q8b_usb_point(n);
    }
};

Controller mp{};
#ifdef QCOM_MACOS_BUILD_TYPEC
uint32_t usbVendor, usbProduct;

bool deviceDescriptor() {
    auto *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen) return false;
    auto readID = [chosen](const char *name, uint32_t &value) {
        auto *data = OSDynamicCast(OSData, chosen->getProperty(name));
        if (!data || data->getLength() != sizeof value) return false;
        memcpy(&value, data->getBytesNoCopy(), sizeof value);
        return value && value < 0xffff;
    };
    const bool valid = readID("usb-device-vendor-id", usbVendor) &&
                       readID("usb-device-product-id", usbProduct);
    chosen->release();
    return valid;
}
#endif

// Only the worker touches IOKit or MMIO for diagnostics. BootLog and the
// serial heartbeat copy a consistent, bounded sample without delaying it.
struct Sample {
    RadxaQ8BUsbTree tree;
    int stage, dmaResult;
    unsigned kext, power, cmd, sts, port[6], fsr, irq, progress, sources, stormCount;
    unsigned polls, maxGap, frame, iman[3], dequeue[3];
    uint64_t pollDeadline;
    unsigned domain, master, cfg, axi, id, global, cap, params;
    unsigned slot, bank, previousBank, sctlr, cba2r;
    unsigned mismatch, expected, actual, mask;
};
Sample latest;
IOSimpleLock *sampleLock;

void publish(const Sample &sample) {
    auto flags = IOSimpleLockLockDisableInterrupt(sampleLock);
    latest = sample;
    IOSimpleLockUnlockEnableInterrupt(sampleLock, flags);
}

bool snapshot(Sample &sample) {
    if (!__atomic_load_n(&sampleLock, __ATOMIC_ACQUIRE)) return false;
    auto flags = IOSimpleLockLockDisableInterrupt(sampleLock);
    sample = latest;
    IOSimpleLockUnlockEnableInterrupt(sampleLock, flags);
    return sample.stage != 0;
}

void quiesce() {
    if (mp.halted()) return;
    radxa_q8b_usb_point(18);
    const bool halted = mp.stop();
    // The MP controller is never reused in this boot. Keep its dedicated
    // context and wired tables until PSCI reset. Accessing SMRs late can
    // hang SC8280XP (also observed by NativeUfs during handoff).
    radxa_q8b_usb_point(halted ? 19 : 21);
    IOLog("[Q8B] USB MP halted=%u\n", halted);
}
}

class RadxaQ8BUsbNub : public IOService {
    OSDeclareDefaultStructors(RadxaQ8BUsbNub)
    struct Source {
        IOInterruptAction action;
        OSObject *owner;
        void *context;
        unsigned enabled;
    };
    Source *sources = nullptr;
    Controller *controller = nullptr;
    int count = 0, highWater = 0;
    unsigned burst = 0;
    uint64_t window = 0, masked = 0;

    bool dispatch(int index) {
        Source &src = sources[index];
        if (!__atomic_load_n(&src.enabled, __ATOMIC_ACQUIRE) || !src.action || controller->halted())
            return false;
        src.action(src.owner, src.context, this, index);
        return true;
    }

    static void interrupt(void *context) {
        auto &c = *static_cast<Controller *>(context);
        auto flags = IOSimpleLockLockDisableInterrupt(c.gate);
        auto *nub = c.active;
        if (nub && !c.halted()) nub->handleInterrupt();
        else armcpu_spi_mask(c.port->irq, true);
        IOSimpleLockUnlockEnableInterrupt(c.gate, flags);
    }

    void handleInterrupt() {
        auto &c = *controller;
        __atomic_fetch_add(&c.irqCount, 1u, __ATOMIC_RELAXED);
        const uint64_t now = mach_absolute_time();
        if (now - window >= stormWindow) {
            burst = 0;
            window = now;
        }
        if (++burst > 4000) {
            __atomic_store_n(&masked, now, __ATOMIC_RELEASE);
            __atomic_fetch_add(&c.storms, 1u, __ATOMIC_RELAXED);
            armcpu_spi_mask(c.port->irq, true);
        } else if (!dispatch(0)) {
            armcpu_spi_mask(c.port->irq, true);
        }
    }

public:
    Controller &bus() { return *controller; }

    void servicePending() {
        auto &c = bus();
        auto &hw = c.hw;
        auto flags = IOSimpleLockLockDisableInterrupt(c.gate);
        if (c.active == this && !c.halted()) {
            if (masked && mach_absolute_time() - masked >= stormWindow / 10) {
                if (!c.peripheral && (hw.read(hw.interrupter(0)) & 1)) dispatch(0);
                __atomic_store_n(&masked, 0u, __ATOMIC_RELEASE);
                if (__atomic_load_n(&sources[0].enabled, __ATOMIC_ACQUIRE))
                    armcpu_spi_mask(c.port->irq, false);
            }
            for (int i = 1; i < highWater; ++i) {
                if (sources[i].action && (hw.read(hw.interrupter(unsigned(i))) & 1) && dispatch(i))
                    __atomic_fetch_add(&c.transfers, 1u, __ATOMIC_RELAXED);
            }
        }
        IOSimpleLockUnlockEnableInterrupt(c.gate, flags);
    }

    bool configure(Controller &c) {
        controller = &c;
        const auto &port = *c.port;
        count = c.peripheral ? 1 : int(c.hw.sources);
        if (!c.gate) c.gate = IOSimpleLockAlloc();
        if (!c.gate) return false;
        sources = IONewZero(Source, unsigned(count));
        if (!sources) return false;
        uint64_t base = port.core;
        unsigned bytes = c.hw.hostSize;
#ifdef QCOM_MACOS_BUILD_TYPEC
        if (c.peripheral) {
            base += kRadxaQ8BUsbDeviceOffset;
            bytes = kRadxaQ8BUsbDeviceSize;
            char manufacturer[] = "QcomMacos";
            char product[] = "RadxaQ8B";
            if (!setProperty("vendor-id", &usbVendor, sizeof usbVendor) ||
                !setProperty("product-id", &usbProduct, sizeof usbProduct) ||
                !setProperty("manufacturer-string", manufacturer, sizeof manufacturer) ||
                !setProperty("product-string", product, sizeof product)) return false;
        }
        if (c.highSpeedOnly && !setProperty("maximum-speed", "high-speed")) return false;
#endif
        IODeviceMemory *memory = IODeviceMemory::withRange(base, bytes);
        const OSObject *resources[] = {memory};
        OSArray *ranges = memory ? OSArray::withObjects(resources, 1) : nullptr;
        OSSafeReleaseNULL(memory);
        if (!ranges) return false;
        setDeviceMemory(ranges);
        ranges->release();
        setName(port.name);
        uint32_t number = port.bus;
        if (!setProperty("bus-number", &number, sizeof number)) return false;
        if (!port.typeC() && !setProperty("kUSBWakeExtraCurrentLimit", 1000ULL, 32)) return false;
        return true;
    }

    void free() override {
        if (sources) IODelete(sources, Source, unsigned(count));
        IOService::free();
    }

    void bind() {
        auto &c = bus();
        auto flags = IOSimpleLockLockDisableInterrupt(c.gate);
        c.active = this;
        __atomic_store_n(&c.stopping, 0u, __ATOMIC_RELEASE);
        IOSimpleLockUnlockEnableInterrupt(c.gate, flags);
    }

    void unbind() {
        auto &c = bus();
        auto flags = IOSimpleLockLockDisableInterrupt(c.gate);
        if (c.active == this) {
            c.active = nullptr;
            if (c.attached) armcpu_spi_mask(c.port->irq, true);
            __atomic_store_n(&c.registered, 0u, __ATOMIC_RELAXED);
        }
        IOSimpleLockUnlockEnableInterrupt(c.gate, flags);
    }

    IOReturn getInterruptType(int source, int *type) override {
        if (source < 0 || source >= count || !type) return kIOReturnNoInterrupt;
        *type = kIOInterruptTypeLevel;
        return kIOReturnSuccess;
    }

    IOReturn registerInterrupt(int source, OSObject *owner, IOInterruptAction handler, void *context) override {
        auto &c = bus();
        if (source < 0 || source >= count || !handler || c.halted()) return kIOReturnNoInterrupt;
        if (!source && !c.attached) {
            IOReturn rc = armcpu_spi_attach(c.port->irq, false, interrupt, &c, nullptr, nullptr);
            if (rc != kIOReturnSuccess) return rc;
            c.attached = true;
            armcpu_spi_mask(c.port->irq, true);
        }
        auto flags = IOSimpleLockLockDisableInterrupt(c.gate);
        Source &src = sources[source];
        IOReturn rc = kIOReturnNoResources;
        if (c.active == this && !src.action) {
            src = {handler, owner, context, 0};
            if (source >= highWater) highWater = source + 1;
            if (source < 32) __atomic_fetch_or(&c.registered, 1u << source, __ATOMIC_RELAXED);
            rc = kIOReturnSuccess;
        }
        IOSimpleLockUnlockEnableInterrupt(c.gate, flags);
        return rc;
    }

    IOReturn unregisterInterrupt(int source) override {
        if (source < 0 || source >= count) return kIOReturnNoInterrupt;
        disableInterrupt(source);
        auto &c = bus();
        auto flags = IOSimpleLockLockDisableInterrupt(c.gate);
        sources[source] = {};
        if (c.active == this && source < 32)
            __atomic_fetch_and(&c.registered, ~(1u << source), __ATOMIC_RELAXED);
        IOSimpleLockUnlockEnableInterrupt(c.gate, flags);
        return kIOReturnSuccess;
    }

    IOReturn enableInterrupt(int source) override {
        auto &c = bus();
        if (source < 0 || source >= count || c.halted()) return kIOReturnNoInterrupt;
        __atomic_store_n(&sources[source].enabled, 1u, __ATOMIC_RELEASE);
        if (source || __atomic_load_n(&masked, __ATOMIC_ACQUIRE)) return kIOReturnSuccess;
        return armcpu_spi_mask(c.port->irq, false);
    }

    IOReturn disableInterrupt(int source) override {
        if (source < 0 || source >= count) return kIOReturnNoInterrupt;
        __atomic_store_n(&sources[source].enabled, 0u, __ATOMIC_RELEASE);
        return source ? kIOReturnSuccess : armcpu_spi_mask(controller->port->irq, true);
    }

    void systemWillShutdown(IOOptionBits specifier) override {
        if (controller->port->typeC()) {
            __atomic_store_n(&retire, 1u, __ATOMIC_RELEASE);
            controller->stop();
        } else {
            quiesce();
        }
        IOService::systemWillShutdown(specifier);
    }
};
OSDefineMetaClassAndStructors(RadxaQ8BUsbNub, IOService)

class RadxaQ8BUsbXhci : public AppleUSBXHCI {
    OSDeclareDefaultStructors(RadxaQ8BUsbXhci)
    IOTimerEventSource *timer = nullptr;
    IOWorkLoop *irqLoop = nullptr;
    RadxaQ8BUsbNub *nub = nullptr;
    uint64_t lastPoll = 0;

    static void poll(OSObject *owner, IOTimerEventSource *source) {
        auto *host = static_cast<RadxaQ8BUsbXhci *>(owner);
        auto &c = host->nub->bus();
        auto &hw = c.hw;
        if (c.halted() || host->isInactive() || !source->isEnabled()) return;
        const uint64_t now = mach_absolute_time();
        if (host->lastPoll) {
            uint64_t elapsed;
            absolutetime_to_nanoseconds(now - host->lastPoll, &elapsed);
            const unsigned gap = unsigned(elapsed / 1000);
            if (gap > __atomic_load_n(&c.slowestPollUs, __ATOMIC_RELAXED))
                __atomic_store_n(&c.slowestPollUs, gap, __ATOMIC_RELAXED);
        }
        host->lastPoll = now;
        __atomic_add_fetch(&c.polls, 1u, __ATOMIC_RELAXED);
        if (host->getPowerState() == 3 && (hw.read(hw.command) & hw.run)) {
            if (!c.port->typeC()) control.sample(hw);
            host->nub->servicePending();
        }
        if (!c.halted() && source->isEnabled()) source->setTimeoutMS(1);
    }

    void detachSources() {
        if (timer) {
            timer->disable();
            timer->cancelTimeout();
            if (auto *loop = timer->getWorkLoop()) loop->removeEventSource(timer);
            OSSafeReleaseNULL(timer);
        }
        OSSafeReleaseNULL(irqLoop);
    }

public:
    bool start(IOService *provider) override {
        nub = OSDynamicCast(RadxaQ8BUsbNub, provider);
        if (!nub || !AppleUSBXHCI::start(provider)) return false;
        nub->bus().point(13);
        // A synchronous alternate-interface change may wait on the host
        // work loop for a transfer on interrupter 1 or 2. Their event
        // sources need an independent producer, just like the wired SPI.
        irqLoop = IOWorkLoop::workLoop();
        timer = IOTimerEventSource::timerEventSource(this, poll);
        if (!irqLoop || !timer || irqLoop->addEventSource(timer) != kIOReturnSuccess ||
            timer->setTimeoutMS(1) != kIOReturnSuccess) {
            detachSources();
            AppleUSBXHCI::stop(provider);
            return false;
        }
        return true;
    }

    void stop(IOService *provider) override {
        detachSources();
        AppleUSBXHCI::stop(provider);
    }

    // A fixed host has no Type-C role event to wake it on an insertion.
    uint32_t XHCI_DESIRED_POWER() override { return 3; }
    uint32_t XHCI_READ32(void *base, uint32_t offset) override {
        return *RadxaQ8BUsbHardware::address(base, offset);
    }
    uint64_t XHCI_READ64(void *base, uint32_t offset) override {
        auto *reg = RadxaQ8BUsbHardware::address(base, offset);
        uint64_t low = reg[0];
        return low | (uint64_t(reg[1]) << 32);
    }
    void XHCI_WRITE32(void *base, uint32_t offset, uint32_t value) override {
        *RadxaQ8BUsbHardware::address(base, offset) = value;
        RadxaQ8BUsbHardware::barrier();
    }
    void XHCI_WRITE64(void *base, uint32_t offset, uint64_t value) override {
        // DWC3 latches a pair when the low word is written.
        auto *reg = RadxaQ8BUsbHardware::address(base, offset);
        reg[1] = uint32_t(value >> 32);
        RadxaQ8BUsbHardware::barrier();
        reg[0] = uint32_t(value);
        RadxaQ8BUsbHardware::barrier();
    }
};
OSDefineMetaClassAndStructors(RadxaQ8BUsbXhci, AppleUSBXHCI)

namespace {
IOService *startController(Controller &c) {
    static IOPMPowerState states[2] = {
        {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {1, kIOPMDeviceUsable, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    IOService *platform = IOService::getPlatform();
    auto *nub = OSTypeAlloc(RadxaQ8BUsbNub);
    if (!platform || !nub || !nub->init() || !nub->configure(c) || !nub->attach(platform)) {
        OSSafeReleaseNULL(nub);
        return nullptr;
    }
    if (!nub->start(platform)) {
        nub->detach(platform);
        nub->release();
        return nullptr;
    }
    nub->bind();
    c.point(9);
    nub->PMinit();
    platform->joinPMtree(nub);
    if (nub->registerPowerDriver(nub, states, 2) == kIOReturnSuccess) {
        nub->makeUsable();
        nub->changePowerStateTo(1);
        nub->changePowerStateToPriv(1);
        nub->registerService();
        c.point(10);
#ifdef QCOM_MACOS_BUILD_TYPEC
        if (c.peripheral) {
            IOService *device = radxa_q8b_usb_device_start(nub, c.port->index());
            if (device) {
                nub->release();
                return device;
            }
        } else
#endif
        {
            auto *host = OSTypeAlloc(RadxaQ8BUsbXhci);
            c.point(11);
            if (host && host->init() && host->attach(nub)) {
                c.point(12);
                if (host->start(nub)) {
                    c.point(14);
                    host->makeUsable();
                    host->changePowerStateTo(3);
                    host->changePowerStateToPriv(3);
                    nub->release();
                    return host;
                }
                host->detach(nub);
            }
            OSSafeReleaseNULL(host);
        }
    }
    nub->unbind();
    nub->terminate(kIOServiceSynchronous);
    nub->PMstop();
    nub->release();
    return nullptr;
}

#ifdef QCOM_MACOS_BUILD_TYPEC
struct ConnectorSample {
    RadxaQ8BTypeCState state;
    bool known, display;
    int phy, usb, dp, dma;
    unsigned role, bank, fault, irq, interrupts, hs, ss, attempts;
    RadxaQ8BUsbTree devices;
};

ConnectorSample connectorSamples[2];
unsigned typeCWorker, stopTypeC;
bool usbClassesReady, deviceAvailable;

struct Connector {
    Controller bus;
    RadxaQ8BTypeCPins pins;
    RadxaQ8BTypeCPhy phy;
    RadxaQ8BTypeCSession session;
    IOService *child;
    RadxaQ8BUsbNub *provider;
    bool prepared, mapped, pendingHalt;
    int dmaResult;
    unsigned attempts;
    uint64_t retryAt, publishAt, scanAt;
    RadxaQ8BUsbTree devices;
    RadxaQ8BTypeCState last;

    int isolate() {
        if (session.lanes && !pins.sbu(*bus.port, false, false)) return -EIO;
        return 0;
    }

    int route(bool flipped, unsigned lanes) {
        const auto &port = *bus.port;
        if (!prepared) {
            int rc = phy.power(port.index());
            if (!rc) rc = bus.hw.takeOver(port);
            if (rc) return rc;
        }
        bus.hw.wakePhys();
        const int rc = prepared ? phy.orient(flipped, lanes) : phy.prepare(port.index(), flipped, lanes);
        if (rc < 0) return rc;
        prepared = true;
        bus.highSpeedOnly = lanes == 4 || rc == RadxaQ8BTypeCPhy::kUsb2Only;
        if (lanes && !pins.sbu(port, true, flipped)) return -EIO;
        return rc;
    }

    int attach(RadxaQ8BTypeCSession::Role role) {
        if (!usbClassesReady) return -ENODEV;
        bus.peripheral = role == RadxaQ8BTypeCSession::Device;
        if (bus.peripheral && !deviceAvailable) return -ENODEV;
        int rc = bus.peripheral ? bus.hw.deviceMode() : bus.hw.hostMode();
        if (rc) return rc;
        if (!mapped) {
            if (dmaResult == -10 && !bus.dma.restore()) return -EBUSY;
            dmaResult = bus.dma.prepare(bus.port->sid);
            if (dmaResult) return -EIO;
            mapped = true;
        }
        rc = phy.role(bus.peripheral);
        if (rc) return rc;
        child = startController(bus);
        if (!child) {
            rc = detach();
            return rc ? rc : -ENXIO;
        }
        scanAt = 0;
        devices = {};
        provider = bus.active;
        provider->retain();
        return 0;
    }

    int detach() {
        pendingHalt = true;
        // The device driver releases its event buffers on termination.
        // Keep the provider and its IRQ bound until the child has finished.
        if (child && bus.peripheral) {
            if (!radxa_q8b_usb_device_stop(child)) return -EBUSY;
            child = nullptr;
        }
        if (provider) {
            if (!provider->terminate(kIOServiceSynchronous)) return -EBUSY;
            provider->unbind();
            provider->PMstop();
            OSSafeReleaseNULL(child);
            OSSafeReleaseNULL(provider);
        }
        if (!bus.stop()) return -ETIMEDOUT;
        if (phy.role(false)) return -EIO;
        pendingHalt = false;
        return 0;
    }

    void audio(bool active) const {
#ifdef QCOM_MACOS_BUILD_AUDIO
        const unsigned index = bus.port->index();
        radxa_q8b_dp_audio_link(index, active && radxa_q8b_typec_dp_audio_capable(index));
#else
        (void)active;
#endif
    }

    int display(bool flipped, unsigned lanes, bool irq) const {
        return radxa_q8b_typec_dp_update(bus.port->index(), flipped, lanes, lanes != 0, irq);
    }

    void publishStatus(bool known, const RadxaQ8BTypeCState &s) {
        ConnectorSample sample = {};
        sample.state = s;
        sample.known = known;
        sample.phy = session.phy;
        sample.usb = session.usb;
        sample.dp = session.dp;
        sample.dma = dmaResult;
        sample.role = session.role;
        sample.display = session.video;
        sample.bank = bus.dma.bank;
        sample.irq = __atomic_load_n(&bus.irqCount, __ATOMIC_RELAXED);
        sample.interrupts = __atomic_load_n(&bus.registered, __ATOMIC_RELAXED);
        sample.attempts = attempts;
        if (child && !bus.halted()) {
            sample.fault = bus.dma.faults();
            if (!bus.peripheral && child->getPowerState() == 3) {
                // Hub children can come and go without a root-port speed change.
                if (scanAt <= mach_absolute_time()) {
                    devices = radxaQ8BUsbScan(child);
                    clock_interval_to_deadline(2, NSEC_PER_SEC, &scanAt);
                }
                sample.devices = devices;
                for (unsigned n = 0; n < bus.hw.ports; ++n) {
                    const unsigned status = bus.hw.read(bus.hw.portOffset(n));
                    if (!(status & 1) || status == UINT32_MAX) continue;
                    const unsigned speed = (status >> 10) & 15;
                    if (speed >= 4) sample.ss = speed;
                    else sample.hs = speed;
                }
            }
        }
        const unsigned index = bus.port->index();
        auto flags = IOSimpleLockLockDisableInterrupt(sampleLock);
        const auto previous = connectorSamples[index];
        connectorSamples[index] = sample;
        IOSimpleLockUnlockEnableInterrupt(sampleLock, flags);

        // SSH and local users can inspect either connector, even when no
        // USB child exists (charger, detached cable, or DP-only display).
        if (publishAt > mach_absolute_time() && previous.attempts == attempts && previous.known == known) return;
        clock_interval_to_deadline(2, NSEC_PER_SEC, &publishAt);
        char row[512];
        if (radxa_q8b_typec_status(index, row, sizeof row)) {
            auto *service = IOService::getResourceService();
            if (service) service->setProperty(index ? "RadxaQ8B-USB-C1" : "RadxaQ8B-USB-C0", row);
        }
    }

    void poll() {
        RadxaQ8BTypeCState s = {};
        const bool known = radxa_q8b_typec_policy_get(bus.port->index(), &s);
        if (provider && bus.peripheral) provider->servicePending();
        if (!known && s.linkUp && s.generation == last.generation &&
            (!session.routed || session.generation == s.generation) && !pendingHalt) {
            RadxaQ8BTypeCState waiting = last;
            waiting.linkUp = true;
            publishStatus(false, waiting);
            return; // A new GET_CONNECTOR_STATUS is pending.
        }
        if (s.connected && !s.orientationKnown) {
            s.orientationKnown = pins.orientation(*bus.port, s.flipped);
            if (!s.orientationKnown) {
                publishStatus(false, s);
                return;
            }
        }
        const bool change = s.generation != last.generation || s.connected != last.connected ||
            s.flipped != last.flipped ||
            s.dpLanes != last.dpLanes || s.hpd != last.hpd || s.hpdDropped ||
            (s.hpdIrq && session.video) ||
            RadxaQ8BTypeCSession::dataRole(s) != RadxaQ8BTypeCSession::dataRole(last);
        if (change || (retryAt && mach_absolute_time() >= retryAt)) {
            ++attempts;
            const bool ok = session.apply(*this, s);
            retryAt = 0;
            const bool unavailable = !usbClassesReady || (!s.host && !deviceAvailable);
            if (!ok && !(unavailable && session.usb == -ENODEV && !session.dp))
                clock_interval_to_deadline(2, NSEC_PER_SEC, &retryAt);
            if (change || ok)
                IOLog("[q8b-typec] C%u connected=%u cc=%u host=%u lanes=%u hpd=%u phy=%d usb=%d dp=%d\n",
                      bus.port->index(), s.connected, s.flipped + 1, s.host, s.dpLanes, s.hpd,
                      session.phy, session.usb, session.dp);
        }
        last = s;
        publishStatus(known, s);
    }
};

Connector connectors[2];

void connectorWorker(void *, wait_result_t) {
    radxa_q8b_adsp_start();
    deviceAvailable = usbClassesReady && deviceDescriptor() && radxa_q8b_usb_device_init();
    for (unsigned i = 0; i < 2; ++i) connectors[i].bus.port = radxaUsbC + i;
    while (!retiring() && !__atomic_load_n(&stopTypeC, __ATOMIC_ACQUIRE)) {
        for (auto &connector : connectors) connector.poll();
        IOSleep(100);
    }
    for (auto &connector : connectors) {
        if (connector.session.apply(connector, {}))
            connector.phy.close();
        else IOLog("[q8b-typec] C%u stop pending\n", connector.bus.port->index());
    }
    radxa_q8b_adsp_stop();
    __atomic_store_n(&typeCWorker, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

void launchConnectors() {
    thread_t thread = nullptr;
    __atomic_store_n(&typeCWorker, 1u, __ATOMIC_RELEASE);
    if (kernel_thread_start(connectorWorker, nullptr, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
    else __atomic_store_n(&typeCWorker, 0u, __ATOMIC_RELEASE);
}
#endif

int loadDrivers(Sample &sample) {
    sample.kext = unsigned(OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI"));
    const OSSymbol *name = OSSymbol::withCString("AppleUSBXHCI");
    bool available = name && OSMetaClass::getMetaClassWithName(name);
    OSSafeReleaseNULL(name);
    if (!available) return -6;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return -7;
    radxa_q8b_usb_static_init();
    if (OSMetaClass::postModLoad(handle)) return -8;
    nanoseconds_to_absolutetime(100000000, &stormWindow);
    return 0;
}

int prepareMp(Sample &sample) {
    radxa_q8b_usb_point(1);
    auto &hw = mp.hw;
    auto &dma = mp.dma;
    int result = hw.takeOver(radxaUsbMp);
    if (!result) result = hw.hostMode();
    sample.domain = hw.domain;
    sample.master = hw.master;
    sample.axi = hw.axi;
    sample.cfg = hw.cfg;
    sample.id = hw.id;
    sample.global = hw.global;
    sample.cap = hw.capability;
    sample.params = hw.params;
    if (result) return result;
    sample.stage = 2;
    publish(sample);
    radxa_q8b_usb_point(2);
    sample.stage = 3;
    publish(sample);
    radxa_q8b_usb_point(3);
    sample.dmaResult = dma.prepare(mp.port->sid);
    sample.slot = dma.slot;
    sample.bank = dma.bank;
    sample.previousBank = dma.previousBank;
    sample.sctlr = dma.previousSctlr;
    sample.cba2r = dma.previousCba2r;
    sample.mismatch = dma.mismatchOffset;
    sample.expected = dma.mismatchExpected;
    sample.actual = dma.mismatchActual;
    sample.mask = dma.mismatchMask;
    if (sample.dmaResult) {
        if (sample.dmaResult == -10) dma.restore();
        return -9;
    }
    sample.stage = 4;
    publish(sample);
    return 0;
}

int observe(Sample &sample) {
    auto &hw = mp.hw;
    auto &dma = mp.dma;
    radxa_q8b_usb_point(8);
    auto *host = startController(mp);
    if (!host) {
        sample.fsr = dma.faults();
        quiesce();
        return -10;
    }
    radxa_q8b_usb_point(15);
    sample.stage = 10;
    while (!mp.halted() && !host->isInactive() && !retiring()) {
        sample.tree = radxaQ8BUsbScan(host);
        if (mp.halted()) break;
        control.observe(sample.tree.bluetooth == 1);
        sample.power = host->getPowerState();
        sample.cmd = hw.read(hw.command);
        sample.sts = hw.read(hw.status);
        for (unsigned i = 0; i < hw.ports && i < sizeof(sample.port) / sizeof(*sample.port); ++i)
            sample.port[i] = hw.read(hw.portOffset(i));
        sample.irq = __atomic_load_n(&mp.irqCount, __ATOMIC_RELAXED);
        sample.sources = __atomic_load_n(&mp.registered, __ATOMIC_RELAXED);
        sample.stormCount = __atomic_load_n(&mp.storms, __ATOMIC_RELAXED);
        sample.progress = __atomic_load_n(&mp.transfers, __ATOMIC_RELAXED);
        const unsigned currentPolls = __atomic_load_n(&mp.polls, __ATOMIC_RELAXED);
        if (currentPolls != sample.polls) {
            // Allow two 2-second scans plus scheduling slack. Both the
            // independent xHCI timer and this observer must keep running.
            clock_interval_to_deadline(5, NSEC_PER_SEC, &sample.pollDeadline);
            sample.polls = currentPolls;
        }
        sample.maxGap = __atomic_load_n(&mp.slowestPollUs, __ATOMIC_RELAXED);
        sample.frame = hw.read(hw.runtime) & 0x3fff;
        for (unsigned i = 0; i < hw.sources && i < sizeof(sample.iman) / sizeof(*sample.iman); ++i) {
            const unsigned base = hw.interrupter(i);
            sample.iman[i] = hw.read(base) & 3;
            // Report only the event slot within a page, never a DMA address.
            sample.dequeue[i] = (hw.read(base + 0x18) >> 4) & 0xff;
        }
        sample.fsr = dma.faults();
        publish(sample);
        for (unsigned i = 0; i < 20 && !retiring(); ++i)
            IOSleep(100);
    }
    // The timed trial is about to end. Remove the bus while DriverKit's
    // clients can still reply, before launchd tears down the HID session.
    if (!mp.halted() && !host->isInactive()) {
        IOService *provider = host->getProvider();
        if (provider) {
            provider->retain();
            radxa_q8b_usb_point(16);
            if (provider->terminate(kIOServiceSynchronous)) {
                static_cast<RadxaQ8BUsbNub *>(provider)->unbind();
                provider->PMstop();
                radxa_q8b_usb_point(17);
                quiesce();
            }
            provider->release();
        }
    }
    host->release();
    radxa_q8b_usb_point(20);
    sample.tree = {};
    return 11;
}

void worker(void *fixedHost, wait_result_t) {
    Sample sample = {};
    sample.stage = 1;
    if (fixedHost) publish(sample);
    // Start hub enumeration early for the H4 relay and the USB handoff trials.
    unsigned radio = 0, transport = ~0u, wmt = 0;
    PE_parse_boot_argn("bt-transport-override", &transport, sizeof transport);
    const bool preload = PE_parse_boot_argn("q8b-wmt", &wmt, sizeof wmt) && wmt == 1;
    const bool trial = PE_parse_boot_argn("q8b-radio", &radio, sizeof radio) && radio == 1 &&
        (transport == 0 || preload);
    control.enabled = trial && transport == 0 && preload;
#ifdef QCOM_MACOS_BUILD_TYPEC
    IOSleep(1000);
#else
    IOSleep((transport == 1 || trial) ? 1000 : 9000);
#endif
    const int drivers = loadDrivers(sample);
    // Reserve the fixed host's DMA route first when it is present. Neither
    // its boot selector nor an xHCI load failure disables UCSI or DP.
    int ready = drivers;
    if (fixedHost && !drivers) {
        mp.port = &radxaUsbMp;
        ready = prepareMp(sample);
    }
#ifdef QCOM_MACOS_BUILD_TYPEC
    usbClassesReady = drivers == 0;
    if (!retiring() && !__atomic_load_n(&stopTypeC, __ATOMIC_ACQUIRE)) launchConnectors();
#endif
    if (fixedHost) {
        sample.stage = ready ? ready : observe(sample);
        publish(sample);
        IOLog("[Q8B] USB MP exit=%d dma=%d load=%x\n", sample.stage, sample.dmaResult, sample.kext);
    }
    __atomic_store_n(&workerDone, 1u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}
}

#ifdef QCOM_MACOS_BUILD_TYPEC
extern "C" void radxa_q8b_typec_shutdown() {
    __atomic_store_n(&stopTypeC, 1u, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 800; ++i) {
        if (!__atomic_load_n(&typeCWorker, __ATOMIC_ACQUIRE)) return;
        IOSleep(10);
    }
    IOLog("[q8b-typec] connector worker still draining\n");
}

extern "C" unsigned radxa_q8b_typec_status(unsigned index, char *row, unsigned cap) {
    if (index >= 2 || !__atomic_load_n(&sampleLock, __ATOMIC_ACQUIRE)) return 0;
    auto flags = IOSimpleLockLockDisableInterrupt(sampleLock);
    const auto p = connectorSamples[index];
    IOSimpleLockUnlockEnableInterrupt(sampleLock, flags);
    const auto &s = p.state;
    int n = snprintf(row, cap,
        "[q8b-typec] port=%u glink=%u known=%u connected=%u cc=%u role=%u source=%u power=%u rdo=%x"
        " data=%u pin=%u lanes=%u hpd=%u"
        " phy=%d dma=%d cb=%u fsr=%x usb=%d hs=%u ss=%u irq=%u src=%x dp=%d video=%u events=%u"
        " dev=%u hubs=%u ifs=%u ms=%u media=%u",
        index, s.linkUp, p.known, s.connected, s.orientationKnown ? unsigned(s.flipped) + 1 : 0,
        p.role, s.source, s.powerMode, s.request, s.usbData, s.dpPin, s.dpLanes, s.hpd,
        p.phy, p.dma, p.bank, p.fault, p.usb,
        p.hs, p.ss, p.irq, p.interrupts, p.dp, p.display, p.attempts,
        p.devices.devices, p.devices.hubs, p.devices.interfaces, p.devices.storage, p.devices.media);
    if (n <= 0 || unsigned(n) >= cap) return 0;
    if (s.powerReading && p.known) {
        const int extra = snprintf(row + n, cap - n, " vbus_mv=%u avg_ma=%u peak_ma=%u",
                                   s.vbusMv, s.averageMa, s.peakMa);
        if (extra <= 0 || unsigned(extra) >= cap - n) return 0;
        n += extra;
    }
    return unsigned(n);
}
#endif

extern "C" void radxa_q8b_usb_shutdown() {
    if (!__atomic_load_n(&requested, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&retire, 1u, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 500; ++i) {
        if (__atomic_load_n(&workerDone, __ATOMIC_ACQUIRE)) return;
        IOSleep(10);
    }
    IOLog("[Q8B] USB MP removal pending at reboot\n");
}

extern "C" void radxa_q8b_usb_init() {
    unsigned enabled = 0;
    const bool fixedHost = PE_parse_boot_argn("q8b-usb", &enabled, sizeof enabled) && enabled == 1;
#ifndef QCOM_MACOS_BUILD_TYPEC
    if (!fixedHost) return;
#endif
    if (__atomic_exchange_n(&requested, 1u, __ATOMIC_ACQ_REL)) return;
    IOSimpleLock *lock = IOSimpleLockAlloc();
    if (!lock) {
        __atomic_store_n(&workerDone, 1u, __ATOMIC_RELEASE);
        return;
    }
    __atomic_store_n(&sampleLock, lock, __ATOMIC_RELEASE);
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, fixedHost ? &mp : nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        Sample sample = {};
        sample.stage = -11;
        publish(sample);
        __atomic_store_n(&workerDone, 1u, __ATOMIC_RELEASE);
    }
}

extern "C" unsigned radxa_q8b_usb_ready(void) {
    Sample s;
    if (!snapshot(s) || s.stage != 10 || s.dmaResult || s.fsr || s.stormCount ||
        mp.halted() || retiring()) return 0;

    // An empty bus needs all three interrupt sources but may have no HID
    // clients, transfers or port-change interrupts. Use host state only.
    constexpr unsigned running = RadxaQ8BUsbHardware::run | RadxaQ8BUsbHardware::interrupt;
    constexpr unsigned hostErrors = (1u << 2) | (1u << 12); // USBSTS.HSE and HCE
    return s.power == 3 && s.sources == mp.hw.sourceMask() && (s.cmd & (running | RadxaQ8BUsbHardware::reset)) == running &&
           !(s.sts & (RadxaQ8BUsbHardware::halted | RadxaQ8BUsbHardware::notReady | hostErrors)) &&
           mach_absolute_time() < s.pollDeadline;
}

extern "C" unsigned radxa_q8b_usb_status(char *row, unsigned cap) {
    Sample s;
    if (!snapshot(s)) return 0;
    const auto &t = s.tree;
    return unsigned(snprintf(row, cap,
        "[q8b-usb] stage=%d dma=%d load=%x gdsc=%x clk=%x/%x/%x id=%x gctl=%x cap=%x hcs=%x"
        " slot=%u cb=%u prev=%u/%x/%x fsr=%x pm=%u cmd=%x sts=%x port=%x/%x/%x/%x/%x/%x"
        " irq=%u progress=%u ports=%u dev=%u hubs=%u ifs=%u hid=%u kbd=%u mouse=%u open=%u rx=%u"
        " pair=%u clients=%u ke=%u pe=%u drop=%u src=%x storms=%u check=%x/%x/%x/%x"
        " polls=%u gap_us=%u mf=%x iman=%x/%x/%x erdp=%x/%x/%x",
        s.stage, s.dmaResult, s.kext, s.domain, s.master, s.axi, s.cfg, s.id, s.global, s.cap, s.params,
        s.slot, s.bank, s.previousBank, s.sctlr, s.cba2r, s.fsr, s.power, s.cmd, s.sts,
        s.port[0], s.port[1], s.port[2], s.port[3], s.port[4], s.port[5], s.irq, s.progress,
        t.ports, t.devices, t.hubs, t.interfaces, t.hid, t.keyboards, t.pointers, t.opened, t.receivers,
        t.receiverRoles, t.clients, t.keyEvents, t.pointerEvents, t.drops, s.sources, s.stormCount,
        s.mismatch, s.expected, s.actual, s.mask, s.polls, s.maxGap, s.frame,
        s.iman[0], s.iman[1], s.iman[2], s.dequeue[0], s.dequeue[1], s.dequeue[2]));
}

extern "C" void radxa_q8b_usb_live(char *row, unsigned cap) {
    Sample s;
    if (!snapshot(s)) return;
    if (s.stage == -9) {
        snprintf(row, cap, " usb=0 uerr=9 udma=%u ucb=%u uoff=%x uval=%x",
                 unsigned(-s.dmaResult), s.bank, s.mismatch, s.actual);
        return;
    }
    snprintf(row, cap, " usb=%u uerr=%u udev=%u urx=%u ukbd=%u umouse=%u uopen=%u uke=%u upe=%u",
             s.stage > 0 ? unsigned(s.stage) : 0, s.stage < 0 ? unsigned(-s.stage) : s.fsr,
             s.tree.devices, s.tree.receivers, s.tree.keyboards, s.tree.pointers, s.tree.opened,
             s.tree.keyEvents, s.tree.pointerEvents);
}
