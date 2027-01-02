#ifndef QCOM_MACOS_RECOVERY_MENU_EFI_H
#define QCOM_MACOS_RECOVERY_MENU_EFI_H

#include "../probe/uefi.h"

/* Local bindings for the UEFI console protocols missing from probe/uefi.h.
 * GOP Blt pixels are B,G,R,reserved regardless of the hardware pixel format. */
enum { MENU_BLT_BUFFER_TO_VIDEO = 2 };
typedef EFI_STATUS (*menu_blt)(EFI_GRAPHICS_OUTPUT_PROTOCOL *, UINT32 *, UINT32,
                               UINTN, UINTN, UINTN, UINTN, UINTN, UINTN, UINTN);

static const EFI_GUID menu_pointer_guid =
    {0x31878c87, 0x0b75, 0x11d5, {0x9a, 0x4f, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d}};
static const EFI_GUID menu_absolute_guid =
    {0x8d59d32b, 0xc655, 0x4ae9, {0x9b, 0x15, 0xf2, 0x59, 0x04, 0x99, 0x2a, 0x43}};

struct menu_pointer_mode {
    UINT64 resolution_x, resolution_y, resolution_z;
    BOOLEAN left, right;
};

struct menu_pointer_state {
    int32_t x, y, z;
    BOOLEAN left, right;
};

struct menu_pointer {
    void *reset;
    EFI_STATUS (*get_state)(struct menu_pointer *, struct menu_pointer_state *);
    EFI_EVENT wait;
    struct menu_pointer_mode *mode;
};

struct menu_absolute_mode {
    UINT64 min_x, min_y, min_z;
    UINT64 max_x, max_y, max_z;
    UINT32 attributes;
};

struct menu_absolute_state {
    UINT64 x, y, z;
    UINT32 buttons;
};

struct menu_absolute {
    void *reset;
    EFI_STATUS (*get_state)(struct menu_absolute *, struct menu_absolute_state *);
    EFI_EVENT wait;
    struct menu_absolute_mode *mode;
};

#endif
