#ifndef QCOM_MACOS_RECOVERY_MENU_GRAPHICS_H
#define QCOM_MACOS_RECOVERY_MENU_GRAPHICS_H

#include "menu_efi.h"
#include "menu_font.h"
#include "menu_usb_mouse.h"

/* All layout and hit testing use the same grid. Only the final transfer and
 * the cursor use physical pixels. Keep the firmware's current video mode. */
enum { GRID_WIDTH = 320, GRID_HEIGHT = 240, CURSOR_WIDTH = 9, CURSOR_HEIGHT = 12 };
enum {
    BACKGROUND = 0x0d1623, PANEL = 0x18283b, KEYCAP = 0x293e55,
    INK = 0xf4f8ff, MUTED = 0xadc2d9, ACCENT = 0x6ae4cc,
    CAUTION = 0xffcc79, DANGER = 0xff968a
};

struct menu_button {
    int x, y, w, h, key;
};

struct menu_graphics {
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop;
    struct menu_pointer *mouse;
    struct menu_absolute *tablet;
    struct menu_usb_mouse usb;
    UINT32 *pixels;
    int width, height, scale, left, top, columns;
    int x, y, positioned, pressed;
    void *held;
    struct menu_button buttons[40];  /* 36 alphanumerics, '.', Backspace, Esc, Enter. */
    unsigned count;
};

static int smaller(int a, int b) {
    return a < b ? a : b;
}

static void *console_protocol(EFI_BOOT_SERVICES *bs, EFI_HANDLE handle, const EFI_GUID *guid) {
    void *interface = NULL;
    if (handle && bs->HandleProtocol &&
        bs->HandleProtocol(handle, (EFI_GUID *)guid, &interface) == EFI_SUCCESS && interface)
        return interface;
    if (bs->LocateProtocol && bs->LocateProtocol((EFI_GUID *)guid, NULL, &interface) == EFI_SUCCESS)
        return interface;
    return NULL;
}

static void graphics_open(struct menu_graphics *g, EFI_SYSTEM_TABLE *system) {
    EFI_BOOT_SERVICES *bs = system->BootServices;
    if (!bs || !bs->AllocatePool || !bs->FreePool) return;
    g->gop = console_protocol(bs, system->ConsoleOutHandle, &gEfiGraphicsOutputProtocolGuid);
    if (!g->gop || !g->gop->Mode || !g->gop->Mode->Info) return;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = g->gop->Mode->Info;
    UINT32 width = info->HorizontalResolution, height = info->VerticalResolution;
    if (width < GRID_WIDTH || height < GRID_HEIGHT || width > 8192 || height > 8192 ||
        width * height > 16 * 1024 * 1024) return;
    g->width = width;
    g->height = height;
    g->scale = smaller(width / GRID_WIDTH, height / GRID_HEIGHT);
    g->columns = smaller(width / g->scale, 432);
    g->left = (g->width - g->scale * g->columns) / 2;
    g->top = (g->height - g->scale * GRID_HEIGHT) / 2;
    g->x = width / 2;
    g->y = height / 2;

    UINTN cursor = CURSOR_WIDTH * CURSOR_HEIGHT * g->scale * g->scale;
    void *buffer = NULL;
    if (bs->AllocatePool(EfiLoaderData, (width * height + cursor) * sizeof(UINT32), &buffer)
        != EFI_SUCCESS || !buffer) return;
    g->pixels = buffer;
    g->mouse = console_protocol(bs, system->ConsoleInHandle, &menu_pointer_guid);
    if (g->mouse && !g->mouse->get_state) g->mouse = NULL;
    g->tablet = console_protocol(bs, system->ConsoleInHandle, &menu_absolute_guid);
    if (g->tablet && (!g->tablet->get_state || !g->tablet->mode ||
                      g->tablet->mode->max_x <= g->tablet->mode->min_x ||
                      g->tablet->mode->max_y <= g->tablet->mode->min_y))
        g->tablet = NULL;
    mouse_discover(&g->usb, bs);
}

static void graphics_close(struct menu_graphics *g, EFI_BOOT_SERVICES *bs) {
    mouse_release(&g->usb);
    if (g->pixels) bs->FreePool(g->pixels);
    g->pixels = NULL;
    g->mouse = NULL;
    g->tablet = NULL;
}

