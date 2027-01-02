// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU builds this filename for the boot payload ABI. The resident provider
// hands XNU an existing APFS volume and never instantiates a RAM disk.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <machine/machine_routines.h>
#include <sys/param.h>
#include <vm/vm_kern.h>
#include "QcomMacosNativeData.h"
#include "../QcomMacosNvmeHost.h"

extern "C" {
extern unsigned long gPhysBase, gPhysSize;

// Shared by the UFS driver and the boot health / serial log readers.
volatile uint32_t native_data_persist_state, native_data_persist_header = 9;
volatile uint32_t native_data_persist_gpt = 0xff, native_data_persist_gpt_after = 0xff;
volatile uint64_t native_data_persist_first_lba, native_data_persist_pages;
volatile uint64_t native_data_persist_loaded, native_data_persist_writes;
volatile uint64_t native_data_persist_syncs, native_data_persist_errors, native_data_persist_present;
}

// Arm normal shutdown only after XNU has drained filesystem buffers.
extern "C" void qcom_macos_save_checkpoint(int /*poweroff*/) {
    if (!native_qcom_macos_apfs_active()) return;
    if (!native_qcom_macos_apfs_sync()) {
        IOLog("Q8B APFS shutdown synchronization failed\n");
        return;
    }
    qcom_macos_nvme_arm_shutdown();
}

// The pinned XNU mount hook also has optional fields for memory-backed media.
// Only the device, BSD path and size apply to the on-disk volume. Selection
// is by UFS provider ancestry and GPT partition, independent of the build.
extern "C" int native_ram_block_volume_seed(const char *, dev_t *device, char *path, size_t capacity,
                                           uint64_t *base, uint64_t *bytes, uint8_t digest[32]) {
    if (!base || !bytes || !digest) return 0;
    *base = 0;
    *bytes = 0;
    bzero(digest, 32);
    return native_qcom_macos_apfs_volume(device, path, capacity, bytes);
}

// The signed graphics addon has its own ADT range, separate from storage.
extern "C" int native_ram_block_gpu_addon(const uint8_t **data, uint64_t *bytes) {
    if (!data || !bytes) return 0;
    *data = nullptr;
    *bytes = 0;
    IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
    if (!map) return 0;
    OSData *range = OSDynamicCast(OSData, map->getProperty("GpuAddon"));
    uint64_t region[2] = {};
    if (range && range->getLength() == sizeof(region))
        memcpy(region, range->getBytesNoCopy(), sizeof(region));
    map->release();
    const uint64_t physical = region[0], size = region[1];
    if (!size || size > (UINT64_C(64) << 20) || (physical & 4095) || physical < gPhysBase ||
        size > gPhysSize || physical - gPhysBase > gPhysSize - size) return 0;
    *data = reinterpret_cast<const uint8_t *>(ml_static_ptovirt(physical));
    if (!*data) return 0;
    *bytes = size;
    return 1;
}
