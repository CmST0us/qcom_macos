// SPDX-License-Identifier: MIT
// Host stand-ins for the BootLog.c sections selected by test_qcom_macos_slot_health.py.
#include <assert.h>
#include <stdio.h>
#include "../package/QcomMacosSlotHealth.h"

enum { LogBlock = 4096, kSuccess = 1 };
struct log_page {
    struct qcom_macos_health_block health;
    uint8_t gap[512 - sizeof(struct qcom_macos_health_block)];
    struct qcom_macos_slot_receipt ready;
    uint8_t tail[LogBlock - 512 - sizeof(struct qcom_macos_slot_receipt)];
};
_Static_assert(offsetof(struct log_page, ready) == 512 && sizeof(struct log_page) == LogBlock,
               "EFI log reader offsets");

static struct log_page pending, committed;
static _Alignas(8) uint8_t boot_log_buffer[LogBlock], flush_hdr_block[LogBlock];
static struct boot_log_header h;
static struct qcom_macos_health boot_health;
static unsigned boot_log_state, boot_log_rounds, next_gpt, boot_log_started, boot_log_panicked;
static unsigned init_ready, data_mounted, log_display_on, allow_fresh;
static unsigned native_data_persist_state, native_data_persist_header;
static unsigned native_data_persist_gpt, native_data_persist_gpt_after;
static uint64_t native_data_persist_first_lba, native_data_persist_pages;
static uint64_t native_data_persist_writes, native_data_persist_syncs;
static uint64_t native_data_persist_errors, native_ufs_block_failures;
static unsigned qcom_macos_volume_trace, account_done, account_status;
static void (*radxa_q8b_dpu_motion)(unsigned, int);
static void (*radxa_q8b_gpu_test_process)(int, int, unsigned);
static unsigned display, usb, log_mode, recovery, fua, property_size, dt_reads;
static int write_ok, sync_ok;
static uint64_t attempt;
static _Alignas(8) uint8_t adt[4 + sizeof(struct qcom_macos_slot_handoff)];
typedef const void *DTEntry;

#define LOG_AT(step) ((void)0)
#define boot_reset_arm() ((void)0)
#define writer_lock 0
#define IOLockLock(lock) ((void)0)
#define IOLockUnlock(lock) ((void)0)

static int PE_parse_boot_argn(const char *name, void *value, unsigned size) {
    if (!strcmp(name, "q8b-boot")) {
        assert(size == sizeof attempt);
        memcpy(value, &attempt, size);
        return 1;
    }
    assert(size == sizeof(unsigned));
    if (!strcmp(name, "log")) *(unsigned *)value = log_mode;
    else if (!strcmp(name, "data-persist")) *(unsigned *)value = 2;
    else if (!strcmp(name, "q8b-recovery") && recovery) *(unsigned *)value = 1;
    else if (!strcmp(name, "data-fua")) *(unsigned *)value = fua;
    else if (!strcmp(name, "q8b-apfs") || !strcmp(name, "q8b-usb")) *(unsigned *)value = 1;
    else return 0;
    return 1;
}

static int SecureDTLookupEntry(DTEntry root, const char *path, DTEntry *entry) {
    assert(!root && !strcmp(path, "/chosen"));
    *entry = adt;
    ++dt_reads;
    return kSuccess;
}

static int SecureDTGetProperty(DTEntry entry, const char *key, const void **value, unsigned *size) {
    assert(entry == adt && !strcmp(key, "q8b-slot"));
    *value = adt + 4;
    *size = property_size;
    return property_size ? kSuccess : 0;
}

static unsigned radxa_q8b_usb_ready(void) { return usb; }
static unsigned radxa_q8b_display_generation(void) { return display; }
static unsigned radxa_q8b_display_ready(unsigned window) { return window > 1 ? display : 0; }

static int native_ufs_log_write(uint64_t offset, uint32_t count, const void *data) {
    assert(!offset && count == 1);
    if (write_ok) memcpy(&pending, data, LogBlock);
    return write_ok;
}

