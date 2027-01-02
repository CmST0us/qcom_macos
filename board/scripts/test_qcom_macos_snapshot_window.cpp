// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only UFS slot model. Exercise the production C entry points and inspect their SCSI commands.
#include <array>
#include <string>
#include <vector>
#include <sys/mman.h>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#include "../drivers/ShengUfs/tests/RootCommandsBridge.cpp"
#pragma GCC diagnostic pop

static constexpr uint64_t kLogReserveBlocks = 8192, kExportBlocks = 65536;
static struct {
  bool valid;
  uint64_t first, last, imageBytes;
} gStoreGeometry;
static uint64_t gStoreRegionBlocks, reserve;
static std::string args;
static unsigned directMode, gptError, gptChecks;
static const char *PE_boot_args () { return args.c_str (); }
static unsigned storeMode () { return directMode; }
static uint64_t reserveBlocks () { return reserve; }
extern "C" unsigned native_ufs_store_gpt_check () { ++gptChecks; return gptError; }
extern "C" { unsigned long gPhysSize; }
#include "../drivers/ShengUfs/QcomMacosSnapshotWindow.h"

struct Command {
  uint8_t opcode;
  uint32_t lba, count;
  bool fua;
};
static std::vector<Command> commands;
static uint32_t lastLba, blockBytes, failAt;
static std::array<uint8_t, 4096 * 513> buffer;
static const char baseArgs[] = "q8b-ram=1 data-persist=0 vm_compressor=2 q8b-login-trace=1 log-reserve=1024";

// Independent oracle for the three concatenated extents.
static uint32_t absoluteLba (uint32_t rel)
{
  assert (rel < 427008);
  if (rel < 165888) return 27957504 + rel;
  if (rel < 394496) return 28133632 + rel - 165888;
  return 30999040 + rel - 394496;
}

static uint64_t io (unsigned operation, uint64_t address, uint64_t value, void *)
{
  if (operation != 1 || address != 0x58) return 0;
  const UfsSlot slot = ufsSlot (__builtin_ctz (static_cast<uint32_t> (value)) / 2);
  const uint8_t *cmd = slot.ucd;
  assert (cmd[0] == 1 && cmd[2] == 0 && cmd[3] == slot.entry);
  const uint8_t op = cmd[16];
  const uint32_t lba = loadBe32 (cmd + 18);
  const uint32_t count = (uint32_t (cmd[23]) << 8) | cmd[24];
  commands.push_back ({op, lba, count, cmd[17] == 8});
  uint8_t *rsp = slot.ucd + kRspOffset;
  rsp[0] = 0x21;
  rsp[3] = cmd[3];
  slot.utrd[8] = 0;
  if (commands.size () == failAt) {
    rsp[7] = 2; // CHECK CONDITION
  } else if (op == 0x25) {
    assert (cmd[1] == 0x40 && loadBe32 (cmd + 12) == 8);
    putBe32 (slot.data, lastLba);
    putBe32 (slot.data + 4, blockBytes);
  } else if (op == 0x28 || op == 0x2a) {
    assert (count && count <= kDataMax / 4096 && loadBe32 (cmd + 12) == count * 4096);
    assert (cmd[1] == (op == 0x28 ? 0x40 : 0x20));
    for (uint32_t i = 0; i < count; ++i) {
      uint8_t *page = slot.data + i * 4096;
      if (op == 0x28) putBe32 (page, lba + i);
      else assert (loadBe32 (page) == lba + i);
    }
  } else {
    assert (op == 0x35 && !cmd[1] && !loadBe32 (cmd + 12));
  }
  return 0;
}

static void reset (unsigned mode = 1)
{
  ufs_test_reset (io, 0x80000000);
  gSnapshotMode = 0;
  args = std::string (baseArgs) + " q8s=" + std::to_string (mode);
  gStoreGeometry = {true, 23658752, 31246079, 4297728ULL * 4096};
  gPhysSize = 12256UL << 20;
  reserve = 262144;
  gStoreRegionBlocks = directMode = gptError = gptChecks = failAt = 0;
  lastLba = 31246335;
  blockBytes = 4096;
  commands.clear ();
}

static void expectClosed (unsigned mode = 1)
{
  assert (!qcom_macos_snapshot_open (mode) && !hostSnapshotMode ());
  const size_t count = commands.size ();
  assert (!qcom_macos_snapshot_read (0, 1, buffer.data ()));
  assert (!qcom_macos_snapshot_write (0, 1, buffer.data (), 1));
  assert (!qcom_macos_snapshot_sync ());
  assert (commands.size () == count);
}

