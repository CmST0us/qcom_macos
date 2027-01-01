// SPDX-License-Identifier: MIT
#pragma once

#include "slot_format.h"

enum {
    Q8B_SLOT_ESP_BYTES = 512 * 1024 * 1024,
    Q8B_SLOT_PAYLOAD_BYTES = Q8B_SLOT_BYTES
};

/* ESP-relative byte offsets, indexed by page or slot number. */
struct q8b_slot_extents {
    uint64_t state[2], payload[2];
};

/* Caller-owned 48 KiB scratch. Allocate statically or from an EFI pool.
 * The first two members are the only I/O destinations. */
struct q8b_slot_extent_work {
    uint8_t fat[16384], buffer[16384], claimed[16384];
};

/* Read exactly count 512-byte sectors relative to the verified ESP and
 * return 1 on success. Both sector and count are multiples of eight, count
 * is 8 or 32. The adapter handles any device buffer alignment requirement. */
typedef int (*q8b_slot_read_sectors)(void *ctx, uint32_t sector, uint32_t count, void *buffer);

/* Pin the parent disk, media identity and exclusive access through use of
 * the result. Pass the actual partition length. The release uses ASCII short
 * names and allows VFAT long names outside the critical path. Reject trees exceeding
 * 128 directories, 12 KiB of aliases per directory or 256 walk reads.
 * Returns 1 only after proving all four extents together. On refusal returns
 * 0 and clears the output. */
int q8b_slot_extents_probe(q8b_slot_read_sectors read, void *ctx, uint64_t esp_bytes,
                           struct q8b_slot_extent_work *work, struct q8b_slot_extents *out);