static int native_ufs_log_sync(void) {
    if (write_ok && sync_ok) committed = pending;
    return sync_ok;
}

#include "SlotWriter.inc"

static struct qcom_macos_slot_page pages[2];
static struct qcom_macos_slot_handoff trial;
static struct qcom_macos_slot_payload payload[2];
static struct qcom_macos_slots slots;

static int read_page(void *ctx, unsigned page, struct qcom_macos_slot_page *out) {
    (void)ctx;
    *out = pages[page];
    return 1;
}

static int write_page(void *ctx, unsigned page, const struct qcom_macos_slot_page *data) {
    (void)ctx;
    pages[page] = *data;
    return 1;
}

static int flush_page(void *ctx, unsigned page) {
    (void)ctx;
    return page < 2;
}

static int bound(void *ctx, const struct qcom_macos_slot_binding *binding) {
    (void)ctx;
    return !memcmp(binding, &trial.binding, sizeof *binding);
}

static int verify(void *ctx, unsigned index, const struct qcom_macos_slot_payload *expected) {
    (void)ctx;
    return index < 2 && !memcmp(expected, &payload[index], sizeof *expected);
}

static void reopen(void) {
    const struct qcom_macos_slot_io io = {
        .read = read_page, .write = write_page, .flush = flush_page, .bound = bound, .verify = verify
    };
    assert(qcom_macos_slots_open(&slots, &io, &trial.binding));
}

static void stage(unsigned candidate) {
    trial.binding = (struct qcom_macos_slot_binding){
        .device = {1}, .disk = {2}, .installation = 3, .log_first_4k = 31237888
    };
    memcpy(trial.binding.build, qcom_macos_slot_build, 32);
    for (unsigned i = 0; i < 2; ++i) {
        payload[i].release = 10 + i;
        payload[i].sha256[0] = (uint8_t)(20 + i);
        memcpy(payload[i].build, qcom_macos_slot_build, 32);
    }
    assert(qcom_macos_slots_seed(&pages[0], &trial.binding, 1 - candidate, &payload[1 - candidate]));
    pages[1] = pages[0];
    reopen();
    assert(qcom_macos_slots_stage(&slots, candidate, &payload[candidate]));
    assert(qcom_macos_slots_select(&slots, NULL, 0, &trial.boot));
    assert(trial.boot.attempt && trial.boot.slot == candidate);
}

static void reset_writer(void) {
    boot_health = (struct qcom_macos_health){0};
    slot_health = (struct qcom_macos_slot_health){0};
    committed = pending = (struct log_page){0};
    h = (struct boot_log_header){
        .version = 5, .header_bytes = sizeof h, .window_blocks = 8192,
        .boot_id = UINT64_C(0x123456780000abcd), .first_lba = trial.binding.log_first_4k
    };
    memcpy(h.magic, "SHLOG001", sizeof h.magic);
    memset(qcom_macos_ui_pids, 0, sizeof qcom_macos_ui_pids);
    boot_log_started = boot_log_rounds = next_gpt = recovery = dt_reads = 0;
    log_mode = log_display_on = init_ready = data_mounted = usb = fua = write_ok = sync_ok = 1;
    boot_log_state = native_data_persist_state = 2;
    native_data_persist_first_lba = 4430080;
    native_data_persist_pages = h.first_lba - native_data_persist_first_lba;
    native_data_persist_writes = native_data_persist_syncs = 1;
    native_data_persist_errors = native_ufs_block_failures = 0;
    display = 10;
    attempt = trial.boot.attempt;
    property_size = sizeof trial;
    memcpy(adt + 4, &trial, sizeof trial);
}

static void login(void) {
    qcom_macos_ui_process(10, "WindowServer", 1, 0);
    qcom_macos_ui_process(11, "loginwindow", 1, 0);
    qcom_macos_ui_process(12, "SecurityAgent", 1, 0);
    qcom_macos_ui_process(13, "UserSelector", 1, 0);
    ++display;
}

