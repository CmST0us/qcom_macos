#include "fb_storage.h"
#include "../loader/boot_args.h"
#include "../loader/kernel_volume.h"
#include "../loader/boot_log_reader.h"

static const EFI_GUID linux_type = {
    0x0fc63daf, 0x8483, 0x4772, {0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4}
};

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

/* A memory-loaded Fastboot image may have no DeviceHandle. In that case
 * require exactly one Q8B ESP. Never combine handles from different LUNs. */
static int find_esp(EFI_BOOT_SERVICES *bs, EFI_HANDLE source, EFI_HANDLE *handles,
                    UINTN count, struct boot_log_partition *esp) {
    const EFI_GUID *guid = &qcom_macos_full[QCOM_MACOS_EFI].unique;
    if (source && boot_log_path(bs, source, esp))
        return boot_log_equal(esp->hd->Signature, guid, sizeof(*guid));
    for (UINTN i = 0; i < count; i++) {
        struct boot_log_partition part;
        if (!boot_log_path(bs, handles[i], &part) ||
            !boot_log_equal(part.hd->Signature, guid, sizeof(*guid))) continue;
        if (esp->handle) return 0;
        *esp = part;
    }
    return esp->handle != NULL;
}

static EFI_BLOCK_IO_PROTOCOL *parent_disk(EFI_BOOT_SERVICES *bs, const struct boot_log_partition *esp,
                                           EFI_HANDLE *handles, UINTN count) {
    EFI_BLOCK_IO_PROTOCOL *disk = NULL;
    for (UINTN i = 0; i < count; i++) {
        EFI_BLOCK_IO_PROTOCOL *io = NULL;
        EFI_DEVICE_PATH_PROTOCOL *path = NULL;
        if (bs->HandleProtocol(handles[i], (EFI_GUID *)&gEfiBlockIoProtocolGuid, (void **)&io) != EFI_SUCCESS ||
            !io || !io->Media || io->Media->LogicalPartition || !io->Media->MediaPresent ||
            bs->HandleProtocol(handles[i], (EFI_GUID *)&gEfiDevicePathProtocolGuid, (void **)&path) != EFI_SUCCESS ||
            !path) continue;
        const EFI_DEVICE_PATH_PROTOCOL *node = path;
        UINTN length = 0;
        while (length < esp->parent_bytes && node->Type != END_DEVICE_PATH_TYPE) {
            UINT16 bytes = dp_node_len(node);
            if (bytes < sizeof(*node) || bytes > esp->parent_bytes - length) break;
            length += bytes;
            node = dp_next_node(node);
        }
        if (length != esp->parent_bytes || node->Type != END_DEVICE_PATH_TYPE ||
            node->SubType != 0xff || dp_node_len(node) != sizeof(*node) ||
            !boot_log_equal(path, esp->path, length)) continue;
        if (disk) return NULL;
        disk = io;
    }
    return disk;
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

static int add_gpt_part(fb_storage_t *stor, const char *name, const struct boot_log_partition *part,
                        EFI_BLOCK_IO_PROTOCOL *bio, const char *type) {
    if (!name[0] || stor->part_count >= FB_MAX_GPT_PARTS) return 0;
    for (UINTN i = 0; i < stor->part_count; i++) {
        if (stor->parts[i].bio == bio || cstr_eq_ci(stor->parts[i].name, name)) return 0;
    }
    fb_gpt_part_t *dst = &stor->parts[stor->part_count++];
    size_t j = 0;
    while (name[j] && j + 1 < sizeof(dst->name)) {
        dst->name[j] = name[j];
        j++;
    }
    dst->name[j] = '\0';
    dst->handle = part->handle;
    dst->bio = bio;
    dst->media = *bio->Media;
    dst->first_lba = part->hd->PartitionStart;
    dst->size_bytes = part->hd->PartitionSize * bio->Media->BlockSize;
    dst->type = type;
    return 1;
}

enum { GPT_ENTRY_BYTES = sizeof(struct boot_gpt_entry), GPT_TABLE_BYTES = BOOT_GPT_BYTES };

static int gpt_header_ok(EFI_BOOT_SERVICES *bs, UINT8 *hdr, const UINT8 *entries,
                         UINT64 current, UINT64 alternate, UINT64 table) {
    if (hdr[0] != 'E' || hdr[1] != 'F' || hdr[2] != 'I' || hdr[3] != ' ' ||
        hdr[4] != 'P' || hdr[5] != 'A' || hdr[6] != 'R' || hdr[7] != 'T' ||
        rd_u32_le(hdr + 8) != 0x10000 || rd_u32_le(hdr + 12) != 92 || rd_u32_le(hdr + 20) ||
        rd_u64_le(hdr + 24) != current || rd_u64_le(hdr + 32) != alternate ||
        rd_u64_le(hdr + 72) != table || rd_u32_le(hdr + 80) != BOOT_LOG_GPT_ENTRIES ||
        rd_u32_le(hdr + 84) != GPT_ENTRY_BYTES || !bs->CalculateCrc32) return 0;

    UINT32 stored = rd_u32_le(hdr + 16), crc;
    for (UINTN i = 16; i < 20; i++) hdr[i] = 0;
    return bs->CalculateCrc32(hdr, 92, &crc) == EFI_SUCCESS && crc == stored &&
           bs->CalculateCrc32(entries, GPT_TABLE_BYTES, &crc) == EFI_SUCCESS && crc == rd_u32_le(hdr + 88);
}

static int entry_named(const UINT8 *entry, const char *name) {
    for (UINTN i = 0; i < 36; i++) {
        if (rd_u16_le(entry + 56 + 2 * i) != (UINT8)*name) return 0;
        if (*name) name++;
    }
    return 1;
}

static int entry_matches(const UINT8 *entry, const char *name, const EFI_GUID *unique,
                         UINT64 first, UINT64 blocks) {
    return boot_log_equal(entry + 16, unique, sizeof(EFI_GUID)) &&
           rd_u64_le(entry + 32) == first && rd_u64_le(entry + 40) == first + blocks - 1 &&
           entry_named(entry, name);
}

/* Recovery also supports the old Data type in slot 3. Both versions
 * expose only the system partition through the userdata write alias. */
static int full_type_matches(const UINT8 *entry, UINTN slot) {
    static const EFI_GUID data_type_v2 = {
        0xe4499e69, 0xc08a, 0x5323, {0x8a, 0xf9, 0x97, 0x13, 0xdc, 0x7f, 0xcc, 0x57}
    };
    return boot_log_equal(entry, &qcom_macos_full[slot].type, sizeof(EFI_GUID)) ||
           (slot == QCOM_MACOS_DATA && boot_log_equal(entry, &data_type_v2, sizeof(EFI_GUID)));
}

static int matches_full_layout(const UINT8 *hdr, const UINT8 *entries,
                               const EFI_BLOCK_IO_MEDIA *media) {
    UINT64 edges[QCOM_MACOS_PARTITIONS + 1];
    if (!boot_log_full_edges(media->BlockSize, media->LastBlock, edges) ||
        rd_u64_le(hdr + 40) != edges[QCOM_MACOS_EFI] || rd_u64_le(hdr + 48) != edges[QCOM_MACOS_PARTITIONS] - 1 ||
        !boot_log_equal(hdr + 56, &qcom_macos_ufs_disk_guid, sizeof(EFI_GUID))) return 0;

    /* The old differential Data layout ended exactly one MiB before
     * the physical end. Only APFS permits a fractional MiB beyond it. */
    const UINT8 *data = entries + QCOM_MACOS_DATA * GPT_ENTRY_BYTES;
    if (!boot_log_equal(data, &qcom_macos_full[QCOM_MACOS_DATA].type, sizeof(EFI_GUID)) &&
        media->LastBlock + 1 - edges[QCOM_MACOS_PARTITIONS] != (1U << 20) / media->BlockSize) return 0;
    for (UINTN i = 0; i < QCOM_MACOS_PARTITIONS; i++) {
        const UINT8 *entry = entries + i * GPT_ENTRY_BYTES;
        const struct qcom_macos_partition *part = &qcom_macos_full[i];
        if (rd_u64_le(entry + 48) || !full_type_matches(entry, i) ||
            !entry_matches(entry, part->name, &part->unique, edges[i], edges[i + 1] - edges[i])) return 0;
    }
    for (UINTN i = QCOM_MACOS_PARTITIONS * GPT_ENTRY_BYTES; i < GPT_TABLE_BYTES; i++) {
        if (entries[i]) return 0;
    }
    return 1;
}

/* Legacy disks can have a smaller ESP and additional partitions. Reject
 * any partial match to a dedicated system, Data or log before fallback. */
static int legacy_layout(const UINT8 *entries, UINT64 scale) {
    if (!full_type_matches(entries, QCOM_MACOS_EFI) ||
        !boot_log_equal(entries + 16, &qcom_macos_full[QCOM_MACOS_EFI].unique, 16) ||
        rd_u64_le(entries + 32) != 256 * scale || rd_u64_le(entries + 40) >= 131328 * scale) return 0;
    for (UINTN i = 1; i < BOOT_LOG_GPT_ENTRIES; i++) {
        const UINT8 *entry = entries + i * GPT_ENTRY_BYTES;
        for (UINTN slot = QCOM_MACOS_SYSTEM; slot < QCOM_MACOS_PARTITIONS; slot++) {
            if (full_type_matches(entry, slot) ||
                boot_log_equal(entry + 16, &qcom_macos_full[slot].unique, 16) ||
                entry_named(entry, qcom_macos_full[slot].name)) return 0;
        }
        if (!mem_is_zero16(entry) && rd_u64_le(entry + 32) <= rd_u64_le(entries + 40)) return 0;
    }
    return 1;
}

static void scan_gpt_on_disk(fb_storage_t *stor, EFI_BLOCK_IO_PROTOCOL *disk,
                             const struct boot_log_partition *esp, EFI_HANDLE *handles, UINTN count) {
    EFI_BOOT_SERVICES *bs = stor->bs;
    const EFI_BLOCK_IO_MEDIA media = *disk->Media;
    const UINT32 block = media.BlockSize;
    struct boot_log_media source = {.automatic = 1};
    if ((block != 512 && block != 4096) || !disk->ReadBlocks || media.RemovableMedia ||
        esp->hd->PartitionNumber != 1 || !boot_log_namespace(esp, &source) || source.nvme ||
        (!source.virtio && (block != 4096 || media.LastBlock > UINT32_MAX))) return;
    const UINT64 scale = 4096 / block;
    const UINT64 last = media.LastBlock;
    const UINTN bytes = block + GPT_TABLE_BYTES;
    if (last < 2 * (bytes / block) || last >= UINT64_MAX / block) return;

    /* Read each header with its adjacent entry array, using the same media ID. */
    void *base = NULL, *buffer = NULL;
    const UINTN alignment = media.IoAlign;
    const UINTN stride = alignment ? (bytes + alignment - 1) & ~(alignment - 1) : bytes;
    if (qcom_macos_io_buffer(bs, stride + bytes, alignment, &base, &buffer) != EFI_SUCCESS) return;
    UINT8 *hdr = buffer, *entries = hdr + block, *mirror = hdr + stride;
    const UINT64 backup = last - GPT_TABLE_BYTES / block;
    if (boot_log_disk_read(disk, &media, 1, bytes, hdr) != EFI_SUCCESS ||
        boot_log_disk_read(disk, &media, backup, bytes, mirror) != EFI_SUCCESS ||
        !gpt_header_ok(bs, hdr, entries, 1, last, 2) ||
        !gpt_header_ok(bs, mirror + GPT_TABLE_BYTES, mirror, last, 1, backup) ||
        !boot_log_equal(hdr + 40, mirror + GPT_TABLE_BYTES + 40, 32) ||
        !boot_log_equal(entries, mirror, GPT_TABLE_BYTES)) goto done;

    const UINT64 first_usable = rd_u64_le(hdr + 40), last_usable = rd_u64_le(hdr + 48);
    if (first_usable < 2 + GPT_TABLE_BYTES / block || last_usable >= backup || first_usable > last_usable)
        goto done;
    const int full = matches_full_layout(hdr, entries, &media);
    const int legacy = !full && legacy_layout(entries, scale);
    /* Match each HD() to its actual entry on the ESP's parent, including
     * media geometry. Any duplicate or stale handle invalidates the scan. */
    for (UINTN i = 0; i < count; i++) {
        struct boot_log_partition part;
        if (!boot_log_path(bs, handles[i], &part) || part.parent_bytes != esp->parent_bytes ||
            !boot_log_equal(part.path, esp->path, esp->parent_bytes)) continue;
        const HARDDRIVE_DEVICE_PATH *hd = part.hd;
        EFI_BLOCK_IO_PROTOCOL *io = boot_log_io(bs, &part);
        if (!io || io->Media->BlockSize != block || !boot_log_valid_extent(hd, block)) goto ambiguous;
        const UINT8 *entry = entries + (hd->PartitionNumber - 1) * GPT_ENTRY_BYTES;
        const UINT64 end = hd->PartitionStart + hd->PartitionSize - 1;
        if (mem_is_zero16(entry) || !boot_log_equal(entry + 16, hd->Signature, sizeof(EFI_GUID)) ||
            hd->PartitionStart != rd_u64_le(entry + 32) || end != rd_u64_le(entry + 40) ||
            hd->PartitionStart < first_usable || end > last_usable) goto ambiguous;

        char name[36];
        UINTN n = 0;
        while (n < sizeof(name) - 1 && rd_u16_le(entry + 56 + 2 * n)) {
            name[n] = to_lower_ascii(rd_u16_le(entry + 56 + 2 * n));
            n++;
        }
        name[n] = 0;
        const int is_esp = part.handle == esp->handle;
        // v2 and v3 share labels and partition IDs. Report APFS only for verified v3 Data.
        const char *type = is_esp ? "vfat" : "raw";
        if (full && hd->PartitionNumber == QCOM_MACOS_DATA + 1 &&
            boot_log_equal(entry, &qcom_macos_full[QCOM_MACOS_DATA].type, sizeof(EFI_GUID))) type = "apfs";
        if (!add_gpt_part(stor, name, &part, io, type)) goto ambiguous;
        if (is_esp && (full || legacy)) stor->part_efi = io;
        if (full && hd->PartitionNumber == QCOM_MACOS_SYSTEM + 1) stor->part_userdata = io;
        /* These are the two existing Linux userdata extents. They never
         * determine the Data or log boundary of a four-partition disk. */
        if (legacy && boot_log_equal(entry, &linux_type, sizeof(EFI_GUID)) &&
            ((hd->PartitionNumber == 2 && entry_matches(entry, "userdata", &qcom_macos_userdata_guid,
                                                        131328 * scale, 31114752 * scale)) ||
             (hd->PartitionNumber == 3 && entry_matches(entry, "userdata", &qcom_macos_dual_userdata_guid,
                                                        23658752 * scale, 7587328 * scale))))
            stor->part_userdata = io;
    }
    if (stor->part_efi) {
        stor->lun0_disk = disk;
        stor->lun0_media = media;
        stor->legacy_earlylog = legacy && !source.virtio && stor->part_userdata;
    } else stor->part_userdata = NULL;
    goto done;

ambiguous:
    stor->part_count = 0;
    stor->part_efi = NULL;
    stor->part_userdata = NULL;
done:
    bs->FreePool(base);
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

    EFI_HANDLE *handles = NULL;
    UINTN nh = 0;
    if (stor->bs->LocateHandleBuffer(ByProtocol, (EFI_GUID *)&gEfiBlockIoProtocolGuid,
                                     NULL, &nh, &handles) == EFI_SUCCESS && handles) {
        struct boot_log_partition esp = {0};
        if (find_esp(stor->bs, stor->esp_handle, handles, nh, &esp)) {
            stor->esp_handle = esp.handle;
            EFI_BLOCK_IO_PROTOCOL *disk = parent_disk(stor->bs, &esp, handles, nh);
            if (disk) scan_gpt_on_disk(stor, disk, &esp, handles, nh);
        } else if (esp.handle) {
            stor->bs->FreePool(handles);
            return EFI_UNSUPPORTED;
        }
        stor->bs->FreePool(handles);
    }

    if (stor->esp_handle) {
        status = stor->bs->HandleProtocol(stor->esp_handle,
                                          (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid,
                                          (void **)&stor->sfs);
        if (!EFI_ERROR(status) && stor->sfs) {
            (void)stor->sfs->OpenVolume(stor->sfs, &stor->root);
        }
    }
    if (!stor->root && !stor->esp_handle) {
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
        if (out_type) *out_type = gp->type;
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
        emit(emit_ctx, stor->parts[i].name, stor->parts[i].type, stor->parts[i].size_bytes);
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

/* The partition and its parent must still be the media on which the two
 * matching GPTs and HD() extents were observed. */
static const fb_gpt_part_t *live_partition(const fb_storage_t *stor, const EFI_BLOCK_IO_PROTOCOL *io) {
    if (!io || !stor->lun0_disk ||
        boot_log_media_status(stor->lun0_disk->Media, &stor->lun0_media) != EFI_SUCCESS) return NULL;
    for (UINTN i = 0; i < stor->part_count; ++i) {
        const fb_gpt_part_t *part = &stor->parts[i];
        if (part->bio == io && boot_log_media_status(io->Media, &part->media) == EFI_SUCCESS)
            return part;
    }
    return NULL;
}

/* The flash and erase callbacks share the same write policy. getvar
 * retains the legacy EFI and userdata aliases even on a recovery ESP. */
static EFI_BLOCK_IO_PROTOCOL *update_target(fb_storage_t *stor, const char *target) {
    EFI_BLOCK_IO_PROTOCOL *io = NULL;
    if (cstr_eq_ci(target, "efi")) {
        io = stor->part_efi;
    } else if (cstr_eq_ci(target, "userdata")) {
        io = stor->part_userdata;
    } else if (cstr_eq_ci(target, "macos-system")) {
        fb_gpt_part_t *system = find_gpt_part(stor, target);
        if (system && system->bio == stor->part_userdata) io = system->bio;
    }
    const fb_gpt_part_t *part = live_partition(stor, io);
    if (!part || !io->WriteBlocks || io->Media->ReadOnly || stor->lun0_disk->Media->ReadOnly) return NULL;
    const fb_gpt_part_t *named = find_gpt_part(stor, target);
    if (named && named != part) return NULL;
    return io;
}

/* A raw erase invalidates only the first media block, as on legacy GPT.
 * The legacy userdata target also contains live Data, so its reported
 * partition size is never the write limit for a system image. */
static int update_partition(fb_storage_t *stor, const char *target, const UINT8 *data,
                            UINTN size, int erase, char *err, size_t err_cap) {
    EFI_BLOCK_IO_PROTOCOL *io = update_target(stor, target);
    if (!io) {
        set_err(err, err_cap, find_gpt_part(stor, target) ? "protected partition" : "unknown partition");
        return -1;
    }
    const int is_esp = io == stor->part_efi;
    const UINT32 block = io->Media->BlockSize;
    const UINT32 id = io->Media->MediaId;
    if (erase) size = block;
    if ((!erase && !data) || !size || size % block || size > (io->Media->LastBlock + 1) * block ||
        (!is_esp && size > QCOM_MACOS_ROOT_BLOCKS * 4096ULL)) {
        set_err(err, err_cap, "image size invalid or unaligned");
        return -1;
    }

    const UINTN chunk = size < 1024 * 1024 ? size : 1024 * 1024;
    void *base = NULL, *buffer = NULL;
    EFI_STATUS status = qcom_macos_io_buffer(stor->bs, chunk, io->Media->IoAlign, &base, &buffer);
    if (status != EFI_SUCCESS) {
        set_err(err, err_cap, "cannot allocate aligned partition buffer");
        return -1;
    }
    if (is_esp) fb_storage_close(stor);
    for (UINTN off = 0; off < size; off += chunk) {
        if (update_target(stor, target) != io) {
            status = BOOT_LOG_MEDIA_CHANGED;
            break;
        }
        UINTN step = size - off < chunk ? size - off : chunk;
        if (erase) __builtin_memset(buffer, 0, step);
        else __builtin_memcpy(buffer, data + off, step);
        status = io->WriteBlocks(io, id, off / block, step, buffer);
        if (status != EFI_SUCCESS) break;
    }
    if (status == EFI_SUCCESS && !live_partition(stor, io)) status = BOOT_LOG_MEDIA_CHANGED;
    if (status == EFI_SUCCESS && io->FlushBlocks) status = io->FlushBlocks(io);
    stor->bs->FreePool(base);
    if (is_esp && stor->sfs) (void)stor->sfs->OpenVolume(stor->sfs, &stor->root);
    if (status != EFI_SUCCESS) {
        set_err(err, err_cap, "partition write or flush failed");
        return -1;
    }
    return 0;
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

    return update_partition(stor, target, data, size, 0, err, err_cap);
}

/* The early logger occupies the gap after the primary GPT and before the
 * ESP. Its erase operation belongs only to the two legacy userdata layouts.
 * The macos-system alias alone never grants access to this raw write. */
static int earlylog_window(fb_storage_t *stor, int erase, UINT64 *first, UINT64 *limit) {
    const fb_gpt_part_t *esp = live_partition(stor, stor->part_efi);
    if (!esp) return 0;
    const UINT32 sector = stor->lun0_media.BlockSize;
    const UINT64 scale = 4096 / sector;
    *first = 16 * scale;
    *limit = esp->first_lba;
    if (*first < 2 + GPT_TABLE_BYTES / sector || *limit != 256 * scale ||
        *limit > stor->lun0_media.LastBlock + 1) return 0;
    if (!erase) return 1;
    if (!stor->legacy_earlylog || sector != 4096 || stor->lun0_disk->Media->ReadOnly ||
        !stor->lun0_disk->WriteBlocks) return 0;
    const fb_gpt_part_t *userdata = live_partition(stor, stor->part_userdata);
    return userdata && userdata == find_gpt_part(stor, "userdata") &&
           userdata->first_lba + userdata->media.LastBlock + 1 == stor->lun0_media.LastBlock + 1 - 256;
}

int fb_storage_erase_target(void *user, const char *target, char *err, size_t err_cap) {
    fb_storage_t *stor = (fb_storage_t *)user;
    if (cstr_eq_ci(target, "bootfail")) {
        EFI_FILE_PROTOCOL *file = NULL;
        EFI_STATUS st = EFI_DEVICE_ERROR;
        if (stor->root)
            st = stor->root->Open(stor->root, &file, u"\\EFI\\Q8B\\BOOT_FAIL.CNT",
                                  EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
        if (st == EFI_NOT_FOUND) return 0;
        if (st != EFI_SUCCESS || !file || file->Delete(file) != EFI_SUCCESS) {
            set_err(err, err_cap, "cannot clear boot counter");
            return -1;
        }
        return 0;
    }
    if (cstr_eq_ci(target, "earlylog")) {
        /* The legacy 4K logger owns only LBA 16..255, before the ESP. */
        EFI_BLOCK_IO_PROTOCOL *disk = stor->lun0_disk;
        UINT64 first, limit;
        if (!earlylog_window(stor, 1, &first, &limit)) {
            set_err(err, err_cap, "earlylog erase unavailable");
            return -1;
        }
        void *pool = NULL, *zero = NULL;
        if (qcom_macos_io_buffer(stor->bs, 4096, disk->Media->IoAlign, &pool, &zero) != EFI_SUCCESS) {
            set_err(err, err_cap, "out of memory");
            return -1;
        }
        for (UINTN i = 0; i < 4096; i++) ((UINT8 *)zero)[i] = 0;
        EFI_STATUS st = EFI_SUCCESS;
        for (UINT64 lba = first; lba < limit; lba++) {
            st = boot_log_media_status(disk->Media, &stor->lun0_media);
            if (st != EFI_SUCCESS) break;
            st = disk->WriteBlocks(disk, stor->lun0_media.MediaId, lba, 4096, zero);
            if (st != EFI_SUCCESS) break;
        }
        if (st == EFI_SUCCESS) st = boot_log_media_status(disk->Media, &stor->lun0_media);
        if (st == EFI_SUCCESS && disk->FlushBlocks) st = disk->FlushBlocks(disk);
        stor->bs->FreePool(pool);
        if (st != EFI_SUCCESS) {
            set_err(err, err_cap, "earlylog erase failed");
            return -1;
        }
        return 0;
    }
    return update_partition(stor, target, NULL, 0, 1, err, err_cap);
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
        if (fb_storage_erase_target(stor, "bootfail", err, err_cap)) return -1;
        info(info_ctx, "BOOT_FAIL.CNT cleared");
        return 0;
    }
    if (cstr_eq_ci(args, "read-earlylog")) {
        EFI_BLOCK_IO_PROTOCOL *disk = stor->lun0_disk;
        if (!disk || !disk->Media || !disk->ReadBlocks ||
            (disk->Media->BlockSize != 4096 && disk->Media->BlockSize != 512)) {
            set_err(err, err_cap, "lun0 BlockIO not found");
            return -1;
        }
        UINT64 lba, limit;
        if (!earlylog_window(stor, 0, &lba, &limit)) {
            set_err(err, err_cap, "earlylog read unavailable");
            return -1;
        }
        void *pool = NULL, *buffer = NULL;
        if (qcom_macos_io_buffer(stor->bs, 4096, disk->Media->IoAlign, &pool, &buffer) != EFI_SUCCESS) {
            set_err(err, err_cap, "cannot allocate aligned log buffer");
            return -1;
        }
        EFI_STATUS st = boot_log_disk_read(disk, &stor->lun0_media, lba, 4096, buffer);
        if (st != EFI_SUCCESS) {
            stor->bs->FreePool(pool);
            set_err(err, err_cap, "read LBA 16 failed");
            return -1;
        }
        const UINT8 *hdr = buffer;
        const char *magic = "Q8BLOG01";
        int ok = 1;
        for (int i = 0; i < 8; i++) {
            if ((char)hdr[i] != magic[i]) { ok = 0; break; }
        }
        if (!ok) {
            stor->bs->FreePool(pool);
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
        stor->bs->FreePool(pool);
        return 0;
    }
    set_err(err, err_cap, "unknown oem command");
    return -1;
}

EFI_STATUS fb_storage_boot_darwin(fb_storage_t *stor, EFI_HANDLE volume) {
    if (!stor->root && stor->sfs) (void)stor->sfs->OpenVolume(stor->sfs, &stor->root);
    if (!stor->root || !volume) return EFI_NOT_FOUND;

    (void)delete_esp_file(stor->root, u"\\EFI\\Q8B\\ENTER_FASTBOOT.FLAG");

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

    CHAR16 boot_args[BOOT_ARGS_CAP];
    static const CHAR16 default_args[] =
        u"-v serial=3 vc-text=1 debug=0x14e -enable_kprintf_spam kt_fixed_zones=120 "
        u"-no_slto_panic use_contiguous_hint=0 timebase-hz=24000000 acm_fastsim=1 "
        u"kernel_stack_pages=2 window-auto=0 native-ufs-coherent=0";
    void *args_buf = NULL;
    UINTN args_sz = 0;
    (void)read_esp_file(stor->bs, stor->root, u"\\EFI\\Q8B\\BOOT_ARGS.TXT", &args_buf, &args_sz);
    copy_boot_args(boot_args, args_buf, args_sz, default_args);
    if (args_buf) stor->bs->FreePool(args_buf);

    void *rd_buf = NULL;
    UINTN rd_sz = 0;
    if (!native_apfs(boot_args))
        (void)read_esp_file(stor->bs, stor->root, u"\\EFI\\Q8B\\scratch-data.img", &rd_buf, &rd_sz);

    fb_storage_close(stor);

    UNIXNU_LOADER_BOOT_REQUEST req;
    UINT8 *rp = (UINT8 *)&req;
    for (UINTN i = 0; i < sizeof(req); i++) rp[i] = 0;
    req.Volume = volume;
    req.KernelPath = QCOM_MACOS_KERNEL_PATH;
    req.BootArgs = boot_args;
    req.Ramdisk = rd_sz ? rd_buf : NULL;
    req.RamdiskSize = rd_sz;

    st = loader->Boot(loader, &req);
    if (rd_buf) stor->bs->FreePool(rd_buf);
    if (stor->sfs) (void)stor->sfs->OpenVolume(stor->sfs, &stor->root);
    return st;
}
