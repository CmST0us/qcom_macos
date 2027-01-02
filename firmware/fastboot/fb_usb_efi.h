#ifndef QCOM_MACOS_FB_USB_EFI_H
#define QCOM_MACOS_FB_USB_EFI_H

#include "../probe/uefi.h"
#include "fb_proto.h"

/*
 * Serve one initialized fb_ctx_t at a time, with Boot Services active.
 * For RAM installation set ops.download_limit to 8 MiB and supply the
 * static buffer via ops.alloc_download. ops.free_download may be NULL.
 * Keep installation progress in user across USB connections.
 * Only ops.send is borrowed. A disconnect discards the current download.
 * A pending action on EFI_SUCCESS means the final OKAY completed.
 * A local console exit has no pending action.
 */
EFI_STATUS fb_usb_serve(EFI_SYSTEM_TABLE *system, fb_ctx_t *fb);

#endif
