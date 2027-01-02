// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

enum {
    QCOM_MACOS_SLOT_A = 0, QCOM_MACOS_SLOT_B = 1, QCOM_MACOS_SLOT_NONE = 2,
    QCOM_MACOS_SLOT_TRIALS = 3, QCOM_MACOS_SLOT_PAGE_BYTES = 4096
};

/* Fixed-width, little-endian disk and handoff formats. Device and disk are
 * separate hardware fingerprints. Bind the disk to its controller and LUN
 * or NSID too. Use a fresh installation ID on reprovisioning, and a build
 * digest covering the System image, macOS build and loader compatibility. */
struct qcom_macos_slot_binding {
    uint8_t device[32], disk[32], build[32];
    uint64_t installation, log_first_4k;
};

struct qcom_macos_slot_payload {
    uint64_t release;
    uint8_t build[32], sha256[32];
};

struct qcom_macos_slot_state {
    uint64_t generation, attempt;
    struct qcom_macos_slot_binding binding;
    struct qcom_macos_slot_payload payload[2];
    uint32_t stable, candidate, remaining, reserved;
};

struct qcom_macos_slot_page {
    uint32_t magic, version;
    struct qcom_macos_slot_state state;
    uint8_t reserved[QCOM_MACOS_SLOT_PAGE_BYTES - 12 - sizeof(struct qcom_macos_slot_state)];
    uint32_t crc;
};

struct qcom_macos_slot_choice {
    uint64_t slot, attempt;  /* attempt is zero for an already stable boot. */
    struct qcom_macos_slot_payload payload;
};

/* Emitted only after userspace readiness. Carry the actual boot handoff and
 * its SHLOG001 boot_id forward. Never reconstruct this from pending state. */
struct qcom_macos_slot_receipt {
    struct qcom_macos_slot_binding binding;
    struct qcom_macos_slot_choice boot;
    uint64_t boot_id;
    uint32_t magic, crc;
};

struct qcom_macos_health_block;
struct qcom_macos_slot_ack {
    const struct qcom_macos_health_block *health;
    const struct qcom_macos_slot_receipt *ready;
};

/* Hold exclusive access from open through handoff. Every callback returns
 * exactly 1 on success. read/write transfer one complete, preallocated page.
 * bound rechecks the actual device, disk and current system. verify checks
 * the manifest and the complete on-disk payload against the given identity. */
struct qcom_macos_slot_io {
    void *ctx;
    int (*read)(void *ctx, unsigned page, struct qcom_macos_slot_page *out);
    int (*write)(void *ctx, unsigned page, const struct qcom_macos_slot_page *data);
    int (*flush)(void *ctx, unsigned page);
    int (*bound)(void *ctx, const struct qcom_macos_slot_binding *binding);
    int (*verify)(void *ctx, unsigned slot, const struct qcom_macos_slot_payload *payload);
};

/* Caller-owned workspace. Use static storage or an EFI pool, off the stack.
 * Treat state as read-only. Reopen after any failed operation. */
struct qcom_macos_slots {
    struct qcom_macos_slot_io io;
    struct qcom_macos_slot_state state;
    struct qcom_macos_slot_page scratch;
    unsigned current, degraded;
    int opened;
};

/* All functions return 1 on success, 0 on refusal. Seed builds a page in
 * memory for the installer to place in both files before enabling A/B. */
int qcom_macos_slots_seed(struct qcom_macos_slot_page *page, const struct qcom_macos_slot_binding *binding,
                   unsigned stable, const struct qcom_macos_slot_payload *payload);
int qcom_macos_slots_open(struct qcom_macos_slots *slots, const struct qcom_macos_slot_io *io,
                   const struct qcom_macos_slot_binding *binding);
/* Publish only after writing and flushing the inactive payload. */
int qcom_macos_slots_stage(struct qcom_macos_slots *slots, unsigned slot, const struct qcom_macos_slot_payload *payload);
/* NULL ack means no proof. force_stable cancels a pending trial. Only a
 * successful select authorizes booting choice. Pass trial attempt to q8b-boot. */
int qcom_macos_slots_select(struct qcom_macos_slots *slots, const struct qcom_macos_slot_ack *ack,
                     int force_stable, struct qcom_macos_slot_choice *choice);
/* Manual switch to the retained, previously confirmed payload. */
int qcom_macos_slots_revert(struct qcom_macos_slots *slots);
int qcom_macos_slots_receipt(struct qcom_macos_slot_receipt *out, const struct qcom_macos_slot_binding *binding,
                      const struct qcom_macos_slot_choice *boot, uint64_t boot_id);

/* UEFI file adapter. All offsets are absolute bytes from the disk origin.
 * The provisioned layout pins the two single-cluster state files. EFI file
 * metadata gives allocation size but no extent address, so probe must verify
 * the live parent disk, FAT chains and exclusive ownership of both extents.
 * Close other volume handles before entering the adapter if probe uses block
 * I/O. The adapter closes its own files before each new probe. */
#define QCOM_MACOS_SLOT_STATE0_PATH u"\\EFI\\Q8B\\STATE0.BIN"
#define QCOM_MACOS_SLOT_STATE1_PATH u"\\EFI\\Q8B\\STATE1.BIN"

struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;
struct EFI_FILE_PROTOCOL;
struct qcom_macos_slot_layout {
    uint64_t esp_start, esp_bytes, page_start[2];
};

struct qcom_macos_slot_files {
    struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs;
    void *ctx;
    struct qcom_macos_slot_layout layout;
    int (*probe)(void *ctx, struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs,
                 const struct qcom_macos_slot_binding *binding, struct qcom_macos_slot_layout *live);
    int (*verify)(void *ctx, unsigned slot, const struct qcom_macos_slot_payload *payload);
    /* Private to the adapter. Zero-initialize before use. */
    struct EFI_FILE_PROTOCOL *pending;
    unsigned pending_page;
};

int qcom_macos_slots_efi_io(struct qcom_macos_slot_io *io, struct qcom_macos_slot_files *files);
