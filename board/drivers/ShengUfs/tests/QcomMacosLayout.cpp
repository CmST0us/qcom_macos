// SPDX-License-Identifier: BSD-2-Clause-Patent
// Built by check_qcom_macos_layout.py. The transport uses production CDBs on an in-memory LUN.
#include <array>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>
#include "RootTestDigest.h"
#include "../../../package/QcomMacosRecoveryTransaction.h"

// Select the real mutex overloads from NativeUfsDataHost.h in the command
// layer too. The single-threaded transport harness uses void * stubs.
struct IOLock;
static void IOLockLock (IOLock *);
static void IOLockUnlock (IOLock *);

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#include "RootCommandsBridge.cpp"
#pragma GCC diagnostic pop
#include "../RootLayout.h"
#include "NativeUfsDataHost.h"

extern "C" { unsigned long gPhysSize = 12256UL << 20; }
static uint64_t reserveMiB, persistMode, apfsMode;
static bool snapshot, ram, forceFua;
static const char *PE_boot_args () { return ""; }
static bool PE_parse_boot_argn (const char *key, void *out, size_t bytes)
{
  uint64_t value = 1;
  if (!strcmp (key, "log-reserve")) value = reserveMiB;
  else if (!strcmp (key, "data-persist")) value = persistMode;
  else if (!strcmp (key, "q8b-apfs")) value = apfsMode;
  else if (!strcmp (key, "q8b-ram")) value = ram;
  else if (!strcmp (key, "data-fua")) value = forceFua;
  else if (strcmp (key, "log") && (strcmp (key, "q8s") || !snapshot)) return false;
  assert (bytes == 4 || bytes == 8);
  memcpy (out, &value, bytes);
  return true;
}

#define NATIVE_UFS_SOURCE_API 1
#include "QcomMacosWindows.inc"
#include "../NativeUfsData.h"
#define _Static_assert static_assert
#include "PreviousLog.inc"
#undef _Static_assert

using Page = std::array<uint8_t, 4096>;
static std::array<Page, 10> gpt;
static Page manifest, buffer, nx;
static std::map<uint32_t, Page> medium;
static uint32_t rootLba, lastLba, blockBytes, failLba;
static unsigned writes, commands, syncs;
static bool changeBackup, lastFua, failSync;
static std::atomic<bool> pauseWrite, inWrite;
static std::atomic<bool> pauseBackup, readingBackup;
static std::atomic<bool> pauseFlush, inFlush;
static NativeUfs provider;
static constexpr uint32_t dataFirst = 4430080;
static uint32_t logFirst = 31237888, logEnd = 31246080;
static uint64_t lunSize = 31246336, storeBlocks = 26807808, logicalBytes = 109804781568ULL;

static uint64_t io (unsigned operation, uint64_t address, uint64_t value, void *)
{
  if (operation != 1 || address != 0x58) return 0;
  ++commands;
  const UfsSlot slot = ufsSlot (__builtin_ctz (static_cast<unsigned> (value)) / 2);
  const uint8_t *cmd = slot.ucd;
  assert (cmd[0] == 1 && cmd[2] == 0 && cmd[3] == slot.entry);
  uint8_t *rsp = slot.ucd + kRspOffset;
  rsp[0] = 0x21;
  rsp[3] = cmd[3];
  slot.utrd[8] = 0;
  if (cmd[16] == 0x25) {
    putBe32 (slot.data, lastLba);
    putBe32 (slot.data + 4, blockBytes);
    return 0;
  }
  if (cmd[16] == 0x9e) {
    assert (lastLba == UINT32_MAX && cmd[17] == 0x10 && loadBe32 (cmd + 26) == 32);
    putBe32 (slot.data, 0);
    putBe32 (slot.data + 4, lastLba);
    putBe32 (slot.data + 8, blockBytes);
    return 0;
  }
  if (cmd[16] == 0x35) {
    if (failSync) rsp[7] = 2;
    ++syncs;
    return 0;
  }
  const uint32_t first = loadBe32 (cmd + 18);
  const uint32_t count = (uint32_t (cmd[23]) << 8) | cmd[24];
  assert (count && count <= kDataMax / 4096 && loadBe32 (cmd + 12) == count * 4096);
  if (first == failLba) {
    rsp[7] = 2;
    return 0;
  }
  if (cmd[16] == 0x2a) {
    lastFua = cmd[17] & 8;
    if (pauseWrite) {
      inWrite = true;
      while (pauseWrite) std::this_thread::yield ();
    }
  } else if (changeBackup && first == dataFirst) {
    gpt[9][16] ^= 1;
  }
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t lba = first + i;
    uint8_t *data = slot.data + i * 4096;
    if (cmd[16] == 0x2a) {
      assert (lba >= dataFirst && lba < logEnd);
      memcpy (medium[lba].data (), data, 4096);
      ++writes;
    } else {
      assert (cmd[16] == 0x28);
      const Page *page;
      if (lba >= 1 && lba <= 5) page = &gpt[lba - 1];
      else if (lba >= lastLba - 4 && lba <= lastLba) page = &gpt[5 + (lba - (lastLba - 4))];
      else if (lba == rootLba) page = &manifest;
      else {
        assert (lba >= dataFirst - 1 && lba < logEnd);
        page = &medium[lba];
      }
      memcpy (data, page->data (), 4096);
    }
  }
  return 0;
}

