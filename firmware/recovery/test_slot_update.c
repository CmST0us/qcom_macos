// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "slot_update.h"
#include "../loader/slot_payload.h"
#include "../../board/package/QcomMacosBootHealth.h"

/* Link with slot_update.c and boot_slots.c. Keep the real QBS1 state
 * machine and inject source/inspector and disk failures independently. */
enum fault {
    OK, NO_POOL, BAD_SEEK, SHORT_READ, READ_ERROR, EXTRA_BYTE, BAD_IMAGE,
    WRITE_ERROR, WRITE_WARNING, BAD_READBACK, STATE_ERROR
};
static const struct qcom_macos_slot_binding binding = {
    .device = {1}, .disk = {2}, .build = {3}, .installation = 4, .log_first_4k = 31237888
};
static const struct qcom_macos_slot_payload original = {.release = 5, .build = {3}, .sha256 = {6}};
static struct qcom_macos_slots slots;
static struct {
    struct qcom_macos_slot_page pages[2];
    struct qcom_macos_slot_payload disk[2], incoming;
    EFI_FILE_INFO info;
    UINT8 *pool;
    UINTN position;
    unsigned inspected, writes, commits, flushes;
    enum fault fault;
} mock;

static int read_page(void *ctx, unsigned page, struct qcom_macos_slot_page *out) {
    assert(ctx == &mock && page < 2);
    *out = mock.pages[page];
    return 1;
}

static int write_page(void *ctx, unsigned page, const struct qcom_macos_slot_page *data) {
    assert(ctx == &mock && page < 2 && !mock.pool);
    ++mock.commits;
    if (mock.fault == STATE_ERROR) return 0;
    mock.pages[page] = *data;
    return 1;
}

static int flush_page(void *ctx, unsigned page) {
    assert(ctx == &mock && page < 2);
    ++mock.flushes;
    return 1;
}

static int bound(void *ctx, const struct qcom_macos_slot_binding *expected) {
    return ctx == &mock && !memcmp(expected, &binding, sizeof binding);
}

static int verify(void *ctx, unsigned slot, const struct qcom_macos_slot_payload *payload) {
    assert(ctx == &mock && slot < 2);
    return !memcmp(&mock.disk[slot], payload, sizeof *payload);
}

static void reopen(void) {
    const struct qcom_macos_slot_io io = {
        .ctx = &mock, .read = read_page, .write = write_page, .flush = flush_page,
        .bound = bound, .verify = verify
    };
    assert(qcom_macos_slots_open(&slots, &io, &binding));
}

static void setup(unsigned stable) {
    assert(!mock.pool);
    memset(&mock, 0, sizeof mock);
    mock.info.Size = sizeof mock.info;
    mock.info.FileSize = QCOM_MACOS_SLOT_BYTES;
    mock.position = 123;
    mock.disk[stable] = original;
    mock.incoming = (struct qcom_macos_slot_payload){.release = 7, .build = {3}, .sha256 = {8}};
    assert(qcom_macos_slots_seed(&mock.pages[0], &binding, stable, &original));
    mock.pages[1] = mock.pages[0];
    reopen();
}

static EFI_STATUS allocate(EFI_MEMORY_TYPE type, UINTN bytes, void **pool) {
    assert(!mock.pool && type == EfiLoaderData && bytes == QCOM_MACOS_SLOT_BYTES);
    if (mock.fault == NO_POOL) return EFI_OUT_OF_RESOURCES;
    mock.pool = malloc(bytes);
    assert(mock.pool);
    *pool = mock.pool;
    return EFI_SUCCESS;
}

static EFI_STATUS release(void *pool) {
    assert(pool && pool == mock.pool);
    free(pool);
    mock.pool = NULL;
    return EFI_SUCCESS;
}

static EFI_STATUS get_info(EFI_FILE_PROTOCOL *file, EFI_GUID *guid, UINTN *size, void *buffer) {
    assert(file && !memcmp(guid, &gEfiFileInfoGuid, sizeof *guid) && *size >= sizeof mock.info);
    *size = sizeof mock.info;
    memcpy(buffer, &mock.info, *size);
    return EFI_SUCCESS;
}

static EFI_STATUS seek(EFI_FILE_PROTOCOL *file, UINT64 offset) {
    assert(file && !offset);
    mock.position = offset;
    return mock.fault == BAD_SEEK ? EFI_UNSUPPORTED : EFI_SUCCESS;
}

