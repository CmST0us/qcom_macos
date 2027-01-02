// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "../../firmware/loader/slot_format.h"
#include "QcomMacosBootHealth.h"

_Static_assert(sizeof(struct qcom_macos_slot_handoff) == 200, "q8b-slot property");
_Static_assert(sizeof(struct qcom_macos_slot_receipt) == 216 &&
               offsetof(struct qcom_macos_slot_receipt, crc) == 212, "QBR1 layout");
_Static_assert(QcomMacosSlotReceiptOffset >= sizeof(struct qcom_macos_health_block) &&
               QcomMacosSlotReceiptOffset + sizeof(struct qcom_macos_slot_receipt) <= QCOM_MACOS_SLOT_PAGE_BYTES,
               "QBH1 and QBR1 share one log block");

// A sign-in screen and a logged-in desktop have different user processes.
// Keep the same process identities across the whole observation interval.
struct qcom_macos_slot_ui {
    int window, login, setup, chooser, agent, selector, finder, dock;
    uint32_t frame_at_exec;
};

struct qcom_macos_slot_health {
    struct qcom_macos_slot_receipt receipt;
    struct qcom_macos_slot_ui ui;
    uint32_t samples, last_round;
};

// Only the loader knows which payload actually ran. A stable boot can have
// a nonzero q8b-boot of its own, but its handoff has a zero trial attempt.
static inline int qcom_macos_slot_health_start(struct qcom_macos_slot_health *slot,
                                        const void *property, unsigned size,
                                        uint64_t attempt, const struct boot_log_header *log) {
    *slot = (struct qcom_macos_slot_health){0};
    if (!property || size != sizeof(struct qcom_macos_slot_handoff) || !attempt ||
        !log->boot_id || !log->first_lba) return 0;

    struct qcom_macos_slot_handoff handoff;
    memcpy(&handoff, property, sizeof handoff);  // ADT only guarantees 4-byte alignment.
    const struct qcom_macos_slot_binding *binding = &handoff.binding;
    const struct qcom_macos_slot_choice *boot = &handoff.boot;
    const uint8_t empty[32] = {0};
    if (boot->slot > QCOM_MACOS_SLOT_B || boot->attempt != attempt || !boot->payload.release ||
        !binding->installation || binding->log_first_4k != log->first_lba ||
        !memcmp(binding->device, empty, sizeof empty) || !memcmp(binding->disk, empty, sizeof empty) ||
        !memcmp(boot->payload.sha256, empty, sizeof empty) ||
        memcmp(binding->build, qcom_macos_slot_build, sizeof qcom_macos_slot_build) ||
        memcmp(boot->payload.build, binding->build, sizeof binding->build)) return 0;
    slot->receipt.binding = *binding;
    slot->receipt.boot = *boot;
    slot->receipt.boot_id = log->boot_id;
    return 1;
}

static inline int qcom_macos_slot_health_matches(const struct qcom_macos_slot_receipt *receipt,
                                          const struct qcom_macos_health_block *record) {
    return receipt->boot_id && receipt->boot_id == record->log.boot_id && record->data_state == 2 &&
           qcom_macos_health_matches(record, receipt->binding.log_first_4k, receipt->boot.attempt, QcomMacosHealthAll);
}

static inline int qcom_macos_slot_ui_pair(const struct qcom_macos_slot_ui *ui, int first, int second) {
    return first > 1 && second > 1 && first != second &&
           first != ui->window && first != ui->login && second != ui->window && second != ui->login;
}

// Called only for a complete, synced periodic header. QBH1 can latch during
// Setup Assistant, so require live observations again for the login session.
static inline void qcom_macos_slot_health_sample(struct qcom_macos_slot_health *slot,
                                          const struct qcom_macos_health_block *record,
                                          const struct qcom_macos_slot_ui *ui, uint32_t observed,
                                          uint32_t frame, int writable) {
    if (!slot->receipt.boot_id || slot->receipt.magic) return;
    if (!writable || observed != QcomMacosHealthAll || !qcom_macos_slot_health_matches(&slot->receipt, record) ||
        ui->window <= 1 || ui->login <= 1 || ui->window == ui->login || ui->setup || ui->chooser ||
        !(qcom_macos_slot_ui_pair(ui, ui->agent, ui->selector) || qcom_macos_slot_ui_pair(ui, ui->finder, ui->dock)) ||
        frame <= ui->frame_at_exec) {
        slot->samples = 0;
        return;
    }
    if (slot->last_round + 1 != record->log.rounds || memcmp(&slot->ui, ui, sizeof *ui)) {
        slot->ui = *ui;
        slot->samples = 0;
    }
    slot->last_round = record->log.rounds;
    if (++slot->samples == QcomMacosHealthSamples) {
        slot->receipt.magic = QcomMacosSlotReceiptMagic;
        slot->receipt.crc = qcom_macos_health_crc(&slot->receipt, offsetof(struct qcom_macos_slot_receipt, crc));
    }
}

// The next periodic header publishes the receipt. A message-only flush
// between rounds can preserve it, but cannot advance either readiness test.
static inline void qcom_macos_slot_health_encode(const struct qcom_macos_slot_health *slot,
                                          void *block, int writable) {
    const struct qcom_macos_health_block *record = block;
    uint8_t *target = (uint8_t *)block + QcomMacosSlotReceiptOffset;
    if (writable && slot->receipt.magic && record->log.rounds > slot->last_round &&
        qcom_macos_slot_health_matches(&slot->receipt, record)) {
        memcpy(target, &slot->receipt, sizeof slot->receipt);
    } else {
        memset(target, 0, sizeof slot->receipt);
    }
}
