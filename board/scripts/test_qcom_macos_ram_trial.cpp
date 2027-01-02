// SPDX-License-Identifier: BSD-2-Clause-Patent
// Same overlay as the kernel. Use the pinned host LZ4 raw block codec.
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>
#include "lz4.h"

#define QCOM_MACOS_TRIAL_HOST_TEST 1
static unsigned allocationLimit = UINT32_MAX;
static unsigned outstanding;

static void *IOMallocData(size_t bytes) {
    if (outstanding >= allocationLimit) return nullptr;
    auto *data = malloc(bytes);
    if (data) ++outstanding;
    return data;
}

static void *IOMallocZero(size_t bytes) {
    void *data = IOMallocData(bytes);
    if (data) memset(data, 0, bytes);
    return data;
}

static void IOFree(void *data, size_t) {
    assert(outstanding > 0);
    --outstanding;
    free(data);
}

#define IOMallocZeroData IOMallocZero
#define IOFreeData IOFree

struct QcomMacosPageCodec {
    size_t encode(uint8_t *out, size_t size, const uint8_t *page, size_t bytes = 4096) {
        return LZ4_compress_default(reinterpret_cast<const char *>(page),
                                    reinterpret_cast<char *>(out), (int)bytes, (int)size);
    }
    size_t decode(uint8_t *out, const uint8_t *input, size_t size, size_t bytes = 4096) {
        return LZ4_decompress_safe(reinterpret_cast<const char *>(input),
                                   reinterpret_cast<char *>(out), (int)size, (int)bytes);
    }
};
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#define SHA256_CTX CC_SHA256_CTX
#define SHA256_Init CC_SHA256_Init
#define SHA256_Update CC_SHA256_Update
#define SHA256_Final CC_SHA256_Final
#else
#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/sha.h>
#endif
#include "QcomMacosSnapshot.h"

static constexpr uint32_t blocks = 1024;
static std::vector<uint8_t> media(blocks * 4096);
static bool synced, failSync, failRead, corruptWrite;
static int writeCount, failWrite;

extern "C" int qcom_macos_snapshot_read(uint64_t rel, uint32_t n, void *dst) {
    assert(n && rel + n <= blocks);
    if (failRead) return 0;
    memcpy(dst, media.data() + rel * 4096, n * 4096);
    return 1;
}

extern "C" int qcom_macos_snapshot_write(uint64_t rel, uint32_t n, const void *src, int fua) {
    assert(n && rel + n <= blocks);
    assert(rel ? (!synced && !fua) : (synced && n == 1 && fua));
    if (++writeCount == failWrite) return 0;
    memcpy(media.data() + rel * 4096, src, n * 4096);
    if (corruptWrite && rel) media[rel * 4096 + 75] ^= 1;
    return 1;
}

extern "C" int qcom_macos_snapshot_sync() {
    synced = !failSync;
    return synced;
}

struct Buffer {
    std::vector<uint8_t> bytes;
    uint64_t read(uint64_t offset, void *out, uint64_t size) {
        size = std::min<uint64_t>(size, bytes.size() - offset);
        memcpy(out, bytes.data() + offset, size);
        return size;
    }
    uint64_t copy(uint64_t offset, const void *in, uint64_t size) {
        size = std::min<uint64_t>(size, bytes.size() - offset);
        memcpy(bytes.data() + offset, in, size);
        return size;
    }
};

static void snapshotTest(const SeedDisk &seed) {
    QcomMacosSnapshot snapshot;
    QcomMacosRamTrial writer;
    const char tag[16] = "q8b-1234abcd";
    const uint64_t budget = 16 << 20;
    uint8_t digest[32] = {1};
    bool oom;
    assert(writer.open(seed, budget));
    assert(!snapshot.save(writer, digest, tag, blocks));
    Buffer input;
    input.bytes.resize(640 * 1024);
    std::mt19937 gen(1234);
    for (auto &byte : input.bytes) byte = gen();
    // Cover a full zero mask over a nonzero seed and mixed raw/compressed groups.
    std::fill_n(input.bytes.begin(), 65536, 0);
    assert(writer.transfer(true, 0, input.bytes.size(), input, oom) == input.bytes.size());
    Buffer tail;
    tail.bytes.assign(4096, 0xa2);
    assert(writer.transfer(true, seed.bytes - 4096, 4096, tail, oom) == 4096);
    assert(!snapshot.save(writer, digest, tag, 64) && !writeCount);
    media.back() = 1;
    assert(!snapshot.save(writer, digest, tag, blocks) && !writeCount);
    media.back() = 0;
    failRead = true;
    assert(!snapshot.save(writer, digest, tag, blocks) && !writeCount);
    failRead = false;
    for (int fail = 1; fail <= 6; ++fail) {
        synced = false;
        writeCount = 0;
        failWrite = fail;
        failSync = fail == 5;
        corruptWrite = fail == 6;
        assert(!snapshot.save(writer, digest, tag, blocks));
        assert(!snapshot.restore(writer, digest, blocks));
        assert(std::all_of(media.begin(), media.begin() + 4096, [](uint8_t b) { return !b; }));
        std::fill(media.begin(), media.end(), 0);
    }
    corruptWrite = failSync = synced = false;
    failWrite = writeCount = 0;
    assert(snapshot.save(writer, digest, tag, blocks));
    assert(writeCount == 4 && !snapshot.blank(blocks) && snapshot.records() == 11);
    assert(!snapshot.save(writer, digest, tag, blocks));
    writer.close();
    auto restore = [&](bool good) {
        QcomMacosRamTrial reader;
        assert(reader.open(seed, budget));
        assert(snapshot.restore(reader, digest, blocks) == good);
        if (good) {
            Buffer output;
            output.bytes.resize(seed.bytes);
            assert(reader.transfer(false, 0, seed.bytes, output, oom) == seed.bytes);
            assert(std::equal(input.bytes.begin(), input.bytes.end(), output.bytes.begin()));
            assert(std::equal(tail.bytes.begin(), tail.bytes.end(), output.bytes.end() - 4096));
            assert(!strcmp(snapshot.source(), tag));
        }
        reader.close();
        assert(!outstanding && writeCount == 4);
    };
    restore(true);
    digest[0] ^= 1;
    restore(false);
    digest[0] ^= 1;
    for (size_t byte : {0, 8, 12, 16, 24, 32, 64, 96, 111, 112, 4096, 4103, 70000}) {
        media[byte] ^= 0x80;
        restore(false);
        media[byte] ^= 0x80;
    }
    restore(true);
    puts("PASS: snapshot round trip, blank-only commit, capacity, every write failure, sync and corruption");
}

