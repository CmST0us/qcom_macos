#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fb_proto.h"

typedef struct {
    char msgs[64][260];
    size_t count;
    char last_target[64];
    uint8_t last_data[128];
    size_t last_size;
    char last_erased[64];
    char last_oem[64];
} mock_t;

static int mock_send(void *user, const void *data, size_t len) {
    mock_t *m = (mock_t *)user;
    assert(m->count < 64);
    assert(len < 260);
    memcpy(m->msgs[m->count], data, len);
    m->msgs[m->count][len] = '\0';
    m->count++;
    return 0;
}

static void *mock_alloc(void *user, size_t sz) {
    (void)user;
    return malloc(sz);
}

static void mock_free(void *user, void *ptr, size_t sz) {
    (void)user;
    (void)sz;
    free(ptr);
}

static int mock_target_info(void *user, const char *target, const char **out_type, uint64_t *out_size) {
    (void)user;
    if (strcmp(target, "efi") == 0) {
        if (out_type) *out_type = "vfat";
        if (out_size) *out_size = 512ULL * 1024ULL * 1024ULL;
        return 1;
    }
    if (strcmp(target, "userdata") == 0 || strcmp(target, "rootfs") == 0) {
        if (out_type) *out_type = "raw";
        if (out_size) *out_size = 1024ULL * 1024ULL * 1024ULL;
        return 1;
    }
    return 0;
}

static void mock_list_parts(void *user, fb_part_emit_fn emit, void *emit_ctx) {
    (void)user;
    emit(emit_ctx, "efi", "vfat", 512ULL * 1024ULL * 1024ULL);
    emit(emit_ctx, "rootfs", "raw", 1024ULL * 1024ULL * 1024ULL);
    emit(emit_ctx, "userdata", "raw", 1024ULL * 1024ULL * 1024ULL);
}

static int mock_flash(void *user, const char *target, const uint8_t *data, size_t sz,
                      char *err, size_t err_cap) {
    (void)err;
    (void)err_cap;
    mock_t *m = (mock_t *)user;
    strncpy(m->last_target, target, sizeof(m->last_target) - 1);
    m->last_size = sz;
    if (sz <= sizeof(m->last_data)) memcpy(m->last_data, data, sz);
    return 0;
}

static int mock_erase(void *user, const char *target, char *err, size_t err_cap) {
    mock_t *m = (mock_t *)user;
    if (strcmp(target, "bootfail") == 0 || strcmp(target, "earlylog") == 0 ||
        mock_target_info(user, target, NULL, NULL)) {
        strncpy(m->last_erased, target, sizeof(m->last_erased) - 1);
        return 0;
    }
    snprintf(err, err_cap, "unknown partition");
    return -1;
}

static int mock_oem(void *user, const char *args, fb_info_fn info, void *info_ctx,
                    char *err, size_t err_cap) {
    (void)err;
    (void)err_cap;
    mock_t *m = (mock_t *)user;
    strncpy(m->last_oem, args, sizeof(m->last_oem) - 1);
    info(info_ctx, "status=ok");
    return 0;
}

static int mock_boot(void *user, const uint8_t *data, size_t size,
                     fb_info_fn info, void *ctx, char *err, size_t capacity) {
    mock_t *m = user;
    assert(m->count == 0 && size == 4 && !memcmp(data, "xnu!", 4));
    if (!m->last_size) {
        snprintf(err, capacity, "prepare failed");
        return -1;
    }
    info(ctx, "prepared");
    return 0;
}

static void send_cmd(fb_ctx_t *ctx, mock_t *m, const char *cmd) {
    m->count = 0;
    fb_proto_handle_packet(ctx, (const uint8_t *)cmd, strlen(cmd));
}