static int transfer_pixels(struct menu_graphics *g, int x, int y, int w, int h, UINT32 *src, int pitch) {
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *mode = g->gop->Mode;
    if (!mode || !mode->Info || mode->Info->HorizontalResolution != (UINT32)g->width ||
        mode->Info->VerticalResolution != (UINT32)g->height) return 0;
    menu_blt blt = g->gop->Blt;
    if (blt) {
        EFI_STATUS status = blt(g->gop, src, MENU_BLT_BUFFER_TO_VIDEO, 0, 0, x, y, w, h,
                                pitch * sizeof(UINT32));
        if (status != EFI_UNSUPPORTED) return status == EFI_SUCCESS;
    }

    /* Some vendor GOPs expose only a linear RGB/BGR framebuffer. Check the
     * entire padded stride before accessing it, and never write the padding. */
    UINTN stride = mode->Info->PixelsPerScanLine;
    if (mode->Info->PixelFormat > 1 || !mode->FrameBufferBase || (mode->FrameBufferBase & 3) ||
        stride < (UINTN)g->width || stride * g->height > mode->FrameBufferSize / sizeof(UINT32) ||
        mode->FrameBufferBase > UINT64_MAX - mode->FrameBufferSize) return 0;
    volatile UINT32 *fb = (volatile UINT32 *)(uintptr_t)mode->FrameBufferBase;
    for (int row = 0; row < h; ++row) {
        volatile UINT32 *dest = fb + (y + row) * stride + x;
        for (int col = 0; col < w; ++col) {
            UINT32 pixel = src[row * pitch + col];
            if (!mode->Info->PixelFormat)
                pixel = (pixel >> 16) | (pixel & 0xff00) | ((pixel & 255) << 16);
            dest[col] = pixel;
        }
    }
    return 1;
}

static void begin_frame(struct menu_graphics *g) {
    g->count = 0;
    g->pressed = 0;  /* A press cannot cross a page change. */
    for (int i = 0; i < g->width * g->height; ++i) g->pixels[i] = BACKGROUND;
}

static void rectangle(struct menu_graphics *g, int x, int y, int w, int h, UINT32 color) {
    if (x < 0 || y < 0 || x + w > g->columns || y + h > GRID_HEIGHT) return;
    int left = g->left + x * g->scale;
    int top = g->top + y * g->scale;
    for (int i = 0; i < h * g->scale; ++i) {
        UINT32 *row = g->pixels + (top + i) * g->width + left;
        for (int j = 0; j < w * g->scale; ++j) row[j] = color;
    }
}

static int lettering(struct menu_graphics *g, int x, int y, UINT32 color,
                     const CHAR16 *text, int size, int limit) {
    for (int i = 0; i < limit && text[i] && text[i] >= ' '; ++i) {
        const UINT8 *rows = menu_font[text[i] < 127 ? text[i] : '?'];
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 5; ++c)
                if (rows[r] & (16 >> c))
                    rectangle(g, x + c * size, y + r * size, size, size, color);
        x += 6 * size;
    }
    return x;
}

static int label(struct menu_graphics *g, int x, int y, UINT32 color, const CHAR16 *text) {
    return lettering(g, x, y, color, text, 1, 72);
}

static void button(struct menu_graphics *g, int x, int y, int w, int h, int key, UINT32 color) {
    rectangle(g, x, y, w, h, color);
    if (g->count < sizeof(g->buttons) / sizeof(g->buttons[0]))
        g->buttons[g->count++] = (struct menu_button){x, y, w, h, key};
}

static int hit_test(const struct menu_graphics *g) {
    if (g->x < g->left || g->y < g->top) return 0;
    int x = (g->x - g->left) / g->scale;
    int y = (g->y - g->top) / g->scale;
    for (unsigned i = 0; i < g->count; ++i) {
        const struct menu_button *b = &g->buttons[i];
        if (x >= b->x && x < b->x + b->w && y >= b->y && y < b->y + b->h)
            return b->key;
    }
    return 0;
}

/* Keep the back buffer cursor-free. Moving the pointer restores just the
 * old and new patches, never clearing the console or replaying serial text. */
static int cursor(struct menu_graphics *g, int visible) {
    static const UINT16 outline[CURSOR_HEIGHT] = {
        0x100, 0x180, 0x1c0, 0x1e0, 0x1f0, 0x1f8, 0x1fc, 0x1fe, 0x1f0, 0x1b8, 0x138, 0x018
    };
    static const UINT16 fill[CURSOR_HEIGHT] = {
        0, 0, 0x080, 0x0c0, 0x0e0, 0x0f0, 0x0f8, 0x0c0, 0x0a0, 0x010, 0x010, 0
    };
    int w = smaller(CURSOR_WIDTH * g->scale, g->width - g->x);
    int h = smaller(CURSOR_HEIGHT * g->scale, g->height - g->y);
    UINT32 *base = g->pixels + g->y * g->width + g->x;
    if (!visible) return transfer_pixels(g, g->x, g->y, w, h, base, g->width);
    UINT32 *scratch = g->pixels + g->width * g->height;
    for (int y = 0; y < h; ++y) {
        int row = y / g->scale;
        for (int x = 0; x < w; ++x) {
            int mask = 0x100 >> (x / g->scale);
            UINT32 color = base[y * g->width + x];
            if (outline[row] & mask) color = fill[row] & mask ? 0xffffff : 0x01050b;
            scratch[y * w + x] = color;
        }
    }
    return transfer_pixels(g, g->x, g->y, w, h, scratch, w);
}