static void reset ()
{
  static IOLock slots;
  ufs_test_reset (io, 0x80000000);
  gNvme = {};
  gSlotLock = &slots;
  gStoreGeometry = {};
  gStoreRegionFirst = gStoreRegionBlocks = gLogRegionFirst = gLogRegionBlocks = 0;
  lastLba = static_cast<uint32_t> (lunSize - 1);
  blockBytes = 4096;
  failLba = UINT32_MAX;
  writes = commands = syncs = 0;
  snapshot = ram = forceFua = changeBackup = lastFua = failSync = false;
  inWrite = pauseWrite = false;
  readingBackup = pauseBackup = inFlush = pauseFlush = false;
  native_data_persist_state = 0;
  native_data_persist_header = 9;
  native_data_persist_gpt = native_data_persist_gpt_after = 0xff;
  native_data_persist_first_lba = native_data_persist_pages = 0;
  native_data_persist_loaded = native_data_persist_writes = 0;
  native_data_persist_syncs = native_data_persist_errors = 0;
  assert (!native_qcom_macos_apfs_active ());
  medium.clear ();
}

static void makeManifest (uint64_t bytes = 4297728ULL * 4096, uint32_t version = 2)
{
  manifest.fill (0);
  memcpy (manifest.data (), "SHNGROOT", 8);
  memcpy (&manifest[8], &version, 4);
  manifest[12] = 2;
  memcpy (&manifest[16], &bytes, 8);
  for (unsigned i = 0; i < 2; ++i) {
    uint8_t *entry = &manifest[24 + i * 128];
    strcpy (reinterpret_cast<char *> (entry), i ? "SystemOS" : "OS");
    uint64_t offset = i ? bytes - 4096 : 4096;
    memcpy (entry + 32, &offset, 8);
    entry[41] = 16; // size 4096
    entry[49] = 2;  // block size 512
    entry[52] = 1;
  }
  SHA256 (manifest.data (), 4064, &manifest[4064]);
}

static void testRoot (RootLayout &layout)
{
  const char *why = nullptr;
  for (uint32_t lba : {1U, 2U, lastLba - 4, rootLba}) {
    failLba = lba;
    assert (!findRootLayout (&layout, &why));
  }
  failLba = UINT32_MAX;
  makeManifest (4297728ULL * 4096, 1);
  assert (findRootLayout (&layout, &why) && layout.manifestStatus == 2 && !layout.windows);
  for (uint64_t blocks : {4297727ULL, 4297729ULL, 4298752ULL}) {
    makeManifest (blocks * 4096);
    assert (findRootLayout (&layout, &why) && layout.manifestStatus == 4 && !layout.windows);
  }
  makeManifest ();
  assert (findRootLayout (&layout, &why) && !layout.manifestStatus && layout.qcomMacosV3);
  assert (layout.userdataFirst == 131328 && layout.userdataLast == dataFirst - 1);
  assert (layout.windows == 2 && layout.window[1].offset + 4096 == 4297728ULL * 4096);
  --lastLba;
  assert (!prepareStoreGeometry (layout, &why));
  RootLayout stale;
  assert (!findRootLayout (&stale, &why) && !stale.windows && !writes);
  ++lastLba;
  blockBytes = 512;
  assert (!prepareStoreGeometry (layout, &why));
  assert (!findRootLayout (&layout, &why));
  blockBytes = 4096;
  assert (findRootLayout (&layout, &why) && qcomMacosV3::lunBlocks == lunSize);
  assert (qcomMacosV3::logFirst () == logFirst && qcomMacosV3::dataBlocks () == storeBlocks);
  assert (!gStoreGeometry.valid && !writes);
}

static void publish (const RootLayout &layout)
{
  const char *why = nullptr;
  assert (prepareStoreGeometry (layout, &why));
  assert (!native_ufs_log_read (0, 1, buffer.data ()));
  assert (!native_ufs_log_open (nullptr, nullptr, &why) && !strcmp (why, "no root layout"));
  assert (!native_ufs_store_open (storeBlocks, nullptr, nullptr));
  __atomic_store_n (&gStoreGeometry.valid, true, __ATOMIC_RELEASE);
  assert (native_ufs_store_gpt_check () == 0);
}

static void refuseData ()
{
  NativeUfsData disk;
  const unsigned errors = native_data_persist_errors;
  assert (!disk.start (&provider) && !native_qcom_macos_apfs_active ());
  assert (native_data_persist_state == 4 && native_data_persist_errors == errors + 1);
  assert (!gStoreOpen && !gStoreRegionBlocks && !writes && !syncs);
  assert (!native_ufs_store_open (storeBlocks, nullptr, nullptr));
  disk.free ();
}

