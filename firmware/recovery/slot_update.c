// SPDX-License-Identifier: MIT
#include "slot_update.h"
#include "../loader/boot_log_reader.h"
#include "../loader/slot_payload.h"

static EFI_STATUS prepare_source(EFI_FILE_PROTOCOL *file) {
    union {
        EFI_FILE_INFO info;
        UINT8 space[sizeof(EFI_FILE_INFO) + 255 * sizeof(CHAR16)];
    } details = {0};
    UINTN size = sizeof details;
    EFI_STATUS status = file->GetInfo(file, (EFI_GUID *)&gEfiFileInfoGuid, &size, &details);
    if (status) return status;
    const EFI_FILE_INFO *info = &details.info;
    if (size > sizeof details || info->Size > size ||
        info->Size < offsetof(EFI_FILE_INFO, FileName) + sizeof(CHAR16) ||
        info->FileSize != QCOM_MACOS_SLOT_BYTES || (info->Attribute & EFI_FILE_DIRECTORY))
        return EFI_INVALID_PARAMETER;
    return file->SetPosition(file, 0);
}

static EFI_STATUS read_source(EFI_FILE_PROTOCOL *file, UINT8 *data, struct qcom_macos_slot_payload *payload) {
    enum { CHUNK = 1024 * 1024 };
    _Static_assert(QCOM_MACOS_SLOT_BYTES % CHUNK == 0, "whole slot chunks");
    for (UINTN offset = 0; offset < QCOM_MACOS_SLOT_BYTES; offset += CHUNK) {
        UINTN bytes = CHUNK;
        EFI_STATUS status = file->Read(file, &bytes, data + offset);
        if (status) return status;
        if (bytes != CHUNK) return EFI_DEVICE_ERROR;
    }
    UINT8 extra;
    UINTN bytes = 1;
    EFI_STATUS status = file->Read(file, &bytes, &extra);
    if (status) return status;
    if (bytes) return EFI_INVALID_PARAMETER;
    return qcom_macos_slot_inspect(data, QCOM_MACOS_SLOT_BYTES, payload);
}

static EFI_STATUS inactive_slot(struct qcom_macos_slots *slots, const struct qcom_macos_slot_payload *payload,
                                unsigned *target) {
    static const UINT8 empty_digest[32] = {0};
    const struct qcom_macos_slot_state *state = &slots->state;
    if (state->stable > QCOM_MACOS_SLOT_B || state->candidate != QCOM_MACOS_SLOT_NONE ||
        state->generation > UINT64_MAX - (QCOM_MACOS_SLOT_TRIALS + 2)) return EFI_NOT_READY;
    const struct qcom_macos_slot_payload *stable = &state->payload[state->stable];
    if (!payload->release || payload->release == stable->release ||
        !boot_log_equal(payload->build, state->binding.build, sizeof payload->build) ||
        boot_log_equal(payload->sha256, empty_digest, sizeof payload->sha256) ||
        boot_log_equal(payload->sha256, stable->sha256, sizeof payload->sha256))
        return EFI_INVALID_PARAMETER;

    /* With no trial, select only verifies the stable payload, binding and
     * current state pages. A stale open must fail before the first write. */
    struct qcom_macos_slot_choice choice;
    if (!qcom_macos_slots_select(slots, NULL, 0, &choice)) return EFI_DEVICE_ERROR;
    *target = 1 - (unsigned)choice.slot;
    return EFI_SUCCESS;
}

EFI_STATUS recovery_slot_update(EFI_BOOT_SERVICES *bs, struct qcom_macos_slots *slots,
                                EFI_FILE_PROTOCOL *file, recovery_slot_writer write,
                                void *ctx) {
    if (!bs || !slots || !file || !write) return EFI_INVALID_PARAMETER;
    if (!slots->opened || slots->state.candidate != QCOM_MACOS_SLOT_NONE) return EFI_NOT_READY;
    if (!bs->AllocatePool || !bs->FreePool || !file->GetInfo || !file->SetPosition || !file->Read)
        return EFI_UNSUPPORTED;

    void *data = NULL;
    struct qcom_macos_slot_payload payload = {0};
    unsigned target = QCOM_MACOS_SLOT_NONE;
    EFI_STATUS status = prepare_source(file);
    if (!status) status = bs->AllocatePool(EfiLoaderData, QCOM_MACOS_SLOT_BYTES, &data);
    if (!status && !data) return EFI_OUT_OF_RESOURCES;
    if (!status) status = read_source(file, data, &payload);
    if (!status) status = inactive_slot(slots, &payload, &target);
    if (!status) status = write(ctx, target, data, QCOM_MACOS_SLOT_BYTES, &payload);
    if (data) {
        EFI_STATUS released = bs->FreePool(data);
        if (!status) status = released;
    }
    if (status) return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
    return qcom_macos_slots_stage(slots, target, &payload) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

EFI_STATUS recovery_slot_revert(struct qcom_macos_slots *slots) {
    if (!slots) return EFI_INVALID_PARAMETER;
    if (!slots->opened || slots->state.candidate != QCOM_MACOS_SLOT_NONE ||
        slots->state.stable > QCOM_MACOS_SLOT_B) return EFI_NOT_READY;
    if (!slots->state.payload[1 - slots->state.stable].release) return EFI_NOT_FOUND;
    return qcom_macos_slots_revert(slots) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}
