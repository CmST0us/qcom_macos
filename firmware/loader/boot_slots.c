// SPDX-License-Identifier: MIT
#include "boot_slots.h"
#include <stddef.h>
#include "../probe/uefi.h"

/* Q8BStart supplies these freestanding primitives. */
void *memcpy(void *dst, const void *src, size_t size);
void *memset(void *dst, int value, size_t size);
#include "../../board/package/QcomMacosBootHealth.h"

enum {
    SLOT_MAGIC = 0x31534251,     /* QBS1 */
    SLOT_VERSION = 1,
    READY_MAGIC = 0x31524251     /* QBR1 */
};

_Static_assert(sizeof(struct qcom_macos_slot_binding) == 112, "QBS1 binding");
_Static_assert(sizeof(struct qcom_macos_slot_payload) == 72, "QBS1 payload");
_Static_assert(sizeof(struct qcom_macos_slot_state) == 288, "QBS1 state");
_Static_assert(sizeof(struct qcom_macos_slot_page) == QCOM_MACOS_SLOT_PAGE_BYTES, "QBS1 page");
_Static_assert(offsetof(struct qcom_macos_slot_page, crc) == 4092, "QBS1 checksum");
_Static_assert(sizeof(struct qcom_macos_slot_receipt) == 216, "QBR1 receipt");
_Static_assert(offsetof(struct qcom_macos_slot_receipt, crc) == 212, "QBR1 checksum");

static int equal(const void *left, const void *right, size_t size) {
    const uint8_t *a = left, *b = right;
    for (size_t i = 0; i < size; ++i)
        if (a[i] != b[i]) return 0;
    return 1;
}

static int nonzero(const void *data, size_t size) {
    const uint8_t *bytes = data;
    for (size_t i = 0; i < size; ++i)
        if (bytes[i]) return 1;
    return 0;
}

static int valid_binding(const struct qcom_macos_slot_binding *binding) {
    return binding && binding->installation && binding->log_first_4k &&
           nonzero(binding->device, sizeof binding->device) &&
           nonzero(binding->disk, sizeof binding->disk) &&
           nonzero(binding->build, sizeof binding->build);
}

static int valid_payload(const struct qcom_macos_slot_binding *binding, const struct qcom_macos_slot_payload *payload) {
    return payload && payload->release && nonzero(payload->sha256, sizeof payload->sha256) &&
           equal(binding->build, payload->build, sizeof binding->build);
}

static int valid_state(const struct qcom_macos_slot_state *state) {
    if (!state->generation || state->reserved || state->stable > QCOM_MACOS_SLOT_B ||
        !valid_binding(&state->binding)) return 0;
    const struct qcom_macos_slot_payload *stable = &state->payload[state->stable];
    const struct qcom_macos_slot_payload *other = &state->payload[1 - state->stable];
    if (!valid_payload(&state->binding, stable)) return 0;
    if (state->candidate != QCOM_MACOS_SLOT_NONE || nonzero(other, sizeof *other)) {
        if (!valid_payload(&state->binding, other) || other->release == stable->release ||
            equal(other->sha256, stable->sha256, sizeof other->sha256)) return 0;
    }
    if (state->candidate == QCOM_MACOS_SLOT_NONE) return !state->remaining && !state->attempt;
    if (state->candidate != 1 - state->stable || state->remaining > QCOM_MACOS_SLOT_TRIALS ||
        state->generation < 2 + QCOM_MACOS_SLOT_TRIALS - state->remaining) return 0;
    if (state->remaining == QCOM_MACOS_SLOT_TRIALS) return !state->attempt;
    return state->attempt == state->generation;
}

static void encode(struct qcom_macos_slot_page *page, const struct qcom_macos_slot_state *state) {
    memset(page, 0, sizeof *page);
    page->magic = SLOT_MAGIC;
    page->version = SLOT_VERSION;
    page->state = *state;
    page->crc = qcom_macos_health_crc(page, offsetof(struct qcom_macos_slot_page, crc));
}

