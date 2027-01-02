// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "boot_slots.h"
#include "../../board/package/QcomMacosBootHealth.h"
#include "../probe/uefi.h"

enum fault {
    OK, NO_READ, NO_WRITE, TORN_WRITE, NO_FLUSH, NO_READBACK, STALE_READBACK,
    BAD_READBACK, ALIASED_WRITE, SWAP_DURING_VERIFY, SWAP_AFTER_FLUSH, SWAP_ON_READBACK
};

struct medium {
    struct qcom_macos_slot_page page[2], before;
    struct qcom_macos_slot_binding live;
    struct qcom_macos_slot_payload payload[2];
    enum fault fault;
    unsigned writes, flushes, target, cut;
    int reading_back;
};

static const struct qcom_macos_slot_binding binding = {
    .device = {1}, .disk = {2}, .build = {3}, .installation = 4, .log_first_4k = 31237888
};
static const struct qcom_macos_slot_payload a = {.release = 5, .build = {3}, .sha256 = {6}};
static const struct qcom_macos_slot_payload b = {.release = 7, .build = {3}, .sha256 = {8}};
static struct medium disk;
static struct qcom_macos_slots slots;
static struct qcom_macos_slot_choice choice;
static struct qcom_macos_health_block health;
static struct qcom_macos_slot_receipt ready;
static const struct qcom_macos_slot_ack proof = {.health = &health, .ready = &ready};

static void seal(struct qcom_macos_slot_page *page) {
    page->crc = qcom_macos_health_crc(page, offsetof(struct qcom_macos_slot_page, crc));
}

static int read_page(void *ctx, unsigned page, struct qcom_macos_slot_page *out) {
    struct medium *m = ctx;
    assert(page < 2);
    if (m->fault == NO_READ && !page) return 0;
    *out = m->page[page];
    if (m->reading_back && page == m->target) {
        m->reading_back = 0;
        if (m->fault == NO_READBACK) return 0;
        if (m->fault == STALE_READBACK) *out = m->before;
        if (m->fault == BAD_READBACK) out->reserved[1200] ^= 1;
        if (m->fault == SWAP_ON_READBACK) ++m->live.disk[0];
    }
    return 1;
}

static int write_page(void *ctx, unsigned page, const struct qcom_macos_slot_page *data) {
    struct medium *m = ctx;
    assert(page < 2);
    ++m->writes;
    m->target = page;
    m->before = m->page[page];
    if (m->fault == NO_WRITE) return 0;
    if (m->fault == TORN_WRITE) {
        assert(m->cut < sizeof *data);
        memcpy(&m->page[page], data, m->cut);
    } else {
        m->page[page] = *data;
    }
    if (m->fault == ALIASED_WRITE) m->page[1 - page] = *data;
    return 1;
}

static int flush_page(void *ctx, unsigned page) {
    struct medium *m = ctx;
    assert(page == m->target);
    ++m->flushes;
    if (m->fault == NO_FLUSH) return 0;
    if (m->fault == SWAP_AFTER_FLUSH) ++m->live.device[0];
    m->reading_back = 1;
    return 1;
}

static int bound(void *ctx, const struct qcom_macos_slot_binding *expected) {
    struct medium *m = ctx;
    return !memcmp(&m->live, expected, sizeof *expected);
}

static int verify(void *ctx, unsigned slot, const struct qcom_macos_slot_payload *payload) {
    struct medium *m = ctx;
    assert(slot < 2);
    if (m->fault == SWAP_DURING_VERIFY) ++m->live.disk[0];
    return !memcmp(&m->payload[slot], payload, sizeof *payload);
}

static const struct qcom_macos_slot_io io = {
    .ctx = &disk, .read = read_page, .write = write_page, .flush = flush_page,
    .bound = bound, .verify = verify
};

static void reopen(void) {
    disk.fault = OK;
    disk.reading_back = 0;
    assert(qcom_macos_slots_open(&slots, &io, &binding));
}

static void setup(void) {
    memset(&disk, 0, sizeof disk);
    disk.live = binding;
    disk.payload[0] = a;
    disk.payload[1] = b;
    assert(qcom_macos_slots_seed(&disk.page[0], &binding, QCOM_MACOS_SLOT_A, &a));
    disk.page[1] = disk.page[0];
    reopen();
}

