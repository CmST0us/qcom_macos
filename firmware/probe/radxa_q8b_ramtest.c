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

#define RAMLOG_ADDR 0x0000c7000000ULL
#define RAMLOG_LEN  128U

typedef struct {
    char  *buf;
    UINTN  cap;
    UINTN  len;
} LOGBUF;

static void lb_ch(LOGBUF *lb, char c) { if (lb->len + 1 < lb->cap) lb->buf[lb->len++] = c; }
static void lb_str(LOGBUF *lb, const char *s) { while (*s) lb_ch(lb, *s++); }
static void lb_hex2(LOGBUF *lb, UINT8 v) {
    static const char hex[] = "0123456789abcdef";
    lb_ch(lb, hex[(v >> 4) & 0xf]);
    lb_ch(lb, hex[v & 0xf]);
}
static void con_puts(EFI_SYSTEM_TABLE *st, const CHAR16 *s) {
    if (st && st->ConOut && st->ConOut->OutputString)
        st->ConOut->OutputString(st->ConOut, (CHAR16 *)s);
}

static void cache_clean_range(UINT64 addr, UINTN len) {
    for (UINT64 a = addr & ~63ULL; a < addr + len; a += 64) {
        __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void cache_inval_range(UINT64 addr, UINTN len) {
    for (UINT64 a = addr & ~63ULL; a < addr + len; a += 64) {
        __asm__ volatile("dc ivac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void write_log(EFI_FILE_PROTOCOL *root, const char *buf, UINTN len) {
    if (!root) return;
    EFI_FILE_PROTOCOL *oldf = NULL;
    if (!EFI_ERROR(root->Open(root, &oldf, u"\\EFI\\Q8B\\RAMTEST.LOG",
                              EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) && oldf) {
        oldf->Delete(oldf);
    }
    EFI_FILE_PROTOCOL *f = NULL;
    if (!EFI_ERROR(root->Open(root, &f, u"\\EFI\\Q8B\\RAMTEST.LOG",
                              EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0)) && f) {
        UINTN w = len;
        f->Write(f, &w, (void *)buf);
        f->Flush(f);
        f->Close(f);
    }
}

EFI_STATUS efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    EFI_BOOT_SERVICES *BS = SystemTable->BootServices;
    EFI_RUNTIME_SERVICES *RT = SystemTable->RuntimeServices;
    EFI_STATUS st;

    BS->SetWatchdogTimer(0, 0, 0, NULL);
    con_puts(SystemTable, u"\r\n[Q8BRamTest] Starting...\r\n");

    EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = NULL;
    EFI_FILE_PROTOCOL *root = NULL;
    int flag_deleted = 0;
    int write_mode = 0;

    st = BS->HandleProtocol(ImageHandle, (EFI_GUID *)&gEfiLoadedImageProtocolGuid, (void **)&li);
    if (!EFI_ERROR(st) && li && li->DeviceHandle) {
        st = BS->HandleProtocol(li->DeviceHandle, (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid, (void **)&sfs);
        if (!EFI_ERROR(st) && sfs) {
            st = sfs->OpenVolume(sfs, &root);
            if (!EFI_ERROR(st) && root) {
                EFI_FILE_PROTOCOL *bf = NULL;
                if (!EFI_ERROR(root->Open(root, &bf, u"\\EFI\\Q8B\\BOOT_ONCE.FLAG",
                                          EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) && bf) {
                    bf->Delete(bf);
                    flag_deleted = 1;
                }
                EFI_FILE_PROTOCOL *wf = NULL;
                if (!EFI_ERROR(root->Open(root, &wf, u"\\EFI\\Q8B\\RAMTEST_WRITE.FLAG",
                                          EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) && wf) {
                    wf->Delete(wf);
                    write_mode = 1;
                }
            }
        }
    }

    char *raw = NULL;
    const UINTN LOG_CAP = 8192;
    if (EFI_ERROR(BS->AllocatePool(EfiLoaderData, LOG_CAP, (void **)&raw)) || !raw) {
        if (root) root->Close(root);
        return EFI_NOT_FOUND;
    }
    LOGBUF lb = { raw, LOG_CAP, 0 };
    volatile UINT8 *p = (volatile UINT8 *)RAMLOG_ADDR;

    lb_str(&lb, "=== Q8BRamTest Report ===\r\n");
    lb_str(&lb, "BOOT_ONCE.FLAG deleted: "); lb_str(&lb, flag_deleted ? "YES\r\n" : "NO\r\n");
    lb_str(&lb, "Target PA: 0x0000c7000000\r\n");

    if (write_mode) {
        static const char magic[] = "Q8B_RAMLOG_MAGIC_2026:PERSIST_TEST_0123456789ABCDEF\r\n";
        for (UINTN i = 0; i < RAMLOG_LEN; i++) p[i] = (UINT8)0xA5;
        for (UINTN i = 0; magic[i] != '\0' && i < RAMLOG_LEN; i++) p[i] = (UINT8)magic[i];
        cache_clean_range(RAMLOG_ADDR, RAMLOG_LEN);

        lb_str(&lb, "Mode: WRITE\r\n");
        lb_str(&lb, "WROTE MAGIC; CALLING EfiResetCold\r\n");
        write_log(root, lb.buf, lb.len);
        if (root) root->Close(root);
        BS->FreePool(raw);
        BS->Stall(200000);
        con_puts(SystemTable, u"[Q8BRamTest] Wrote magic; calling EfiResetCold...\r\n");
        RT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
        con_puts(SystemTable, u"[Q8BRamTest] EfiResetCold returned; returning EFI_SUCCESS\r\n");
        return EFI_SUCCESS;
    } else {
        cache_inval_range(RAMLOG_ADDR, RAMLOG_LEN);
        UINT8 snap[64];
        for (UINTN i = 0; i < sizeof(snap); i++) snap[i] = p[i];

        lb_str(&lb, "Mode: READ\r\n");
        lb_str(&lb, "HEX: ");
        for (UINTN i = 0; i < sizeof(snap); i++) {
            lb_hex2(&lb, snap[i]);
            if (i % 16 == 15) lb_str(&lb, "\r\n     ");
            else lb_ch(&lb, ' ');
        }
        lb_str(&lb, "\r\nASCII: ");
        for (UINTN i = 0; i < sizeof(snap); i++) {
            UINT8 c = snap[i];
            lb_ch(&lb, (c >= 32 && c < 127) ? (char)c : '.');
        }
        lb_str(&lb, "\r\n");

        static const char expected[] = "Q8B_RAMLOG_MAGIC_2026";
        int match = 1;
        for (UINTN i = 0; expected[i] != '\0'; i++) {
            if (snap[i] != (UINT8)expected[i]) { match = 0; break; }
        }
        lb_str(&lb, "MAGIC_MATCH: "); lb_str(&lb, match ? "YES\r\n" : "NO\r\n");
        write_log(root, lb.buf, lb.len);
        if (root) root->Close(root);
        BS->FreePool(raw);
        BS->Stall(200000);
        con_puts(SystemTable, match
            ? u"[Q8BRamTest] READ MAGIC_MATCH=YES; returning EFI_SUCCESS\r\n"
            : u"[Q8BRamTest] READ MAGIC_MATCH=NO; returning EFI_SUCCESS\r\n");
        return EFI_SUCCESS;
    }
}
