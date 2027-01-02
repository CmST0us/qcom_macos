/* Boot-service application. Nothing is opened through a partition handle:
 * the selected medium may be entirely blank. Only the board derives LBAs. */
#include "ram_install.h"
#include "fb_proto.h"
#include "../recovery/transaction.h"
#ifdef QCOM_MACOS_NVME_EMULATION
#include "fb_tcp.h"
#else
#include "fb_usb_efi.h"
#endif

enum { ESP_CHUNKS = 64 };
struct esp_plan {
    UINT8 magic[8], disk[32], digest[ESP_CHUNKS][32];
};
_Static_assert(sizeof(struct esp_plan) == 2088, "Q8BRAM01 wire layout");

enum phase { IDLE, SELECTED, RECEIVING, PUBLISHED, FAILED };
struct ram_install {
    EFI_SYSTEM_TABLE *system;
    const struct recovery_io *io;
    ram_probe_fn probe;
    const fb_ctx_t *protocol;
    struct qcom_macos_recovery_disk disk;
    struct recovery_gpt gpt;
    struct esp_plan plan;
    enum phase phase;
    unsigned next;
    UINT8 *download;
#ifdef QCOM_MACOS_NVME_EMULATION
    fb_tcp_t tcp;
#endif
};

static int equal(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static void copy_text(char *out, size_t capacity, const char *message) {
    if (!capacity) return;
    while (--capacity && *message) *out++ = *message++;
    *out = 0;
}

static int reject(char *err, size_t capacity, const char *message) {
    copy_text(err, capacity, message);
    return -1;
}

static void decimal(char *out, size_t capacity, UINT64 value) {
    char digits[21];
    char *p = digits + sizeof(digits);
    *--p = 0;
    do {
        *--p = '0' + value % 10;
        value /= 10;
    } while (value);
    copy_text(out, capacity, p);
}

static void hex_digest(char *value, const UINT8 digest[32]) {
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < 32; ++i) {
        value[i * 2] = hex[digest[i] >> 4];
        value[i * 2 + 1] = hex[digest[i] & 15];
    }
    value[64] = 0;
}

static void model_name(const struct qcom_macos_recovery_disk *disk, char *out, size_t capacity) {
    size_t pos = 0;
    while (pos < 40 && pos + 1 < capacity && disk->model[pos]) {
        CHAR16 c = disk->model[pos];
        out[pos++] = c >= ' ' && c <= '~' ? (char)c : '?';
    }
    if (pos) out[pos] = 0;
    else copy_text(out, capacity, disk->ufs ? "UFS LUN 0" : "J3 NVMe");
}

static int variable(void *user, const char *name, char *value, size_t capacity) {
    const struct ram_install *app = user;
    const fb_ctx_t *fb = app->protocol;
    static const char *const states[] = {"idle", "selected", "receiving", "published", "failed"};
    if (equal(name, "Q8B-mode")) copy_text(value, capacity, "ram");
    else if (equal(name, "Q8B-state")) copy_text(value, capacity, states[app->phase]);
    else if (equal(name, "Q8B-download-sha256") && fb->dl_ready && capacity >= 65) {
        UINT8 digest[32];
        nvme_digest(fb->dl_buf, fb->dl_received, digest);
        hex_digest(value, digest);
    } else if (app->phase == IDLE || app->phase == FAILED) return 0;
    else if (equal(name, "Q8B-storage")) copy_text(value, capacity, app->disk.ufs ? "ufs" : "nvme");
    else if (equal(name, "Q8B-model")) model_name(&app->disk, value, capacity);
    else if (equal(name, "Q8B-sector")) decimal(value, capacity, app->disk.sector);
    else if (equal(name, "Q8B-sectors")) decimal(value, capacity, app->disk.sectors);
    else if (equal(name, "Q8B-next")) decimal(value, capacity, app->next);
    else if (equal(name, "Q8B-disk") && capacity >= 65) hex_digest(value, app->disk.fingerprint);
    else return 0;
    return 1;
}

