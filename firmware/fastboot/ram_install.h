#ifndef QCOM_MACOS_RAM_INSTALL_H
#define QCOM_MACOS_RAM_INSTALL_H

#include "../recovery/storage.h"

typedef EFI_STATUS (*ram_probe_fn)(int ufs, struct qcom_macos_recovery_disk *selected);

EFI_STATUS ram_fastboot(EFI_SYSTEM_TABLE *system, const struct recovery_io *io, ram_probe_fn probe);

#endif
