// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// This header is on the include path only for the native UFS payload.
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif
int native_qcom_macos_apfs_volume(dev_t *, char *, size_t, uint64_t *);
int native_qcom_macos_apfs_active(void);
int native_qcom_macos_apfs_sync(void);
#ifdef __cplusplus
}
#endif
