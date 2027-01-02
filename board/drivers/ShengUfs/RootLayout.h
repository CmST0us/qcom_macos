// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "NvmeRoot.h"
// Shared production parser. Requires hostLun0Blocks, hostRead4k, SHA256, diagnostics and C memory primitives.
// ---- LUN 0 GPT and the root-image manifest -------------------------------------------------
struct RootWindow {
  char name[32];
  uint64_t offset;   // bytes from the start of macos-system or legacy userdata
  uint64_t size;     // bytes
  uint8_t sha256[32];
};

struct RootLayout {
  uint64_t userdataFirst, userdataLast;   // root partition only, inclusive 4096-byte LBAs on LUN 0
  bool qcomMacosV3;                             // SHNGROOT v2, a raw APFS container and a separate log
  uint64_t imageBytes;                    // size of the flashed root image from the manifest (0 when none)
  uint64_t gptEntriesLba;                 // GPT facts recorded for the persistent store's before/after comparison
  uint32_t gptHeaderCrc, gptEntriesCrc, gptEntryCount;
  uint32_t windows;
  RootWindow window[4];
  uint32_t objects;                       // version 2: data the kernel reads itself (policy tables, firmware)
  RootWindow object[4];
  uint32_t manifestStatus;                // 0 ok, 1 no manifest magic, 2 bad version/count, 3 hash, 4 bounds, 5 names, 6 overlap, 7 attributes
  uint32_t magic0, magic1;                // first 8 bytes of the partition's first block
  uint32_t ext4Magic;                     // 16 bits at byte 1080 of the partition (0xef53 on Linux ext4)
  uint32_t ext4Blocks;                    // s_blocks_count_lo at byte 1028
};

static uint8_t gScratch[kDataMax];

static uint32_t le32 (const uint8_t *at)
{
  return uint32_t (at[0]) | (uint32_t (at[1]) << 8) | (uint32_t (at[2]) << 16) | (uint32_t (at[3]) << 24);
}

static uint64_t le64 (const uint8_t *at)
{
  return uint64_t (le32 (at)) | (uint64_t (le32 (at + 4)) << 32);
}

// GPT uses the reflected IEEE CRC32 polynomial. The header CRC field is zero
// during its own checksum; array CRC covers exactly count * entrySize bytes.
static uint32_t rootCrc32 (const uint8_t *data, size_t bytes, bool header = false)
{
  uint32_t crc = 0xffffffffU;
  for (size_t i = 0; i < bytes; ++i) {
    crc ^= header && i >= 16 && i < 20 ? 0 : data[i];
    for (unsigned bit = 0; bit < 8; ++bit)
      crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1)));
  }
  return ~crc;
}

static bool rootEntryUsed (const uint8_t *entry)
{
  uint8_t used = 0;
  for (unsigned i = 0; i < 16; ++i) used |= entry[i];
  return used != 0;
}

static bool rootEntryNamed (const uint8_t *entry, const char *name)
{
  for (unsigned i = 0; i < 36; ++i) {
    if (entry[56 + 2 * i] != static_cast<uint8_t> (name[i]) || entry[57 + 2 * i]) return false;
    if (!name[i]) return true;
  }
  return false;
}

