// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. See ../UNIXNU-LICENSE.
// Host glue adapted from UniXNU/QcomDwc3 (61dec8a7) and UniXNU-sheng's
// UsbProbe. The Q8B MP controller has a permanent role and a single SPI.
#include "OriginalUsbXhciABI.h"
#include "Q8BUsbHardware.h"
#include "Q8BUsbDma.h"
#include "Q8BUsbTree.h"
#include "Q8BUsbControl.h"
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
void q8b_usb_static_init() __asm__("__GLOBAL__sub_I_Q8BUsb.cpp");
IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
IOReturn armcpu_spi_mask(uint32_t, bool);
}

namespace {
Q8BUsbHardware hw;
Q8BUsbDma dma;
Q8BUsbControl control;
unsigned requested, stopping, irqCount, transfers, lineAttached, registered, storms;
unsigned polls, slowestPollUs;
unsigned retire, workerDone;
uint64_t stormWindow;
bool shuttingDown() { return __atomic_load_n(&stopping, __ATOMIC_ACQUIRE); }

// Only the worker touches IOKit or MMIO for diagnostics. BootLog and the
// serial heartbeat copy a consistent, bounded sample without delaying it.
struct Sample {
    Q8BUsbTree tree;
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
    if (__atomic_exchange_n(&stopping, 1u, __ATOMIC_ACQ_REL)) return;
    if (lineAttached) armcpu_spi_mask(hw.irq, true);
    q8b_usb_point(18);
    const bool halted = hw.halt();
    // The MP controller is never reused in this boot. Keep its dedicated
    // context and wired tables until PSCI reset. Accessing SMRs late can
    // hang SC8280XP (also observed by NativeUfs during handoff).
    q8b_usb_point(halted ? 19 : 21);
    IOLog("[Q8B] USB MP halted=%u\n", halted);
}
}

class Q8BUsbNub : public IOService {
    OSDeclareDefaultStructors(Q8BUsbNub)
    // One physical SPI and three logical interrupters. Let Apple install
    // its real event sources for all rings, as on the gts8wifi host port.
    static constexpr int count = 3;
    struct Source {
        IOInterruptAction action;
        OSObject *owner;
        void *context;
        unsigned enabled;
    } sources[count] = {};
    IOSimpleLock *gate = nullptr;
    unsigned burst = 0;
    uint64_t window = 0, masked = 0;

    bool dispatch(int index) {
        Source &src = sources[index];
        if (!__atomic_load_n(&src.enabled, __ATOMIC_ACQUIRE) || !src.action || shuttingDown()) return false;
        src.action(src.owner, src.context, this, index);
        return true;
    }

    static void interrupt(void *context) {
        auto *nub = static_cast<Q8BUsbNub *>(context);
        auto flags = IOSimpleLockLockDisableInterrupt(nub->gate);
        __atomic_fetch_add(&irqCount, 1u, __ATOMIC_RELAXED);
        const uint64_t now = mach_absolute_time();
        if (now - nub->window >= stormWindow) {
            nub->burst = 0;
            nub->window = now;
        }
        if (++nub->burst > 4000) {
            __atomic_store_n(&nub->masked, now, __ATOMIC_RELEASE);
            __atomic_fetch_add(&storms, 1u, __ATOMIC_RELAXED);
            armcpu_spi_mask(hw.irq, true);
        } else if (!nub->dispatch(0)) {
            armcpu_spi_mask(hw.irq, true);
        }
        IOSimpleLockUnlockEnableInterrupt(nub->gate, flags);
    }

public:
    void servicePending() {
        auto flags = IOSimpleLockLockDisableInterrupt(gate);
        const uint64_t since = __atomic_load_n(&masked, __ATOMIC_ACQUIRE);
        if (since && mach_absolute_time() - since >= stormWindow / 10) {
            if (hw.read(hw.runtime + 0x20) & 1) dispatch(0);
            __atomic_store_n(&masked, 0, __ATOMIC_RELEASE);
            if (__atomic_load_n(&sources[0].enabled, __ATOMIC_ACQUIRE) && !shuttingDown())
                armcpu_spi_mask(hw.irq, false);
        }
        for (int i = 1; i < count; ++i) {
            const unsigned iman = hw.runtime + 0x20u * (unsigned(i) + 1);
            if ((hw.read(iman) & 1) && dispatch(i))
                __atomic_fetch_add(&transfers, 1u, __ATOMIC_RELAXED);
        }
        IOSimpleLockUnlockEnableInterrupt(gate, flags);
    }

