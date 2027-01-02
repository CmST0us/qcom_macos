// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only xHCI diagnostics for the on-board MT7925. See xHCI 1.1
// sections 5.5 and 6.4 and UniXNU/QcomDwc3's event ring observations.
#pragma once

#include <kern/clock.h>
#include <mach/mach_time.h>

extern "C" uint64_t phystokv(uint64_t);

struct RadxaQ8BUsbControl {
    bool enabled = false;

    void observe(bool present) {
        __atomic_store_n(&attached, present, __ATOMIC_RELEASE);
    }

    // Only the secondary interrupt work loop touches the ring cursors.
    // Never acknowledge an event or access a transfer's payload.
    void sample(const RadxaQ8BUsbHardware &hw) {
        if (!enabled || !__atomic_load_n(&attached, __ATOMIC_ACQUIRE) || reports >= 96) return;
        uint64_t ns;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        // WMT issues thousands of transfers first. Reserve the trace for
        // the end of the SCO preflight and the first two daemon starts.
        if (ns < 23000000000ULL || ns >= 95000000000ULL) return;
        if (!slot && ns >= nextLookup) {
            nextLookup = ns + 250000000;
            locate(hw);
        }
        if (!slot) return;
        if (ns >= nextCheck) {
            nextCheck = ns + 100000000;
            inspect(hw);
            if (!slot) return;
        }
        for (unsigned i = 0; i < 2 && i < hw.sources; ++i) {
            const unsigned intr = hw.interrupter(i);
            const uint64_t end = reg64(hw, intr + 0x18) & ~15ULL;
            if (!end || end == cursor[i]) continue;
            const bool first = !cursor[i];
            cursor[i] = end;
            if (first || (hw.read(intr + 8) & 0xffff) != 1) continue;
            Words segment;
            if (!read(reg64(hw, intr + 0x10) & ~63ULL, segment)) continue;
            const uint64_t start = segment.pointer();
            const unsigned count = segment.c & 0xffff;
            if (!start || (start & 63) || count < 16 || count > 4096 ||
                end < start || end - start >= 16u * count) continue;
            const uint64_t previous = end == start ? start + 16u * (count - 1) : end - 16;
            Words event;
            if (!read(previous, event) || (event.d >> 24) != slot) continue;
            const unsigned cc = event.c >> 24;
            if (event.type() == 32 && ((event.d >> 16) & 31) == 1) {
                const bool data = event.d & 4;
                describe("done", data ? 0 : event.pointer(), cc, i);
            } else if (event.type() == 33) {
                Words command;
                if (!read(event.pointer(), command) || (command.d >> 24) != slot) continue;
                if (cc != 1 || command.type() == 12 || command.type() == 15 || command.type() == 17) {
                    ++reports;
                    IOLog("[Q8B] BT USB command=%u ep=%u cc=%u\n", command.type(), (command.d >> 16) & 31, cc);
                }
            }
        }
    }

private:
    struct Words {
        uint32_t a, b, c, d;
        uint64_t pointer() const { return a | (uint64_t(b) << 32); }
        unsigned type() const { return (d >> 10) & 63; }
    };

    bool attached = false;
    unsigned slot = 0, reports = 0;
    uint64_t context = 0, cursor[2] = {}, current = 0, nextCheck = 0, nextLookup = 0;

    static uint64_t reg64(const RadxaQ8BUsbHardware &hw, unsigned offset) {
        const uint64_t low = hw.read(offset);
        return low | (uint64_t(hw.read(offset + 4)) << 32);
    }

    static bool read(uint64_t pa, Words &out) {
        // USB uses RadxaQ8BUsbDma's identity domain. Accept only naturally
        // aligned 16-byte structures within managed, mapped DRAM.
        if ((pa & 15) || pa < gPhysBase || pa >= gPhysBase + gPhysSize ||
            !pmap_valid_page(ppnum_t(pa >> 14))) return false;
        const uint64_t va = phystokv(pa);
        if (!va) return false;
        __asm__ volatile("dmb oshld" ::: "memory");
        auto *words = reinterpret_cast<const volatile uint32_t *>(va);
        out = {words[0], words[1], words[2], words[3]};
        return true;
    }

    static uint64_t device(const RadxaQ8BUsbHardware &hw, unsigned id) {
        const uint64_t base = reg64(hw, hw.command + 0x30) & ~63ULL;
        Words pair, info;
        if (!base || !read(base + (id & ~1u) * 8, pair)) return 0;
        const uint64_t address = (id & 1) ? (pair.c | uint64_t(pair.d) << 32) : pair.pointer();
        if (!address || (address & 63) || !read(address, info)) return 0;
        // High-speed, downstream port 2 of the hub on root port 3.
        if ((info.a & 0xffffff) != 0x300002 || ((info.b >> 16) & 255) != 3 ||
            (info.d >> 27) != 3) return 0;
        return address;
    }

    void locate(const RadxaQ8BUsbHardware &hw) {
        for (unsigned id = 1; id <= (hw.params & 255); ++id) {
            context = device(hw, id);
            if (!context) continue;
            slot = id;
            IOLog("[Q8B] BT USB slot=%u stride=%u\n", slot, (hw.read(0x10) & 4) ? 64u : 32u);
            return;
        }
    }

    void inspect(const RadxaQ8BUsbHardware &hw) {
        if (device(hw, slot) != context) {
            slot = 0;
            current = cursor[0] = cursor[1] = 0;
            return;
        }
        Words ep;
        if (!read(context + ((hw.read(0x10) & 4) ? 64 : 32), ep) ||
            ((ep.b >> 3) & 7) != 4) return;
        const uint64_t next = ep.c | (uint64_t(ep.d) << 32);
        if (next == current) return;
        current = next;
        describe("head", next & ~15ULL, ep.a & 7, next & 1);
    }

    void describe(const char *source, uint64_t pa, unsigned status, unsigned ring) {
        Words trb = {};
        unsigned type = 0, cycle = 0, request = 0, index = 0, setting = 0, length = 0;
        if (read(pa, trb)) {
            type = trb.type();
            cycle = trb.d & 1;
            // A control TD may finish on its SETUP, DATA, or STATUS TRB.
            // Limit lookback to this 4 KiB ring page, never follow a link.
            for (unsigned n = 0; n < 2 && (trb.type() == 3 || trb.type() == 4); ++n) {
                if (!(pa & 4095) || !read(pa - 16, trb) || (trb.d & 1) != cycle) return;
                pa -= 16;
            }
            if (trb.type() == 2 && (trb.d & 64) && (trb.c & 0x1ffff) == 8) {
                request = trb.a & 0xffff;
                length = trb.b >> 16;
                if (request == 0x01c0 || (request == 0x0020 && length > 32)) return;
                if (request == 0x0b01) {
                    index = trb.b & 0xffff;
                    setting = trb.a >> 16;
                }
            }
        }
        ++reports;
        IOLog("[Q8B] BT USB %s status=%u r=%u trb=%u c=%u req=%x len=%u if=%u alt=%u\n",
              source, status, ring, type, cycle, request, length, index, setting);
    }
};