static void no_receipt(void) {
    const struct qcom_macos_slot_receipt empty = {0};
    assert(!memcmp(&committed.ready, &empty, sizeof empty));
}

static void wait_rounds(unsigned count) {
    while (count--) {
        write_round();
        no_receipt();
    }
}

static void check_receipt(void) {
    struct qcom_macos_slot_receipt expected;
    assert(qcom_macos_health_matches(&committed.health, h.first_lba, attempt, QcomMacosHealthAll));
    assert(qcom_macos_slots_receipt(&expected, &trial.binding, &trial.boot, h.boot_id));
    assert(!memcmp(&committed.ready, &expected, sizeof expected));
    assert(!memcmp(&committed.ready.magic, "QBR1", 4));
}

static void check_handoff(void) {
    reset_writer();
    assert(qcom_macos_slot_health_start(&slot_health, adt + 4, sizeof trial, attempt, &h));
    assert(!qcom_macos_slot_health_start(&slot_health, NULL, sizeof trial, attempt, &h));
    assert(!slot_health.receipt.boot_id);
    for (unsigned i = 0; i < 12; ++i) {
        struct qcom_macos_slot_handoff bad = trial;
        unsigned size = sizeof bad;
        switch (i) {
        case 0: --size; break;
        case 1: ++size; break;
        case 2: bad.boot.slot = QCOM_MACOS_SLOT_NONE; break;
        case 3: bad.boot.attempt = 0; break;
        case 4: bad.boot.attempt += UINT64_C(1) << 32; break;
        case 5: bad.binding.installation = 0; break;
        case 6: ++bad.binding.log_first_4k; break;
        case 7: memset(bad.binding.device, 0, 32); break;
        case 8: memset(bad.binding.disk, 0, 32); break;
        case 9: bad.boot.payload.release = 0; break;
        case 10: memset(bad.boot.payload.sha256, 0, 32); break;
        case 11: ++bad.boot.payload.build[0]; break;
        }
        assert(!qcom_macos_slot_health_start(&slot_health, &bad, size, attempt, &h));
    }
    for (unsigned i = 0; i < 4; ++i) {
        reset_writer();
        if (i == 0) property_size = 0;
        if (i == 1) fua = 0;
        if (i == 2) recovery = 1;
        if (i == 3) {
            struct qcom_macos_slot_handoff stable = trial;
            stable.boot.attempt = 0;
            memcpy(adt + 4, &stable, sizeof stable);
        }
        boot_log_tick(0);
        login();
        wait_rounds(10);
        assert(qcom_macos_health_matches(&committed.health, h.first_lba, attempt, QcomMacosHealthAll));
    }
    reset_writer();
    log_mode = 0;
    recovery = 1;
    boot_log_tick(0);
    assert(!dt_reads && !boot_health.attempt && !slot_health.receipt.boot_id);
}

