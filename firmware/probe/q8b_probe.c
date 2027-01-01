#include "uefi.h"

/* Minimal freestanding memcpy/memset for clang AArch64 PE/COFF. */
void *memcpy(void *dst, const void *src, size_t n) {
    UINT8 *d = (UINT8 *)dst;
    const UINT8 *s = (const UINT8 *)src;
    while (n--) *d++ = *s++;
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    UINT8 *d = (UINT8 *)dst;
    while (n--) *d++ = (UINT8)c;
    return dst;
}

typedef struct {
    char  *buf;
    UINTN  cap;
    UINTN  len;
} LOGBUF;

static void lb_ch(LOGBUF *lb, char c) {
    if (lb->len + 1 < lb->cap)
        lb->buf[lb->len++] = c;
}

static void lb_str(LOGBUF *lb, const char *s) {
    while (*s) lb_ch(lb, *s++);
}

static void lb_wstr(LOGBUF *lb, const CHAR16 *s) {
    if (!s) { lb_str(lb, "(null)"); return; }
    while (*s) {
        CHAR16 c = *s++;
        lb_ch(lb, (c < 0x80) ? (char)c : '?');
    }
}

static void lb_hex(LOGBUF *lb, UINT64 v, int digits) {
    static const char hex[] = "0123456789abcdef";
    int started = 0;
    lb_str(lb, "0x");
    for (int i = (digits > 0 ? digits : 16) - 1; i >= 0; i--) {
        UINT8 nib = (UINT8)((v >> (i * 4)) & 0xf);
        if (digits > 0 || nib || started || i == 0) {
            started = 1;
            lb_ch(lb, hex[nib]);
        }
    }
}

static void lb_dec(LOGBUF *lb, UINT64 v) {
    char tmp[24];
    int i = 0;
    if (v == 0) { lb_ch(lb, '0'); return; }
    while (v > 0) { tmp[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i > 0) lb_ch(lb, tmp[--i]);
}

static void lb_guid(LOGBUF *lb, const EFI_GUID *g) {
    static const char hex[] = "0123456789abcdef";
    for (int i = 7; i >= 0; i--) lb_ch(lb, hex[(g->Data1 >> (i * 4)) & 0xf]);
    lb_ch(lb, '-');
    for (int i = 3; i >= 0; i--) lb_ch(lb, hex[(g->Data2 >> (i * 4)) & 0xf]);
    lb_ch(lb, '-');
    for (int i = 3; i >= 0; i--) lb_ch(lb, hex[(g->Data3 >> (i * 4)) & 0xf]);
    lb_ch(lb, '-');
    for (int i = 0; i < 2; i++) {
        lb_ch(lb, hex[(g->Data4[i] >> 4) & 0xf]);
        lb_ch(lb, hex[g->Data4[i] & 0xf]);
    }
    lb_ch(lb, '-');
    for (int i = 2; i < 8; i++) {
        lb_ch(lb, hex[(g->Data4[i] >> 4) & 0xf]);
        lb_ch(lb, hex[g->Data4[i] & 0xf]);
    }
}

static void con_puts(EFI_SYSTEM_TABLE *st, const CHAR16 *s) {
    if (st && st->ConOut && st->ConOut->OutputString)
        st->ConOut->OutputString(st->ConOut, (CHAR16 *)s);
}

#define READ_SYSREG(name) ({ \
    UINT64 _v; \
    __asm__ volatile("mrs %0, " #name : "=r"(_v)); \
    _v; \
})

static const char *memtype_name(UINT32 t) {
    static const char *names[] = {
        "Reserved", "LoaderCode", "LoaderData", "BSCode",
        "BSData", "RTCode", "RTData", "Conventional",
        "Unusable", "ACPIReclaim", "ACPINVS", "MMIO",
        "MMIOPort", "PalCode", "Persistent"
    };
    return (t < 15) ? names[t] : "Unknown";
}

typedef struct {
    const char *name;
    const EFI_GUID *guid;
} NAMED_GUID;