static void testOpen ()
{
  reset ();
  for (unsigned mode : {0U, 2U, 3U, UINT32_MAX}) expectClosed (mode);
  args = baseArgs;
  expectClosed ();
  for (const char *extra : {"q8s", "q8s=0", "q8s=01", "q8s=4294967297", "q8s=1 q8s=2", "q8s=1 q8s=1",
                            "q8s=1 lab=0", "q8s=1 lab=1 lab=1", "q8s=1 data-fua=1", "q8s=1 data-reset=1",
                            "q8s=1 data-init-empty=1", "q8s=1 data-persist=2", "other-q8s=1"}) {
    args = std::string (baseArgs) + " " + extra;
    expectClosed ();
  }
  for (const std::string key : {"q8b-ram=1", "data-persist=0", "vm_compressor=2", "q8b-login-trace=1", "log-reserve=1024"}) {
    args = std::string (baseArgs) + " q8s=1";
    args.erase (args.find (key), key.size ());
    expectClosed ();
    args += " " + key + "0";
    expectClosed ();
  }
  assert (commands.empty () && !gptChecks);

  reset (); gHost.ready = false; expectClosed ();
  reset (); gHost.poisoned = true; expectClosed ();
  reset (); gHostPanic = true; expectClosed ();
  reset (); gStoreGeometry.valid = false; expectClosed ();
  reset (); gStoreGeometry.first = 131328; expectClosed ();
  reset (); ++gStoreGeometry.last; expectClosed ();
  reset (); ++gStoreGeometry.imageBytes; expectClosed ();
  reset (); gStoreGeometry.imageBytes = UINT64_MAX; expectClosed ();
  reset (); gPhysSize = 6144UL << 20; expectClosed ();
  reset (); --reserve; expectClosed ();
  reset (); directMode = 1; expectClosed ();
  reset (); directMode = 2; expectClosed ();
  reset (); gStoreRegionBlocks = 1; expectClosed ();
  reset (); --lastLba; expectClosed ();
  reset (); blockBytes = 512; expectClosed ();
  reset (); failAt = 1; expectClosed ();
  assert (commands.size () == 1 && !gptChecks);
  reset (); gptError = 5; expectClosed ();
  assert (gptChecks == 1 && !hostInWindow (27957504, 1));
  gptError = 0;
  assert (qcom_macos_snapshot_open (1) && gptChecks == 2);
  assert (!qcom_macos_snapshot_open (1) && !qcom_macos_snapshot_open (2) && hostSnapshotMode () == 1);
}

static void testWindows ()
{
  for (unsigned mode : {1U, 2U}) {
    reset (mode);
    assert (hostStoreOpen (28362415, 2621521));
    expectClosed (mode);
    reset (mode);
    assert (hostLogOpen (30999040, 1));
    expectClosed (mode);
    for (bool logFirst : {false, true}) {
      reset (mode);
      args = "log=1  lab=1\t" + args + "  ";
      if (logFirst) assert (hostLogOpen (31172352, 73728));
      assert (qcom_macos_snapshot_open (mode));
      assert (!hostStoreOpen (28362415, 2621521));
      assert (!hostLogOpen (30999040, 1));
      assert (!hostLogOpen (31172352, 73729));
      if (!logFirst) assert (hostLogOpen (31172352, 73728));
      assert (!hostLogOpen (31172352, 73728));
      for (uint32_t lba : {31172352U, 31237888U, 31246079U}) {
        putBe32 (buffer.data (), lba);
        assert (hostWrite4k (0, lba, 1, buffer.data ()) == kIOReturnSuccess);
      }
      assert (!hostInWindow (31172351, 2) && !hostInWindow (31246079, 2));
      assert (!hostInWindow (28362415, 1) && !hostInWindow (30983935, 1));
      assert (hostSyncCache () == kIOReturnSuccess);
      assert (qcom_macos_snapshot_sync () == (mode == 1));
      ufs_test_panic ();
      assert (!hostInWindow (27957504, 1) && hostInWindow (31237888, 1));
      assert (!qcom_macos_snapshot_sync () && !qcom_macos_snapshot_read (0, 1, buffer.data ()));
      assert (!qcom_macos_snapshot_write (0, 1, buffer.data (), 1));
    }
  }
  reset ();
  assert (qcom_macos_snapshot_open (1));
  assert (!hostInWindow (31172352, 1));
  for (uint64_t lba = 23658752; lba < 31246080; ++lba) {
    const bool allowed = (lba >= 27957504 && lba < 28123392) || (lba >= 28133632 && lba < 28362240) ||
                         (lba >= 30999040 && lba < 31031552);
    assert (hostInWindow (lba, 1) == allowed);
  }
  for (uint64_t end : {28123392, 28362240, 31031552}) {
    assert (hostInWindow (end - 256, 256));
    assert (hostWrite4k (0, end - 255, 256, buffer.data ()) == kIOReturnBadArgument);
  }
  assert (hostWrite4k (1, 27957504, 1, buffer.data ()) == kIOReturnBadArgument);
  assert (hostWrite4k (0, 27957504, 257, buffer.data ()) == kIOReturnBadArgument);
  assert (hostWrite4k (0, 27957504, 1, reinterpret_cast<void *> (UINTPTR_MAX - 1)) == kIOReturnBadArgument);
  assert (!hostInWindow (UINT64_MAX, 2) && !hostInWindow (27957504, UINT32_MAX));
  assert (!hostInWindow (27957504, 0) && commands.size () == 1);
}

