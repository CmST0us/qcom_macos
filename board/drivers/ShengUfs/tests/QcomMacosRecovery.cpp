// SPDX-License-Identifier: BSD-2-Clause-Patent
// check_qcom_macos_layout.py supplies independent PREPARED and READY pages and
// the same production storage entry points as the ordinary boot tests.
#include <QcomMacosRecoveryBuild.h>
#include <array>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>
#include "RootTestDigest.h"

struct IOLock;
static void IOLockLock (IOLock *);
static void IOLockUnlock (IOLock *);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#include "RootCommandsBridge.cpp"
#pragma GCC diagnostic pop

static std::array<uint8_t, 20> serial;
static bool identified = true, armed;
extern "C" bool qcom_macos_nvme_recovery_serial (uint8_t out[20])
{
  assert (gNvme.active ());
  memcpy (out, serial.data (), serial.size ());
  return identified && !armed;
}
extern "C" void qcom_macos_nvme_arm_shutdown () { assert (!gStoreOpen && !gLogOpen); armed = true; }

namespace {
#include "../RootLayout.h"
}
#include "NativeUfsDataHost.h"

extern "C" { unsigned long gPhysSize = 12256UL << 20; }
static const char *PE_boot_args () { return ""; }
static bool PE_parse_boot_argn (const char *key, void *out, size_t size)
{
  const uint64_t value = !strcmp (key, "log-reserve") ? 32 : 0;
  if (!value && strcmp (key, "log") && strcmp (key, "data-persist")) return false;
  memcpy (out, &value, size);
  return true;
}
#define NATIVE_UFS_SOURCE_API 1
#include "QcomMacosWindows.inc"
#include "../NativeUfsData.h"

using Page = std::array<uint8_t, 4096>;
static qcom_macos_recovery_transaction original, expected, record;
static Page manifest, nx;
static std::vector<uint8_t> primary, backup, data;
static NativeUfs provider;
static unsigned writes, receipts, syncs, systemReads, recordReads, dataReads;
static uint64_t lunBlocks;
static bool failFlush, failReceipt, badReadback;
static std::atomic<bool> pauseWriter, writing;
static const std::string ram = "q8b-ram=1 data-persist=0 native-source-storage=1 "
                               "native-ufs-root=1 log=0 log-reserve=32 vm_compressor=2 ";
static const std::string common = ram + "q8b-nvme=1 ";
static const std::string ufs = ram + "q8b-nvme=0 q8b-ufs-lun=0 ";
static const std::string install = "q8b-recovery=1 q8b-job=0xfedcba9876543210 ";

static void testArguments ()
{
  qcomMacosRecovery::Boot boot = {};
  const auto valid = [&] (const std::string &args, unsigned mode = 1) {
    return qcomMacosRecovery::bootArguments (args.c_str (), mode, boot);
  };
  const std::string base = common + install + "q8b-nsid=";
  assert (valid (base + "1") && boot.nsid == 1 && boot.attempt == original.attempt);
  assert (valid (base + "0x00000007") && boot.nsid == 7);
  assert (valid (base + "0xfffffffe") && boot.nsid == UINT32_MAX - 1);
  for (auto value : {"", "0", "0x0", "07", "7K", "-1", "0xffffffff", "4294967295", "4294967296",
                     "0x100000001", "7 q8b-nsid=7"}) assert (!valid (base + value));
  for (auto value : {"", "1", "0x", "0x0", "0x-1", "0xabcdefg", "0x10000000000000001"})
    assert (!valid (common + "q8b-nsid=7 q8b-recovery=1 q8b-job=" + value));
  for (auto key : {"log", "q8b-recovery", "q8b-job", "q8b-apfs", "q8s", "data-reset", "data-init-empty",
                   "q8b-ram", "data-persist", "native-ufs-root", "native-source-storage"})
    assert (!valid (base + "7\t" + key + "=1"));
  assert (!valid (common + "q8b-nsid=7 q8b-recovery=1"));
  assert (!valid (install + "q8b-nsid=7"));
  const auto trial = common + "q8b-recovery=2 q8b-nsid=7";
  assert (valid (trial, 2) && !boot.attempt && !valid (trial + " q8b-job=0x1", 2));
  assert (valid (ufs + install) && !boot.nsid && boot.attempt == original.attempt);
  assert (!valid (ufs + "q8b-recovery=2", 2));
  for (auto value : {"", "1", "00", "0x0", "0 q8b-nsid=0", "0 q8b-nsid=7", "0 q8b-ufs-lun=0", "0 q8b-nvme=1"})
    assert (!valid (ram + install + "q8b-nvme=0 q8b-ufs-lun=" + value));
  assert (!valid (ram + install + "q8b-nvme=0") && !valid (ram + install + "q8b-ufs-lun=0"));
  assert (!valid (base + "7 q8b-ufs-lun=0"));
}

