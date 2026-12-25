#include "../probe/uefi.h"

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

static const EFI_GUID gUniXNULoaderProtocolGuid =
    {0x0f0a492e, 0x5a6a, 0x49f6, {0xa1, 0xbf, 0x74, 0x3c, 0x87, 0xab, 0x1c, 0xfe}};

typedef struct {
    EFI_HANDLE    Volume;
    const CHAR16 *KernelPath;
    const CHAR16 *BootArgs;
    void         *DeviceTree;
    UINTN         DeviceTreeSize;
    void         *Ramdisk;
    UINTN         RamdiskSize;
    const void   *Kexts;
    UINTN         KextCount;
} UNIXNU_LOADER_BOOT_REQUEST;

typedef struct _UNIXNU_LOADER_PROTOCOL UNIXNU_LOADER_PROTOCOL;
typedef EFI_STATUS (*UNIXNU_LOADER_BOOT)(
    UNIXNU_LOADER_PROTOCOL *This,
    const UNIXNU_LOADER_BOOT_REQUEST *Request
);

struct _UNIXNU_LOADER_PROTOCOL {
    UINT32 Revision;
    UINT32 Pad;
    UNIXNU_LOADER_BOOT Boot;
};

typedef struct {
    char  *buf;
    UINTN  cap;
    UINTN  len;
} LOGBUF;