static int canonical(const struct qcom_macos_slot_page *page) {
    return page->magic == SLOT_MAGIC && page->version == SLOT_VERSION &&
           !nonzero(page->reserved, sizeof page->reserved) && valid_state(&page->state);
}

int qcom_macos_slots_seed(struct qcom_macos_slot_page *page, const struct qcom_macos_slot_binding *binding,
                   unsigned stable, const struct qcom_macos_slot_payload *payload) {
    if (!page || stable > QCOM_MACOS_SLOT_B || !valid_binding(binding) || !valid_payload(binding, payload))
        return 0;
    struct qcom_macos_slot_state state = {
        .generation = 1, .binding = *binding, .stable = stable, .candidate = QCOM_MACOS_SLOT_NONE
    };
    state.payload[stable] = *payload;
    encode(page, &state);
    return 1;
}

/* An unreadable file may hide a newer page. Only a complete read with a
 * damaged checksum is recoverable. Never mask a foreign or incompatible
 * checksummed page by selecting a stale copy. */
static int latest(struct qcom_macos_slots *slots, const struct qcom_macos_slot_binding *binding,
                  struct qcom_macos_slot_state *state, unsigned *current, unsigned *degraded) {
    const struct qcom_macos_slot_io *io = &slots->io;
    struct qcom_macos_slot_page *page = &slots->scratch;
    if (io->bound(io->ctx, binding) != 1) return 0;
    unsigned valid = 0;
    for (unsigned i = 0; i < 2; ++i) {
        if (io->read(io->ctx, i, page) != 1) return 0;
        if (page->crc != qcom_macos_health_crc(page, offsetof(struct qcom_macos_slot_page, crc))) continue;
        if (!canonical(page) || !equal(&page->state.binding, binding, sizeof *binding)) return 0;
        if (valid && page->state.generation == state->generation &&
            !equal(&page->state, state, sizeof *state)) return 0;
        if (!valid || page->state.generation > state->generation) {
            *state = page->state;
            *current = i;
        }
        ++valid;
    }
    *degraded = valid == 1;
    return valid && io->bound(io->ctx, binding) == 1;
}

int qcom_macos_slots_open(struct qcom_macos_slots *slots, const struct qcom_macos_slot_io *io,
                   const struct qcom_macos_slot_binding *binding) {
    if (!slots) return 0;
    slots->opened = 0;
    if (!io || !io->read || !io->write || !io->flush || !io->bound || !io->verify ||
        !valid_binding(binding)) return 0;
    slots->io = *io;
    slots->opened = latest(slots, binding, &slots->state, &slots->current, &slots->degraded);
    return slots->opened;
}

/* Invalidate the cached decision on every failed operation. In particular a
 * failed flush or readback has an unknown commit outcome and needs a reopen. */
static int begin(struct qcom_macos_slots *slots) {
    if (!slots || !slots->opened) return 0;
    slots->opened = 0;
    return valid_state(&slots->state) && slots->io.bound(slots->io.ctx, &slots->state.binding) == 1;
}

static int unchanged(struct qcom_macos_slots *slots) {
    struct qcom_macos_slot_state disk;
    unsigned current, degraded;
    return latest(slots, &slots->state.binding, &disk, &current, &degraded) &&
           current == slots->current && degraded == slots->degraded &&
           equal(&disk, &slots->state, sizeof disk);
}

static int commit(struct qcom_macos_slots *slots, const struct qcom_macos_slot_state *next) {
    const struct qcom_macos_slot_io *io = &slots->io;
    if (next->generation <= slots->state.generation || !valid_state(next) || !unchanged(slots))
        return 0;
    unsigned target = 1 - slots->current;
    encode(&slots->scratch, next);
    if (io->write(io->ctx, target, &slots->scratch) != 1 || io->flush(io->ctx, target) != 1)
        return 0;

    /* Re-open both records. The new page must be canonical and exactly the
     * state we wrote, and the old page must still be available. */
    if (io->bound(io->ctx, &next->binding) != 1) return 0;
    struct qcom_macos_slot_page *page = &slots->scratch;
    for (unsigned i = 0; i < 2; ++i) {
        const struct qcom_macos_slot_state *expected = i == target ? next : &slots->state;
        if (io->read(io->ctx, i, page) != 1 || !canonical(page) ||
            page->crc != qcom_macos_health_crc(page, offsetof(struct qcom_macos_slot_page, crc)) ||
            !equal(&page->state, expected, sizeof *expected)) return 0;
    }
    if (io->bound(io->ctx, &next->binding) != 1) return 0;
    slots->state = *next;
    slots->current = target;
    slots->degraded = 0;
    slots->opened = 1;
    return 1;
}

