// SPDX-License-Identifier: MIT
#include "slot_media.h"
#include "slot_update.h"
#include "../loader/slot_manager.h"
#include "../loader/boot_log_reader.h"
#include "transaction.h"

struct update_index {
    UINT8 magic[8];
    UINT64 release;
    UINT8 payload[32], boot_index[32];
};
_Static_assert(sizeof(struct update_index) == 80, "Q8BUPD01 index");

static EFI_STATUS open_slots(EFI_SYSTEM_TABLE *system, const struct recovery_io *io,
                             struct qcom_macos_slot_manager **out) {
    EFI_BOOT_SERVICES *bs = system->BootServices;
    struct boot_log_partition target;
    if (!boot_log_device(bs, io->target, &target) || target.hd) return EFI_UNSUPPORTED;
    EFI_HANDLE *handles = NULL, esp = NULL;
    UINTN count = 0;
    EFI_STATUS status = bs->LocateHandleBuffer(ByProtocol, (EFI_GUID *)&gEfiBlockIoProtocolGuid,
                                               NULL, &count, &handles);
    if (status) return status;
    for (UINTN i = 0; i < count; ++i) {
        struct boot_log_partition part;
        if (!boot_log_path(bs, handles[i], &part) || part.hd->PartitionNumber != 1 ||
            part.parent_bytes != target.parent_bytes || !boot_log_same_parent(target.path, &part))
            continue;
        if (esp) {
            esp = NULL;
            break;
        }
        esp = handles[i];
    }
    bs->FreePool(handles);
    if (!esp) return EFI_NOT_FOUND;
    return qcom_macos_slot_manager_open_existing(system, esp, out);
}

static int read_index(EFI_FILE_PROTOCOL *source, const UINT8 boot_index[32], struct update_index *index) {
    EFI_FILE_PROTOCOL *file = NULL;
    if (source->Open(source, &file, u"SLOTS.IDX", EFI_FILE_MODE_READ, 0)) return 0;
    UINT8 extra;
    UINTN size = sizeof(*index), tail = 1;
    int ok = !file->Read(file, &size, index) && size == sizeof(*index) &&
             !file->Read(file, &tail, &extra) && !tail;
    return file->Close(file) == EFI_SUCCESS && ok && index->release &&
           boot_log_equal(index->magic, "Q8BUPD01", 8) && boot_log_equal(index->boot_index, boot_index, 32);
}

int recovery_slot_index_digest(EFI_FILE_PROTOCOL *source, const UINT8 boot_index[32], UINT8 digest[32]) {
    struct update_index index;
    if (!read_index(source, boot_index, &index)) return 0;
    nvme_digest(&index, sizeof(index), digest);
    return 1;
}

EFI_STATUS recovery_boot_preflight(EFI_SYSTEM_TABLE *system, const struct recovery_io *io,
                                   EFI_FILE_PROTOCOL *source, const UINT8 boot_index[32], int require_slots) {
    EFI_FILE_PROTOCOL *file = NULL;
    EFI_STATUS status = source->Open(source, &file, u"SLOTS.IDX", EFI_FILE_MODE_READ, 0);
    if (status == EFI_NOT_FOUND && !require_slots) return EFI_SUCCESS;
    if (status) return status;
    status = file->Close(file);
    if (status) return status;
    struct update_index index;
    if (!read_index(source, boot_index, &index)) return EFI_INVALID_PARAMETER;
    if (!qcom_macos_slot_manager_machine_ready(system) || !recovery_known_controller(io->identity)) {
        system->ConOut->OutputString(system->ConOut, u"Recovery: A/B requires board and controller identity.\r\n");
        return EFI_UNSUPPORTED;
    }
    return EFI_SUCCESS;
}

