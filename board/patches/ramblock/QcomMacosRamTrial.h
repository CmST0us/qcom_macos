// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "SeedDisk.h"

#ifndef QCOM_MACOS_TRIAL_HOST_TEST
extern "C" {
#include <vm/lz4.h>
}
struct QcomMacosPageCodec {
    lz4_hash_entry_t table[LZ4_COMPRESS_HASH_ENTRIES];
    size_t encode(uint8_t *out, size_t size, const uint8_t *page, size_t bytes = 4096) {
        return lz4raw_encode_buffer(out, size, page, bytes, table);
    }
    size_t decode(uint8_t *out, const uint8_t *input, size_t size, size_t bytes = 4096) {
        return lz4raw_decode_buffer(out, bytes, input, size, nullptr);
    }
};
#endif

// A volatile overlay for the 10 GiB setup volume. NativeRamBlock's I/O gate
// serializes transfers, so all requests can share one codec workspace. Keep
// private bytes in data-only allocations and kernel pointers in a small table.
class QcomMacosRamTrial {
    static constexpr uint32_t pageSize = 4096;
    static constexpr uint32_t unit = 256;
    static constexpr uint32_t chunkSize = 63 * pageSize;
    static constexpr uint32_t unitsPerChunk = chunkSize / unit;
    static constexpr uint32_t zeroPage = UINT32_MAX;

    struct Page {
        uint32_t slot;  // 0 is the immutable seed. zeroPage masks even a nonzero seed page.
        uint16_t length;
    };
    struct Bucket {
        uint32_t freeHead;
        uint32_t next;
        uint32_t remaining;
    };
    struct Scratch {
        uint8_t page[pageSize];
        uint8_t encoded[pageSize + unit];
        QcomMacosPageCodec codec;
    };

    const SeedDisk *seed = nullptr;
    Scratch *scratch = nullptr;
    Page *pages = nullptr;
    uint8_t **chunks = nullptr;
    uint32_t capacity = 0, allocated = 0;
    Bucket buckets[pageSize / unit] = {};

    static unsigned units(uint16_t length) { return (length + unit - 1) / unit; }

    uint8_t *address(uint32_t slot) const {
        const uint32_t index = slot - 1;
        return chunks[index / unitsPerChunk] + (index % unitsPerChunk) * unit;
    }

    uint32_t allocate(unsigned count) {
        Bucket &bucket = buckets[count - 1];
        if (bucket.freeHead) {
            uint32_t slot = bucket.freeHead;
            memcpy(&bucket.freeHead, address(slot), sizeof(slot));
            return slot;
        }
        if (bucket.remaining < count) {
            if (allocated == capacity) return 0;
            auto *block = static_cast<uint8_t *>(IOMallocData(chunkSize));
            if (!block) return 0;
            bucket.next = 1 + allocated * unitsPerChunk;
            bucket.remaining = unitsPerChunk;
            chunks[allocated++] = block;
        }
        uint32_t slot = bucket.next;
        bucket.next += count;
        bucket.remaining -= count;
        return slot;
    }

    void recycle(Page page) {
        if (!page.length) return;
        Bucket &bucket = buckets[units(page.length) - 1];
        memcpy(address(page.slot), &bucket.freeHead, sizeof(bucket.freeHead));
        bucket.freeHead = page.slot;
    }

    bool load(uint64_t index) {
        Page page = pages[index];
        if (!page.length) {
            const uint8_t *original = page.slot == zeroPage ? nullptr : seed->find(index);
            if (original) memcpy(scratch->page, original, pageSize);
            else memset(scratch->page, 0, pageSize);
            return true;
        }
        const uint8_t *data = address(page.slot);
        if (page.length != pageSize)
            return scratch->codec.decode(scratch->page, data, page.length) == pageSize;
        memcpy(scratch->page, data, pageSize);
        return true;
    }