static const NAMED_GUID kKnownGuids[] = {
    { "LoadedImage",              &gEfiLoadedImageProtocolGuid },
    { "SimpleFileSystem",         &gEfiSimpleFileSystemProtocolGuid },
    { "GraphicsOutput",           &gEfiGraphicsOutputProtocolGuid },
    { "BlockIo",                  &gEfiBlockIoProtocolGuid },
    { "SerialIo",                 &gEfiSerialIoProtocolGuid },
    { "UsbfnIo",                  &gEfiUsbfnIoProtocolGuid },
    { "UsbDevice",                &gUsbDeviceProtocolGuid },
    { "QcomUsbDevice",            &gQcomUsbDeviceProtocolGuid },
    { "AndroidFastbootTransport", &gAndroidFastbootTransportProtocolGuid },
    { "AndroidFastbootPlatform",  &gAndroidFastbootPlatformProtocolGuid },
    { "GblEfiFastboot",           &gGblEfiFastbootProtocolGuid },
    { "Usb2Hc",                   &gEfiUsb2HcProtocolGuid },
    { "UsbIo",                    &gEfiUsbIoProtocolGuid },
    { "SimpleNetwork",            &gEfiSimpleNetworkProtocolGuid },
    { "ManagedNetworkSB",         &gEfiManagedNetworkSbProtocolGuid },
    { "Udp4SB",                   &gEfiUdp4SbProtocolGuid },
    { "Tcp4SB",                   &gEfiTcp4SbProtocolGuid },
    { "Ip4Config2",               &gEfiIp4Config2ProtocolGuid },
    { "Dhcp4SB",                  &gEfiDhcp4SbProtocolGuid },
    { "FirmwareVolume2",          &gEfiFirmwareVolume2ProtocolGuid },
    { "PartitionInfo",            &gEfiPartitionInfoProtocolGuid },
    { "PciIo",                    &gEfiPciIoProtocolGuid },
    { "SimpleTextInput",          &gEfiSimpleTextInputProtocolGuid },
    { "SimpleTextInputEx",        &gEfiSimpleTextInputExProtocolGuid },
    { "DevicePath",               &gEfiDevicePathProtocolGuid },
};

static const char *known_guid_name(const EFI_GUID *g) {
    UINTN n = sizeof(kKnownGuids) / sizeof(kKnownGuids[0]);
    for (UINTN i = 0; i < n; i++) {
        if (guid_eq(g, kKnownGuids[i].guid))
            return kKnownGuids[i].name;
    }
    return NULL;
}

typedef struct {
    EFI_GUID guid;
    UINT32   count;
} GUID_COUNT;