static int select_storage(void *user, const char *args, fb_info_fn info, void *ctx,
                          char *err, size_t capacity) {
    struct ram_install *app = user;
    if (equal(args, "help")) {
        info(ctx, "oem storage-list | oem select nvme | oem select ufs");
        return 0;
    }
    if (equal(args, "storage-list")) {
        if (app->phase != IDLE) return reject(err, capacity, "storage already selected");
        for (int ufs = 0; ufs <= 1; ++ufs) {
            struct qcom_macos_recovery_disk disk = {0};
            char line[64] = "nvme ";
            if (app->probe(ufs, &disk) || !recovery_known_controller(app->io->identity)) continue;
            if (ufs) copy_text(line, sizeof(line), "ufs  ");
            model_name(&disk, line + 5, sizeof(line) - 5);
            info(ctx, line);
            decimal(line, sizeof(line), disk.sectors * disk.sector);
            info(ctx, line);
        }
        return 0;
    }
    int ufs = equal(args, "select ufs");
    if (!ufs && !equal(args, "select nvme")) return reject(err, capacity, "select nvme or ufs");
    if (app->phase == PUBLISHED) return reject(err, capacity, "already published, reboot");
    /* A new selection revokes any earlier authorization, even if it fails. */
    app->phase = IDLE;
    app->next = 0;
    if (app->probe(ufs, &app->disk) || !recovery_known_controller(app->io->identity))
        return reject(err, capacity, ufs ? "UFS LUN 0 unavailable" : "J3 namespace unavailable");
    if (recovery_gpt_build(app->system->BootServices, &app->disk, &app->gpt) ||
        (app->gpt.edges[QCOM_MACOS_SYSTEM] - app->gpt.edges[QCOM_MACOS_EFI]) * app->disk.sector != ESP_CHUNKS * NVME_CHUNK ||
        app->gpt.edges[QCOM_MACOS_DATA] != (QCOM_MACOS_RECOVERY_TXN_BLOCK + 1) * (NVME_PLAN_BLOCK / app->disk.sector))
        return reject(err, capacity, "unsupported storage layout");
    app->phase = SELECTED;
    info(ctx, ufs ? "UFS LUN 0 selected" : "J3 NVMe selected");
    return 0;
}

static int target_info(void *user, const char *name, const char **type, uint64_t *size) {
    const struct ram_install *app = user;
    if (app->phase == SELECTED) {
        if (!equal(name, "q8b-plan")) return 0;
        if (size) *size = sizeof(app->plan);
    } else if (app->phase == RECEIVING && app->next < ESP_CHUNKS) {
        char target[] = "q8b-esp-00";
        target[8] += app->next / 10;
        target[9] += app->next % 10;
        if (!equal(name, target)) return 0;
        if (size) *size = NVME_CHUNK;
    } else return 0;
    if (type) *type = "raw";
    return 1;
}

static int valid_boot_sector(const UINT8 *bpb) {
    UINT32 sectors;
    __builtin_memcpy(&sectors, bpb + 32, sizeof(sectors));
    return bpb[11] == 0 && bpb[12] == 2 && bpb[13] != 0 &&
           !bpb[17] && !bpb[18] && !bpb[22] && !bpb[23] &&
           sectors == ESP_CHUNKS * (NVME_CHUNK / 512) &&
           boot_log_equal(bpb + 82, "FAT32   ", 8) && bpb[510] == 0x55 && bpb[511] == 0xaa;
}

/* Keep the FAT header and directories in the aligned Recovery buffer until
 * every other ESP chunk has landed. No disk data address comes from the host. */
static EFI_STATUS publish(struct ram_install *app) {
    const struct recovery_io *io = app->io;
    struct recovery_gpt *gpt = &app->gpt;
    const UINTN scale = NVME_PLAN_BLOCK / app->disk.sector;
    EFI_STATUS status = io->revalidate(&app->disk);
    if (status) return status;
    __builtin_memset(app->download, 0, NVME_PLAN_BLOCK);
    status = recovery_write_verified(io, QCOM_MACOS_RECOVERY_TXN_BLOCK * scale, NVME_PLAN_BLOCK, app->download);
    if (status) return status;
    status = recovery_write_verified(io, gpt->edges[QCOM_MACOS_EFI], NVME_CHUNK, io->buffer);
    if (status) return status;
    __builtin_memcpy(io->buffer, gpt->backup, gpt->backup_bytes);
    status = recovery_write_verified(io, gpt->backup_lba, gpt->backup_bytes, io->buffer);
    if (status) return status;
    __builtin_memcpy(io->buffer, gpt->primary, gpt->primary_bytes);
    return recovery_write_verified(io, 0, gpt->primary_bytes, io->buffer);
}

