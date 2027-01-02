// SPDX-License-Identifier: BSD-2-Clause-Patent
// Private contract between the recovery process and its Data-only provider.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum {
    QCOM_MACOS_BLOCK = 4096,
    QCOM_MACOS_DATA_FIRST = 4430080,  // RootLayout.h, GPT v3, in 4 KiB blocks
    QCOM_MACOS_TAIL_BLOCKS = 8192 + 256,
};

struct data_request {
    const char *image, *device, *source, *work;
    uint64_t bytes, registry_id, first;
    bool initialize;
};

struct data_window {
    const char *driver, *bsd;
    uint64_t registry_id, first, blocks, size, block_size;
    bool authorized, whole, writable, idle;
};

static bool whole_disk_name(const char *name)
{
    if (!name || strncmp(name, "disk", 4) || name[4] < '0' || name[4] > '9') return false;
    size_t digits = strspn(name + 4, "0123456789");
    return digits <= 10 && !name[4 + digits] && (digits == 1 || name[4] != '0');
}

static bool valid_size(uint64_t bytes)
{
    return bytes >= (1U << 20) && bytes % QCOM_MACOS_BLOCK == 0 && bytes / QCOM_MACOS_BLOCK <= UINT32_MAX;
}

static bool valid_device_request(const struct data_request *r)
{
    return r->initialize && !r->image && !r->source && whole_disk_name(r->device) &&
           r->work && *r->work && r->registry_id && r->first == QCOM_MACOS_DATA_FIRST &&
           valid_size(r->bytes) && r->bytes % (1U << 20) == 0 &&
           r->first + r->bytes / QCOM_MACOS_BLOCK + QCOM_MACOS_TAIL_BLOCKS <= (UINT64_C(1) << 32);
}

// The normal NativeUfsData device does not carry an initialization grant.
// Match properties on the provider itself, never inherited registry properties.
static bool allowed_window(const struct data_request *r, const struct data_window *w)
{
    return valid_device_request(r) && w->driver && !strcmp(w->driver, "NativeUfsData") &&
           w->authorized && w->whole && w->writable && w->idle &&
           w->bsd && !strcmp(w->bsd, r->device) && w->registry_id == r->registry_id &&
           w->first == r->first && w->block_size == QCOM_MACOS_BLOCK && w->size == r->bytes &&
           w->blocks == r->bytes / QCOM_MACOS_BLOCK;
}
