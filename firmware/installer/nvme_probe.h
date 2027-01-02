#ifndef QCOM_MACOS_NVME_PROBE_H
#define QCOM_MACOS_NVME_PROBE_H

#include "../loader/boot_log_reader.h"

/* UEFI NVM Express Pass Thru, native AArch64 layout. See EDK II
 * MdePkg/Include/Protocol/NvmExpressPassthru.h (BSD-2-Clause-Patent). */
static const EFI_GUID gEfiNvmExpressPassThruProtocolGuid = {
    0x52c78312, 0x8edc, 0x4233, {0x98, 0xf2, 0x1a, 0x1a, 0xa5, 0xe3, 0x88, 0xa5}
};

typedef struct {
    UINT32 Attributes, IoAlign, NvmeVersion;
} EFI_NVM_EXPRESS_PASS_THRU_MODE;

typedef struct {
    struct {
        UINT32 Opcode : 8;
        UINT32 FusedOperation : 2;
        UINT32 Reserved : 22;
    } Cdw0;
    UINT8 Flags;
    UINT32 Nsid, Cdw2, Cdw3, Cdw10, Cdw11, Cdw12, Cdw13, Cdw14, Cdw15;
} EFI_NVM_EXPRESS_COMMAND;

typedef struct {
    UINT32 DW0, DW1, DW2, DW3;
} EFI_NVM_EXPRESS_COMPLETION;

typedef struct {
    UINT64 CommandTimeout;
    void *TransferBuffer;
    UINT32 TransferLength;
    void *MetadataBuffer;
    UINT32 MetadataLength;
    UINT8 QueueType;
    EFI_NVM_EXPRESS_COMMAND *NvmeCmd;
    EFI_NVM_EXPRESS_COMPLETION *NvmeCompletion;
} EFI_NVM_EXPRESS_PASS_THRU_COMMAND_PACKET;

typedef struct _EFI_NVM_EXPRESS_PASS_THRU_PROTOCOL EFI_NVM_EXPRESS_PASS_THRU_PROTOCOL;
struct _EFI_NVM_EXPRESS_PASS_THRU_PROTOCOL {
    EFI_NVM_EXPRESS_PASS_THRU_MODE *Mode;
    EFI_STATUS (*PassThru)(EFI_NVM_EXPRESS_PASS_THRU_PROTOCOL *, UINT32,
                           EFI_NVM_EXPRESS_PASS_THRU_COMMAND_PACKET *, EFI_EVENT);
    void *GetNextNamespace, *BuildDevicePath, *GetNamespace;
};

_Static_assert(sizeof(EFI_NVM_EXPRESS_PASS_THRU_MODE) == 12 &&
               offsetof(EFI_NVM_EXPRESS_PASS_THRU_PROTOCOL, PassThru) == 8 &&
               sizeof(EFI_NVM_EXPRESS_PASS_THRU_PROTOCOL) == 40, "NVMe protocol ABI");
_Static_assert(sizeof(EFI_NVM_EXPRESS_COMMAND) == 44 &&
               offsetof(EFI_NVM_EXPRESS_COMMAND, Flags) == 4 &&
               offsetof(EFI_NVM_EXPRESS_COMMAND, Nsid) == 8 &&
               offsetof(EFI_NVM_EXPRESS_COMMAND, Cdw10) == 20 &&
               sizeof(EFI_NVM_EXPRESS_COMPLETION) == 16, "NVMe command ABI");
_Static_assert(sizeof(EFI_NVM_EXPRESS_PASS_THRU_COMMAND_PACKET) == 56 &&
               offsetof(EFI_NVM_EXPRESS_PASS_THRU_COMMAND_PACKET, QueueType) == 36 &&
               offsetof(EFI_NVM_EXPRESS_PASS_THRU_COMMAND_PACKET, NvmeCmd) == 40 &&
               offsetof(EFI_NVM_EXPRESS_PASS_THRU_COMMAND_PACKET, NvmeCompletion) == 48,
               "NVMe packet ABI");

/* parent_bytes on a whole disk includes the namespace but excludes End.
 * Walk node boundaries before stripping the single terminal namespace. */