static void testAdmission (const RootLayout &layout)
{
  reset ();
  publish (layout);
  medium[dataFirst] = nx;
  failLba = dataFirst - 1;
  refuseData ();
  failLba = UINT32_MAX;
  memcpy (medium[dataFirst - 1].data (), QCOM_MACOS_RECOVERY_MAGIC, 8);
  refuseData ();
  medium[dataFirst - 1].fill (0xff);
  failLba = dataFirst;
  refuseData ();
  failLba = UINT32_MAX;
  snapshot = true;
  refuseData ();
  assert (!qcom_macos_snapshot_open (1));
  snapshot = false;
  ram = true;
  refuseData ();
  ram = false;
  changeBackup = true;
  refuseData ();
  assert (native_data_persist_gpt == 0 && native_data_persist_gpt_after != 0);
  gpt[9][16] ^= 1;
  changeBackup = false;
  for (unsigned copy : {0U, 1U, 5U, 9U}) {
    gpt[copy][16] ^= 1;
    assert (native_ufs_store_gpt_check () != 0);
    refuseData ();
    assert (!native_ufs_log_open (nullptr, nullptr, nullptr));
    gpt[copy][16] ^= 1;
  }
  NativeUfsData unpublished;
  unpublished.publish = false;
  assert (!unpublished.start (&provider) && !native_qcom_macos_apfs_active ());
  assert (native_data_persist_state == 4 && !gStoreOpen && !gStoreRegionBlocks);
  assert (!native_ufs_store_write (0, 1, buffer.data ()) && !writes);
  unpublished.free ();
}

static void testVolume (NativeUfsData &disk)
{
  IOService container, otherDisk, foreign, volume, sibling;
  container.parent = &disk;
  container.type = "AppleAPFSContainer";
  otherDisk.type = "IOBlockStorageDevice";
  volume.parent = &container;
  volume.type = "AppleAPFSVolume";
  volume.media = true;
  volume.properties[kIOMediaWritableKey] = kOSBooleanTrue;
  // A cross-linked System volume can also appear among the descendants.
  foreign = volume;
  foreign.parent = &otherDisk;
  sibling = volume;
  sibling.properties[kIOMediaWritableKey] = kOSBooleanFalse;
  disk.descendants = { &container, &foreign, &sibling };
  dev_t dev;
  char path[64];
  uint64_t bytes;
  auto missing = [&] (size_t size = 64) {
    dev = 0;
    bytes = 1;
    path[0] = 'x';
    assert (!native_qcom_macos_apfs_volume (&dev, path, size, &bytes));
    assert (dev == NODEV && !bytes && !path[0]);
  };
  missing ();
  disk.descendants.push_back (&volume);
  missing (); // BSD client has not attached yet.
  OSNumber mjr, mnr;
  OSString name;
  mjr.value = 6;
  mnr.value = 123;
  name.value = "disk9s2";
  volume.properties[kIOBSDNameKey] = &name;
  volume.properties[kIOBSDMajorKey] = &mjr;
  volume.properties[kIOBSDMinorKey] = &mnr;
  assert (native_qcom_macos_apfs_volume (&dev, path, sizeof ("/dev/disk9s2"), &bytes));
  assert (dev == makedev (6, 123) && !strcmp (path, "/dev/disk9s2") && bytes == logicalBytes);
  missing (sizeof ("/dev/disk9s2") - 1);
  sibling.properties[kIOMediaWritableKey] = kOSBooleanTrue;
  missing (); // Two writable volumes, even before the second BSD name appears.
  sibling.inactive = true;
  volume.media = false;
  missing ();
  volume.media = true;
  volume.type = "AppleAPFSContainer";
  missing ();
  volume.type = "AppleAPFSVolume";
  volume.properties[kIOMediaWritableKey] = kOSBooleanFalse;
  missing ();
  volume.properties[kIOMediaWritableKey] = kOSBooleanTrue;
  name.value = "disk/../x";
  missing ();
  name.value = "disk9ss";
  missing ();
  name.value = "disk2s11";
  mjr.value = 256;
  missing ();
  mjr.value = 6;
  mnr.value = 0x1000000;
  missing ();
  mnr.value = 42;
  auto *iterator = IORegistryIterator::iterateOver (&disk, 0, 0);
  iterator->valid = false;
  missing ();
  iterator->valid = true;
  disk.quiet = kIOReturnTimeout;
  missing ();
  disk.quiet = kIOReturnSuccess;
  assert (native_qcom_macos_apfs_volume (&dev, path, sizeof path, &bytes));
  assert (dev == makedev (6, 42) && !strcmp (path, "/dev/disk2s11") && bytes == logicalBytes);
  disk.descendants.clear ();
}

struct Completion {
  unsigned calls = 0;
  IOReturn status = kIOReturnError;
  uint64_t bytes = 0;
  static void complete (void *target, void *, IOReturn result, uint64_t done) {
    auto *self = static_cast<Completion *> (target);
    ++self->calls;
    self->status = result;
    self->bytes = done;
  }
  IOStorageCompletion callback () { return {this, complete, nullptr}; }
};