static void check_login(void) {
    reset_writer();
    boot_log_tick(0);
    memset(adt, 0, sizeof adt);
    qcom_macos_ui_process(10, "WindowServer", 1, 0);
    qcom_macos_ui_process(11, "loginwindow", 1, 0);
    wait_rounds(8);
    assert(committed.health.ready_round == 3);
    qcom_macos_ui_process(12, "SecurityAgent", 1, 0);
    ++display;
    wait_rounds(4);
    qcom_macos_ui_process(13, "UserSelector", 1, 0);
    wait_rounds(4);  // No frame yet from the login controls.
    qcom_macos_ui_process(14, "Language Chooser", 1, 0);
    ++display;
    wait_rounds(4);
    qcom_macos_ui_process(14, "Language Chooser", 0, 0);
    qcom_macos_ui_process(15, "Setup Assistant", 1, 0);
    wait_rounds(4);
    qcom_macos_ui_process(15, "Setup Assistant", 0, 0);
    qcom_macos_ui_process(20, "loginwindow", 1, 0);
    qcom_macos_ui_process(11, "loginwindow", 0, 0);
    ++display;
    wait_rounds(4);  // The previous login's helpers are still alive.
    qcom_macos_ui_process(21, "SecurityAgent", 1, 0);
    qcom_macos_ui_process(21, "UserSelector", 1, 0);
    ++display;
    wait_rounds(4);  // One PID cannot prove both roles.
    qcom_macos_ui_process(22, "UserSelector", 1, 0);
    ++display;
    native_data_persist_writes = 0;
    wait_rounds(4);
    native_data_persist_writes = 9;
    native_data_persist_syncs = 0;
    wait_rounds(4);
    native_data_persist_syncs = 1;
    wait_rounds(2);
    usb = 0;
    wait_rounds(1);
    usb = 1;
    wait_rounds(2);
    qcom_macos_ui_process(23, "UserSelector", 1, 0);
    qcom_macos_ui_process(22, "UserSelector", 0, 0);
    ++display;
    wait_rounds(3);
    flush_now();
    no_receipt();
    write_round();
    check_receipt();
    qcom_macos_ui_process(20, "loginwindow", 0, 0);
    write_round();
    flush_now();
    check_receipt();
    const struct qcom_macos_slot_ack ack = {&committed.health, &committed.ready};
    struct qcom_macos_slot_choice next;
    reopen();
    assert(qcom_macos_slots_select(&slots, &ack, 0, &next));
    assert(next.slot == trial.boot.slot && !next.attempt);
    native_data_persist_errors = 1;
    flush_now();
    no_receipt();
}

static void check_failure(void) {
    for (unsigned i = 0; i < 9; ++i) {
        reset_writer();
        boot_log_tick(0);
        login();
        wait_rounds(5);
        switch (i) {
        case 0: write_ok = 0; break;
        case 1: sync_ok = 0; break;
        case 2: next_gpt = 1; break;
        case 3: ++h.boot_id; break;
        case 4: ++native_data_persist_pages; break;
        case 5: native_ufs_block_failures = 1; break;
        case 6: native_data_persist_state = 3; break;
        case 7: ++boot_health.attempt; break;
        case 8:
            sync_ok = 0;
            flush_now();
            sync_ok = 1;
            break;
        }
        wait_rounds(1);
        write_ok = sync_ok = 1;
        wait_rounds(5);
    }
}

static void check_foreign_boot(void) {
    reset_writer();
    struct qcom_macos_slot_handoff other = trial;
    other.boot.slot = 1 - trial.boot.slot;
    other.boot.payload = payload[other.boot.slot];
    memcpy(adt + 4, &other, sizeof other);
    boot_log_tick(0);
    qcom_macos_ui_process(40, "WindowServer", 1, 0);
    qcom_macos_ui_process(41, "loginwindow", 1, 0);
    qcom_macos_ui_process(42, "Finder", 1, 0);
    ++display;
    wait_rounds(8);
    qcom_macos_ui_process(43, "Dock", 1, 0);
    ++display;
    wait_rounds(3);
    write_round();
    assert(committed.ready.magic && committed.ready.boot.slot == other.boot.slot);
    const struct qcom_macos_slot_ack ack = {&committed.health, &committed.ready};
    struct qcom_macos_slot_choice next;
    reopen();
    assert(qcom_macos_slots_select(&slots, &ack, 0, &next));
    assert(next.slot == trial.boot.slot && next.attempt > trial.boot.attempt);
}

int main(void) {
    stage(QCOM_MACOS_SLOT_A);
    check_handoff();
    check_failure();
    check_login();
    stage(QCOM_MACOS_SLOT_B);
    check_login();
    stage(QCOM_MACOS_SLOT_B);
    check_foreign_boot();
    puts("PASS Q8B trial handoff, synced login and desktop, storage faults, QBH1/QBR1 and EFI promotion");
    return 0;
}