static void stage(void) {
    setup();
    assert(qcom_macos_slots_stage(&slots, QCOM_MACOS_SLOT_B, &b));
    assert(slots.state.remaining == 3 && !slots.state.attempt && slots.state.stable == QCOM_MACOS_SLOT_A);
    assert(disk.target == 1 && disk.writes == 1 && disk.flushes == 1);
    reopen();
}

static void trial(unsigned number, const struct qcom_macos_slot_ack *ack) {
    uint64_t prior = slots.state.generation;
    unsigned old = slots.current;
    assert(qcom_macos_slots_select(&slots, ack, 0, &choice));
    assert(choice.slot == QCOM_MACOS_SLOT_B && choice.attempt > prior);
    assert(!memcmp(&choice.payload, &b, sizeof b));
    assert(disk.target == 1 - old && disk.page[old].state.generation == prior);
    reopen();
    assert(slots.state.attempt == choice.attempt && slots.state.remaining == 3 - number);
    assert(slots.state.stable == QCOM_MACOS_SLOT_A && slots.state.candidate == QCOM_MACOS_SLOT_B);
}

static void acknowledge(void) {
    struct boot_log_header log = {
        .version = 5, .header_bytes = sizeof log, .boot_id = 54,
        .first_lba = binding.log_first_4k, .window_blocks = 8192,
        .slots_written = 3, .rounds = 3, .state = 2
    };
    memcpy(log.magic, "SHLOG001", sizeof log.magic);
    struct qcom_macos_health sample = {.attempt = choice.attempt, .required = QcomMacosHealthAll};
    for (unsigned i = 1; i <= 3; ++i)
        qcom_macos_health_sample(&sample, i, QcomMacosHealthAll, 2, 0, 0);
    qcom_macos_health_encode(&health, &log, &sample);
    assert(qcom_macos_slots_receipt(&ready, &binding, &choice, log.boot_id));
}

static void stable(unsigned slot) {
    assert(slots.state.stable == slot && slots.state.candidate == QCOM_MACOS_SLOT_NONE);
    assert(!slots.state.attempt && !slots.state.remaining);
    unsigned before = disk.writes;
    reopen();
    assert(qcom_macos_slots_select(&slots, &proof, 0, &choice));
    assert(choice.slot == slot && !choice.attempt && disk.writes == before);
    assert(!memcmp(&choice.payload, &disk.payload[slot], sizeof choice.payload));
}

static void test_success_and_revert(void) {
    for (unsigned success = 1; success <= 3; ++success) {
        stage();
        for (unsigned i = 1; i <= success; ++i) trial(i, NULL);
        acknowledge();
        assert(qcom_macos_slots_select(&slots, &proof, 0, &choice));
        assert(choice.slot == QCOM_MACOS_SLOT_B && !choice.attempt);
        assert(!memcmp(&slots.state.payload[0], &a, sizeof a));
        stable(QCOM_MACOS_SLOT_B);
        assert(qcom_macos_slots_revert(&slots));
        stable(QCOM_MACOS_SLOT_A);
        assert(qcom_macos_slots_revert(&slots));
        stable(QCOM_MACOS_SLOT_B);
        disk.payload[0].release++;
        assert(!qcom_macos_slots_revert(&slots));
        reopen();
        stable(QCOM_MACOS_SLOT_B);
        assert(qcom_macos_slots_stage(&slots, QCOM_MACOS_SLOT_A, &disk.payload[0]));
        assert(qcom_macos_slots_select(&slots, &proof, 0, &choice));
        assert(choice.slot == QCOM_MACOS_SLOT_A && choice.attempt);
        acknowledge();
        assert(qcom_macos_slots_select(&slots, &proof, 0, &choice));
        stable(QCOM_MACOS_SLOT_A);
    }
}

static void test_budget_and_replay(void) {
    stage();
    trial(1, NULL);
    acknowledge();
    uint64_t first = choice.attempt;
    trial(2, NULL);
    trial(3, &proof);
    assert(qcom_macos_slots_select(&slots, &proof, 0, &choice));
    assert(choice.slot == QCOM_MACOS_SLOT_A && !choice.attempt);
    stable(QCOM_MACOS_SLOT_A);
    assert(!qcom_macos_slots_revert(&slots));
    reopen();
    assert(qcom_macos_slots_stage(&slots, QCOM_MACOS_SLOT_B, &b));
    trial(1, &proof);
    assert(choice.attempt > first);
    trial(2, &proof);
    acknowledge();
    assert(qcom_macos_slots_select(&slots, &proof, 1, &choice));
    stable(QCOM_MACOS_SLOT_A);

    stage();
    choice = (struct qcom_macos_slot_choice){.slot = QCOM_MACOS_SLOT_B, .attempt = slots.state.generation + 1, .payload = b};
    acknowledge();
    trial(1, &proof);
    assert(choice.attempt > health.attempt);
    trial(2, &proof);
}

