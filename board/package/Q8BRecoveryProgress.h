// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// Observer only. The low 32 bits carry a block count or an error number.
// This property never starts a disk operation or acknowledges a transaction.
static const char *const q8b_recovery_stages[] = {
    "startup", "bootargs", "system-template", "recovery-kernel", "ram-data", "console",
    "discovery", "startup-claim", "prepare", "template-preflight", "blank-window",
    "newfs", "mount-rw", "restore", "unmount-rw", "image-index", "checkpoint",
    "fsck", "mount-ro", "verify", "unmount-ro", "verified", "cleanup", "complete",
    "failed", "shutdown"
};

#define Q8B_RECOVERY_STAGE_COUNT (sizeof(q8b_recovery_stages) / sizeof(q8b_recovery_stages[0]))
