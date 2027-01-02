/* Q8B UFS whole-device selection. A path names an LU, while the controller
 * protocol supplies the serial payload also read by ShengUfs after handoff. */
#ifndef QCOM_MACOS_RECOVERY_UFS_TARGET_H
#define QCOM_MACOS_RECOVERY_UFS_TARGET_H

#include "../installer/nvme_install.h"
#include "storage.h"

/* edk2-porting/edk2-msm, GPLDrivers/Include/Library/BootSlotLib/EFICardInfo.h.
 * Only the read-only first method of the Qualcomm CardInfo ABI is used. */
struct radxa_q8b_card_info {
    UINT16 manufacturer, oem;
    UINT8 date[8], serial[252];
    UINT32 serial_bytes;
    UINT8 inquiry[29];
    UINT32 rpmb_bytes, reliable_count;
    UINT8 type[4];
};
struct radxa_q8b_card_protocol {
    UINT64 revision;
    EFI_STATUS (*get)(struct radxa_q8b_card_protocol *, struct radxa_q8b_card_info *);
};
_Static_assert(offsetof(struct radxa_q8b_card_info, serial_bytes) == 264 &&
               offsetof(struct radxa_q8b_card_info, type) == 308, "Qualcomm CardInfo ABI");

/* MdePkg/Include/Protocol/UfsDeviceConfig.h, UEFI UFS Device Config. */
struct qcom_macos_ufs_config {
    EFI_STATUS (*descriptor)(struct qcom_macos_ufs_config *, BOOLEAN, UINT8, UINT8, UINT8, UINT8 *, UINT32 *);
};

static inline int recovery_ufs_lun0(const struct boot_log_partition *target) {
    const EFI_DEVICE_PATH_PROTOCOL *node = target->path;
    const UINTN vendor = sizeof(*node) + sizeof(EFI_GUID);
    if (!node || target->hd || target->parent_bytes < vendor || node->Type != 1 ||
        node->SubType != 4 || dp_node_len(node) != vendor) return 0;
    if (target->parent_bytes == vendor) return boot_log_ufs_vendor(node, 0);
    if (target->parent_bytes != vendor + 6 || !boot_log_ufs_vendor(node, 1)) return 0;
    node = dp_next_node(node);
    const UINT8 *address = (const UINT8 *)(node + 1);
    return node->Type == 3 && node->SubType == 0x19 && dp_node_len(node) == 6 &&
           address[0] == 0 && address[1] == 0;
}

/* The standard protocol can live on the parent of a UFS(0,0) node.
 * Never use an arbitrary controller from the handle database. */
static inline struct qcom_macos_ufs_config *recovery_ufs_config(EFI_BOOT_SERVICES *bs,
                                                        const struct boot_log_partition *target) {
    EFI_GUID guid = {0xb81bfab0, 0x0eb3, 0x4cf9, {0x84,0x65,0x7f,0xa9,0x86,0x36,0x16,0x64}};
    struct qcom_macos_ufs_config *config = NULL;
    if (!bs->HandleProtocol(target->handle, &guid, (void **)&config)) return config;
    if (target->parent_bytes != sizeof(EFI_DEVICE_PATH_PROTOCOL) + sizeof(EFI_GUID) + 6) return NULL;
    EFI_HANDLE *handles = NULL, match = NULL;
    UINTN count = 0;
    if (bs->LocateHandleBuffer(ByProtocol, &guid, NULL, &count, &handles)) return NULL;
    for (UINTN i = 0; i < count; ++i) {
        struct boot_log_partition parent;
        if (!boot_log_device(bs, handles[i], &parent) || parent.hd ||
            parent.parent_bytes + 6 != target->parent_bytes ||
            !boot_log_equal(parent.path, target->path, parent.parent_bytes)) continue;
        if (match) {
            match = NULL;
            break;
        }
        match = handles[i];
    }
    if (handles) bs->FreePool(handles);
    if (!match || bs->HandleProtocol(match, &guid, (void **)&config)) return NULL;
    return config;
}

static inline int recovery_serial_digest(const UINT8 *payload, UINT32 length, UINT8 digest[32]) {
    if (!length || length > 253) return 0;
    UINT32 i = 0;
    while (i < length && !payload[i]) ++i;
    if (i == length) return 0;
    nvme_digest(payload, length, digest);
    return 1;
}

static inline EFI_STATUS recovery_ufs_identify(EFI_BOOT_SERVICES *bs, const struct boot_log_partition *target,
                                              UINT8 digest[32], CHAR16 model[41]) {
    struct qcom_macos_ufs_config *config = recovery_ufs_config(bs, target);
    __builtin_memcpy(model, u"UFS LUN 0", sizeof(u"UFS LUN 0"));
    if (config && config->descriptor) {
        UINT8 bytes[255] = {0};
        UINT32 length = sizeof(bytes);
        if (config->descriptor(config, TRUE, 0, 0, 0, bytes, &length) || length < 23 ||
            length > sizeof(bytes) || bytes[0] < 23 || bytes[0] > length ||
            bytes[1] || !bytes[0x16]) return EFI_DEVICE_ERROR;
        const UINT8 index = bytes[0x16];
        length = sizeof(bytes);
        EFI_STATUS status = config->descriptor(config, TRUE, 5, index, 0, bytes, &length);
        int ok = !status && length <= sizeof(bytes) && length >= 3 && bytes[0] <= length &&
                 bytes[0] > 2 && bytes[1] == 5 &&
                 recovery_serial_digest(bytes + 2, bytes[0] - 2, digest);
        nvme_probe_clear(bytes, sizeof(bytes));
        return ok ? EFI_SUCCESS : EFI_DEVICE_ERROR;
    }
    EFI_GUID guid = {0x85c1f7d2, 0xbce6, 0x4f31, {0x8f,0x4d,0xd3,0x7e,0x03,0xd0,0x5e,0xaa}};
    struct radxa_q8b_card_protocol *card = NULL;
    if (bs->HandleProtocol(target->handle, &guid, (void **)&card) || !card || !card->get)
        return EFI_UNSUPPORTED;
    struct radxa_q8b_card_info info = {0};
    EFI_STATUS result = card->get(card, &info);
    if (!result) {
        UINT32 length = info.serial_bytes;
        const UINT8 *payload = info.serial;
        /* Some implementations return the complete UFS string descriptor. */
        if (length > 2 && payload[0] == length && payload[1] == 5) {
            payload += 2;
            length -= 2;
        }
        if (!boot_log_equal(info.type, "UFS", 3) || info.serial_bytes > sizeof(info.serial) ||
            !recovery_serial_digest(payload, length, digest)) result = EFI_UNSUPPORTED;
        else {
            unsigned n = 0;
            while (n < 24 && info.inquiry[n] >= ' ' && info.inquiry[n] <= '~') {
                model[n] = info.inquiry[n];
                ++n;
            }
            if (n) model[n] = 0;
        }
    }
    nvme_probe_clear((UINT8 *)&info, sizeof(info));
    return result;
}

#endif