static void test_lost_ticket(void) {
    stage();
    /* Two old log fragments can force the ticket to skip two values. */
    health.attempt = slots.state.generation + 1;
    ready.boot.attempt = health.attempt + 1;
    trial(1, &proof);
    assert(choice.attempt == ready.boot.attempt + 1);
    acknowledge();
    uint64_t lost = choice.attempt;
    disk.page[slots.current].crc ^= 1;
    reopen();
    assert(slots.degraded && qcom_macos_slots_select(&slots, NULL, 0, &choice));
    stable(QCOM_MACOS_SLOT_A);
    assert(qcom_macos_slots_stage(&slots, QCOM_MACOS_SLOT_B, &b));
    trial(1, NULL);
    assert(choice.attempt > lost);
    trial(2, &proof);
}

static void test_ack_binding(void) {
    /* Every byte of a freshly checksummed but stale identity must matter. */
    stage();
    trial(1, NULL);
    acknowledge();
    struct medium pending = disk;
    struct qcom_macos_slot_receipt good = ready;
    for (size_t i = 0; i < sizeof ready; ++i) {
        disk = pending;
        reopen();
        ready = good;
        ((uint8_t *)&ready)[i] ^= 1;
        if (i < offsetof(struct qcom_macos_slot_receipt, crc))
            ready.crc = qcom_macos_health_crc(&ready, offsetof(struct qcom_macos_slot_receipt, crc));
        trial(2, &proof);
    }
    ready = good;
    struct qcom_macos_health_block healthy = health;
    for (unsigned i = 0; i < 9; ++i) {
        disk = pending;
        reopen();
        struct qcom_macos_slot_ack ack = proof;
        health = healthy;
        switch (i) {
        case 0: ack.health = NULL; break;
        case 1: ack.ready = NULL; break;
        case 2: ++health.attempt; break;
        case 3: ++health.log.first_lba; break;
        case 4: health.data_state = 3; break;
        case 5: health.required = QcomMacosHealthInit; break;
        case 6: health.observed &= ~QcomMacosHealthUsb; break;
        case 7: ++health.log.boot_id; break;
        case 8: ++health.crc; break;
        }
        if (i != 8) health.crc = qcom_macos_health_crc(&health, offsetof(struct qcom_macos_health_block, crc));
        trial(2, &ack);
    }
}

static void test_guards(void) {
    setup();
    assert(!qcom_macos_slots_stage(&slots, QCOM_MACOS_SLOT_A, &a));
    reopen();
    struct qcom_macos_slot_payload other = b;
    ++other.build[0];
    disk.payload[1] = other;
    assert(!qcom_macos_slots_stage(&slots, QCOM_MACOS_SLOT_B, &other));
    reopen();
    assert(!qcom_macos_slots_stage(&slots, QCOM_MACOS_SLOT_B, &b));
    assert(!disk.writes);
    stage();
    assert(!qcom_macos_slots_stage(&slots, QCOM_MACOS_SLOT_B, &b));
    reopen();
    trial(1, NULL);
    acknowledge();
    disk.payload[1].sha256[3]++;
    assert(qcom_macos_slots_select(&slots, &proof, 0, &choice));
    stable(QCOM_MACOS_SLOT_A);
    disk.payload[0].sha256[0]++;
    assert(!qcom_macos_slots_select(&slots, NULL, 0, &choice));
    assert(choice.slot == QCOM_MACOS_SLOT_NONE);

    stage();
    struct qcom_macos_slots stale;
    assert(qcom_macos_slots_open(&stale, &io, &binding));
    trial(1, NULL);
    unsigned writes = disk.writes;
    assert(!qcom_macos_slots_select(&stale, NULL, 0, &choice));
    assert(disk.writes == writes && choice.slot == QCOM_MACOS_SLOT_NONE);
    ++disk.live.installation;
    assert(!qcom_macos_slots_select(&slots, NULL, 0, &choice));
    assert(disk.writes == writes && choice.slot == QCOM_MACOS_SLOT_NONE);
    assert(!qcom_macos_slots_open(&slots, &io, &disk.live));
    assert(!qcom_macos_slots_open(&slots, &io, &binding));
}

