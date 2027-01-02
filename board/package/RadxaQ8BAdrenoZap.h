// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "NativeAdrenoMemory.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>

extern "C" boolean_t pmap_valid_page(ppnum_t);

// The signed, hash-pinned relocatable Q8B MDT has a single load segment.
// Mirror qcom_mdt_read_metadata and qcom_scm_pas_* through the SIP service.
// The manifest is retained until platform reset, including on a failed call.
struct RadxaQ8BAdrenoZap {
    NativeAdrenoMemory metadata;
    static constexpr uint64_t base = 0x8bf00000, extent = 4096;
    uint32_t stage;
    int32_t monitor, service;

    bool call(unsigned op, unsigned info, uint64_t a = 0, uint64_t b = 0) {
        const uint64_t fn = 0x42000200u | op;
        uint64_t command = fn, resume = 0;
        unsigned busy = 0;
        for (unsigned tries = 0; tries < 10000; ++tries) {
            register uint64_t x0 asm("x0") = command, x1 asm("x1") = info;
            register uint64_t x2 asm("x2") = 13, x3 asm("x3") = a, x4 asm("x4") = b;
            register uint64_t x5 asm("x5") = 0, x6 asm("x6") = resume, x7 asm("x7") = 0;
            asm volatile("dsb sy\n\tsmc #0\n\tisb"
                         : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),
                           "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                         :: "x8", "x9", "x10", "x11", "x12", "x13", "x14",
                            "x15", "x16", "x17", "memory", "cc");
            monitor = int32_t(x0);
            service = int32_t(x1);
            if (x0 == 1) {  // SCM_INTERRUPTED, resume with the returned context.
                command = 1;
                resume = x6;
                continue;
            }
            if (int64_t(x0) == -12 && busy++ < 20) {
                command = fn;
                resume = 0;
                IOSleep(30);
                continue;
            }
            return !x0 && !x1;
        }
        return false;
    }

    bool load(const uint8_t *image, uint64_t bytes) {
        if (stage || !image || bytes != 14392 || PAGE_SIZE != 16384) return false;
        stage = 1;
        if (pmap_valid_page(ppnum_t(base / PAGE_SIZE))) return false;
        if (metadata.allocate(PAGE_SIZE, 36, true, PAGE_SIZE) ||
            metadata.spanCount() != 1 || !metadata.mapping()) return false;
        const uint64_t pa = metadata.spans()[0].physical;
        if (!pa || pa % PAGE_SIZE || (pa < base + 0x2000 && pa + PAGE_SIZE > base)) return false;
        auto *data = static_cast<uint8_t *>(metadata.mapping());
        bzero(data, PAGE_SIZE);
        memcpy(data, image, 0x94);
        memcpy(data + 0x94, image + 0x1000, 0x19a0);
        if (metadata.publishForDevice(0, PAGE_SIZE, true)) return false;
        stage = 2;
        if (!call(1, 2 | (2u << 6), pa)) return false;  // PAS_INIT_IMAGE(VAL, RW)
        stage = 3;
        if (!call(2, 3, base, extent)) return false;     // PAS_MEM_SETUP
        stage = 4;
        IODeviceMemory *range = IODeviceMemory::withRange(base, extent);
        if (!range) return false;
        IOMemoryMap *mapping = range->map(kIOMapAnywhere | kIOMapWriteCombineCache);
        range->release();
        if (!mapping) return false;
        auto *segment = reinterpret_cast<volatile uint8_t *>(mapping->getVirtualAddress());
        if (segment && mapping->getLength() == extent) {
            for (unsigned i = 0; i < 0x838; ++i) segment[i] = image[0x3000 + i];
            asm volatile("dsb sy" ::: "memory");
        } else {
            mapping->release();
            return false;
        }
        mapping->release();
        stage = 5;
        if (!call(5, 1)) return false;                   // PAS_AUTH_AND_RESET
        stage = 6;
        return true;
    }
};
