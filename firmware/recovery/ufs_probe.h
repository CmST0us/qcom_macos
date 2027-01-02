#ifndef QCOM_MACOS_RECOVERY_UFS_PROBE_H
#define QCOM_MACOS_RECOVERY_UFS_PROBE_H

#include "../fastboot/fb_uefi_ext.h"

/* Inventory only. A public LU GUID or UFS node is a clue about a path,
 * never proof that this handle belongs to the Q8B on-board controller.
 * No target handle or I/O capability leaves the inventory. */
struct ufs_probe_console {
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *out;
    int failed;
};

static inline void ufs_probe_show(struct ufs_probe_console *console, CHAR16 *text) {
    if (!console->failed && console->out->OutputString(console->out, text) != EFI_SUCCESS)
        console->failed = 1;
}

static inline void ufs_probe_number(struct ufs_probe_console *console, UINT64 value) {
    CHAR16 digits[21];
    CHAR16 *end = digits + 20;
    *end = 0;
    do {
        *--end = '0' + value % 10;
        value /= 10;
    } while (value);
    ufs_probe_show(console, end);
}

enum { UFS_PROBE_UNKNOWN = -1, UFS_PROBE_INCOMPLETE = -2 };

/* edk2-porting/edk2-msm, Silicon/Qualcomm/QcomPkg/QcomPkg.dec,
 * gEfiUfsLU0Guid .. gEfiUfsLU7Guid. Only print constants from this list.
 * The GUID in a packed VenHw node can be unaligned. */
static inline int ufs_probe_vendor(struct ufs_probe_console *console, const UINT8 *guid) {
    static const CHAR16 public_lu[][37] = {
        u"860845c1-be09-4355-8bc1-30d64ff8e63a",
        u"8d90d477-39a3-4a38-ab9e-586ff69ed051",
        u"edf85868-87ec-4f77-9cda-5f10df2fe601",
        u"1ae69024-8aeb-4df8-bc98-0032dbdf5024",
        u"d33f1985-f107-4a85-be38-68dc7ad32cea",
        u"4ba1d05f-088e-483f-a97e-b19b9ccf59b0",
        u"4acf98f6-26fa-44d2-8132-282f2d19a4c5",
        u"8598155f-34de-415c-8b55-843e3322d36f"
    };
    /* EFI stores the first three fields little endian. */
    static const UINT8 order[] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    static const CHAR16 hex[] = u"0123456789abcdef";
    for (UINTN lun = 0; lun < sizeof(public_lu) / sizeof(public_lu[0]); ++lun) {
        const CHAR16 *digit = public_lu[lun];
        UINTN i = 0;
        for (; i < sizeof(order); ++i) {
            if (*digit == '-') ++digit;
            UINT8 byte = guid[order[i]];
            if (digit[0] != hex[byte >> 4] || digit[1] != hex[byte & 15]) break;
            digit += 2;
        }
        if (i == sizeof(order)) {
            ufs_probe_show(console, u" guid=");
            ufs_probe_show(console, (CHAR16 *)public_lu[lun]);
            return (int)lun;
        }
    }
    return UFS_PROBE_UNKNOWN;
}

/* UEFI 2.11 Tables 10.42 and 10.6. Print type.subtype in decimal.
 * Reject partial or multiple instances, a second transport, and conflicting
 * or non-terminal hints. Never stringify a path or dump a node payload. */
static inline int ufs_probe_path(struct ufs_probe_console *console,
                                 const EFI_DEVICE_PATH_PROTOCOL *node, UINTN remaining) {
    int lun = UFS_PROBE_UNKNOWN;
    int ambiguous = 0, other_transport = 0;
    for (UINTN index = 0; node && remaining >= sizeof(*node); ++index) {
        UINT16 length = dp_node_len(node);
        if (node->Type == END_DEVICE_PATH_TYPE) {
            if (!index || node->SubType != 0xff || length != sizeof(*node) ||
                ambiguous || (lun >= 0 && other_transport)) return UFS_PROBE_INCOMPLETE;
            return lun;
        }
        if (length < sizeof(*node) || length > remaining - sizeof(*node)) return UFS_PROBE_INCOMPLETE;
        if (index) ufs_probe_show(console, u"/");
        ufs_probe_number(console, node->Type);
        ufs_probe_show(console, u".");
        ufs_probe_number(console, node->SubType);
        if (node->Type == MEDIA_DEVICE_PATH || console->failed) return UFS_PROBE_INCOMPLETE;
        if (lun >= 0) ambiguous = 1;
        const UINT8 *payload = (const UINT8 *)(node + 1);
        int hint = UFS_PROBE_UNKNOWN;
        if (node->Type == 1 && node->SubType == 4) {
            if (length < sizeof(*node) + sizeof(EFI_GUID)) return UFS_PROBE_INCOMPLETE;
            hint = ufs_probe_vendor(console, payload);
            if (hint >= 0 && length != sizeof(*node) + sizeof(EFI_GUID)) ambiguous = 1;
        } else if (node->Type == 3 && node->SubType == 0x19) {
            if (length != 6) return UFS_PROBE_INCOMPLETE;
            if (payload[0] != 0) ambiguous = 1;
            hint = payload[1];
        } else if (node->Type == 3) {
            other_transport = 1;
        }
        if (hint >= 0) {
            lun = hint;
            ufs_probe_show(console, u" LUN=");
            ufs_probe_number(console, lun);
        }
        remaining -= length;
        node = dp_next_node(node);
    }
    return UFS_PROBE_INCOMPLETE;
}

