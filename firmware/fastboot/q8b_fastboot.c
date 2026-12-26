#include "fb_storage.h"
#include "fb_tcp.h"
#include "boot_image.h"
#include "boot_payload.h"
#include "../loader/kernel_volume.h"

void *memcpy(void *dst, const void *src, size_t n) {
    UINT8 *d = (UINT8 *)dst;
    const UINT8 *s = (const UINT8 *)src;
    while (n--) *d++ = *s++;
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    UINT8 *d = (UINT8 *)dst;
    while (n--) *d++ = (UINT8)c;
    return dst;
}

static void con_puts(EFI_SYSTEM_TABLE *st, const CHAR16 *s) {
    if (st && st->ConOut && st->ConOut->OutputString) {
        (void)st->ConOut->OutputString(st->ConOut, (CHAR16 *)s);
    }
}

static void con_u8_dec(EFI_SYSTEM_TABLE *st, UINT8 v) {
    CHAR16 buf[4];
    int i = 0;
    if (v >= 100) { buf[i++] = (CHAR16)('0' + v / 100); v %= 100; buf[i++] = (CHAR16)('0' + v / 10); buf[i++] = (CHAR16)('0' + v % 10); }
    else if (v >= 10) { buf[i++] = (CHAR16)('0' + v / 10); buf[i++] = (CHAR16)('0' + v % 10); }
    else { buf[i++] = (CHAR16)('0' + v); }
    buf[i] = 0;
    con_puts(st, buf);
}

typedef struct {
    fb_storage_t *stor;
    fb_tcp_t *tcp;
    EFI_BOOT_SERVICES *bs;
    const uint8_t *kernel;
    struct kernel_volume download;
} fb_app_t;

static int app_send(void *user, const void *data, size_t len) {
    fb_app_t *app = (fb_app_t *)user;
    return fb_tcp_send(app->tcp, data, len);
}

static void *app_alloc(void *user, size_t size) {
    fb_app_t *app = (fb_app_t *)user;
    void *ptr = NULL;
    if (EFI_ERROR(app->bs->AllocatePool(EfiLoaderData, size, &ptr))) return NULL;
    return ptr;
}

static void app_free(void *user, void *ptr, size_t size) {
    (void)size;
    fb_app_t *app = (fb_app_t *)user;
    if (ptr) (void)app->bs->FreePool(ptr);
}

static int app_flash(void *user, const char *target, const uint8_t *data, size_t size,
                     char *err, size_t err_cap) {
    fb_app_t *app = (fb_app_t *)user;
    return fb_storage_flash_target(app->stor, target, data, size, err, err_cap);
}

static int app_erase(void *user, const char *target, char *err, size_t err_cap) {
    fb_app_t *app = (fb_app_t *)user;
    return fb_storage_erase_target(app->stor, target, err, err_cap);
}

static int app_oem(void *user, const char *args, fb_info_fn info, void *info_ctx,
                   char *err, size_t err_cap) {
    fb_app_t *app = (fb_app_t *)user;
    return fb_storage_oem_cmd(app->stor, args, info, info_ctx, err, err_cap);
}

static int app_prepare_boot(void *user, const uint8_t *data, size_t size,
                            fb_info_fn info, void *ctx, char *err, size_t cap) {
    fb_app_t *app = user;
    size_t length;
    if (fb_boot_image(data, size, &app->kernel, &length, err, cap)) return -1;
    if (length > FB_KERNEL_LIMIT || !app->stor->sfs || !app->stor->root) return -1;
    app->download.bs = app->bs;
    app->download.esp = app->stor->sfs;
    app->download.kernel.length = length;
    if (kernel_volume_install(&app->download) != EFI_SUCCESS || !app->download.handle)
        return -1;
    info(ctx, "Booting XNU from RAM");
    return 0;
}

static int app_target_info(void *user, const char *target, const char **out_type, uint64_t *out_size) {
    fb_app_t *app = (fb_app_t *)user;
    return fb_storage_target_info(app->stor, target, out_type, out_size);
}

static void app_list_partitions(void *user, fb_part_emit_fn emit, void *emit_ctx) {
    fb_app_t *app = (fb_app_t *)user;
    fb_storage_list_partitions(app->stor, emit, emit_ctx);
}

