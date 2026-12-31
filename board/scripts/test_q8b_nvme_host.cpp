// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run via test_q8b_nvme_host.py. stdin/stdout are a QEMU qtest connection.
#include "../package/Q8BNvmeHost.h"
#include "../package/Q8BNvmeHostController.h"
#include <algorithm>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace q8b_nvme;
constexpr uint64_t dmaPa = 0x41000000;
constexpr uintptr_t bar0 = 0x10000000;
alignas(kCpuPage) uint8_t ram[kDmaBytes];
uint32_t sector, mdts, writes, flushes, operations, binds;
uint64_t sizeBytes, clockUs;
bool prepared;
thread_local bool panicMode;
std::string fault;
uint32_t completionStatus;
unsigned slowCompletions;
bool fatalCompletion;

std::string qtest(const std::string &command) {
    ++operations;
    std::cout << command << std::endl;
    std::string line;
    if (!std::getline(std::cin, line) || line.compare(0, 2, "OK")) {
        std::cerr << "qtest " << command.substr(0, 40) << " failed: " << line << '\n';
        std::abort();
    }
    return line.size() > 3 ? line.substr(3) : "";
}

uint32_t readReg(uintptr_t address) {
    return uint32_t(std::stoul(qtest("readl " + std::to_string(address)), nullptr, 0));
}

uintptr_t q8b_nvme_pcie_start(uint64_t pa, uint32_t bytes) {
    assert(prepared && ++binds == 1 && pa == dmaPa && bytes == sizeof(ram));
    // virt,highmem=off: low ECAM, 00:01.0. Map the BAR in the virtual PCI window.
    assert(readReg(0x3f008008) >> 8 == 0x010802);
    qtest("writel 0x3f008010 0x10000000");
    qtest("writel 0x3f008014 0");
    qtest("writew 0x3f008004 0x406");
    if (mdts == 7) {
        // Firmware can hand over a live admin queue outside our DMA window.
        qtest("writel 0x10000024 0x00070007");
        qtest("writel 0x10000028 0x40200000");
        qtest("writel 0x10000030 0x40201000");
        qtest("writel 0x10000014 0x00460001");
        assert(readReg(0x1000001c) == 1);
    }
    return bar0;
}

using IOLock = std::mutex;
static void IOLockInlineInit(IOLock *) {}
static void IOLockLock(IOLock *lock) { assert(!panicMode); lock->lock(); }
static void IOLockUnlock(IOLock *lock) { lock->unlock(); }
static bool ml_get_interrupts_enabled() { return true; }
static bool panic_active() { return panicMode; }

static void IOLog(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    std::vfprintf(stderr, fmt, args);
    va_end(args);
}

using IOOptionBits = unsigned;
using IOByteCount = uint64_t;
enum { kernel_task, kIOReturnSuccess = 0, kIODirectionInOut = 1, kIOMemoryPhysicallyContiguous = 2,
       kIOMemoryMapperNone = 4 };
struct IOBufferMemoryDescriptor {
    static IOBufferMemoryDescriptor *inTaskWithOptions(int, unsigned options, unsigned bytes, unsigned alignment) {
        static IOBufferMemoryDescriptor descriptor;
        assert(!prepared && options == 7 && bytes == sizeof(ram) && alignment == 16384);
        return &descriptor;
    }
    int prepare() { prepared = true; return kIOReturnSuccess; }
    void complete() { prepared = false; }
    void *getBytesNoCopy() { return ram; }
    uint64_t getPhysicalSegment(unsigned offset, IOByteCount *length, unsigned options) {
        assert(prepared && !offset && options == kIOMemoryMapperNone);
        *length = sizeof(ram);
        return dmaPa;
    }
};
#define OSSafeReleaseNULL(p) ((p) = nullptr)

uint32_t word(const uint8_t *data) {
    uint32_t value;
    std::memcpy(&value, data, sizeof(value));
    return value;
}

