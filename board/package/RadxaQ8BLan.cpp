// SPDX-License-Identifier: BSD-2-Clause-Patent
// The Q8B wired ports share a TC9563 switch, clock block and DMA translation.
// One sleeping thread owns all MMIO. Only the IONetworkingFamily handoff
// queues and the shutdown request cross threads.
#include "RadxaQ8BLan.h"
#include "QcomMacosEthernet.h"
#include "RadxaQ8BLanInterface.h"
#include "RadxaQ8BLanLink.h"
#include "RadxaQ8BLanMac.h"
#include "RadxaQ8BLanPcie.h"
#include "RadxaQ8BLanPhy.h"
#include "RadxaQ8BLanPoll.h"
#include "QcomMacosNetworkLog.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

namespace {
enum Phase : unsigned { Off, Running, Stopping, Finished, Disabled };
unsigned phase;
unsigned ready, idle;
bool masterOff;
RadxaQ8BLanBridge bridge;
// Publish only decimated observations. UART never touches PCIe or a ring.
struct Sample {
    unsigned speed, carrier;
    uint64_t tx, rx;
};
Sample latest[2];
unsigned activePorts;
const char *failure;

bool running() {
    return __atomic_load_n(&phase, __ATOMIC_ACQUIRE) == Running;
}

struct Port {
    RadxaQ8BLanMac mac;
    RadxaQ8BLanPhy phy;
    IOBufferMemoryDescriptor *memory;
    uint8_t address[6];
    RadxaQ8BLanPoll::Queue queue;
    unsigned index;
    bool published, failed;

    void release() {
        if (!memory) return;
        memory->complete();
        OSSafeReleaseNULL(memory);
    }

    bool allocate() {
        // No IOMMU on PCIe3a. TC9563 translates a 36-bit host aperture.
        // Use normal coherent memory and validate every 16 KiB page in
        // mac.start() before permitting either function to issue DMA.
        constexpr IOOptionBits options = static_cast<IOOptionBits>(kIODirectionInOut) |
                                         static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
        memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, options, RadxaQ8BLanMac::kDmaBytes, (1ULL << 36) - 0x4000);
        if (memory && memory->prepare() == kIOReturnSuccess) return true;
        OSSafeReleaseNULL(memory);
        return false;
    }

    bool start(unsigned port) {
        index = port;
        if (!qcom_macos_board_address(address) || !allocate()) {
            IOLog("[q8b-lan] port-init=%u allocation failed\n", port);
            return false;
        }
        // Same board identity as the primary interface, with distinct
        // locally administered unicast addresses for the two copper ports.
        address[5] ^= static_cast<uint8_t>(port + 1);
        if (!radxa_q8b_lan_link_up() || !phy.start(bridge.sfr[0], bridge.sfr[port], port)) {
            release();
            return false;
        }
        IOByteCount length = 0;
        const auto pa = memory->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
        const auto va = reinterpret_cast<uintptr_t>(memory->getBytesNoCopy());
        const uintptr_t base = bridge.sfr[port] + (port ? 0x48000 : 0x40000);
        if (length >= RadxaQ8BLanMac::kDmaBytes && radxa_q8b_lan_link_up() && mac.start(base, va, pa, address))
            return true;
        IOLog("[q8b-lan] port-init=%u error=%u offset=%x contiguous=%u\n",
              port, unsigned(mac.error()), mac.errorOffset(), unsigned(length >= RadxaQ8BLanMac::kDmaBytes));
        if (radxa_q8b_lan_link_up()) phy.stop();
        release();
        return false;
    }

    bool update() {
        if (!published) {
            published = radxa_q8b_lan_publish(index, address);
            if (!published) return true;
            qcom_macos_network_log("[q8b-lan] mac=%u ready=1\n", index);
        }
        const int speed = phy.link();
        __atomic_store_n(&latest[index].carrier, speed < 0 ? 0u : unsigned(speed), __ATOMIC_RELEASE);
        if (speed < 0) return false;
        // Carrier can precede the BSD enable by tens of seconds. Leave
        // both DMA engines idle until the stack can actually accept frames.
        unsigned active = 0;
        if (!radxa_q8b_lan_link(index, unsigned(speed), &active)) queue.queued = 0;
        if (mac.speed() != active) {
            queue.queued = 0;
            if (!mac.setLink(active)) return false;
        }
        return true;
    }