static void testDirectIO (NativeUfsData &disk)
{
  UInt64 value;
  bool flag;
  assert (!disk.reportBlockSize (&value) && value == 4096);
  assert (!disk.reportMaxValidBlock (&value) && value == storeBlocks - 1);
  assert (!disk.reportMediaState (&flag, nullptr) && flag);
  assert (!disk.reportWriteProtection (&flag) && !flag);
  assert (!disk.getWriteCacheState (&flag) && flag == !forceFua);

  Completion result;
  IOStorageCompletion completion = result.callback ();
  IOMemoryDescriptor descriptor;
  descriptor.data.resize (33 * 4096);
  IOStorageAttributes attributes = {};
  auto request = [&] (uint64_t block, uint64_t count, IOReturn status, uint64_t done) {
    result = {};
    assert (disk.doAsyncReadWrite (&descriptor, block, count, &attributes, &completion) == kIOReturnSuccess);
    assert (result.calls == 1 && result.status == status && result.bytes == done);
  };
  request (0, 1, kIOReturnSuccess, 4096);
  assert (!memcmp (descriptor.data.data (), nx.data (), 4096));
  assert (!writes && native_data_persist_loaded == 1);
  const unsigned before = commands;
  for (unsigned direction : {kIODirectionIn, kIODirectionOut}) {
    descriptor.direction = direction;
    for (uint64_t block : {storeBlocks - 1, storeBlocks, UINT64_MAX}) {
      assert (disk.doAsyncReadWrite (&descriptor, block, 2, nullptr, &completion) == kIOReturnBadArgument);
      assert (disk.doSynchronize (block, 2, 0) == kIOReturnBadArgument);
    }
    for (uint64_t count : std::array<uint64_t, 3>{0, 34, UINT64_MAX})
      assert (disk.doAsyncReadWrite (&descriptor, 0, count, nullptr, &completion) == kIOReturnBadArgument);
  }
  descriptor.direction = 0;
  assert (disk.doAsyncReadWrite (&descriptor, 0, 1, nullptr, &completion) == kIOReturnBadArgument);
  assert (result.calls == 1 && commands == before);
  descriptor.direction = kIODirectionOut;
  request (0, 1, kIOReturnSuccess, 4096);
  assert (medium.at (dataFirst) == nx && writes == 1 && lastFua == forceFua);
  attributes.options = kIOStorageOptionForceUnitAccess;
  descriptor.data.assign (33 * 4096, 0xa5);
  descriptor.data.back () = 0x74;
  request (storeBlocks - 33, 33, kIOReturnSuccess, 33 * 4096);
  assert (lastFua && writes == 34 && native_data_persist_writes == 34 && !medium.count (logFirst));
  assert (medium.at (logFirst - 33).front () == 0xa5 && medium.at (logFirst - 1).back () == 0x74);
  assert (!disk.doSynchronize (0, 0, 0) && syncs == 1 && native_data_persist_syncs == 1);
  descriptor.direction = kIODirectionIn;
  descriptor.data.assign (33 * 4096, 0);
  request (storeBlocks - 33, 33, kIOReturnSuccess, 33 * 4096);
  assert (descriptor.data.front () == 0xa5 && descriptor.data.back () == 0x74);

  // A synchronize cannot reach the transport until the pending write completes.
  descriptor.direction = kIODirectionOut;
  attributes.options = 0;
  pauseWrite = true;
  std::thread writer ([&] { request (2, 1, kIOReturnSuccess, 4096); });
  while (!inWrite) std::this_thread::yield ();
  std::thread flusher ([] { assert (native_qcom_macos_apfs_sync ()); });
  while (!sleepers) std::this_thread::yield ();
  assert (syncs == 1);
  pauseWrite = false;
  writer.join ();
  flusher.join ();
  assert (syncs == 2 && !native_data_persist_errors && native_data_persist_state == 2);

  failLba = dataFirst + 32;
  request (0, 33, kIOReturnIOError, 32 * 4096);
  assert (native_data_persist_errors == 1 && native_data_persist_state == 5);
  descriptor.direction = kIODirectionIn;
  request (32, 1, kIOReturnIOError, 0);
  failLba = UINT32_MAX;
  descriptor.shortCopy = true;
  request (1, 1, kIOReturnIOError, 0);
  const unsigned prior = writes;
  descriptor.direction = kIODirectionOut;
  request (1, 1, kIOReturnIOError, 0);
  assert (writes == prior && native_data_persist_errors == 4);
  failSync = true;
  assert (disk.doSynchronizeCache () == kIOReturnIOError && native_data_persist_errors == 5);
  failSync = false;
  assert (native_data_persist_syncs == 2 && native_data_persist_state == 5);
}