static int present(struct menu_graphics *g) {
    return transfer_pixels(g, 0, 0, g->width, g->height, g->pixels, g->width) &&
           (!g->positioned || cursor(g, 1));
}

static int pointer_event(struct menu_graphics *g, void *device, int x, int y, int down) {
    if (g->held && g->held != device) return 0;
    if (!g->positioned || g->x != x || g->y != y) {
        if (g->positioned && !cursor(g, 0)) return -1;
        g->positioned = 1;
        g->x = x;
        g->y = y;
        if (!cursor(g, 1)) return -1;
    }
    int hit = hit_test(g);
    if (down && !g->held) {
        g->held = device;
        g->pressed = hit;
    }
    if (g->pressed != hit) g->pressed = 0;
    if (down) return 0;
    int key = g->pressed;
    g->held = NULL;
    g->pressed = 0;
    return key;
}

static int relative_axis(int start, int32_t delta, int extent, UINT64 resolution) {
    INT64 change = delta;
    if (resolution && resolution <= UINT32_MAX) {
        /* Aim for 120 mm of travel across the display at the reported counts/mm. */
        change = (INT64)delta * extent / (INT64)(resolution * 120);
        if (delta && !change) change = delta < 0 ? -1 : 1;
    }
    INT64 value = start + change;
    if (value < 0) return 0;
    return value < extent ? (int)value : extent - 1;
}

static int absolute_axis(UINT64 value, UINT64 low, UINT64 high, int extent) {
    if (value <= low) return 0;
    if (value >= high) return extent - 1;
    UINT64 offset = value - low, span = high - low;
    while (span > UINT64_MAX / (UINT64)extent) {
        span >>= 1;
        offset >>= 1;
    }
    return (int)(offset * (extent - 1) / span);
}

static int poll_pointer(struct menu_graphics *g) {
    if (g->usb.io) {
        UINT8 report[3];
        if (!mouse_report(&g->usb, report)) {
            if (g->held == &g->usb) {
                g->held = NULL;
                g->pressed = 0;
            }
            mouse_release(&g->usb);
        } else if (g->usb.await_release) {
            g->usb.await_release = report[0] & 1;
        } else {
            int left = report[0] & 1;
            if (left != g->usb.left || report[1] || report[2]) {
                g->usb.left = left;
                int x = relative_axis(g->x, (int8_t)report[1], g->width, 8);
                int y = relative_axis(g->y, (int8_t)report[2], g->height, 8);
                int key = pointer_event(g, &g->usb, x, y, left);
                if (key) return key;
            }
        }
    }
    if (g->mouse) {
        struct menu_pointer_state state = {0};
        EFI_STATUS status = g->mouse->get_state(g->mouse, &state);
        if (status == EFI_SUCCESS) {
            struct menu_pointer_mode *mode = g->mouse->mode;
            int x = relative_axis(g->x, state.x, g->width, mode ? mode->resolution_x : 0);
            int y = relative_axis(g->y, state.y, g->height, mode ? mode->resolution_y : 0);
            int key = pointer_event(g, g->mouse, x, y, state.left);
            if (key) return key;
        } else if (status != EFI_NOT_READY) {
            if (g->held == g->mouse) g->held = NULL;
            g->mouse = NULL;
            g->pressed = 0;
        }
    }
    if (g->tablet) {
        struct menu_absolute_state state = {0};
        EFI_STATUS status = g->tablet->get_state(g->tablet, &state);
        if (status == EFI_SUCCESS) {
            struct menu_absolute_mode *mode = g->tablet->mode;
            int x = absolute_axis(state.x, mode->min_x, mode->max_x, g->width);
            int y = absolute_axis(state.y, mode->min_y, mode->max_y, g->height);
            return pointer_event(g, g->tablet, x, y, state.buttons & 1);
        }
        if (status != EFI_NOT_READY) {
            if (g->held == g->tablet) g->held = NULL;
            g->tablet = NULL;
            g->pressed = 0;
        }
    }
    return 0;
}

#endif