static inline int ufs_probe_disk(struct ufs_probe_console *console, EFI_BOOT_SERVICES *bs,
                                 EFI_HANDLE handle) {
    EFI_BLOCK_IO_PROTOCOL *io = NULL;
    if (!handle || bs->HandleProtocol(handle, (EFI_GUID *)&gEfiBlockIoProtocolGuid,
                                      (void **)&io) != EFI_SUCCESS || !io || !io->Media)
        return UFS_PROBE_INCOMPLETE;
    const EFI_BLOCK_IO_MEDIA *media = io->Media;
    if (media->LogicalPartition || !media->MediaPresent) return UFS_PROBE_UNKNOWN;

    /* LastBlock is inclusive. Check both addition and byte capacity before
     * displaying the unrounded count. Size never selects a LUN. */
    const UINT32 size = media->BlockSize;
    const UINT64 last = media->LastBlock;
    int valid = size && last < UINT64_MAX / size;
    ufs_probe_show(console, u"blocks=");
    if (valid) ufs_probe_number(console, last + 1);
    else ufs_probe_show(console, u"?");
    ufs_probe_show(console, u" block_size=");
    ufs_probe_number(console, size);
    ufs_probe_show(console, u" nodes=");
    EFI_DEVICE_PATH_PROTOCOL *path = NULL;
    int lun = UFS_PROBE_INCOMPLETE;
    if (bs->HandleProtocol(handle, (EFI_GUID *)&gEfiDevicePathProtocolGuid,
                           (void **)&path) == EFI_SUCCESS && path)
        lun = ufs_probe_path(console, path, 4096);
    if (lun < 0) ufs_probe_show(console, u" LUN=?");
    ufs_probe_show(console, u"\r\n");
    return valid ? lun : UFS_PROBE_INCOMPLETE;
}

/* EFI_SUCCESS means the diagnostic ran. The count covers visible markers
 * on present whole disks only, including read-only disks of any capacity.
 * An incomplete scan must never report a unique marker. */
static inline EFI_STATUS radxa_q8b_ufs_probe_console(EFI_SYSTEM_TABLE *system) {
    if (!system || !system->ConOut || !system->ConOut->OutputString) return EFI_INVALID_PARAMETER;
    EFI_BOOT_SERVICES *bs = system->BootServices;
    if (!bs || !bs->LocateHandleBuffer || !bs->HandleProtocol || !bs->FreePool)
        return EFI_INVALID_PARAMETER;
    struct ufs_probe_console console = {system->ConOut, 0};
    EFI_HANDLE *handles = NULL;
    UINTN count = 0, hints = 0;
    EFI_STATUS status = bs->LocateHandleBuffer(ByProtocol, (EFI_GUID *)&gEfiBlockIoProtocolGuid,
                                               NULL, &count, &handles);
    int complete = status == EFI_SUCCESS && handles && count;
    if (complete) {
        for (UINTN i = 0; i < count && !console.failed; ++i) {
            int lun = ufs_probe_disk(&console, bs, handles[i]);
            if (lun == UFS_PROBE_INCOMPLETE) complete = 0;
            if (lun == 0) ++hints;
        }
    }
    if (handles && bs->FreePool(handles) != EFI_SUCCESS) complete = 0;
    ufs_probe_show(&console, u"LUN0-hints=");
    ufs_probe_number(&console, hints);
    ufs_probe_show(&console, u" unique-hint=");
    CHAR16 *unique = hints == 1 ? u"yes" : u"no";
    ufs_probe_show(&console, complete ? unique : u"?");
    ufs_probe_show(&console, u"\r\n");
    if (EFI_ERROR(status)) return status;
    return complete && !console.failed ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

#endif