static bool readSectors (uint64_t first, uint32_t sectors, void *out)
{
  const auto &part = first ? backup : primary;
  assert ((!first || first + sectors == original.sectors) && sectors * original.sector == part.size ());
  memcpy (out, part.data (), part.size ());
  return true;
}

static bool readBlocks (uint64_t first, uint32_t blocks, void *out)
{
  if (first == QCOM_MACOS_RECOVERY_TXN_BLOCK) {
    assert (blocks == 1);
    ++recordReads;
    memcpy (out, &record, sizeof (record));
    if (badReadback && receipts) static_cast<uint8_t *> (out)[4095] ^= 1;
  } else if (first == qcomMacosV3::kSystemFirst) {
    assert (blocks == 1);
    ++systemReads;
    memcpy (out, manifest.data (), manifest.size ());
  } else {
    assert (first >= original.first && first + blocks <= original.first + original.blocks);
    dataReads += blocks;
    memcpy (out, data.data () + (first - original.first) * 4096, blocks * 4096);
  }
  return true;
}

static bool writeBlocks (uint64_t first, uint32_t blocks, const void *in)
{
  if (first == QCOM_MACOS_RECOVERY_TXN_BLOCK) {
    assert (blocks == 1 && !gStoreOpen && !gLogOpen && syncs && !receipts);
    assert (!memcmp (in, &expected, sizeof (expected)));
    if (failReceipt) return false;
    ++receipts;
    memcpy (&record, in, sizeof (record));
  } else {
    assert (gStoreOpen && first >= original.first && first + blocks <= original.first + original.blocks);
    if (pauseWriter) {
      writing = true;
      while (pauseWriter) std::this_thread::yield ();
    }
    ++writes;
    memcpy (data.data () + (first - original.first) * 4096, in, blocks * 4096);
  }
  return true;
}

// Model the UPIU completions on the existing slot bridge. The production
// driver builds each descriptor query, capacity read, transfer and flush.
static uint64_t ufsIo (unsigned operation, uint64_t address, uint64_t value, void *)
{
  if (operation != 1 || address != 0x58) return 0;
  const UfsSlot slot = ufsSlot (__builtin_ctz (static_cast<unsigned> (value)) / 2);
  const uint8_t *cmd = slot.ucd;
  assert (!original.nsid && !cmd[2] && cmd[3] == slot.entry);
  uint8_t *rsp = slot.ucd + kRspOffset;
  slot.utrd[8] = 0;
  rsp[3] = cmd[3];
  if (cmd[0] == 0x16) {
    assert (cmd[12] == 1);
    rsp[0] = 0x36;
    memcpy (rsp + 12, cmd + 12, 4);
    uint8_t *desc = rsp + 32;
    if (!cmd[13]) {
      assert (!cmd[14]);
      rsp[11] = desc[0] = 23;
      desc[0x16] = identified ? 9 : 0;
    } else {
      assert (cmd[13] == 5 && cmd[14] == 9);
      memcpy (desc, serial.data (), serial.size ());
      rsp[11] = serial.size () + 1;
      desc[serial.size ()] = 0xa5; // transport padding outside bLength
    }
    return 0;
  }
  assert (cmd[0] == 1);
  rsp[0] = 0x21;
  if (cmd[16] == 0x25) {
    putBe32 (slot.data, static_cast<uint32_t> (lunBlocks - 1));
    putBe32 (slot.data + 4, 4096);
  } else if (cmd[16] == 0x35) {
    ++syncs;
    if (failFlush) rsp[7] = 2;
  } else {
    const uint64_t first = loadBe32 (cmd + 18);
    const uint32_t count = (uint32_t (cmd[23]) << 8) | cmd[24];
    assert (count && loadBe32 (cmd + 12) == count * 4096);
    if (cmd[16] == 0x2a) {
      if (first == QCOM_MACOS_RECOVERY_TXN_BLOCK) assert (cmd[17] == 8 && count == 1);
      if (!writeBlocks (first, count, slot.data)) rsp[7] = 2;
    } else {
      assert (cmd[16] == 0x28);
      if (!first || first + count == original.sectors) assert (readSectors (first, count, slot.data));
      else assert (readBlocks (first, count, slot.data));
    }
  }
  return 0;
}