static inline UINTN nvme_probe_prefix(const struct boot_log_partition *disk) {
    const EFI_DEVICE_PATH_PROTOCOL *node = disk->path;
    if (!node || disk->hd || disk->parent_bytes > 4096 - sizeof(*node)) return 0;
    UINTN offset = 0;
    while (disk->parent_bytes - offset >= sizeof(*node)) {
        UINT16 length = dp_node_len(node);
        if (length < sizeof(*node) || length > disk->parent_bytes - offset ||
            node->Type == END_DEVICE_PATH_TYPE || node->Type == MEDIA_DEVICE_PATH ||
            (node->Type == 3 && node->SubType == 0x19)) return 0;
        if (node->Type == 3 && node->SubType == 0x17) {
            if (!offset || length != 16 || offset + length != disk->parent_bytes) return 0;
            UINT32 nsid;
            __builtin_memcpy(&nsid, node + 1, sizeof(nsid));
            const EFI_DEVICE_PATH_PROTOCOL *end = dp_next_node(node);
            if (!nsid || nsid == UINT32_MAX || end->Type != END_DEVICE_PATH_TYPE ||
                end->SubType != 0xff || dp_node_len(end) != sizeof(*end)) return 0;
            return offset;
        }
        offset += length;
        node = dp_next_node(node);
    }
    return 0;
}

/* On Q8B firmware 260818 the namespace has an extra VenHw node while
 * the pass-through controller starts at PcieRoot(2). Recognize only that
 * wrapper and the verified J3 topology, then compare every PCI hop. */
static const EFI_GUID qcom_macos_nvme_wrapper = {
    0xbb078666, 0xc0ad, 0x411e, {0x98, 0x18, 0x3a, 0xc5, 0xe7, 0x68, 0x0b, 0x47}
};

static inline int nvme_probe_parent(const struct boot_log_partition *disk, UINTN prefix,
                                    const struct boot_log_partition *controller) {
    if (controller->parent_bytes == prefix)
        return boot_log_equal(controller->path, disk->path, prefix);
    const EFI_DEVICE_PATH_PROTOCOL *node = disk->path;
    const UINTN wrapper = sizeof(*node) + sizeof(qcom_macos_nvme_wrapper);
    if (prefix <= wrapper || controller->parent_bytes != prefix - wrapper ||
        node->Type != 1 || node->SubType != 4 || dp_node_len(node) != wrapper ||
        !boot_log_equal(node + 1, &qcom_macos_nvme_wrapper, sizeof(qcom_macos_nvme_wrapper))) return 0;
    const EFI_DEVICE_PATH_PROTOCOL *ns = (const void *)((const UINT8 *)node + prefix);
    return boot_log_j3(node, ns) &&
           boot_log_equal(controller->path, dp_next_node(node), controller->parent_bytes);
}

/* Resolve uniqueness before opening a pass-through interface. NSIDs are
 * local to a controller and can coincide on completely different disks. */
static inline EFI_STATUS nvme_probe_match(EFI_BOOT_SERVICES *bs, const struct boot_log_partition *disk,
                                          EFI_NVM_EXPRESS_PASS_THRU_PROTOCOL **pass) {
    UINTN prefix = nvme_probe_prefix(disk);
    if (!prefix) return EFI_UNSUPPORTED;
    EFI_GUID *guid = (EFI_GUID *)&gEfiNvmExpressPassThruProtocolGuid;
    EFI_HANDLE *handles = NULL, match = NULL;
    UINTN count = 0;
    EFI_STATUS status = bs->LocateHandleBuffer(ByProtocol, guid, NULL, &count, &handles);
    if (status == EFI_SUCCESS && handles) {
        for (UINTN i = 0; i < count; ++i) {
            struct boot_log_partition controller;
            if (!handles[i] || !boot_log_device(bs, handles[i], &controller) || controller.hd ||
                !nvme_probe_parent(disk, prefix, &controller))
                continue;
            if (match) {
                status = EFI_UNSUPPORTED;
                break;
            }
            match = handles[i];
        }
    }
    if (handles) bs->FreePool(handles);
    if (status != EFI_SUCCESS) return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
    if (!match) return EFI_NOT_FOUND;
    status = bs->HandleProtocol(match, guid, (void **)pass);
    if (status != EFI_SUCCESS) return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
    if (!*pass || !(*pass)->Mode || !(*pass)->PassThru) return EFI_UNSUPPORTED;
    return EFI_SUCCESS;
}

enum { NVME_PROBE_IDENTIFY_BYTES = 4096, NVME_PROBE_SMART_BYTES = 512 };

static inline void nvme_probe_clear(volatile UINT8 *buffer, UINTN bytes) {
    for (UINTN i = 0; i < bytes; ++i) buffer[i] = 0;
}

/* Only Identify Controller (CNS 1) and the controller-wide SMART log
 * (LID 02h, zero-based dword count) are permitted on the admin queue. */