int main(void) {
    mock_t m;
    memset(&m, 0, sizeof(m));
    fb_ops_t ops = {
        .send = mock_send,
        .alloc_download = mock_alloc,
        .free_download = mock_free,
        .target_info = mock_target_info,
        .list_partitions = mock_list_parts,
        .flash_target = mock_flash,
        .erase_target = mock_erase,
        .oem_cmd = mock_oem,
    };
    fb_ctx_t ctx;
    fb_proto_init(&ctx, &ops, &m);

    assert(fb_is_esp_file_target("kernel") == 1);
    assert(fb_is_esp_file_target("bootargs") == 1);
    assert(fb_is_esp_file_target("nonexistent") == 0);
    assert(strcmp(fb_esp_path("bootargs"), "EFI/Q8B/BOOT_ARGS.TXT") == 0);
    assert(fb_esp_path("../BOOT/BOOTAA64.EFI") == NULL);

    send_cmd(&ctx, &m, "getvar:version");
    assert(m.count == 1 && strcmp(m.msgs[0], "OKAY0.4") == 0);
    send_cmd(&ctx, &m, "getvar:product");
    assert(m.count == 1 && strcmp(m.msgs[0], "OKAYQ8B-SC8280XP") == 0);
    send_cmd(&ctx, &m, "getvar:max-download-size");
    assert(m.count == 1 && strcmp(m.msgs[0], "OKAY0x24000000") == 0);
    send_cmd(&ctx, &m, "getvar:partition-size:efi");
    assert(m.count == 1 && strcmp(m.msgs[0], "OKAY0x20000000") == 0);
    send_cmd(&ctx, &m, "getvar:partition-size:rootfs");
    assert(m.count == 1 && strcmp(m.msgs[0], "OKAY0x40000000") == 0);
    send_cmd(&ctx, &m, "getvar:partition-size:missing_part");
    assert(m.count == 1 && strcmp(m.msgs[0], "FAILunknown partition") == 0);
    send_cmd(&ctx, &m, "getvar:all");
    assert(m.count > 10 && strcmp(m.msgs[m.count - 1], "OKAY") == 0);

    /* Non-existent partition returns FAILunknown partition */
    send_cmd(&ctx, &m, "flash:nonexistent_part");
    assert(m.count == 1 && strcmp(m.msgs[0], "FAILunknown partition") == 0);
    send_cmd(&ctx, &m, "erase:nonexistent_part");
    assert(m.count == 1 && strcmp(m.msgs[0], "FAILunknown partition") == 0);

    /* Disconnect during download clears expecting_data cleanly */
    send_cmd(&ctx, &m, "download:00000010");
    assert(m.count == 1 && strcmp(m.msgs[0], "DATA00000010") == 0);
    fb_proto_handle_packet(&ctx, (const uint8_t *)"1234", 4);
    assert(ctx.expecting_data == 1 && ctx.dl_ready == 0);
    fb_proto_reset_connection(&ctx);
    assert(ctx.expecting_data == 0 && ctx.dl_ready == 0);

    /* Chunked download + flash bootargs (ESP file) AND dynamic GPT partitions (efi/userdata/rootfs) */
    send_cmd(&ctx, &m, "download:0000000a");
    assert(m.count == 1 && strcmp(m.msgs[0], "DATA0000000a") == 0);
    m.count = 0;
    fb_proto_handle_packet(&ctx, (const uint8_t *)"hello", 5);
    assert(m.count == 0);
    fb_proto_handle_packet(&ctx, (const uint8_t *)"world", 5);
    assert(m.count == 1 && strcmp(m.msgs[0], "OKAY") == 0);

    send_cmd(&ctx, &m, "flash:bootargs");
    assert(m.count == 1 && strcmp(m.msgs[0], "OKAY") == 0);
    assert(strcmp(m.last_target, "bootargs") == 0);
    assert(m.last_size == 10 && memcmp(m.last_data, "helloworld", 10) == 0);

    send_cmd(&ctx, &m, "flash:efi");
    assert(m.count == 1 && strcmp(m.msgs[0], "OKAY") == 0 && strcmp(m.last_target, "efi") == 0);
    send_cmd(&ctx, &m, "flash:userdata");
    assert(m.count == 1 && strcmp(m.msgs[0], "OKAY") == 0 && strcmp(m.last_target, "userdata") == 0);
    send_cmd(&ctx, &m, "flash:rootfs");
    assert(m.count == 1 && strcmp(m.msgs[0], "OKAY") == 0 && strcmp(m.last_target, "rootfs") == 0);

    /* Erase aliases & dynamic GPT partition */
    send_cmd(&ctx, &m, "erase:bootfail");
    assert(m.count == 1 && strcmp(m.msgs[0], "OKAY") == 0 && strcmp(m.last_erased, "bootfail") == 0);
    send_cmd(&ctx, &m, "erase:earlylog");
    assert(m.count == 1 && strcmp(m.msgs[0], "OKAY") == 0 && strcmp(m.last_erased, "earlylog") == 0);
    send_cmd(&ctx, &m, "erase:rootfs");
    assert(m.count == 1 && strcmp(m.msgs[0], "OKAY") == 0 && strcmp(m.last_erased, "rootfs") == 0);

    /* OEM + action commands */
    send_cmd(&ctx, &m, "oem status");
    assert(m.count == 2 && strcmp(m.msgs[0], "INFOstatus=ok") == 0 && strcmp(m.msgs[1], "OKAY") == 0);
    send_cmd(&ctx, &m, "boot");
    assert(m.count == 1 && strcmp(m.msgs[0], "OKAY") == 0 && ctx.pending_action == FB_ACT_BOOT_RAM);
    ctx.pending_action = FB_ACT_NONE;
    send_cmd(&ctx, &m, "continue");
    assert(ctx.pending_action == FB_ACT_CONTINUE);
    send_cmd(&ctx, &m, "reboot");
    assert(ctx.pending_action == FB_ACT_REBOOT);
    send_cmd(&ctx, &m, "reboot-bootloader");
    assert(ctx.pending_action == FB_ACT_REBOOT_BOOTLOADER);

    /* Oversized / invalid download rejected */
    send_cmd(&ctx, &m, "download:24000001");
    assert(m.count == 1 && strncmp(m.msgs[0], "FAIL", 4) == 0);
    send_cmd(&ctx, &m, "download:zzzz");
    assert(m.count == 1 && strncmp(m.msgs[0], "FAIL", 4) == 0);

    fb_proto_release_download(&ctx);
    ops.userspace = 1;
    fb_proto_init(&ctx, &ops, &m);
    send_cmd(&ctx, &m, "getvar:is-userspace");
    assert(m.count == 1 && strcmp(m.msgs[0], "OKAYyes") == 0);
    send_cmd(&ctx, &m, "boot");
    assert(strncmp(m.msgs[0], "FAIL", 4) == 0 && ctx.pending_action == FB_ACT_NONE);
    send_cmd(&ctx, &m, "download:00000004");
    send_cmd(&ctx, &m, "xnu!");
    send_cmd(&ctx, &m, "boot");
    assert(!strcmp(m.msgs[0], "FAILESP unavailable") && ctx.pending_action == FB_ACT_NONE);
    ctx.ops.prepare_boot = mock_boot;
    m.last_size = 0;
    send_cmd(&ctx, &m, "boot");
    assert(!strcmp(m.msgs[0], "FAILprepare failed") && ctx.pending_action == FB_ACT_NONE);
    send_cmd(&ctx, &m, "download:00000000");
    send_cmd(&ctx, &m, "boot");
    assert(!strcmp(m.msgs[0], "FAILno kernel downloaded") && ctx.pending_action == FB_ACT_NONE);
    send_cmd(&ctx, &m, "download:00000004");
    send_cmd(&ctx, &m, "xnu!");
    m.last_size = 4;
    send_cmd(&ctx, &m, "boot");
    assert(m.count == 2 && !strcmp(m.msgs[0], "INFOprepared") && !strcmp(m.msgs[1], "OKAY"));
    assert(ctx.pending_action == FB_ACT_BOOT_RAM);
    fb_proto_release_download(&ctx);
    printf("[test_fb_proto] PASS: all Fastboot v0.4 dynamic GPT and recovery tests passed\n");
    return 0;
}