static void reset (bool trial = false)
{
  static IOLock slots, verification;
  assert (!gRecoveryDevice && !gStoreOpen);
  ufs_test_reset (ufsIo, 0x80000000);
  gHost.ready = !original.nsid;
  gUfsReceiptIssued = false;
  lunBlocks = original.sectors;
  gSlotLock = &slots;
  gStoreGptLock = &verification;
  gStoreGeometry = {};
  gNvme = {};
  if (original.nsid)
    gNvme = { original.sector, 8, original.sectors, readSectors, readBlocks, writeBlocks,
              [] { ++syncs; return !failFlush; }, nullptr };
  record = original;
  data.assign (original.blocks * 4096, 0xa5);
  writes = receipts = syncs = systemReads = recordReads = dataReads = 0;
  armed = failFlush = failReceipt = badReadback = false;
  pauseWriter = writing = false;
  qcomMacosRecovery::claimed = false;
  const auto args = original.nsid ? common + (trial ? "q8b-recovery=2 " : install) + "q8b-nsid=" + std::to_string (original.nsid)
                                  : ufs + install;
  assert (qcomMacosRecovery::bootArguments (args.c_str (), trial ? 2 : 1, qcomMacosRecovery::boot));
}

static bool root ()
{
  RootLayout layout;
  const char *why = nullptr;
  if (!findRootLayout (&layout, &why) || layout.manifestStatus || !prepareStoreGeometry (layout, &why)) return false;
  assert (layout.qcomMacosV3 && layout.userdataFirst == 131328 && layout.userdataLast == QCOM_MACOS_RECOVERY_TXN_BLOCK);
  gStoreGeometry.valid = true;
  return true;
}

static void testTrial ()
{
  reset (true);
  assert (root () && !recordReads && !native_ufs_store_gpt_check ());
  NativeUfsData disk;
  assert (!disk.start (&provider) && !gStoreOpen && !gRecoveryDevice);
  disk.free ();
  qcom_macos_recovery_shutdown ();
  assert (armed && syncs && !receipts && !writes);
  reset (true);
  backup.front () ^= 1;
  assert (!root () && !recordReads && !systemReads);
  primary.assign (primary.size (), 0);
  backup.assign (backup.size (), 0);
  assert (!root () && !recordReads);
}

static void signRecord ()
{
  SHA256 (reinterpret_cast<const uint8_t *> (&record), 4064, record.checksum);
}

static void testBinding ()
{
  reset ();
  for (size_t offset : {0, 8, 12, 16, 24, 32, 40, 48, 52, 56, 88, 120, 152, 216, 248, 4063}) {
    record = original;
    reinterpret_cast<uint8_t *> (&record)[offset] ^= 1;
    signRecord ();
    assert (!root () && !systemReads);
  }
  record = original;
  memset (record.boot_index, 0, sizeof (record.boot_index));
  signRecord ();
  assert (!root ());
  record = expected;
  assert (!root ());
  record = original;
  record.checksum[31] ^= 1;
  assert (!root ());
  record = original;
  identified = false;
  assert (!root ());
  identified = true;
  if (!original.nsid) {
    serial[0] = 255;
    assert (!root ());
    serial[0] = serial.size ();
    ++lunBlocks;
    assert (!root ());
    --lunBlocks;
  }
  serial.back () ^= 1;
  assert (!root ());
  serial.back () ^= 1;
  primary.front () ^= 1;
  assert (!root ());
  primary.front () ^= 1;
  backup.back () ^= 1;
  assert (!root ());
  backup.back () ^= 1;
  assert (!systemReads && !writes && !gStoreOpen);
  manifest.back () ^= 1;
  assert (!root () && systemReads == 1);
  manifest.back () ^= 1;
  assert (root ());
  record.checksum[31] ^= 1;
  NativeUfsData disk;
  assert (!disk.start (&provider) && !gStoreOpen);
  disk.free ();
}