    bool configure() {
        gate = IOSimpleLockAlloc();
        IODeviceMemory *memory = IODeviceMemory::withRange(hw.core, hw.hostSize);
        const OSObject *resources[] = {memory};
        OSArray *ranges = memory ? OSArray::withObjects(resources, 1) : nullptr;
        OSSafeReleaseNULL(memory);
        if (!ranges) return false;
        setDeviceMemory(ranges);
        ranges->release();
        setName("q8b-usb-mp");
        uint32_t bus = 0;
        return gate && setProperty("bus-number", &bus, sizeof bus) &&
               setProperty("kUSBWakeExtraCurrentLimit", 1000ULL, 32);
    }

    void free() override {
        if (gate) IOSimpleLockFree(gate);
        IOService::free();
    }

    IOReturn getInterruptType(int source, int *type) override {
        if (source < 0 || source >= count || !type) return kIOReturnNoInterrupt;
        *type = kIOInterruptTypeLevel;
        return kIOReturnSuccess;
    }

    IOReturn registerInterrupt(int source, OSObject *owner, IOInterruptAction handler, void *context) override {
        if (source < 0 || source >= count || !handler || shuttingDown()) return kIOReturnNoInterrupt;
        // ArmCpu retains its route until platform reset, including on a
        // failed start. Register the route only for the wired interrupter.
        if (!source && !lineAttached) {
            IOReturn rc = armcpu_spi_attach(hw.irq, false, interrupt, this, nullptr, nullptr);
            if (rc != kIOReturnSuccess) return rc;
            retain();
            lineAttached = 1;
            armcpu_spi_mask(hw.irq, true);
        }
        auto flags = IOSimpleLockLockDisableInterrupt(gate);
        Source &src = sources[source];
        IOReturn rc = kIOReturnNoResources;
        if (!src.action) {
            src = {handler, owner, context, 0};
            __atomic_fetch_or(&registered, 1u << source, __ATOMIC_RELAXED);
            rc = kIOReturnSuccess;
        }
        IOSimpleLockUnlockEnableInterrupt(gate, flags);
        return rc;
    }

    IOReturn unregisterInterrupt(int source) override {
        if (source < 0 || source >= count) return kIOReturnNoInterrupt;
        disableInterrupt(source);
        auto flags = IOSimpleLockLockDisableInterrupt(gate);
        sources[source] = {};
        __atomic_fetch_and(&registered, ~(1u << source), __ATOMIC_RELAXED);
        IOSimpleLockUnlockEnableInterrupt(gate, flags);
        return kIOReturnSuccess;
    }

    IOReturn enableInterrupt(int source) override {
        if (source < 0 || source >= count || shuttingDown()) return kIOReturnNoInterrupt;
        __atomic_store_n(&sources[source].enabled, 1u, __ATOMIC_RELEASE);
        if (source || __atomic_load_n(&masked, __ATOMIC_ACQUIRE)) return kIOReturnSuccess;
        return armcpu_spi_mask(hw.irq, false);
    }

    IOReturn disableInterrupt(int source) override {
        if (source < 0 || source >= count) return kIOReturnNoInterrupt;
        __atomic_store_n(&sources[source].enabled, 0u, __ATOMIC_RELEASE);
        return source ? kIOReturnSuccess : armcpu_spi_mask(hw.irq, true);
    }

    void systemWillShutdown(IOOptionBits specifier) override {
        // The child xHCI driver has already received its shutdown message.
        quiesce();
        IOService::systemWillShutdown(specifier);
    }
};
OSDefineMetaClassAndStructors(Q8BUsbNub, IOService)

class Q8BUsbXhci : public AppleUSBXHCI {
    OSDeclareDefaultStructors(Q8BUsbXhci)
    IOTimerEventSource *timer = nullptr;
    IOWorkLoop *irqLoop = nullptr;
    Q8BUsbNub *nub = nullptr;
    uint64_t lastPoll = 0;

    static void poll(OSObject *owner, IOTimerEventSource *source) {
        auto *host = static_cast<Q8BUsbXhci *>(owner);
        if (shuttingDown() || host->isInactive() || !source->isEnabled()) return;
        const uint64_t now = mach_absolute_time();
        if (host->lastPoll) {
            uint64_t elapsed;
            absolutetime_to_nanoseconds(now - host->lastPoll, &elapsed);
            const unsigned gap = unsigned(elapsed / 1000);
            if (gap > __atomic_load_n(&slowestPollUs, __ATOMIC_RELAXED))
                __atomic_store_n(&slowestPollUs, gap, __ATOMIC_RELAXED);
        }
        host->lastPoll = now;
        __atomic_add_fetch(&polls, 1u, __ATOMIC_RELAXED);
        if (host->getPowerState() == 3 && (hw.read(hw.command) & hw.run)) {
            control.sample(hw);
            host->nub->servicePending();
        }
        if (!shuttingDown() && source->isEnabled()) source->setTimeoutMS(1);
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
        nub = OSDynamicCast(Q8BUsbNub, provider);
        if (!nub || !AppleUSBXHCI::start(provider)) return false;
        q8b_usb_point(13);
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
        return *hw.address(base, offset);
    }
    uint64_t XHCI_READ64(void *base, uint32_t offset) override {
        auto *reg = hw.address(base, offset);
        uint64_t low = reg[0];
        return low | (uint64_t(reg[1]) << 32);
    }
    void XHCI_WRITE32(void *base, uint32_t offset, uint32_t value) override {
        *hw.address(base, offset) = value;
        hw.barrier();
    }
    void XHCI_WRITE64(void *base, uint32_t offset, uint64_t value) override {
        // DWC3 latches a pair when the low word is written.
        auto *reg = hw.address(base, offset);
        reg[1] = uint32_t(value >> 32);
        hw.barrier();
        reg[0] = uint32_t(value);
        hw.barrier();
    }
};
OSDefineMetaClassAndStructors(Q8BUsbXhci, AppleUSBXHCI)

