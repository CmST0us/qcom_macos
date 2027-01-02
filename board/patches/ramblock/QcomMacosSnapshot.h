// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "QcomMacosRamTrial.h"

// One immutable shutdown checkpoint. Only the first (commit) block identifies
// a complete image. The source disk is never modified while restoring.
extern "C" {
int qcom_macos_snapshot_open(unsigned);
int qcom_macos_snapshot_read(uint64_t, uint32_t, void *);
int qcom_macos_snapshot_write(uint64_t, uint32_t, const void *, int);
int qcom_macos_snapshot_sync(void);
}

class QcomMacosSnapshot {
    static constexpr uint32_t block = 4096;
    static constexpr uint32_t batch = 256 * 1024;
    static constexpr uint32_t group = QcomMacosRamTrial::groupBytes;
    struct Record {
        uint32_t index;
        uint32_t length;
    };
    struct Header {
        char magic[8];
        uint32_t version;
        uint32_t records;
        uint64_t logical;
        uint64_t bytes;
        uint8_t seed[32];
        uint8_t digest[32];
        char source[16];
        uint8_t reserved[block - 112];
    };
    static_assert(sizeof(Header) == block && sizeof(Record) == 8, "Q8BSNAP1 on-disk layout");

    Header header;
    QcomMacosPageCodec codec;
    SHA256_CTX hash;
    uint8_t data[batch];
    uint32_t offset, buffered;
    uint64_t position;
    uint8_t plain[group];
    // Reserve the LZ4 expansion bound, rounded up with a full safety
    // margin. Keep encoder output separate from pending UFS batches.
    uint8_t packed[group + block];

    static bool zero(const uint8_t *p, size_t n) {
        while (n--) if (*p++) return false;
        return true;
    }

    void startStream() {
        position = 0;
        offset = buffered = 0;
        SHA256_Init(&hash);
    }

    bool flush() {
        if (!offset) return true;
        const uint32_t count = (offset + block - 1) / block;
        memset(data + offset, 0, count * block - offset);
        if (!qcom_macos_snapshot_write(1 + (position - offset) / block, count, data, 0)) return false;
        offset = 0;
        return true;
    }

    bool append(const void *src, uint32_t length) {
        const auto *p = static_cast<const uint8_t *>(src);
        while (length) {
            const uint32_t n = length < batch - offset ? length : batch - offset;
            memcpy(data + offset, p, n);
            offset += n;
            position += n;
            p += n;
            length -= n;
            if (offset == batch && !flush()) return false;
        }
        return true;
    }

    bool take(void *dst, uint32_t length) {
        if (position > header.bytes || length > header.bytes - position) return false;
        auto *p = static_cast<uint8_t *>(dst);
        while (length) {
            if (offset == buffered) {
                const uint64_t left = header.bytes - position;
                buffered = left < batch ? static_cast<uint32_t>(left) : batch;
                offset = 0;
                const uint32_t count = (buffered + block - 1) / block;
                if (!qcom_macos_snapshot_read(1 + position / block, count, data) ||
                    !zero(data + buffered, count * block - buffered)) return false;
            }
            const uint32_t n = length < buffered - offset ? length : buffered - offset;
            memcpy(p, data + offset, n);
            SHA256_Update(&hash, p, n);
            position += n;
            offset += n;
            p += n;
            length -= n;
        }
        return true;
    }

    // Recompress adjacent pages together. Determine the exact size first:
    // capacity failures must leave the entire blank window reusable.
    bool encode(QcomMacosRamTrial &disk, bool writing, uint64_t limit) {
        startStream();
        uint32_t records = 0;
        for (uint32_t i = 0; i < disk.logicalBytes() / group; ++i) {
            if (!disk.changed(i)) continue;
            if (!disk.moveGroup(i, plain, false)) return false;
            const size_t n = codec.encode(packed, sizeof(packed), plain, group);
            Record record{i, n && n < group ? static_cast<uint32_t>(n) : group};
            if (position + sizeof(record) + record.length > limit) return false;
            const uint8_t *body = record.length == group ? plain : packed;
            SHA256_Update(&hash, &record, sizeof(record));
            SHA256_Update(&hash, body, record.length);
            ++records;
            if (writing) {
                if (!append(&record, sizeof(record)) || !append(body, record.length)) return false;
            } else {
                position += sizeof(record) + record.length;
            }
        }
        if (!records) return false;
        if (!writing) {
            SHA256_Final(header.digest, &hash);
            header.bytes = position;
            header.records = records;
            return true;
        }
        uint8_t digest[32];
        SHA256_Final(digest, &hash);
        return position == header.bytes && records == header.records &&
               !memcmp(digest, header.digest, sizeof(digest)) && flush();
    }