static void test_pages(void) {
    setup();
    memset(disk.page, 0, sizeof disk.page);
    assert(!qcom_macos_slots_open(&slots, &io, &binding));
    assert(!qcom_macos_slots_select(&slots, NULL, 0, &choice));
    assert(!disk.writes && choice.slot == QCOM_MACOS_SLOT_NONE);
    setup();
    disk.fault = NO_READ;
    assert(!qcom_macos_slots_open(&slots, &io, &binding));
    setup();
    disk.page[1].state.payload[0].release++;
    seal(&disk.page[1]);
    assert(!qcom_macos_slots_open(&slots, &io, &binding));
    setup();
    disk.page[1].state.generation = UINT64_MAX;
    seal(&disk.page[1]);
    reopen();
    assert(!qcom_macos_slots_stage(&slots, QCOM_MACOS_SLOT_B, &b));
    assert(!disk.writes);
    reopen();
    stable(QCOM_MACOS_SLOT_A);
    stage();
    disk.page[slots.current].state.generation = UINT64_MAX;
    seal(&disk.page[slots.current]);
    reopen();
    assert(!qcom_macos_slots_select(&slots, NULL, 0, &choice));
    assert(choice.slot == QCOM_MACOS_SLOT_NONE && disk.writes == 1);
    stage();
    disk.page[slots.current].state.remaining = 4;
    seal(&disk.page[slots.current]);
    assert(!qcom_macos_slots_open(&slots, &io, &binding));

    for (unsigned i = 0; i < 2; ++i) {
        stage();
        trial(1, NULL);
        trial(2, NULL);
        trial(3, NULL);
        disk.page[i].reserved[3700] ^= 1;
        reopen();
        assert(slots.degraded);
        assert(qcom_macos_slots_select(&slots, NULL, 0, &choice));
        assert(choice.slot == QCOM_MACOS_SLOT_A && disk.target == i);
        stable(QCOM_MACOS_SLOT_A);
    }
}

static void test_faults(void) {
    for (enum fault f = NO_WRITE; f <= SWAP_ON_READBACK; ++f) {
        stage();
        disk.fault = f;
        disk.cut = 2048;
        unsigned current = slots.current;
        struct qcom_macos_slot_page old = disk.page[current];
        assert(!qcom_macos_slots_select(&slots, NULL, 0, &choice));
        assert(choice.slot == QCOM_MACOS_SLOT_NONE && !choice.attempt);
        assert(!qcom_macos_slots_select(&slots, NULL, 0, &choice));
        if (f == SWAP_DURING_VERIFY) assert(disk.writes == 1);
        if (f != ALIASED_WRITE) assert(!memcmp(&old, &disk.page[current], sizeof old));
        disk.live = binding;
        reopen();
        assert(slots.state.stable == QCOM_MACOS_SLOT_A);
        assert(qcom_macos_slots_select(&slots, NULL, 1, &choice));
        stable(QCOM_MACOS_SLOT_A);
    }
}

static void test_cuts(void) {
    const unsigned cuts[] = {
        0, 1, 8, 9, 16, 24, 128, 256, 512, 1024, 1536, 2048, 2560, 3072, 3584, 4092, 4095
    };
    for (unsigned phase = 0; phase < 4; ++phase) {
        for (size_t i = 0; i < sizeof cuts / sizeof cuts[0]; ++i) {
            if (!phase) setup();
            else stage();
            if (phase >= 2) {
                trial(1, NULL);
                trial(2, NULL);
                trial(3, NULL);
                acknowledge();
            }
            disk.cut = cuts[i];
            disk.fault = TORN_WRITE;
            if (!phase) assert(!qcom_macos_slots_stage(&slots, QCOM_MACOS_SLOT_B, &b));
            else assert(!qcom_macos_slots_select(&slots, phase == 2 ? &proof : NULL, 0, &choice));
            reopen();
            assert(slots.state.stable == QCOM_MACOS_SLOT_A);
            /* With a zero-length prefix the old pair is still valid. A
             * retried charge may then go ahead. Let it fail unattended. */
            for (unsigned boots = 0; ; ++boots) {
                assert(boots <= QCOM_MACOS_SLOT_TRIALS);
                assert(qcom_macos_slots_select(&slots, NULL, 0, &choice));
                if (choice.slot == QCOM_MACOS_SLOT_A) break;
                assert(phase == 1 && choice.slot == QCOM_MACOS_SLOT_B && choice.attempt);
                reopen();
            }
            stable(QCOM_MACOS_SLOT_A);
        }
    }
}

