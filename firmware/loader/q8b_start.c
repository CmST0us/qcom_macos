#include "../fastboot/fb_uefi_ext.h"
#include "../fastboot/boot_image.h"
#include "../fastboot/boot_payload.h"
#include "boot_args.h"
#include "kernel_volume.h"
#include "boot_log_reader.h"
#include "lz4.h"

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

void *memmove(void *dst, const void *src, size_t n) {
    UINT8 *d = dst;
    const UINT8 *s = src;
    if ((uintptr_t)d <= (uintptr_t)s || (uintptr_t)d - (uintptr_t)s >= n)
        return memcpy(dst, src, n);
    while (n) {
        n--;
        d[n] = s[n];
    }
    return dst;
}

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
static void con_puts(EFI_SYSTEM_TABLE *st, const CHAR16 *s);
static EFI_STATUS read_file_all(EFI_BOOT_SERVICES *BS, EFI_FILE_PROTOCOL *root,
                                const CHAR16 *path, void **out_buf, UINTN *out_sz);

static void write_named_bytes(EFI_FILE_PROTOCOL *root, const CHAR16 *path, const void *buf, UINTN len) {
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
        UINTN w = len;
        logf->Write(logf, &w, (void *)buf);
        logf->Flush(logf);
        logf->Close(logf);
    }
}

static EFI_STATUS probe_file(EFI_FILE_PROTOCOL *root, const CHAR16 *path) {
    EFI_FILE_PROTOCOL *f = NULL;
    EFI_STATUS st = root->Open(root, &f, (CHAR16 *)path, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(st)) return st;
    if (!f) return EFI_DEVICE_ERROR;
    f->Close(f);
    return st;
}