static EFI_STATUS read_file(EFI_FILE_PROTOCOL *file, UINTN *size, void *data) {
    assert(file && *size && mock.pool);
    if (mock.position == QCOM_MACOS_SLOT_BYTES) {
        *size = mock.fault == EXTRA_BYTE;
        return EFI_SUCCESS;
    }
    assert(*size <= QCOM_MACOS_SLOT_BYTES - mock.position && data == mock.pool + mock.position);
    mock.position += *size;
    if (mock.position == QCOM_MACOS_SLOT_BYTES) {
        if (mock.fault == READ_ERROR) return EFI_TIMEOUT;
        if (mock.fault == SHORT_READ) --*size;
    }
    return EFI_SUCCESS;
}

EFI_STATUS qcom_macos_slot_inspect(const void *data, UINTN bytes, struct qcom_macos_slot_payload *payload) {
    assert(data == mock.pool && bytes == QCOM_MACOS_SLOT_BYTES && mock.position == bytes);
    assert(!mock.writes && !mock.commits);
    ++mock.inspected;
    if (mock.fault == BAD_IMAGE) return EFI_INVALID_PARAMETER;
    *payload = mock.incoming;
    return EFI_SUCCESS;
}

static EFI_STATUS write_slot(void *ctx, unsigned slot, const void *data, UINTN bytes,
                             const struct qcom_macos_slot_payload *payload) {
    assert(ctx == &mock && slot == 1 - slots.state.stable && slots.state.candidate == QCOM_MACOS_SLOT_NONE);
    assert(mock.inspected == 1 && !mock.writes && !mock.commits);
    assert(data == mock.pool && bytes == QCOM_MACOS_SLOT_BYTES && !memcmp(payload, &mock.incoming, sizeof *payload));
    ++mock.writes;
    if (mock.fault == WRITE_ERROR) return EFI_TIMEOUT;
    if (mock.fault == WRITE_WARNING) return 1;
    mock.disk[slot] = *payload;
    if (mock.fault == BAD_READBACK) mock.disk[slot].sha256[31] ^= 1;
    return EFI_SUCCESS;
}

static EFI_BOOT_SERVICES services = {.AllocatePool = allocate, .FreePool = release};
static EFI_FILE_PROTOCOL source = {.GetInfo = get_info, .SetPosition = seek, .Read = read_file};

static EFI_STATUS update(void) {
    EFI_STATUS status = recovery_slot_update(&services, &slots, &source, write_slot, &mock);
    assert(!mock.pool);
    return status;
}

static void confirm_trial(unsigned target) {
    struct qcom_macos_slot_choice choice;
    assert(qcom_macos_slots_select(&slots, NULL, 0, &choice) && choice.slot == target && choice.attempt);
    struct boot_log_header log = {
        .version = 5, .header_bytes = sizeof log, .boot_id = 42,
        .first_lba = binding.log_first_4k, .window_blocks = 8192,
        .slots_written = 3, .rounds = 3, .state = 2
    };
    memcpy(log.magic, "SHLOG001", sizeof log.magic);
    struct qcom_macos_health sample = {.attempt = choice.attempt, .required = QcomMacosHealthAll};
    for (unsigned i = 1; i <= log.rounds; ++i)
        qcom_macos_health_sample(&sample, i, QcomMacosHealthAll, 2, 0, 0);
    struct qcom_macos_health_block health;
    struct qcom_macos_slot_receipt ready;
    qcom_macos_health_encode(&health, &log, &sample);
    assert(qcom_macos_slots_receipt(&ready, &binding, &choice, log.boot_id));
    const struct qcom_macos_slot_ack ack = {.health = &health, .ready = &ready};
    assert(qcom_macos_slots_select(&slots, &ack, 0, &choice) && choice.slot == target && !choice.attempt);
}

static void round_trip(unsigned stable) {
    setup(stable);
    unsigned target = 1 - stable;
    assert(update() == EFI_SUCCESS);
    assert(mock.writes == 1 && mock.commits == 1 && mock.flushes == 1);
    assert(!memcmp(&mock.disk[stable], &original, sizeof original));
    reopen();
    assert(slots.state.stable == stable && slots.state.candidate == target);
    assert(slots.state.remaining == QCOM_MACOS_SLOT_TRIALS && !slots.state.attempt);
    assert(update() == EFI_NOT_READY && recovery_slot_revert(&slots) == EFI_NOT_READY);
    assert(mock.inspected == 1 && mock.writes == 1 && mock.commits == 1);
    reopen();
    confirm_trial(target);
    reopen();
    assert(slots.state.stable == target && recovery_slot_revert(&slots) == EFI_SUCCESS);
    reopen();
    assert(slots.state.stable == stable && slots.state.candidate == QCOM_MACOS_SLOT_NONE);
    assert(mock.writes == 1 && mock.commits == 4 && mock.flushes == 4);
    mock.disk[target].sha256[0] ^= 1;
    assert(EFI_ERROR(recovery_slot_revert(&slots)) && mock.commits == 4);
}

