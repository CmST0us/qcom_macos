#ifndef QCOM_MACOS_NVME_TCP_H
#define QCOM_MACOS_NVME_TCP_H

#include "../fastboot/fb_uefi_ext.h"

/* One passive connection, bound to the local and peer addresses entered at the console. */
EFI_STATUS nvme_tcp_open(EFI_SYSTEM_TABLE *system, EFI_IPv4_ADDRESS local, EFI_IPv4_ADDRESS remote);
EFI_STATUS nvme_tcp_receive(void *destination, UINTN length);
EFI_STATUS nvme_tcp_send(void *source, UINT32 length);
void nvme_tcp_close(void);

#endif