namespace qcomMacosV3 {
// The release fixes the ESP, System image and its guard. Data fills the
// remaining aligned space before the log on the selected device.
constexpr uint64_t kRootBlocks = 4297728;
constexpr uint32_t kBlockBytes = 4096;
constexpr uint64_t kLogBlocks = 8192;
constexpr uint64_t kMiBBlocks = (1U << 20) / kBlockBytes;
constexpr uint64_t kEfiBlocks = 512 * kMiBBlocks;
constexpr uint64_t kGuardBlocks = 4 * kMiBBlocks;
constexpr uint64_t kEfiFirst = kMiBBlocks;
constexpr uint64_t kSystemFirst = kEfiFirst + kEfiBlocks;
constexpr uint64_t kDataFirst = kSystemFirst + kRootBlocks + kGuardBlocks;
constexpr uint64_t kSystemLast = kDataFirst - 1;
static uint64_t lunBlocks;
constexpr uint32_t kTableBlocks = 4;
constexpr size_t kTableBytes = kTableBlocks * kBlockBytes;
constexpr size_t kCheckBytes = 2 * kTableBytes + 3 * kBlockBytes;
static_assert (kTableBlocks + 2 <= kMiBBlocks && kDataFirst % kMiBBlocks == 0 && kLogBlocks % kMiBBlocks == 0,
               "GPT must fit the margins and Data and log must be MiB-aligned");
static_assert (kDataMax >= kCheckBytes, "GPT tables must fit in the root scratch buffer");

// GUIDs in GPT byte order. A role is identified by all its fields and its slot.
struct Partition {
  char name[16];
  uint8_t type[16], guid[16];
};
constexpr Partition kPartitions[] = {
  { "efi",
    { 0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11, 0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b },
    { 0xc3, 0x1c, 0xa2, 0xb8, 0x53, 0xff, 0xf4, 0x4a, 0xad, 0xb3, 0x67, 0x24, 0x15, 0xb8, 0xdb, 0xda } },
  { "macos-system",
    { 0x88, 0xb9, 0x59, 0x5d, 0x56, 0xf3, 0xc0, 0x5b, 0x89, 0x7b, 0xdc, 0x32, 0xe8, 0xb6, 0x98, 0xde },
    { 0xf9, 0x04, 0xd7, 0xe5, 0x0c, 0x4d, 0x18, 0x5c, 0x9e, 0x4f, 0x2a, 0x93, 0x4a, 0x36, 0x9d, 0x89 } },
  { "macos-data",
    { 0xef, 0x57, 0x34, 0x7c, 0x00, 0x00, 0xaa, 0x11, 0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac },
    { 0x25, 0xa1, 0x5c, 0x5f, 0x68, 0xa7, 0x51, 0x52, 0x8f, 0x14, 0x8f, 0x43, 0x1f, 0x07, 0xcd, 0x73 } },
  { "q8b-log",
    { 0x7e, 0x5b, 0xda, 0x51, 0x33, 0xaf, 0xe7, 0x58, 0x8b, 0x27, 0x68, 0x3b, 0xbe, 0xf0, 0x4f, 0x77 },
    { 0xf0, 0x7f, 0x12, 0x8f, 0x61, 0x8f, 0xb4, 0x55, 0xab, 0x10, 0xe6, 0x8c, 0x04, 0xac, 0xbb, 0x6a } }
};
constexpr size_t kPartitionCount = sizeof (kPartitions) / sizeof (kPartitions[0]);

// Even one leftover role in a legacy table makes it unsafe to infer a writable userdata tail.
static bool hasRole (const uint8_t *entry)
{
  for (size_t i = 1; i < kPartitionCount; ++i) {
    const auto &role = kPartitions[i];
    if (!memcmp (entry, role.type, 16) || !memcmp (entry + 16, role.guid, 16) || rootEntryNamed (entry, role.name)) return true;
  }
  return false;
}

// The physical last LBA locates the backup GPT. Round down only the space
// available to partitions, leaving a full MiB beyond the log.
static uint64_t logFirst ()
{
  const uint64_t end = gNvme.active () ? gNvme.alignedBlocks () : lunBlocks & ~(kMiBBlocks - 1);
  return end > kDataFirst + kMiBBlocks + kLogBlocks ? end - kMiBBlocks - kLogBlocks : 0;
}

static uint64_t dataBlocks ()
{
  const uint64_t first = logFirst ();
  return first ? first - kDataFirst : 0;
}

static bool validUfsGeometry ()
{
  return !gNvme.active () && lunBlocks <= (UINT64_C (1) << 32) && dataBlocks ();
}

static bool matchesEntries (const uint8_t *entries, uint32_t scale, uint64_t logStart)
{
  // Adjacent edges describe half-open ranges in 4 KiB blocks. Convert to
  // native sectors before taking the inclusive last LBA of each GPT entry.
  const uint64_t edges[] = { kEfiFirst, kSystemFirst, kDataFirst, logStart, logStart + kLogBlocks };
  static_assert (sizeof (edges) / sizeof (edges[0]) == kPartitionCount + 1, "GPT slot boundaries");
  for (size_t slot = 0; slot < kPartitionCount; ++slot) {
    const auto &role = kPartitions[slot];
    const uint64_t first = edges[slot], end = edges[slot + 1];
    if (memcmp (entries, role.type, 16) || memcmp (entries + 16, role.guid, 16) ||
        le64 (entries + 32) != first * scale || le64 (entries + 40) != end * scale - 1 || le64 (entries + 48) ||
        !rootEntryNamed (entries, role.name)) return false;
    for (size_t i = 56 + 2 * strlen (role.name); i < 128; ++i) if (entries[i]) return false;
    entries += 128;
  }
  for (size_t i = 0; i < kTableBytes - kPartitionCount * 128; ++i) if (entries[i]) return false;
  return true;
}

static bool matches (const uint8_t *header, const uint8_t *entries)
{
  static constexpr uint8_t diskId[16] = {
    0x38, 0x51, 0x4e, 0x8a, 0x00, 0x42, 0x41, 0x4d, 0x83, 0x4f, 0x53, 0x32, 0x37, 0x32, 0x30, 0x32
  };
  if (!validUfsGeometry () || le32 (header + 12) != 92 || le64 (header + 32) != lunBlocks - 1 ||
      le64 (header + 40) != kEfiFirst || le64 (header + 48) != logFirst () + kLogBlocks - 1 ||
      memcmp (header + 56, diskId, sizeof (diskId)) || le64 (header + 72) != 2 || le32 (header + 80) != 128) return false;
  return matchesEntries (entries, 1, logFirst ());
}

static bool validNvmeGeometry ()
{
  const uint32_t sector = gNvme.sectorBytes;
  return (sector == 512 || sector == kBlockBytes) && gNvme.readSectors &&
         gNvme.sectorCount <= UINT64_MAX / sector && dataBlocks () &&
         gNvme.alignedBlocks () <= (UINT64_C (1) << 32);
}

// Identify Namespace supplies the only trusted read addresses. In particular,
// the last sector of a 512-byte namespace need not end on a 4 KiB boundary.
static bool readNvmeTables (uint8_t *scratch)
{
  if (!validNvmeGeometry ()) return false;
  const uint32_t sector = gNvme.sectorBytes;
  const uint32_t tableSectors = kTableBytes / sector;
  return gNvme.readSectors (0, tableSectors + 2, scratch) &&
         gNvme.readSectors (gNvme.sectorCount - 1 - tableSectors, tableSectors + 1,
                            scratch + kTableBytes + 2 * sector);
}

static bool readNvmeGpt (uint8_t *scratch)
{
  static constexpr uint8_t diskId[16] = {
    0xe9, 0xa0, 0x84, 0x0e, 0x4e, 0x93, 0xd8, 0x4f, 0xbc, 0x73, 0x96, 0xb7, 0xc0, 0x83, 0x38, 0xac
  };
  if (!readNvmeTables (scratch)) return false;
  const uint32_t sector = gNvme.sectorBytes;
  const uint32_t scale = kBlockBytes / sector;
  const uint32_t tableSectors = kTableBytes / sector;
  const uint64_t last = gNvme.sectorCount - 1;
  uint8_t *header = scratch + sector;
  uint8_t *entries = header + sector;
  uint8_t *backup = entries + kTableBytes;
  uint8_t *other = backup + kTableBytes;
  if (scratch[510] != 0x55 || scratch[511] != 0xaa || scratch[450] != 0xee ||
      le32 (scratch + 454) != 1 || le32 (scratch + 458) != (last > UINT32_MAX ? UINT32_MAX : last))
    return false;
  for (unsigned i = 462; i < 510; ++i) if (scratch[i]) return false;
  if (memcmp (header, "EFI PART", 8) || le32 (header + 8) != 0x10000 || le32 (header + 12) != 92 ||
      rootCrc32 (header, 92, true) != le32 (header + 16) || le32 (header + 20) ||
      le64 (header + 24) != 1 || le64 (header + 32) != last ||
      le64 (header + 40) != kEfiFirst * scale ||
      le64 (header + 48) != (logFirst () + kLogBlocks) * scale - 1 ||
      memcmp (header + 56, diskId, sizeof (diskId)) || le64 (header + 72) != 2 ||
      le32 (header + 80) != 128 || le32 (header + 84) != 128 ||
      rootCrc32 (entries, kTableBytes) != le32 (header + 88) ||
      !matchesEntries (entries, scale, logFirst ())) return false;
  return !memcmp (entries, backup, kTableBytes) && !memcmp (header, other, 16) &&
         rootCrc32 (other, 92, true) == le32 (other + 16) && !le32 (other + 20) &&
         le64 (other + 24) == last && le64 (other + 32) == 1 &&
         !memcmp (header + 40, other + 40, 32) && le64 (other + 72) == last - tableSectors &&
         !memcmp (header + 80, other + 80, 12);
}

// Q8B publishes the backup before the primary. Also check an old primary against a new
// backup after an interrupted upgrade. Both copies fit in permanent DMA scratch space.
static bool mirrorMatches (const uint8_t *header, uint8_t *entries)
{
  if (le32 (header + 80) != 128) return true;
  if (lunBlocks <= 1 + kTableBlocks || le64 (header + 32) != lunBlocks - 1) return false;
  const uint64_t tableLba = lunBlocks - 1 - kTableBlocks;
  uint8_t *backup = entries + kTableBytes;
  if (hostRead4k (0, tableLba, kTableBlocks + 1, backup) != kIOReturnSuccess) return false;
  const uint8_t *other = backup + kTableBytes;
  return !memcmp (entries, backup, kTableBytes) && !memcmp (header, other, 16) && !le32 (other + 20) &&
         le64 (other + 24) == lunBlocks - 1 && le64 (other + 32) == 1 && !memcmp (header + 40, other + 40, 32) &&
         le64 (other + 72) == tableLba && !memcmp (header + 80, other + 80, 12) &&
         rootCrc32 (other, le32 (other + 12), true) == le32 (other + 16);
}
} // namespace qcomMacosV3