static inline EFI_STATUS nvme_probe_read(EFI_NVM_EXPRESS_PASS_THRU_PROTOCOL *pass,
                                         UINT8 *buffer, int smart) {
    const UINT32 bytes = smart ? NVME_PROBE_SMART_BYTES : NVME_PROBE_IDENTIFY_BYTES;
    EFI_NVM_EXPRESS_COMMAND command = {
        .Cdw0.Opcode = smart ? 0x02 : 0x06,
        .Flags = 0x04, /* CDW10_VALID */
        .Nsid = smart ? UINT32_MAX : 0,
        .Cdw10 = smart ? ((NVME_PROBE_SMART_BYTES / 4 - 1) << 16) | 0x02 : 1
    };
    EFI_NVM_EXPRESS_COMPLETION completion = {.DW3 = UINT32_MAX};
    EFI_NVM_EXPRESS_PASS_THRU_COMMAND_PACKET packet = {
        .CommandTimeout = 5 * 10000000ULL, /* 100 ns units */
        .TransferBuffer = buffer, .TransferLength = bytes, .QueueType = 0,
        .NvmeCmd = &command, .NvmeCompletion = &completion
    };
    EFI_STATUS status = pass->PassThru(pass, command.Nsid, &packet, NULL);
    if (EFI_ERROR(status)) return status;
    /* DW3[27:17] is SCT:SC. The phase tag and command ID vary on success. */
    if (status != EFI_SUCCESS || packet.TransferBuffer != buffer || packet.TransferLength != bytes ||
        packet.NvmeCompletion != &completion || ((completion.DW3 >> 17) & 0x7ff))
        return EFI_DEVICE_ERROR;
    return EFI_SUCCESS;
}

/* Keep the 20-byte SN, including its padding, only in the caller's fingerprint
 * input. Clear the DMA copy even after a partial or failed Identify. */
static inline EFI_STATUS nvme_probe_info(EFI_BOOT_SERVICES *bs, const struct boot_log_partition *disk,
                                         UINT8 serial[20], UINT16 *kelvin, CHAR16 *model) {
    if (serial) nvme_probe_clear(serial, 20);
    if (kelvin) *kelvin = 0;
    if (model) *model = 0;
    if (!bs || !disk || !serial || !kelvin || !bs->LocateHandleBuffer || !bs->HandleProtocol ||
        !bs->AllocatePool || !bs->FreePool) return EFI_INVALID_PARAMETER;

    EFI_NVM_EXPRESS_PASS_THRU_PROTOCOL *pass = NULL;
    EFI_STATUS status = nvme_probe_match(bs, disk, &pass);
    if (status != EFI_SUCCESS) return status;
    void *pool = NULL, *aligned = NULL;
    status = qcom_macos_io_buffer(bs, NVME_PROBE_IDENTIFY_BYTES, pass->Mode->IoAlign, &pool, &aligned);
    if (status != EFI_SUCCESS) return status;

    UINT8 *data = aligned;
    nvme_probe_clear(data, NVME_PROBE_IDENTIFY_BYTES);
    status = nvme_probe_read(pass, data, 0);
    if (status == EFI_SUCCESS) {
        const UINT8 *sn = data + 4;
        UINTN i = 0;
        while (i < 20 && (sn[i] <= ' ' || sn[i] >= 0x7f)) ++i;
        if (i == 20) status = EFI_DEVICE_ERROR;
        else {
            __builtin_memcpy(serial, sn, 20);
            if (model) {
                UINTN count = 40;
                while (count && data[24 + count - 1] <= ' ') --count;
                for (UINTN j = 0; j < count; ++j) {
                    UINT8 c = data[24 + j];
                    model[j] = c >= ' ' && c <= '~' ? c : '?';
                }
                model[count] = 0;
            }
        }
    }
    nvme_probe_clear(data, NVME_PROBE_IDENTIFY_BYTES);
    if (status == EFI_SUCCESS && nvme_probe_read(pass, data, 1) == EFI_SUCCESS) {
        UINT16 temperature = (UINT16)data[1] | ((UINT16)data[2] << 8);
        if (temperature != UINT16_MAX) *kelvin = temperature;
    }
    bs->FreePool(pool);
    return status;
}

static inline EFI_STATUS nvme_probe_controller(EFI_BOOT_SERVICES *bs, const struct boot_log_partition *disk,
                                               UINT8 serial[20], UINT16 *kelvin) {
    return nvme_probe_info(bs, disk, serial, kelvin, NULL);
}

#endif