static void refusals(void) {
    setup(QCOM_MACOS_SLOT_A);
    assert(recovery_slot_revert(&slots) == EFI_NOT_FOUND && !mock.commits);
    assert(recovery_slot_revert(NULL) == EFI_INVALID_PARAMETER);
    assert(recovery_slot_update(&services, &slots, &source, NULL, NULL) == EFI_INVALID_PARAMETER);
    slots.opened = 0;
    assert(update() == EFI_NOT_READY && recovery_slot_revert(&slots) == EFI_NOT_READY);
    reopen();
    mock.info.FileSize--;
    assert(update() == EFI_INVALID_PARAMETER);
    mock.info.FileSize += 2;
    assert(update() == EFI_INVALID_PARAMETER);
    mock.info.FileSize--;
    mock.info.Attribute = EFI_FILE_DIRECTORY;
    assert(update() == EFI_INVALID_PARAMETER && !mock.inspected && !mock.writes);

    setup(QCOM_MACOS_SLOT_A);
    mock.incoming.build[31] ^= 1;
    assert(update() == EFI_INVALID_PARAMETER && !mock.writes);
    setup(QCOM_MACOS_SLOT_A);
    mock.incoming.release = original.release;
    assert(update() == EFI_INVALID_PARAMETER && !mock.writes);
    setup(QCOM_MACOS_SLOT_A);
    memcpy(mock.incoming.sha256, original.sha256, sizeof original.sha256);
    assert(update() == EFI_INVALID_PARAMETER && !mock.writes);
    setup(QCOM_MACOS_SLOT_A);
    memset(mock.incoming.sha256, 0, sizeof mock.incoming.sha256);
    assert(update() == EFI_INVALID_PARAMETER && !mock.writes);
    setup(QCOM_MACOS_SLOT_A);
    mock.pages[1].state.generation = UINT64_MAX - QCOM_MACOS_SLOT_TRIALS;
    mock.pages[1].crc = qcom_macos_health_crc(&mock.pages[1], offsetof(struct qcom_macos_slot_page, crc));
    reopen();
    assert(update() == EFI_NOT_READY && !mock.writes);
    setup(QCOM_MACOS_SLOT_A);
    mock.disk[0].sha256[31] ^= 1;
    assert(EFI_ERROR(update()) && !mock.writes);

    /* A handle opened when A was stable must never overwrite a now-live B. */
    setup(QCOM_MACOS_SLOT_A);
    mock.disk[1] = original;
    assert(qcom_macos_slots_seed(&mock.pages[0], &binding, QCOM_MACOS_SLOT_B, &original));
    mock.pages[1] = mock.pages[0];
    assert(EFI_ERROR(update()) && !mock.writes && !mock.commits);
}

static void failures(void) {
    for (enum fault f = NO_POOL; f <= STATE_ERROR; ++f) {
        setup(QCOM_MACOS_SLOT_A);
        mock.fault = f;
        EFI_STATUS status = update();
        assert(EFI_ERROR(status));
        if (f == READ_ERROR || f == WRITE_ERROR) assert(status == EFI_TIMEOUT);
        assert(mock.inspected == (unsigned)(f >= BAD_IMAGE));
        assert(mock.writes == (unsigned)(f >= WRITE_ERROR));
        assert(mock.commits == (unsigned)(f == STATE_ERROR) && !mock.flushes);
        reopen();
        assert(slots.state.stable == QCOM_MACOS_SLOT_A && slots.state.candidate == QCOM_MACOS_SLOT_NONE);
        assert(!memcmp(&mock.disk[0], &original, sizeof original));
    }
}

int main(void) {
    round_trip(QCOM_MACOS_SLOT_A);
    round_trip(QCOM_MACOS_SLOT_B);
    refusals();
    failures();
    puts("Recovery slot update, trial confirmation, manual revert and failure paths passed");
    return 0;
}