static UINT64 at_s1e1r(UINT64 addr) {
    UINT64 par;
    __asm__ volatile("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(par) : "r"(addr) : "memory");
    return par;
}

static void lb_at_s1e1r(LOGBUF *lb, const char *name, UINT64 addr) {
    UINT64 par = at_s1e1r(addr);
    lb_str(lb, "  AT ");
    lb_str(lb, name);
    lb_str(lb, "(");
    lb_hex(lb, addr, 8);
    lb_str(lb, "): PAR=");
    lb_hex(lb, par, 16);
    lb_str(lb, (par & 1ULL) ? " [FAULT]\r\n" : " [MAPPED]\r\n");
}

static void dump_handle_sibling_guids(EFI_BOOT_SERVICES *BS, LOGBUF *lb, EFI_HANDLE h) {
    EFI_GUID **pbuf = NULL;
    UINTN pcnt = 0;
    EFI_STATUS pst = BS->ProtocolsPerHandle(h, &pbuf, &pcnt);
    if (EFI_ERROR(pst) || !pbuf) {
        lb_str(lb, "    ProtocolsPerHandle failed: ");
        lb_hex(lb, pst, 16);
        lb_str(lb, "\r\n");
        return;
    }
    lb_str(lb, "    siblings("); lb_dec(lb, pcnt); lb_str(lb, "):\r\n");
    for (UINTN j = 0; j < pcnt; j++) {
        if (!pbuf[j]) continue;
        const char *nm = known_guid_name(pbuf[j]);
        lb_str(lb, "      "); lb_guid(lb, pbuf[j]);
        if (nm) { lb_str(lb, " ["); lb_str(lb, nm); lb_str(lb, "]"); }
        lb_str(lb, "\r\n");
    }
    BS->FreePool(pbuf);
}

static void probe_proto_detail(EFI_BOOT_SERVICES *BS, LOGBUF *lb, const char *name,
                               const EFI_GUID *guid, UINTN raw_words) {
    EFI_HANDLE *handles = NULL;
    UINTN nh = 0;
    EFI_STATUS st = BS->LocateHandleBuffer(ByProtocol, (EFI_GUID *)guid, NULL, &nh, &handles);
    lb_str(lb, "  "); lb_str(lb, name); lb_str(lb, ": ");
    if (EFI_ERROR(st) || nh == 0) {
        lb_str(lb, "0 (status="); lb_hex(lb, st, 16); lb_str(lb, ")\r\n");
        if (handles) BS->FreePool(handles);
        return;
    }
    lb_dec(lb, nh); lb_str(lb, "\r\n");
    if (raw_words > 0) {
        for (UINTN i = 0; i < nh; i++) {
            void *iface = NULL;
            EFI_STATUS hst = BS->HandleProtocol(handles[i], (EFI_GUID *)guid, &iface);
            lb_str(lb, "    ["); lb_dec(lb, i); lb_str(lb, "] handle=");
            lb_hex(lb, (UINT64)handles[i], 16);
            if (EFI_ERROR(hst) || !iface) {
                lb_str(lb, " HandleProtocol failed="); lb_hex(lb, hst, 16); lb_str(lb, "\r\n");
                continue;
            }
            lb_str(lb, " iface="); lb_hex(lb, (UINT64)iface, 16); lb_str(lb, "\r\n");
            UINT64 *words = (UINT64 *)iface;
            lb_str(lb, "    raw:");
            for (UINTN w = 0; w < raw_words; w++) {
                lb_str(lb, " ["); lb_dec(lb, w); lb_str(lb, "]=");
                lb_hex(lb, words[w], 16);
            }
            lb_str(lb, "\r\n");
            dump_handle_sibling_guids(BS, lb, handles[i]);
        }
    }
    BS->FreePool(handles);
}

static void dump_all_protocols(EFI_BOOT_SERVICES *BS, LOGBUF *lb) {
    const UINTN MAX_UNIQUE = 512;
    GUID_COUNT *table = NULL;
    EFI_STATUS st = BS->AllocatePool(EfiLoaderData, MAX_UNIQUE * sizeof(GUID_COUNT), (void **)&table);
    if (EFI_ERROR(st) || !table) {
        lb_str(lb, "AllHandles unique table alloc failed\r\n");
        return;
    }
    memset(table, 0, MAX_UNIQUE * sizeof(GUID_COUNT));
    UINTN uniq = 0;
    UINTN overflow = 0;

    EFI_HANDLE *handles = NULL;
    UINTN nh = 0;
    st = BS->LocateHandleBuffer(AllHandles, NULL, NULL, &nh, &handles);
    if (EFI_ERROR(st) || !handles) {
        lb_str(lb, "LocateHandleBuffer(AllHandles) failed: ");
        lb_hex(lb, st, 16);
        lb_str(lb, "\r\n");
        BS->FreePool(table);
        return;
    }

    for (UINTN i = 0; i < nh; i++) {
        EFI_GUID **pbuf = NULL;
        UINTN pcnt = 0;
        if (EFI_ERROR(BS->ProtocolsPerHandle(handles[i], &pbuf, &pcnt)) || !pbuf)
            continue;
        for (UINTN j = 0; j < pcnt; j++) {
            if (!pbuf[j]) continue;
            int found = 0;
            for (UINTN k = 0; k < uniq; k++) {
                if (guid_eq(&table[k].guid, pbuf[j])) {
                    table[k].count++;
                    found = 1;
                    break;
                }
            }
            if (!found) {
                if (uniq < MAX_UNIQUE) {
                    table[uniq].guid = *pbuf[j];
                    table[uniq].count = 1;
                    uniq++;
                } else {
                    overflow++;
                }
            }
        }
        BS->FreePool(pbuf);
    }
    BS->FreePool(handles);

    lb_str(lb, "\r\n--- All Installed Protocol GUIDs (handles=");
    lb_dec(lb, nh);
    lb_str(lb, ", unique=");
    lb_dec(lb, uniq);
    if (overflow > 0) {
        lb_str(lb, ", overflow=");
        lb_dec(lb, overflow);
    }
    lb_str(lb, ") ---\r\n");
    for (UINTN k = 0; k < uniq; k++) {
        const char *nm = known_guid_name(&table[k].guid);
        lb_str(lb, "  ");
        lb_guid(lb, &table[k].guid);
        lb_str(lb, " (count=");
        lb_dec(lb, table[k].count);
        lb_str(lb, ")");
        if (nm) { lb_str(lb, " ["); lb_str(lb, nm); lb_str(lb, "]"); }
        lb_str(lb, "\r\n");
    }
    BS->FreePool(table);
}

EFI_STATUS efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    EFI_BOOT_SERVICES *BS = SystemTable->BootServices;
    EFI_STATUS st;

    BS->SetWatchdogTimer(0, 0, 0, NULL);
    con_puts(SystemTable, u"\r\n[Q8BProbe] Starting bare-metal UEFI probe...\r\n");

    /* Step 1: Open own ESP and immediately remove BOOT_ONCE.FLAG for self-healing. */
    EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = NULL;
    EFI_FILE_PROTOCOL *root = NULL;
    int flag_deleted = 0;

    st = BS->HandleProtocol(ImageHandle, (EFI_GUID *)&gEfiLoadedImageProtocolGuid, (void **)&li);
    if (!EFI_ERROR(st) && li && li->DeviceHandle) {
        st = BS->HandleProtocol(li->DeviceHandle, (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid, (void **)&sfs);
        if (!EFI_ERROR(st) && sfs) {
            st = sfs->OpenVolume(sfs, &root);
            if (!EFI_ERROR(st) && root) {
                EFI_FILE_PROTOCOL *flag = NULL;
                st = root->Open(root, &flag, u"\\EFI\\Q8B\\BOOT_ONCE.FLAG",
                                EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
                if (!EFI_ERROR(st) && flag) {
                    flag->Delete(flag); /* also closes handle */
                    flag_deleted = 1;
                    con_puts(SystemTable, u"[Q8BProbe] Deleted BOOT_ONCE.FLAG\r\n");
                }
            }
        }
    }

    /* Step 2: Allocate log buffer on heap (no large stack allocations). */
    const UINTN LOG_CAP = 256 * 1024;
    char *raw_buf = NULL;
    st = BS->AllocatePool(EfiLoaderData, LOG_CAP, (void **)&raw_buf);
    if (EFI_ERROR(st) || !raw_buf) {
        con_puts(SystemTable, u"[Q8BProbe] AllocatePool failed\r\n");
        if (root) root->Close(root);
        BS->Stall(200000);
        return EFI_SUCCESS;
    }
    LOGBUF lb = { raw_buf, LOG_CAP, 0 };

    lb_str(&lb, "=== Q8BProbe Bare-Metal UEFI Report ===\r\n");
    lb_str(&lb, "BOOT_ONCE.FLAG deleted: ");
    lb_str(&lb, flag_deleted ? "YES\r\n" : "NO\r\n");
    lb_str(&lb, "UEFI Spec Revision: ");
    lb_hex(&lb, SystemTable->Hdr.Revision, 8);
    lb_str(&lb, "\r\nFirmware Vendor: ");
    lb_wstr(&lb, SystemTable->FirmwareVendor);
    lb_str(&lb, "\r\nFirmware Revision: ");
    lb_hex(&lb, SystemTable->FirmwareRevision, 8);
    lb_str(&lb, "\r\n");

    /* Step 3: Read unmasked AArch64 system registers. */
    UINT64 current_el = (READ_SYSREG(CurrentEL) >> 2) & 0x3;
    UINT64 midr = READ_SYSREG(MIDR_EL1);
    UINT64 mpidr = READ_SYSREG(MPIDR_EL1);
    UINT64 mmfr0 = READ_SYSREG(ID_AA64MMFR0_EL1);
    UINT64 mmfr1 = READ_SYSREG(ID_AA64MMFR1_EL1);
    UINT64 mmfr2 = READ_SYSREG(ID_AA64MMFR2_EL1);
    UINT64 isar0 = READ_SYSREG(ID_AA64ISAR0_EL1);
    UINT64 isar1 = READ_SYSREG(ID_AA64ISAR1_EL1);
    UINT64 pfr0 = READ_SYSREG(ID_AA64PFR0_EL1);
    UINT64 pfr1 = READ_SYSREG(ID_AA64PFR1_EL1);
    UINT64 cntfrq = READ_SYSREG(CNTFRQ_EL0);

    lb_str(&lb, "\r\n--- AArch64 System Registers (UEFI Bare-Metal) ---\r\n");
    lb_str(&lb, "CurrentEL        = EL"); lb_dec(&lb, current_el); lb_str(&lb, "\r\n");
    lb_str(&lb, "MIDR_EL1         = "); lb_hex(&lb, midr, 16); lb_str(&lb, "\r\n");
    lb_str(&lb, "MPIDR_EL1        = "); lb_hex(&lb, mpidr, 16); lb_str(&lb, "\r\n");
    lb_str(&lb, "ID_AA64MMFR0_EL1 = "); lb_hex(&lb, mmfr0, 16); lb_str(&lb, "\r\n");
    {
        UINT64 parange = mmfr0 & 0xf;
        UINT64 tgran16 = (mmfr0 >> 20) & 0xf;
        UINT64 tgran64 = (mmfr0 >> 24) & 0xf;
        UINT64 tgran4  = (mmfr0 >> 28) & 0xf;
        lb_str(&lb, "  PARange="); lb_dec(&lb, parange);
        lb_str(&lb, " TGran4="); lb_hex(&lb, tgran4, 1);
        lb_str(&lb, (tgran4 == 0) ? "(YES)" : "(NO)");
        lb_str(&lb, " TGran64="); lb_hex(&lb, tgran64, 1);
        lb_str(&lb, (tgran64 == 0) ? "(YES)" : "(NO)");
        lb_str(&lb, " TGran16="); lb_hex(&lb, tgran16, 1);
        lb_str(&lb, (tgran16 == 1 || tgran16 == 2) ? "(YES - 16K SUPPORTED!)" : "(NO - 4K ONLY)");
        lb_str(&lb, "\r\n");
    }
    lb_str(&lb, "ID_AA64MMFR1_EL1 = "); lb_hex(&lb, mmfr1, 16); lb_str(&lb, "\r\n");
    lb_str(&lb, "ID_AA64MMFR2_EL1 = "); lb_hex(&lb, mmfr2, 16); lb_str(&lb, "\r\n");
    lb_str(&lb, "ID_AA64ISAR0_EL1 = "); lb_hex(&lb, isar0, 16); lb_str(&lb, "\r\n");
    lb_str(&lb, "ID_AA64ISAR1_EL1 = "); lb_hex(&lb, isar1, 16); lb_str(&lb, "\r\n");
    {
        UINT64 apa = (isar1 >> 4) & 0xf;
        UINT64 api = (isar1 >> 8) & 0xf;
        UINT64 gpa = (isar1 >> 24) & 0xf;
        UINT64 gpi = (isar1 >> 28) & 0xf;
        lb_str(&lb, "  PAC: APA="); lb_hex(&lb, apa, 1);
        lb_str(&lb, " API="); lb_hex(&lb, api, 1);
        lb_str(&lb, " GPA="); lb_hex(&lb, gpa, 1);
        lb_str(&lb, " GPI="); lb_hex(&lb, gpi, 1);
        lb_str(&lb, "\r\n");
    }
    lb_str(&lb, "ID_AA64PFR0_EL1  = "); lb_hex(&lb, pfr0, 16); lb_str(&lb, "\r\n");
    lb_str(&lb, "ID_AA64PFR1_EL1  = "); lb_hex(&lb, pfr1, 16); lb_str(&lb, "\r\n");
    lb_str(&lb, "CNTFRQ_EL0       = "); lb_dec(&lb, cntfrq); lb_str(&lb, " Hz\r\n");

    if (current_el == 1) {
        UINT64 sctlr = READ_SYSREG(SCTLR_EL1);
        UINT64 tcr = READ_SYSREG(TCR_EL1);
        UINT64 mair = READ_SYSREG(MAIR_EL1);
        UINT64 ttbr0 = READ_SYSREG(TTBR0_EL1);
        lb_str(&lb, "SCTLR_EL1        = "); lb_hex(&lb, sctlr, 16); lb_str(&lb, "\r\n");
        lb_str(&lb, "TCR_EL1          = "); lb_hex(&lb, tcr, 16); lb_str(&lb, "\r\n");
        lb_str(&lb, "  T0SZ="); lb_dec(&lb, tcr & 0x3f);
        lb_str(&lb, " TG0="); lb_dec(&lb, (tcr >> 14) & 0x3);
        lb_str(&lb, " T1SZ="); lb_dec(&lb, (tcr >> 16) & 0x3f);
        lb_str(&lb, " TG1="); lb_dec(&lb, (tcr >> 30) & 0x3);
        lb_str(&lb, " IPS="); lb_dec(&lb, (tcr >> 32) & 0x7);
        lb_str(&lb, "\r\n");
        lb_str(&lb, "MAIR_EL1         = "); lb_hex(&lb, mair, 16); lb_str(&lb, "\r\n");
        lb_str(&lb, "TTBR0_EL1        = "); lb_hex(&lb, ttbr0, 16); lb_str(&lb, "\r\n");
    } else if (current_el == 2) {
        UINT64 sctlr2 = READ_SYSREG(SCTLR_EL2);
        UINT64 tcr2 = READ_SYSREG(TCR_EL2);
        UINT64 mair2 = READ_SYSREG(MAIR_EL2);
        UINT64 ttbr02 = READ_SYSREG(TTBR0_EL2);
        lb_str(&lb, "SCTLR_EL2        = "); lb_hex(&lb, sctlr2, 16); lb_str(&lb, "\r\n");
        lb_str(&lb, "TCR_EL2          = "); lb_hex(&lb, tcr2, 16); lb_str(&lb, "\r\n");
        lb_str(&lb, "MAIR_EL2         = "); lb_hex(&lb, mair2, 16); lb_str(&lb, "\r\n");
        lb_str(&lb, "TTBR0_EL2        = "); lb_hex(&lb, ttbr02, 16); lb_str(&lb, "\r\n");
    }

    /* Step 4: Protocols. */
    lb_str(&lb, "\r\n--- UEFI Protocols ---\r\n");
    EFI_HANDLE *handles = NULL;
    UINTN nh = 0;

    /* GOP */
    st = BS->LocateHandleBuffer(ByProtocol, (EFI_GUID *)&gEfiGraphicsOutputProtocolGuid, NULL, &nh, &handles);
    lb_str(&lb, "GOP handles: ");
    if (EFI_ERROR(st)) {
        lb_str(&lb, "0 (status="); lb_hex(&lb, st, 16); lb_str(&lb, ")\r\n");
    } else {
        lb_dec(&lb, nh); lb_str(&lb, "\r\n");
        for (UINTN i = 0; i < nh; i++) {
            EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = NULL;
            if (!EFI_ERROR(BS->HandleProtocol(handles[i], (EFI_GUID *)&gEfiGraphicsOutputProtocolGuid, (void **)&gop)) &&
                gop && gop->Mode && gop->Mode->Info) {
                lb_str(&lb, "  GOP["); lb_dec(&lb, i); lb_str(&lb, "]: mode=");
                lb_dec(&lb, gop->Mode->Mode); lb_str(&lb, "/"); lb_dec(&lb, gop->Mode->MaxMode);
                lb_str(&lb, " fb="); lb_hex(&lb, gop->Mode->FrameBufferBase, 16);
                lb_str(&lb, " size="); lb_hex(&lb, gop->Mode->FrameBufferSize, 0);
                lb_str(&lb, " "); lb_dec(&lb, gop->Mode->Info->HorizontalResolution);
                lb_str(&lb, "x"); lb_dec(&lb, gop->Mode->Info->VerticalResolution);
                lb_str(&lb, " stride="); lb_dec(&lb, gop->Mode->Info->PixelsPerScanLine);
                lb_str(&lb, " fmt="); lb_dec(&lb, gop->Mode->Info->PixelFormat);
                lb_str(&lb, "\r\n");
            }
        }
        BS->FreePool(handles);
    }

    /* BlockIO */
    handles = NULL; nh = 0;
    st = BS->LocateHandleBuffer(ByProtocol, (EFI_GUID *)&gEfiBlockIoProtocolGuid, NULL, &nh, &handles);
    lb_str(&lb, "BlockIO handles: ");
    if (EFI_ERROR(st)) {
        lb_str(&lb, "0 (status="); lb_hex(&lb, st, 16); lb_str(&lb, ")\r\n");
    } else {
        lb_dec(&lb, nh); lb_str(&lb, "\r\n");
        for (UINTN i = 0; i < nh; i++) {
            EFI_BLOCK_IO_PROTOCOL *bio = NULL;
            if (!EFI_ERROR(BS->HandleProtocol(handles[i], (EFI_GUID *)&gEfiBlockIoProtocolGuid, (void **)&bio)) &&
                bio && bio->Media) {
                UINT64 total_mb = ((bio->Media->LastBlock + 1) * (UINT64)bio->Media->BlockSize) / (1024ULL * 1024ULL);
                lb_str(&lb, "  BIO["); lb_dec(&lb, i); lb_str(&lb, "]: mediaId=");
                lb_dec(&lb, bio->Media->MediaId);
                lb_str(&lb, " part="); lb_dec(&lb, bio->Media->LogicalPartition);
                lb_str(&lb, " rm="); lb_dec(&lb, bio->Media->RemovableMedia);
                lb_str(&lb, " bs="); lb_dec(&lb, bio->Media->BlockSize);
                lb_str(&lb, " last="); lb_dec(&lb, bio->Media->LastBlock);
                lb_str(&lb, " (~"); lb_dec(&lb, total_mb); lb_str(&lb, " MiB)\r\n");
            }
        }
        BS->FreePool(handles);
    }

    /* SimpleFS count */
    handles = NULL; nh = 0;
    st = BS->LocateHandleBuffer(ByProtocol, (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid, NULL, &nh, &handles);
    lb_str(&lb, "SimpleFileSystem handles: ");
    if (EFI_ERROR(st)) { lb_str(&lb, "0\r\n"); }
    else { lb_dec(&lb, nh); lb_str(&lb, "\r\n"); BS->FreePool(handles); }

    /* SerialIO count */
    handles = NULL; nh = 0;
    st = BS->LocateHandleBuffer(ByProtocol, (EFI_GUID *)&gEfiSerialIoProtocolGuid, NULL, &nh, &handles);
    lb_str(&lb, "SerialIO handles: ");
    if (EFI_ERROR(st)) { lb_str(&lb, "0\r\n"); }
    else { lb_dec(&lb, nh); lb_str(&lb, "\r\n"); BS->FreePool(handles); }

    /* Step 5: Configuration Tables. */
    lb_str(&lb, "\r\n--- Configuration Tables (");
    lb_dec(&lb, SystemTable->NumberOfTableEntries);
    lb_str(&lb, ") ---\r\n");
    for (UINTN i = 0; i < SystemTable->NumberOfTableEntries; i++) {
        const EFI_CONFIGURATION_TABLE *ct = &SystemTable->ConfigurationTable[i];
        lb_str(&lb, "  "); lb_guid(&lb, &ct->VendorGuid);
        lb_str(&lb, " -> "); lb_hex(&lb, (UINT64)ct->VendorTable, 16);
        if (guid_eq(&ct->VendorGuid, &gEfiAcpi20TableGuid)) lb_str(&lb, " [ACPI 2.0]");
        else if (guid_eq(&ct->VendorGuid, &gEfiSmbios3TableGuid)) lb_str(&lb, " [SMBIOS 3]");
        else if (guid_eq(&ct->VendorGuid, &gEfiFdtTableGuid)) lb_str(&lb, " [FDT]");
        lb_str(&lb, "\r\n");
    }

    /* Step 6: UEFI Memory Map. */
    UINTN mmap_size = 64 * 1024;
    UINTN mmap_key = 0;
    UINTN desc_size = 0;
    UINT32 desc_ver = 0;
    UINT8 *mmap = NULL;
    for (int tries = 0; tries < 4; tries++) {
        if (mmap) { BS->FreePool(mmap); mmap = NULL; }
        st = BS->AllocatePool(EfiLoaderData, mmap_size, (void **)&mmap);
        if (EFI_ERROR(st) || !mmap) break;
        st = BS->GetMemoryMap(&mmap_size, (EFI_MEMORY_DESCRIPTOR *)mmap, &mmap_key, &desc_size, &desc_ver);
        if (!EFI_ERROR(st)) break;
        if (st == EFI_BUFFER_TOO_SMALL) {
            mmap_size += 16 * 1024;
            continue;
        }
        break;
    }

    lb_str(&lb, "\r\n--- UEFI Memory Map ---\r\n");
    if (EFI_ERROR(st) || !mmap || desc_size == 0) {
        lb_str(&lb, "GetMemoryMap failed: "); lb_hex(&lb, st, 16); lb_str(&lb, "\r\n");
    } else {
        UINTN count = mmap_size / desc_size;
        lb_str(&lb, "entries="); lb_dec(&lb, count);
        lb_str(&lb, " desc_size="); lb_dec(&lb, desc_size);
        lb_str(&lb, " desc_ver="); lb_dec(&lb, desc_ver);
        lb_str(&lb, "\r\n");

        UINT64 best_base = 0, best_len = 0;
        UINT64 cur_base = 0, cur_end = 0;
        for (UINTN i = 0; i < count; i++) {
            EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)(mmap + i * desc_size);
            UINT64 sz = d->NumberOfPages * 4096ULL;
            lb_str(&lb, "  ");
            lb_hex(&lb, d->PhysicalStart, 12);
            lb_str(&lb, "-");
            lb_hex(&lb, d->PhysicalStart + sz, 12);
            lb_str(&lb, " pages="); lb_dec(&lb, d->NumberOfPages);
            lb_str(&lb, " type="); lb_dec(&lb, d->Type);
            lb_str(&lb, "("); lb_str(&lb, memtype_name(d->Type)); lb_str(&lb, ")");
            lb_str(&lb, " attr="); lb_hex(&lb, d->Attribute, 0);
            lb_str(&lb, "\r\n");

            if (d->Type == EfiConventionalMemory && d->PhysicalStart >= 0x80000000ULL) {
                if (cur_end == d->PhysicalStart && cur_end != 0) {
                    cur_end += sz;
                } else {
                    cur_base = d->PhysicalStart;
                    cur_end = d->PhysicalStart + sz;
                }
                if (cur_end - cur_base > best_len) {
                    best_base = cur_base;
                    best_len = cur_end - cur_base;
                }
            } else {
                cur_base = 0;
                cur_end = 0;
            }
        }
        lb_str(&lb, "Largest contiguous ConventionalMemory >= 0x80000000: ");
        lb_hex(&lb, best_base, 12);
        lb_str(&lb, " size="); lb_hex(&lb, best_len, 0);
        lb_str(&lb, " ("); lb_dec(&lb, best_len / (1024ULL * 1024ULL)); lb_str(&lb, " MiB)\r\n");
        BS->FreePool(mmap);
    }

    lb_str(&lb, "\r\n--- Fastboot & Transport Protocol Discovery ---\r\n");
    probe_proto_detail(BS, &lb, "UsbfnIo",                  &gEfiUsbfnIoProtocolGuid, 6);
    probe_proto_detail(BS, &lb, "UsbDevice",                &gUsbDeviceProtocolGuid, 2);
    probe_proto_detail(BS, &lb, "QcomUsbDevice",            &gQcomUsbDeviceProtocolGuid, 0);
    probe_proto_detail(BS, &lb, "AndroidFastbootTransport", &gAndroidFastbootTransportProtocolGuid, 0);
    probe_proto_detail(BS, &lb, "AndroidFastbootPlatform",  &gAndroidFastbootPlatformProtocolGuid, 0);
    probe_proto_detail(BS, &lb, "GblEfiFastboot",           &gGblEfiFastbootProtocolGuid, 0);
    probe_proto_detail(BS, &lb, "Usb2Hc",                   &gEfiUsb2HcProtocolGuid, 0);
    probe_proto_detail(BS, &lb, "UsbIo",                    &gEfiUsbIoProtocolGuid, 0);
    probe_proto_detail(BS, &lb, "SimpleNetwork",            &gEfiSimpleNetworkProtocolGuid, 2);
    probe_proto_detail(BS, &lb, "ManagedNetworkSB",         &gEfiManagedNetworkSbProtocolGuid, 0);
    probe_proto_detail(BS, &lb, "Udp4SB",                   &gEfiUdp4SbProtocolGuid, 0);
    probe_proto_detail(BS, &lb, "Tcp4SB",                   &gEfiTcp4SbProtocolGuid, 0);
    probe_proto_detail(BS, &lb, "Ip4Config2",               &gEfiIp4Config2ProtocolGuid, 0);
    probe_proto_detail(BS, &lb, "Dhcp4SB",                  &gEfiDhcp4SbProtocolGuid, 0);
    probe_proto_detail(BS, &lb, "FirmwareVolume2",          &gEfiFirmwareVolume2ProtocolGuid, 0);
    probe_proto_detail(BS, &lb, "PartitionInfo",            &gEfiPartitionInfoProtocolGuid, 0);
    probe_proto_detail(BS, &lb, "PciIo",                    &gEfiPciIoProtocolGuid, 0);
    probe_proto_detail(BS, &lb, "SimpleTextInput",          &gEfiSimpleTextInputProtocolGuid, 0);
    probe_proto_detail(BS, &lb, "SimpleTextInputEx",        &gEfiSimpleTextInputExProtocolGuid, 0);

    dump_all_protocols(BS, &lb);

    lb_str(&lb, "\r\n--- AT S1E1R Translation Probe (no MMIO access) ---\r\n");
    if (current_el == 1) {
        lb_at_s1e1r(&lb, "USB1_DWC3", 0x0a600000ULL);
        lb_at_s1e1r(&lb, "USB1_WRAP", 0x0a6f8800ULL);
        lb_at_s1e1r(&lb, "USB0_DWC3", 0x0a400000ULL);
        lb_at_s1e1r(&lb, "USB2_DWC3", 0x0a800000ULL);
        lb_at_s1e1r(&lb, "GCC",       0x00100000ULL);
        lb_at_s1e1r(&lb, "UART",      0x00884000ULL);
        lb_at_s1e1r(&lb, "UFSHC",     0x01d84000ULL);
    } else {
        lb_str(&lb, "  skipped (CurrentEL != EL1)\r\n");
    }

    lb_str(&lb, "=== END OF PROBE ===\r\n");

    /* Step 7: Write PROBE.LOG cleanly and flush to UFS. */
    if (root) {
        EFI_FILE_PROTOCOL *dir = NULL;
        st = root->Open(root, &dir, u"\\EFI\\Q8B", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
        if (EFI_ERROR(st)) {
            st = root->Open(root, &dir, u"\\EFI\\Q8B",
                            EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0x10ULL);
        }
        if (!EFI_ERROR(st) && dir) dir->Close(dir);

        EFI_FILE_PROTOCOL *oldf = NULL;
        if (!EFI_ERROR(root->Open(root, &oldf, u"\\EFI\\Q8B\\PROBE.LOG",
                                  EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) && oldf) {
            oldf->Delete(oldf);
        }

        EFI_FILE_PROTOCOL *logf = NULL;
        st = root->Open(root, &logf, u"\\EFI\\Q8B\\PROBE.LOG",
                        EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
        if (!EFI_ERROR(st) && logf) {
            UINTN to_write = lb.len;
            st = logf->Write(logf, &to_write, lb.buf);
            logf->Flush(logf);
            logf->Close(logf);
            con_puts(SystemTable, EFI_ERROR(st)
                ? u"[Q8BProbe] PROBE.LOG write failed\r\n"
                : u"[Q8BProbe] PROBE.LOG written and flushed\r\n");
        } else {
            con_puts(SystemTable, u"[Q8BProbe] PROBE.LOG open failed\r\n");
        }
        root->Close(root);
    }

    BS->FreePool(raw_buf);
    BS->Stall(200000);
    con_puts(SystemTable, u"[Q8BProbe] Done; returning EFI_SUCCESS to BDS...\r\n");
    return EFI_SUCCESS;
}
