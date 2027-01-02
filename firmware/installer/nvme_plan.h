#ifndef QCOM_MACOS_NVME_PLAN_H
#define QCOM_MACOS_NVME_PLAN_H

#include <stddef.h>
#include <stdint.h>
#include "../loader/boot_log_reader.h"

#define NVME_PART_MAX 8192u
#define NVME_CHUNK (8u << 20)

/* Little-endian wire layouts on arm64 UEFI. Keep the original J3 header
 * byte-exact: V2 inserts the medium and layout before the fingerprint. */
struct nvme_plan_header {
    uint8_t magic[8];
    uint32_t mode, count, commit, sector_size;
    uint64_t sector_count;
    uint8_t fingerprint[32];
};

struct nvme_plan_header_v2 {
    uint8_t magic[8];
    uint32_t mode, count, commit, sector_size;
    uint64_t sector_count;
    uint32_t medium, layout_version;
    uint8_t fingerprint[32];
};

struct nvme_part {
    uint64_t lba;
    uint32_t size, op;
    uint8_t sha[32];
};

_Static_assert(sizeof(struct nvme_plan_header) == 64 &&
               offsetof(struct nvme_plan_header, fingerprint) == 32, "NVMe plan header ABI");
_Static_assert(sizeof(struct nvme_plan_header_v2) == 72 &&
               offsetof(struct nvme_plan_header_v2, sector_count) == 24 &&
               offsetof(struct nvme_plan_header_v2, medium) == 32 &&
               offsetof(struct nvme_plan_header_v2, fingerprint) == 40, "Storage plan V2 ABI");
_Static_assert(sizeof(struct nvme_part) == 48 && offsetof(struct nvme_part, sha) == 16,
               "NVMe plan entry ABI");

enum { NVME_PLAN_INSTALL = 1, NVME_PLAN_UPDATE = 2, NVME_PLAN_REPAIR = 3, NVME_PLAN_RESET = 4 };
enum { NVME_PLAN_UFS = 1, NVME_PLAN_NVME = 2, NVME_PLAN_LAYOUT = 3 };
enum { NVME_PLAN_CHECK = 2, NVME_PLAN_WRITE = 3, NVME_PLAN_ZERO = 4 };
enum { NVME_PLAN_BLOCK = 4096, NVME_PLAN_CHUNK_BLOCKS = NVME_CHUNK / NVME_PLAN_BLOCK };
enum { NVME_LEGACY_EARLY_LOG = 16 };

static inline int nvme_plan_exact(const struct nvme_part *part, uint64_t lba,
                                  uint32_t size, uint32_t op) {
    return part->lba == lba && part->size == size && part->op == op;
}

static inline int nvme_plan_write_op(uint32_t op) {
    return op == NVME_PLAN_WRITE || op == NVME_PLAN_ZERO;
}

static inline int nvme_plan_length(uint32_t bytes, size_t header_size, uint32_t count) {
    return count <= NVME_PART_MAX && bytes == header_size + count * sizeof(struct nvme_part);
}

/* The fixed image lengths bound the entry count and every transfer, including
 * the partial final SHNGROOT chunk immediately before the 4 MiB guard. */
static inline int nvme_plan_image(const struct nvme_part *part, uint64_t lba,
                                  uint32_t blocks, uint32_t scale, int check_only) {
    while (blocks) {
        uint32_t n = blocks < NVME_PLAN_CHUNK_BLOCKS ? blocks : NVME_PLAN_CHUNK_BLOCKS;
        if (part->lba != lba || part->size != n * NVME_PLAN_BLOCK) return 0;
        if (check_only ? part->op != NVME_PLAN_CHECK : !nvme_plan_write_op(part->op)) return 0;
        lba += n * scale;
        blocks -= n;
        ++part;
    }
    return 1;
}