static int verified(struct qcom_macos_slots *slots, unsigned slot, const struct qcom_macos_slot_payload *payload) {
    return slots->io.verify(slots->io.ctx, slot, payload) == 1;
}

int qcom_macos_slots_stage(struct qcom_macos_slots *slots, unsigned slot, const struct qcom_macos_slot_payload *payload) {
    if (!begin(slots)) return 0;
    struct qcom_macos_slot_state next = slots->state;
    if (slot != 1 - next.stable || next.candidate != QCOM_MACOS_SLOT_NONE ||
        next.generation > UINT64_MAX - (QCOM_MACOS_SLOT_TRIALS + 2) || !valid_payload(&next.binding, payload))
        return 0;
    next.payload[slot] = *payload;
    next.candidate = slot;
    next.remaining = QCOM_MACOS_SLOT_TRIALS;
    ++next.generation;
    return valid_state(&next) && verified(slots, next.stable, &next.payload[next.stable]) &&
           verified(slots, slot, &next.payload[slot]) && commit(slots, &next);
}

int qcom_macos_slots_receipt(struct qcom_macos_slot_receipt *out, const struct qcom_macos_slot_binding *binding,
                      const struct qcom_macos_slot_choice *boot, uint64_t boot_id) {
    if (!out || !valid_binding(binding) || !boot || boot->slot > QCOM_MACOS_SLOT_B || !boot->attempt ||
        !valid_payload(binding, &boot->payload) || !boot_id) return 0;
    out->binding = *binding;
    out->boot = *boot;
    out->boot_id = boot_id;
    out->magic = READY_MAGIC;
    out->crc = qcom_macos_health_crc(out, offsetof(struct qcom_macos_slot_receipt, crc));
    return 1;
}

static int confirmed(const struct qcom_macos_slot_state *state, const struct qcom_macos_slot_ack *ack) {
    if (!state->attempt || !ack || !ack->ready || !ack->health) return 0;
    const struct qcom_macos_slot_receipt *ready = ack->ready;
    return ready->magic == READY_MAGIC &&
           ready->crc == qcom_macos_health_crc(ready, offsetof(struct qcom_macos_slot_receipt, crc)) &&
           ready->boot_id == ack->health->log.boot_id &&
           equal(&ready->binding, &state->binding, sizeof state->binding) &&
           ready->boot.slot == state->candidate && ready->boot.attempt == state->attempt &&
           equal(&ready->boot.payload, &state->payload[state->candidate], sizeof ready->boot.payload) &&
           ack->health->data_state == 2 &&
           qcom_macos_health_matches(ack->health, state->binding.log_first_4k, state->attempt, QcomMacosHealthAll);
}

/* Use the monotonically increasing generation as the ticket. Skip both
 * observed IDs even if only a fragment of an earlier receipt survived.
 * Always reserve one more generation for promotion or rollback. */
static int charge(struct qcom_macos_slot_state *next, const struct qcom_macos_slot_ack *ack) {
    uint64_t id = next->generation;
    do {
        if (id >= UINT64_MAX - 1) return 0;
        ++id;
    } while (ack && ((ack->health && ack->health->attempt == id) ||
                     (ack->ready && ack->ready->boot.attempt == id)));
    next->generation = id;
    next->attempt = id;
    --next->remaining;
    return 1;
}