static void lb_ch(LOGBUF *lb, char c) { if (lb->len + 1 < lb->cap) lb->buf[lb->len++] = c; }
static void lb_str(LOGBUF *lb, const char *s) { while (*s) lb_ch(lb, *s++); }
static void lb_hex(LOGBUF *lb, UINT64 v, int digits) {
    static const char hex[] = "0123456789abcdef";
    lb_str(lb, "0x");
    for (int i = digits - 1; i >= 0; i--) lb_ch(lb, hex[(v >> (i * 4)) & 0xf]);
}
static void lb_dec(LOGBUF *lb, UINT64 v) {
    char tmp[24]; int i = 0;
    if (v == 0) { lb_ch(lb, '0'); return; }
    while (v > 0) { tmp[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i > 0) lb_ch(lb, tmp[--i]);
}
static void lb_wstr(LOGBUF *lb, const CHAR16 *s) {
    if (!s) { lb_str(lb, "(null)"); return; }
    while (*s) { CHAR16 c = *s++; lb_ch(lb, (c < 0x80) ? (char)c : '?'); }
}
static UINT64 read_current_el(void) {
    UINT64 v;
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(v));
    return v;
}
static void write_named_log(EFI_FILE_PROTOCOL *root, const CHAR16 *path, LOGBUF *lb) {
    if (!root) return;
    EFI_FILE_PROTOCOL *oldf = NULL;
    if (!EFI_ERROR(root->Open(root, &oldf, (CHAR16 *)path,
                              EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) && oldf) {
        oldf->Delete(oldf);
    }
    EFI_FILE_PROTOCOL *logf = NULL;
    EFI_STATUS st = root->Open(root, &logf, (CHAR16 *)path,
                               EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
    if (!EFI_ERROR(st) && logf) {
        UINTN w = lb->len;
        logf->Write(logf, &w, lb->buf);
        logf->Flush(logf);
        logf->Close(logf);
    }
}
static void con_puts(EFI_SYSTEM_TABLE *st, const CHAR16 *s) {
    if (st && st->ConOut && st->ConOut->OutputString)
        st->ConOut->OutputString(st->ConOut, (CHAR16 *)s);
}

static EFI_STATUS read_file_all(EFI_BOOT_SERVICES *BS, EFI_FILE_PROTOCOL *root,
                                const CHAR16 *path, void **out_buf, UINTN *out_sz) {
    EFI_FILE_PROTOCOL *f = NULL;
    EFI_STATUS st = root->Open(root, &f, (CHAR16 *)path, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(st)) return st;

    UINT8 info_buf[256];
    UINTN info_sz = sizeof(info_buf);
    EFI_GUID fi_guid = gEfiFileInfoGuid;
    st = f->GetInfo(f, &fi_guid, &info_sz, info_buf);
    if (EFI_ERROR(st)) { f->Close(f); return st; }

    UINT64 fsz = ((EFI_FILE_INFO *)info_buf)->FileSize;
    void *buf = NULL;
    st = BS->AllocatePool(EfiLoaderData, (UINTN)fsz, &buf);
    if (EFI_ERROR(st) || !buf) { f->Close(f); return st; }

    UINTN rsz = (UINTN)fsz;
    st = f->Read(f, &rsz, buf);
    f->Close(f);
    if (EFI_ERROR(st) || rsz != (UINTN)fsz) {
        BS->FreePool(buf);
        return EFI_ERROR(st) ? st : EFI_BUFFER_TOO_SMALL;
    }
    *out_buf = buf;
    *out_sz = rsz;
    return EFI_SUCCESS;
}

EFI_STATUS efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    EFI_BOOT_SERVICES *BS = SystemTable->BootServices;
    EFI_STATUS st;

    BS->SetWatchdogTimer(0, 0, 0, NULL);
    con_puts(SystemTable, u"\r\n[Q8BStart] Testing DarwinBoot.efi on UEFI...\r\n");

    EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = NULL;
    EFI_FILE_PROTOCOL *root = NULL;
    int flag_deleted = 0;
    int auto_boot = 0;
    int boot_xnu = 0;
    const char *boot_mode = "NONE";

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
                EFI_FILE_PROTOCOL *xflag = NULL;
                if (!EFI_ERROR(root->Open(root, &xflag, u"\\EFI\\Q8B\\BOOT_XNU.FLAG",
                                          EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) && xflag) {
                    xflag->Delete(xflag);
                    boot_xnu = 1;
                    boot_mode = "ONE_SHOT";
                }
                if (!boot_xnu) {
                    EFI_FILE_PROTOCOL *aflag = NULL;
                    if (!EFI_ERROR(root->Open(root, &aflag, u"\\EFI\\Q8B\\AUTO_BOOT.FLAG",
                                              EFI_FILE_MODE_READ, 0)) && aflag) {
                        aflag->Close(aflag);
                        auto_boot = 1;
                        boot_xnu = 1;
                        boot_mode = "STANDALONE_AUTO";
                    }
                }
            }
        }
    }

    char *raw = NULL;
    const UINTN LOG_CAP = 16 * 1024;
    if (EFI_ERROR(BS->AllocatePool(EfiLoaderData, LOG_CAP, (void **)&raw)) || !raw) {
        if (root) root->Close(root);
        return EFI_NOT_FOUND;
    }
    LOGBUF lb = { raw, LOG_CAP, 0 };

    lb_str(&lb, "=== Q8BStart DarwinBoot Loader Report ===\r\n");
    lb_str(&lb, "BOOT_ONCE.FLAG deleted: "); lb_str(&lb, flag_deleted ? "YES\r\n" : "NO\r\n");
    lb_str(&lb, "BOOT_XNU.FLAG consumed: "); lb_str(&lb, (boot_xnu && !auto_boot) ? "YES\r\n" : "NO\r\n");
    lb_str(&lb, "AUTO_BOOT.FLAG present: "); lb_str(&lb, auto_boot ? "YES\r\n" : "NO\r\n");
    lb_str(&lb, "BootMode: "); lb_str(&lb, boot_mode); lb_str(&lb, "\r\n");
    lb_str(&lb, "CurrentEL: EL"); lb_dec(&lb, (read_current_el() >> 2) & 3); lb_str(&lb, "\r\n");
    lb_str(&lb, "UEFI Spec: "); lb_hex(&lb, SystemTable->Hdr.Revision, 8);
    lb_str(&lb, " FW Rev: "); lb_hex(&lb, SystemTable->FirmwareRevision, 8); lb_str(&lb, "\r\n");

    UNIXNU_LOADER_PROTOCOL *loader = NULL;
    void *drv_buf = NULL;
    UINTN drv_sz = 0;
    if (root) {
        st = read_file_all(BS, root, u"\\EFI\\UniXNU\\Drivers\\DarwinBoot.efi", &drv_buf, &drv_sz);
        lb_str(&lb, "Read DarwinBoot.efi: status="); lb_hex(&lb, st, 16);
        lb_str(&lb, " size="); lb_dec(&lb, drv_sz); lb_str(&lb, "\r\n");
    } else {
        st = EFI_NOT_FOUND;
        lb_str(&lb, "Root volume open failed\r\n");
    }

    if (!EFI_ERROR(st) && drv_buf && drv_sz > 0) {
        EFI_HANDLE drv_handle = NULL;
        st = BS->LoadImage(FALSE, ImageHandle, NULL, drv_buf, drv_sz, &drv_handle);
        lb_str(&lb, "LoadImage(DarwinBoot.efi): status="); lb_hex(&lb, st, 16);
        lb_str(&lb, " handle="); lb_hex(&lb, (UINT64)drv_handle, 16); lb_str(&lb, "\r\n");

        if (!EFI_ERROR(st) && drv_handle) {
            UINTN exit_sz = 0;
            CHAR16 *exit_data = NULL;
            st = BS->StartImage(drv_handle, &exit_sz, &exit_data);
            lb_str(&lb, "StartImage(DarwinBoot.efi): status="); lb_hex(&lb, st, 16);
            lb_str(&lb, " exit_data_sz="); lb_dec(&lb, exit_sz); lb_str(&lb, "\r\n");

            if (!EFI_ERROR(st)) {
                st = BS->LocateProtocol((EFI_GUID *)&gUniXNULoaderProtocolGuid, NULL, (void **)&loader);
                lb_str(&lb, "LocateProtocol(UNIXNU_LOADER_PROTOCOL): status="); lb_hex(&lb, st, 16);
                lb_str(&lb, " ptr="); lb_hex(&lb, (UINT64)loader, 16); lb_str(&lb, "\r\n");
                if (!EFI_ERROR(st) && loader) {
                    lb_str(&lb, "  Loader.Revision="); lb_hex(&lb, loader->Revision, 8);
                    lb_str(&lb, " Loader.Boot="); lb_hex(&lb, (UINT64)loader->Boot, 16);
                    lb_str(&lb, "\r\n");
                    con_puts(SystemTable, u"[Q8BStart] UNIXNU_LOADER_PROTOCOL OK!\r\n");
                }
            }
        }
        BS->FreePool(drv_buf);
    }

    if (boot_xnu && loader && loader->Boot && li && li->DeviceHandle && root) {
        CHAR16 boot_args[1000];
        static const CHAR16 default_args[] =
            u"-v serial=3 vc-text=1 debug=0x14e -enable_kprintf_spam kt_fixed_zones=120 "
            u"-no_slto_panic use_contiguous_hint=0 timebase-hz=24000000 acm_fastsim=1 "
            u"kernel_stack_pages=2 window-auto=0";

        void *args_buf = NULL;
        UINTN args_sz = 0;
        int got_file_args = 0;
        if (!EFI_ERROR(read_file_all(BS, root, u"\\EFI\\Q8B\\BOOT_ARGS.TXT", &args_buf, &args_sz)) && args_buf && args_sz > 0) {
            UINTN n = args_sz > 990 ? 990 : args_sz;
            const char *src = (const char *)args_buf;
            while (n > 0 && (src[n - 1] == '\r' || src[n - 1] == '\n' || src[n - 1] == ' ' || src[n - 1] == '\t' || src[n - 1] == '\0')) {
                n--;
            }
            if (n > 0) {
                for (UINTN i = 0; i < n; i++) {
                    unsigned char c = (unsigned char)src[i];
                    boot_args[i] = (c >= 0x20 && c <= 0x7e) ? (CHAR16)c : (CHAR16)' ';
                }
                boot_args[n] = 0;
                got_file_args = 1;
            }
            BS->FreePool(args_buf);
        }
        if (!got_file_args) {
            UINTN i = 0;
            while (default_args[i] && i < 999) { boot_args[i] = default_args[i]; i++; }
            boot_args[i] = 0;
        }

        const CHAR16 *kpath = u"\\EFI\\Q8B\\kernel.macho";
        void *rd_buf = NULL;
        UINTN rd_sz = 0;
        EFI_STATUS rd_st = read_file_all(BS, root, u"\\EFI\\Q8B\\scratch-data.img", &rd_buf, &rd_sz);
        if (EFI_ERROR(rd_st) || !rd_buf || rd_sz == 0) {
            rd_buf = NULL;
            rd_sz = 0;
        }
        lb_str(&lb, "Volume: "); lb_hex(&lb, (UINT64)li->DeviceHandle, 16); lb_str(&lb, "\r\n");
        lb_str(&lb, "KernelPath: "); lb_wstr(&lb, kpath); lb_str(&lb, "\r\n");
        lb_str(&lb, "Ramdisk: ");
        if (rd_buf && rd_sz > 0) {
            lb_dec(&lb, rd_sz); lb_str(&lb, " bytes\r\n");
        } else {
            lb_str(&lb, "none\r\n");
        }
        lb_str(&lb, "ArgsSource: "); lb_str(&lb, got_file_args ? "BOOT_ARGS.TXT\r\n" : "default\r\n");
        lb_str(&lb, "BootArgs: "); lb_wstr(&lb, boot_args); lb_str(&lb, "\r\n");
        lb_str(&lb, "Calling Loader->Boot()...\r\n");

        write_named_log(root, u"\\EFI\\Q8B\\XNU_PREBOOT.LOG", &lb);
        root->Close(root);
        root = NULL;

        con_puts(SystemTable, u"[Q8BStart] Calling DarwinBoot Loader->Boot()...\r\n");
        UNIXNU_LOADER_BOOT_REQUEST req;
        memset(&req, 0, sizeof(req));
        req.Volume = li->DeviceHandle;
        req.KernelPath = kpath;
        req.BootArgs = boot_args;
        req.DeviceTree = NULL;
        req.DeviceTreeSize = 0;
        req.Ramdisk = rd_buf;
        req.RamdiskSize = rd_sz;
        req.Kexts = NULL;
        req.KextCount = 0;

        EFI_STATUS bst = loader->Boot(loader, &req);
        if (rd_buf) { BS->FreePool(rd_buf); rd_buf = NULL; }

        /* Only reached on pre-ExitBootServices failure. */
        lb_str(&lb, "Loader->Boot FAILED: status=");
        lb_hex(&lb, bst, 16);
        lb_str(&lb, "\r\n=== END OF XNU PREBOOT ===\r\n");
        if (sfs && !EFI_ERROR(sfs->OpenVolume(sfs, &root)) && root) {
            write_named_log(root, u"\\EFI\\Q8B\\XNU_PREBOOT.LOG", &lb);
            root->Close(root);
            root = NULL;
        }
        con_puts(SystemTable, u"[Q8BStart] Loader->Boot FAILED; returning EFI_SUCCESS...\r\n");
        BS->FreePool(raw);
        BS->Stall(200000);
        return EFI_SUCCESS;
    }

    lb_str(&lb, "=== END OF LOADER TEST ===\r\n");
    write_named_log(root, u"\\EFI\\Q8B\\LOADER.LOG", &lb);
    if (root) root->Close(root);

    BS->FreePool(raw);
    BS->Stall(200000);
    con_puts(SystemTable, u"[Q8BStart] Done; returning EFI_SUCCESS to BDS...\r\n");
    return EFI_SUCCESS;
}
