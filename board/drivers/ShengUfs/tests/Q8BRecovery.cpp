// SPDX-License-Identifier: BSD-2-Clause-Patent
// check_q8b_layout.py supplies independent PREPARED and READY pages and
// the same production storage entry points as the ordinary boot tests.
#include <Q8BRecoveryBuild.h>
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
extern "C" bool q8b_nvme_recovery_serial (uint8_t out[20])
{
  memcpy (out, serial.data (), serial.size ());
  return identified && !armed;
}
extern "C" void q8b_nvme_arm_shutdown () { assert (!gStoreOpen && !gLogOpen); armed = true; }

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
#include "Q8BWindows.inc"
#include "../NativeUfsData.h"

using Page = std::array<uint8_t, 4096>;
static q8b_recovery_transaction original, expected, record;
static Page manifest, nx;
static std::vector<uint8_t> primary, backup, data;
static NativeUfs provider;
static unsigned writes, receipts, syncs, systemReads, recordReads;
static bool failFlush, failReceipt, badReadback;
static std::atomic<bool> pauseWriter, writing;
static const std::string common = "q8b-nvme=1 q8b-ram=1 data-persist=0 native-source-storage=1 "
                                  "native-ufs-root=1 log=0 log-reserve=32 vm_compressor=2 ";
static const std::string install = "q8b-recovery=1 q8b-job=0xfedcba9876543210 ";

static void testArguments ()
{
  q8bRecovery::Boot boot = {};
  const auto valid = [&] (const std::string &args, unsigned mode = 1) {
    return q8bRecovery::bootArguments (args.c_str (), mode, boot);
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
  if (first == Q8B_RECOVERY_TXN_BLOCK) {
    assert (blocks == 1);
    ++recordReads;
    memcpy (out, &record, sizeof (record));
    if (badReadback && receipts) static_cast<uint8_t *> (out)[4095] ^= 1;
  } else if (first == q8bV3::kSystem.first) {
    assert (blocks == 1);
    ++systemReads;
    memcpy (out, manifest.data (), manifest.size ());
  } else {
    assert (first >= original.first && first + blocks <= original.first + original.blocks);
    memcpy (out, data.data () + (first - original.first) * 4096, blocks * 4096);
  }
  return true;
}

static bool writeBlocks (uint64_t first, uint32_t blocks, const void *in)
{
  if (first == Q8B_RECOVERY_TXN_BLOCK) {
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

static void reset (bool trial = false)
{
  static IOLock slots, verification;
  assert (!gRecoveryDevice && !gStoreOpen);
  ufs_test_reset ([] (unsigned, uint64_t, uint64_t, void *) -> uint64_t { return 0; }, 0);
  gHost.ready = false;
  gSlotLock = &slots;
  gStoreGptLock = &verification;
  gStoreGeometry = {};
  gNvme = { original.sector, 8, original.sectors, readSectors, readBlocks, writeBlocks,
            [] { ++syncs; return !failFlush; }, nullptr };
  record = original;
  data.assign (original.blocks * 4096, 0);
  writes = receipts = syncs = systemReads = recordReads = 0;
  armed = failFlush = failReceipt = badReadback = false;
  pauseWriter = writing = false;
  q8bRecovery::claimed = false;
  const auto args = common + (trial ? "q8b-recovery=2 " : install) + "q8b-nsid=" + std::to_string (original.nsid);
  assert (q8bRecovery::bootArguments (args.c_str (), trial ? 2 : 1, q8bRecovery::boot));
}

static bool root ()
{
  RootLayout layout;
  const char *why = nullptr;
  if (!findRootLayout (&layout, &why) || layout.manifestStatus || !prepareStoreGeometry (layout, &why)) return false;
  assert (layout.q8bV3 && layout.userdataFirst == 131328 && layout.userdataLast == Q8B_RECOVERY_TXN_BLOCK);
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
  q8b_recovery_shutdown ();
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
  data[4095] = 1;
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
  assert (!native_q8b_apfs_active () && !native_ufs_store_mode () && !native_data_persist_state);
  assert (!native_ufs_log_open (nullptr, nullptr, nullptr) && !gLogOpen && !gStoreOpen);
  assert (transfer (disk, UINT64_MAX, 1, true) == kIOReturnBadArgument);
  assert (transfer (disk, 255, 2, true) == kIOReturnBadArgument);
}

static void scan (NativeUfsData &disk)
{
  assert (!transfer (disk, 128, 128) && !transfer (disk, 0, 127) && !transfer (disk, 0, 127));
  assert (transfer (disk, 0, 1, true) == kIOReturnNotPermitted && !gStoreOpen);
  assert (!transfer (disk, 127, 1));
}

static void testBlank ()
{
  NativeUfsData disk;
  start (disk);
  data[data.size () / 2] = 1;
  assert (transfer (disk, 0, 256) == kIOReturnIOError);
  assert (transfer (disk, 0, 1, true) && complete (disk) && !writes && !receipts);
  disk.free ();
  NativeUfsData changed;
  start (changed);
  scan (changed);
  primary.back () ^= 1;
  assert (transfer (changed, 0, 1, true) && !gStoreOpen && !writes);
  primary.back () ^= 1;
  changed.stop (&provider);
  changed.free ();
  NativeUfsData partial;
  start (partial);
  scan (partial);
  assert (!transfer (partial, 0, 1, true) && gStoreOpen);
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
    scan (disk);
    assert (!transfer (disk, 0, 1, true) && !transfer (disk, 255, 1, true));
    assert (hostInWindow (original.first, 256) && !hostInWindow (original.first, 257));
    assert (!hostInWindow (Q8B_RECOVERY_TXN_BLOCK, 1) && !hostInWindow (q8bV3::logFirst (), 1));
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
      q8b_recovery_shutdown ();
      assert (armed && receipts == 1);
    }
    disk.free ();
  }
}

static void testDrain (bool shutdown)
{
  NativeUfsData disk;
  start (disk);
  scan (disk);
  pauseWriter = true;
  std::thread writer ([&] { assert (!transfer (disk, 0, 1, true)); });
  while (!writing) std::this_thread::yield ();
  std::thread closer ([&] {
    if (shutdown) q8b_recovery_shutdown ();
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
  assert (!gStoreOpen && writes == 1 && receipts == !shutdown && armed == shutdown);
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
  const uint64_t bytes = q8bV3::kRootBlocks * 4096;
  memcpy (&manifest[16], &bytes, 8);
  memcpy (&manifest[24], "OS", 2);
  manifest[57] = manifest[65] = 16;
  manifest[73] = 2;
  manifest[76] = 1;
  SHA256 (manifest.data (), 4064, &manifest[4064]);
  testArguments ();
  testTrial ();
  testBinding ();
  testBlank ();
  testSeal ();
  testDrain (true);
  testDrain (false);
  NativeUfsData disk;
  start (disk);
  failFlush = true;
  q8b_recovery_shutdown ();
  assert (!armed && !gStoreOpen && !receipts && !gRecoveryDevice);
  disk.free ();
}