static int resolve_candidate(struct qcom_macos_slots *slots, struct qcom_macos_slot_state *next,
                             const struct qcom_macos_slot_ack *ack, int force_stable) {
    /* A missing newer page might already have spent the last ticket. */
    unsigned pending = next->candidate;
    int usable = !force_stable && !slots->degraded && verified(slots, pending, &next->payload[pending]);
    if (usable && confirmed(next, ack)) {
        next->stable = pending;
    } else if (usable && next->remaining && charge(next, ack)) {
        return 1;
    } else {
        next->payload[pending] = (struct qcom_macos_slot_payload){0};
    }
    if (next->generation == UINT64_MAX) return 0;
    ++next->generation;
    /* The lost trial could have skipped two observed IDs in charge().
     * Retire that whole range even if both receipts have since disappeared. */
    if (slots->degraded) {
        if (next->generation > UINT64_MAX - 2) next->generation = UINT64_MAX;
        else next->generation += 2;
    }
    next->candidate = QCOM_MACOS_SLOT_NONE;
    next->attempt = 0;
    next->remaining = 0;
    return 1;
}

int qcom_macos_slots_select(struct qcom_macos_slots *slots, const struct qcom_macos_slot_ack *ack,
                     int force_stable, struct qcom_macos_slot_choice *choice) {
    if (!choice) return 0;
    *choice = (struct qcom_macos_slot_choice){.slot = QCOM_MACOS_SLOT_NONE};
    if (!begin(slots)) return 0;
    struct qcom_macos_slot_state next = slots->state;
    if (!verified(slots, next.stable, &next.payload[next.stable])) return 0;
    if (next.candidate == QCOM_MACOS_SLOT_NONE) {
        if (!unchanged(slots)) return 0;
        slots->opened = 1;
    } else {
        if (!resolve_candidate(slots, &next, ack, force_stable) || !commit(slots, &next)) return 0;
    }
    unsigned selected = next.candidate == QCOM_MACOS_SLOT_NONE ? next.stable : next.candidate;
    choice->slot = selected;
    choice->attempt = next.attempt;
    choice->payload = next.payload[selected];
    return 1;
}

int qcom_macos_slots_revert(struct qcom_macos_slots *slots) {
    if (!begin(slots)) return 0;
    struct qcom_macos_slot_state next = slots->state;
    if (next.candidate != QCOM_MACOS_SLOT_NONE || next.generation == UINT64_MAX) return 0;
    next.stable = 1 - next.stable;
    ++next.generation;
    return valid_state(&next) && verified(slots, next.stable, &next.payload[next.stable]) &&
           commit(slots, &next);
}

static int valid_layout(const struct qcom_macos_slot_layout *layout) {
    if (!layout->esp_start || layout->esp_start % QCOM_MACOS_SLOT_PAGE_BYTES ||
        layout->esp_bytes < 2 * QCOM_MACOS_SLOT_PAGE_BYTES || layout->esp_bytes % QCOM_MACOS_SLOT_PAGE_BYTES ||
        layout->esp_start > UINT64_MAX - layout->esp_bytes ||
        layout->page_start[0] == layout->page_start[1]) return 0;
    for (unsigned i = 0; i < 2; ++i) {
        uint64_t start = layout->page_start[i];
        if (start % QCOM_MACOS_SLOT_PAGE_BYTES || start <= layout->esp_start ||
            start - layout->esp_start > layout->esp_bytes - QCOM_MACOS_SLOT_PAGE_BYTES) return 0;
    }
    return 1;
}

static int files_bound(void *ctx, const struct qcom_macos_slot_binding *binding) {
    struct qcom_macos_slot_files *files = ctx;
    struct qcom_macos_slot_layout live = {0};
    return !files->pending && files->probe(files->ctx, files->fs, binding, &live) == 1 &&
           valid_layout(&live) && equal(&live, &files->layout, sizeof live);
}

static int files_verify(void *ctx, unsigned slot, const struct qcom_macos_slot_payload *payload) {
    struct qcom_macos_slot_files *files = ctx;
    return !files->pending && files->verify(files->ctx, slot, payload) == 1;
}

