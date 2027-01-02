#ifndef QCOM_MACOS_RECOVERY_LAYOUT_H
#define QCOM_MACOS_RECOVERY_LAYOUT_H

#include "../installer/nvme_install.h"
#include "storage.h"

/* Native-sector GPT. Keep independent read-side validation in the loader.
 * LBA fields inside the 4K partition specification include the guard area. */
struct recovery_gpt {
    UINT8 primary[BOOT_GPT_BYTES + 2 * NVME_PLAN_BLOCK];
    UINT8 backup[BOOT_GPT_BYTES + NVME_PLAN_BLOCK];
    UINT32 primary_bytes, backup_bytes;
    UINT64 backup_lba, edges[QCOM_MACOS_PARTITIONS + 1];
};

/* The caller supplies an aligned source and the selected whole-device I/O. */
static inline EFI_STATUS recovery_write_verified(const struct recovery_io *io, UINT64 lba,
                                                 UINT32 bytes, UINT8 *data) {
    EFI_STATUS status = io->transfer(lba, bytes, data, 1);
    if (!status) status = io->flush();
    if (!status) status = io->transfer(lba, bytes, io->readback, 0);
    if (status) return status;
    return boot_log_equal(data, io->readback, bytes) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

static inline EFI_STATUS recovery_gpt_build(EFI_BOOT_SERVICES *bs, const struct qcom_macos_recovery_disk *disk,
                                             struct recovery_gpt *table) {
    if (!disk || (disk->sector != 512 && disk->sector != NVME_PLAN_BLOCK) ||
        !disk->sectors || disk->sectors > UINT64_MAX / disk->sector) return EFI_INVALID_PARAMETER;
    if (disk->ufs && (disk->nsid || disk->sector != NVME_PLAN_BLOCK || disk->sectors - 1 > UINT32_MAX))
        return EFI_UNSUPPORTED;
    const UINT32 sector = disk->sector;
    const UINT64 scale = NVME_PLAN_BLOCK / sector;
    const UINT64 mib = 256 * scale;
    const UINT64 whole = disk->sectors / mib;
    const UINT64 log_size = qcom_macos_full[QCOM_MACOS_LOG].blocks_4k * scale;
    if (whole > (1ULL << 24) || whole <= 1 ||
        (whole - 1) * mib <= qcom_macos_full[QCOM_MACOS_DATA].first_4k * scale + log_size) return EFI_UNSUPPORTED;
    __builtin_memset(table, 0, sizeof(*table));
    for (UINTN i = 0; i < QCOM_MACOS_LOG; i++) table->edges[i] = qcom_macos_full[i].first_4k * scale;
    table->edges[QCOM_MACOS_PARTITIONS] = (whole - 1) * mib;
    table->edges[QCOM_MACOS_LOG] = table->edges[QCOM_MACOS_PARTITIONS] - log_size;
    if (disk->data_blocks != (table->edges[QCOM_MACOS_LOG] - table->edges[QCOM_MACOS_DATA]) / scale)
        return EFI_INVALID_PARAMETER;

    const UINT64 last = disk->sectors - 1;
    table->backup_lba = last - BOOT_GPT_BYTES / sector;
    table->backup_bytes = BOOT_GPT_BYTES + sector;
    table->primary_bytes = BOOT_GPT_BYTES + 2 * sector;
    UINT8 *mbr = table->primary;
    /* Preserve the shipped LUN 0 CHS fields and the NVMe protective MBR. */
    if (!disk->ufs) {
        mbr[448] = 2;
        mbr[451] = mbr[452] = mbr[453] = 0xff;
    }
    mbr[450] = 0xee;
    mbr[454] = 1;
    UINT32 protective_size = last > UINT32_MAX ? UINT32_MAX : (UINT32)last;
    __builtin_memcpy(mbr + 458, &protective_size, sizeof(protective_size));
    mbr[510] = 0x55;
    mbr[511] = 0xaa;
    UINT8 *entries = mbr + sector * 2;
    for (UINTN i = 0; i < QCOM_MACOS_PARTITIONS; ++i) {
        const struct qcom_macos_partition *slot = &qcom_macos_full[i];
        struct boot_gpt_entry part = {
            .type = slot->type, .unique = slot->unique,
            .first = table->edges[i], .last = table->edges[i + 1] - 1,
        };
        for (UINTN j = 0; slot->name[j]; ++j) part.name[j] = slot->name[j];
        __builtin_memcpy(entries + i * sizeof(part), &part, sizeof(part));
    }
    __builtin_memcpy(table->backup, entries, BOOT_GPT_BYTES);
    struct boot_gpt_header header = {
        .header = {.Revision = 0x10000, .HeaderSize = sizeof(struct boot_gpt_header)},
        .first = table->edges[QCOM_MACOS_EFI], .last = table->edges[QCOM_MACOS_PARTITIONS] - 1,
        .disk = disk->ufs ? qcom_macos_ufs_disk_guid : qcom_macos_nvme_disk_guid, .count = BOOT_LOG_GPT_ENTRIES,
        .entry_bytes = sizeof(struct boot_gpt_entry)
    };
    __builtin_memcpy(&header, "EFI PART", 8);
    UINT32 crc;
    if (bs->CalculateCrc32(entries, BOOT_GPT_BYTES, &crc)) return EFI_DEVICE_ERROR;
    header.entries_crc = crc;
    for (unsigned copy = 0; copy < 2; ++copy) {
        header.current = copy ? last : 1;
        header.alternate = copy ? 1 : last;
        header.table = copy ? table->backup_lba : 2;
        header.header.CRC32 = 0;
        if (bs->CalculateCrc32(&header, sizeof(header), &crc)) return EFI_DEVICE_ERROR;
        header.header.CRC32 = crc;
        UINT8 *location = copy ? table->backup + BOOT_GPT_BYTES : table->primary + sector;
        __builtin_memcpy(location, &header, sizeof(header));
        if (!boot_log_check_layout(bs, (struct boot_gpt_header *)location, copy ? table->backup : entries,
                                   header.current, header.alternate, header.table, table->edges, !disk->ufs))
            return EFI_DEVICE_ERROR;
    }
    return EFI_SUCCESS;
}

#endif