EFI_STATUS efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    EFI_BOOT_SERVICES *bs = SystemTable->BootServices;
    EFI_RUNTIME_SERVICES *rt = SystemTable->RuntimeServices;
    bs->SetWatchdogTimer(0, 0, 0, NULL);

    con_puts(SystemTable, u"\r\n[Q8BFastboot] Starting Q8B UEFI Fastboot v1.0...\r\n");

    /* Keep the GPT table out of the freestanding EFI entry point's stack. */
    static fb_storage_t stor;
    EFI_STATUS st = fb_storage_init(&stor, ImageHandle, SystemTable);
    if (EFI_ERROR(st)) {
        con_puts(SystemTable, u"[Q8BFastboot] WARN: ESP open failed; partition/file ops limited\r\n");
    }

    fb_tcp_t tcp;
    fb_ctx_t fb;
    fb_app_t app = { .stor = &stor, .tcp = &tcp, .bs = bs };
    fb_ops_t ops = {
        .send = app_send,
        .alloc_download = app_alloc,
        .free_download = app_free,
        .target_info = app_target_info,
        .list_partitions = app_list_partitions,
        .flash_target = app_flash,
        .erase_target = app_erase,
        .oem_cmd = app_oem,
        .prepare_boot = app_prepare_boot,
    };
    fb_proto_init(&fb, &ops, &app);

    /* Q8BStart selects the USB recovery image separately. This EFI app serves TCP4. */
    st = fb_tcp_start(&tcp, SystemTable, &fb);
    if (!EFI_ERROR(st)) {
        con_puts(SystemTable, u"[Q8BFastboot] TCP4 Fastboot listening on ");
        con_u8_dec(SystemTable, tcp.ip.Addr[0]); con_puts(SystemTable, u".");
        con_u8_dec(SystemTable, tcp.ip.Addr[1]); con_puts(SystemTable, u".");
        con_u8_dec(SystemTable, tcp.ip.Addr[2]); con_puts(SystemTable, u".");
        con_u8_dec(SystemTable, tcp.ip.Addr[3]); con_puts(SystemTable, u":5554\r\n");
    } else {
        con_puts(SystemTable, u"[Q8BFastboot] TCP4 Fastboot unavailable (no NIC/IP)\r\n");
        fb_storage_close(&stor);
        return EFI_SUCCESS;
    }

    EFI_SIMPLE_TEXT_INPUT_PROTOCOL *con_in = (EFI_SIMPLE_TEXT_INPUT_PROTOCOL *)SystemTable->ConIn;
    while (fb.pending_action == FB_ACT_NONE) {
        fb_tcp_poll(&tcp);
        if (con_in && con_in->ReadKeyStroke) {
            EFI_INPUT_KEY key;
            if (!EFI_ERROR(con_in->ReadKeyStroke(con_in, &key))) {
                if (key.ScanCode == SCAN_ESC || key.UnicodeChar == 'q' || key.UnicodeChar == 'Q') {
                    con_puts(SystemTable, u"[Q8BFastboot] Exiting to BDS...\r\n");
                    break;
                }
            }
        }
        bs->Stall(200);
    }

    /* Let final OKAY packet flush on the wire before stopping/resetting. */
    bs->Stall(150000);
    fb_action_t act = fb.pending_action;
    fb_tcp_stop(&tcp);

    if (act == FB_ACT_BOOT_RAM) {
        /* Strip any Android header in place. The volume now owns the pool's
         * base address and releases it as soon as DarwinBoot closes the file. */
        if (app.kernel != fb.dl_buf) bs->CopyMem(fb.dl_buf, app.kernel, app.download.kernel.length);
        app.download.kernel.data = fb.dl_buf;
        fb.dl_buf = NULL;
        con_puts(SystemTable, u"[Q8BFastboot] Booting downloaded kernel via DarwinBoot...\r\n");
        (void)fb_storage_boot_darwin(&stor, app.download.handle);
        kernel_volume_close(&app.download);
    } else if (act == FB_ACT_CONTINUE) {
        con_puts(SystemTable, u"[Q8BFastboot] Continuing boot...\r\n");
        (void)fb_storage_boot_darwin(&stor, stor.esp_handle);
    } else if (act == FB_ACT_REBOOT_BOOTLOADER) {
        con_puts(SystemTable, u"[Q8BFastboot] Writing ENTER_FASTBOOT.FLAG and cold resetting...\r\n");
        (void)fb_storage_write_flag(&stor, u"\\EFI\\Q8B\\ENTER_FASTBOOT.FLAG", "1");
        fb_storage_close(&stor);
        fb_proto_release_download(&fb);
        rt->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
    } else if (act == FB_ACT_REBOOT) {
        con_puts(SystemTable, u"[Q8BFastboot] Cold resetting...\r\n");
        fb_storage_close(&stor);
        fb_proto_release_download(&fb);
        rt->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
    }

    fb_storage_close(&stor);
    fb_proto_release_download(&fb);
    return EFI_SUCCESS;
}