static IOReturn transfer (NativeUfsData &disk, uint64_t block, uint32_t count, bool write = false)
{
  IOMemoryDescriptor buffer;
  buffer.data.resize (count * 4096);
  if (write) {
    buffer.direction = kIODirectionOut;
    memcpy (buffer.data.data (), nx.data (), nx.size ());
  }
  IOReturn result = kIOReturnError;
  IOStorageCompletion callback = { &result, [] (void *out, void *, IOReturn status, UInt64) {
    *static_cast<IOReturn *> (out) = status;
  }, nullptr };
  IOReturn status = disk.doAsyncReadWrite (&buffer, block, count, nullptr, &callback);
  return status ? status : result;
}

static IOReturn complete (NativeUfsData &disk, unsigned bits = 64, bool wrong = false)
{
  OSNumber job;
  job.value = original.attempt ^ wrong;
  job.bits = bits;
  OSDictionary request;
  request.entries["Q8BRecoveryComplete"] = &job;
  return disk.setProperties (&request);
}

static void start (NativeUfsData &disk)
{
  reset ();
  assert (root () && !native_ufs_store_gpt_check () && disk.start (&provider));
  assert (disk.properties.at ("Q8BRecoveryInitialize") == kOSBooleanTrue);
  assert (disk.properties.at ("autodiskmount") == kOSBooleanFalse);
  assert (disk.numbers.at ("Q8BRecoveryFirstBlock").value == original.first);
  assert (disk.numbers.at ("Q8BRecoveryBlockCount").value == original.blocks);
  assert (!native_qcom_macos_apfs_active () && !native_ufs_store_mode () && !native_data_persist_state);
  assert (!native_qcom_macos_nvme_data_size_valid (original.blocks * 4096));
  assert (!native_ufs_log_open (nullptr, nullptr, nullptr) && !gLogOpen && !gStoreOpen);
  assert (!hostWriteRecoveryReady (expected) && !receipts);
  assert (transfer (disk, UINT64_MAX, 1, true) == kIOReturnBadArgument);
  assert (transfer (disk, 255, 2, true) == kIOReturnBadArgument);
}

static void testQuickFormat ()
{
  NativeUfsData disk;
  start (disk);
  assert (!transfer (disk, 128, 1) && dataReads == 1 && !gStoreOpen);
  assert (!transfer (disk, 0, 1, true) && dataReads == 1 && writes == 1);
  assert (!complete (disk) && receipts == 1);
  assert (!hostWriteRecoveryReady (expected) && receipts == 1);
  assert (data[128 * 4096] == 0xa5 && data.back () == 0xa5);
  disk.free ();
  NativeUfsData changed;
  start (changed);
  primary.back () ^= 1;
  assert (transfer (changed, 0, 1, true) && !gStoreOpen && !writes);
  primary.back () ^= 1;
  changed.stop (&provider);
  changed.free ();
  NativeUfsData replaced;
  start (replaced);
  assert (!transfer (replaced, 0, 1, true));
  backup.front () ^= 1;
  assert (native_ufs_store_gpt_check ());
  backup.front () ^= 1;
  assert (transfer (replaced, 1, 1, true) && complete (replaced) && writes == 1 && !receipts);
  replaced.free ();
  if (!original.nsid) {
    NativeUfsData resized;
    start (resized);
    ++lunBlocks;
    assert (transfer (resized, 0, 1, true) && !gStoreOpen && !writes);
    resized.stop (&provider);
    resized.free ();
  }
  NativeUfsData partial;
  start (partial);
  assert (!transfer (partial, 0, 1, true) && gStoreOpen && !dataReads);
  OSDictionary cancel;
  OSNumber job;
  job.bits = 64;
  job.value = original.attempt ^ 1;
  cancel.entries["Q8BRecoveryAbort"] = &job;
  assert (partial.setProperties (&cancel) == kIOReturnNotPermitted && gStoreOpen);
  job.value = original.attempt;
  assert (partial.setProperties (&cancel) == kIOReturnSuccess);
  assert (!gStoreOpen && !receipts && !partial.properties.count ("Q8BRecoveryInitialize"));
  assert (transfer (partial, 1, 1, true) && complete (partial));
  partial.free ();
}

