// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Included after the root/store geometry and the LUN 0 command path in NativeUfs.cpp.
extern "C" unsigned native_ufs_store_gpt_check (void);
extern "C" unsigned long gPhysSize;

namespace {
constexpr uint64_t kSnapshotLunBlocks = 31246336, kSnapshotUserFirst = 23658752;
constexpr uint64_t kSnapshotRootBlocks = 4297728, kSnapshotReserve = 1024 * 256;
constexpr uint64_t kSnapshotBlocks = 427008;

// The last extent lies inside the nominal log reserve, below the actual export and log.
constexpr bool snapshotLayoutValid ()
{
  uint64_t total = 0, previous = kSnapshotUserFirst + kSnapshotRootBlocks + 1024;
  for (const auto &extent : kSnapshotExtents) {
    if (extent.first < previous || extent.first >= extent.end || extent.end > kSnapshotLogFirst) return false;
    if (extent.first < 30983936 && extent.end > 28362415) return false;  // SHNGDATA
    total += extent.end - extent.first;
    previous = extent.end;
  }
  return total == kSnapshotBlocks && kSnapshotUserEnd - kSnapshotReserve == 30983936 &&
         kSnapshotUserEnd - kLogReserveBlocks - kExportBlocks == kSnapshotLogFirst;
}
static_assert (snapshotLayoutValid (), "Q8B snapshot overlaps a protected window or has the wrong capacity");

// Require literal, unique command-line arguments. Numeric boot-arg parsing alone accepts
// duplicate keys, alternate bases and values truncated to the destination integer width.
static bool snapshotArguments (const char *args, unsigned mode)
{
  if (!args || (mode != kSnapshotSave && mode != kSnapshotRestore)) return false;
  struct Argument { const char *name, *value; bool required; };
  const Argument rules[] = {
    { "q8s", mode == kSnapshotSave ? "1" : "2", true },
    { "q8b-ram", "1", true }, { "data-persist", "0", true }, { "vm_compressor", "2", true },
    { "q8b-login-trace", "1", true }, { "log-reserve", "1024", true }, { "lab", "1", false },
    { "data-reset", nullptr, false }, { "data-init-empty", nullptr, false }, { "data-fua", nullptr, false }
  };
  for (const auto &rule : rules) {
    const size_t key = strlen (rule.name);
    bool seen = false;
    for (const char *p = args; *p;) {
      while (*p == ' ' || *p == '\t') ++p;
      const char *word = p;
      while (*p && *p != ' ' && *p != '\t') ++p;
      const size_t length = p - word;
      if (length < key || memcmp (word, rule.name, key) || (length > key && word[key] != '=')) continue;
      if (seen || !rule.value || length != key + 1 + strlen (rule.value) ||
          memcmp (word + key + 1, rule.value, length - key - 1)) return false;
      seen = true;
    }
    if (rule.required && !seen) return false;
  }
  return true;
}

// READ CAPACITY(10) on a pooled slot. Root reads and BootLog may already be in flight.
static bool q8bLun0CapacityMatches (uint64_t blocks)
{
  bool pooled;
  const UfsSlot slot = hostSlotTake (&pooled);
  const uint8_t cdb[10] = { 0x25 };
  uint32_t scsi = 0;
  IOReturn status;
  for (unsigned attempt = 0;; ++attempt) {
    status = hostScsiDir (slot, 0, cdb, sizeof (cdb), 2, 8, 10000000, &scsi);
    if (!hostRetryable (status, scsi, attempt)) break;
  }
  const bool ok = status == kIOReturnSuccess && loadBe32 (slot.data) == blocks - 1 &&
                  loadBe32 (slot.data + 4) == 4096;
  hostSlotGive (slot, pooled);
  return ok;
}

// Validate the entire logical request before issuing the first command. Each command is
// bounded by both the 1 MiB transfer limit and the end of one measured extent.
template <class Byte, class Transfer>
static int snapshotTransfer (uint64_t rel, uint32_t blocks, Byte *buffer, Transfer transfer)
{
  if (!buffer || !blocks || rel >= kSnapshotBlocks || blocks > kSnapshotBlocks - rel ||
      reinterpret_cast<uintptr_t> (buffer) > UINTPTR_MAX - uint64_t (blocks) * 4096) return 0;
  for (const auto &extent : kSnapshotExtents) {
    const uint64_t length = extent.end - extent.first;
    if (rel >= length) {
      rel -= length;
      continue;
    }
    uint64_t lba = extent.first + rel;
    while (lba < extent.end) {
      uint32_t chunk = blocks > kXferMax / 4096 ? kXferMax / 4096 : blocks;
      if (chunk > extent.end - lba) chunk = static_cast<uint32_t> (extent.end - lba);
      if (gHostPanic || transfer (lba, chunk, buffer) != kIOReturnSuccess) return 0;
      blocks -= chunk;
      if (!blocks) return 1;
      buffer += chunk * 4096;
      lba += chunk;
    }
    rel = 0;
  }
  return 0;
}
}

extern "C" int q8b_snapshot_open (unsigned mode)
{
  if (!gHost.ready || gHost.poisoned || gHostPanic || hostSnapshotMode () ||
      !__atomic_load_n (&gStoreGeometry.valid, __ATOMIC_ACQUIRE) ||
      gStoreGeometry.first != kSnapshotUserFirst || gStoreGeometry.last != kSnapshotUserEnd - 1 ||
      gStoreGeometry.imageBytes != kSnapshotRootBlocks * 4096 || gPhysSize != (12256ULL << 20) ||
      !snapshotArguments (PE_boot_args (), mode) || storeMode () || gStoreRegionBlocks ||
      reserveBlocks () != kSnapshotReserve || !q8bLun0CapacityMatches (kSnapshotLunBlocks) || native_ufs_store_gpt_check ()) return 0;

  // Publish once, after the last fallible check. Restore owns the same extents read-only.
  IOLockLock (gSlotLock);
  const bool ok = gHost.ready && !gHost.poisoned && !gHostPanic && !hostSnapshotMode () && !gStoreOpen &&
                  (!gLogOpen || hostSnapshotLogMatches (gLogFirst, gLogBlocks));
  if (ok) __atomic_store_n (&gSnapshotMode, mode, __ATOMIC_RELEASE);
  IOLockUnlock (gSlotLock);
  return ok;
}

extern "C" int q8b_snapshot_read (uint64_t rel, uint32_t blocks, void *dst)
{
  if (!hostSnapshotMode ()) return 0;
  return snapshotTransfer (rel, blocks, static_cast<uint8_t *> (dst),
                           [] (uint64_t lba, uint32_t count, void *out) { return hostRead4k (0, lba, count, out); });
}

extern "C" int q8b_snapshot_write (uint64_t rel, uint32_t blocks, const void *src, int fua)
{
  if (hostSnapshotMode () != kSnapshotSave || (fua != 0 && fua != 1)) return 0;
  return snapshotTransfer (rel, blocks, static_cast<const uint8_t *> (src),
                           [fua] (uint64_t lba, uint32_t count, const void *in) { return hostWrite4k (0, lba, count, in, fua != 0); });
}

extern "C" int q8b_snapshot_sync (void)
{
  return hostSnapshotMode () == kSnapshotSave && !gHostPanic && hostSyncCache () == kIOReturnSuccess;
}
