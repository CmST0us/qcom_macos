#include "fb_proto.h"

static size_t fb_strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

static int fb_streq(const char *a, const char *b) {
    while (*a && *b) {
        if (*a != *b) return 0;
        a++;
        b++;
    }
    return *a == *b;
}

static int fb_starts_with(const char *s, const char *prefix) {
    while (*prefix) {
        if (*s != *prefix) return 0;
        s++;
        prefix++;
    }
    return 1;
}

static void fb_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

static void fb_buf_ch(char *buf, size_t cap, size_t *len, char c) {
    if (*len + 1 < cap) {
        buf[(*len)++] = c;
        buf[*len] = '\0';
    }
}

static void fb_buf_str(char *buf, size_t cap, size_t *len, const char *s) {
    while (s && *s) fb_buf_ch(buf, cap, len, *s++);
}

static void fb_buf_hex(char *buf, size_t cap, size_t *len, uint64_t v, int digits) {
    static const char hex[] = "0123456789abcdef";
    fb_buf_str(buf, cap, len, "0x");
    if (digits > 0) {
        for (int i = digits - 1; i >= 0; i--) {
            fb_buf_ch(buf, cap, len, hex[(v >> (i * 4)) & 0xfU]);
        }
    } else {
        int started = 0;
        for (int i = 15; i >= 0; i--) {
            uint8_t nib = (uint8_t)((v >> (i * 4)) & 0xfU);
            if (nib || started || i == 0) {
                started = 1;
                fb_buf_ch(buf, cap, len, hex[nib]);
            }
        }
    }
}

static int fb_parse_hex8(const char *s, uint64_t *out) {
    if (!s) return -1;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        char c = s[i];
        uint64_t nib;
        if (c >= '0' && c <= '9') nib = (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') nib = (uint64_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') nib = (uint64_t)(c - 'A' + 10);
        else return -1;
        v = (v << 4) | nib;
    }
    if (s[8] != '\0') return -1;
    *out = v;
    return 0;
}

static void fb_send_prefixed(fb_ctx_t *ctx, const char *prefix4, const char *msg) {
    char out[256];
    size_t len = 0;
    out[0] = '\0';
    fb_buf_str(out, sizeof(out), &len, prefix4);
    if (msg && msg[0]) {
        size_t max_msg = 240;
        size_t i = 0;
        while (msg[i] && i < max_msg) {
            fb_buf_ch(out, sizeof(out), &len, msg[i++]);
        }
    }
    if (ctx->ops.send) {
        (void)ctx->ops.send(ctx->user, out, len);
    }
}

static void fb_send_okay(fb_ctx_t *ctx, const char *msg) {
    fb_send_prefixed(ctx, "OKAY", msg);
}

static void fb_send_fail(fb_ctx_t *ctx, const char *msg) {
    fb_send_prefixed(ctx, "FAIL", (msg && msg[0]) ? msg : "unknown error");
}

static void fb_send_info_cb(void *info_ctx, const char *msg) {
    fb_ctx_t *ctx = (fb_ctx_t *)info_ctx;
    fb_send_prefixed(ctx, "INFO", msg);
}

static const struct {
    const char *name;
    const char *path;
} kEspFileTargets[] = {
    {"kernel", "EFI/Q8B/kernel.macho"},
    {"adt", "EFI/Q8B/kernel.macho.adt"},
    {"trustcache", "EFI/Q8B/kernel.macho.trustcache"},
    {"vroot", "EFI/Q8B/kernel.macho.vroot"},
    {"bootargs", "EFI/Q8B/BOOT_ARGS.TXT"},
    {"ramdisk", "EFI/Q8B/scratch-data.img"},
    {"start", "EFI/Q8B/Q8BStart.efi"},
    {"darwinboot", "EFI/UniXNU/Drivers/DarwinBoot.efi"},
    {"fastboot", "EFI/Q8B/Q8BFastboot.efi"},
    {NULL, NULL}
};

const char *fb_esp_path(const char *name) {
    if (!name || !name[0]) return NULL;
    for (size_t i = 0; kEspFileTargets[i].name; i++) {
        if (fb_streq(name, kEspFileTargets[i].name)) return kEspFileTargets[i].path;
    }
    return NULL;
}

int fb_is_esp_file_target(const char *name) {
    return fb_esp_path(name) != NULL;
}

static int fb_lookup_target(fb_ctx_t *ctx, const char *target, const char **out_type, uint64_t *out_size) {
    if (!ctx->ops.install_only && fb_is_esp_file_target(target)) {
        if (out_type) *out_type = "file";
        if (out_size) *out_size = 0;
        return 1;
    }
    if (ctx->ops.target_info) {
        return ctx->ops.target_info(ctx->user, target, out_type, out_size);
    }
    return 0;
}

