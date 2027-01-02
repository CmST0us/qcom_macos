// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <stddef.h>

/* One 4 KiB record in the final page of the System guard.
 * All integers are little endian. Hashes are SHA-256 of exact on-disk
 * bytes, including both GPT padding areas. No device serial is persisted.
 * The record is an interruption detector, not authority to format a disk.
 * The loader supplies the live attempt and storage selector. A nonzero
 * NSID names a J3 namespace. Zero is reserved for explicitly selected
 * UFS LUN 0 with 4096-byte sectors. */
#define QCOM_MACOS_RECOVERY_TXN_BLOCK UINT64_C(4430079)
#define QCOM_MACOS_RECOVERY_MAGIC "Q8BREC01"
#define QCOM_MACOS_RECOVERY_VERSION 1u
#define QCOM_MACOS_RECOVERY_PREPARED 1u
#define QCOM_MACOS_RECOVERY_READY 2u
#define QCOM_MACOS_RECOVERY_SYSTEM_INDEX { \
    0x04,0x32,0x53,0xb8,0xef,0xad,0x44,0x29,0x6e,0xd6,0x5c,0xfe,0x0b,0x53,0xcd,0xc0, \
    0xa0,0x36,0x3c,0x82,0xf8,0x0e,0x03,0x76,0x47,0x0b,0x35,0xd0,0x8e,0xf6,0x71,0x78 \
}

struct qcom_macos_recovery_transaction {
    uint8_t magic[8];
    uint32_t version, phase;
    uint64_t attempt, sectors, first, blocks;
    uint32_t sector, nsid;
    uint8_t controller[32], primary[32], backup[32];
    uint8_t system_index[32], boot_index[32], nxsb[32];
    uint8_t reserved[3816], checksum[32];
};

#ifdef __cplusplus
static_assert(sizeof(qcom_macos_recovery_transaction) == 4096, "Recovery handoff size");
static_assert(offsetof(qcom_macos_recovery_transaction, checksum) == 4064, "Recovery digest offset");
#else
_Static_assert(sizeof(struct qcom_macos_recovery_transaction) == 4096, "Recovery handoff size");
_Static_assert(offsetof(struct qcom_macos_recovery_transaction, checksum) == 4064, "Recovery digest offset");
#endif