    void report() const {
        if (!published) return;
        const auto &s = mac.stats();
        const unsigned speed = failed ? 0 : mac.speed();
        auto &sample = latest[index];
        __atomic_store_n(&sample.tx, s.txCompleted, __ATOMIC_RELAXED);
        __atomic_store_n(&sample.rx, s.rxPackets, __ATOMIC_RELAXED);
        __atomic_store_n(&sample.speed, speed, __ATOMIC_RELEASE);
        qcom_macos_network_log("[q8b-lan] mac=%u speed=%u tx=%llu rx=%llu drop=%llu\n",
                        index, speed, s.txCompleted, s.rxPackets, s.rxDropped + queue.drops);
        // Legacy "stall" reports observed RX buffer-unavailable latches
        // (RBU). Only descriptor rejects and failed handoffs enter drop.
        if (failed || s.txErrors || s.rxErrors || s.rxUnavailable)
            IOLog("[q8b-lan] status=%u error=%u offset=%x dma=%x sent=%llu err=%llu/%llu stall=%llu pending=%u busy=%llu\n",
                  index, unsigned(mac.error()), mac.errorOffset(), s.dmaStatus, s.txPackets,
                  s.txErrors, s.rxErrors, s.rxUnavailable, s.txStalled, s.txBusy);
    }
};
// No global C++ initializer may run before the kernel's IOKit bootstrap.
Port ports[2] __attribute__((require_constant_initialization)) = {};

void pollPorts() {
    uint64_t nextLink = 0, nextReport = 0;
    RadxaQ8BLanPoll poll;
    while (running() && radxa_q8b_lan_link_up()) {
        const auto now = mach_absolute_time();
        const bool check = now >= nextLink;
        const bool report = now >= nextReport;
        if (check) clock_interval_to_deadline(500, NSEC_PER_MSEC, &nextLink);
        if (report) clock_interval_to_deadline(5, NSEC_PER_SEC, &nextReport);
        const auto load = poll.round(running, [=](unsigned i) {
            auto &port = ports[i];
            if (!(ready & (1u << i)) || port.failed) return RadxaQ8BLanPoll::Idle;
            if (!radxa_q8b_lan_link_up()) return RadxaQ8BLanPoll::Stop;
            const unsigned previous = port.mac.speed();
            if (check && !port.update()) port.failed = true;
            auto work = RadxaQ8BLanPoll::Idle;
            if (!port.failed && port.published && port.mac.speed())
                work = RadxaQ8BLanPoll::service(i, port.mac, port.queue, running);
            if (port.mac.failed()) port.failed = true;
            if (port.failed) {
                radxa_q8b_lan_link(i, 0);
                // Stop an unattended ring immediately. Keep its allocation
                // until both functions have drained and bus mastering is off.
                if (radxa_q8b_lan_link_up() && !port.mac.stop())
                    IOLog("[q8b-lan] fault-stop=%u error=%u offset=%x dma=%x\n",
                          i, unsigned(port.mac.error()), port.mac.errorOffset(), port.mac.stats().dmaStatus);
            }
            if (report || port.failed || previous != port.mac.speed()) port.report();
            return work;
        });
        if (load == RadxaQ8BLanPoll::Stop) return;
        if (load == RadxaQ8BLanPoll::Idle) IOSleep(RadxaQ8BLanPoll::kIdleDelayMs);
        else if (load == RadxaQ8BLanPoll::Active) IODelay(RadxaQ8BLanPoll::kActiveDelayUs);
    }
}