static inline int nvme_plan_records(const struct nvme_part *parts, uint32_t count, uint32_t commit,
                                    uint32_t sector_size, uint64_t sector_count,
                                    int update, int v2) {
    /* Use only the fixed image extents from the shared partition map.
     * Neither the original LU capacity nor its Data length is a wire limit. */
    enum {
        align_blocks = (1u << 20) / NVME_PLAN_BLOCK,
        root_parts = (QCOM_MACOS_ROOT_BLOCKS + NVME_PLAN_CHUNK_BLOCKS - 1) / NVME_PLAN_CHUNK_BLOCKS
    };
    if (!parts || (sector_size != 512 && sector_size != NVME_PLAN_BLOCK) ||
        sector_count > UINT64_MAX / sector_size || count > NVME_PART_MAX || commit >= count) return 0;

    const uint32_t scale = NVME_PLAN_BLOCK / sector_size;
    const uint32_t sectors_per_mib = align_blocks * scale;
    const uint32_t efi_blocks = qcom_macos_full[QCOM_MACOS_EFI].blocks_4k;
    const uint32_t efi_parts = (efi_blocks + NVME_PLAN_CHUNK_BLOCKS - 1) / NVME_PLAN_CHUNK_BLOCKS;
    const uint64_t efi_lba = (uint64_t)qcom_macos_full[QCOM_MACOS_EFI].first_4k * scale;
    const uint64_t root_lba = (uint64_t)qcom_macos_full[QCOM_MACOS_SYSTEM].first_4k * scale;
    const uint64_t data_lba = (uint64_t)qcom_macos_full[QCOM_MACOS_DATA].first_4k * scale;
    /* Round down for the log and 1 MiB reserve. GPT ends at the physical tail. */
    const uint64_t aligned = sector_count / sectors_per_mib * align_blocks;
    const uint32_t reserve = qcom_macos_full[QCOM_MACOS_LOG].blocks_4k + align_blocks;
    if (aligned <= qcom_macos_full[QCOM_MACOS_DATA].first_4k + reserve || (v2 && aligned > (UINT64_C(1) << 32)))
        return 0;
    const uint64_t log_lba = (aligned - reserve) * scale;
    const uint32_t backup_size = BOOT_GPT_BYTES + sector_size;
    const uint32_t primary_size = backup_size + sector_size;
    const uint64_t backup = sector_count - backup_size / sector_size;

    /* Prove both sides of the EFI boundary fit before indexing either side. */
    if (count - commit != efi_parts + (update ? 0u : 2u)) return 0;
    if (update) {
        if (commit != 2 + root_parts ||
            !nvme_plan_exact(parts, 0, primary_size, NVME_PLAN_CHECK) ||
            !nvme_plan_exact(parts + 1, backup, backup_size, NVME_PLAN_CHECK)) return 0;
    } else if (v2) {
        if (commit != root_parts + 1 ||
            !nvme_plan_exact(parts + root_parts, data_lba - scale, NVME_PLAN_BLOCK, NVME_PLAN_ZERO))
            return 0;
    } else {
        /* Three invalidations, at least one sparse RAW extent, then Data NXSB. */
        if (commit < root_parts + 5) return 0;
        if (!nvme_plan_exact(parts + root_parts, NVME_LEGACY_EARLY_LOG * scale, NVME_PLAN_BLOCK, NVME_PLAN_ZERO) ||
            !nvme_plan_exact(parts + root_parts + 1, log_lba, NVME_PLAN_BLOCK, NVME_PLAN_ZERO) ||
            !nvme_plan_exact(parts + root_parts + 2, data_lba, NVME_PLAN_BLOCK, NVME_PLAN_ZERO)) return 0;

        uint64_t next = data_lba + scale;
        for (uint32_t i = root_parts + 3; i < commit - 1; ++i) {
            const struct nvme_part *part = parts + i;
            if (!nvme_plan_write_op(part->op) || !part->size || part->size > NVME_CHUNK ||
                part->size % NVME_PLAN_BLOCK || part->lba % scale || part->lba < next ||
                part->lba >= log_lba || part->size / sector_size > log_lba - part->lba) return 0;
            next = part->lba + part->size / sector_size;
        }
        if (!nvme_plan_exact(parts + commit - 1, data_lba, NVME_PLAN_BLOCK, NVME_PLAN_WRITE)) return 0;
    }
    if (!update && (!nvme_plan_exact(parts + count - 2, backup, backup_size, NVME_PLAN_WRITE) ||
                    !nvme_plan_exact(parts + count - 1, 0, primary_size, NVME_PLAN_WRITE))) return 0;
    return nvme_plan_image(parts + (update ? 2 : 0), root_lba, QCOM_MACOS_ROOT_BLOCKS, scale, update) &&
           nvme_plan_image(parts + commit, efi_lba, efi_blocks, scale, 0);
}

static inline int nvme_plan_valid(const struct nvme_plan_header *header,
                                  const struct nvme_part *parts,
                                  uint32_t sector_size, uint64_t sector_count) {
    if (!header || header->sector_size != sector_size || header->sector_count != sector_count ||
        (header->mode != NVME_PLAN_INSTALL && header->mode != NVME_PLAN_UPDATE)) return 0;
    if (!boot_log_equal(header->magic, "Q8BNVI01", sizeof(header->magic))) return 0;
    return nvme_plan_records(parts, header->count, header->commit, sector_size, sector_count,
                             header->mode == NVME_PLAN_UPDATE, 0);
}

static inline int nvme_plan_v2_valid(const struct nvme_plan_header_v2 *header,
                                     const struct nvme_part *parts, uint32_t medium,
                                     uint32_t sector_size, uint64_t sector_count) {
    if (!header || header->sector_size != sector_size || header->sector_count != sector_count ||
        header->medium != medium || header->layout_version != NVME_PLAN_LAYOUT ||
        (medium != NVME_PLAN_UFS && medium != NVME_PLAN_NVME) ||
        (medium == NVME_PLAN_UFS && (sector_size != NVME_PLAN_BLOCK || sector_count > (UINT64_C(1) << 32))) ||
        (header->mode != NVME_PLAN_INSTALL && header->mode != NVME_PLAN_UPDATE &&
         header->mode != NVME_PLAN_REPAIR && header->mode != NVME_PLAN_RESET)) return 0;
    if (!boot_log_equal(header->magic, "Q8BINS02", sizeof(header->magic))) return 0;
    return nvme_plan_records(parts, header->count, header->commit, sector_size, sector_count,
                             header->mode != NVME_PLAN_INSTALL, 1);
}

#endif