void fb_proto_init(fb_ctx_t *ctx, const fb_ops_t *ops, void *user) {
    uint8_t *p = (uint8_t *)ctx;
    for (size_t i = 0; i < sizeof(*ctx); i++) p[i] = 0;
    if (ops) ctx->ops = *ops;
    ctx->user = user;
}

void fb_proto_release_download(fb_ctx_t *ctx) {
    if (ctx->dl_buf && ctx->ops.free_download) {
        ctx->ops.free_download(ctx->user, ctx->dl_buf, ctx->dl_cap);
    }
    ctx->dl_buf = NULL;
    ctx->dl_cap = 0;
    ctx->dl_expected = 0;
    ctx->dl_received = 0;
    ctx->expecting_data = 0;
    ctx->dl_ready = 0;
}

void fb_proto_reset_connection(fb_ctx_t *ctx) {
    if (ctx->expecting_data) {
        ctx->expecting_data = 0;
        ctx->dl_expected = 0;
        ctx->dl_received = 0;
        ctx->dl_ready = 0;
    }
}

static void fb_emit_all_info(fb_ctx_t *ctx, const char *k, const char *v) {
    char line[160];
    size_t len = 0;
    line[0] = '\0';
    fb_buf_str(line, sizeof(line), &len, k);
    fb_buf_str(line, sizeof(line), &len, ": ");
    fb_buf_str(line, sizeof(line), &len, v);
    fb_send_prefixed(ctx, "INFO", line);
}

static void fb_format_hex_size(uint64_t sz, char *out, size_t out_cap) {
    size_t len = 0;
    out[0] = '\0';
    fb_buf_hex(out, out_cap, &len, sz, 0);
}

static void fb_emit_part_cb(void *emit_ctx, const char *name, const char *type, uint64_t size) {
    fb_ctx_t *ctx = (fb_ctx_t *)emit_ctx;
    char key[96];
    char val[40];
    size_t len = 0;

    key[0] = '\0';
    fb_buf_str(key, sizeof(key), &len, "partition-type:");
    fb_buf_str(key, sizeof(key), &len, name);
    fb_emit_all_info(ctx, key, (type && type[0]) ? type : "raw");

    len = 0;
    key[0] = '\0';
    fb_buf_str(key, sizeof(key), &len, "partition-size:");
    fb_buf_str(key, sizeof(key), &len, name);
    fb_format_hex_size(size, val, sizeof(val));
    fb_emit_all_info(ctx, key, val);
}

static void fb_handle_getvar(fb_ctx_t *ctx, const char *var) {
    char tmp[96] = {0};
    char limit[16];
    size_t used = 0;
    fb_buf_hex(limit, sizeof(limit), &used,
               ctx->ops.download_limit ? ctx->ops.download_limit : FB_MAX_DOWNLOAD_SIZE, 8);
    const char *ptype = NULL;
    uint64_t psize = 0;

    if (ctx->ops.getvar && ctx->ops.getvar(ctx->user, var, tmp, sizeof(tmp))) {
        fb_send_okay(ctx, tmp);
    } else if (fb_streq(var, "version")) {
        fb_send_okay(ctx, "0.4");
    } else if (fb_streq(var, "version-bootloader")) {
        fb_send_okay(ctx, "Q8BFastboot-1.0");
    } else if (fb_streq(var, "is-userspace")) {
        fb_send_okay(ctx, ctx->ops.userspace ? "yes" : "no");
    } else if (fb_streq(var, "product")) {
        fb_send_okay(ctx, "Q8B-SC8280XP");
    } else if (fb_streq(var, "serialno")) {
        fb_send_okay(ctx, "Q8B-MACOS-01");
    } else if (fb_streq(var, "max-download-size")) {
        fb_send_okay(ctx, limit);
    } else if (fb_streq(var, "slot-count")) {
        fb_send_okay(ctx, "0");
    } else if (fb_streq(var, "unlocked")) {
        fb_send_okay(ctx, "yes");
    } else if (fb_streq(var, "secure")) {
        fb_send_okay(ctx, "no");
    } else if (fb_starts_with(var, "is-logical:") || fb_starts_with(var, "has-slot:")) {
        fb_send_okay(ctx, "no");
    } else if (fb_starts_with(var, "partition-type:")) {
        if (fb_lookup_target(ctx, var + 15, &ptype, &psize)) {
            fb_send_okay(ctx, (ptype && ptype[0]) ? ptype : "raw");
        } else {
            fb_send_fail(ctx, "unknown partition");
        }
    } else if (fb_starts_with(var, "partition-size:")) {
        if (fb_lookup_target(ctx, var + 15, &ptype, &psize)) {
            fb_format_hex_size(psize, tmp, sizeof(tmp));
            fb_send_okay(ctx, tmp);
        } else {
            fb_send_fail(ctx, "unknown partition");
        }
    } else if (fb_streq(var, "all")) {
        fb_emit_all_info(ctx, "version", "0.4");
        fb_emit_all_info(ctx, "version-bootloader", "Q8BFastboot-1.0");
        fb_emit_all_info(ctx, "product", "Q8B-SC8280XP");
        fb_emit_all_info(ctx, "is-userspace", ctx->ops.userspace ? "yes" : "no");
        fb_emit_all_info(ctx, "serialno", "Q8B-MACOS-01");
        fb_emit_all_info(ctx, "max-download-size", limit);
        fb_emit_all_info(ctx, "slot-count", "0");
        fb_emit_all_info(ctx, "unlocked", "yes");
        fb_emit_all_info(ctx, "secure", "no");
        if (ctx->ops.list_partitions) {
            ctx->ops.list_partitions(ctx->user, fb_emit_part_cb, ctx);
        }
        for (size_t i = 0; !ctx->ops.install_only && kEspFileTargets[i].name; i++) {
            char key[64];
            size_t len = 0;
            key[0] = '\0';
            fb_buf_str(key, sizeof(key), &len, "partition-type:");
            fb_buf_str(key, sizeof(key), &len, kEspFileTargets[i].name);
            fb_emit_all_info(ctx, key, "file");
        }
        fb_send_okay(ctx, "");
    } else if (ctx->ops.install_only || fb_starts_with(var, "Q8B-")) {
        fb_send_fail(ctx, "unknown variable");
    } else {
        fb_send_okay(ctx, "");
    }
}

