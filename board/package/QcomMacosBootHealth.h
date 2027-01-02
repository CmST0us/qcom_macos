// SPDX-License-Identifier: MIT
#pragma once

// Shared by the XNU log writer and the freestanding EFI loader. Keep the
// SHLOG001 v5 prefix byte-for-byte compatible with existing log readers.
struct boot_log_header {
  char magic[8];                 // "SHLOG001"
  uint32_t version, header_bytes;
  uint64_t boot_id;              // CNTPCT when the writer started: tells one run from the next
  uint64_t first_lba;            // absolute 4096-byte LBA of block 0 on LUN 0
  uint32_t window_blocks, msg_first, msg_blocks, msg_bytes, slot_first, slot_blocks, slot_count, slots_written;
  uint32_t uptime_s, rounds, write_errors, gpt_open, gpt_last, state;
  char tag[32];
  // version 3: the newest complete export at block export_first of the export region (export_blocks long, ending export_below blocks
  // below block 0 of this window); export_bytes 0 = nothing exported yet
  uint32_t export_first, export_blocks, export_bytes, export_generation;
  uint32_t export_below;
  // version 4: the diagnostic file export (BootDiagExport.c) at block diag_first of the export region, diag_bytes long (0 = none)
  uint32_t diag_first, diag_bytes;
  // version 5: the message area's form (0 linear, 1 stream ring), the times the stream restarted from a fresh copy (the kernel ring
  // moved or was replaced), and the stream bytes appended in all (low and high word)
  uint32_t msg_mode, msg_resyncs, msg_head_lo, msg_head_hi;
};

enum {
    QcomMacosHealthInit = 1, QcomMacosHealthData = 2, QcomMacosHealthDisplay = 4, QcomMacosHealthUsb = 8,
    QcomMacosHealthAll = 15, QcomMacosHealthMagic = 0x31484251,  // QBH1
    QcomMacosHealthOffset = 256, QcomMacosHealthSamples = 3,
    // Independent checksum, outside the original 288-byte QBH1 record.
    QcomMacosSlotReceiptOffset = 512, QcomMacosSlotReceiptMagic = 0x31524251  // QBR1
};

struct qcom_macos_health_block {
    struct boot_log_header log;
    uint8_t reserved[QcomMacosHealthOffset - sizeof(struct boot_log_header)];
    uint32_t magic, required;
    uint64_t attempt;
    uint32_t ready_round, data_state, observed, crc;
};

_Static_assert(sizeof(struct boot_log_header) == 168, "SHLOG001 v5 layout");
_Static_assert(sizeof(struct qcom_macos_health_block) == 288, "QBH1 layout");

static inline uint32_t qcom_macos_health_crc(const void *buffer, unsigned length) {
    const uint8_t *bytes = buffer;
    uint32_t crc = ~0u;
    for (unsigned i = 0; i < length; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
    }
    return ~crc;
}

struct qcom_macos_health {
    uint64_t attempt;
    uint32_t required, observed, data_state, ready_round;
    uint32_t window, page, samples;
};

static inline int qcom_macos_store_ready(uint32_t state, uint32_t header, int initialize,
                                   uint32_t gpt, uint32_t after, uint64_t first,
                                   uint64_t pages, uint64_t errors) {
    if (gpt || after || !first || !pages || errors) return 0;
    return (state == 2 && header == 0) || (state == 3 && header == 1 && initialize);
}

// Sample only after a whole round has been committed. A stopped UI during
// orderly shutdown must not revoke the boot. Storage failures always win.
static inline void qcom_macos_health_sample(struct qcom_macos_health *health, uint32_t round,
                                     uint32_t observed, uint32_t data_state,
                                     uint32_t window, uint32_t page) {
    health->data_state = data_state;
    if (health->ready_round && (!(health->required & QcomMacosHealthData) || (observed & QcomMacosHealthData)))
        return;
    health->observed = observed;
    health->ready_round = 0;
    if (health->window != window || health->page != page) {
        health->window = window;
        health->page = page;
        health->samples = 0;
    }
    if ((observed & health->required) != health->required) {
        health->samples = 0;
        return;
    }
    if (++health->samples == QcomMacosHealthSamples) health->ready_round = round;
}

static inline void qcom_macos_health_encode(void *block, const struct boot_log_header *log,
                                     const struct qcom_macos_health *health) {
    struct qcom_macos_health_block record = {0};
    record.log = *log;
    record.magic = QcomMacosHealthMagic;
    record.attempt = health->attempt;
    record.required = health->required;
    record.observed = health->observed;
    record.data_state = health->data_state;
    record.ready_round = health->ready_round;
    record.crc = qcom_macos_health_crc(&record, sizeof record - sizeof record.crc);
    memcpy(block, &record, sizeof record);
}

static inline int qcom_macos_health_matches(const struct qcom_macos_health_block *record, uint64_t first_lba,
                                     uint64_t attempt, uint32_t required) {
    const struct boot_log_header *log = &record->log;
    if (!attempt || record->attempt != attempt || record->magic != QcomMacosHealthMagic ||
        record->crc != qcom_macos_health_crc(record, sizeof *record - sizeof record->crc)) return 0;
    for (unsigned i = 0; i < 8; ++i)
        if (log->magic[i] != "SHLOG001"[i]) return 0;
    if (log->version != 5 || log->header_bytes != sizeof *log || !log->boot_id ||
        !first_lba || log->first_lba != first_lba || log->window_blocks != 8192 ||
        log->state != 2 || log->gpt_open || log->gpt_last || log->write_errors ||
        log->slots_written != log->rounds || record->ready_round < QcomMacosHealthSamples ||
        record->ready_round > log->rounds) return 0;
    if ((required & QcomMacosHealthData) && record->data_state != 2 && record->data_state != 3) return 0;
    return (required & QcomMacosHealthInit) && !(required & ~QcomMacosHealthAll) &&
           required == record->required && (record->observed & required) == required;
}