static void testTransfers ()
{
  reset ();
  assert (qcom_macos_snapshot_open (1));
  commands.clear ();
  // Reserve address space only. Check a single full-window request without allocating a disk image.
  const size_t bytes = 427008ULL * 4096;
  auto *span = static_cast<uint8_t *> (mmap (nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0));
  assert (span != MAP_FAILED);
  uint32_t seen = 0;
  auto check = [&] (uint64_t lba, uint32_t count, uint8_t *ptr) {
    assert (lba == absoluteLba (seen) && count == 256 && ptr == span + seen * 4096ULL);
    seen += count;
    return kIOReturnSuccess;
  };
  assert (snapshotTransfer (0, 427008, span, check) && seen == 427008);
  assert (!munmap (span, bytes));
  for (uint32_t rel : {165887U, 394495U, 427008U - 513}) {
    assert (qcom_macos_snapshot_read (rel, 513, buffer.data ()));
    for (uint32_t i = 0; i < 513; ++i) assert (loadBe32 (buffer.data () + i * 4096) == absoluteLba (rel + i));
    commands.clear ();
    assert (qcom_macos_snapshot_write (rel, 513, buffer.data (), 0));
    uint32_t pos = rel;
    for (auto cmd : commands) {
      assert (cmd.opcode == 0x2a && !cmd.fua && cmd.lba == absoluteLba (pos));
      pos += cmd.count;
    }
    assert (pos == rel + 513);
  }
  assert (qcom_macos_snapshot_sync () && commands.back ().opcode == 0x35);
  putBe32 (buffer.data (), 27957504);
  assert (qcom_macos_snapshot_write (0, 1, buffer.data (), 1));
  assert (commands.back ().lba == 27957504 && commands.back ().fua && commands.back ().count == 1);

  commands.clear ();
  for (uint64_t rel : {uint64_t (427008), UINT64_MAX}) {
    assert (!qcom_macos_snapshot_read (rel, 1, buffer.data ()));
    assert (!qcom_macos_snapshot_write (rel, 1, buffer.data (), 0));
  }
  for (uint32_t n : {0U, 2U, UINT32_MAX}) {
    assert (!qcom_macos_snapshot_read (427007, n, buffer.data ()));
    assert (!qcom_macos_snapshot_write (427007, n, buffer.data (), 0));
  }
  assert (!qcom_macos_snapshot_read (0, 1, nullptr) && !qcom_macos_snapshot_write (0, 1, nullptr, 1));
  assert (!qcom_macos_snapshot_read (0, 1, reinterpret_cast<void *> (UINTPTR_MAX - 1)));
  assert (!qcom_macos_snapshot_write (0, 1, buffer.data (), 2) && commands.empty ());
  assert (qcom_macos_snapshot_read (165887, 513, buffer.data ()));
  commands.clear ();
  failAt = 2;
  assert (!qcom_macos_snapshot_write (165887, 513, buffer.data (), 0) && commands.size () == 2);
  commands.clear ();
  assert (!qcom_macos_snapshot_read (165887, 513, buffer.data ()) && commands.size () == 2);
  failAt = 3;
  assert (!qcom_macos_snapshot_sync ());

  reset (2);
  assert (qcom_macos_snapshot_open (2) && qcom_macos_snapshot_read (427007, 1, buffer.data ()));
  assert (loadBe32 (buffer.data ()) == 31031551);
  commands.clear ();
  assert (!qcom_macos_snapshot_write (427007, 1, buffer.data (), 1) && !qcom_macos_snapshot_sync ());
  assert (hostWrite4k (0, 31031551, 1, buffer.data ()) == kIOReturnBadArgument);
  assert (hostSyncCache () == kIOReturnNotReady && commands.empty ());
}

int main ()
{
  testOpen ();
  testWindows ();
  testTransfers ();
  puts ("Q8B snapshot window PASS: 427008 blocks, 3 extents, save/restore, UFS command guards and failures");
}