static void testPreviousLog (uint64_t first)
{
  constexpr uint32_t blocks = qcomMacosV3::kLogBlocks;
  assert (!native_ufs_log_read (0, 0, buffer.data ()));
  assert (!native_ufs_log_read (0, 1, nullptr));
  assert (!native_ufs_log_read (UINT64_MAX, 1, buffer.data ()));
  assert (!native_ufs_log_read (blocks - 1, 2, buffer.data ()));
  assert (!native_ufs_log_read (blocks, 1, buffer.data ()));

  boot_log_header old = {};
  memcpy (old.magic, "SHLOG001", 8);
  old.version = 5;
  old.first_lba = first;
  old.window_blocks = blocks;
  old.msg_first = LogMsgFirst;
  old.msg_blocks = LogMsgBlocks;
  old.slot_first = LogSlotFirst;
  old.slot_blocks = LogSlotBlocks;
  old.slot_count = (blocks - LogSlotFirst) / LogSlotBlocks;
  old.slots_written = old.slot_count + 2;
  memcpy (medium[first].data (), &old, sizeof old);
  medium[first + LogSlotFirst - 1].back () = 0x31;
  medium[first + LogSlotFirst + LogSlotBlocks].front () = 0x42;
  medium[first + blocks - 1].back () = 0x53;

  uint32_t bytes = 0;
  auto copy = [&] (uint64_t base) {
    return prev_log_copy (base, blocks, native_ufs_log_read, prev_alloc, prev_release, &bytes);
  };
  assert (!copy (first + 1));
  failLba = first;
  assert (!copy (first));
  failLba = first + LogSlotFirst + LogSlotBlocks;
  assert (!copy (first) && !bytes);
  failLba = UINT32_MAX;
  uint8_t *saved = copy (first);
  assert (saved && bytes > PrevPrefix && !memcmp (saved, "SHPREV01", 8));
  const auto *prefix = reinterpret_cast<const prev_log_prefix *> (saved);
  assert (prefix->extents == PrevSlots + 2 && prefix->window_blocks == blocks);
  assert (prefix->extent[PrevSlots][0] == LogSlotFirst + LogSlotBlocks);
  assert (saved[PrevPrefix + LogSlotFirst * LogBlock - 1] == 0x31);
  assert (saved[PrevPrefix + (LogSlotFirst + (PrevSlots - 1) * LogSlotBlocks) * LogBlock] == 0x42);
  assert (saved[bytes - 1] == 0x53);
  prev_release (saved, bytes);
}

static void testSplit (const RootLayout &layout, bool logFirstOpen)
{
  reset ();
  medium[dataFirst] = nx;
  forceFua = logFirstOpen;
  publish (layout);
  NativeUfsData disk;
  uint64_t first = 0, length = 0;
  assert (!gStoreOpen && !gLogOpen && !first && !writes);
  for (bool log : {logFirstOpen, !logFirstOpen}) {
    if (log) {
      assert (native_ufs_log_open (&first, &length, nullptr));
      assert (first == logFirst && length == 8192 && gLogFirst == logFirst && gLogBlocks == length);
      assert (!native_ufs_log_open (nullptr, nullptr, nullptr));
      if (logFirstOpen) assert (!hostInWindow (logFirst - 1, 1));
    } else {
      for (uint64_t n : std::array<uint64_t, 6>{0, 2621521, storeBlocks - 1, storeBlocks, storeBlocks + 1, UINT64_MAX})
        assert (!native_ufs_store_open (n, nullptr, nullptr) && !gStoreOpen);
      assert (disk.start (&provider) && native_qcom_macos_apfs_active ());
      assert (native_qcom_macos_nvme_data_size_valid (logicalBytes));
      assert (!native_qcom_macos_nvme_data_size_valid (logicalBytes - 1));
      assert (!native_qcom_macos_nvme_data_size_valid (logicalBytes + 4096));
      assert (gStoreFirst == dataFirst && gStoreBlocks == storeBlocks);
      assert (native_data_persist_state == 2 && native_data_persist_header == 0 && !native_data_persist_errors);
      assert (native_data_persist_first_lba == dataFirst && native_data_persist_pages == storeBlocks);
      assert (!native_data_persist_gpt && !native_data_persist_gpt_after);
      assert (!native_ufs_store_open (storeBlocks, nullptr, nullptr));
      if (!logFirstOpen) assert (!hostInWindow (logFirst, 1));
    }
  }
  assert (!writes && !native_ufs_export_blocks ());
  unsigned before = commands;
  assert (!native_ufs_export_write (0, 1, buffer.data ()));
  assert (!native_ufs_export_write (65535, 1, buffer.data ()));
  assert (!native_ufs_log_write (8191, 2, buffer.data ()));
  assert (!native_ufs_store_write (storeBlocks - 1, 2, buffer.data ()));
  assert (!native_ufs_store_write_cached (storeBlocks, 1, buffer.data ()));
  assert (!native_ufs_store_read (UINT64_MAX, 1, buffer.data ()));
  NativeUfsStoreRun runs[] = {{1, 1, buffer.data ()}, {storeBlocks, 1, buffer.data ()}};
  assert (!native_ufs_store_readv (runs, 2));
  for (uint32_t lba : {0U, 255U, 256U, 131328U, dataFirst - 1, logEnd, lastLba})
    assert (!hostInWindow (lba, 1));
  assert (!hostInWindow (logFirst - 1, 2) && !hostInWindow (logEnd - 1, 2));
  assert (commands == before);
  testVolume (disk);
  testDirectIO (disk);
  testPreviousLog (first);
  assert (native_ufs_log_write (0, 1, buffer.data ()) && native_ufs_log_write (8191, 1, buffer.data ()));
  assert (native_ufs_log_sync () && medium.count (logFirst) && medium.count (logEnd - 1));
  assert (!native_ufs_store_gpt_check ());
  disk.stop (&provider);
  assert (!native_qcom_macos_apfs_active () && !native_qcom_macos_apfs_sync () && disk.doSynchronizeCache () == kIOReturnNotReady);
  assert (!native_qcom_macos_nvme_data_size_valid (logicalBytes));
  assert (!gStoreOpen && !hostInWindow (dataFirst, 1) && !native_ufs_store_write (0, 1, buffer.data ()));
  assert (native_ufs_log_write (0, 1, buffer.data ()));
  disk.free ();
}

