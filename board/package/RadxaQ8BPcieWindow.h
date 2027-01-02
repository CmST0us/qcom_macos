// SPDX-License-Identifier: BSD-2-Clause-Patent
// Device MMIO shared by the Q8B PCIe3a and PCIe4 root complexes.
#pragma once
#include <stdint.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>

struct RadxaQ8BPcieWindow {
    IOMemoryMap *mapping;
    uintptr_t va;

    bool open(uint64_t pa, unsigned length) {
        static_assert(sizeof(IOPhysicalAddress) == 8);
        if (va) return true;
        // QMP starts halfway through a 16 KiB page. DBI and the unrolled
        // iATU share another page and are accessed through a single map.
        const unsigned delta = pa & 0x3fff;
        const unsigned size = (delta + length + 0x3fff) & ~0x3fffu;
        IODeviceMemory *range = IODeviceMemory::withRange(pa - delta, size);
        if (!range) return false;
        IOMemoryMap *map = range->map(kIOMapAnywhere | kIOMapInhibitCache);
        range->release();
        if (!map) return false;
        if (map->getLength() != size || !map->getVirtualAddress()) {
            map->release();
            return false;
        }
        mapping = map;
        va = map->getVirtualAddress() + delta;
        return true;
    }

    uint32_t read(unsigned offset) const {
        uint32_t value = *reinterpret_cast<volatile uint32_t *>(va + offset);
        asm volatile("dsb sy" ::: "memory");
        return value;
    }

    void write(unsigned offset, uint32_t value) {
        *reinterpret_cast<volatile uint32_t *>(va + offset) = value;
        asm volatile("dsb sy" ::: "memory");
    }

    void write16(unsigned offset, uint16_t value) {
        *reinterpret_cast<volatile uint16_t *>(va + offset) = value;
        asm volatile("dsb sy" ::: "memory");
    }
};