    bool save(Page &page) {
        static const uint8_t zero[pageSize] = {};
        if (!memcmp(scratch->page, zero, pageSize)) {
            recycle(page);
            page = {zeroPage, 0};
            return true;
        }
        const size_t packed = scratch->codec.encode(scratch->encoded, sizeof(scratch->encoded), scratch->page);
        const uint16_t length = packed && packed <= pageSize - unit ? (uint16_t)packed : pageSize;
        const uint8_t *data = length == pageSize ? scratch->page : scratch->encoded;
        if (units(page.length) == units(length)) {
            memcpy(address(page.slot), data, length);
            page.length = length;
            return true;
        }
        // Publish only after the replacement fits. Failed growth must leave
        // the previous page intact for a subsequent APFS retry.
        uint32_t slot = allocate(units(length));
        if (!slot) return false;
        memcpy(address(slot), data, length);
        recycle(page);
        page = {slot, length};
        return true;
    }

public:
    bool open(const SeedDisk &source, uint64_t budget) {
        if (seed || !source.bytes || source.bytes > (10ULL << 30) || source.bytes % pageSize ||
            budget > (3ULL << 30) || source.resident > budget) return false;
        seed = &source;
        capacity = static_cast<uint32_t>((budget - source.resident) / chunkSize);
        if (!capacity) return false;
        pages = static_cast<Page *>(IOMallocZeroData((source.bytes / pageSize) * sizeof(Page)));
        chunks = static_cast<uint8_t **>(IOMallocZero(capacity * sizeof(*chunks)));
        scratch = static_cast<Scratch *>(IOMallocData(sizeof(Scratch)));
        return pages && chunks && scratch;
    }
    bool enabled() const { return seed != nullptr; }
    uint64_t resident() const { return seed->resident + (uint64_t)allocated * chunkSize; }

    // The caller holds the I/O gate or owns an unpublished disk. A zero
    // written over a nonzero seed page must survive the next boot.
    static constexpr uint32_t groupBytes = 16 * pageSize;
    uint64_t logicalBytes() const { return seed->bytes; }

    bool changed(uint32_t group) const {
        const uint32_t first = group * (groupBytes / pageSize);
        for (uint32_t i = 0; i < groupBytes / pageSize; ++i) {
            if (pages[first + i].slot) return true;
        }
        return false;
    }

    bool moveGroup(uint32_t group, uint8_t *data, bool importing) {
        if (group >= seed->bytes / groupBytes) return false;
        const uint32_t first = group * (groupBytes / pageSize);
        for (uint32_t i = 0; i < groupBytes / pageSize; ++i, data += pageSize) {
            if (!load(first + i)) return false;
            if (!importing) {
                memcpy(data, scratch->page, pageSize);
            } else if (memcmp(data, scratch->page, pageSize)) {
                memcpy(scratch->page, data, pageSize);
                if (!save(pages[first + i])) return false;
            }
        }
        return true;
    }

    template <class Ops>
    uint64_t transfer(bool write, uint64_t offset, uint64_t bytes, Ops &ops, bool &noMemory) {
        noMemory = false;
        if (!pages || !chunks || !scratch || offset > seed->bytes || bytes > seed->bytes - offset) return 0;
        uint64_t done = 0;
        while (done < bytes) {
            uint64_t index = (offset + done) / pageSize;
            uint64_t skip = (offset + done) % pageSize;
            uint64_t length = pageSize - skip;
            if (length > bytes - done) length = bytes - done;
            if (!load(index)) break;
            auto *data = scratch->page + skip;
            uint64_t copied = write ? ops.read(done, data, length) : ops.copy(done, data, length);
            if (!copied || copied > length) break;
            if (write && !save(pages[index])) {
                noMemory = true;
                break;
            }
            done += copied;
            if (copied != length) break;
        }
        return done;
    }

    void close() {
        for (unsigned i = 0; i < allocated; ++i) IOFreeData(chunks[i], chunkSize);
        if (scratch) IOFreeData(scratch, sizeof(Scratch));
        if (chunks) IOFree(chunks, capacity * sizeof(*chunks));
        if (pages) IOFreeData(pages, (seed->bytes / pageSize) * sizeof(Page));
        *this = {};
    }
};
