/* A standalone APFS self-test for an installed Q8B. The application only
 * reads the active J3 GPT and log. Both test volumes live on RAM Data. */
#include "../loader/boot_log_reader.h"
#include "runtime.h"
#include "ufs_probe.h"

extern const UINT8 qcom_macos_lab_start[], qcom_macos_lab_end[];
static UINT8 log_page[4096];
static EFI_BOOT_SERVICES *services;

void *memcpy(void *dst, const void *src, size_t size) {
    services->CopyMem(dst, src, size);
    return dst;
}

void *memset(void *dst, int c, size_t size) {
    services->SetMem(dst, size, (UINT8)c);
    return dst;
}

EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *system) {
    services = system->BootServices;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *out = system->ConOut;
    EFI_STATUS status = services->SetWatchdogTimer(0, 0, 0, NULL);
    if (status) return status;
    out->OutputString(out, u"Q8B Recovery: isolated APFS self-test, J3 read-only\r\n");
    EFI_LOADED_IMAGE_PROTOCOL *loaded = NULL;
    status = services->HandleProtocol(image, (EFI_GUID *)&gEfiLoadedImageProtocolGuid, (void **)&loaded);
    if (status || !loaded || !loaded->DeviceHandle) return EFI_UNSUPPORTED;
    (void)radxa_q8b_ufs_probe_console(system);
    UINT64 first = 0;
    struct boot_log_media media = {.nvme = 1};
    status = read_boot_log(services, loaded->DeviceHandle, log_page, &first, &media);
    if (status || !media.verified || !media.nvme_path || !media.nsid || !first) {
        out->OutputString(out, u"Q8B Recovery: expected an installed J3 disk with both GPTs\r\n");
        return EFI_UNSUPPORTED;
    }
    out->OutputString(out, u"Q8B Recovery: J3 verified, validating RAM payload\r\n");
    status = recovery_embedded_load(system, image, qcom_macos_lab_start, (UINTN)qcom_macos_lab_end - (UINTN)qcom_macos_lab_start);
    if (status) {
        out->OutputString(out, u"Q8B Recovery: RAM payload preflight failed\r\n");
        return status;
    }
    out->OutputString(out, u"Q8B Recovery: starting DarwinBoot, mode=lab\r\n");
    status = recovery_runtime_boot(media.nsid, 0);
    out->OutputString(out, u"Q8B Recovery: DarwinBoot returned before handoff\r\n");
    return status;
}