namespace {
Q8BUsbXhci *startController() {
    static IOPMPowerState states[2] = {
        {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {1, kIOPMDeviceUsable, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    IOService *platform = IOService::getPlatform();
    auto *nub = OSTypeAlloc(Q8BUsbNub);
    if (!platform || !nub || !nub->init() || !nub->configure() || !nub->attach(platform)) {
        OSSafeReleaseNULL(nub);
        return nullptr;
    }
    q8b_usb_point(9);
    nub->PMinit();
    platform->joinPMtree(nub);
    if (nub->registerPowerDriver(nub, states, 2) == kIOReturnSuccess) {
        nub->makeUsable();
        nub->changePowerStateTo(1);
        nub->changePowerStateToPriv(1);
        nub->registerService();
        q8b_usb_point(10);
        auto *host = OSTypeAlloc(Q8BUsbXhci);
        q8b_usb_point(11);
        if (host && host->init() && host->attach(nub)) {
            q8b_usb_point(12);
            if (host->start(nub)) {
                q8b_usb_point(14);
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
    nub->terminate(kIOServiceSynchronous);
    nub->PMstop();
    nub->release();
    return nullptr;
}

int observe(Sample &sample) {
    q8b_usb_point(1);
    int result = hw.acquire();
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
    q8b_usb_point(2);
    sample.kext = unsigned(OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI"));
    const OSSymbol *name = OSSymbol::withCString("AppleUSBXHCI");
    bool available = name && OSMetaClass::getMetaClassWithName(name);
    OSSafeReleaseNULL(name);
    if (!available) return -6;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return -7;
    q8b_usb_static_init();
    if (OSMetaClass::postModLoad(handle)) return -8;
    sample.stage = 3;
    publish(sample);
    q8b_usb_point(3);
    sample.dmaResult = dma.prepare();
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
    nanoseconds_to_absolutetime(100000000, &stormWindow);
    q8b_usb_point(8);
    Q8BUsbXhci *host = startController();
    if (!host) {
        sample.fsr = dma.faults();
        quiesce();
        return -10;
    }
    q8b_usb_point(15);
    sample.stage = 10;
    while (!shuttingDown() && !host->isInactive() && !__atomic_load_n(&retire, __ATOMIC_ACQUIRE)) {
        sample.tree = q8bUsbScan(host);
        if (shuttingDown()) break;
        control.observe(sample.tree.bluetooth == 1);
        sample.power = host->getPowerState();
        sample.cmd = hw.read(hw.command);
        sample.sts = hw.read(hw.status);
        for (unsigned i = 0; i < 6; ++i) sample.port[i] = hw.read(0x420 + 16 * i);
        sample.irq = __atomic_load_n(&irqCount, __ATOMIC_RELAXED);
        sample.sources = __atomic_load_n(&registered, __ATOMIC_RELAXED);
        sample.stormCount = __atomic_load_n(&storms, __ATOMIC_RELAXED);
        sample.progress = __atomic_load_n(&transfers, __ATOMIC_RELAXED);
        const unsigned currentPolls = __atomic_load_n(&polls, __ATOMIC_RELAXED);
        if (currentPolls != sample.polls) {
            // Allow two 2-second scans plus scheduling slack. Both the
            // independent xHCI timer and this observer must keep running.
            clock_interval_to_deadline(5, NSEC_PER_SEC, &sample.pollDeadline);
            sample.polls = currentPolls;
        }
        sample.maxGap = __atomic_load_n(&slowestPollUs, __ATOMIC_RELAXED);
        sample.frame = hw.read(hw.runtime) & 0x3fff;
        for (unsigned i = 0; i < 3; ++i) {
            const unsigned base = hw.runtime + 0x20 * (i + 1);
            sample.iman[i] = hw.read(base) & 3;
            // Report only the event slot within a page, never a DMA address.
            sample.dequeue[i] = (hw.read(base + 0x18) >> 4) & 0xff;
        }
        sample.fsr = dma.faults();
        publish(sample);
        for (unsigned i = 0; i < 20 && !__atomic_load_n(&retire, __ATOMIC_ACQUIRE); ++i)
            IOSleep(100);
    }
    // The timed trial is about to end. Remove the bus while DriverKit's
    // clients can still reply, before launchd tears down the HID session.
    if (!shuttingDown() && !host->isInactive()) {
        IOService *provider = host->getProvider();
        if (provider) {
            provider->retain();
            q8b_usb_point(16);
            if (provider->terminate(kIOServiceSynchronous)) {
                provider->PMstop();
                q8b_usb_point(17);
                quiesce();
            }
            provider->release();
        }
    }
    host->release();
    q8b_usb_point(20);
    sample.tree = {};
    return 11;
}

void worker(void *, wait_result_t) {
    Sample sample = {};
    sample.stage = 1;
    publish(sample);
    // bluetoothd enumerates the physical USB transport early during boot.
    // Finish hub enumeration before that pass on the MT7925 system profile.
    unsigned radio = 0, transport = ~0u, wmt = 0;
    const bool bluetooth = PE_parse_boot_argn("q8b-radio", &radio, sizeof radio) && radio == 1 &&
        ((PE_parse_boot_argn("bt-transport-override", &transport, sizeof transport) && transport <= 1) ||
         (PE_parse_boot_argn("q8b-wmt", &wmt, sizeof wmt) && wmt == 1));
    control.enabled = bluetooth && transport == 0 &&
        PE_parse_boot_argn("q8b-wmt", &wmt, sizeof wmt) && wmt == 1;
    IOSleep(bluetooth ? 1000 : 9000);
    sample.stage = observe(sample);
    publish(sample);
    __atomic_store_n(&workerDone, 1u, __ATOMIC_RELEASE);
    IOLog("[Q8B] USB MP exit=%d dma=%d load=%x\n", sample.stage, sample.dmaResult, sample.kext);
    thread_terminate(current_thread());
}
}

extern "C" void q8b_usb_shutdown() {
    if (!__atomic_load_n(&requested, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&retire, 1u, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 500; ++i) {
        if (__atomic_load_n(&workerDone, __ATOMIC_ACQUIRE)) return;
        IOSleep(10);
    }
    IOLog("[Q8B] USB MP removal pending at reboot\n");
}

extern "C" void q8b_usb_init() {
    unsigned enabled = 0, ram = 0, persistent = 0, native = 0, initialize = 0;
    if (!PE_parse_boot_argn("q8b-usb", &enabled, sizeof enabled) || enabled != 1 ||
        !PE_parse_boot_argn("data-persist", &persistent, sizeof persistent)) return;
    bool trial = PE_parse_boot_argn("q8b-ram", &ram, sizeof ram);
    if (trial) {
        if (ram != 1 || persistent) return;
    } else if (persistent != 2 ||
               !((PE_parse_boot_argn("q8b-apfs", &native, sizeof native) && native == 1) ||
                 (PE_parse_boot_argn("data-init-empty", &initialize, sizeof initialize) && initialize == 1))) {
        return;
    }
    if (__atomic_exchange_n(&requested, 1u, __ATOMIC_ACQ_REL)) return;
    IOSimpleLock *lock = IOSimpleLockAlloc();
    if (!lock) {
        __atomic_store_n(&workerDone, 1u, __ATOMIC_RELEASE);
        return;
    }
    __atomic_store_n(&sampleLock, lock, __ATOMIC_RELEASE);
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        Sample sample = {};
        sample.stage = -11;
        publish(sample);
        __atomic_store_n(&workerDone, 1u, __ATOMIC_RELEASE);
    }
}

extern "C" unsigned q8b_usb_ready(void) {
    Sample s;
    if (!snapshot(s) || s.stage != 10 || s.dmaResult || s.fsr || s.stormCount ||
        shuttingDown() || __atomic_load_n(&retire, __ATOMIC_ACQUIRE)) return 0;

    // An empty bus needs all three interrupt sources but may have no HID
    // clients, transfers or port-change interrupts. Use host state only.
    constexpr unsigned running = Q8BUsbHardware::run | Q8BUsbHardware::interrupt;
    constexpr unsigned hostErrors = (1u << 2) | (1u << 12); // USBSTS.HSE and HCE
    return s.power == 3 && s.sources == 7 && (s.cmd & (running | Q8BUsbHardware::reset)) == running &&
           !(s.sts & (Q8BUsbHardware::halted | Q8BUsbHardware::notReady | hostErrors)) &&
           mach_absolute_time() < s.pollDeadline;
}

extern "C" unsigned q8b_usb_status(char *row, unsigned cap) {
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

extern "C" void q8b_usb_live(char *row, unsigned cap) {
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