void inspectCommand(const uint8_t *sq) {
    const uint32_t opcode = sq[0];
    assert(word(sq + 4) == 7);
    if (opcode == 0) {
        ++flushes;
        return;
    }
    assert(opcode == 1 || opcode == 2);
    const uint32_t cdw12 = word(sq + 48);
    assert((cdw12 >> 16) == (opcode == 1 ? 0x4000u : 0u));
    const uint32_t bytes = ((cdw12 & 0xffff) + 1) * sector;
    assert(bytes <= sizeof(ram) - kData && (!mdts || bytes <= (4096u << mdts)));
    if (opcode == 1) ++writes;
    // The panic path must never steal a window already owned by a thread.
    panicMode = true;
    assert(!q8b_nvme_flush());
    panicMode = false;
}

unsigned nibble(char ch) {
    if (ch >= '0' && ch <= '9') return unsigned(ch - '0');
    assert(ch >= 'a' && ch <= 'f');
    return unsigned(ch - 'a' + 10);
}

// Guest RAM and CPU memory are intentionally distinct. Only the driver's
// cache maintenance hooks exchange bytes between them.
struct Platform {
    uintptr_t bar;
    static constexpr auto log = IOLog;
    static uint64_t nowUs() { return clockUs; }
    static void delayUs(uint32_t us) { clockUs += fault == "timeout" ? 1000000 : us; }

    uint32_t read32(uint32_t offset) const {
        assert(bar == bar0 && offset < 8192);
        if (offset == kCsts && fatalCompletion) return kCstsReady | kCstsFatal;
        return readReg(bar + offset);
    }

    void write32(uint32_t offset, uint32_t value) const {
        assert(bar == bar0 && offset < 8192);
        qtest("writel " + std::to_string(bar + offset) + " " + std::to_string(value));
        if (fault == "slow" && offset == kDoorbells + 3 * 4) {
            ++slowCompletions;
            clockUs += 300000;
        }
    }

    static void publish(void *base, uint32_t bytes) {
        const auto *data = static_cast<uint8_t *>(base);
        const size_t offset = size_t(data - ram);
        assert(offset + bytes <= sizeof(ram) && !(offset % 64));
        if (offset >= kIoSq && offset < kIoCq) {
            assert(bytes == 64);
            inspectCommand(data);
        }
        static const char hex[] = "0123456789abcdef";
        std::string cmd = "write " + std::to_string(dmaPa + offset) + " " + std::to_string(bytes) + " 0x";
        cmd.reserve(cmd.size() + 2 * bytes);
        for (uint32_t i = 0; i < bytes; ++i) {
            cmd += hex[data[i] >> 4];
            cmd += hex[data[i] & 15];
        }
        qtest(cmd);
    }

    static void acquire(void *base, uint32_t bytes) {
        auto *data = static_cast<uint8_t *>(base);
        const size_t offset = size_t(data - ram);
        assert(offset + bytes <= sizeof(ram) && !(offset % 64) && !(bytes % 64));
        const bool ioCompletion = offset >= kIoCq && offset < kPrps;
        if (ioCompletion && fault == "timeout") return;
        auto result = qtest("read " + std::to_string(dmaPa + offset) + " " + std::to_string(bytes));
        assert(result.size() == 2 + 2 * bytes && !result.compare(0, 2, "0x"));
        for (uint32_t i = 0; i < bytes; ++i)
            data[i] = uint8_t((nibble(result[2 + 2 * i]) << 4) | nibble(result[3 + 2 * i]));
        if (ioCompletion && fault == "cid")
            for (uint32_t i = 12; i < bytes; i += 16) data[i] ^= 1;
        if (ioCompletion && completionStatus) {
            for (uint32_t i = 12; i < bytes; i += 16) {
                const uint32_t resultWord = word(data + i) | (completionStatus << 17);
                std::memcpy(data + i, &resultWord, sizeof(resultWord));
            }
            fatalCompletion = fault == "fatal";
        }
    }
};
} // namespace

#define Q8B_NVME_HOST_TEST
#include "../package/Q8BNvmeHost.cpp"