static void fb_handle_download(fb_ctx_t *ctx, const char *hex8) {
    /* A rejected replacement download must not leave the previous kernel bootable. */
    fb_proto_release_download(ctx);
    uint64_t sz = 0;
    if (fb_parse_hex8(hex8, &sz) != 0) {
        fb_send_fail(ctx, "invalid download size");
        return;
    }
    if (sz == 0 || sz > FB_MAX_DOWNLOAD_SIZE || (ctx->ops.download_limit && sz > ctx->ops.download_limit)) {
        fb_send_fail(ctx, "download size out of range");
        return;
    }
    if (!ctx->ops.alloc_download) {
        fb_send_fail(ctx, "no download allocator");
        return;
    }
    void *buf = ctx->ops.alloc_download(ctx->user, (size_t)sz);
    if (!buf) {
        fb_send_fail(ctx, "out of memory");
        return;
    }
    ctx->dl_buf = (uint8_t *)buf;
    ctx->dl_cap = (size_t)sz;
    ctx->dl_expected = (size_t)sz;
    ctx->dl_received = 0;
    ctx->expecting_data = 1;
    ctx->dl_ready = 0;

    static const char hex[] = "0123456789abcdef";
    char resp[13];
    resp[0] = 'D'; resp[1] = 'A'; resp[2] = 'T'; resp[3] = 'A';
    for (int i = 0; i < 8; i++) {
        resp[4 + i] = hex[(sz >> ((7 - i) * 4)) & 0xfU];
    }
    resp[12] = '\0';
    if (ctx->ops.send) {
        (void)ctx->ops.send(ctx->user, resp, 12);
    }
}

size_t fb_proto_feed_data(fb_ctx_t *ctx, const uint8_t *data, size_t len) {
    if (!ctx->expecting_data || !ctx->dl_buf || len == 0) return 0;
    size_t rem = ctx->dl_expected - ctx->dl_received;
    size_t take = (len < rem) ? len : rem;
    fb_memcpy(ctx->dl_buf + ctx->dl_received, data, take);
    ctx->dl_received += take;
    if (ctx->dl_received == ctx->dl_expected) {
        ctx->expecting_data = 0;
        ctx->dl_ready = 1;
        fb_send_okay(ctx, "");
    }
    return take;
}

static void fb_handle_flash(fb_ctx_t *ctx, const char *target) {
    if (!fb_lookup_target(ctx, target, NULL, NULL)) {
        fb_send_fail(ctx, "unknown partition");
        return;
    }
    if (!ctx->dl_ready || !ctx->dl_buf || ctx->dl_expected == 0) {
        fb_send_fail(ctx, "no data downloaded");
        return;
    }
    if (!ctx->ops.flash_target) {
        fb_send_fail(ctx, "flash backend unavailable");
        return;
    }
    char err[128];
    err[0] = '\0';
    int rc = ctx->ops.flash_target(ctx->user, target, ctx->dl_buf, ctx->dl_expected, err, sizeof(err));
    if (ctx->ops.install_only) fb_proto_release_download(ctx);
    if (rc == 0) fb_send_okay(ctx, "");
    else fb_send_fail(ctx, err[0] ? err : "flash failed");
}