static void testSeal ()
{
  enum Fault { None, Header, Replace, Serial, Primary, Backup, Sync, Write, Readback };
  for (auto fault : { None, Header, Replace, Serial, Primary, Backup, Sync, Write, Readback }) {
    NativeUfsData disk;
    start (disk);
    assert (!transfer (disk, 0, 1, true) && !transfer (disk, 255, 1, true));
    assert (hostInWindow (original.first, 256) && !hostInWindow (original.first, 257));
    assert (!hostInWindow (QCOM_MACOS_RECOVERY_TXN_BLOCK, 1) && !hostInWindow (qcomMacosV3::logFirst (), 1));
    assert (!native_ufs_store_write (0, 1, nx.data ()) && !native_ufs_store_sync ());
    assert (!disk.doSynchronizeCache () && !native_data_persist_writes);
    administrator = false;
    assert (complete (disk) == kIOReturnNotPrivileged);
    administrator = true;
    OSDictionary invalid;
    invalid.entries["Q8BRecoveryComplete"] = kOSBooleanTrue;
    assert (disk.setProperties (&invalid) == kIOReturnNotPermitted);
    invalid.entries["extra"] = kOSBooleanTrue;
    assert (disk.setProperties (&invalid) == kIOReturnBadArgument);
    assert (complete (disk, 32) && complete (disk, 64, true) && !receipts && gStoreOpen);
    if (fault == Header) data[4095] ^= 1;
    if (fault == Replace) {
      record.boot_index[1] ^= 1;
      signRecord ();
    }
    if (fault == Serial) serial.back () ^= 1;
    if (fault == Primary) primary.front () ^= 1;
    if (fault == Backup) backup.back () ^= 1;
    failFlush = fault == Sync;
    failReceipt = fault == Write;
    badReadback = fault == Readback;
    assert ((complete (disk) == kIOReturnSuccess) == (fault == None));
    if (fault == Serial) serial.back () ^= 1;
    if (fault == Primary) primary.front () ^= 1;
    if (fault == Backup) backup.back () ^= 1;
    assert (receipts == (fault == None || fault == Readback));
    assert (!gRecoveryDevice && !gStoreOpen && !disk.properties.count ("Q8BRecoveryInitialize"));
    assert (complete (disk) && transfer (disk, 0, 1, true) == kIOReturnNotReady);
    assert (writes == 2 && !armed);
    if (fault == None) {
      assert (!memcmp (&record, &expected, sizeof (record)));
      qcom_macos_recovery_shutdown ();
      assert (armed == bool (original.nsid) && receipts == 1);
    }
    disk.free ();
  }
}

static void testDrain (bool shutdown)
{
  NativeUfsData disk;
  start (disk);
  pauseWriter = true;
  std::thread writer ([&] { assert (!transfer (disk, 0, 1, true)); });
  while (!writing) std::this_thread::yield ();
  std::thread closer ([&] {
    if (shutdown) qcom_macos_recovery_shutdown ();
    else assert (!complete (disk));
  });
  while (!sleepers) std::this_thread::yield ();
  std::thread late ([&] { assert (transfer (disk, 1, 1, true) == kIOReturnNotReady); });
  while (sleepers < 2) std::this_thread::yield ();
  assert (!receipts && !armed && !syncs);
  pauseWriter = false;
  writer.join ();
  closer.join ();
  late.join ();
  assert (!gStoreOpen && writes == 1 && receipts == !shutdown && syncs == 2);
  assert (armed == (shutdown && original.nsid));
  disk.free ();
}

int main ()
{
  assert (fread (&original, sizeof (original), 1, stdin) == 1);
  assert (fread (&expected, sizeof (expected), 1, stdin) == 1);
  primary.resize (16384 + original.sector * 2);
  backup.resize (16384 + original.sector);
  assert (fread (serial.data (), serial.size (), 1, stdin) == 1);
  assert (fread (primary.data (), primary.size (), 1, stdin) == 1);
  assert (fread (backup.data (), backup.size (), 1, stdin) == 1);
  assert (fread (nx.data (), nx.size (), 1, stdin) == 1);
  memcpy (manifest.data (), "SHNGROOT", 8);
  manifest[8] = 2;
  manifest[12] = 1;
  const uint64_t bytes = qcomMacosV3::kRootBlocks * 4096;
  memcpy (&manifest[16], &bytes, 8);
  memcpy (&manifest[24], "OS", 2);
  manifest[57] = manifest[65] = 16;
  manifest[73] = 2;
  manifest[76] = 1;
  SHA256 (manifest.data (), 4064, &manifest[4064]);
  testArguments ();
  if (original.nsid) testTrial ();
  testBinding ();
  testQuickFormat ();
  testSeal ();
  testDrain (true);
  testDrain (false);
  NativeUfsData disk;
  start (disk);
  failFlush = true;
  qcom_macos_recovery_shutdown ();
  assert (!armed && !gStoreOpen && !receipts && !gRecoveryDevice);
  disk.free ();
}