static void testQueuedLogWrite (bool valid)
{
  // Race a write against the second half of the GPT check.
  const unsigned before = writes;
  readingBackup = false;
  pauseBackup = true;
  std::thread verifier ([&] { assert ((native_ufs_store_gpt_check () == 0) == valid); });
  while (!readingBackup) std::this_thread::yield ();
  std::atomic<bool> finished {false};
  std::thread writer ([&] {
    assert (native_ufs_log_write (0, 1, buffer.data ()) == valid);
    finished = true;
  });
  while (!gStoreGptLock->waiting && !finished) std::this_thread::yield ();
  assert (!finished);
  pauseBackup = false;
  verifier.join ();
  writer.join ();
  assert (writes == before + valid);
}

static void testNvmeShutdown ()
{
  NativeUfsData disk;
  assert (disk.start (&provider) && native_ufs_log_open (nullptr, nullptr, nullptr));
  assert (native_data_persist_state == 2 && !native_data_persist_errors);
  testQueuedLogWrite (true);
  IOMemoryDescriptor data;
  data.direction = kIODirectionOut;
  data.data.assign (4096, 0x71);
  Completion result;
  IOStorageCompletion completion = result.callback ();
  pauseWrite = true;
  std::thread writer ([&] { assert (!disk.doAsyncReadWrite (&data, 2, 1, nullptr, &completion)); });
  while (!inWrite) std::this_thread::yield ();
  std::thread flusher ([] { assert (native_qcom_macos_apfs_sync ()); });
  while (!sleepers) std::this_thread::yield ();
  assert (!syncs);
  pauseWrite = false;
  writer.join ();
  flusher.join ();
  assert (result.calls == 1 && !result.status && result.bytes == 4096 && writes == 2 && syncs == 1);

  // A direct store write queued during the last Flush must observe stop.
  pauseFlush = true;
  std::thread stopper ([&] { disk.stop (&provider); });
  while (!inFlush) std::this_thread::yield ();
  std::thread late ([] { assert (!native_ufs_store_write (2, 1, buffer.data ())); });
  while (!gStoreGptLock->waiting) std::this_thread::yield ();
  pauseFlush = false;
  stopper.join ();
  late.join ();
  disk.free ();
  assert (!gStoreOpen && syncs == 2 && writes == 2 && medium.at (dataFirst + 2).front () == 0x71);
  assert (native_ufs_log_write (0, 1, buffer.data ()));

  // Panic must revoke a waiting log writer even with a healthy GPT.
  IOLockLock (gStoreGptLock);
  std::thread pending ([] { assert (!native_ufs_log_write (0, 1, buffer.data ())); });
  while (!gStoreGptLock->waiting) std::this_thread::yield ();
  assert (!native_ufs_log_panic ());
  IOLockUnlock (gStoreGptLock);
  pending.join ();
  assert (!native_ufs_log_read (0, 1, buffer.data ()) && writes == 3 && !commands);
}