int main(int argc, char **argv) {
    assert(argc == 5);
    sector = uint32_t(std::stoul(argv[1]));
    sizeBytes = std::stoull(argv[2]);
    mdts = uint32_t(std::stoul(argv[3]));
    const std::string scenario = argv[4];
    uint32_t reported = 0, nsid = 0, commandBlocks = 0;
    uint64_t sectors = 0;
    assert(!q8b_nvme_flush() && !q8b_nvme_start(nullptr, &sectors, &nsid, &commandBlocks));
    assert(!q8b_nvme_start(&reported, &sectors, &nsid, nullptr));
    panicMode = true;
    assert(!q8b_nvme_start(&reported, &sectors, &nsid, &commandBlocks));
    panicMode = false;
    assert(!binds);
    const bool started = q8b_nvme_start(&reported, &sectors, &nsid, &commandBlocks);
    if (scenario == "multiple" || scenario == "metadata" || scenario == "empty") {
        assert(!started && !reported && !sectors && !nsid && !commandBlocks && prepared);
        const auto before = operations;
        assert(!q8b_nvme_start(&reported, &sectors, &nsid, &commandBlocks) && !q8b_nvme_flush());
        assert(before == operations && binds == 1);
        return 0;
    }
    assert(started && reported == sector && sectors == sizeBytes / sector && nsid == 7);
    assert(q8b_nvme_start(&reported, &sectors, &nsid, &commandBlocks) && binds == 1);

    const uint64_t end = sizeBytes / 4096;
    const unsigned blocks = 129;
    std::vector<uint8_t> src(blocks * 4096 + 1), dst(src.size());
    for (size_t i = 0; i < src.size() - 1; ++i) src[i + 1] = uint8_t((i >> 12) + i * 17 + 35);
    const auto before = operations;
    assert(!q8b_nvme_read(0, 0, dst.data()) && !q8b_nvme_write(0, 1, nullptr));
    assert(!q8b_nvme_read_sectors(sectors - 1, 2, dst.data()));
    assert(!q8b_nvme_read_sectors(UINT64_MAX, 1, dst.data()));
    assert(!q8b_nvme_read_sectors(0, 1, nullptr));
    assert(!q8b_nvme_read(UINT64_MAX, 2, dst.data()));
    assert(!q8b_nvme_write(end - 1, 2, src.data()) && !q8b_nvme_read(end, 1, dst.data()));
    panicMode = true;
    assert(!q8b_nvme_start(&reported, &sectors, &nsid, &commandBlocks) && !q8b_nvme_flush());
    assert(!q8b_nvme_write(0, 1, src.data()) && !q8b_nvme_read(0, 1, dst.data()));
    assert(!q8b_nvme_read_sectors(1, 1, dst.data()));
    panicMode = false;
    assert(before == operations);

    // Completed, local read failures only discard the optional copy. Check
    // both status codes, including a completion carrying the DNR flag.
    for (unsigned status : {0x4281u, 0x287u}) {
        completionStatus = status;
        std::vector<uint8_t> log(4096, 0xa5);
        assert(!q8b_nvme_read_previous_log(end - 256, 1, log.data()));
        assert(std::all_of(log.begin(), log.end(), [](uint8_t v) { return v == 0xa5; }));
        completionStatus = 0;
        assert(q8b_nvme_read_previous_log(end - 256, 1, log.data()));
        assert(std::all_of(log.begin(), log.end(), [](uint8_t v) { return !v; }));
    }
    if (scenario == "log-slow") {
        // A 4 MiB message area needs 129 commands including the header at
        // MDTS=3. Charge 300 ms at each CQ acknowledgement on the fake clock.
        fault = "slow";
        std::vector<uint8_t> log(1025 * kUnit);
        assert(q8b_nvme_read_previous_log(end - 8448, 1, log.data()));
        assert(!q8b_nvme_read_previous_log(end - 8448, 1025, log.data()));
        assert(slowCompletions == 7);
        const auto expired = operations;
        assert(!q8b_nvme_read_previous_log(end - 8448, 1, log.data()) && operations == expired);
        fault.clear();
    }

    // Independent markers at GPT LBA 1 and NSZE-1. Include the backup table
    // in the read and keep guard bytes at both ends of the destination.
    std::vector<uint8_t> gpt(33 * sector + 2, 0xa5);
    assert(q8b_nvme_read_sectors(1, 1, gpt.data() + 1));
    assert(std::all_of(gpt.begin() + 1, gpt.begin() + 1 + sector, [](uint8_t v) { return v == 0x31; }));
    assert(gpt[1 + sector] == 0xa5);
    assert(q8b_nvme_read_sectors(sectors - 33, 33, gpt.data() + 1));
    assert(gpt.front() == 0xa5 && gpt.back() == 0xa5);
    auto last = gpt.begin() + 1 + 32 * sector;
    assert(std::all_of(gpt.begin() + 1, last, [](uint8_t v) { return !v; }));
    assert(std::all_of(last, gpt.end() - 1, [](uint8_t v) { return v == 0x72; }));
    assert(q8b_nvme_read_sectors(sectors - 1, 1, gpt.data() + 1));
    assert(gpt[1] == 0x72 && gpt[sector] == 0x72 && gpt[sector + 1] == 0);

    const uint64_t first = end - 64 - blocks; // leave both GPT markers intact
    assert(q8b_nvme_write(first, blocks, src.data() + 1));
    const unsigned limit = mdts ? std::min(kMaxUnits, 1u << mdts) : kMaxUnits;
    assert(commandBlocks == limit);
    assert(writes == (blocks + limit - 1) / limit);
    assert(q8b_nvme_flush() && flushes == 1);
    assert(q8b_nvme_read(first, blocks, dst.data() + 1) && src == dst);

    // Alternate one-page, direct PRP2 and PRP list transfers across wraps.
    auto reader = [&](unsigned count) {
        std::vector<uint8_t> buf(count * 4096);
        for (unsigned i = 0; i < 12; ++i) {
            assert(q8b_nvme_read(first + i, count, buf.data()));
            assert(!std::memcmp(buf.data(), src.data() + 1 + i * 4096, buf.size()));
        }
    };
    std::thread a(reader, 1), b(reader, 2), c(reader, 3);
    a.join();
    b.join();
    c.join();
    if (scenario == "log-slow") return 0;

    const bool logRead = scenario.compare(0, 4, "log-") == 0;
    fault = logRead ? scenario.substr(4) : scenario;
    std::fill(dst.begin(), dst.end(), 0xa5);
    if (fault == "required-media" || fault == "fatal") completionStatus = 0x281;
    if (fault == "other-status") completionStatus = 0x81; // same SC, different SCT
    if (logRead)
        assert(!q8b_nvme_read_previous_log(end - 256, 1, dst.data()));
    else
        assert(!q8b_nvme_read(end - 1, 1, dst.data()));
    assert(std::all_of(dst.begin(), dst.end(), [](uint8_t value) { return value == 0xa5; }));
    const std::vector<uint8_t> saved(ram, ram + sizeof(ram));
    const auto stopped = operations;
    fault.clear();
    completionStatus = 0;
    fatalCompletion = false;
    assert(!q8b_nvme_start(&reported, &sectors, &nsid, &commandBlocks));
    assert(!q8b_nvme_read_sectors(1, 1, dst.data()));
    assert(!q8b_nvme_read_previous_log(end - 256, 1, dst.data()));
    assert(!q8b_nvme_write(0, 1, src.data()) && !q8b_nvme_read(0, 1, dst.data()) && !q8b_nvme_flush());
    assert(operations == stopped && prepared && binds == 1 && !std::memcmp(ram, saved.data(), saved.size()));
    std::fprintf(stderr, "PASS sector=%u mdts=%u writes=%u flushes=%u fault=%s\n",
                 sector, mdts, writes, flushes, scenario.c_str());
}
