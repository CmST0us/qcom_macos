// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run via test_qcom_macos_nvme_host.py. stdin/stdout are a QEMU qtest connection.
#include "../package/QcomMacosNvmeHost.h"
#include "../package/QcomMacosNvmeHostController.h"
#include "../package/RadxaQ8BNvmePcie.h"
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

#ifdef QCOM_MACOS_BOOT_BENCH
namespace {
void captureLink(uint32_t, bool);
void publishHealth(const qcom_macos_nvme::Health &);
}

extern "C" bool radxa_q8b_nvme_pcie_snapshot(RadxaQ8BNvmePcieSnapshot *s, uint32_t csts, bool failed) {
    *s = {};
    s->csts = csts;
    s->flags = failed ? RADXA_Q8B_PCIE_FAULT : RADXA_Q8B_PCIE_RC_LINK;
    return true;
}
#endif

namespace {
using namespace qcom_macos_nvme;
constexpr uint64_t dmaPa = 0x41000000;
constexpr uintptr_t bar0 = 0x10000000;
alignas(kCpuPage) uint8_t ram[kDmaBytes];
uint32_t sector, mdts, expectedNsid, writes, flushes, operations, binds;
uint64_t sizeBytes, clockUs;
bool prepared;
thread_local bool panicMode;
std::string fault;
uint32_t completionStatus;
unsigned slowCompletions;
bool fatalCompletion;
bool lostAfterSubmit;
bool shutdownSent;
unsigned deleted;
bool emulateDrive, identifyController;
unsigned featureReads, featureWrites;
uint16_t thermalCid;
uint32_t thermalValue;
std::string profile;
uint16_t idleCid;
uint16_t powerCid;
unsigned powerState;
uint64_t idleTable[32];
unsigned idleReads, idleWrites;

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

uintptr_t radxa_q8b_nvme_pcie_start(uint64_t pa, uint32_t bytes) {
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
static bool IOLockTryLock(IOLock *lock) { assert(!panicMode); return lock->try_lock(); }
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
    assert(word(sq + 4) == expectedNsid);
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
    assert(!qcom_macos_nvme_flush());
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
#ifdef QCOM_MACOS_BOOT_BENCH
    static constexpr auto captureLink = ::captureLink;
    static constexpr auto publishHealth = ::publishHealth;
#endif
    static uint64_t nowUs() { return clockUs; }
    static void delayUs(uint32_t us) { clockUs += fault == "timeout" ? 1000000 : us; }
    static void sleepMs(uint32_t ms) {
        assert(ms && ms <= 400 && !fatalCompletion && !lostAfterSubmit);
        clockUs += ms * 1000;
    }

    uint32_t read32(uint32_t offset) const {
        assert(bar == bar0 && offset < 8192);
        if (offset == kCsts && shutdownSent && fault == "shutdown-lost") return UINT32_MAX;
        if (offset == kCsts && shutdownSent && fault == "shutdown-stalled") return kCstsReady;
        if (offset == kCsts && (fault == "lost-before" || lostAfterSubmit)) return UINT32_MAX;
        if (offset == kCsts && fatalCompletion) return kCstsReady | kCstsFatal;
        return readReg(bar + offset);
    }

    void write32(uint32_t offset, uint32_t value) const {
        assert(bar == bar0 && offset < 8192);
        if (offset == kCc && (value & kCcShutdownMask)) {
            assert(!shutdownSent && deleted == 2 && flushes == 2);
            assert(value == (readReg(bar + offset) | kCcShutdownNormal));
            shutdownSent = true;
        }
        qtest("writel " + std::to_string(bar + offset) + " " + std::to_string(value));
        if (fault == "lost-wait" && offset == kDoorbells + 2 * 4) lostAfterSubmit = true;
        if (fault == "slow" && offset == kDoorbells + 3 * 4) {
            ++slowCompletions;
            clockUs += 300000;
        }
        if (fault == "shutdown-budget" && (offset == kDoorbells + 12 || offset == kDoorbells + 4))
            clockUs += 2500000;
    }

    static void publish(void *base, uint32_t bytes) {
        const auto *data = static_cast<uint8_t *>(base);
        const size_t offset = size_t(data - ram);
        assert(offset + bytes <= sizeof(ram) && !(offset % 64));
        if (offset >= kIoSq && offset < kIoCq) {
            assert(bytes == 64);
            inspectCommand(data);
        }
        if (offset < kAdminCq && bytes == 64 && (data[0] == kAdminDeleteSq || data[0] == kAdminDeleteCq)) {
            assert(flushes == 2 && deleted < 2 && word(data + 40) == 1);
            assert(data[0] == (deleted ? kAdminDeleteCq : kAdminDeleteSq));
            ++deleted;
        }
        if (emulateDrive && offset < kAdminCq && bytes == 64) {
            const auto feature = word(data + 40);
            identifyController = data[0] == kAdminIdentify && feature == 1;
            powerCid = 0;
            if ((data[0] == kAdminGetFeatures || data[0] == kAdminSetFeatures) &&
                (feature & 0xff) == kPowerManagement) {
                assert(feature == kPowerManagement && word(data + 4) == 0);
                powerCid = uint16_t(word(data) >> 16);
                if (data[0] == kAdminSetFeatures) {
                    assert(!powerState && word(data + 44) == 2);
                    powerState = 2;
                }
            }
            idleCid = 0;
            if ((data[0] == kAdminGetFeatures || data[0] == kAdminSetFeatures) &&
                (feature & 0xff) == kAutonomousPower) {
                assert(feature == kAutonomousPower && word(data + 4) == 0 && word(data + 24) == dmaPa + kData);
                idleCid = uint16_t(word(data) >> 16);
                if (data[0] == kAdminSetFeatures) {
                    assert(++idleWrites == 1 && idleReads == 1 && word(data + 44) == 1);
                    std::memcpy(idleTable, ram + kData, sizeof idleTable);
                    for (unsigned i = 0; i < 32; ++i)
                        assert(idleTable[i] == (i < 3 ? (Cooling::idleMs << 8) | 24 : 0));
                } else {
                    ++idleReads;
                }
            }
            if ((data[0] == kAdminGetFeatures || data[0] == kAdminSetFeatures) &&
                (feature & 0xff) == kThermalManagement) {
                assert(feature == kThermalManagement && word(data + 4) == 0);
                thermalCid = uint16_t(word(data) >> 16);
                if (data[0] == kAdminSetFeatures) {
                    assert(++featureWrites == 1 && featureReads == 1);
                    assert(word(data + 44) == ((338u << 16) | 343));
                    if (profile != "reject") thermalValue = word(data + 44);
                } else {
                    ++featureReads;
                }
            } else {
                thermalCid = 0;
            }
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
        if (ioCompletion && (fault == "timeout" || lostAfterSubmit)) return;
        auto result = qtest("read " + std::to_string(dmaPa + offset) + " " + std::to_string(bytes));
        assert(result.size() == 2 + 2 * bytes && !result.compare(0, 2, "0x"));
        for (uint32_t i = 0; i < bytes; ++i)
            data[i] = uint8_t((nibble(result[2 + 2 * i]) << 4) | nibble(result[3 + 2 * i]));
        if (emulateDrive && offset == kData && identifyController) {
            auto store16 = [data](unsigned off, unsigned v) {
                data[off] = uint8_t(v);
                data[off + 1] = uint8_t(v >> 8);
            };
            store16(0, 0x15b7);
            std::memset(data + 24, ' ', 40);
            std::memcpy(data + 24, profile == "other" ? "WDC PC SN5300" : "WDC PC SN530 ", 13);
            store16(266, 356);
            store16(268, 358);
            data[263] = 4;
            data[265] = 1;
            std::memset(data + 2048, 0, 5 * 32);
            store16(2048, 350);
            store16(2112, 190);
            data[2147] = 3;
            store16(2148, 3900);
            store16(2152, profile == "reject" ? 40000 : 11000);
            store16(322, 1);
            store16(324, 273);
            store16(326, 358);
        }
        if ((idleCid || powerCid) && offset >= kAdminCq && offset < kIoSq) {
            for (unsigned i = 0; i < bytes; i += 16) {
                if (uint16_t(word(data + i + 12)) != (idleCid ? idleCid : powerCid)) continue;
                uint32_t enabled = idleCid ? unsigned(idleWrites || profile == "preconfigured") : powerState;
                std::memcpy(data + i, &enabled, 4);
                data[i + 14] &= 1;
                data[i + 15] = 0;
            }
        }
        if (idleCid && offset == kData && bytes == sizeof idleTable)
            std::memcpy(data, idleTable, bytes);
        // QEMU has no HCTM. Retain its real CID, SQHD, phase and timing
        // and supply only the feature-specific result of a completed command.
        if (thermalCid && offset >= kAdminCq && offset < kIoSq) {
            for (unsigned i = 0; i < bytes; i += 16) {
                if (uint16_t(word(data + i + 12)) != thermalCid) continue;
                if (profile == "reject" && featureWrites) continue;
                std::memcpy(data + i, &thermalValue, 4);
                data[i + 14] &= 1;
                data[i + 15] = 0;
            }
        }
        if (offset >= kAdminCq && offset < kIoSq && fault == "no-smart") {
            for (unsigned i = 12; i < bytes; i += 16) data[i + 2] |= 4; // SC=2 invalid field
        }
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

#define QCOM_MACOS_NVME_HOST_TEST
#include "../package/QcomMacosNvmeHost.cpp"

static void checkSerial(bool available) {
    std::string expected = profile == "tail-serial" ? std::string(19, ' ') + '~' : "Q8BTEST";
    expected.resize(20, ' ');
#ifdef QCOM_MACOS_NVME_RECOVERY
    const auto before = operations;
    uint8_t output[22];
    std::memset(output, 0xa5, sizeof(output));
    assert(!qcom_macos_nvme_recovery_serial(nullptr));
    assert(qcom_macos_nvme_recovery_serial(output + 1) == available);
    assert(output[0] == 0xa5 && output[21] == 0xa5 && operations == before);
    if (available) assert(!std::memcmp(output + 1, expected.data(), 20));
    else assert(std::all_of(output + 1, output + 21, [](uint8_t byte) { return byte == 0; }));
    if (controller.ready()) return;
#else
    (void)available;
#endif
    // The ordinary host and retired or failed controllers retain no SN.
    const auto *first = reinterpret_cast<const uint8_t *>(&controller);
    const auto *last = first + sizeof(controller);
    assert(std::search(first, last, expected.begin(), expected.end()) == last);
}

int main(int argc, char **argv) {
    assert(argc == 5 || argc == 6);
    sector = uint32_t(std::stoul(argv[1]));
    sizeBytes = std::stoull(argv[2]);
    mdts = uint32_t(std::stoul(argv[3]));
    const std::string scenario = argv[4];
    expectedNsid = argc == 6 ? uint32_t(std::stoul(argv[5])) : 7;
    profile = scenario;
    emulateDrive = scenario == "sn530" || scenario == "other" || scenario == "reject" || scenario == "preconfigured";
    if (scenario == "preconfigured") {
        for (unsigned i = 0; i < 3; ++i) idleTable[i] = (Cooling::idleMs << 8) | 24;
        powerState = 2;
    }
    thermalValue = (354u << 16) | 356;
    uint32_t reported = 0, nsid = 0, commandBlocks = 0;
    uint64_t sectors = 0;
    checkSerial(false);
    assert(!qcom_macos_nvme_flush() && !qcom_macos_nvme_start(nullptr, &sectors, &nsid, &commandBlocks));
    assert(!qcom_macos_nvme_start(&reported, &sectors, &nsid, nullptr));
    panicMode = true;
    assert(!qcom_macos_nvme_start(&reported, &sectors, &nsid, &commandBlocks));
    panicMode = false;
    assert(!binds);
    const bool started = qcom_macos_nvme_start(&reported, &sectors, &nsid, &commandBlocks);
    if (scenario == "multiple" || scenario == "metadata" || scenario == "empty") {
        assert(!started && !reported && !sectors && !nsid && !commandBlocks && prepared);
        checkSerial(false);
        const auto before = operations;
        assert(!qcom_macos_nvme_start(&reported, &sectors, &nsid, &commandBlocks) && !qcom_macos_nvme_flush());
        assert(before == operations && binds == 1);
        return 0;
    }
    assert(started && reported == sector && sectors == sizeBytes / sector && nsid == expectedNsid);
    assert(qcom_macos_nvme_start(&reported, &sectors, &nsid, &commandBlocks) && binds == 1);
    if (scenario == "blank-serial" || scenario == "invalid-serial" || scenario == "tail-serial") {
        checkSerial(scenario == "tail-serial");
        assert(!writes && !flushes);
        // A RAM Data boot can drain and retire J3 without any target writes.
        assert(qcom_macos_nvme_flush());
        qcom_macos_nvme_arm_shutdown();
        assert(qcom_macos_nvme_shutdown() && shutdownSent && !writes);
        checkSerial(false);
        return 0;
    }
    checkSerial(true);
#ifdef QCOM_MACOS_BOOT_BENCH
    char status[512];
    assert(qcom_macos_nvme_link_status(status, sizeof status) && std::strstr(status, "fault=0"));
    assert(!qcom_macos_nvme_health_status(status, 12));
    assert(qcom_macos_nvme_health_status(status, sizeof status) && std::strstr(status, "seq=1 "));
    assert(sample.temperature > 0 && sample.peak == sample.temperature && !sample.mediaErrors);
    if (emulateDrive) {
        const bool managed = scenario == "sn530" || scenario == "preconfigured";
        assert(sample.powerState == (managed ? 2 : 0));
        assert(idleWrites == unsigned(scenario == "sn530") && idleReads == idleWrites + 1);
        assert(sample.apst == int(managed) && sample.idleMs == (managed ? Cooling::idleMs : 0));
        assert(featureReads == (managed ? 2u : 1u));
        assert(featureWrites == (scenario == "other" ? 0u : 1u));
        assert(sample.thermal == thermalValue);
        auto drive = sample;
        drive.thermal = (330u << 16) | 345;
        assert(sn530ThermalTarget(drive) == ((330u << 16) | 343));
        drive.minimumK = 339;
        assert(sn530ThermalTarget(drive) == drive.thermal);
        Cooling test{4 << 20, 1000};
        assert(test.waitMs(101000, 355) == 300 && !test.bytes);
        test.bytes = 16 << 20;
        assert(!test.waitMs(1000, 348));
        assert(test.waitMs(1000, 349) == 260 && !test.bytes);
        test.bytes = 48 << 20;
        assert(!test.waitMs(1000, 340) && !test.bytes);
        test.bytes = 48 << 20;
        assert(!test.waitMs(401000, 355) && !test.bytes);
        test.bytes = 12 << 20;
        assert(test.waitMs(11000, 352) == 290);
    }
#endif

    const uint64_t end = sizeBytes / 4096;
    const unsigned blocks = 129;
    std::vector<uint8_t> src(blocks * 4096 + 1), dst(src.size());
    for (size_t i = 0; i < src.size() - 1; ++i) src[i + 1] = uint8_t((i >> 12) + i * 17 + 35);
    const auto before = operations;
    assert(!qcom_macos_nvme_read(0, 0, dst.data()) && !qcom_macos_nvme_write(0, 1, nullptr));
    assert(!qcom_macos_nvme_read_sectors(sectors - 1, 2, dst.data()));
    assert(!qcom_macos_nvme_read_sectors(UINT64_MAX, 1, dst.data()));
    assert(!qcom_macos_nvme_read_sectors(0, 1, nullptr));
    assert(!qcom_macos_nvme_read(UINT64_MAX, 2, dst.data()));
    assert(!qcom_macos_nvme_write(end - 1, 2, src.data()) && !qcom_macos_nvme_read(end, 1, dst.data()));
    panicMode = true;
    checkSerial(false);
    assert(!qcom_macos_nvme_start(&reported, &sectors, &nsid, &commandBlocks) && !qcom_macos_nvme_flush());
    assert(!qcom_macos_nvme_write(0, 1, src.data()) && !qcom_macos_nvme_read(0, 1, dst.data()));
    assert(!qcom_macos_nvme_read_sectors(1, 1, dst.data()));
    panicMode = false;
    assert(before == operations);

    // Completed, local read failures only discard the optional copy. Check
    // both status codes, including a completion carrying the DNR flag.
    for (unsigned mediaStatus : {0x4281u, 0x287u}) {
        completionStatus = mediaStatus;
        std::vector<uint8_t> log(4096, 0xa5);
        assert(!qcom_macos_nvme_read_previous_log(end - 256, 1, log.data()));
        assert(std::all_of(log.begin(), log.end(), [](uint8_t v) { return v == 0xa5; }));
        completionStatus = 0;
        assert(qcom_macos_nvme_read_previous_log(end - 256, 1, log.data()));
        assert(std::all_of(log.begin(), log.end(), [](uint8_t v) { return !v; }));
    }
    if (scenario == "log-slow") {
        // A 4 MiB message area needs 129 commands including the header at
        // MDTS=3. Charge 300 ms at each CQ acknowledgement on the fake clock.
        fault = "slow";
        std::vector<uint8_t> log(1025 * kUnit);
        assert(qcom_macos_nvme_read_previous_log(end - 8448, 1, log.data()));
        assert(!qcom_macos_nvme_read_previous_log(end - 8448, 1025, log.data()));
        assert(slowCompletions == 7);
        const auto expired = operations;
        assert(!qcom_macos_nvme_read_previous_log(end - 8448, 1, log.data()) && operations == expired);
        fault.clear();
    }

    // Independent markers at GPT LBA 1 and NSZE-1. Include the backup table
    // in the read and keep guard bytes at both ends of the destination.
    std::vector<uint8_t> gpt(33 * sector + 2, 0xa5);
    assert(qcom_macos_nvme_read_sectors(1, 1, gpt.data() + 1));
    assert(std::all_of(gpt.begin() + 1, gpt.begin() + 1 + sector, [](uint8_t v) { return v == 0x31; }));
    assert(gpt[1 + sector] == 0xa5);
    assert(qcom_macos_nvme_read_sectors(sectors - 33, 33, gpt.data() + 1));
    assert(gpt.front() == 0xa5 && gpt.back() == 0xa5);
    auto last = gpt.begin() + 1 + 32 * sector;
    assert(std::all_of(gpt.begin() + 1, last, [](uint8_t v) { return !v; }));
    assert(std::all_of(last, gpt.end() - 1, [](uint8_t v) { return v == 0x72; }));
    assert(qcom_macos_nvme_read_sectors(sectors - 1, 1, gpt.data() + 1));
    assert(gpt[1] == 0x72 && gpt[sector] == 0x72 && gpt[sector + 1] == 0);

    const uint64_t first = end - 64 - blocks; // leave both GPT markers intact
    assert(qcom_macos_nvme_write(first, blocks, src.data() + 1));
    const unsigned limit = mdts ? std::min(kMaxUnits, 1u << mdts) : kMaxUnits;
    assert(commandBlocks == limit);
    assert(writes == (blocks + limit - 1) / limit);
    assert(qcom_macos_nvme_flush() && flushes == 1);
    assert(qcom_macos_nvme_read(first, blocks, dst.data() + 1) && src == dst);

    // Alternate one-page, direct PRP2 and PRP list transfers across wraps.
    auto reader = [&](unsigned count) {
        std::vector<uint8_t> buf(count * 4096);
        for (unsigned i = 0; i < 12; ++i) {
            assert(qcom_macos_nvme_read(first + i, count, buf.data()));
            assert(!std::memcmp(buf.data(), src.data() + 1 + i * 4096, buf.size()));
        }
    };
    std::thread a(reader, 1), b(reader, 2), c(reader, 3);
    a.join();
    b.join();
    c.join();
    checkSerial(true);
    if (scenario == "log-slow" || emulateDrive) return 0;
    if (scenario.compare(0, 8, "shutdown") == 0) {
        const auto beforeShutdown = operations;
        assert(!qcom_macos_nvme_shutdown());
        qcom_macos_nvme_arm_shutdown();
        checkSerial(false);
        panicMode = true;
        assert(!qcom_macos_nvme_shutdown() && operations == beforeShutdown);
        panicMode = false;
        fault = scenario;
        const auto startedAt = clockUs;
        assert(qcom_macos_nvme_shutdown() == (scenario == "shutdown"));
        checkSerial(false);
        assert(clockUs - startedAt <= kShutdownBudgetUs + 1000);
        if (scenario == "shutdown-budget") assert(!shutdownSent && deleted == 1);
        else assert(shutdownSent);
        const auto afterShutdown = operations;
        qcom_macos_nvme_arm_shutdown();
        assert(!qcom_macos_nvme_shutdown() && !qcom_macos_nvme_flush());
        assert(!qcom_macos_nvme_read(end - 1, 1, dst.data()) && !qcom_macos_nvme_write(first, 1, src.data()));
        assert(!qcom_macos_nvme_start(&reported, &sectors, &nsid, &commandBlocks) && operations == afterShutdown);
        return 0;
    }

#ifdef QCOM_MACOS_BOOT_BENCH
    clockUs += 2500000;
    const auto lastSample = sample.sequence;
    assert(qcom_macos_nvme_flush() && sample.sequence == lastSample);
    assert(!qcom_macos_nvme_read(end, 1, dst.data()) && sample.sequence == lastSample);
    assert(qcom_macos_nvme_read(end - 1, 1, dst.data()));
    assert(sample.sequence >= 2 && sample.writtenBytes == blocks * 4096 && sample.readBytes > sample.writtenBytes);
    const auto savedSequence = sample.sequence;
    fault = "no-smart";
    clockUs += 2500000;
    assert(qcom_macos_nvme_read(end - 1, 1, dst.data()) && sample.sequence == savedSequence);
    fault.clear();
    clockUs += 2500000;
    assert(qcom_macos_nvme_read(end - 1, 1, dst.data()) && sample.sequence == savedSequence);
#endif
    const bool logRead = scenario.compare(0, 4, "log-") == 0;
    fault = logRead ? scenario.substr(4) : scenario;
    std::fill(dst.begin(), dst.end(), 0xa5);
    if (fault == "required-media" || fault == "fatal") completionStatus = 0x281;
    if (fault == "other-status") completionStatus = 0x81; // same SC, different SCT
    if (logRead)
        assert(!qcom_macos_nvme_read_previous_log(end - 256, 1, dst.data()));
    else
        assert(!qcom_macos_nvme_read(end - 1, 1, dst.data()));
    assert(std::all_of(dst.begin(), dst.end(), [](uint8_t value) { return value == 0xa5; }));
    const std::vector<uint8_t> saved(ram, ram + sizeof(ram));
    const auto stopped = operations;
    checkSerial(false);
    qcom_macos_nvme_arm_shutdown();
    assert(!qcom_macos_nvme_shutdown() && !shutdownSent);
#ifdef QCOM_MACOS_BOOT_BENCH
    assert(qcom_macos_nvme_health_status(status, sizeof status) && sample.sequence == savedSequence);
    assert(qcom_macos_nvme_link_status(status, sizeof status) && std::strstr(status, "fault=1"));
    if (scenario == "lost-before" || scenario == "lost-wait") {
        assert(lostAfterSubmit == (scenario == "lost-wait"));
        assert(std::strstr(status, " csts=ffffffff "));
    }
#endif
    fault.clear();
    completionStatus = 0;
    fatalCompletion = false;
    assert(!qcom_macos_nvme_start(&reported, &sectors, &nsid, &commandBlocks));
    assert(!qcom_macos_nvme_read_sectors(1, 1, dst.data()));
    assert(!qcom_macos_nvme_read_previous_log(end - 256, 1, dst.data()));
    assert(!qcom_macos_nvme_write(0, 1, src.data()) && !qcom_macos_nvme_read(0, 1, dst.data()) && !qcom_macos_nvme_flush());
    assert(operations == stopped && prepared && binds == 1 && !std::memcmp(ram, saved.data(), saved.size()));
    std::fprintf(stderr, "PASS sector=%u mdts=%u writes=%u flushes=%u fault=%s\n",
                 sector, mdts, writes, flushes, scenario.c_str());
}