static int allocated_page(EFI_FILE_PROTOCOL *file, unsigned page, int writing) {
    union { EFI_FILE_INFO info; UINT8 bytes[256]; } buffer = {0};
    EFI_GUID guid = gEfiFileInfoGuid;
    UINTN size = sizeof buffer;
    static const CHAR16 names[][11] = {u"STATE0.BIN", u"STATE1.BIN"};
    const EFI_FILE_INFO *info = &buffer.info;
    if (file->GetInfo(file, &guid, &size, &buffer) != EFI_SUCCESS || size > sizeof buffer ||
        info->Size > size || info->Size < offsetof(EFI_FILE_INFO, FileName) + sizeof names[0] ||
        info->FileSize != QCOM_MACOS_SLOT_PAGE_BYTES || info->PhysicalSize != QCOM_MACOS_SLOT_PAGE_BYTES ||
        (info->Attribute & EFI_FILE_DIRECTORY) || (writing && (info->Attribute & 1))) return 0;
    const CHAR16 *name = (const CHAR16 *)(buffer.bytes + offsetof(EFI_FILE_INFO, FileName));
    for (unsigned i = 0; i < sizeof names[0] / sizeof(CHAR16); ++i) {
        CHAR16 c = name[i];
        if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
        if (c != names[page][i]) return 0;
    }
    return 1;
}

static EFI_FILE_PROTOCOL *open_page(struct qcom_macos_slot_files *files, unsigned page, int writing) {
    static const CHAR16 *const paths[] = {QCOM_MACOS_SLOT_STATE0_PATH, QCOM_MACOS_SLOT_STATE1_PATH};
    if (page >= 2 || files->pending) return NULL;
    EFI_FILE_PROTOCOL *root = NULL, *file = NULL;
    if (files->fs->OpenVolume(files->fs, &root) != EFI_SUCCESS || !root) return NULL;
    UINT64 mode = EFI_FILE_MODE_READ;
    if (writing) mode |= EFI_FILE_MODE_WRITE;
    EFI_STATUS status = root->Open(root, &file, (CHAR16 *)paths[page], mode, 0);
    EFI_STATUS closed = root->Close(root);
    if (status != EFI_SUCCESS || !file) return NULL;
    if (closed != EFI_SUCCESS || !allocated_page(file, page, writing) ||
        file->SetPosition(file, 0) != EFI_SUCCESS) {
        file->Close(file);
        return NULL;
    }
    return file;
}

static int files_read(void *ctx, unsigned page, struct qcom_macos_slot_page *out) {
    EFI_FILE_PROTOCOL *file = open_page(ctx, page, 0);
    if (!file) return 0;
    UINTN bytes = sizeof *out;
    EFI_STATUS status = file->Read(file, &bytes, out);
    return file->Close(file) == EFI_SUCCESS && status == EFI_SUCCESS && bytes == sizeof *out;
}

static int files_write(void *ctx, unsigned page, const struct qcom_macos_slot_page *data) {
    struct qcom_macos_slot_files *files = ctx;
    if (!files_bound(files, &data->state.binding)) return 0;
    EFI_FILE_PROTOCOL *file = open_page(files, page, 1);
    if (!file) return 0;
    UINTN bytes = sizeof *data;
    if (file->Write(file, &bytes, (void *)data) != EFI_SUCCESS || bytes != sizeof *data) {
        file->Close(file);
        return 0;
    }
    files->pending = file;
    files->pending_page = page;
    return 1;
}

static int files_flush(void *ctx, unsigned page) {
    struct qcom_macos_slot_files *files = ctx;
    EFI_FILE_PROTOCOL *file = files->pending;
    if (!file) return 0;
    files->pending = NULL;
    EFI_STATUS status = file->Flush(file);
    return file->Close(file) == EFI_SUCCESS && status == EFI_SUCCESS && page == files->pending_page;
}

int qcom_macos_slots_efi_io(struct qcom_macos_slot_io *io, struct qcom_macos_slot_files *files) {
    if (!io || !files || !files->fs || !files->fs->OpenVolume || files->pending ||
        !files->probe || !files->verify || !valid_layout(&files->layout)) return 0;
    *io = (struct qcom_macos_slot_io){
        .ctx = files, .read = files_read, .write = files_write, .flush = files_flush,
        .bound = files_bound, .verify = files_verify
    };
    return 1;
}