static void fb_handle_erase(fb_ctx_t *ctx, const char *target) {
    if (!ctx->ops.erase_target) {
        fb_send_fail(ctx, "erase backend unavailable");
        return;
    }
    char err[128];
    err[0] = '\0';
    int rc = ctx->ops.erase_target(ctx->user, target, err, sizeof(err));
    if (rc == 0) fb_send_okay(ctx, "");
    else fb_send_fail(ctx, err[0] ? err : "erase failed");
}

static void fb_handle_oem(fb_ctx_t *ctx, const char *args) {
    while (*args == ' ') args++;
    if (fb_streq(args, "help") && !ctx->ops.install_only) {
        fb_send_prefixed(ctx, "INFO", ctx->ops.userspace ? "oem status | oem clear-bootfail | oem help" :
                         "oem status | oem read-earlylog | oem clear-bootfail | oem help");
        fb_send_okay(ctx, "");
        return;
    }
    if (!ctx->ops.oem_cmd) {
        fb_send_fail(ctx, "oem backend unavailable");
        return;
    }
    char err[128];
    err[0] = '\0';
    int rc = ctx->ops.oem_cmd(ctx->user, args, fb_send_info_cb, ctx, err, sizeof(err));
    if (rc == 0) fb_send_okay(ctx, "");
    else fb_send_fail(ctx, err[0] ? err : "oem command failed");
}

static void fb_handle_boot(fb_ctx_t *ctx) {
    if (ctx->ops.install_only) {
        fb_send_fail(ctx, "installation only");
        return;
    }
    if (!ctx->dl_ready || !ctx->dl_buf || !ctx->dl_expected) {
        fb_send_fail(ctx, "no kernel downloaded");
        return;
    }
    if (ctx->ops.prepare_boot) {
        char err[128] = {0};
        if (ctx->ops.prepare_boot(ctx->user, ctx->dl_buf, ctx->dl_expected,
                                 fb_send_info_cb, ctx, err, sizeof(err))) {
            fb_send_fail(ctx, err[0] ? err : "boot preparation failed");
            return;
        }
    } else if (ctx->ops.userspace) {
        fb_send_fail(ctx, "ESP unavailable");
        return;
    }
    ctx->pending_action = FB_ACT_BOOT_RAM;
    fb_send_okay(ctx, "");
}

void fb_proto_handle_packet(fb_ctx_t *ctx, const uint8_t *data, size_t len) {
    if (!data || len == 0) return;
    if (ctx->expecting_data) {
        (void)fb_proto_feed_data(ctx, data, len);
        return;
    }

    char cmd[128];
    if (ctx->ops.install_only) {
        if (len >= sizeof(cmd)) {
            fb_send_fail(ctx, "command too long");
            return;
        }
        for (size_t i = 0; i < len; ++i) {
            if (data[i] < 32 || data[i] > 126) {
                fb_send_fail(ctx, "invalid command");
                return;
            }
        }
    }
    size_t n = (len < sizeof(cmd) - 1) ? len : (sizeof(cmd) - 1);
    for (size_t i = 0; i < n; i++) cmd[i] = (char)data[i];
    cmd[n] = '\0';
    while (n > 0 && (cmd[n - 1] == '\0' || cmd[n - 1] == '\r' || cmd[n - 1] == '\n')) {
        cmd[--n] = '\0';
    }
    if (n == 0) return;

    if (fb_starts_with(cmd, "getvar:")) {
        fb_handle_getvar(ctx, cmd + 7);
    } else if (fb_starts_with(cmd, "download:")) {
        fb_handle_download(ctx, cmd + 9);
    } else if (fb_starts_with(cmd, "flash:")) {
        fb_handle_flash(ctx, cmd + 6);
    } else if (fb_starts_with(cmd, "erase:")) {
        fb_handle_erase(ctx, cmd + 6);
    } else if (fb_streq(cmd, "boot")) {
        fb_handle_boot(ctx);
    } else if (fb_streq(cmd, "continue")) {
        ctx->pending_action = FB_ACT_CONTINUE;
        fb_send_okay(ctx, "");
    } else if (fb_streq(cmd, "reboot-bootloader") && ctx->ops.install_only) {
        fb_send_fail(ctx, "use reboot after publishing ESP");
    } else if (fb_streq(cmd, "reboot-bootloader")) {
        ctx->pending_action = FB_ACT_REBOOT_BOOTLOADER;
        fb_send_okay(ctx, "");
    } else if (fb_streq(cmd, "reboot")) {
        ctx->pending_action = FB_ACT_REBOOT;
        fb_send_okay(ctx, "");
    } else if (fb_starts_with(cmd, "oem ") || fb_streq(cmd, "oem")) {
        fb_handle_oem(ctx, fb_streq(cmd, "oem") ? "" : (cmd + 4));
    } else {
        (void)fb_strlen(cmd);
        fb_send_fail(ctx, "unknown command");
    }
}