#if __has_include(<QcomMacosRecoveryBuild.h>)
#include "QcomMacosRecoveryStorage.h"
#endif

// Validate the LUN 0 GPT before reading SHNGROOT. A damaged split layout must never
// fall back to the legacy partition search. The manifest has its own status below.
static bool findRootPartition (RootLayout *layout, const char **why)
{
  gRootDiagnostic.stage = "GPT header";
  bzero (layout, sizeof (*layout));
  if (!gNvme.active ()) {
    qcomMacosV3::lunBlocks = hostLun0Blocks ();
    if (qcomMacosV3::lunBlocks < 3) {
      *why = "UFS LUN 0 capacity or block size";
      return false;
    }
  }
#if __has_include(<QcomMacosRecoveryBuild.h>)
  // Bind the old GPT as opaque bytes. EFI publishes the new layout only
  // after Recovery has sealed Data, so use the fixed System window here.
  if (qcomMacosRecovery::boot.attempt) {
    if (!qcomMacosRecovery::prepare (gScratch)) {
      *why = "Recovery transaction, disk identity or original GPT";
      return false;
    }
    layout->qcomMacosV3 = true;
    layout->userdataFirst = qcomMacosV3::kSystemFirst;
    layout->userdataLast = qcomMacosV3::kSystemLast;
    return true;
  }
#endif
  if (gNvme.active ()) {
    if (!qcomMacosV3::readNvmeGpt (gScratch)) {
      *why = "NVMe primary/backup GPT or namespace geometry";
      return false;
    }
    const uint8_t *header = gScratch + gNvme.sectorBytes;
    layout->gptHeaderCrc = le32 (header + 16);
    layout->gptEntriesCrc = le32 (header + 88);
    layout->gptEntriesLba = 2;
    layout->gptEntryCount = 128;
    layout->qcomMacosV3 = true;
    layout->userdataFirst = qcomMacosV3::kSystemFirst;
    layout->userdataLast = qcomMacosV3::kSystemLast;
    return true;
  }
  if (hostRead4k (0, 1, 1, gScratch) != kIOReturnSuccess) {
    *why = "GPT header read";
    return false;
  }
  if (le32 (gScratch) != 0x20494645U || le32 (gScratch + 4) != 0x54524150U || le32 (gScratch + 84) != 128) {
    *why = "GPT header";
    return false;
  }
  uint32_t headerBytes = le32 (gScratch + 12);
  if (le32 (gScratch + 8) != 0x00010000 || headerBytes < 92 || headerBytes > 4096 ||
      le32 (gScratch + 20) || le64 (gScratch + 24) != 1 ||
      rootCrc32 (gScratch, headerBytes, true) != le32 (gScratch + 16)) {
    *why = "GPT header CRC/revision";
    return false;
  }
  uint64_t backup = le64 (gScratch + 32), first = le64 (gScratch + 40), last = le64 (gScratch + 48);
  uint32_t entriesCrc = le32 (gScratch + 88);
  uint64_t entriesLba = le64 (gScratch + 72);
  uint32_t count = le32 (gScratch + 80);
  layout->gptHeaderCrc = le32 (gScratch + 16);
  layout->gptEntriesCrc = entriesCrc;
  layout->gptEntriesLba = entriesLba;
  layout->gptEntryCount = count;
  if (entriesLba < 2 || entriesLba > 64 || !count || count > 128) {
    *why = "GPT geometry";
    return false;
  }
  uint32_t blocks = (count * 128 + 4095) / 4096;
  // This path uses READ(10), so reject geometry beyond its actual LBA range.
  if (first < entriesLba + blocks || last < first || backup <= last || backup >= qcomMacosV3::lunBlocks ||
      backup - last <= blocks) {
    *why = "GPT usable range";
    return false;
  }
  uint8_t primary[92];
  memcpy (primary, gScratch, sizeof (primary));
  gRootDiagnostic.stage = "GPT entries";
  if (hostRead4k (0, entriesLba, blocks, gScratch) != kIOReturnSuccess) {
    *why = "GPT entries read";
    return false;
  }
  if (rootCrc32 (gScratch, count * 128) != entriesCrc) {
    *why = "GPT entries CRC";
    return false;
  }
  bool found = false, split = false;
  for (uint32_t index = 0; index < count; index++) {
    const uint8_t *entry = gScratch + index * 128;
    if (qcomMacosV3::hasRole (entry)) split = true;
    if (!rootEntryUsed (entry)) continue;
    uint64_t entryFirst = le64 (entry + 32), entryLast = le64 (entry + 40);
    if (entryFirst < first || entryLast < entryFirst || entryLast > last) {
      *why = "GPT partition bounds";
      return false;
    }
    for (uint32_t prior = 0; prior < index; ++prior) {
      const uint8_t *other = gScratch + prior * 128;
      if (rootEntryUsed (other) && entryFirst <= le64 (other + 40) && le64 (other + 32) <= entryLast) {
        *why = "GPT partition overlap";
        return false;
      }
    }
    if (rootEntryNamed (entry, "userdata")) {
      if (found) {
        *why = "duplicate userdata partition";
        return false;
      }
      layout->userdataFirst = le64 (entry + 32);
      layout->userdataLast = le64 (entry + 40);
      found = true;
    }
  }
  if (split) {
    if (found || !qcomMacosV3::matches (primary, gScratch)) {
      *why = "incomplete or mixed Q8B GPT";
      return false;
    }
    layout->qcomMacosV3 = true;
    layout->userdataFirst = qcomMacosV3::kSystemFirst;
    layout->userdataLast = qcomMacosV3::kSystemLast;
  } else if (!found) {
    *why = "no userdata partition";
    return false;
  }
  if (!qcomMacosV3::mirrorMatches (primary, gScratch)) {
    *why = "Q8B backup GPT mismatch";
    return false;
  }
  return true;
}