static int flash(void *user, const char *name, const uint8_t *data, size_t size,
                 char *err, size_t capacity) {
    struct ram_install *app = user;
    uint64_t expected;
    if (data != app->download || !target_info(user, name, NULL, &expected) || size != expected)
        return reject(err, capacity, "wrong target or size");
    if (app->phase == SELECTED) {
        const struct esp_plan *plan = (const void *)data;
        if (!boot_log_equal(plan->magic, "Q8BRAM01", 8) ||
            !boot_log_equal(plan->disk, app->disk.fingerprint, sizeof(plan->disk)))
            return reject(err, capacity, "plan does not match selection");
        app->plan = *plan;
        app->phase = RECEIVING;
        return 0;
    }
    if (!recovery_digest_is(data, size, app->plan.digest[app->next]))
        return reject(err, capacity, "ESP chunk digest mismatch");
    const struct recovery_io *io = app->io;
    if (!app->next) {
        if (!valid_boot_sector(data)) return reject(err, capacity, "invalid FAT32 ESP");
        __builtin_memcpy(io->buffer, data, size);
        app->next++;
        return 0;
    }
    /* Recheck the discovery fingerprint immediately before the first write.
     * The last check in publish() is before either GPT copy changes. */
    const UINT64 lba = app->gpt.edges[QCOM_MACOS_EFI] + (UINT64)app->next * (NVME_CHUNK / app->disk.sector);
    if ((app->next == 1 && io->revalidate(&app->disk)) ||
        recovery_write_verified(io, lba, NVME_CHUNK, app->download)) {
        app->phase = FAILED;
        return reject(err, capacity, "ESP write failed, reselect disk");
    }
    if (++app->next == ESP_CHUNKS) {
        if (publish(app)) {
            app->phase = FAILED;
            return reject(err, capacity, "ESP/GPT publish failed, reselect disk");
        }
        app->phase = PUBLISHED;
    }
    return 0;
}

static void *download_buffer(void *user, size_t size) {
    struct ram_install *app = user;
    return size <= NVME_CHUNK ? app->download : NULL;
}

#ifdef QCOM_MACOS_NVME_EMULATION
/* Only the QEMU binary substitutes a loopback TCP transport for Qualcomm USB. */
static int send_tcp(void *user, const void *data, size_t length) {
    struct ram_install *app = user;
    return fb_tcp_send(&app->tcp, data, length);
}

static EFI_STATUS test_serve(struct ram_install *app, fb_ctx_t *fb) {
    fb->ops.send = send_tcp;
    EFI_STATUS status = fb_tcp_start(&app->tcp, app->system, fb);
    if (status) return status;
    app->system->ConOut->OutputString(app->system->ConOut, u"Q8B RAM Fastboot listening\r\n");
    while (fb->pending_action == FB_ACT_NONE) fb_tcp_poll(&app->tcp);
    app->system->BootServices->Stall(150000);
    fb_tcp_stop(&app->tcp);
    return EFI_SUCCESS;
}
#endif

EFI_STATUS ram_fastboot(EFI_SYSTEM_TABLE *system, const struct recovery_io *io, ram_probe_fn probe) {
    static struct ram_install app;
    EFI_BOOT_SERVICES *bs = system->BootServices;
    if (!system->RuntimeServices || !system->RuntimeServices->ResetSystem) return EFI_UNSUPPORTED;
    EFI_STATUS status = bs->SetWatchdogTimer(0, 0, 0, NULL);
    if (status) return status;
    EFI_PHYSICAL_ADDRESS address;
    status = bs->AllocatePages(AllocateAnyPages, EfiLoaderData, NVME_PLAN_CHUNK_BLOCKS, &address);
    if (status) return status;
    app.system = system;
    app.io = io;
    app.probe = probe;
    app.download = (UINT8 *)(uintptr_t)address;
    const fb_ops_t ops = {
        .alloc_download = download_buffer, .target_info = target_info, .flash_target = flash,
        .oem_cmd = select_storage, .getvar = variable, .install_only = 1, .download_limit = NVME_CHUNK,
    };
    fb_ctx_t fb;
    fb_proto_init(&fb, &ops, &app);
    app.protocol = &fb;
#ifdef QCOM_MACOS_NVME_EMULATION
    status = test_serve(&app, &fb);
#else
    system->ConOut->OutputString(system->ConOut, u"Q8B RAM Fastboot - connect USB-C (Q to return)\r\n");
    status = fb_usb_serve(system, &fb);
#endif
    fb_proto_release_download(&fb);
    bs->FreePages(address, NVME_PLAN_CHUNK_BLOCKS);
    if (!status && fb.pending_action == FB_ACT_REBOOT) {
        system->RuntimeServices->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
        return EFI_DEVICE_ERROR;
    }
    return status;
}