void recovery_probe_slots(EFI_SYSTEM_TABLE *system, struct qcom_macos_recovery_disk *disk,
                          const struct recovery_io *io, EFI_FILE_PROTOCOL *source,
                          const UINT8 boot_index[32]) {
    struct qcom_macos_slot_manager *manager = NULL;
    if (!disk->installed || open_slots(system, io, &manager)) return;
    struct qcom_macos_slots *slots = qcom_macos_slot_manager_slots(manager);
    const struct qcom_macos_slot_state *state = &slots->state;
    disk->active_release = state->payload[state->stable].release;
    disk->slots = *qcom_macos_slot_manager_extents(manager);
    disk->trial_pending = state->candidate != QCOM_MACOS_SLOT_NONE;
    disk->slot_degraded = slots->degraded;
    nvme_digest(state, sizeof(*state), disk->state_sha);
    if (state->candidate == QCOM_MACOS_SLOT_NONE && !slots->degraded) {
        disk->previous_release = state->payload[1 - state->stable].release;
        struct update_index index;
        if (read_index(source, boot_index, &index) && index.release != disk->active_release) {
            disk->update_release = index.release;
            __builtin_memcpy(disk->update_sha, index.payload, sizeof(index.payload));
        }
    }
    qcom_macos_slot_manager_close(manager);
}

struct approved_update {
    struct qcom_macos_slot_manager *manager;
    const struct qcom_macos_recovery_disk *disk;
    const struct recovery_io *io;
};

static EFI_STATUS write_candidate(void *context, unsigned slot, const void *data, UINTN bytes,
                                   const struct qcom_macos_slot_payload *payload) {
    const struct approved_update *request = context;
    if (payload->release != request->disk->update_release ||
        !boot_log_equal(payload->sha256, request->disk->update_sha, sizeof(payload->sha256)))
        return EFI_INVALID_PARAMETER;
    EFI_STATUS status = request->io->revalidate(request->disk);
    if (status) return status;
    return qcom_macos_slot_manager_write(request->manager, slot, data, bytes, payload);
}

EFI_STATUS recovery_use_slots(EFI_SYSTEM_TABLE *system, const struct qcom_macos_recovery_disk *disk,
                              const struct recovery_io *io, EFI_FILE_PROTOCOL *source,
                              const UINT8 boot_index[32], UINT32 mode) {
    struct qcom_macos_slot_manager *manager = NULL;
    EFI_STATUS status = open_slots(system, io, &manager);
    if (status) return status;
    struct qcom_macos_slots *slots = qcom_macos_slot_manager_slots(manager);
    const struct qcom_macos_slot_state *state = &slots->state;
    UINT8 digest[32];
    nvme_digest(state, sizeof(*state), digest);
    if (!disk->active_release || !boot_log_equal(digest, disk->state_sha, sizeof(digest))) {
        status = BOOT_LOG_MEDIA_CHANGED;
    } else if (mode == QCOM_MACOS_RECOVERY_CHECK) {
        status = qcom_macos_slot_manager_check(manager);
    } else if (slots->degraded || state->candidate != QCOM_MACOS_SLOT_NONE) {
        status = EFI_NOT_READY;
    } else if (mode == QCOM_MACOS_RECOVERY_REVERT_SLOT && disk->previous_release &&
               disk->previous_release == state->payload[1 - state->stable].release) {
        status = io->revalidate(disk);
        if (!status) status = recovery_slot_revert(slots);
    } else if (mode == QCOM_MACOS_RECOVERY_UPDATE_SLOT && disk->update_release) {
        struct update_index index;
        EFI_FILE_PROTOCOL *file = NULL;
        if (!read_index(source, boot_index, &index) || index.release != disk->update_release ||
            !boot_log_equal(index.payload, disk->update_sha, sizeof(index.payload))) {
            status = EFI_INVALID_PARAMETER;
        } else {
            status = source->Open(source, &file, u"UPDATE.BIN", EFI_FILE_MODE_READ, 0);
            if (!status) {
                struct approved_update request = {manager, disk, io};
                status = recovery_slot_update(system->BootServices, slots, file, write_candidate, &request);
                EFI_STATUS closed = file->Close(file);
                if (!status) status = closed;
            }
        }
    } else {
        status = EFI_INVALID_PARAMETER;
    }
    qcom_macos_slot_manager_close(manager);
    return status;
}