// Exercise the same IOBlockStorageDevice and write windows with a namespace
// whose GPT headers may be unaligned relative to the APFS block size.
static void testNvme ()
{
  uint64_t geometry[3];
  assert (fread (geometry, sizeof geometry, 1, stdin) == 1);
  const auto sector = static_cast<uint32_t> (geometry[0]);
  const auto sectors = geometry[1], pages = geometry[2];
  static std::vector<uint8_t> head, tail;
  head.resize (16384 + 2 * sector);
  tail.resize (16384 + sector);
  assert (fread (head.data (), head.size (), 1, stdin) == 1);
  assert (fread (tail.data (), tail.size (), 1, stdin) == 1);
  assert (fread (nx.data (), sizeof nx, 1, stdin) == 1);
  gHost.ready = false;
  gNvme = {
    sector, 2, sectors,
    [] (uint64_t lba, uint32_t count, void *out) {
      const auto &part = lba ? tail : head;
      assert ((!lba || lba + count == gNvme.sectorCount) && count * gNvme.sectorBytes == part.size ());
      if (lba && pauseBackup) {
        readingBackup = true;
        while (pauseBackup) std::this_thread::yield ();
      }
      memcpy (out, part.data (), part.size ());
      return true;
    },
    [] (uint64_t lba, uint32_t count, void *out) {
      assert (((lba == rootLba || lba == dataFirst - 1) && count == 1) ||
              (count && lba >= dataFirst && lba + count <= qcomMacosV3::logFirst () + qcomMacosV3::kLogBlocks));
      for (uint32_t i = 0; i < count; ++i) {
        if (lba + i == failLba) return false;
        const Page &page = lba == rootLba ? manifest : medium[lba + i];
        memcpy (static_cast<uint8_t *> (out) + i * page.size (), page.data (), page.size ());
      }
      return true;
    },
    [] (uint64_t lba, uint32_t count, const void *in) {
      assert (count && count <= gNvme.commandBlocks && lba >= dataFirst && lba + count <= qcomMacosV3::logFirst () + 8192);
      if (lba == failLba) return false;
      if (pauseWrite) {
        inWrite = true;
        while (pauseWrite) std::this_thread::yield ();
      }
      for (unsigned i = 0; i < count; ++i)
        memcpy (medium[lba + i].data (), static_cast<const uint8_t *> (in) + i * 4096, 4096);
      writes += count;
      return true;
    },
    [] () {
      if (pauseFlush) {
        inFlush = true;
        while (pauseFlush) std::this_thread::yield ();
      }
      ++syncs;
      return !failSync;
    },
    [] (uint64_t lba, uint32_t count, void *out) {
      assert (lba >= qcomMacosV3::logFirst () && lba + count <= qcomMacosV3::logFirst () + qcomMacosV3::kLogBlocks);
      return gNvme.read4k (lba, count, out);
    }
  };
  apfsMode = 1;
  forceFua = true;
  const char *why = nullptr;
  RootLayout layout;
  for (auto *copy : {&head, &tail}) {
    const size_t offset = copy == &head ? 2 * sector : 0;
    (*copy)[offset] ^= 1;
    assert (!findRootLayout (&layout, &why) && !writes && !layout.windows);
    (*copy)[offset] ^= 1;
  }
  assert (findRootLayout (&layout, &why) && layout.manifestStatus == 0 && layout.qcomMacosV3);
  assert (qcomMacosV3::dataBlocks () == pages && qcomMacosV3::logFirst () == dataFirst + pages);
  publish (layout);
  medium[dataFirst] = {};
  refuseData ();
  const auto transport = gNvme;
  auto freshBoot = [&] {
    reset ();
    gHost.ready = false;
    gNvme = transport;
    publish (layout);
    medium[dataFirst] = nx;
  };
  freshBoot ();
  testNvmeShutdown ();
  freshBoot ();
  failLba = dataFirst - 1;
  refuseData ();
  freshBoot ();
  memcpy (medium[dataFirst - 1].data (), "Q8BREC01", 8);
  refuseData ();
  freshBoot ();
  medium[dataFirst - 1].fill (0xff);  // Older installers left unrelated bytes here.
  NativeUfsData disk;
  assert (disk.start (&provider) && native_qcom_macos_apfs_active ());
  bool cached = true;
  assert (!disk.getWriteCacheState (&cached) && !cached);
  bool protectedMedia = true;
  assert (!disk.reportWriteProtection (&protectedMedia) && !protectedMedia);
  UInt64 last = 0;
  assert (!disk.reportMaxValidBlock (&last) && last == pages - 1);
  assert (native_qcom_macos_nvme_data_size_valid (pages * 4096));
  assert (!native_qcom_macos_nvme_data_size_valid (pages * 4096 - 1));
  assert (!native_qcom_macos_nvme_data_size_valid ((pages - 1) * 4096));
  uint64_t start = 0, size = 0;
  assert (native_ufs_log_open (&start, &size, &why) && start == dataFirst + pages && size == 8192);
  assert (!hostInWindow (dataFirst - 1, 1) && !hostInWindow (start - 1, 2));
  assert (!hostInWindow (start + size, 1));
  assert (!native_ufs_log_write (8191, 2, buffer.data ()));
  assert (!native_ufs_store_write (last, 2, buffer.data ()));
  assert (!writes && !commands);
  testPreviousLog (start);
  assert (!writes && !commands);
  buffer.fill (0xa5);
  assert (native_ufs_store_write (last, 1, buffer.data ()));
  assert (medium.at (start - 1) == buffer);
  buffer.fill (0);
  assert (native_ufs_store_read (last, 1, buffer.data ()) && buffer[4095] == 0xa5);
  assert (native_qcom_macos_apfs_sync () && syncs == 1);
  assert (native_ufs_log_write (0, 1, buffer.data ()) && native_ufs_log_sync ());
  assert (medium.at (start) == buffer && writes == 2 && syncs == 2);
  // Emulate an 8 KiB MDTS. Only the first command of this 16 KiB request succeeds.
  IOMemoryDescriptor descriptor;
  descriptor.direction = kIODirectionOut;
  descriptor.data.assign (4 * 4096, 0x57);
  Completion result;
  IOStorageCompletion completion = result.callback ();
  failLba = dataFirst + 4;
  assert (!disk.doAsyncReadWrite (&descriptor, 2, 4, nullptr, &completion));
  assert (result.calls == 1 && result.status == kIOReturnIOError && result.bytes == 8192);
  assert (writes == 4 && medium.at (dataFirst + 3).back () == 0x57 && !medium.count (failLba));
  failLba = UINT32_MAX;
  tail[34] ^= 1;
  testQueuedLogWrite (false);
  // Once a recheck fails, neither an open log nor a mounted APFS volume
  // may keep writing, even if the GPT appears intact on the next check.
  assert (!native_ufs_store_write (2, 1, buffer.data ()));
  assert (!native_ufs_log_write (0, 1, buffer.data ()));
  tail[34] ^= 1;
  assert (native_ufs_store_gpt_check () != 0);
  assert (!disk.reportWriteProtection (&protectedMedia) && protectedMedia);
  assert (!hostInWindow (dataFirst, 1) && !hostInWindow (start, 1));
  assert (!native_ufs_store_write_cached (last, 1, buffer.data ()));
  assert (!native_ufs_log_write (8191, 1, buffer.data ()));
  assert (native_ufs_store_read (last, 1, buffer.data ()) && buffer[4095] == 0xa5);
  Completion refused;
  completion = refused.callback ();
  assert (!disk.doAsyncReadWrite (&descriptor, 2, 1, nullptr, &completion));
  assert (refused.calls == 1 && refused.status == kIOReturnIOError && !refused.bytes);
  disk.stop (&provider);
  disk.free ();
  assert (!gStoreOpen && !native_qcom_macos_nvme_data_size_valid (pages * 4096));
  assert (!native_ufs_log_write (0, 1, buffer.data ()));
  assert (!commands && writes == 4);
}