static EFI_STATUS delete_named_file(EFI_FILE_PROTOCOL *root, const CHAR16 *path) {
    EFI_FILE_PROTOCOL *f = NULL;
    EFI_STATUS st = root->Open(root, &f, (CHAR16 *)path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
    if (EFI_ERROR(st)) return st;
    if (!f) return EFI_DEVICE_ERROR;
    return f->Delete(f);
}

static void write_named_log(EFI_FILE_PROTOCOL *root, const CHAR16 *path, LOGBUF *lb) {
    write_named_bytes(root, path, lb->buf, lb->len);
}

static const CHAR16 usb_log_path[] = u"\\EFI\\Q8B\\USB_BOOT.LOG";
static const CHAR16 usb_image_path[] = u"\\EFI\\Q8B\\usb.efi";
static const CHAR16 tcp_image_path[] = u"\\EFI\\Q8B\\Q8BFastboot.efi";

enum boot_disk { DISK_INVALID = -1, DISK_UFS, DISK_NVME, DISK_AUTO };
static enum boot_disk recovery_disk(EFI_BOOT_SERVICES *bs, EFI_HANDLE device, EFI_FILE_PROTOCOL *root);

static void log_status(LOGBUF *lb, const char *step, EFI_STATUS status) {
    lb_str(lb, step);
    lb_str(lb, ": status=");
    lb_hex(lb, status, 16);
    lb_str(lb, "\r\n");
}

enum usb_request { USB_ABSENT, USB_CONSUMED, USB_BLOCKED };

static enum usb_request consume_usb_flag(EFI_FILE_PROTOCOL *root, LOGBUF *lb) {
    static const CHAR16 path[] = u"\\EFI\\Q8B\\USB_FASTBOOT.FLAG";
    EFI_STATUS st = probe_file(root, path);
    if (st == EFI_NOT_FOUND) return USB_ABSENT;
    log_status(lb, "Open USB_FASTBOOT.FLAG", st);
    if (st != EFI_SUCCESS) return USB_BLOCKED;

    /* Delete closes the handle even on EFI_WARN_DELETE_FAILURE. */
    st = delete_named_file(root, path);
    log_status(lb, "Delete USB_FASTBOOT.FLAG", st);
    if (st != EFI_SUCCESS) return USB_BLOCKED;
    st = probe_file(root, path);
    log_status(lb, "Reopen USB_FASTBOOT.FLAG (expect EFI_NOT_FOUND)", st);
    return st == EFI_NOT_FOUND ? USB_CONSUMED : USB_BLOCKED;
}

#define EFI_FILE_DIRECTORY 0x10

static int check_usb_assets(EFI_FILE_PROTOCOL *root, LOGBUF *lb) {
    static const CHAR16 *const paths[] = {
        usb_image_path, u"\\EFI\\Q8B\\usb.dtb", u"\\EFI\\Q8B\\usb.cpio.gz"
    };
    for (UINTN i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        EFI_FILE_PROTOCOL *f = NULL;
        EFI_STATUS st = root->Open(root, &f, (CHAR16 *)paths[i], EFI_FILE_MODE_READ, 0);
        lb_wstr(lb, paths[i]);
        if (EFI_ERROR(st) || !f) {
            log_status(lb, " Open", st);
            return 0;
        }
        union { EFI_FILE_INFO info; UINT8 bytes[256]; } buf;
        UINTN size = sizeof(buf);
        st = f->GetInfo(f, (EFI_GUID *)&gEfiFileInfoGuid, &size, &buf);
        f->Close(f);
        if (st != EFI_SUCCESS || size < offsetof(EFI_FILE_INFO, FileName)) {
            log_status(lb, " GetInfo", st);
            return 0;
        }
        lb_str(lb, " size="); lb_dec(lb, buf.info.FileSize); lb_str(lb, "\r\n");
        if (!buf.info.FileSize || (buf.info.Attribute & EFI_FILE_DIRECTORY)) return 0;
    }
    return 1;
}

#define MEDIA_FILEPATH_DP 0x04

/* Append a FilePath node to the ESP's device path, replacing its final End node. */
static EFI_STATUS esp_file_device_path(EFI_BOOT_SERVICES *bs, EFI_HANDLE device,
                                       const CHAR16 *name, UINT16 name_bytes, EFI_DEVICE_PATH_PROTOCOL **out) {
    struct boot_log_partition esp;
    if (!boot_log_path(bs, device, &esp)) return EFI_UNSUPPORTED;
    const EFI_DEVICE_PATH_PROTOCOL *node = dp_next_node(&esp.hd->Header);
    const UINTN prefix = esp.parent_bytes + sizeof(*esp.hd);
    const UINT16 file_len = sizeof(*node) + name_bytes;
    const EFI_DEVICE_PATH_PROTOCOL file = {
        MEDIA_DEVICE_PATH, MEDIA_FILEPATH_DP, { (UINT8)file_len, (UINT8)(file_len >> 8) }
    };
    UINT8 *path = NULL;
    EFI_STATUS st = bs->AllocatePool(EfiLoaderData, prefix + file_len + sizeof(*node), (void **)&path);
    if (EFI_ERROR(st)) return st;
    if (!path) return EFI_DEVICE_ERROR;
    memcpy(path, esp.path, prefix);
    memcpy(path + prefix, &file, sizeof(file));
    memcpy(path + prefix + sizeof(file), name, name_bytes);
    memcpy(path + prefix + file_len, node, sizeof(*node));
    *out = (EFI_DEVICE_PATH_PROTOCOL *)path;
    return EFI_SUCCESS;
}

static void launch_usb_fastboot(EFI_SYSTEM_TABLE *st, EFI_HANDLE parent, EFI_HANDLE device,
                                EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs, EFI_FILE_PROTOCOL **root,
                                LOGBUF *lb, enum boot_disk target) {
    static const CHAR16 base_options[] =
        u"acpi=off clk_ignore_unused reboot=cold earlycon console=ttyMSM0,115200 panic=10 "
        u"rdinit=/init dtb=\\EFI\\Q8B\\usb.dtb initrd=\\EFI\\Q8B\\usb.cpio.gz";
    static const CHAR16 nvme_option[] = u" q8b-nvme=1";
    CHAR16 options[(sizeof(base_options) + sizeof(nvme_option)) / sizeof(CHAR16) - 1];
    EFI_BOOT_SERVICES *bs = st->BootServices;
    EFI_DEVICE_PATH_PROTOCOL *path = NULL;
    EFI_HANDLE child = NULL;
    EFI_LOADED_IMAGE_PROTOCOL *loaded = NULL;
    EFI_STATUS status;

    if (target != DISK_UFS && target != DISK_NVME) {
        lb_str(lb, "Invalid recovery namespace\r\n");
        goto failed;
    }
    if (!check_usb_assets(*root, lb)) {
        lb_str(lb, "USB assets incomplete\r\n");
        goto failed;
    }
    status = esp_file_device_path(bs, device, usb_image_path, sizeof(usb_image_path), &path);
    log_status(lb, "FileDevicePath(usb.efi)", status);
    if (status != EFI_SUCCESS) goto failed;

    /* Let firmware load the large image directly from the same ESP as the DTB and initrd. */
    status = bs->LoadImage(FALSE, parent, path, NULL, 0, &child);
    bs->FreePool(path);
    log_status(lb, "LoadImage(usb.efi)", status);
    if (status != EFI_SUCCESS || !child) goto failed;

    status = bs->HandleProtocol(child, (EFI_GUID *)&gEfiLoadedImageProtocolGuid, (void **)&loaded);
    log_status(lb, "LoadedImage(usb.efi)", status);
    if (status != EFI_SUCCESS || !loaded) goto failed;
    if (loaded->DeviceHandle != device) {
        lb_str(lb, "LoadedImage.DeviceHandle does not match ESP\r\n");
        goto failed;
    }
    UINT32 option_bytes = sizeof(base_options);
    memcpy(options, base_options, sizeof(base_options));
    if (target == DISK_NVME) {
        memcpy(options + sizeof(base_options) / sizeof(CHAR16) - 1, nvme_option, sizeof(nvme_option));
        option_bytes = sizeof(options);
    }
    loaded->LoadOptions = options;
    loaded->LoadOptionsSize = option_bytes;
    lb_str(lb, "LoadOptions: "); lb_wstr(lb, options); lb_str(lb, "\r\nStartImage(usb.efi)\r\n");
    write_named_log(*root, usb_log_path, lb);
    (*root)->Close(*root);
    *root = NULL;
    con_puts(st, u"[Q8BStart] Launching USB Fastboot via usb.efi...\r\n");
    status = bs->StartImage(child, NULL, NULL);
    /* A successful Linux handoff never returns. Firmware unloads a returned EFI application. */
    child = NULL;
    log_status(lb, "StartImage(usb.efi) returned", status);
    status = sfs->OpenVolume(sfs, root);
    if (EFI_ERROR(status) || !*root) {
        *root = NULL;
        con_puts(st, u"[Q8BStart] usb.efi returned, cannot reopen ESP\r\n");
        return;
    }

failed:
    if (child) bs->UnloadImage(child);
    lb_str(lb, "USB Fastboot failed\r\n");
    write_named_log(*root, usb_log_path, lb);
    con_puts(st, u"[Q8BStart] USB Fastboot failed, see USB_BOOT.LOG\r\n");
}

static int check_fastboot_hotkey(EFI_SYSTEM_TABLE *st) {
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL *con_in = (EFI_SIMPLE_TEXT_INPUT_PROTOCOL *)st->ConIn;
    if (!con_in || !con_in->ReadKeyStroke) return 0;
    for (int i = 0; i < 10; i++) {
        EFI_INPUT_KEY key;
        if (!EFI_ERROR(con_in->ReadKeyStroke(con_in, &key))) {
            if (key.UnicodeChar == 'f' || key.UnicodeChar == 'F') return 1;
        }
        st->BootServices->Stall(10000);
    }
    return 0;
}

static EFI_STATUS launch_fastboot(EFI_SYSTEM_TABLE *st, EFI_HANDLE ImageHandle, EFI_HANDLE device,
                                  EFI_FILE_PROTOCOL **root_ptr, LOGBUF *lb, const char *reason) {
    EFI_BOOT_SERVICES *BS = st->BootServices;
    EFI_FILE_PROTOCOL *root = *root_ptr;
    void *fb_buf = NULL;
    UINTN fb_sz = 0;
    EFI_STATUS fst = EFI_NOT_FOUND;
    if (root) {
        fst = read_file_all(BS, root, tcp_image_path, &fb_buf, &fb_sz);
        lb_str(lb, "BootMode: "); lb_str(lb, reason); lb_str(lb, "\r\n");
        lb_str(lb, "Read Q8BFastboot.efi: status="); lb_hex(lb, fst, 16);
        lb_str(lb, " size="); lb_dec(lb, fb_sz); lb_str(lb, "\r\n");
        write_named_log(root, u"\\EFI\\Q8B\\XNU_PREBOOT.LOG", lb);
        root->Close(root);
        *root_ptr = NULL;
    }
    if (EFI_ERROR(fst) || !fb_buf || fb_sz == 0) {
        con_puts(st, u"[Q8BStart] Q8BFastboot.efi missing or unreadable\r\n");
        return EFI_NOT_FOUND;
    }
    con_puts(st, u"[Q8BStart] Launching Q8BFastboot.efi...\r\n");
    EFI_HANDLE fb_handle = NULL;
    EFI_DEVICE_PATH_PROTOCOL *path = NULL;
    fst = esp_file_device_path(BS, device, tcp_image_path, sizeof(tcp_image_path), &path);
    if (fst == EFI_SUCCESS) {
        fst = BS->LoadImage(FALSE, ImageHandle, path, fb_buf, fb_sz, &fb_handle);
        BS->FreePool(path);
    }
    BS->FreePool(fb_buf);
    if (fst == EFI_SUCCESS && fb_handle) {
        EFI_LOADED_IMAGE_PROTOCOL *loaded = NULL;
        if (BS->HandleProtocol(fb_handle, (EFI_GUID *)&gEfiLoadedImageProtocolGuid,
                               (void **)&loaded) != EFI_SUCCESS || !loaded || loaded->DeviceHandle != device) {
            BS->UnloadImage(fb_handle);
            return EFI_UNSUPPORTED;
        }
        UINTN exit_sz = 0;
        CHAR16 *exit_data = NULL;
        fst = BS->StartImage(fb_handle, &exit_sz, &exit_data);
    }
    return fst;
}

static void enter_fastboot(EFI_SYSTEM_TABLE *st, EFI_HANDLE parent, EFI_HANDLE device,
                           EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs, EFI_FILE_PROTOCOL **root,
                           LOGBUF *lb, const char *reason, int prefer_usb) {
    enum boot_disk target = recovery_disk(st->BootServices, device, *root);
    if (prefer_usb || target != DISK_UFS) {
        lb_str(lb, "USB Fastboot: "); lb_str(lb, reason); lb_str(lb, "\r\n");
        launch_usb_fastboot(st, parent, device, sfs, root, lb, target);
    }
    /* TCP Fastboot reads the static command line verbatim and defaults to
     * UFS. A returned NVMe rescue must go back to firmware instead. */
    if (target == DISK_UFS) (void)launch_fastboot(st, parent, device, root, lb, reason);
    if (*root) (*root)->Close(*root);
}

static void con_puts(EFI_SYSTEM_TABLE *st, const CHAR16 *s) {
    if (st && st->ConOut && st->ConOut->OutputString)
        st->ConOut->OutputString(st->ConOut, (CHAR16 *)s);
}

static EFI_STATUS open_file_limit(EFI_FILE_PROTOCOL *root, const CHAR16 *path, UINTN limit,
                                  EFI_FILE_PROTOCOL **file, UINTN *size) {
    EFI_FILE_PROTOCOL *f = NULL;
    EFI_STATUS st = root->Open(root, &f, (CHAR16 *)path, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(st)) return st;
    if (!f) return EFI_DEVICE_ERROR;

    union { EFI_FILE_INFO info; UINT8 bytes[256]; } info_buf;
    UINTN info_sz = sizeof(info_buf);
    EFI_GUID fi_guid = gEfiFileInfoGuid;
    st = f->GetInfo(f, &fi_guid, &info_sz, &info_buf);
    if (st != EFI_SUCCESS) { f->Close(f); return st; }

    if (info_sz < offsetof(EFI_FILE_INFO, FileName) || info_sz > sizeof(info_buf) ||
        (info_buf.info.Attribute & EFI_FILE_DIRECTORY) ||
        !info_buf.info.FileSize || info_buf.info.FileSize > limit) {
        f->Close(f);
        return EFI_UNSUPPORTED;
    }
    *file = f;
    *size = info_buf.info.FileSize;
    return EFI_SUCCESS;
}

static EFI_STATUS read_file_limit(EFI_BOOT_SERVICES *BS, EFI_FILE_PROTOCOL *root,
                                  const CHAR16 *path, void **out_buf, UINTN *out_sz, UINTN limit) {
    EFI_FILE_PROTOCOL *f = NULL;
    UINTN fsz;
    EFI_STATUS st = open_file_limit(root, path, limit, &f, &fsz);
    if (st != EFI_SUCCESS) return st;
    void *buf = NULL;
    st = BS->AllocatePool(EfiLoaderData, fsz, &buf);
    if (EFI_ERROR(st) || !buf) { f->Close(f); return EFI_ERROR(st) ? st : EFI_OUT_OF_RESOURCES; }

    UINTN rsz = fsz;
    st = f->Read(f, &rsz, buf);
    f->Close(f);
    if (st != EFI_SUCCESS || rsz != fsz) {
        BS->FreePool(buf);
        return EFI_ERROR(st) ? st : EFI_BUFFER_TOO_SMALL;
    }
    *out_buf = buf;
    *out_sz = rsz;
    return EFI_SUCCESS;
}

static EFI_STATUS read_file_all(EFI_BOOT_SERVICES *bs, EFI_FILE_PROTOCOL *root,
                                const CHAR16 *path, void **data, UINTN *size) {
    return read_file_limit(bs, root, path, data, size, UINT64_MAX);
}

static const CHAR16 preboot_log[] = u"\\EFI\\Q8B\\XNU_PREBOOT.LOG";

static void record_kernel_read(EFI_FILE_PROTOCOL *root, void *log) {
    LOGBUF *lb = log;
    lb_str(lb, "DarwinBoot read entire USB kernel from memory\r\n");
    write_named_log(root, preboot_log, lb);
}

static void record_bundle_read(EFI_FILE_PROTOCOL *root, void *log) {
    LOGBUF *lb = log;
    lb_str(lb, "DarwinBoot read entire QFB2 kernel from memory\r\n");
    write_named_log(root, preboot_log, lb);
}

struct trial_inputs {
    void *seed;
    UINTN seed_size;
    char *args;
    UINTN args_size;
};

static EFI_STATUS copy_trial_file(EFI_BOOT_SERVICES *bs, struct kernel_file *file,
                                  const UINT8 *source, UINTN length) {
    void *buffer = NULL;
    EFI_STATUS st = bs->AllocatePool(EfiLoaderData, length, &buffer);
    if (EFI_ERROR(st) || !buffer) return EFI_OUT_OF_RESOURCES;
    bs->CopyMem(buffer, (void *)source, length);
    file->data = buffer;
    file->length = length;
    return EFI_SUCCESS;
}

struct bundle_layout {
    struct fb_bundle_sizes lengths;
    struct fb_bundle_runtime runtime;
};

/* The entire suffix is literal for both delta versions. Check both size tables before
 * using any untrusted offset or reading the installed kernel. */
static EFI_STATUS inspect_bundle(const UINT8 *data, UINTN size, struct bundle_layout *layout) {
    struct fb_bundle_sizes lengths;
    if (size < sizeof(lengths)) return EFI_INVALID_PARAMETER;
    memcpy(&lengths, data + size - sizeof(lengths), sizeof(lengths));
    UINT64 base = (UINT64)lengths.kernel + lengths.adt + lengths.seed + lengths.args;
    if (base > size - sizeof(lengths) ||
        !lengths.kernel || !lengths.adt || lengths.adt > 16 * 1024 * 1024 ||
        lengths.seed < 32 || !lengths.args || lengths.args > STATIC_ARGS_LIMIT) return EFI_INVALID_PARAMETER;

    const UINT8 *seed = data + lengths.kernel + lengths.adt;
    const UINT8 *args = seed + lengths.seed;
    for (UINTN i = 0; i < 8; i++) if (seed[i] != "DBRDISK1"[i]) return EFI_INVALID_PARAMETER;
    for (UINTN i = 0; i < lengths.args; i++) {
        if (args[i] < 0x20 || args[i] > 0x7e) return EFI_INVALID_PARAMETER;
    }
    struct fb_bundle_runtime rt = {0};
    UINTN extra = size - sizeof(lengths) - (UINTN)base;
    if (extra) {
        if (extra < sizeof(rt)) return EFI_INVALID_PARAMETER;
        memcpy(&rt, data + size - sizeof(lengths) - sizeof(rt), sizeof(rt));
        if ((UINT64)rt.trust + rt.addon != extra - sizeof(rt) ||
            rt.trust < 8 || rt.trust > 16 * 1024 * 1024 ||
            rt.addon < 24 || rt.addon > 64 * 1024 * 1024) return EFI_INVALID_PARAMETER;
    }
    layout->lengths = lengths;
    layout->runtime = rt;
    return EFI_SUCCESS;
}

#define QFD2_BASE_SIZE 142950400u
#define QFD2_TAIL_SIZE (6u * 1024u * 1024u)

static EFI_STATUS xor_from_file(EFI_FILE_PROTOCOL *file, UINT8 *dest, UINTN length,
                                UINT8 *scratch, UINTN capacity) {
    while (length) {
        UINTN count = length < capacity ? length : capacity;
        UINTN read = count;
        EFI_STATUS st = file->Read(file, &read, scratch);
        if (st != EFI_SUCCESS) return st;
        if (read != count) return EFI_DEVICE_ERROR;
        for (UINTN i = 0; i < count; i++) dest[i] ^= scratch[i];
        dest += count;
        length -= count;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS restore_mapped(EFI_FILE_PROTOCOL *file, UINT8 *kernel, UINTN size,
                                 const UINT32 *offsets, UINTN count, UINT8 *scratch, UINTN capacity) {
    UINTN cursor = 0;
    for (UINTN i = 0; i < count; ++i) {
        UINTN length = size < FB_DELTA_BLOCK ? size : FB_DELTA_BLOCK;
        if (offsets[i] != cursor) {
            if (!file->SetPosition) return EFI_UNSUPPORTED;
            EFI_STATUS st = file->SetPosition(file, offsets[i]);
            if (st != EFI_SUCCESS) return st;
        }
        EFI_STATUS st = xor_from_file(file, kernel, length, scratch, capacity);
        if (st != EFI_SUCCESS) return st;
        cursor = offsets[i] + length;
        kernel += length;
        size -= length;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS restore_delta(EFI_FILE_PROTOCOL *root, UINT8 *kernel, UINTN kernel_size,
                                UINT8 *scratch, UINTN capacity, const UINT32 *offsets, UINTN count, LOGBUF *lb) {
    if (offsets) {
        if (count != (kernel_size + FB_DELTA_BLOCK - 1) / FB_DELTA_BLOCK || offsets[0])
            return EFI_INVALID_PARAMETER;
        for (UINTN i = 0; i < count; ++i) {
            UINTN length = kernel_size - i * FB_DELTA_BLOCK;
            if (length > FB_DELTA_BLOCK) length = FB_DELTA_BLOCK;
            if (offsets[i] > QFD2_BASE_SIZE - length) return EFI_INVALID_PARAMETER;
        }
    }
    EFI_FILE_PROTOCOL *file = NULL;
    UINTN base_size;
    EFI_STATUS st = open_file_limit(root, Q8B_KERNEL_PATH, QFD2_BASE_SIZE, &file, &base_size);
    if (st != EFI_SUCCESS) return st;
    if (base_size != QFD2_BASE_SIZE) {
        file->Close(file);
        return EFI_UNSUPPORTED;
    }
    if (offsets) {
        st = restore_mapped(file, kernel, kernel_size, offsets, count, scratch, capacity);
        EFI_STATUS closed = file->Close(file);
        if (st != EFI_SUCCESS) return st;
        if (closed != EFI_SUCCESS) return closed;
        lb_str(lb, "QFD3 restored kernel blocks="); lb_dec(lb, count);
        lb_str(lb, " base="); lb_dec(lb, base_size); lb_str(lb, "\r\n");
        return EFI_SUCCESS;
    }
    /* The prelinked tables move with the end of the Mach-O. The base ranges
     * may overlap when the new kernel grows, so seek to the exact tail. */
    UINTN tail = kernel_size >= QFD2_TAIL_SIZE && base_size >= QFD2_TAIL_SIZE ? QFD2_TAIL_SIZE : 0;
    UINTN prefix = kernel_size - tail;
    if (prefix > base_size) prefix = base_size;
    if (capacity > 1024 * 1024) capacity = 1024 * 1024;
    st = xor_from_file(file, kernel, prefix, scratch, capacity);
    if (st == EFI_SUCCESS && tail) {
        if (prefix != base_size - tail)
            st = file->SetPosition ? file->SetPosition(file, base_size - tail) : EFI_UNSUPPORTED;
        if (st == EFI_SUCCESS)
            st = xor_from_file(file, kernel + kernel_size - tail, tail, scratch, capacity);
    }
    EFI_STATUS closed = file->Close(file);
    if (st != EFI_SUCCESS) return st;
    if (closed != EFI_SUCCESS) return closed;
    lb_str(lb, "QFD2 restored kernel prefix="); lb_dec(lb, prefix);
    lb_str(lb, " tail="); lb_dec(lb, tail);
    lb_str(lb, " base="); lb_dec(lb, base_size); lb_str(lb, "\r\n");
    return EFI_SUCCESS;
}

/* All bytes after the kernel have independent owners. DarwinBoot closes
 * the kernel file before it opens the ADT or consumes the seed. */
static EFI_STATUS split_bundle(struct kernel_volume *volume, const struct bundle_layout *layout,
                               struct trial_inputs *trial, LOGBUF *lb) {
    EFI_BOOT_SERVICES *bs = volume->bs;
    struct fb_bundle_sizes lengths = layout->lengths;
    struct fb_bundle_runtime rt = layout->runtime;
    UINT8 *adt = volume->kernel.data + lengths.kernel;
    UINT8 *seed = adt + lengths.adt;
    if (rt.trust) {
        UINT8 *trust = seed + lengths.seed + lengths.args;
        if (EFI_ERROR(copy_trial_file(bs, &volume->trust, trust, rt.trust)) ||
            EFI_ERROR(copy_trial_file(bs, &volume->addon, trust + rt.trust, rt.addon)))
            return EFI_OUT_OF_RESOURCES;
        lb_str(lb, "QFB2 trust="); lb_dec(lb, rt.trust);
        lb_str(lb, " addon="); lb_dec(lb, rt.addon); lb_str(lb, "\r\n");
    }
    if (EFI_ERROR(copy_trial_file(bs, &volume->adt, adt, lengths.adt))) return EFI_OUT_OF_RESOURCES;
    void *sidecar = NULL;
    if (EFI_ERROR(bs->AllocatePool(EfiLoaderData, (UINTN)lengths.seed + lengths.args, &sidecar)) || !sidecar)
        return EFI_OUT_OF_RESOURCES;
    bs->CopyMem(sidecar, seed, (UINTN)lengths.seed + lengths.args);
    trial->seed = sidecar;
    trial->seed_size = lengths.seed;
    trial->args = (char *)sidecar + lengths.seed;
    trial->args_size = lengths.args;
    lb_str(lb, "QFB2 kernel="); lb_dec(lb, lengths.kernel);
    lb_str(lb, " adt="); lb_dec(lb, lengths.adt);
    lb_str(lb, " seed="); lb_dec(lb, lengths.seed); lb_str(lb, "\r\n");
    return EFI_SUCCESS;
}

static EFI_STATUS unpack_kernel(EFI_FILE_PROTOCOL *root, struct kernel_volume *volume, struct fb_payload *p,
                                UINTN size, struct trial_inputs *trial, LOGBUF *lb) {
    if (!fb_payload_valid(p, size)) return EFI_INVALID_PARAMETER;
    int mapped = p->magic == FB_MAPPED_MAGIC;
    int delta = p->magic == FB_DELTA_MAGIC || mapped;
    int bundle = p->magic == FB_BUNDLE_MAGIC || delta;
    if (bundle != (trial != NULL)) return EFI_INVALID_PARAMETER;
    UINT8 *stream = p->packed;
    UINTN stream_size = p->packed_size;
    const UINT32 *offsets = NULL;
    UINT32 count = 0;
    if (mapped) {
        if (stream_size < sizeof(count)) return EFI_INVALID_PARAMETER;
        memcpy(&count, stream, sizeof(count));
        if (!count || count > FB_KERNEL_LIMIT / FB_DELTA_BLOCK) return EFI_INVALID_PARAMETER;
        UINTN table_size = (1u + count) * sizeof(UINT32);
        if (table_size >= stream_size) return EFI_INVALID_PARAMETER;
        offsets = (const UINT32 *)(stream + sizeof(count));
        stream += table_size;
        stream_size -= table_size;
    }
    lb_str(lb, bundle ? "QFB2 id=" : "USB boot id="); lb_hex(lb, p->request_id, 8);
    lb_str(lb, bundle ? " unpacked=" : " kernel="); lb_dec(lb, p->kernel_size);
    lb_str(lb, " lz4="); lb_dec(lb, p->packed_size); lb_str(lb, "\r\n");

    void *data = NULL;
    EFI_BOOT_SERVICES *bs = volume->bs;
    EFI_STATUS st = bs->AllocatePool(EfiLoaderData, p->kernel_size, &data);
    if (EFI_ERROR(st) || !data) return EFI_OUT_OF_RESOURCES;
    int decoded = LZ4_decompress_safe((const char *)stream, data, (int)stream_size, p->kernel_size);
    struct bundle_layout layout = {0};
    if (decoded != (int)p->kernel_size) goto corrupt;
    if (bundle && inspect_bundle(data, p->kernel_size, &layout) != EFI_SUCCESS) goto corrupt;
    if (delta) {
        /* The nonempty LZ4 block is no longer needed. Reuse it for bounded
         * reads from the same ESP that supplied the consumed request. */
        st = restore_delta(root, data, layout.lengths.kernel, stream, stream_size, offsets, count, lb);
        if (st != EFI_SUCCESS) {
            log_status(lb, mapped ? "QFD3 read kernel.macho" : "QFD2 read kernel.macho", st);
            goto corrupt;
        }
    }
    UINT32 crc = 0;
    const UINT8 *kernel = NULL;
    size_t length = 0;
    if (!bs->CalculateCrc32 || bs->CalculateCrc32(data, p->kernel_size, &crc) != EFI_SUCCESS ||
        crc != p->kernel_crc32) goto corrupt;
    UINTN kernel_size = bundle ? layout.lengths.kernel : p->kernel_size;
    if (fb_boot_image(data, kernel_size, &kernel, &length, NULL, 0) ||
        kernel != data || length != kernel_size) goto corrupt;
    volume->kernel.data = data;
    volume->kernel.length = kernel_size;
    if (bundle) {
        st = split_bundle(volume, &layout, trial, lb);
        if (st != EFI_SUCCESS) return st;
    }
    lb_str(lb, bundle ? "Verified QFB2 crc32=" : "Verified USB Mach-O crc32=");
    lb_hex(lb, crc, 8); lb_str(lb, "\r\n");
    volume->on_read = bundle ? record_bundle_read : record_kernel_read;
    volume->log = lb;
    return EFI_SUCCESS;

corrupt:
    bs->FreePool(data);
    lb_str(lb, bundle ? "Rejected corrupt or invalid QFB2\r\n" :
                        "Rejected corrupt or invalid USB kernel\r\n");
    return EFI_DEVICE_ERROR;
}

static enum usb_request consume_boot_request(EFI_FILE_PROTOCOL *root, struct kernel_volume *volume,
                                             struct trial_inputs *trial, LOGBUF *lb) {
    const CHAR16 *path = trial ? u"\\EFI\\Q8B\\BOOT_XNU.FLAG" : u"\\EFI\\Q8B\\FBBOOT.LZ4";
    void *packed = NULL;
    UINTN size = 0;
    EFI_STATUS st = read_file_limit(volume->bs, root, path, &packed, &size,
                                    FB_KERNEL_LIMIT + sizeof(struct fb_payload));
    if (st == EFI_NOT_FOUND) return USB_ABSENT;
    /* Ordinary one-byte BOOT_XNU.FLAG requests select the installed kernel. */
    if (trial && st == EFI_SUCCESS && (size == 1 || (size == 2 && ((char *)packed)[1] == '\n')) &&
        ((char *)packed)[0] == '1') {
        volume->bs->FreePool(packed);
        return USB_ABSENT;
    }
    log_status(lb, trial ? "Read BOOT_XNU.FLAG" : "Read FBBOOT.LZ4", st);
    /* Even an invalid published request is one-shot. A delete warning or an
     * ambiguous re-open must never lead to a jump into the downloaded kernel. */
    EFI_STATUS removed = delete_named_file(root, path);
    log_status(lb, trial ? "Delete BOOT_XNU.FLAG" : "Delete FBBOOT.LZ4", removed);
    EFI_STATUS check = probe_file(root, path);
    log_status(lb, trial ? "Reopen BOOT_XNU.FLAG (expect EFI_NOT_FOUND)" :
               "Reopen FBBOOT.LZ4 (expect EFI_NOT_FOUND)", check);
    if (st == EFI_SUCCESS && removed == EFI_SUCCESS && check == EFI_NOT_FOUND) {
        st = unpack_kernel(root, volume, packed, size, trial, lb);
        log_status(lb, trial ? "Unpack QFB2" : "Unpack FBBOOT.LZ4", st);
    }
    if (packed) volume->bs->FreePool(packed);
    if (st == EFI_SUCCESS && volume->kernel.data) {
        st = kernel_volume_install(volume);
        log_status(lb, trial ? "Install one-shot kernel volume" : "Install USB kernel volume", st);
    }
    if (st != EFI_SUCCESS || !volume->handle) {
        kernel_volume_close(volume);
        if (trial && trial->seed) volume->bs->FreePool(trial->seed);
        return USB_BLOCKED;
    }
    return USB_CONSUMED;
}

/* The board RTC runs in UTC even when firmware leaves the zone unspecified.
 * Only the adjustment policy bit may be set. Active DST is ambiguous here. */
static UINT32 rtc_utc_seconds(const EFI_TIME *time) {
    if (time->Year < 2025 || time->Year > 2099 || time->Month < 1 || time->Month > 12 ||
        time->Day < 1 || time->Hour > 23 || time->Minute > 59 || time->Second > 59 ||
        time->Nanosecond >= 1000000000 ||
        (time->TimeZone != 0 && time->TimeZone != EFI_UNSPECIFIED_TIMEZONE) ||
        (time->Daylight & ~EFI_TIME_ADJUST_DAYLIGHT)) return 0;

    /* Every fourth year from 1970 through 2099 is leap, including 2000. */
    UINT8 month_days[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (time->Year % 4 == 0) month_days[1]++;
    if (time->Day > month_days[time->Month - 1]) return 0;

    UINT32 leap_days = (time->Year - 1u) / 4 - 1969u / 4;
    UINT32 days = (time->Year - 1970u) * 365 + leap_days + time->Day - 1;
    for (UINTN month = 1; month < time->Month; month++) days += month_days[month - 1];
    return days * 86400u + time->Hour * 3600u + time->Minute * 60u + time->Second;
}

struct physical_counter {
    UINT64 ticks, frequency;
};

static struct physical_counter read_physical_counter(void) {
    struct physical_counter counter;
    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(counter.frequency));
    __asm__ volatile("isb\n\tmrs %0, CNTPCT_EL0" : "=r"(counter.ticks) :: "memory");
    return counter;
}

/* The 990-byte cap keeps a scan of earlier keys bounded without extra storage. */
static int earlier_key(const CHAR16 *args, const CHAR16 *key, UINTN size) {
    for (const CHAR16 *prior = args; prior < key; prior++) {
        if (*prior == ' ' || (prior != args && prior[-1] != ' ')) continue;
        UINTN i = 0;
        while (i < size && prior[i] == key[i]) i++;
        if (i == size && (prior[i] == ' ' || prior[i] == '=')) return 1;
    }
    return 0;
}

enum { RTC_ARG_LENGTH = sizeof(" q8b-rtc=0x0000000000000000") - 1 };

static int append_rtc_arg(CHAR16 *args, UINTN length, UINT64 stamp) {
    char suffix[RTC_ARG_LENGTH + 1];
    if (length > BOOT_ARGS_CAP - sizeof(suffix)) return 0;
    LOGBUF arg = { suffix, sizeof(suffix), 0 };
    lb_str(&arg, " q8b-rtc=");
    lb_hex(&arg, stamp, 16);
    for (UINTN i = 0; i < arg.len; i++) args[length++] = suffix[i];
    args[length] = 0;
    return 1;
}

static UINTN append_board_rtc(CHAR16 *args, UINTN length, EFI_RUNTIME_SERVICES *rt,
                             struct physical_counter (*read_counter)(void), LOGBUF *lb) {
    EFI_TIME time = {0};
    if (!rt || !rt->GetTime || rt->GetTime(&time, NULL) != EFI_SUCCESS) goto unavailable;
    UINT32 utc = rtc_utc_seconds(&time);
    if (!utc) goto unavailable;
    struct physical_counter counter = read_counter();
    if (!counter.frequency || counter.frequency > UINT32_MAX) goto unavailable;
    UINT64 seconds = counter.ticks / counter.frequency;
    if (seconds > UINT32_MAX || !append_rtc_arg(args, length, ((UINT64)utc << 32) | seconds))
        goto unavailable;

    lb_str(lb, "Q8B RTC: utc="); lb_dec(lb, utc);
    lb_str(lb, " counter="); lb_dec(lb, seconds);
    lb_str(lb, " zone="); lb_dec(lb, time.TimeZone); lb_str(lb, "\r\n");
    return length + RTC_ARG_LENGTH;

unavailable:
    lb_str(lb, "Q8B RTC: unavailable\r\n");
    return length;
}

static void append_trial_rtc(CHAR16 *args, UINTN length, EFI_RUNTIME_SERVICES *rt,
                             struct physical_counter (*read_counter)(void), LOGBUF *lb) {
    int timed_trial = 0, ram = 0, duplicate = 0;
    int login = 0, persist = 0, fua = 0, incompatible = 0;
    const CHAR16 *cursor = args;
    const CHAR16 *end = args + length;
    while (cursor < end) {
        while (cursor < end && *cursor == ' ') cursor++;
        const CHAR16 *start = cursor;
        while (cursor < end && *cursor != ' ' && *cursor != '=') cursor++;
        const CHAR16 *key_end = cursor;
        while (cursor < end && *cursor != ' ') cursor++;
        timed_trial |= arg_equals(start, cursor, "exc-name=mobileactivationd") ||
                       arg_equals(start, cursor, "q8b-login-trace=1");
        ram |= arg_equals(start, cursor, "q8b-ram=1");
        login |= arg_equals(start, cursor, "q8b-login-trace=2");
        persist |= arg_equals(start, cursor, "data-persist=2");
        fua |= arg_equals(start, cursor, "data-fua=1");
        incompatible |= arg_equals(start, key_end, "q8b-ram") || arg_equals(start, key_end, "lab") ||
                        arg_equals(start, key_end, "data-reset") || arg_equals(start, key_end, "data-init-empty");
        if (arg_equals(start, key_end, "q8b-rtc") || earlier_key(args, start, key_end - start))
            duplicate = 1;
    }
    if (!(timed_trial && ram) && !(login && persist && fua && !incompatible)) return;

    if (duplicate) lb_str(lb, "Q8B RTC: unavailable\r\n");
    else append_board_rtc(args, length, rt, read_counter, lb);
}

static UINTN load_boot_args(EFI_BOOT_SERVICES *bs, EFI_FILE_PROTOCOL *root,
                            const struct trial_inputs *trial, CHAR16 *args) {
    static const CHAR16 default_args[] =
        u"-v serial=3 vc-text=1 debug=0x14e -enable_kprintf_spam kt_fixed_zones=120 "
        u"-no_slto_panic use_contiguous_hint=0 timebase-hz=24000000 acm_fastsim=1 "
        u"kernel_stack_pages=2 window-auto=0";
    void *buffer = trial->args;
    UINTN length = trial->args_size;
    args[0] = 0;
    if (!buffer) {
        EFI_STATUS status = read_file_limit(bs, root, u"\\EFI\\Q8B\\BOOT_ARGS.TXT", &buffer, &length,
                                            STATIC_ARGS_LIMIT + 2);
        if (status == EFI_NOT_FOUND) return copy_boot_args(args, NULL, 0, default_args);
        if (status != EFI_SUCCESS) return STATIC_ARGS_LIMIT + 1;
    }
    /* Never hand off a shortened file or turn an embedded binary byte
     * into a separator. Permit CRLF even at the static argument limit. */
    const UINT8 *bytes = buffer;
    while (length && (bytes[length - 1] == '\r' || bytes[length - 1] == '\n' ||
           bytes[length - 1] == ' ' || bytes[length - 1] == '\t' || !bytes[length - 1])) length--;
    int valid = length && length <= STATIC_ARGS_LIMIT;
    for (UINTN i = 0; valid && i < length; ++i)
        valid = bytes[i] == '\t' || (bytes[i] >= 0x20 && bytes[i] <= 0x7e);
    UINTN copied = valid ? copy_boot_args(args, bytes, length, default_args) : STATIC_ARGS_LIMIT + 1;
    if (!trial->args) bs->FreePool(buffer);
    return copied;
}

static void finalize_boot_args(CHAR16 *args, UINTN length, const struct trial_inputs *trial,
                               EFI_RUNTIME_SERVICES *rt, struct physical_counter (*read_counter)(void),
                               LOGBUF *lb) {
    lb_str(lb, "ArgsSource: ");
    lb_str(lb, trial->args ? "QFB2\r\n" : length ? "BOOT_ARGS.TXT\r\n" : "default\r\n");
    if (trial->args && length) append_trial_rtc(args, length, rt, read_counter, lb);
    lb_str(lb, "BootArgs: "); lb_wstr(lb, args); lb_str(lb, "\r\n");
}

#include "../../board/package/Q8BBootHealth.h"

// The first byte stays readable by older Fastboot status commands.
static const CHAR16 counter_path[] = u"\\EFI\\Q8B\\BOOT_FAIL.CNT";
struct boot_attempt {
    UINT8 count, tag[2], required;
    UINT32 crc;
    UINT64 id;
};
_Static_assert(sizeof(struct boot_attempt) == 16, "BOOT_FAIL.CNT layout");

static EFI_STATUS read_attempt(EFI_FILE_PROTOCOL *root, struct boot_attempt *attempt) {
    EFI_FILE_PROTOCOL *file = NULL;
    UINTN size = 0;
    EFI_STATUS st = open_file_limit(root, counter_path, sizeof *attempt, &file, &size);
    if (st != EFI_SUCCESS) return st;
    UINTN got = size;
    st = file->Read(file, &got, attempt);
    if (file->Close(file) != EFI_SUCCESS || st != EFI_SUCCESS || got != size ||
        attempt->count < '0' || attempt->count > '9') return EFI_DEVICE_ERROR;
    if (size == 1) return EFI_SUCCESS; // Legacy counters have no matching receipt.
    UINT32 crc = attempt->crc;
    attempt->crc = 0;
    if (size != sizeof *attempt || !attempt->id || attempt->tag[0] != 'B' || attempt->tag[1] != '1' ||
        crc != q8b_health_crc(attempt, sizeof *attempt)) return EFI_DEVICE_ERROR;
    attempt->crc = crc;
    return EFI_SUCCESS;
}

static int store_attempt(EFI_FILE_PROTOCOL *root, struct boot_attempt *attempt) {
    EFI_FILE_PROTOCOL *file = NULL;
    EFI_STATUS st = root->Open(root, &file, (CHAR16 *)counter_path,
                               EFI_FILE_MODE_CREATE | EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
    if (st != EFI_SUCCESS || !file) return 0;
    // Overwrite at offset zero. Never unlink the old counter before a write.
    UINTN size = sizeof *attempt;
    attempt->crc = q8b_health_crc(attempt, size);
    int ok = file->Write(file, &size, attempt) == EFI_SUCCESS && size == sizeof *attempt &&
             file->Flush(file) == EFI_SUCCESS;
    if (file->Close(file) != EFI_SUCCESS || !ok) return 0;
    struct boot_attempt check = {0};
    return read_attempt(root, &check) == EFI_SUCCESS && boot_log_equal(&check, attempt, sizeof check);
}

static UINT8 required_health(const CHAR16 *args) {
    UINT8 mask = Q8BHealthInit;
    if (native_apfs(args)) mask |= Q8BHealthData;
    while (*args) {
        while (*args == ' ') ++args;
        const CHAR16 *key = args;
        while (*args && *args != ' ' && *args != '=') ++args;
        if (arg_equals(key, args, "q8b-boot") || arg_equals(key, args, "q8b-nsid") ||
            arg_equals(key, args, "q8b-rtc")) return 0;
        while (*args && *args != ' ') ++args;
        if (arg_equals(key, args, "data-persist=2")) mask |= Q8BHealthData;
        if (arg_equals(key, args, "log-display=1")) mask |= Q8BHealthDisplay;
        if (arg_equals(key, args, "q8b-usb=1")) mask |= Q8BHealthUsb;
    }
    return mask;
}

/* Legacy UFS images may omit the selector. The universal image requires
 * native System and Data on either disk, with one unambiguous selector. */
static enum boot_disk boot_disk_mode(const CHAR16 *args, UINTN *auto_offset) {
    static const struct { const char *key, *token; } native_options[] = {
        {"native-source-storage", "native-source-storage=1"},
        {"native-ufs-coherent", "native-ufs-coherent=0"},
        {"native-ufs-probe", "native-ufs-probe=0"},
        {"data-persist", "data-persist=2"},
        {"log-reserve", "log-reserve=32"}
    };
    enum boot_disk mode = DISK_UFS;
    int selected = 0, root = 0, apfs = 0, conflict = 0;
    const CHAR16 *cursor = args;
    while (*cursor) {
        while (*cursor == ' ') cursor++;
        const CHAR16 *key = cursor;
        while (*cursor && *cursor != ' ' && *cursor != '=') cursor++;
        const CHAR16 *end = cursor;
        while (*cursor && *cursor != ' ') cursor++;
        if (arg_equals(key, end, "q8b-disk") || arg_equals(key, end, "q8b-nvme")) {
            if (selected) return DISK_INVALID;
            selected = 1;
            if (arg_equals(key, cursor, "q8b-disk=auto")) {
                mode = DISK_AUTO;
                *auto_offset = key - args;
            } else if (arg_equals(key, cursor, "q8b-nvme=1")) mode = DISK_NVME;
            else if (!arg_equals(key, cursor, "q8b-nvme=0")) return DISK_INVALID;
        } else if (arg_equals(key, end, "native-ufs-root")) {
            root = arg_equals(key, cursor, "native-ufs-root=1");
            conflict |= !root || earlier_key(args, key, end - key);
        } else if (arg_equals(key, end, "q8b-apfs")) {
            apfs = arg_equals(key, cursor, "q8b-apfs=1");
            conflict |= !apfs || earlier_key(args, key, end - key);
        } else if (arg_equals(key, end, "q8b-ram") || arg_equals(key, end, "data-init-empty") ||
                   arg_equals(key, end, "data-reset") || arg_equals(key, end, "storage-probe")) {
            conflict = 1;
        } else {
            for (UINTN i = 0; i < sizeof(native_options) / sizeof(native_options[0]); i++) {
                if (!arg_equals(key, end, native_options[i].key)) continue;
                conflict |= !arg_equals(key, cursor, native_options[i].token) || earlier_key(args, key, end - key);
                break;
            }
        }
    }
    if (mode != DISK_UFS && (!root || !apfs || conflict)) return DISK_INVALID;
    return mode;
}

/* Explicit USB recovery precedes the installed boot request. An NVMe
 * namespace always selects the NVMe-only USB service, even with a broken
 * counter or unreadable boot file. An opaque path needs positive proof
 * of the fixed layout before a universal image can select UFS rescue. */
static enum boot_disk recovery_disk(EFI_BOOT_SERVICES *bs, EFI_HANDLE device, EFI_FILE_PROTOCOL *root) {
    struct boot_log_partition esp;
    struct boot_log_media media = {.automatic = 1};
    if (!boot_log_path(bs, device, &esp) || !boot_log_namespace(&esp, &media)) return DISK_INVALID;
    if (media.nvme) return DISK_NVME;

    CHAR16 args[BOOT_ARGS_CAP];
    UINTN offset = 0;
    struct trial_inputs installed = {0};
    UINTN length = load_boot_args(bs, root, &installed, args);
    if (length <= STATIC_ARGS_LIMIT && boot_disk_mode(args, &offset) == DISK_UFS && required_health(args))
        return DISK_UFS;

    void *block = NULL;
    UINT64 first = 0;
    EFI_STATUS status = bs->AllocatePool(EfiLoaderData, 4096, &block);
    if (status == EFI_SUCCESS && block) (void)read_boot_log(bs, device, block, &first, &media);
    if (!EFI_ERROR(status) && block) bs->FreePool(block);
    return media.verified && !media.nvme ? DISK_UFS : DISK_INVALID;
}

/* The resolved token is shorter than the installed one. Preserve every
 * other character, removing exactly one separator for the UFS case. */
static UINTN resolve_boot_disk(CHAR16 *args, UINTN length, UINTN offset, int nvme) {
    static const CHAR16 selected[] = u"q8b-nvme=1";
    UINTN tail = offset + sizeof("q8b-disk=auto") - 1;
    if (nvme) {
        memcpy(args + offset, selected, sizeof(selected) - sizeof(CHAR16));
        offset += sizeof(selected) / sizeof(CHAR16) - 1;
    } else if (offset) {
        --offset;
    } else if (args[tail] == ' ') {
        ++tail;
    }
    memmove(args + offset, args + tail, (length - tail + 1) * sizeof(CHAR16));
    return length - (tail - offset);
}

static void report_nvme(EFI_SYSTEM_TABLE *st, LOGBUF *lb, const struct boot_log_media *media,
                        EFI_STATUS status, UINT64 first, UINTN length, int accepted) {
    UINTN start = lb->len;
    lb_str(lb, "[Q8BStart] NVMe nsid="); lb_dec(lb, media->nsid);
    lb_str(lb, " bps="); lb_dec(lb, media->block_size);
    lb_str(lb, " last="); lb_dec(lb, media->last_lba);
    lb_str(lb, " log4k="); lb_dec(lb, first);
    lb_str(lb, " args="); lb_dec(lb, length);
    lb_str(lb, " stage="); lb_str(lb, media->stage);
    lb_str(lb, " status="); lb_hex(lb, status, 16);
    lb_str(lb, " ack="); lb_dec(lb, accepted); lb_str(lb, "\r\n");
    CHAR16 line[192];
    UINTN i = 0;
    while (start < lb->len && i + 1 < sizeof(line) / sizeof(line[0])) line[i++] = lb->buf[start++];
    line[i] = 0;
    con_puts(st, line);
}

// Acknowledgement precedes the limit check, including the third attempt.
// A saved receipt may survive an early boot failure, so match the exact
// pending attempt and never issue its id again after clearing the counter.
// A temporary kernel uses the same ESP selection, without spending an
// installed attempt or receiving its id.
static const char *begin_auto_boot(EFI_BOOT_SERVICES *bs, EFI_HANDLE esp, EFI_FILE_PROTOCOL *root,
                                   CHAR16 *args, struct physical_counter (*read_counter)(void),
                                   LOGBUF *lb, EFI_SYSTEM_TABLE *system, int record_attempt) {
    struct boot_attempt previous = {0};
    EFI_STATUS st = record_attempt ? read_attempt(root, &previous) : EFI_NOT_FOUND;
    if (st != EFI_SUCCESS && st != EFI_NOT_FOUND) return "FASTBOOT_COUNTER_READ";
    unsigned count = st == EFI_SUCCESS ? previous.count - '0' : 0;
    UINT64 id = 0;
    if (record_attempt) {
        id = previous.id ? previous.id + 1 : read_counter().ticks;
        if (!id) id = 1;
    }
    UINTN length = 0;
    while (length < BOOT_ARGS_CAP && args[length]) ++length;
    if (!length || length > STATIC_ARGS_LIMIT) return "FASTBOOT_COUNTER_ARGS";
    UINTN auto_offset = 0;
    enum boot_disk mode = boot_disk_mode(args, &auto_offset);
    struct boot_log_media media = {.automatic = mode == DISK_AUTO, .nvme = mode == DISK_NVME};
    UINT8 required = required_health(args);
    if (mode == DISK_INVALID || !required) {
        media.stage = "args";
        report_nvme(system, lb, &media, EFI_INVALID_PARAMETER, 0, length, 0);
        return "FASTBOOT_COUNTER_ARGS";
    }
    if (!record_attempt && mode == DISK_UFS) {
        struct boot_log_partition source;
        if (!boot_log_path(bs, esp, &source) || !boot_log_namespace(&source, &media))
            return "FASTBOOT_STORAGE_MEDIA";
        return NULL;
    }
    if (media.automatic) lb_str(lb, "[Q8BStart] storage=auto\r\n");
    media.stage = "buffer";
    int accepted = 0;
    void *block = NULL;
    UINT64 first = 0;
    st = bs->AllocatePool(EfiLoaderData, 4096, &block);
    if (st == EFI_SUCCESS && !block) st = EFI_OUT_OF_RESOURCES;
    if (st == EFI_SUCCESS) {
        st = read_boot_log(bs, esp, block, &first, &media);
        if (st == EFI_SUCCESS && record_attempt) {
            const struct q8b_health_block *record = block;
            if (q8b_health_matches(record, first, previous.id, previous.required)) {
                /* State 3 acknowledges initialization of the legacy store.
                 * Native Data must already be mounted and ready (state 2). */
                const int expected_log = media.nvme ? media.verified : first == q8b_full[Q8B_LOG].first_4k;
                const int apfs_ready = (previous.required & Q8BHealthData) && expected_log &&
                                       record->data_state == 2;
                if (apfs_ready || !native_apfs(args)) {
                    count = 0;
                    accepted = 1;
                    lb_str(lb, "BootHealth: accepted\r\n");
                }
            }
            if (record->attempt == id) id = id == UINT64_MAX ? 1 : id + 1;
        } else if (st != EFI_SUCCESS) {
            log_status(lb, "BootHealth: log unavailable", st);
        }
        bs->FreePool(block);
    } else {
        if (!EFI_ERROR(st) && block) bs->FreePool(block);
        /* A missing receipt buffer is tolerable on legacy UFS, provided
         * the ESP path itself still agrees with the installed selection. */
        if (mode == DISK_UFS) {
            struct boot_log_partition source;
            media.valid_esp = boot_log_path(bs, esp, &source) && boot_log_namespace(&source, &media);
        }
    }
    if (media.nvme || media.nvme_path) {
        /* Report the original BOOT_ARGS.TXT length, before token replacement. */
        if (record_attempt || !media.verified)
            report_nvme(system, lb, &media, st, first, length, accepted);
        if (!media.verified) return "FASTBOOT_NVME_MEDIA";
    }
    if (!media.valid_esp || (media.automatic && !media.verified)) return "FASTBOOT_STORAGE_MEDIA";
    if (record_attempt) {
        lb_str(lb, "BOOT_FAIL.CNT: "); lb_dec(lb, count); lb_str(lb, "\r\n");
    }
    if (count >= 3) return "FASTBOOT_FAILSAFE";

    if (media.automatic) length = resolve_boot_disk(args, length, auto_offset, media.nvme);
    struct boot_attempt next = { '1' + count, {'B','1'}, required, 0, id };
    char suffix[sizeof(" q8b-nsid=0x00000000 q8b-boot=0x0000000000000000")];
    LOGBUF arg = { suffix, sizeof suffix, 0 };
    if (media.nvme) {
        lb_str(&arg, " q8b-nsid=");
        lb_hex(&arg, media.nsid, 8);
    }
    if (record_attempt) {
        lb_str(&arg, " q8b-boot=");
        lb_hex(&arg, id, 16);
    }
    UINTN reserve = media.automatic && media.nvme ? RTC_ARG_LENGTH : 0;
    if (length + arg.len + reserve >= BOOT_ARGS_CAP) return "FASTBOOT_COUNTER_ARGS";
    if (record_attempt) {
        if (!store_attempt(root, &next)) return "FASTBOOT_COUNTER_WRITE";
    }
    // Older commissioning images can fill the entire command line. Keep
    // their boot identity intact when the optional time sample cannot fit.
    if (media.nvme && length + RTC_ARG_LENGTH + arg.len < BOOT_ARGS_CAP)
        length = append_board_rtc(args, length, system->RuntimeServices, read_counter, lb);
    for (UINTN i = 0; i < arg.len; ++i) args[length++] = arg.buf[i];
    args[length] = 0;
    return NULL;
}

EFI_STATUS efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    EFI_BOOT_SERVICES *BS = SystemTable->BootServices;
    EFI_STATUS st;

    BS->SetWatchdogTimer(0, 0, 0, NULL);
    con_puts(SystemTable, u"\r\n[Q8BStart] Checking boot flags...\r\n");

    EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = NULL;
    EFI_FILE_PROTOCOL *root = NULL;
    int flag_deleted = 0;
    int auto_present = 0;
    int auto_boot = 0;
    int boot_xnu = 0;
    const char *fastboot_reason = NULL;
    const char *boot_mode = "NONE";

    st = BS->HandleProtocol(ImageHandle, (EFI_GUID *)&gEfiLoadedImageProtocolGuid, (void **)&li);
    if (!EFI_ERROR(st) && li && li->DeviceHandle) {
        st = BS->HandleProtocol(li->DeviceHandle, (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid, (void **)&sfs);
        if (!EFI_ERROR(st) && sfs && EFI_ERROR(sfs->OpenVolume(sfs, &root))) root = NULL;
    }

    char *raw = NULL;
    const UINTN LOG_CAP = 16 * 1024;
    if (EFI_ERROR(BS->AllocatePool(EfiLoaderData, LOG_CAP, (void **)&raw)) || !raw) {
        if (root) root->Close(root);
        return EFI_NOT_FOUND;
    }
    LOGBUF lb = { raw, LOG_CAP, 0 };
    struct kernel_volume download = { .bs = BS, .esp = sfs };
    struct trial_inputs trial = {0};

    if (root) {
        enum usb_request usb = consume_usb_flag(root, &lb);
        if (usb != USB_ABSENT) {
            if (usb == USB_CONSUMED) {
                lb_str(&lb, "BootMode: USB_FASTBOOT_FLAG\r\n");
                enum boot_disk target = recovery_disk(BS, li->DeviceHandle, root);
                launch_usb_fastboot(SystemTable, ImageHandle, li->DeviceHandle, sfs, &root, &lb, target);
            } else {
                lb_str(&lb, "USB_FASTBOOT.FLAG consumption failed, aborting\r\n");
                write_named_log(root, usb_log_path, &lb);
                con_puts(SystemTable, u"[Q8BStart] Cannot consume USB_FASTBOOT.FLAG, returning to BDS\r\n");
            }
            if (root) root->Close(root);
            BS->FreePool(raw);
            return EFI_SUCCESS;
        }

        auto_present = probe_file(root, u"\\EFI\\Q8B\\AUTO_BOOT.FLAG") == EFI_SUCCESS;
        enum usb_request request = consume_boot_request(root, &download, NULL, &lb);
        if (request == USB_ABSENT && !auto_present)
            request = consume_boot_request(root, &download, &trial, &lb);
        if (request == USB_BLOCKED) {
            lb_str(&lb, "Discarded boot request, using default boot path\r\n");
            if (!auto_present) {
                write_named_log(root, preboot_log, &lb);
                root->Close(root);
                BS->FreePool(raw);
                return EFI_DEVICE_ERROR;
            }
        }
        if (request == USB_CONSUMED) {
            boot_xnu = 1;
            boot_mode = trial.seed ? "ONESHOT_BUNDLE" : "USB_FASTBOOT_BOOT";
        }
    }

    if (root && !download.handle) {
        flag_deleted = delete_named_file(root, u"\\EFI\\Q8B\\BOOT_ONCE.FLAG") == EFI_SUCCESS;
        if (delete_named_file(root, u"\\EFI\\Q8B\\ENTER_FASTBOOT.FLAG") == EFI_SUCCESS) {
            fastboot_reason = "FASTBOOT_FLAG";
        } else if (delete_named_file(root, u"\\EFI\\Q8B\\BOOT_XNU.FLAG") == EFI_SUCCESS) {
            boot_xnu = 1;
            boot_mode = "ONE_SHOT";
        }
        if (!boot_xnu && auto_present) {
            auto_boot = 1;
            if (!fastboot_reason) {
                boot_xnu = 1;
                boot_mode = "STANDALONE_AUTO";
            }
        }
    }

    lb_str(&lb, "=== Q8BStart DarwinBoot Loader Report ===\r\n");
    lb_str(&lb, "BOOT_ONCE.FLAG deleted: "); lb_str(&lb, flag_deleted ? "YES\r\n" : "NO\r\n");
    lb_str(&lb, "BOOT_XNU.FLAG consumed: "); lb_str(&lb, (boot_xnu && !auto_boot && (!download.handle || trial.seed)) ? "YES\r\n" : "NO\r\n");
    lb_str(&lb, "AUTO_BOOT.FLAG present: ");
    lb_str(&lb, auto_present ? "YES\r\n" : "NO\r\n");
    lb_str(&lb, "ENTER_FASTBOOT.FLAG consumed: "); lb_str(&lb, fastboot_reason ? "YES\r\n" : "NO\r\n");

    CHAR16 boot_args[BOOT_ARGS_CAP] = {0};
    /* An FBBOOT handoff can return before ExitBootServices. Preserve the
     * static line for a fresh ESP check without growing the EFI stack. */
    static CHAR16 retry_args[BOOT_ARGS_CAP];
    UINTN args_length = 0;
    if (boot_xnu && root) args_length = load_boot_args(BS, root, &trial, boot_args);
    if (boot_xnu && (args_length > STATIC_ARGS_LIMIT || (trial.seed && native_apfs(boot_args)))) {
        con_puts(SystemTable, u"[Q8BStart] Invalid or truncated boot arguments\r\n");
        fastboot_reason = "FASTBOOT_COUNTER_ARGS";
    }
    if (!fastboot_reason && auto_boot && root) {
        if (check_fastboot_hotkey(SystemTable)) fastboot_reason = "FASTBOOT_KEY";
    }
    if (!fastboot_reason && boot_xnu && root) {
        if (download.handle && auto_present)
            memcpy(retry_args, boot_args, sizeof(boot_args));
        fastboot_reason = begin_auto_boot(BS, li->DeviceHandle, root, boot_args,
                                          read_physical_counter, &lb, SystemTable, auto_boot);
    }
    if (fastboot_reason) {
        if (download.handle) kernel_volume_close(&download);
        if (trial.seed) BS->FreePool(trial.seed);
        if (boot_xnu && !auto_present) {
            lb_str(&lb, "BootMode: "); lb_str(&lb, fastboot_reason); lb_str(&lb, "\r\n");
            write_named_log(root, preboot_log, &lb);
            root->Close(root);
            BS->FreePool(raw);
            return EFI_DEVICE_ERROR;
        }
        enter_fastboot(SystemTable, ImageHandle, li->DeviceHandle, sfs, &root, &lb, fastboot_reason, auto_boot);
        BS->FreePool(raw);
        return EFI_SUCCESS;
    }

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
        EFI_HANDLE volume = download.handle ? download.handle : li->DeviceHandle;
        const CHAR16 *kpath = Q8B_KERNEL_PATH;
        void *rd_buf = trial.seed;
        UINTN rd_sz = trial.seed_size;
        if (!rd_buf && !native_apfs(boot_args))
            (void)read_file_all(BS, root, u"\\EFI\\Q8B\\scratch-data.img", &rd_buf, &rd_sz);
        lb_str(&lb, "Volume: "); lb_hex(&lb, (UINT64)volume, 16); lb_str(&lb, "\r\n");
        lb_str(&lb, "KernelPath: "); lb_wstr(&lb, kpath); lb_str(&lb, "\r\n");
        lb_str(&lb, "Ramdisk: ");
        if (rd_buf && rd_sz > 0) {
            lb_dec(&lb, rd_sz); lb_str(&lb, " bytes\r\n");
        } else {
            lb_str(&lb, "none\r\n");
        }
        finalize_boot_args(boot_args, args_length, &trial, SystemTable->RuntimeServices,
                           read_physical_counter, &lb);
        lb_str(&lb, "Calling Loader->Boot()...\r\n");

        write_named_log(root, preboot_log, &lb);
        root->Close(root);
        root = NULL;

        con_puts(SystemTable, u"[Q8BStart] Calling DarwinBoot Loader->Boot()...\r\n");
        UNIXNU_LOADER_BOOT_REQUEST req;
        memset(&req, 0, sizeof(req));
        req.Volume = volume;
        req.KernelPath = kpath;
        req.BootArgs = boot_args;
        req.DeviceTree = NULL;
        req.DeviceTreeSize = 0;
        req.Ramdisk = rd_buf;
        req.RamdiskSize = rd_sz;
        req.Kexts = NULL;
        req.KextCount = 0;

        EFI_STATUS bst = loader->Boot(loader, &req);
        if (download.handle) {
            kernel_volume_close(&download);
            log_status(&lb, trial.seed ? "QFB2 Loader->Boot FAILED" : "USB Loader->Boot FAILED", bst);
            /* With the standalone entry as the only boot option, returning
             * to BDS can drop into the EFI shell. Retry the installed kernel
             * once after a failed pre-ExitBootServices handoff. */
            if (auto_present && sfs->OpenVolume(sfs, &root) == EFI_SUCCESS && root) {
                memcpy(boot_args, retry_args, sizeof(boot_args));
                fastboot_reason = begin_auto_boot(BS, li->DeviceHandle, root, boot_args,
                                                  read_physical_counter, &lb, SystemTable, 1);
                if (fastboot_reason) {
                    if (rd_buf) BS->FreePool(rd_buf);
                    enter_fastboot(SystemTable, ImageHandle, li->DeviceHandle, sfs, &root, &lb,
                                   fastboot_reason, 1);
                    BS->FreePool(raw);
                    return EFI_SUCCESS;
                }
                lb_str(&lb, "BootMode: STANDALONE_AUTO\r\nRetrying installed kernel\r\n");
                lb_str(&lb, "RetryArgs: "); lb_wstr(&lb, boot_args); lb_str(&lb, "\r\n");
                write_named_log(root, preboot_log, &lb);
                root->Close(root);
                root = NULL;
                req.Volume = li->DeviceHandle;
                bst = loader->Boot(loader, &req);
            }
        }
        if (rd_buf) { BS->FreePool(rd_buf); rd_buf = NULL; }

        /* Only reached on pre-ExitBootServices failure. */
        lb_str(&lb, "Loader->Boot FAILED: status=");
        lb_hex(&lb, bst, 16);
        lb_str(&lb, "\r\n=== END OF XNU PREBOOT ===\r\n");
        if (sfs && !EFI_ERROR(sfs->OpenVolume(sfs, &root)) && root) {
            write_named_log(root, preboot_log, &lb);
            root->Close(root);
            root = NULL;
        }
        con_puts(SystemTable, u"[Q8BStart] Loader->Boot FAILED; returning EFI_SUCCESS...\r\n");
        BS->FreePool(raw);
        BS->Stall(200000);
        return EFI_SUCCESS;
    }

    lb_str(&lb, "=== END OF LOADER TEST ===\r\n");
    write_named_log(root, download.handle ? preboot_log : u"\\EFI\\Q8B\\LOADER.LOG", &lb);
    if (trial.seed) BS->FreePool(trial.seed);
    if (download.handle) kernel_volume_close(&download);
    if (root) root->Close(root);

    BS->FreePool(raw);
    BS->Stall(200000);
    con_puts(SystemTable, u"[Q8BStart] Done; returning EFI_SUCCESS to BDS...\r\n");
    return EFI_SUCCESS;
}
