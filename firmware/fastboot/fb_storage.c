#include "fb_storage.h"

static const UINT8 kEfiPartGuidLe[16] = {
    0xc3, 0x1c, 0xa2, 0xb8, 0x53, 0xff, 0xf4, 0x4a,
    0xad, 0xb3, 0x67, 0x24, 0x15, 0xb8, 0xdb, 0xda
};
static const UINT8 kUserdataPartGuidLe[16] = {
    0x01, 0x0c, 0xa5, 0x91, 0x42, 0x7d, 0x88, 0x48,
    0x9f, 0x1a, 0x2b, 0x3c, 0x4d, 0x5e, 0x6f, 0x70
};

static int mem_eq16(const UINT8 *a, const UINT8 *b) {
    for (int i = 0; i < 16; i++) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

static int mem_is_zero16(const UINT8 *a) {
    for (int i = 0; i < 16; i++) {
        if (a[i] != 0) return 0;
    }
    return 1;
}

static UINT16 rd_u16_le(const UINT8 *p) {
    return (UINT16)p[0] | ((UINT16)p[1] << 8);
}

static UINT32 rd_u32_le(const UINT8 *p) {
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static UINT64 rd_u64_le(const UINT8 *p) {
    return (UINT64)rd_u32_le(p) | ((UINT64)rd_u32_le(p + 4) << 32);
}

static char to_lower_ascii(CHAR16 ch) {
    if (ch >= 'A' && ch <= 'Z') return (char)(ch + ('a' - 'A'));
    if (ch >= 0x20 && ch <= 0x7e) return (char)ch;
    return '_';
}

static int cstr_eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) return 0;
        a++; b++;
    }
    return *a == *b;
}

static void set_err(char *err, size_t cap, const char *msg) {
    if (!err || cap == 0) return;
    size_t i = 0;
    while (msg && msg[i] && i + 1 < cap) {
        err[i] = msg[i];
        i++;
    }
    err[i] = '\0';
}

static void sbuf_ch(char *buf, size_t cap, size_t *len, char c) {
    if (*len + 1 < cap) {
        buf[(*len)++] = c;
        buf[*len] = '\0';
    }
}

static void sbuf_str(char *buf, size_t cap, size_t *len, const char *s) {
    while (s && *s) sbuf_ch(buf, cap, len, *s++);
}

