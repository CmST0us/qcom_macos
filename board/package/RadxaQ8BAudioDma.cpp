// SPDX-License-Identifier: BSD-2-Clause-Patent
// The q6apm-dais stream uses its own translating domain. Pin the period ring
// and the three 4K translation tables until shutdown has stopped the DSP.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <sys/errno.h>
#include "ArmSmmu4KMmio.h"
#include "RadxaQ8BVideoDomain.h"

namespace {
constexpr uint32_t kRing = 65536, kPage = 16384, kDeviceAddress = 0x10000000;
constexpr uint64_t kLimit = 1ULL << 36;

struct Wired {
    IOBufferMemoryDescriptor *memory;
    void *data;
    uint64_t address;

    bool allocate(unsigned bytes, IOOptionBits cache) {
        const IOOptionBits options = IOOptionBits(kIODirectionInOut) |
            IOOptionBits(kIOMemoryPhysicallyContiguous) | cache;
        memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, options, bytes, kLimit - kPage);
        if (!memory) return false;
        if (memory->prepare() != kIOReturnSuccess) {
            OSSafeReleaseNULL(memory);
            return false;
        }
        IOByteCount length = 0;
        data = memory->getBytesNoCopy();
        address = memory->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
        if (!data || length < bytes || !address || (address & (kPage - 1)) || address > kLimit - bytes)
            return false;
        bzero(data, bytes);
        return true;
    }

    void release() {
        if (memory) memory->complete();
        OSSafeReleaseNULL(memory);
        data = nullptr;
    }
};

Wired tables, periods;
IOMemoryMap *registers;
ArmSmmu4KMmio mmio;
ArmSmmu4KIo io;
ArmSmmu4KConfig config;
ArmSmmu4KResult result;
ArmSmmu4KContextConfig context;
RadxaQ8BVideoDomain domain;
unsigned bank;
bool enabled, retain;

int bind() {
    IODeviceMemory *range = IODeviceMemory::withRange(0x15000000, 0x100000);
    if (!range) return -ENOMEM;
    registers = range->map(kIOMapAnywhere | kIOMapInhibitCache);
    range->release();
    if (!registers) return -ENOMEM;
    mmio = {reinterpret_cast<volatile uint8_t *>(registers->getVirtualAddress()), 0x100000};
    if (ArmSmmu4KBindMmio(&mmio, &io)) return -EINVAL;
    int rc = domain.pick(mmio.mapping, RadxaQ8BVideoDomain::Streams::Audio);
    if (rc) return rc;
    bank = domain.bank;
    if (!tables.allocate(kPage, 0) || !periods.allocate(kRing, kIOMapWriteCombineCache)) return -ENOMEM;
    config = {32, 36, tables.address, kRing / 4096};
    const ArmSmmu4KRange region = {kDeviceAddress, periods.address, kRing,
                                   ArmSmmu4KRead | ArmSmmu4KWrite, 0, 3};
    if (ArmSmmu4KBuild(&config, &region, 1, static_cast<uint64_t *>(tables.data),
                       kPage / 4096, &result) != ArmSmmu4KSuccess ||
        result.table_pages != 3 || result.leaf_pages != kRing / 4096) return -EINVAL;
    // SC8280XP table walks do not snoop the CPU's cache.
    for (unsigned at = 0; at < kPage; at += 64)
        asm volatile("dc civac, %0" :: "r"(static_cast<uint8_t *>(tables.data) + at) : "memory");
    asm volatile("dsb sy" ::: "memory");
    context.lower = &config;
    context.lower_tables = &result;
    context.asid = domain.asid;
    context.continue_after_fault = 1;
    ArmSmmu4KProgramResult state = {};
    if (ArmSmmu4KProgramDisabledContext(&io, bank, &context, 1000, &state) != ArmSmmu4KSuccess) {
        retain = state.must_retain_tables != 0;
        return -EIO;
    }
    enabled = true;
    return domain.route(mmio.mapping);
}
} // namespace

extern "C" void radxa_q8b_audio_dma_release() {
    if (!domain.detached()) domain.unroute(mmio.mapping);
    if (!domain.detached() || retain) return;
    if (enabled) {
        ArmSmmu4KProgramResult state = {};
        if (ArmSmmu4KDisableOwnedContext(&io, bank, &context, 1000, &state) != ArmSmmu4KSuccess) return;
        enabled = false;
    }
    periods.release();
    tables.release();
    OSSafeReleaseNULL(registers);
}

extern "C" int radxa_q8b_audio_dma_prepare(void **buffer, uint32_t *iova) {
    if (registers) return -EBUSY;
    const int rc = bind();
    if (rc) {
        radxa_q8b_audio_dma_release();
        return rc;
    }
    *buffer = periods.data;
    *iova = kDeviceAddress;
    return 0;
}