/* The EFI fixture checks file modes, offsets, lengths and handle lifetime.
 * A real probe may use Block I/O only when all filesystem handles are shut. */
enum file_fault {
    FILE_OK, ABSENT, DIRECTORY, TRUNCATED, UNALLOCATED, WRONG_NAME, BAD_INFO,
    BAD_SEEK, SHORT_READ, READ_ONLY, SHORT_WRITE, FAILED_FLUSH, FAILED_CLOSE
};

static struct {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL fs;
    EFI_FILE_PROTOCOL root, file;
    struct qcom_macos_slot_layout live;
    enum file_fault fault;
    unsigned page, probes;
    int root_open, file_open, writing, positioned;
} efi;

static EFI_STATUS volume(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs, EFI_FILE_PROTOCOL **out) {
    assert(fs == &efi.fs && !efi.root_open && !efi.file_open);
    *out = &efi.root;
    efi.root_open = 1;
    return EFI_SUCCESS;
}

static EFI_STATUS open_file(EFI_FILE_PROTOCOL *root, EFI_FILE_PROTOCOL **out, CHAR16 *path,
                            UINT64 mode, UINT64 attrs) {
    assert(root == &efi.root && efi.root_open && !efi.file_open && !attrs);
    assert(mode == EFI_FILE_MODE_READ || mode == (EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE));
    if (efi.fault == ABSENT) return EFI_NOT_FOUND;
    if (!memcmp(path, QCOM_MACOS_SLOT_STATE0_PATH, sizeof QCOM_MACOS_SLOT_STATE0_PATH)) efi.page = 0;
    else {
        assert(!memcmp(path, QCOM_MACOS_SLOT_STATE1_PATH, sizeof QCOM_MACOS_SLOT_STATE1_PATH));
        efi.page = 1;
    }
    efi.writing = !!(mode & EFI_FILE_MODE_WRITE);
    efi.file_open = 1;
    efi.positioned = 0;
    *out = &efi.file;
    return EFI_SUCCESS;
}

