#ifndef QCOM_MACOS_FB_PROTO_H
#define QCOM_MACOS_FB_PROTO_H

#include <stddef.h>
#include <stdint.h>

#define FB_MAX_DOWNLOAD_SIZE 0x24000000ULL /* 576 MiB */

typedef enum {
    FB_ACT_NONE = 0,
    FB_ACT_BOOT_RAM = 1,
    FB_ACT_CONTINUE = 2,
    FB_ACT_REBOOT = 3,
    FB_ACT_REBOOT_BOOTLOADER = 4
} fb_action_t;

typedef void (*fb_info_fn)(void *info_ctx, const char *msg);
typedef void (*fb_part_emit_fn)(void *emit_ctx, const char *name, const char *type, uint64_t size);

typedef struct {
    int (*send)(void *user, const void *data, size_t len);
    void *(*alloc_download)(void *user, size_t size);
    void (*free_download)(void *user, void *ptr, size_t size);
    int (*target_info)(void *user, const char *target, const char **out_type, uint64_t *out_size);
    void (*list_partitions)(void *user, fb_part_emit_fn emit, void *emit_ctx);
    int (*flash_target)(void *user, const char *target, const uint8_t *data, size_t size,
                        char *err, size_t err_cap);
    int (*erase_target)(void *user, const char *target, char *err, size_t err_cap);
    int (*oem_cmd)(void *user, const char *args, fb_info_fn info, void *info_ctx,
                   char *err, size_t err_cap);
    int (*prepare_boot)(void *user, const uint8_t *data, size_t size,
                        fb_info_fn info, void *info_ctx, char *err, size_t err_cap);
    int userspace;
    /* Optional installation backend. Its target_info is authoritative. */
    int install_only;
    size_t download_limit;
    int (*getvar)(void *user, const char *name, char *value, size_t capacity);
} fb_ops_t;

typedef struct {
    fb_ops_t ops;
    void *user;
    uint8_t *dl_buf;
    size_t dl_cap;
    size_t dl_expected;
    size_t dl_received;
    int expecting_data;
    int dl_ready;
    fb_action_t pending_action;
} fb_ctx_t;

int fb_is_esp_file_target(const char *name);
const char *fb_esp_path(const char *name);
void fb_proto_init(fb_ctx_t *ctx, const fb_ops_t *ops, void *user);
void fb_proto_reset_connection(fb_ctx_t *ctx);
void fb_proto_handle_packet(fb_ctx_t *ctx, const uint8_t *data, size_t len);
size_t fb_proto_feed_data(fb_ctx_t *ctx, const uint8_t *data, size_t len);
void fb_proto_release_download(fb_ctx_t *ctx);

#endif