void shutdownPorts() {
    for (unsigned i = 0; i < 2; ++i) {
        if (!(ready & (1u << i))) continue;
        auto &port = ports[i];
        if (port.published) radxa_q8b_lan_link(i, 0);
        if (radxa_q8b_lan_link_up() && (port.mac.stop() || (radxa_q8b_lan_link_up() && port.mac.stop())))
            idle |= 1u << i;
        else
            IOLog("[q8b-lan] stop-failed=%u error=%u offset=%x dma=%x\n",
                  i, unsigned(port.mac.error()), port.mac.errorOffset(), port.mac.stats().dmaStatus);
    }
    masterOff = bridge.master(0);
    // Do not recycle a single page on an ambiguous stop or lost link.
    if (!masterOff || idle != ready) return;
    for (unsigned i = 0; i < 2; ++i) {
        if (!(ready & (1u << i))) continue;
        if (radxa_q8b_lan_link_up()) ports[i].phy.stop();
        ports[i].release();
    }
}

void worker(void *, wait_result_t) {
    if (running() && bridge.prepare()) {
        // PF0 supplies shared registers. Start the connected PHY on PF1
        // first so it can negotiate while PF0 is being configured.
        if (running() && ports[1].start(1)) ready |= 2;
        if (running() && ports[0].start(0)) ready |= 1;
        if (ready && running() && bridge.master(ready)) {
            __atomic_store_n(&activePorts, ready, __ATOMIC_RELEASE);
            IOLog("[q8b-lan] active=%u\n", ready);
            pollPorts();
            if (running()) failure = "link-lost";
        } else {
            failure = ready ? "master" : "ports";
        }
        shutdownPorts();
    } else {
        failure = radxa_q8b_lan_link_failure();
        if (!failure) failure = bridge.failure();
        if (!failure) failure = "bridge";
    }
    __atomic_store_n(&phase, Finished, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}
} // namespace

void radxa_q8b_lan_start() {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("q8b-lan", &mode, sizeof mode) || mode != 1) return;
    unsigned expected = Off;
    if (!__atomic_compare_exchange_n(&phase, &expected, Running, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    thread_t task = nullptr;
    if (kernel_thread_start(worker, nullptr, &task) == KERN_SUCCESS) thread_deallocate(task);
    else __atomic_store_n(&phase, Finished, __ATOMIC_RELEASE);
}

void radxa_q8b_lan_shutdown() {
    unsigned expected = Off;
    if (__atomic_compare_exchange_n(&phase, &expected, Disabled, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    expected = Running;
    __atomic_compare_exchange_n(&phase, &expected, Stopping, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < 1000; ++i) {
        if (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) != Stopping) return;
        IOSleep(10);
    }
    IOLog("[q8b-lan] stop timeout\n");
}

extern "C" unsigned radxa_q8b_lan_status(char *out, unsigned capacity) {
    const unsigned current = __atomic_load_n(&phase, __ATOMIC_ACQUIRE);
    if (current != Running && current != Finished) return 0;
    const unsigned mask = __atomic_load_n(&activePorts, __ATOMIC_ACQUIRE);
    const char *state = current == Finished ? (failure ? failure : "done") : mask ? "poll" : "init";
    Sample sample[2];
    for (unsigned i = 0; i < 2; ++i) {
        sample[i].carrier = __atomic_load_n(&latest[i].carrier, __ATOMIC_ACQUIRE);
        sample[i].speed = __atomic_load_n(&latest[i].speed, __ATOMIC_ACQUIRE);
        sample[i].tx = __atomic_load_n(&latest[i].tx, __ATOMIC_RELAXED);
        sample[i].rx = __atomic_load_n(&latest[i].rx, __ATOMIC_RELAXED);
    }
    const int length = snprintf(out, capacity,
        "[q8b-lan] live=%s mask=%u p0=%u/%llu/%llu p1=%u/%llu/%llu phy=%u/%u", state, mask,
        sample[0].speed, sample[0].tx, sample[0].rx, sample[1].speed, sample[1].tx, sample[1].rx,
        sample[0].carrier, sample[1].carrier);
    return length > 0 && unsigned(length) < capacity ? unsigned(length) : 0;
}

extern "C" unsigned radxa_q8b_lan_stop_status(char *out, unsigned capacity) {
    if (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) != Finished) return 0;
    const int length = snprintf(out, capacity, "[q8b-lan] stop=%u ready=%u idle=%u master=%s",
                                unsigned(!failure && ready && ready == idle && masterOff),
                                ready, idle, masterOff ? "0" : "unknown");
    return length > 0 && unsigned(length) < capacity ? unsigned(length) : 0;
}
