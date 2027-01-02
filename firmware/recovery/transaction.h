/* Cross-boot record validation shared by inspection, resume and fault tests. */
#ifndef QCOM_MACOS_RECOVERY_TRANSACTION_H
#define QCOM_MACOS_RECOVERY_TRANSACTION_H

#include "layout.h"
#include "../../board/package/QcomMacosRecoveryTransaction.h"

static inline int recovery_digest_is(const void *data, UINTN size, const UINT8 expected[32]) {
    UINT8 actual[32];
    nvme_digest(data, size, actual);
    return boot_log_equal(actual, expected, sizeof(actual));
}

static inline int recovery_known_controller(const struct recovery_identity *id) {
    static const UINT8 missing[32] = {0};
    return id && !boot_log_equal(id->controller, missing, sizeof(missing));
}

static inline void recovery_prepare(struct qcom_macos_recovery_transaction *job,
                                    const struct qcom_macos_recovery_disk *disk,
                                    const struct recovery_identity *id, UINT64 attempt,
                                    const UINT8 system_index[32], const UINT8 boot_index[32]) {
    __builtin_memset(job, 0, sizeof(*job));
    __builtin_memcpy(job->magic, QCOM_MACOS_RECOVERY_MAGIC, sizeof(job->magic));
    job->version = QCOM_MACOS_RECOVERY_VERSION;
    job->phase = QCOM_MACOS_RECOVERY_PREPARED;
    job->attempt = attempt;
    job->sectors = disk->sectors;
    job->sector = disk->sector;
    job->nsid = disk->nsid;
    job->first = qcom_macos_full[QCOM_MACOS_DATA].first_4k;
    job->blocks = disk->data_blocks;
    __builtin_memcpy(job->controller, id->controller, 32);
    __builtin_memcpy(job->primary, id->primary, 32);
    __builtin_memcpy(job->backup, id->backup, 32);
    __builtin_memcpy(job->system_index, system_index, 32);
    __builtin_memcpy(job->boot_index, boot_index, 32);
    nvme_digest(job, offsetof(struct qcom_macos_recovery_transaction, checksum), job->checksum);
}

/* The kernel sealed the unmounted container. A power cut during publication
 * may also have persisted the new backup or both new GPTs. Never recognize
 * "new primary, old backup" as an authorized publication prefix. */
static inline int recovery_ready(const struct qcom_macos_recovery_transaction *job,
                                 const struct qcom_macos_recovery_disk *disk, const struct recovery_identity *id,
                                 const struct recovery_gpt *gpt,
                                 const UINT8 system_index[32], const UINT8 boot_index[32]) {
    if (!recovery_known_controller(id) || !job->attempt ||
        !boot_log_equal(job->magic, QCOM_MACOS_RECOVERY_MAGIC, sizeof(job->magic)) ||
        job->version != QCOM_MACOS_RECOVERY_VERSION || job->phase != QCOM_MACOS_RECOVERY_READY ||
        job->sectors != disk->sectors || job->sector != disk->sector || job->nsid != disk->nsid ||
        job->blocks != disk->data_blocks || job->first != qcom_macos_full[QCOM_MACOS_DATA].first_4k ||
        !boot_log_equal(job->controller, id->controller, 32) ||
        !boot_log_equal(job->system_index, system_index, 32) ||
        !boot_log_equal(job->boot_index, boot_index, 32) ||
        !recovery_digest_is(job, offsetof(struct qcom_macos_recovery_transaction, checksum), job->checksum))
        return 0;
    for (UINTN i = 0; i < sizeof(job->reserved); ++i) if (job->reserved[i]) return 0;
    int old_primary = boot_log_equal(job->primary, id->primary, 32);
    int old_backup = boot_log_equal(job->backup, id->backup, 32);
    if (old_primary && old_backup) return 1;
    return recovery_digest_is(gpt->backup, gpt->backup_bytes, id->backup) &&
           (old_primary || recovery_digest_is(gpt->primary, gpt->primary_bytes, id->primary));
}

#endif
