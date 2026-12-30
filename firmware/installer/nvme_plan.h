#ifndef Q8B_NVME_PLAN_H
#define Q8B_NVME_PLAN_H

#include <stddef.h>
#include <stdint.h>

#define NVME_PART_MAX 8192u
#define NVME_CHUNK (8u << 20)

/* v1 little-endian wire layout on arm64 UEFI. The caller checks the message
 * length, approved digest and target fingerprint before validating the plan. */
struct nvme_plan_header {
    uint8_t magic[8];
    uint32_t mode, count, commit, sector_size;
    uint64_t sector_count;
    uint8_t fingerprint[32];
};

struct nvme_part {
    uint64_t lba;
    uint32_t size, op;
    uint8_t sha[32];
};

_Static_assert(sizeof(struct nvme_plan_header) == 64 &&
               offsetof(struct nvme_plan_header, fingerprint) == 32, "NVMe plan header ABI");
_Static_assert(sizeof(struct nvme_part) == 48 && offsetof(struct nvme_part, sha) == 16,
               "NVMe plan entry ABI");

enum { NVME_PLAN_INSTALL = 1, NVME_PLAN_UPDATE = 2 };
enum { NVME_PLAN_CHECK = 2, NVME_PLAN_WRITE = 3, NVME_PLAN_ZERO = 4 };
enum { NVME_PLAN_BLOCK = 4096, NVME_PLAN_CHUNK_BLOCKS = NVME_CHUNK / NVME_PLAN_BLOCK };

static inline int nvme_plan_exact(const struct nvme_part *part, uint64_t lba,
                                  uint32_t size, uint32_t op) {
    return part->lba == lba && part->size == size && part->op == op;
}

static inline int nvme_plan_write_op(uint32_t op) {
    return op == NVME_PLAN_WRITE || op == NVME_PLAN_ZERO;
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

static inline int nvme_plan_valid(const struct nvme_plan_header *header,
                                  const struct nvme_part *parts,
                                  uint32_t sector_size, uint64_t sector_count) {
    /* NvmeLayout and FULL use 4 KiB pages. Only GPT uses native sectors directly. */
    enum {
        early_log = 16, align_blocks = 256, efi_blocks = 131072, root_blocks = 4297728,
        system_first = align_blocks + efi_blocks,
        store_first = system_first + root_blocks + 4 * align_blocks,
        root_parts = (root_blocks + NVME_PLAN_CHUNK_BLOCKS - 1) / NVME_PLAN_CHUNK_BLOCKS,
        efi_parts = (efi_blocks + NVME_PLAN_CHUNK_BLOCKS - 1) / NVME_PLAN_CHUNK_BLOCKS
    };
    if (!header || !parts || (sector_size != 512 && sector_size != NVME_PLAN_BLOCK) ||
        sector_count > UINT64_MAX / sector_size || header->sector_size != sector_size ||
        header->sector_count != sector_count || header->count > NVME_PART_MAX ||
        header->commit >= header->count ||
        (header->mode != NVME_PLAN_INSTALL && header->mode != NVME_PLAN_UPDATE)) return 0;
    for (size_t i = 0; i < sizeof(header->magic); ++i) {
        if (header->magic[i] != (uint8_t)"Q8BNVI01"[i]) return 0;
    }

    const uint32_t scale = NVME_PLAN_BLOCK / sector_size;
    const uint32_t sectors_per_mib = align_blocks * scale;
    const uint64_t data_lba = store_first * scale;
    /* Round down only for the 32 MiB log and 1 MiB reserve. GPT ends at the physical tail. */
    const uint64_t whole_mib = sector_count / sectors_per_mib;
    if (whole_mib <= store_first / align_blocks + 33) return 0;
    const uint64_t log_lba = (whole_mib - 33) * sectors_per_mib;
    const uint32_t backup_size = 128 * 128 + sector_size;
    const uint32_t primary_size = backup_size + sector_size;
    const uint64_t backup = sector_count - backup_size / sector_size;

    /* Prove both sides of the EFI boundary fit before indexing either side. */
    const int update = header->mode == NVME_PLAN_UPDATE;
    const uint32_t commit = header->commit;
    if (header->count - commit != efi_parts + (update ? 0u : 2u)) return 0;
    if (update) {
        if (commit != 2 + root_parts ||
            !nvme_plan_exact(parts, 0, primary_size, NVME_PLAN_CHECK) ||
            !nvme_plan_exact(parts + 1, backup, backup_size, NVME_PLAN_CHECK)) return 0;
    } else {
        /* Three invalidations, at least one sparse RAW extent, then Data NXSB. */
        if (commit < root_parts + 5) return 0;
        if (!nvme_plan_exact(parts + root_parts, early_log * scale, NVME_PLAN_BLOCK, NVME_PLAN_ZERO) ||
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
        if (!nvme_plan_exact(parts + commit - 1, data_lba, NVME_PLAN_BLOCK, NVME_PLAN_WRITE) ||
            !nvme_plan_exact(parts + header->count - 2, backup, backup_size, NVME_PLAN_WRITE) ||
            !nvme_plan_exact(parts + header->count - 1, 0, primary_size, NVME_PLAN_WRITE)) return 0;
    }
    return nvme_plan_image(parts + (update ? 2 : 0), system_first * scale, root_blocks, scale, update) &&
           nvme_plan_image(parts + commit, align_blocks * scale, efi_blocks, scale, 0);
}

#endif