int main() {
    QcomMacosRamTrial disk;
    constexpr uint64_t page = 4096, budget = 16 << 20;
    uint8_t original[page];
    memset(original, 0x55, sizeof original);
    uint8_t *data = original;
    uint64_t index = 7;
    SeedDisk seed{1024 * page, 1, 1, page, &index, &data};
    snapshotTest(seed);
    for (allocationLimit = 0; allocationLimit < 3; ++allocationLimit) {
        assert(!disk.open(seed, budget));
        disk.close();
        assert(!outstanding);
    }
    allocationLimit = UINT32_MAX;
    assert(disk.open(seed, budget));
    bool oom = false;
    Buffer buffer;
    buffer.bytes.resize(page);
    assert(disk.transfer(false, page * index, page, buffer, oom) == page);
    assert(!memcmp(buffer.bytes.data(), original, page));
    buffer.bytes.assign(page, 0);
    assert(disk.transfer(true, page * index, page, buffer, oom) == page);
    assert(disk.resident() == page);
    assert(disk.transfer(false, page * index, page, buffer, oom) == page);
    for (auto byte : buffer.bytes) assert(!byte);
    assert(!disk.transfer(true, UINT64_MAX, 1, buffer, oom));
    std::mt19937 random(42);
    std::vector<uint8_t> expected(seed.bytes);
    for (unsigned round = 0; round < 4000; ++round) {
        const uint64_t start = random() % seed.bytes;
        const uint64_t length = std::min<uint64_t>(1 + random() % 15000, seed.bytes - start);
        const uint64_t actual = round % 7 ? length : length / 2;
        const bool write = round % 3 != 0;
        buffer.bytes.assign(actual, 0);
        if (write) {
            unsigned pattern = random() % 4;
            for (auto &byte : buffer.bytes) byte = pattern == 0 ? 0 : pattern == 1 ? 23 : random();
            std::copy(buffer.bytes.begin(), buffer.bytes.end(), expected.begin() + start);
        }
        assert(disk.transfer(write, start, length, buffer, oom) == actual && !oom);
        if (!write) assert(std::equal(buffer.bytes.begin(), buffer.bytes.end(), expected.begin() + start));
        assert(disk.resident() <= budget);
    }
    buffer.bytes.resize(seed.bytes);
    assert(disk.transfer(false, 0, seed.bytes, buffer, oom) == seed.bytes);
    assert(buffer.bytes == expected);
    for (auto byte : original) assert(byte == 0x55);
    disk.close();
    assert(!outstanding);

    // One chunk for small compressed pages. Check that a full budget
    // preserves old data and reuses a slot when a page is cleared.
    assert(disk.open(seed, page + 63 * page));
    buffer.bytes.assign(page, 0x44);
    assert(disk.transfer(true, 0, page, buffer, oom) == page);
    for (auto &byte : buffer.bytes) byte = random();
    assert(!disk.transfer(true, 0, page, buffer, oom) && oom);
    assert(disk.transfer(false, 0, page, buffer, oom) == page && !oom);
    for (auto byte : buffer.bytes) assert(byte == 0x44);
    for (unsigned i = 1; i < 1008; ++i)
        assert(disk.transfer(true, i * page, page, buffer, oom) == page);
    assert(!disk.transfer(true, 1008 * page, page, buffer, oom) && oom);
    buffer.bytes.assign(page, 0);
    assert(disk.transfer(true, 0, page, buffer, oom) == page);
    buffer.bytes.assign(page, 0x33);
    assert(disk.transfer(true, 1008 * page, page, buffer, oom) == page && !oom);
    disk.close();
    assert(!outstanding);
    puts("PASS: RAM Data compression, seed isolation, 4000 differential transfers, short I/O, OOM and slot reuse");
}
