// SPDX-License-Identifier: MIT
#pragma once

#include "boot_slots.h"

#define Q8B_SLOT0_PATH u"\\EFI\\Q8B\\SLOT0.BIN"
#define Q8B_SLOT1_PATH u"\\EFI\\Q8B\\SLOT1.BIN"
#define Q8B_SLOT_MAGIC "Q8BSLOT1"
#define Q8B_SLOT_PROPERTY "q8b-slot"

enum {
    Q8B_SLOT_BYTES = 192 * 1024 * 1024,
    Q8B_SLOT_HEADER_BYTES = 4096,
};

enum q8b_slot_input {
    Q8B_SLOT_KERNEL = 0, Q8B_SLOT_ADT, Q8B_SLOT_VROOT, Q8B_SLOT_TRUST,
    Q8B_SLOT_ADDON, Q8B_SLOT_ARGS, Q8B_SLOT_DARWIN, Q8B_SLOT_COUNT
};

/* scripts/lib/shngroot.py IMAGE_SHA256 identifies the supported System. */
static const uint8_t q8b_slot_build[32] = {
    0x35, 0xb1, 0xc5, 0x81, 0xc7, 0x07, 0x4c, 0x62, 0x6b, 0x4b, 0x37, 0x50, 0xaf, 0x93, 0x90, 0x1a,
    0x98, 0x84, 0x25, 0xe4, 0x26, 0x71, 0xf1, 0xaa, 0xea, 0xfd, 0x7f, 0xd6, 0xe1, 0x3d, 0xe1, 0x99
};

struct q8b_slot_entry {
    uint64_t offset, bytes;
    uint8_t sha256[32];
};

struct q8b_slot_header {
    uint8_t magic[8];
    uint32_t version, header_bytes;
    uint64_t release;
    uint8_t build[32];
    uint32_t count, reserved;
    struct q8b_slot_entry entries[Q8B_SLOT_COUNT];
    uint8_t padding[Q8B_SLOT_HEADER_BYTES - 64 - Q8B_SLOT_COUNT * sizeof(struct q8b_slot_entry)];
};

/* Little-endian /chosen/q8b-slot. Read with a copy, as the property may
 * only be 4-byte aligned. The OS supplies boot_id after userspace readiness. */
struct q8b_slot_handoff {
    struct q8b_slot_binding binding;
    struct q8b_slot_choice boot;
};