    // Verify the durable byte stream before publishing its header, and
    // verify it again before any decompression on the following boot.
    bool verifyPayload() {
        startStream();
        while (position < header.bytes) {
            uint64_t remaining = header.bytes - position;
            uint32_t n = remaining < batch ? static_cast<uint32_t>(remaining) : batch;
            uint32_t blocks = (n + block - 1) / block;
            if (!qcom_macos_snapshot_read(1 + position / block, blocks, data) ||
                !zero(data + n, blocks * block - n)) return false;
            SHA256_Update(&hash, data, n);
            position += n;
        }
        uint8_t digest[32];
        SHA256_Final(digest, &hash);
        return !memcmp(header.digest, digest, sizeof(digest));
    }

public:
    static constexpr uint32_t windowBlocks = 427008;

    static bool validTag(const char *tag) {
        if (memcmp(tag, "q8b-", 4) || memcmp(tag + 12, "\0\0\0", 4)) return false;
        for (unsigned i = 4; i < 12; ++i) {
            char c = tag[i];
            if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f')) return false;
        }
        return true;
    }

    const char *source() const { return header.source; }
    uint64_t bytes() const { return header.bytes; }
    uint32_t records() const { return header.records; }

    bool blank(uint32_t blocks = windowBlocks) {
        for (uint32_t i = 0; i < blocks;) {
            const uint32_t n = blocks - i < batch / block ? blocks - i : batch / block;
            if (!qcom_macos_snapshot_read(i, n, data) || !zero(data, n * block)) return false;
            i += n;
        }
        return true;
    }

    bool save(QcomMacosRamTrial &disk, const uint8_t *seed, const char *tag, uint32_t blocks = windowBlocks) {
        if (blocks < 2 || blocks > windowBlocks || !validTag(tag) || disk.logicalBytes() % group) return false;
        memset(&header, 0, sizeof(header));
        memcpy(header.magic, "Q8BSNAP1", 8);
        header.version = 1;
        header.logical = disk.logicalBytes();
        memcpy(header.seed, seed, 32);
        memcpy(header.source, tag, sizeof(header.source));
        const uint64_t limit = uint64_t(blocks - 1) * block;
        return encode(disk, false, limit) && blank(blocks) &&
               encode(disk, true, header.bytes) && qcom_macos_snapshot_sync() && verifyPayload() &&
               qcom_macos_snapshot_write(0, 1, &header, 1);
    }

    // The caller discards the entire unpublished disk on *any* failure,
    // including a final digest mismatch or a short read.
    bool restore(QcomMacosRamTrial &disk, const uint8_t *seed, uint32_t blocks = windowBlocks) {
        if (blocks < 2 || blocks > windowBlocks || !qcom_macos_snapshot_read(0, 1, &header) ||
            memcmp(header.magic, "Q8BSNAP1", 8) || header.version != 1 ||
            header.logical != disk.logicalBytes() || header.logical % group ||
            !header.records || header.records > header.logical / group ||
            !header.bytes || header.bytes > uint64_t(blocks - 1) * block ||
            !validTag(header.source) || memcmp(header.seed, seed, 32) ||
            !zero(header.reserved, sizeof(header.reserved)) || !verifyPayload()) return false;
        startStream();
        uint32_t next = 0;
        for (uint32_t i = 0; i < header.records; ++i) {
            Record record;
            if (!take(&record, sizeof(record)) || record.index < next ||
                record.index >= header.logical / group || !record.length || record.length > group ||
                !take(packed, record.length)) return false;
            next = record.index + 1;
            if (record.length != group && codec.decode(plain, packed, record.length, group) != group) return false;
            if (!disk.moveGroup(record.index, record.length == group ? packed : plain, true)) return false;
        }
        uint8_t digest[32];
        SHA256_Final(digest, &hash);
        return position == header.bytes && !memcmp(header.digest, digest, sizeof(digest));
    }
};
