// SPDX-License-Identifier: MIT
#pragma once

#include "boot_slots.h"

#define QCOM_MACOS_SLOT0_PATH u"\\EFI\\Q8B\\SLOT0.BIN"
#define QCOM_MACOS_SLOT1_PATH u"\\EFI\\Q8B\\SLOT1.BIN"
#define QCOM_MACOS_SLOT_MAGIC "Q8BSLOT1"
#define QCOM_MACOS_SLOT_PROPERTY "q8b-slot"

enum {
    QCOM_MACOS_SLOT_BYTES = 192 * 1024 * 1024,
    QCOM_MACOS_SLOT_HEADER_BYTES = 4096,
};

enum qcom_macos_slot_input {
    QCOM_MACOS_SLOT_KERNEL = 0, QCOM_MACOS_SLOT_ADT, QCOM_MACOS_SLOT_VROOT, QCOM_MACOS_SLOT_TRUST,
    QCOM_MACOS_SLOT_ADDON, QCOM_MACOS_SLOT_ARGS, QCOM_MACOS_SLOT_DARWIN, QCOM_MACOS_SLOT_COUNT
};

/* scripts/lib/shngroot.py IMAGE_SHA256 identifies the supported System. */
static const uint8_t qcom_macos_slot_build[32] = {
    0x35, 0xb1, 0xc5, 0x81, 0xc7, 0x07, 0x4c, 0x62, 0x6b, 0x4b, 0x37, 0x50, 0xaf, 0x93, 0x90, 0x1a,
    0x98, 0x84, 0x25, 0xe4, 0x26, 0x71, 0xf1, 0xaa, 0xea, 0xfd, 0x7f, 0xd6, 0xe1, 0x3d, 0xe1, 0x99
};

struct qcom_macos_slot_entry {
    uint64_t offset, bytes;
    uint8_t sha256[32];
};

struct qcom_macos_slot_header {
    uint8_t magic[8];
    uint32_t version, header_bytes;
    uint64_t release;
    uint8_t build[32];
    uint32_t count, reserved;
    struct qcom_macos_slot_entry entries[QCOM_MACOS_SLOT_COUNT];
    uint8_t padding[QCOM_MACOS_SLOT_HEADER_BYTES - 64 - QCOM_MACOS_SLOT_COUNT * sizeof(struct qcom_macos_slot_entry)];
};

/* Little-endian /chosen/q8b-slot. Read with a copy, as the property may
 * only be 4-byte aligned. The OS supplies boot_id after userspace readiness. */
struct qcom_macos_slot_handoff {
    struct qcom_macos_slot_binding binding;
    struct qcom_macos_slot_choice boot;
};