static void sbuf_dec(char *buf, size_t cap, size_t *len, UINT64 v) {
    char tmp[24];
    int i = 0;
    if (v == 0) { sbuf_ch(buf, cap, len, '0'); return; }
    while (v > 0) { tmp[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i > 0) sbuf_ch(buf, cap, len, tmp[--i]);
}

static EFI_STATUS ensure_dir(EFI_FILE_PROTOCOL *root, const CHAR16 *path) {
    EFI_FILE_PROTOCOL *d = NULL;
    EFI_STATUS st = root->Open(root, &d, (CHAR16 *)path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
    if (EFI_ERROR(st)) {
        st = root->Open(root, &d, (CHAR16 *)path,
                        EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0x10ULL);
    }
    if (!EFI_ERROR(st) && d) d->Close(d);
    return st;
}

static EFI_STATUS delete_esp_file(EFI_FILE_PROTOCOL *root, const CHAR16 *path) {
    if (!root) return EFI_NOT_FOUND;
    EFI_FILE_PROTOCOL *f = NULL;
    EFI_STATUS st = root->Open(root, &f, (CHAR16 *)path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
    if (!EFI_ERROR(st) && f) {
        return f->Delete(f);
    }
    return EFI_SUCCESS;
}

static int file_exists(EFI_FILE_PROTOCOL *root, const CHAR16 *path) {
    if (!root) return 0;
    EFI_FILE_PROTOCOL *f = NULL;
    if (!EFI_ERROR(root->Open(root, &f, (CHAR16 *)path, EFI_FILE_MODE_READ, 0)) && f) {
        f->Close(f);
        return 1;
    }
    return 0;
}

static EFI_STATUS read_esp_file(EFI_BOOT_SERVICES *bs, EFI_FILE_PROTOCOL *root,
                                const CHAR16 *path, void **out_buf, UINTN *out_sz) {
    if (!root) return EFI_NOT_FOUND;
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
    st = bs->AllocatePool(EfiLoaderData, (UINTN)(fsz ? fsz : 1), &buf);
    if (EFI_ERROR(st) || !buf) { f->Close(f); return st; }

    UINTN rsz = (UINTN)fsz;
    if (rsz > 0) st = f->Read(f, &rsz, buf);
    f->Close(f);
    if (EFI_ERROR(st) || rsz != (UINTN)fsz) {
        bs->FreePool(buf);
        return EFI_ERROR(st) ? st : EFI_BUFFER_TOO_SMALL;
    }
    *out_buf = buf;
    *out_sz = rsz;
    return EFI_SUCCESS;
}

static EFI_STATUS write_esp_file(EFI_FILE_PROTOCOL *root, const CHAR16 *path,
                                 const UINT8 *data, UINTN size) {
    if (!root) return EFI_NOT_FOUND;
    (void)ensure_dir(root, u"\\EFI");
    (void)ensure_dir(root, u"\\EFI\\Q8B");
    (void)ensure_dir(root, u"\\EFI\\UniXNU");
    (void)ensure_dir(root, u"\\EFI\\UniXNU\\Drivers");
    (void)ensure_dir(root, u"\\EFI\\BOOT");
    (void)delete_esp_file(root, path);

    EFI_FILE_PROTOCOL *f = NULL;
    EFI_STATUS st = root->Open(root, &f, (CHAR16 *)path,
                               EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
    if (EFI_ERROR(st) || !f) return EFI_ERROR(st) ? st : EFI_DEVICE_ERROR;

    UINTN off = 0;
    const UINTN CHUNK = 4U * 1024U * 1024U;
    while (off < size) {
        UINTN step = ((size - off) < CHUNK) ? (size - off) : CHUNK;
        UINTN wrote = step;
        st = f->Write(f, &wrote, (void *)(data + off));
        if (EFI_ERROR(st) || wrote != step) {
            f->Close(f);
            return EFI_ERROR(st) ? st : EFI_DEVICE_ERROR;
        }
        off += wrote;
    }
    (void)f->Flush(f);
    f->Close(f);
    return EFI_SUCCESS;
}

static int find_gpt_part_guid(EFI_BOOT_SERVICES *bs, EFI_HANDLE h, UINT8 out_guid[16]) {
    EFI_DEVICE_PATH_PROTOCOL *dp = NULL;
    if (EFI_ERROR(bs->HandleProtocol(h, (EFI_GUID *)&gEfiDevicePathProtocolGuid, (void **)&dp)) || !dp) {
        return 0;
    }
    for (UINTN guard = 0; guard < 32; guard++) {
        UINT16 len = dp_node_len(dp);
        if (len < sizeof(EFI_DEVICE_PATH_PROTOCOL)) return 0;
        if (dp->Type == END_DEVICE_PATH_TYPE) return 0;
        if (dp->Type == MEDIA_DEVICE_PATH && dp->SubType == MEDIA_HARDDRIVE_DP &&
            len == sizeof(HARDDRIVE_DEVICE_PATH)) {
            const HARDDRIVE_DEVICE_PATH *hd = (const HARDDRIVE_DEVICE_PATH *)dp;
            if (hd->SignatureType == SIGNATURE_TYPE_GUID) {
                for (int i = 0; i < 16; i++) out_guid[i] = hd->Signature[i];
                return 1;
            }
        }
        dp = (EFI_DEVICE_PATH_PROTOCOL *)dp_next_node(dp);
    }
    return 0;
}

static int read_bootfail_count(fb_storage_t *stor) {
    void *buf = NULL;
    UINTN sz = 0;
    if (EFI_ERROR(read_esp_file(stor->bs, stor->root, u"\\EFI\\Q8B\\BOOT_FAIL.CNT", &buf, &sz)) || !buf) {
        return 0;
    }
    int v = 0;
    if (sz > 0) {
        char c = ((const char *)buf)[0];
        if (c >= '0' && c <= '9') v = c - '0';
    }
    stor->bs->FreePool(buf);
    return v;
}

static void add_gpt_part(fb_storage_t *stor, const char *name, EFI_HANDLE handle,
                         EFI_BLOCK_IO_PROTOCOL *bio, UINT64 size_bytes, int is_esp) {
    if (!name || !name[0] || !bio || stor->part_count >= FB_MAX_GPT_PARTS) return;
    for (UINTN i = 0; i < stor->part_count; i++) {
        if (cstr_eq_ci(stor->parts[i].name, name)) return;
    }
    fb_gpt_part_t *dst = &stor->parts[stor->part_count++];
    size_t j = 0;
    while (name[j] && j + 1 < sizeof(dst->name)) {
        dst->name[j] = name[j];
        j++;
    }
    dst->name[j] = '\0';
    dst->handle = handle;
    dst->bio = bio;
    dst->size_bytes = size_bytes;
    dst->is_esp = is_esp;
}

static void scan_gpt_on_disk(fb_storage_t *stor, EFI_BLOCK_IO_PROTOCOL *disk,
                             EFI_HANDLE *all_handles, UINTN nh) {
    EFI_BLOCK_IO_MEDIA *m = disk->Media;
    UINT32 bs = m->BlockSize;
    if (bs != 512 && bs != 4096) return;
    if (m->LastBlock < 34) return;

    UINT8 *hdr = NULL;
    if (EFI_ERROR(stor->bs->AllocatePool(EfiLoaderData, bs, (void **)&hdr)) || !hdr) return;
    EFI_STATUS st = disk->ReadBlocks(disk, m->MediaId, 1, bs, hdr);
    if (EFI_ERROR(st) ||
        hdr[0] != 'E' || hdr[1] != 'F' || hdr[2] != 'I' || hdr[3] != ' ' ||
        hdr[4] != 'P' || hdr[5] != 'A' || hdr[6] != 'R' || hdr[7] != 'T') {
        stor->bs->FreePool(hdr);
        return;
    }
    UINT32 hdr_sz = rd_u32_le(hdr + 12);
    UINT64 ent_lba = rd_u64_le(hdr + 72);
    UINT32 num_ent = rd_u32_le(hdr + 80);
    UINT32 ent_sz = rd_u32_le(hdr + 84);
    stor->bs->FreePool(hdr);

    if (hdr_sz < 92 || ent_sz < 128 || ent_sz > 512 || num_ent == 0) return;
    if (num_ent > 128) num_ent = 128;
    UINT64 raw_bytes = (UINT64)num_ent * (UINT64)ent_sz;
    UINTN read_bytes = (UINTN)(((raw_bytes + bs - 1ULL) / bs) * bs);
    if (ent_lba == 0 || ent_lba + (read_bytes / bs) > m->LastBlock) return;

    UINT8 *entries = NULL;
    if (EFI_ERROR(stor->bs->AllocatePool(EfiLoaderData, read_bytes, (void **)&entries)) || !entries) return;
    st = disk->ReadBlocks(disk, m->MediaId, ent_lba, read_bytes, entries);
    if (EFI_ERROR(st)) {
        stor->bs->FreePool(entries);
        return;
    }

    for (UINT32 idx = 0; idx < num_ent && stor->part_count < FB_MAX_GPT_PARTS; idx++) {
        const UINT8 *ent = entries + (UINTN)idx * ent_sz;
        if (mem_is_zero16(ent)) continue;
        const UINT8 *uniq_guid = ent + 16;
        UINT64 first_lba = rd_u64_le(ent + 32);
        UINT64 last_lba = rd_u64_le(ent + 40);
        if (last_lba < first_lba) continue;

        char pname[36];
        size_t plen = 0;
        for (int c = 0; c < 35; c++) {
            CHAR16 wc = rd_u16_le(ent + 56 + (UINTN)c * 2);
            if (wc == 0) break;
            pname[plen++] = to_lower_ascii(wc);
        }
        pname[plen] = '\0';
        if (plen == 0) continue;

        for (UINTN h = 0; h < nh; h++) {
            UINT8 hguid[16];
            if (!find_gpt_part_guid(stor->bs, all_handles[h], hguid)) continue;
            if (!mem_eq16(hguid, uniq_guid)) continue;

            EFI_BLOCK_IO_PROTOCOL *pbio = NULL;
            if (EFI_ERROR(stor->bs->HandleProtocol(all_handles[h], (EFI_GUID *)&gEfiBlockIoProtocolGuid,
                                                   (void **)&pbio)) || !pbio || !pbio->Media) {
                continue;
            }
            UINT64 psize = (pbio->Media->LastBlock + 1ULL) * (UINT64)pbio->Media->BlockSize;
            int is_esp = (stor->esp_handle && all_handles[h] == stor->esp_handle) ||
                         mem_eq16(uniq_guid, kEfiPartGuidLe) ||
                         cstr_eq_ci(pname, "efi");
            add_gpt_part(stor, pname, all_handles[h], pbio, psize, is_esp);
            if (is_esp && !stor->part_efi) stor->part_efi = pbio;
            if (mem_eq16(uniq_guid, kUserdataPartGuidLe) || cstr_eq_ci(pname, "userdata")) {
                stor->part_userdata = pbio;
            }
            break;
        }
    }
    stor->bs->FreePool(entries);
}

static fb_gpt_part_t *find_gpt_part(fb_storage_t *stor, const char *name) {
    for (UINTN i = 0; i < stor->part_count; i++) {
        if (cstr_eq_ci(stor->parts[i].name, name)) return &stor->parts[i];
    }
    return NULL;
}

EFI_STATUS fb_storage_init(fb_storage_t *stor, EFI_HANDLE image_handle, EFI_SYSTEM_TABLE *st) {
    UINT8 *p = (UINT8 *)stor;
    for (UINTN i = 0; i < sizeof(*stor); i++) p[i] = 0;
    stor->st = st;
    stor->bs = st->BootServices;
    stor->image_handle = image_handle;

    EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
    EFI_STATUS status = stor->bs->HandleProtocol(image_handle,
                                                 (EFI_GUID *)&gEfiLoadedImageProtocolGuid,
                                                 (void **)&li);
    if (!EFI_ERROR(status) && li && li->DeviceHandle) {
        stor->esp_handle = li->DeviceHandle;
    }

    EFI_HANDLE part_efi_handle = NULL;
    EFI_HANDLE *handles = NULL;
    UINTN nh = 0;
    if (!EFI_ERROR(stor->bs->LocateHandleBuffer(ByProtocol, (EFI_GUID *)&gEfiBlockIoProtocolGuid,
                                                NULL, &nh, &handles)) && handles) {
        for (UINTN i = 0; i < nh; i++) {
            EFI_BLOCK_IO_PROTOCOL *bio = NULL;
            if (EFI_ERROR(stor->bs->HandleProtocol(handles[i], (EFI_GUID *)&gEfiBlockIoProtocolGuid,
                                                   (void **)&bio)) || !bio || !bio->Media) {
                continue;
            }
            EFI_BLOCK_IO_MEDIA *m = bio->Media;
            if (!m->LogicalPartition && m->BlockSize == 4096 && m->LastBlock >= 30000000ULL) {
                stor->lun0_disk = bio;
            }
            UINT8 guid[16];
            if (find_gpt_part_guid(stor->bs, handles[i], guid)) {
                if (mem_eq16(guid, kEfiPartGuidLe)) {
                    stor->part_efi = bio;
                    part_efi_handle = handles[i];
                } else if (mem_eq16(guid, kUserdataPartGuidLe)) {
                    stor->part_userdata = bio;
                }
            }
            if (!stor->part_efi && stor->esp_handle && handles[i] == stor->esp_handle) {
                stor->part_efi = bio;
                part_efi_handle = handles[i];
            }
        }

        /* Prefer Q8B 4K LUN 0 if present; otherwise scan all whole-disk GPTs (supports QEMU 512B virtio-blk). */
        if (stor->lun0_disk) {
            scan_gpt_on_disk(stor, stor->lun0_disk, handles, nh);
        }
        for (UINTN i = 0; i < nh; i++) {
            EFI_BLOCK_IO_PROTOCOL *bio = NULL;
            if (EFI_ERROR(stor->bs->HandleProtocol(handles[i], (EFI_GUID *)&gEfiBlockIoProtocolGuid,
                                                   (void **)&bio)) || !bio || !bio->Media) {
                continue;
            }
            if (bio == stor->lun0_disk) continue;
            if (!bio->Media->LogicalPartition && bio->Media->MediaPresent) {
                scan_gpt_on_disk(stor, bio, handles, nh);
            }
        }
        stor->bs->FreePool(handles);
    }

    /* When chain-loaded from memory (LoadImage with DevicePath=NULL), recover ESP via GPT GUID. */
    if (!stor->esp_handle && part_efi_handle) {
        stor->esp_handle = part_efi_handle;
    }
    if (stor->esp_handle) {
        status = stor->bs->HandleProtocol(stor->esp_handle,
                                          (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid,
                                          (void **)&stor->sfs);
        if (!EFI_ERROR(status) && stor->sfs) {
            (void)stor->sfs->OpenVolume(stor->sfs, &stor->root);
        }
    }
    if (!stor->root) {
        handles = NULL; nh = 0;
        if (!EFI_ERROR(stor->bs->LocateHandleBuffer(ByProtocol,
                                                    (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid,
                                                    NULL, &nh, &handles)) && handles) {
            for (UINTN i = 0; i < nh; i++) {
                EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *cand_sfs = NULL;
                EFI_FILE_PROTOCOL *cand_root = NULL;
                if (EFI_ERROR(stor->bs->HandleProtocol(handles[i],
                                                       (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid,
                                                       (void **)&cand_sfs)) || !cand_sfs) {
                    continue;
                }
                if (EFI_ERROR(cand_sfs->OpenVolume(cand_sfs, &cand_root)) || !cand_root) continue;
                if (file_exists(cand_root, u"\\EFI\\Q8B\\Q8BFastboot.efi") ||
                    file_exists(cand_root, u"\\EFI\\Q8B\\Q8BStart.efi")) {
                    stor->esp_handle = handles[i];
                    stor->sfs = cand_sfs;
                    stor->root = cand_root;
                    if (!stor->part_efi) {
                        (void)stor->bs->HandleProtocol(handles[i],
                                                       (EFI_GUID *)&gEfiBlockIoProtocolGuid,
                                                       (void **)&stor->part_efi);
                    }
                    break;
                }
                cand_root->Close(cand_root);
            }
            stor->bs->FreePool(handles);
        }
    }
    if (stor->root) {
        stor->has_auto_boot = file_exists(stor->root, u"\\EFI\\Q8B\\AUTO_BOOT.FLAG");
    }
    return stor->root ? EFI_SUCCESS : EFI_NOT_FOUND;
}

void fb_storage_close(fb_storage_t *stor) {
    if (stor->root) {
        stor->root->Close(stor->root);
        stor->root = NULL;
    }
}

EFI_STATUS fb_storage_write_flag(fb_storage_t *stor, const CHAR16 *path, const char *content) {
    UINTN n = 0;
    while (content && content[n]) n++;
    if (!stor->root && stor->sfs) {
        (void)stor->sfs->OpenVolume(stor->sfs, &stor->root);
    }
    return write_esp_file(stor->root, path, (const UINT8 *)content, n);
}

int fb_storage_target_info(void *user, const char *target, const char **out_type, uint64_t *out_size) {
    fb_storage_t *stor = (fb_storage_t *)user;
    fb_gpt_part_t *gp = find_gpt_part(stor, target);
    if (gp) {
        if (out_type) *out_type = gp->is_esp ? "vfat" : "raw";
        if (out_size) *out_size = gp->size_bytes;
        return 1;
    }
    if (cstr_eq_ci(target, "efi") && stor->part_efi && stor->part_efi->Media) {
        if (out_type) *out_type = "vfat";
        if (out_size) *out_size = (stor->part_efi->Media->LastBlock + 1ULL) * (UINT64)stor->part_efi->Media->BlockSize;
        return 1;
    }
    if (cstr_eq_ci(target, "userdata") && stor->part_userdata && stor->part_userdata->Media) {
        if (out_type) *out_type = "raw";
        if (out_size) *out_size = (stor->part_userdata->Media->LastBlock + 1ULL) * (UINT64)stor->part_userdata->Media->BlockSize;
        return 1;
    }
    return 0;
}

void fb_storage_list_partitions(void *user, fb_part_emit_fn emit, void *emit_ctx) {
    fb_storage_t *stor = (fb_storage_t *)user;
    for (UINTN i = 0; i < stor->part_count; i++) {
        emit(emit_ctx, stor->parts[i].name, stor->parts[i].is_esp ? "vfat" : "raw",
             stor->parts[i].size_bytes);
    }
    if (!find_gpt_part(stor, "efi") && stor->part_efi && stor->part_efi->Media) {
        UINT64 sz = (stor->part_efi->Media->LastBlock + 1ULL) * (UINT64)stor->part_efi->Media->BlockSize;
        emit(emit_ctx, "efi", "vfat", sz);
    }
    if (!find_gpt_part(stor, "userdata") && stor->part_userdata && stor->part_userdata->Media) {
        UINT64 sz = (stor->part_userdata->Media->LastBlock + 1ULL) * (UINT64)stor->part_userdata->Media->BlockSize;
        emit(emit_ctx, "userdata", "raw", sz);
    }
}

static EFI_STATUS write_blockio_chunked(EFI_BLOCK_IO_PROTOCOL *bio, const UINT8 *data, UINTN size) {
    EFI_BLOCK_IO_MEDIA *m = bio->Media;
    UINT32 bs = m->BlockSize;
    const UINTN CHUNK = 1024U * 1024U;
    UINTN off = 0;
    while (off < size) {
        UINTN step = ((size - off) < CHUNK) ? (size - off) : CHUNK;
        UINT64 lba = (UINT64)(off / bs);
        EFI_STATUS st = bio->WriteBlocks(bio, m->MediaId, lba, step, (void *)(data + off));
        if (EFI_ERROR(st)) return st;
        off += step;
    }
    if (bio->FlushBlocks) (void)bio->FlushBlocks(bio);
    return EFI_SUCCESS;
}

int fb_storage_flash_target(void *user, const char *target, const uint8_t *data, size_t size,
                            char *err, size_t err_cap) {
    fb_storage_t *stor = (fb_storage_t *)user;

    const char *relative = fb_esp_path(target);
    if (relative) {
        if (!stor->root && stor->sfs) (void)stor->sfs->OpenVolume(stor->sfs, &stor->root);
        CHAR16 path[96] = { '\\' };
        size_t n = 1;
        while (*relative && n + 1 < sizeof(path) / sizeof(path[0])) {
            path[n++] = *relative == '/' ? '\\' : (CHAR16)*relative;
            relative++;
        }
        if (*relative) {
            set_err(err, err_cap, "ESP path too long");
            return -1;
        }
        EFI_STATUS st = write_esp_file(stor->root, path, data, size);
        if (EFI_ERROR(st)) {
            set_err(err, err_cap, "ESP file write failed");
            return -1;
        }
        if (cstr_eq_ci(target, "start") && file_exists(stor->root, u"\\EFI\\Q8B\\AUTO_BOOT.FLAG")) {
            st = write_esp_file(stor->root, u"\\EFI\\BOOT\\BOOTAA64.EFI", data, size);
            if (EFI_ERROR(st)) {
                set_err(err, err_cap, "BOOTAA64.EFI sync write failed");
                return -1;
            }
        }
        return 0;
    }

    fb_gpt_part_t *gp = find_gpt_part(stor, target);
    EFI_BLOCK_IO_PROTOCOL *bio = gp ? gp->bio : NULL;
    int is_esp = gp ? gp->is_esp : 0;
    if (!bio && cstr_eq_ci(target, "efi")) { bio = stor->part_efi; is_esp = 1; }
    if (!bio && cstr_eq_ci(target, "userdata")) { bio = stor->part_userdata; }
    if (!bio || !bio->Media) {
        set_err(err, err_cap, "unknown partition");
        return -1;
    }

    UINT32 bs = bio->Media->BlockSize;
    UINT64 cap = (bio->Media->LastBlock + 1ULL) * (UINT64)bs;
    if (size == 0 || bs == 0 || (size % bs) != 0 || size > cap) {
        set_err(err, err_cap, "image size invalid or unaligned");
        return -1;
    }
    if (is_esp) fb_storage_close(stor);
    EFI_STATUS st = write_blockio_chunked(bio, data, size);
    if (is_esp && stor->sfs) (void)stor->sfs->OpenVolume(stor->sfs, &stor->root);
    if (EFI_ERROR(st)) {
        set_err(err, err_cap, "partition WriteBlocks failed");
        return -1;
    }
    return 0;
}

int fb_storage_erase_target(void *user, const char *target, char *err, size_t err_cap) {
    fb_storage_t *stor = (fb_storage_t *)user;
    if (cstr_eq_ci(target, "bootfail")) {
        (void)delete_esp_file(stor->root, u"\\EFI\\Q8B\\BOOT_FAIL.CNT");
        return 0;
    }
    if (cstr_eq_ci(target, "earlylog")) {
        if (!stor->lun0_disk || !stor->lun0_disk->Media) {
            set_err(err, err_cap, "lun0 BlockIO not found");
            return -1;
        }
        UINT8 *zero = NULL;
        if (EFI_ERROR(stor->bs->AllocatePool(EfiLoaderData, 4096, (void **)&zero)) || !zero) {
            set_err(err, err_cap, "out of memory");
            return -1;
        }
        for (UINTN i = 0; i < 4096; i++) zero[i] = 0;
        EFI_STATUS st = EFI_SUCCESS;
        for (UINT64 lba = 16; lba <= 255; lba++) {
            st = stor->lun0_disk->WriteBlocks(stor->lun0_disk, stor->lun0_disk->Media->MediaId,
                                              lba, 4096, zero);
            if (EFI_ERROR(st)) break;
        }
        if (stor->lun0_disk->FlushBlocks) (void)stor->lun0_disk->FlushBlocks(stor->lun0_disk);
        stor->bs->FreePool(zero);
        if (EFI_ERROR(st)) {
            set_err(err, err_cap, "earlylog erase failed");
            return -1;
        }
        return 0;
    }

    fb_gpt_part_t *gp = find_gpt_part(stor, target);
    if (!gp || !gp->bio || !gp->bio->Media) {
        set_err(err, err_cap, "unknown partition");
        return -1;
    }
    UINT32 bs = gp->bio->Media->BlockSize;
    UINT8 *zero = NULL;
    if (EFI_ERROR(stor->bs->AllocatePool(EfiLoaderData, bs, (void **)&zero)) || !zero) {
        set_err(err, err_cap, "out of memory");
        return -1;
    }
    for (UINT32 i = 0; i < bs; i++) zero[i] = 0;
    if (gp->is_esp) fb_storage_close(stor);
    EFI_STATUS st = gp->bio->WriteBlocks(gp->bio, gp->bio->Media->MediaId, 0, bs, zero);
    if (gp->bio->FlushBlocks) (void)gp->bio->FlushBlocks(gp->bio);
    if (gp->is_esp && stor->sfs) (void)stor->sfs->OpenVolume(stor->sfs, &stor->root);
    stor->bs->FreePool(zero);
    if (EFI_ERROR(st)) {
        set_err(err, err_cap, "partition erase failed");
        return -1;
    }
    return 0;
}

int fb_storage_oem_cmd(void *user, const char *args, fb_info_fn info, void *info_ctx,
                       char *err, size_t err_cap) {
    fb_storage_t *stor = (fb_storage_t *)user;
    if (cstr_eq_ci(args, "status")) {
        char line[128];
        size_t len = 0;
        line[0] = '\0';
        sbuf_str(line, sizeof(line), &len, "esp=");
        sbuf_str(line, sizeof(line), &len, stor->root ? "ok" : "missing");
        sbuf_str(line, sizeof(line), &len, " lun0=");
        sbuf_str(line, sizeof(line), &len, stor->lun0_disk ? "ok" : "missing");
        sbuf_str(line, sizeof(line), &len, " auto_boot=");
        sbuf_str(line, sizeof(line), &len, stor->has_auto_boot ? "yes" : "no");
        sbuf_str(line, sizeof(line), &len, " gpt_parts=");
        sbuf_dec(line, sizeof(line), &len, (UINT64)stor->part_count);
        info(info_ctx, line);

        UINT64 efi_sz = 0, ud_sz = 0;
        (void)fb_storage_target_info(stor, "efi", NULL, &efi_sz);
        (void)fb_storage_target_info(stor, "userdata", NULL, &ud_sz);
        len = 0; line[0] = '\0';
        sbuf_str(line, sizeof(line), &len, "efi_bytes=");
        sbuf_dec(line, sizeof(line), &len, efi_sz);
        sbuf_str(line, sizeof(line), &len, " userdata_bytes=");
        sbuf_dec(line, sizeof(line), &len, ud_sz);
        sbuf_str(line, sizeof(line), &len, " boot_fail_cnt=");
        sbuf_dec(line, sizeof(line), &len, (UINT64)read_bootfail_count(stor));
        info(info_ctx, line);
        return 0;
    }
    if (cstr_eq_ci(args, "clear-bootfail")) {
        (void)delete_esp_file(stor->root, u"\\EFI\\Q8B\\BOOT_FAIL.CNT");
        info(info_ctx, "BOOT_FAIL.CNT cleared");
        return 0;
    }
    if (cstr_eq_ci(args, "read-earlylog")) {
        if (!stor->lun0_disk || !stor->lun0_disk->Media) {
            set_err(err, err_cap, "lun0 BlockIO not found");
            return -1;
        }
        UINT8 *hdr = NULL;
        if (EFI_ERROR(stor->bs->AllocatePool(EfiLoaderData, 4096, (void **)&hdr)) || !hdr) {
            set_err(err, err_cap, "out of memory");
            return -1;
        }
        EFI_STATUS st = stor->lun0_disk->ReadBlocks(stor->lun0_disk, stor->lun0_disk->Media->MediaId,
                                                    16, 4096, hdr);
        if (EFI_ERROR(st)) {
            stor->bs->FreePool(hdr);
            set_err(err, err_cap, "read LBA 16 failed");
            return -1;
        }
        const char *magic = "Q8BLOG01";
        int ok = 1;
        for (int i = 0; i < 8; i++) {
            if ((char)hdr[i] != magic[i]) { ok = 0; break; }
        }
        if (!ok) {
            stor->bs->FreePool(hdr);
            info(info_ctx, "no Q8BLOG01 header at LBA 16");
            return 0;
        }
        char line[128];
        size_t pos = 0;
        for (size_t i = 0; i < 4096 && hdr[i] != 0; i++) {
            char c = (char)hdr[i];
            if (c == '\r') continue;
            if (c == '\n' || pos >= sizeof(line) - 2) {
                line[pos] = '\0';
                if (pos > 0) info(info_ctx, line);
                pos = 0;
                if (c != '\n') line[pos++] = c;
            } else {
                line[pos++] = (c >= 0x20 && c <= 0x7e) ? c : '.';
            }
        }
        if (pos > 0) { line[pos] = '\0'; info(info_ctx, line); }
        stor->bs->FreePool(hdr);
        return 0;
    }
    set_err(err, err_cap, "unknown oem command");
    return -1;
}

EFI_STATUS fb_storage_boot_darwin(fb_storage_t *stor, const uint8_t *kernel_buf, size_t kernel_sz,
                                  int is_ram_boot) {
    if (!stor->root && stor->sfs) (void)stor->sfs->OpenVolume(stor->sfs, &stor->root);
    if (!stor->root) return EFI_NOT_FOUND;

    const CHAR16 *kpath = u"\\EFI\\Q8B\\kernel.macho";
    if (is_ram_boot && kernel_buf && kernel_sz > 0) {
        EFI_STATUS wst = write_esp_file(stor->root, u"\\EFI\\Q8B\\kernel.boot.macho",
                                        kernel_buf, kernel_sz);
        if (EFI_ERROR(wst)) return wst;
        kpath = u"\\EFI\\Q8B\\kernel.boot.macho";
    }

    (void)delete_esp_file(stor->root, u"\\EFI\\Q8B\\ENTER_FASTBOOT.FLAG");
    (void)delete_esp_file(stor->root, u"\\EFI\\Q8B\\BOOT_FAIL.CNT");

    void *drv_buf = NULL;
    UINTN drv_sz = 0;
    EFI_STATUS st = read_esp_file(stor->bs, stor->root,
                                  u"\\EFI\\UniXNU\\Drivers\\DarwinBoot.efi", &drv_buf, &drv_sz);
    if (EFI_ERROR(st)) return st;

    EFI_HANDLE drv_handle = NULL;
    st = stor->bs->LoadImage(FALSE, stor->image_handle, NULL, drv_buf, drv_sz, &drv_handle);
    stor->bs->FreePool(drv_buf);
    if (EFI_ERROR(st) || !drv_handle) return EFI_ERROR(st) ? st : EFI_DEVICE_ERROR;

    UINTN exit_sz = 0;
    CHAR16 *exit_data = NULL;
    st = stor->bs->StartImage(drv_handle, &exit_sz, &exit_data);
    if (EFI_ERROR(st)) return st;

    UNIXNU_LOADER_PROTOCOL *loader = NULL;
    st = stor->bs->LocateProtocol((EFI_GUID *)&gUniXNULoaderProtocolGuid, NULL, (void **)&loader);
    if (EFI_ERROR(st) || !loader || !loader->Boot) return EFI_NOT_FOUND;

    CHAR16 boot_args[1000];
    static const CHAR16 default_args[] =
        u"-v serial=3 vc-text=1 debug=0x14e -enable_kprintf_spam kt_fixed_zones=120 "
        u"-no_slto_panic use_contiguous_hint=0 timebase-hz=24000000 acm_fastsim=1 "
        u"kernel_stack_pages=2 window-auto=0 native-ufs-coherent=0";
    void *args_buf = NULL;
    UINTN args_sz = 0;
    int got_args = 0;
    if (!EFI_ERROR(read_esp_file(stor->bs, stor->root, u"\\EFI\\Q8B\\BOOT_ARGS.TXT",
                                 &args_buf, &args_sz)) && args_buf && args_sz > 0) {
        UINTN n = args_sz > 990 ? 990 : args_sz;
        const char *src = (const char *)args_buf;
        while (n > 0 && (src[n - 1] == '\r' || src[n - 1] == '\n' || src[n - 1] == ' ' || src[n - 1] == '\t' || src[n - 1] == '\0')) n--;
        if (n > 0) {
            for (UINTN i = 0; i < n; i++) {
                unsigned char c = (unsigned char)src[i];
                boot_args[i] = (c >= 0x20 && c <= 0x7e) ? (CHAR16)c : (CHAR16)' ';
            }
            boot_args[n] = 0;
            got_args = 1;
        }
        stor->bs->FreePool(args_buf);
    }
    if (!got_args) {
        UINTN i = 0;
        while (default_args[i] && i < 999) { boot_args[i] = default_args[i]; i++; }
        boot_args[i] = 0;
    }

    void *rd_buf = NULL;
    UINTN rd_sz = 0;
    if (EFI_ERROR(read_esp_file(stor->bs, stor->root, u"\\EFI\\Q8B\\scratch-data.img", &rd_buf, &rd_sz))) {
        rd_buf = NULL; rd_sz = 0;
    }

    fb_storage_close(stor);

    UNIXNU_LOADER_BOOT_REQUEST req;
    UINT8 *rp = (UINT8 *)&req;
    for (UINTN i = 0; i < sizeof(req); i++) rp[i] = 0;
    req.Volume = stor->esp_handle;
    req.KernelPath = kpath;
    req.BootArgs = boot_args;
    req.Ramdisk = rd_buf;
    req.RamdiskSize = rd_sz;

    st = loader->Boot(loader, &req);
    if (rd_buf) stor->bs->FreePool(rd_buf);
    if (stor->sfs) (void)stor->sfs->OpenVolume(stor->sfs, &stor->root);
    return st;
}
