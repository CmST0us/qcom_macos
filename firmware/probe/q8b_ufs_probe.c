#include "uefi.h"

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
    if (lb->len + 1 < lb->cap) lb->buf[lb->len++] = c;
}

static void lb_str(LOGBUF *lb, const char *s) {
    while (*s) lb_ch(lb, *s++);
}

static void lb_hex(LOGBUF *lb, UINT64 v, int digits) {
    static const char hex[] = "0123456789abcdef";
    lb_str(lb, "0x");
    for (int i = digits - 1; i >= 0; i--) {
        lb_ch(lb, hex[(v >> (i * 4)) & 0xf]);
    }
}

static void lb_dec(LOGBUF *lb, UINT64 v) {
    char tmp[24];
    int i = 0;
    if (v == 0) { lb_ch(lb, '0'); return; }
    while (v > 0) { tmp[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i > 0) lb_ch(lb, tmp[--i]);
}

static void lb_reg(LOGBUF *lb, const char *name, UINT64 addr) {
    UINT32 v;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(addr) : "memory");
    lb_str(lb, "  ");
    lb_str(lb, name);
    lb_str(lb, " = ");
    lb_hex(lb, v, 8);
    lb_str(lb, "\r\n");
}

static UINT64 at_s1e1r(UINT64 addr) {
    UINT64 par;
    __asm__ volatile("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(par) : "r"(addr) : "memory");
    return par;
}

static UINT32 mmio_r32(UINT64 addr) {
    UINT32 v;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

#define READ_SYSREG(name) ({ \
    UINT64 _v; \
    __asm__ volatile("mrs %0, " #name : "=r"(_v)); \
    _v; \
})

static void con_puts(EFI_SYSTEM_TABLE *st, const CHAR16 *s) {
    if (st && st->ConOut && st->ConOut->OutputString)
        st->ConOut->OutputString(st->ConOut, (CHAR16 *)s);
}

static void write_log(EFI_FILE_PROTOCOL *root, LOGBUF *lb) {
    if (!root) return;
    EFI_FILE_PROTOCOL *oldf = NULL;
    if (!EFI_ERROR(root->Open(root, &oldf, u"\\EFI\\Q8B\\UFS_PROBE.LOG",
                              EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) && oldf) {
        oldf->Delete(oldf);
    }
    EFI_FILE_PROTOCOL *logf = NULL;
    EFI_STATUS st = root->Open(root, &logf, u"\\EFI\\Q8B\\UFS_PROBE.LOG",
                               EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
    if (!EFI_ERROR(st) && logf) {
        UINTN w = lb->len;
        logf->Write(logf, &w, lb->buf);
        logf->Flush(logf);
        logf->Close(logf);
    }
}

static void log_at(LOGBUF *lb, const char *name, UINT64 addr) {
    UINT64 par = at_s1e1r(addr);
    lb_str(lb, "  AT ");
    lb_str(lb, name);
    lb_str(lb, " (");
    lb_hex(lb, addr, 16);
    lb_str(lb, ") PAR_EL1=");
    lb_hex(lb, par, 16);
    lb_str(lb, (par & 1ULL) ? " [FAULT/UNMAPPED]\r\n" : " [MAPPED]\r\n");
}

EFI_STATUS efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    EFI_BOOT_SERVICES *BS = SystemTable->BootServices;
    EFI_STATUS st;

    BS->SetWatchdogTimer(0, 0, 0, NULL);
    con_puts(SystemTable, u"\r\n[Q8BUfsProbe] Starting UFS/SMMU/UART bare-metal probe...\r\n");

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
                if (!EFI_ERROR(root->Open(root, &flag, u"\\EFI\\Q8B\\BOOT_ONCE.FLAG",
                                          EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) && flag) {
                    flag->Delete(flag);
                    flag_deleted = 1;
                }
            }
        }
    }

    char *raw = NULL;
    const UINTN LOG_CAP = 64 * 1024;
    if (EFI_ERROR(BS->AllocatePool(EfiLoaderData, LOG_CAP, (void **)&raw)) || !raw) {
        if (root) root->Close(root);
        return EFI_NOT_FOUND;
    }
    LOGBUF lb = { raw, LOG_CAP, 0 };

    lb_str(&lb, "=== Q8BUfsProbe Bare-Metal UEFI Report ===\r\n");
    lb_str(&lb, "BOOT_ONCE.FLAG deleted: ");
    lb_str(&lb, flag_deleted ? "YES\r\n" : "NO\r\n");

    UINT64 cur_el = READ_SYSREG(CurrentEL);
    UINT64 ttbr0  = READ_SYSREG(ttbr0_el1);
    UINT64 tcr    = READ_SYSREG(tcr_el1);
    UINT64 mair   = READ_SYSREG(mair_el1);
    lb_str(&lb, "CurrentEL = EL"); lb_dec(&lb, (cur_el >> 2) & 3); lb_str(&lb, "\r\n");
    lb_str(&lb, "TTBR0_EL1 = "); lb_hex(&lb, ttbr0, 16); lb_str(&lb, "\r\n");
    lb_str(&lb, "TCR_EL1   = "); lb_hex(&lb, tcr, 16); lb_str(&lb, "\r\n");
    lb_str(&lb, "MAIR_EL1  = "); lb_hex(&lb, mair, 16); lb_str(&lb, "\r\n");

    lb_str(&lb, "\r\n--- Phase A: AT S1E1R Mapping Checks ---\r\n");
    UINT64 par_ufs  = at_s1e1r(0x01d84000ULL);
    UINT64 par_phy  = at_s1e1r(0x01d87000ULL);
    UINT64 par_uart = at_s1e1r(0x00884000ULL);
    UINT64 par_smmu = at_s1e1r(0x15000000ULL);
    UINT64 par_cb   = at_s1e1r(0x15080000ULL);
    UINT64 par_gcc  = at_s1e1r(0x00100000ULL);
    log_at(&lb, "UFS_HCI",  0x01d84000ULL);
    log_at(&lb, "UFS_PHY",  0x01d87000ULL);
    log_at(&lb, "UART",     0x00884000ULL);
    log_at(&lb, "SMMU",     0x15000000ULL);
    log_at(&lb, "SMMU_CB",  0x15080000ULL);
    log_at(&lb, "GCC",      0x00100000ULL);
    (void)par_phy; (void)par_cb; (void)par_gcc;

    if ((par_ufs & 1ULL) == 0) {
        lb_str(&lb, "\r\n--- UFS HCI (0x01d84000) ---\r\n");
        const UINT64 ufs = 0x01d84000ULL;
        lb_reg(&lb, "CAP       (0x00)", ufs + 0x00);
        lb_reg(&lb, "VER       (0x08)", ufs + 0x08);
        lb_reg(&lb, "HCPID     (0x10)", ufs + 0x10);
        lb_reg(&lb, "HCMID     (0x14)", ufs + 0x14);
        lb_reg(&lb, "AHIT      (0x18)", ufs + 0x18);
        lb_reg(&lb, "IS        (0x20)", ufs + 0x20);
        lb_reg(&lb, "IE        (0x24)", ufs + 0x24);
        lb_reg(&lb, "HCS       (0x30)", ufs + 0x30);
        lb_reg(&lb, "HCE       (0x34)", ufs + 0x34);
        lb_reg(&lb, "UECPA     (0x38)", ufs + 0x38);
        lb_reg(&lb, "UECDL     (0x3c)", ufs + 0x3c);
        lb_reg(&lb, "UTRLBA    (0x50)", ufs + 0x50);
        lb_reg(&lb, "UTRLBAU   (0x54)", ufs + 0x54);
        lb_reg(&lb, "UTRLDBR   (0x58)", ufs + 0x58);
        lb_reg(&lb, "UTRLCLR   (0x5c)", ufs + 0x5c);
        lb_reg(&lb, "UTRLRSR   (0x60)", ufs + 0x60);
        lb_reg(&lb, "UTRLCNR   (0x64)", ufs + 0x64);
        lb_reg(&lb, "UTMRLBA   (0x70)", ufs + 0x70);
        lb_reg(&lb, "UTMRLBAU  (0x74)", ufs + 0x74);
        lb_reg(&lb, "UTMRLDBR  (0x78)", ufs + 0x78);
        lb_reg(&lb, "UTMRLRSR  (0x80)", ufs + 0x80);
        lb_reg(&lb, "UICCMD    (0x90)", ufs + 0x90);
        lb_reg(&lb, "UICCMDARG1(0x94)", ufs + 0x94);
        lb_reg(&lb, "UICCMDARG2(0x98)", ufs + 0x98);
        lb_reg(&lb, "UICCMDARG3(0x9c)", ufs + 0x9c);
    } else {
        lb_str(&lb, "\r\nUFS HCI 0x01d84000 NOT mapped in UEFI TTBR0\r\n");
    }

    if ((par_uart & 1ULL) == 0) {
        lb_str(&lb, "\r\n--- GENI UART (0x00884000) ---\r\n");
        const UINT64 uart = 0x00884000ULL;
        lb_reg(&lb, "GENI_STATUS        (0x040)", uart + 0x040);
        lb_reg(&lb, "GENI_SER_M_CLK_CFG (0x048)", uart + 0x048);
        lb_reg(&lb, "SE_GENI_TX_PACK0   (0x260)", uart + 0x260);
        lb_reg(&lb, "GENI_M_CMD0        (0x600)", uart + 0x600);
        lb_reg(&lb, "GENI_M_IRQ_STATUS  (0x610)", uart + 0x610);
        lb_reg(&lb, "GENI_S_IRQ_STATUS  (0x640)", uart + 0x640);
        lb_reg(&lb, "GENI_TX_FIFO_STAT  (0x800)", uart + 0x800);
        lb_reg(&lb, "SE_HW_PARAM_0      (0xe24)", uart + 0xe24);
    } else {
        lb_str(&lb, "\r\nGENI UART 0x00884000 NOT mapped in UEFI TTBR0\r\n");
    }

    lb_str(&lb, "\r\n--- BlockIO LUN0 LBA 16 Check ---\r\n");
    UINTN bio_count = 0;
    EFI_HANDLE *bio_handles = NULL;
    st = BS->LocateHandleBuffer(ByProtocol, (EFI_GUID *)&gEfiBlockIoProtocolGuid,
                                NULL, &bio_count, &bio_handles);
    if (!EFI_ERROR(st) && bio_handles) {
        int found = 0;
        for (UINTN i = 0; i < bio_count; i++) {
            EFI_BLOCK_IO_PROTOCOL *bio = NULL;
            if (!EFI_ERROR(BS->HandleProtocol(bio_handles[i], (EFI_GUID *)&gEfiBlockIoProtocolGuid, (void **)&bio)) &&
                bio && bio->Media && !bio->Media->LogicalPartition &&
                bio->Media->BlockSize == 4096 && bio->Media->LastBlock == 31246335ULL) {
                found = 1;
                lb_str(&lb, "  Found LUN0 at BIO["); lb_dec(&lb, i);
                lb_str(&lb, "] mediaId="); lb_dec(&lb, bio->Media->MediaId);
                lb_str(&lb, " bs="); lb_dec(&lb, bio->Media->BlockSize);
                lb_str(&lb, " last="); lb_dec(&lb, bio->Media->LastBlock);
                lb_str(&lb, "\r\n");

                UINT8 *sec = NULL;
                if (!EFI_ERROR(BS->AllocatePool(EfiLoaderData, 4096, (void **)&sec)) && sec) {
                    memset(sec, 0xaa, 4096);
                    typedef EFI_STATUS (*READ_BLOCKS_FN)(EFI_BLOCK_IO_PROTOCOL *, UINT32, UINT64, UINTN, void *);
                    READ_BLOCKS_FN rfn = (READ_BLOCKS_FN)bio->ReadBlocks;
                    EFI_STATUS rst = rfn(bio, bio->Media->MediaId, 16ULL, 4096, sec);
                    lb_str(&lb, "  ReadBlocks(LBA=16, 4096): status=");
                    lb_hex(&lb, rst, 16); lb_str(&lb, "\r\n");
                    if (!EFI_ERROR(rst)) {
                        int all_zero = 1;
                        for (UINTN b = 0; b < 4096; b++) {
                            if (sec[b] != 0) { all_zero = 0; break; }
                        }
                        lb_str(&lb, "  All 4096 bytes zero: ");
                        lb_str(&lb, all_zero ? "YES\r\n" : "NO\r\n");
                        lb_str(&lb, "  First 32 bytes:");
                        static const char hx[] = "0123456789abcdef";
                        for (UINTN b = 0; b < 32; b++) {
                            lb_ch(&lb, ' ');
                            lb_ch(&lb, hx[(sec[b] >> 4) & 0xf]);
                            lb_ch(&lb, hx[sec[b] & 0xf]);
                        }
                        lb_str(&lb, "\r\n");
                    }
                    BS->FreePool(sec);
                }
                break;
            }
        }
        if (!found) lb_str(&lb, "  LUN0 (bs=4096 last=31246335) NOT found\r\n");
        BS->FreePool(bio_handles);
    } else {
        lb_str(&lb, "  LocateHandleBuffer(BlockIO) failed: ");
        lb_hex(&lb, st, 16); lb_str(&lb, "\r\n");
    }

    lb_str(&lb, "\r\n--- Phase A Checkpoint Flushed ---\r\n");
    write_log(root, &lb);
    con_puts(SystemTable, u"[Q8BUfsProbe] Phase A flushed.\r\n");

    lb_str(&lb, "\r\n--- Phase B: Apps SMMU (0x15000000) ---\r\n");
    if ((par_smmu & 1ULL) == 0) {
        const UINT64 smmu = 0x15000000ULL;
        UINT32 scr0 = mmio_r32(smmu + 0x00);
        UINT32 idr0 = mmio_r32(smmu + 0x20);
        UINT32 idr1 = mmio_r32(smmu + 0x24);
        UINT32 idr2 = mmio_r32(smmu + 0x28);
        UINT32 gfsr = mmio_r32(smmu + 0x48);
        UINT32 gfsynr0 = mmio_r32(smmu + 0x50);

        lb_str(&lb, "  SCR0    = "); lb_hex(&lb, scr0, 8); lb_str(&lb, "\r\n");
        lb_str(&lb, "  IDR0    = "); lb_hex(&lb, idr0, 8); lb_str(&lb, "\r\n");
        lb_str(&lb, "  IDR1    = "); lb_hex(&lb, idr1, 8); lb_str(&lb, "\r\n");
        lb_str(&lb, "  IDR2    = "); lb_hex(&lb, idr2, 8); lb_str(&lb, "\r\n");
        lb_str(&lb, "  GFSR    = "); lb_hex(&lb, gfsr, 8); lb_str(&lb, "\r\n");
        lb_str(&lb, "  GFSYNR0 = "); lb_hex(&lb, gfsynr0, 8); lb_str(&lb, "\r\n");

        UINT32 count = idr0 & 0xffU;
        if (count > 128) count = 128;
        UINT32 banks = idr1 & 0xffU;
        if (banks > 128) banks = 128;
        UINT32 pages = 1U << (((idr1 >> 28) & 7U) + 1U);

        lb_str(&lb, "  SMR count="); lb_dec(&lb, count);
        lb_str(&lb, " banks="); lb_dec(&lb, banks);
        lb_str(&lb, " global_pages="); lb_dec(&lb, pages);
        lb_str(&lb, "\r\n");

        UINT8 bank_interesting[128];
        memset(bank_interesting, 0, sizeof(bank_interesting));
        for (UINT32 b = (banks > 4 ? banks - 4 : 0); b < banks; b++) {
            bank_interesting[b] = 1;
        }

        UINT32 valid_smrs = 0;
        for (UINT32 i = 0; i < count; i++) {
            UINT32 smr = mmio_r32(smmu + 0x800ULL + 4ULL * i);
            if (!(smr & 0x80000000U)) continue;
            valid_smrs++;
            UINT32 s2cr = mmio_r32(smmu + 0xc00ULL + 4ULL * i);
            UINT32 mask = (smr >> 16) & 0x7fffU;
            int matches_ufs = (((smr ^ 0x00e0U) & 0xffffU & ~mask) == 0);
            UINT32 type = (s2cr >> 16) & 3U;
            UINT32 cb = s2cr & 0xffU;
            if (matches_ufs && type == 0 && cb < banks) {
                bank_interesting[cb] = 1;
            }
            lb_str(&lb, "  SMR["); lb_dec(&lb, i); lb_str(&lb, "]="); lb_hex(&lb, smr, 8);
            lb_str(&lb, " S2CR["); lb_dec(&lb, i); lb_str(&lb, "]="); lb_hex(&lb, s2cr, 8);
            lb_str(&lb, " (type="); lb_dec(&lb, type);
            lb_str(&lb, " cb="); lb_dec(&lb, cb);
            lb_str(&lb, ")");
            if (matches_ufs) lb_str(&lb, " <-- MATCHES UFS 0xe0");
            lb_str(&lb, "\r\n");
        }
        lb_str(&lb, "  Total valid SMRs: "); lb_dec(&lb, valid_smrs); lb_str(&lb, "\r\n");

        lb_str(&lb, "\r\n  --- Interesting Context Banks ---\r\n");
        for (UINT32 b = 0; b < banks; b++) {
            if (!bank_interesting[b]) continue;
            UINT32 cbar = mmio_r32(smmu + 0x1000ULL + 4ULL * b);
            UINT32 cba2r = mmio_r32(smmu + 0x1800ULL + 4ULL * b);
            UINT64 cb_addr = smmu + (UINT64)(pages + b) * 0x1000ULL;
            UINT64 cb_par = at_s1e1r(cb_addr);
            lb_str(&lb, "  CB["); lb_dec(&lb, b);
            lb_str(&lb, "] @"); lb_hex(&lb, cb_addr, 16);
            lb_str(&lb, " CBAR="); lb_hex(&lb, cbar, 8);
            lb_str(&lb, " CBA2R="); lb_hex(&lb, cba2r, 8);
            if ((cb_par & 1ULL) == 0) {
                UINT32 cb_sctlr = mmio_r32(cb_addr + 0x00);
                UINT32 cb_ttbr0_lo = mmio_r32(cb_addr + 0x20);
                UINT32 cb_ttbr0_hi = mmio_r32(cb_addr + 0x24);
                UINT32 cb_tcr = mmio_r32(cb_addr + 0x30);
                UINT32 cb_fsr = mmio_r32(cb_addr + 0x58);
                lb_str(&lb, " SCTLR="); lb_hex(&lb, cb_sctlr, 8);
                lb_str(&lb, " TCR="); lb_hex(&lb, cb_tcr, 8);
                lb_str(&lb, " TTBR0_LO="); lb_hex(&lb, cb_ttbr0_lo, 8);
                lb_str(&lb, " TTBR0_HI="); lb_hex(&lb, cb_ttbr0_hi, 8);
                lb_str(&lb, " FSR="); lb_hex(&lb, cb_fsr, 8);
            } else {
                lb_str(&lb, " [CB UNMAPPED PAR="); lb_hex(&lb, cb_par, 16); lb_str(&lb, "]");
            }
            lb_str(&lb, "\r\n");
        }
        lb_str(&lb, "=== END OF UFS/SMMU PROBE ===\r\n");
    } else {
        lb_str(&lb, "Apps SMMU 0x15000000 NOT mapped in UEFI TTBR0\r\n");
    }

    write_log(root, &lb);
    if (root) root->Close(root);
    BS->FreePool(raw);
    BS->Stall(200000);
    con_puts(SystemTable, u"[Q8BUfsProbe] Done; returning EFI_SUCCESS to BDS...\r\n");
    return EFI_SUCCESS;
}
