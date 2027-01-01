// SPDX-License-Identifier: MIT
#pragma once

#include "../probe/uefi.h"

/* A console splitter can expose SimplePointer without a mouse driver behind
 * it. Use only unclaimed USB HID boot mice, never keyboards, hubs or disks.
 * Synchronous requests avoid callbacks into an unloaded EFI application. */
struct menu_usb_request {
    UINT8 type, request;
    UINT16 value, index, length;
};

struct menu_usb_interface {
    UINT8 length, type, number, alternate, endpoints, class_id, subclass, protocol, name;
};
_Static_assert(sizeof(struct menu_usb_request) == 8, "USB SETUP packet");
_Static_assert(sizeof(struct menu_usb_interface) == 9, "USB interface descriptor");
enum { MOUSE_GET_REPORT = 1, MOUSE_GET_PROTOCOL = 3, MOUSE_SET_PROTOCOL = 11 };
enum { MOUSE_DATA_IN = 0, MOUSE_NO_DATA = 2 };

struct menu_usb_io {
    EFI_STATUS (*control)(struct menu_usb_io *, struct menu_usb_request *, UINT32, UINT32,
                          void *, UINTN, UINT32 *);
    void *bulk, *async_interrupt, *sync_interrupt, *isochronous, *async_isochronous;
    void *device_descriptor, *config_descriptor;
    EFI_STATUS (*interface_descriptor)(struct menu_usb_io *, struct menu_usb_interface *);
};

struct menu_usb_owner {
    EFI_HANDLE agent, controller;
    UINT32 attributes, count;
};
typedef EFI_STATUS (*menu_usb_owners)(EFI_HANDLE, EFI_GUID *, struct menu_usb_owner **, UINTN *);

struct menu_usb_mouse {
    EFI_BOOT_SERVICES *bs;
    EFI_HANDLE handle;
    struct menu_usb_io *io;
    UINT8 number, original, left, await_release;
};

static int mouse_control(struct menu_usb_mouse *mouse, UINT8 command, UINT16 value, UINT8 *data, UINT16 length) {
    struct menu_usb_io *io = NULL;
    if (mouse->bs->HandleProtocol(mouse->handle, (EFI_GUID *)&gEfiUsbIoProtocolGuid,
                                  (void **)&io) != EFI_SUCCESS || io != mouse->io) return 0;
    struct menu_usb_request request = {
        .type = length ? 0xa1 : 0x21, .request = command,
        .value = value, .index = mouse->number, .length = length
    };
    UINT32 transfer = 0;
    UINT32 direction = length ? MOUSE_DATA_IN : MOUSE_NO_DATA;
    return !io->control(io, &request, direction, 50, data, length, &transfer) && !transfer;
}

static void mouse_release(struct menu_usb_mouse *mouse) {
    if (mouse->io && mouse->original == 1)
        (void)mouse_control(mouse, MOUSE_SET_PROTOCOL, 1, NULL, 0);
    *mouse = (struct menu_usb_mouse){0};
}

static int mouse_unclaimed(EFI_BOOT_SERVICES *bs, EFI_HANDLE handle) {
    menu_usb_owners owners = (menu_usb_owners)bs->OpenProtocolInformation;
    struct menu_usb_owner *entries = NULL;
    UINTN count = 0;
    if (owners(handle, (EFI_GUID *)&gEfiUsbIoProtocolGuid, &entries, &count) ||
        (count && !entries)) return 0;
    int available = 1;
    for (UINTN i = 0; i < count; ++i) {
        /* EFI_OPEN_PROTOCOL_BY_DRIVER or EFI_OPEN_PROTOCOL_EXCLUSIVE. */
        if (entries[i].attributes & (0x10 | 0x20)) available = 0;
    }
    if (entries) bs->FreePool(entries);
    return available;
}

static int mouse_report(struct menu_usb_mouse *mouse, UINT8 report[3]) {
    /* GET_REPORT, Input, ID 0. Boot protocol defines buttons and signed X/Y. */
    report[0] = 0xff;
    report[1] = report[2] = 0;
    return mouse_control(mouse, MOUSE_GET_REPORT, 0x100, report, 3) && !(report[0] & 0xf8);
}

static void mouse_discover(struct menu_usb_mouse *mouse, EFI_BOOT_SERVICES *bs) {
    if (!bs->LocateHandleBuffer || !bs->HandleProtocol || !bs->OpenProtocolInformation ||
        !bs->Stall || !bs->FreePool) return;
    EFI_HANDLE *handles = NULL;
    UINTN count = 0;
    if (bs->LocateHandleBuffer(ByProtocol, (EFI_GUID *)&gEfiUsbIoProtocolGuid, NULL,
                               &count, &handles) || !handles) return;
    for (UINTN i = 0; i < count; ++i) {
        struct menu_usb_io *io = NULL;
        struct menu_usb_interface desc = {0};
        if (bs->HandleProtocol(handles[i], (EFI_GUID *)&gEfiUsbIoProtocolGuid, (void **)&io) ||
            !io || !io->control || !io->interface_descriptor || io->interface_descriptor(io, &desc) ||
            desc.length != sizeof(desc) || desc.type != 4 || !desc.endpoints ||
            desc.class_id != 3 || desc.subclass != 1 || desc.protocol != 2 ||
            !mouse_unclaimed(bs, handles[i])) continue;
        struct menu_usb_mouse candidate = {.bs = bs, .handle = handles[i], .io = io, .number = desc.number};
        if (!mouse_control(&candidate, MOUSE_GET_PROTOCOL, 0, &candidate.original, 1) ||
            candidate.original > 1) continue;
        if (candidate.original && !mouse_control(&candidate, MOUSE_SET_PROTOCOL, 0, NULL, 0)) continue;
        UINT8 report[3];
        if (!mouse_report(&candidate, report)) {
            mouse_release(&candidate);
            continue;
        }
        /* Discard a click that began before the menu was visible. */
        candidate.await_release = report[0] & 1;
        *mouse = candidate;
        break;
    }
    bs->FreePool(handles);
}