static bool findRootLayout (RootLayout *layout, const char **why)
{
  if (!findRootPartition (layout, why)) return false;
  gRootDiagnostic.first = layout->userdataFirst;
  gRootDiagnostic.last = layout->userdataLast;
  gRootDiagnostic.stage = "root manifest";
  // First block of the partition: manifest if the root image was flashed, ext4 otherwise.
  if (hostRead4k (0, layout->userdataFirst, 1, gScratch) != kIOReturnSuccess) {
    *why = "userdata first block read";
    return false;
  }
  layout->magic0 = le32 (gScratch);
  layout->magic1 = le32 (gScratch + 4);
  layout->ext4Magic = uint32_t (gScratch[1080]) | (uint32_t (gScratch[1081]) << 8);
  layout->ext4Blocks = le32 (gScratch + 1028);
  layout->manifestStatus = 1;
  if (layout->magic0 == 0x474e4853U && layout->magic1 == 0x544f4f52U) {        // "SHNGROOT"
    uint32_t version = le32 (gScratch + 8), n = le32 (gScratch + 12);
    uint64_t imageBytes = le64 (gScratch + 16);
    layout->manifestStatus = 2;
    // Version 1 holds windows only. Version 2 adds data objects (flags 3, 4096-byte blocks), which are read
    // by the kernel and never published as block devices; a version 1 parser refuses such a manifest.
    if ((version == 1 && !layout->qcomMacosV3 && n && n <= 4) || (version == 2 && n && n <= 8)) {
      SHA256_CTX context;
      uint8_t digest[32];
      SHA256_Init (&context);
      SHA256_Update (&context, gScratch, 4064);
      SHA256_Final (digest, &context);
      layout->manifestStatus = 3;
      if (memcmp (digest, gScratch + 4064, 32) == 0) {
        uint64_t partitionBytes = (layout->userdataLast - layout->userdataFirst + 1) * 4096ULL;
        layout->manifestStatus = 4;
        bool bounds = imageBytes >= 4096 && !(imageBytes & 4095) && imageBytes <= partitionBytes;
        if (layout->qcomMacosV3 && imageBytes != qcomMacosV3::kRootBlocks * 4096) bounds = false;
        for (uint32_t index = 0; index < n && bounds; index++) {
          const uint8_t *entry = gScratch + 24 + 128 * index;
          uint64_t offset = le64 (entry + 32), size = le64 (entry + 40);
          const bool isWindow = le32 (entry + 48) == 512 && le32 (entry + 52) == 1;
          const bool isObject = version == 2 && le32 (entry + 48) == 4096 && le32 (entry + 52) == 3;
          if ((offset & 4095) || offset < 4096 || (isWindow && (size & 511)) || !size || offset >= imageBytes ||
              size > imageBytes - offset || ((size + 4095) & ~4095ULL) > imageBytes - offset) {
            bounds = false;
            break;
          }
          if ((!isWindow && !isObject) || (isWindow && layout->windows == 4) || (isObject && layout->objects == 4)) {
            layout->manifestStatus = 7; bounds = false; break;
          }
          unsigned length = 0;
          while (length < 32 && entry[length] >= 0x20 && entry[length] <= 0x7e) ++length;
          if (!length || length == 32 || entry[length] != 0) {
            layout->manifestStatus = 5; bounds = false; break;
          }
          for (uint32_t prior = 0; prior < layout->windows + layout->objects; ++prior) {
            const RootWindow &other = prior < layout->windows ? layout->window[prior] : layout->object[prior - layout->windows];
            if (!strcmp (reinterpret_cast<const char *> (entry), other.name)) {
              layout->manifestStatus = 5; bounds = false; break;
            }
            // Include the final sector padding that a physical 4K read fetches.
            if (offset < other.offset + ((other.size + 4095) & ~4095ULL) &&
                other.offset < offset + ((size + 4095) & ~4095ULL)) {
              layout->manifestStatus = 6; bounds = false; break;
            }
          }
          if (!bounds) break;
          RootWindow &slot = isWindow ? layout->window[layout->windows++] : layout->object[layout->objects++];
          memcpy (slot.name, entry, 32);
          slot.name[31] = 0;
          slot.offset = offset;
          slot.size = size;
          memcpy (slot.sha256, entry + 56, 32);
        }
        if (bounds && !layout->windows) {
          layout->manifestStatus = 7;
          bounds = false;
        }
        if (bounds) {
          layout->imageBytes = imageBytes;
          layout->manifestStatus = 0;
        } else {
          layout->windows = layout->objects = 0;
        }
      }
    }
  }
  gRootDiagnostic.magic0 = layout->magic0;
  gRootDiagnostic.magic1 = layout->magic1;
  gRootDiagnostic.manifest = layout->manifestStatus;
  gRootDiagnostic.windows = layout->windows;
  return true;
}