static EFI_STATUS close_file(EFI_FILE_PROTOCOL *file) {
    if (file == &efi.root) {
        assert(efi.root_open);
        efi.root_open = 0;
    } else {
        assert(file == &efi.file && efi.file_open);
        efi.file_open = 0;
        if (efi.writing && efi.fault == FAILED_CLOSE) return EFI_DEVICE_ERROR;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS file_info(EFI_FILE_PROTOCOL *file, EFI_GUID *guid, UINTN *size, void *buffer) {
    assert(file == &efi.file && efi.file_open && !memcmp(guid, &gEfiFileInfoGuid, sizeof *guid));
    const CHAR16 *name = efi.page ? u"STATE1.BIN" : u"state0.bin";
    if (efi.fault == WRONG_NAME) name = u"STATE2.BIN";
    size_t needed = offsetof(EFI_FILE_INFO, FileName) + sizeof(u"STATE0.BIN");
    assert(*size >= needed);
    EFI_FILE_INFO *info = buffer;
    info->Size = *size = efi.fault == BAD_INFO ? 24 : needed;
    info->FileSize = efi.fault == TRUNCATED ? 4095 : 4096;
    info->PhysicalSize = efi.fault == UNALLOCATED ? 0 : 4096;
    if (efi.fault == DIRECTORY) info->Attribute = EFI_FILE_DIRECTORY;
    if (efi.fault == READ_ONLY) info->Attribute = 1;
    memcpy((uint8_t *)buffer + offsetof(EFI_FILE_INFO, FileName), name, sizeof(u"STATE0.BIN"));
    return EFI_SUCCESS;
}

static EFI_STATUS position(EFI_FILE_PROTOCOL *file, UINT64 offset) {
    assert(file == &efi.file && efi.file_open && !offset);
    if (efi.fault == BAD_SEEK) return EFI_DEVICE_ERROR;
    efi.positioned = 1;
    return EFI_SUCCESS;
}

static EFI_STATUS file_read(EFI_FILE_PROTOCOL *file, UINTN *size, void *out) {
    assert(file == &efi.file && efi.file_open && !efi.writing && efi.positioned && *size == 4096);
    if (efi.fault == SHORT_READ) --*size;
    memcpy(out, &disk.page[efi.page], *size);
    return EFI_SUCCESS;
}

static EFI_STATUS file_write(EFI_FILE_PROTOCOL *file, UINTN *size, void *data) {
    assert(file == &efi.file && efi.file_open && efi.writing && efi.positioned && *size == 4096);
    if (efi.fault == SHORT_WRITE) --*size;
    ++disk.writes;
    memcpy(&disk.page[efi.page], data, *size);
    return EFI_SUCCESS;
}

static EFI_STATUS file_flush(EFI_FILE_PROTOCOL *file) {
    assert(file == &efi.file && efi.file_open && efi.writing);
    ++disk.flushes;
    return efi.fault == FAILED_FLUSH ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static int probe(void *ctx, EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs,
                 const struct qcom_macos_slot_binding *expected, struct qcom_macos_slot_layout *live) {
    assert(fs == &efi.fs && !efi.root_open && !efi.file_open);
    ++efi.probes;
    *live = efi.live;
    return bound(ctx, expected);
}

static void test_efi(void) {
    efi.fs.OpenVolume = volume;
    efi.root = (EFI_FILE_PROTOCOL){.Open = open_file, .Close = close_file};
    efi.file = (EFI_FILE_PROTOCOL){
        .Close = close_file, .GetInfo = file_info, .SetPosition = position,
        .Read = file_read, .Write = file_write, .Flush = file_flush
    };
    const struct qcom_macos_slot_layout layout = {
        .esp_start = 1 << 20, .esp_bytes = 512 << 20, .page_start = {4 << 20, 5 << 20}
    };
    struct qcom_macos_slot_files files = {
        .fs = &efi.fs, .ctx = &disk, .probe = probe, .verify = verify, .layout = layout
    };
    struct qcom_macos_slot_io backend;
    files.layout.page_start[1] = layout.page_start[0];
    assert(!qcom_macos_slots_efi_io(&backend, &files));
    files.layout.page_start[1] += 2048;
    assert(!qcom_macos_slots_efi_io(&backend, &files));
    files.layout.page_start[1] = layout.esp_start + layout.esp_bytes;
    assert(!qcom_macos_slots_efi_io(&backend, &files));
    files.layout = layout;
    files.layout.esp_bytes = UINT64_MAX - 4095;
    assert(!qcom_macos_slots_efi_io(&backend, &files));
    files.layout = efi.live = layout;
    assert(qcom_macos_slots_efi_io(&backend, &files));
    for (enum file_fault f = ABSENT; f <= FAILED_CLOSE; ++f) {
        stage();
        efi.fault = f;
        if (f <= SHORT_READ) assert(!qcom_macos_slots_open(&slots, &backend, &binding));
        else {
            assert(qcom_macos_slots_open(&slots, &backend, &binding));
            assert(!qcom_macos_slots_select(&slots, NULL, 0, &choice));
            assert(choice.slot == QCOM_MACOS_SLOT_NONE);
        }
        if (f <= READ_ONLY) assert(disk.writes == 1);
        assert(!efi.file_open && !efi.root_open && !files.pending);
    }
    efi.fault = FILE_OK;
    setup();
    assert(qcom_macos_slots_open(&slots, &backend, &binding));
    efi.live.page_start[0] += 4096;
    assert(!qcom_macos_slots_stage(&slots, QCOM_MACOS_SLOT_B, &b));
    assert(!disk.writes);
    efi.live = layout;
    assert(qcom_macos_slots_open(&slots, &backend, &binding));
    assert(qcom_macos_slots_stage(&slots, QCOM_MACOS_SLOT_B, &b));
    assert(qcom_macos_slots_select(&slots, NULL, 0, &choice));
    assert(choice.slot == QCOM_MACOS_SLOT_B && choice.attempt);
    acknowledge();
    assert(qcom_macos_slots_open(&slots, &backend, &binding));
    assert(qcom_macos_slots_select(&slots, &proof, 0, &choice));
    assert(choice.slot == QCOM_MACOS_SLOT_B && !choice.attempt);
    assert(disk.writes == 3 && disk.flushes == 3 && efi.probes);
    assert(!efi.file_open && !efi.root_open && !files.pending);
}

int main(void) {
    test_success_and_revert();
    test_budget_and_replay();
    test_lost_ticket();
    test_ack_binding();
    test_guards();
    test_pages();
    test_faults();
    test_cuts();
    test_efi();
    puts("Q8B slots: A/B, QBH1 + userspace, rollback, faults, runtime binding and EFI files passed");
    return 0;
}