int main (int argc, char **argv)
{
  assert (argc == 4);
  const std::string mode = argv[1];
  reserveMiB = strtoull (argv[2], nullptr, 10);
  persistMode = strtoull (argv[3], nullptr, 10);
  rootLba = mode == "dual" ? 23658752 : 131328;
  if (mode == "ufs-probed") {
    assert (fread (&lunSize, sizeof lunSize, 1, stdin) == 1);
    assert (fread (&storeBlocks, sizeof storeBlocks, 1, stdin) == 1);
    logFirst = static_cast<uint32_t> (dataFirst + storeBlocks);
    logEnd = logFirst + 8192;
    logicalBytes = storeBlocks * 4096;
    assert (storeBlocks && logEnd == (lunSize / 256 - 1) * 256);
  }
  reset ();
  makeManifest ();
  if (mode == "nvme") {
    testNvme ();
    return 0;
  }
  RootLayout layout;
  const char *why = nullptr;
  assert (fread (gpt.data (), sizeof gpt, 1, stdin) == 1);
  if (mode == "invalid") {
    do {
      assert (!findRootLayout (&layout, &why) && !layout.windows && !writes);
    } while (fread (gpt.data (), sizeof gpt, 1, stdin) == 1);
    assert (feof (stdin));
    return 0;
  }
  assert (findRootLayout (&layout, &why) && layout.manifestStatus == 0);
  apfsMode = layout.qcomMacosV3;
  if (mode == "no-apfs" || mode == "wrong-gpt") {
    apfsMode = !apfsMode;
    assert (!prepareStoreGeometry (layout, &why) && !gStoreGeometry.valid);
    assert (!native_ufs_store_open (2621521, nullptr, nullptr) && !gStoreOpen && !writes);
    return 0;
  }
  if (mode == "invalid-nx") {
    publish (layout);
    while (fread (nx.data (), sizeof nx, 1, stdin) == 1) {
      medium[dataFirst] = nx;
      refuseData ();
    }
    assert (feof (stdin) && native_data_persist_errors);
    return 0;
  }
  if (mode == "split" || mode == "ufs-probed") {
    assert (fread (nx.data (), sizeof nx, 1, stdin) == 1);
    testRoot (layout);
    testAdmission (layout);
    testSplit (layout, true);
    testSplit (layout, false);
    return 0;
  }
  publish (layout);
  uint64_t first = 0, length = 0;
  if (mode == "legacy" || mode == "dual") {
    assert (!layout.qcomMacosV3 && layout.userdataFirst == rootLba && layout.userdataLast == logEnd - 1);
    assert (native_ufs_store_open (2621521, &first, &why) && first == 28362415);
    assert (native_ufs_log_open (&first, &length, &why) && first == logFirst && length == 8192);
    assert (native_ufs_export_blocks () == 65536 && native_ufs_export_write (0, 1, buffer.data ()));
    assert (medium.count (31172352) && !hostInWindow (31172351, 1));
  } else {
    if (layout.qcomMacosV3) refuseData ();
    assert (!native_ufs_store_open (layout.qcomMacosV3 ? storeBlocks : 2621521, nullptr, &why));
    assert (!gStoreOpen && !gStoreRegionBlocks && !writes);
    assert (native_ufs_log_open (&first, &length, &why) == (mode != "reserve"));
    assert (!native_ufs_export_blocks ());
  }
}
