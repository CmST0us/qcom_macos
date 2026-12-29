// SPDX-License-Identifier: BSD-2-Clause-Patent
// Built by check_q8b_layout.py. The transport uses production CDBs on an in-memory LUN.
#include <array>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>
#include "RootTestDigest.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#include "RootCommandsBridge.cpp"
#include "DirectDisk.h"
#pragma GCC diagnostic pop
#include "../RootLayout.h"

struct IOLock {};
static IOLock *IOLockAlloc () { static IOLock lock; return &lock; }
extern "C" { unsigned long gPhysSize = 12256UL << 20; }
static uint64_t reserveMiB, persistMode;
static bool snapshot;
static const char *PE_boot_args () { return ""; }
static bool PE_parse_boot_argn (const char *key, void *out, size_t bytes)
{
  uint64_t value = 1;
  if (!strcmp (key, "log-reserve")) value = reserveMiB;
  else if (!strcmp (key, "data-persist")) value = persistMode;
  else if (strcmp (key, "log") && (strcmp (key, "q8s") || !snapshot)) return false;
  assert (bytes == 4 || bytes == 8);
  memcpy (out, &value, bytes);
  return true;
}

#include "Q8BWindows.inc"

using Page = std::array<uint8_t, 4096>;
static std::array<Page, 10> gpt;
static Page manifest, buffer;
static std::map<uint32_t, Page> medium;
static uint32_t rootLba, lastLba, blockBytes, failLba;
static unsigned writes, commands;
static constexpr uint32_t dataFirst = 4430080, logFirst = 31237888, logEnd = 31246080;
static constexpr uint64_t pages = 26806988, storeBlocks = 26807808, logicalBytes = 109801422848ULL;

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
  if (cmd[16] == 0x35) return 0;
  const uint32_t first = loadBe32 (cmd + 18);
  const uint32_t count = (uint32_t (cmd[23]) << 8) | cmd[24];
  assert (count && count <= kDataMax / 4096 && loadBe32 (cmd + 12) == count * 4096);
  if (first == failLba) {
    rsp[7] = 2;
    return 0;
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
      else if (lba >= 31246331 && lba <= 31246335) page = &gpt[5 + lba - 31246331];
      else if (lba == rootLba) page = &manifest;
      else {
        assert (lba >= dataFirst && lba < logEnd);
        page = &medium[lba];
      }
      memcpy (data, page->data (), 4096);
    }
  }
  return 0;
}

static void reset ()
{
  ufs_test_reset (io, 0x80000000);
  gStoreGeometry = {};
  gStoreRegionFirst = gStoreRegionBlocks = gLogRegionFirst = gLogRegionBlocks = 0;
  lastLba = 31246335;
  blockBytes = 4096;
  failLba = UINT32_MAX;
  writes = commands = 0;
  snapshot = false;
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
  for (uint32_t lba : {1U, 2U, 31246331U, rootLba}) {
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
  assert (findRootLayout (&layout, &why) && !layout.manifestStatus && layout.q8bV2);
  assert (layout.userdataFirst == 131328 && layout.userdataLast == dataFirst - 1);
  assert (layout.windows == 2 && layout.window[1].offset + 4096 == 4297728ULL * 4096);
  --lastLba;
  assert (!prepareStoreGeometry (layout, &why));
  ++lastLba;
  blockBytes = 512;
  assert (!prepareStoreGeometry (layout, &why));
  assert (!gStoreGeometry.valid && !writes);
}

static void publish (const RootLayout &layout)
{
  const char *why = nullptr;
  assert (prepareStoreGeometry (layout, &why));
  assert (!native_ufs_log_open (nullptr, nullptr, &why) && !strcmp (why, "no root layout"));
  assert (!native_ufs_store_open (storeBlocks, nullptr, nullptr));
  __atomic_store_n (&gStoreGeometry.valid, true, __ATOMIC_RELEASE);
  assert (native_ufs_store_gpt_check () == 0);
}

struct Store {
  bool read (uint64_t b, uint32_t n, void *p) { return native_ufs_store_read (b, n, p); }
  bool write (uint64_t b, uint32_t n, const void *p) { return native_ufs_store_write (b, n, p); }
  bool sync () { return native_ufs_store_sync (); }
};

static void testOverlay ()
{
  Store store;
  uint8_t identity[32] = {1};
  assert (persist::windowBlocks (pages) == storeBlocks && persist::bitmapBlocks (pages) == 819);
  assert (pages * 4096 == logicalBytes && persist::pageBlock (pages, 0) == 820);
  std::vector<uint8_t> bitmap (819 * 4096);
  persist::Overlay volume;
  assert (volume.open (store, pages, identity, false, bitmap.data (), true, true) == persist::Open::Kept);
  memcpy (medium[dataFirst].data (), "Q8BINIT2", 8);
  assert (volume.open (store, pages, identity, false, bitmap.data (), false, true) == persist::Open::Fresh);
  for (uint64_t page : {0ULL, 32767ULL, 32768ULL, 100ULL << 18, 26806987ULL}) {
    buffer.fill (uint8_t (page + 1));
    assert (volume.writePage (store, page, buffer.data ()));
    assert (medium.at (dataFirst + 820 + page) == buffer);
  }
  assert (medium.count (logFirst - 1) && !medium.count (logFirst));
  persist::Overlay resumed;
  const uint64_t readOps = native_ufs_store_rd_ops;
  const unsigned before = commands;
  assert (resumed.open (store, pages, identity, false, bitmap.data ()) == persist::Open::Resumed);
  // Header and four bitmap reads. The host bridge has no direct DMA and
  // splits the 819 bitmap blocks into 26 commands of at most 128 KiB each.
  assert (native_ufs_store_rd_ops - readOps == 5 && commands - before == 27);
  assert (resumed.present == 5 && resumed.has (pages - 1));
  // The final 512-byte request must preserve the other seven sectors of the last page.
  struct Sector {
    uint8_t bytes[512] = {};
    uint64_t read (uint64_t at, void *p, uint64_t n) { memcpy (p, bytes + at, n); return n; }
    uint64_t copy (uint64_t at, const void *p, uint64_t n) { memcpy (bytes + at, p, n); return n; }
  } sector;
  SeedDisk seed = {};
  seed.bytes = logicalBytes;
  bool error = false;
  Page stage;
  sector.bytes[511] = 0xa7;
  for (bool write : {true, false}) {
    if (!write) sector.bytes[511] = 0;
    assert (directDiskIO (seed, resumed, store, stage.data (), 1, write, logicalBytes - 512, 512, sector, &error) == 512);
    assert (!error && sector.bytes[511] == 0xa7);
    assert (directDiskIO (seed, resumed, store, stage.data (), 1, write, logicalBytes, 512, sector, &error) == 0);
  }
  assert (!memcmp (medium.at (logFirst - 1).data (), buffer.data (), 3584));
  const unsigned committed = writes;
  for (uint32_t rel : {1U, 257U, 513U, 769U, 801U}) {
    failLba = dataFirst + rel;
    assert (resumed.open (store, pages, identity, false, bitmap.data ()) == persist::Open::Failed);
    assert (!resumed.active && !resumed.present && writes == committed);
  }
  failLba = UINT32_MAX;
  assert (resumed.open (store, pages, identity, false, bitmap.data ()) == persist::Open::Resumed);
  assert (resumed.present == 5 && writes == committed);
  medium.at (dataFirst + 819).back () |= 0x80;
  assert (resumed.open (store, pages, identity, false, bitmap.data ()) == persist::Open::Failed);
}

static void testSplit (const RootLayout &layout, bool logFirstOpen)
{
  reset ();
  publish (layout);
  uint64_t first = 0, length = 0;
  for (unsigned copy : {0U, 1U, 5U, 9U}) {
    gpt[copy][16] ^= 1;
    assert (native_ufs_store_gpt_check () != 0);
    assert (!native_ufs_store_open (storeBlocks, &first, nullptr));
    assert (!native_ufs_log_open (&first, &length, nullptr));
    gpt[copy][16] ^= 1;
  }
  snapshot = true;
  assert (!native_ufs_store_open (storeBlocks, &first, nullptr) && !q8b_snapshot_open (1));
  snapshot = false;
  assert (!gStoreOpen && !gLogOpen && !first && !writes);
  for (bool log : {logFirstOpen, !logFirstOpen}) {
    if (log) {
      assert (native_ufs_log_open (&first, &length, nullptr));
      assert (first == logFirst && length == 8192 && gLogFirst == logFirst && gLogBlocks == length);
      assert (!native_ufs_log_open (nullptr, nullptr, nullptr));
      if (logFirstOpen) assert (!hostInWindow (logFirst - 1, 1));
    } else {
      for (uint64_t n : {uint64_t (0), persist::windowBlocks (2621440), storeBlocks - 1, storeBlocks + 1, UINT64_MAX})
        assert (!native_ufs_store_open (n, nullptr, nullptr) && !gStoreOpen);
      assert (native_ufs_store_open (storeBlocks, &first, nullptr));
      assert (first == dataFirst && gStoreFirst == dataFirst && gStoreBlocks == storeBlocks);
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
  for (uint32_t lba : {0U, 255U, 256U, 131328U, dataFirst - 1, logEnd, 31246335U})
    assert (!hostInWindow (lba, 1));
  assert (!hostInWindow (logFirst - 1, 2) && !hostInWindow (logEnd - 1, 2));
  assert (commands == before);
  if (logFirstOpen) testOverlay ();
  assert (native_ufs_log_write (0, 1, buffer.data ()) && native_ufs_log_write (8191, 1, buffer.data ()));
  assert (native_ufs_log_sync () && medium.count (logFirst) && medium.count (logEnd - 1));
  assert (!native_ufs_store_gpt_check ());
}

int main (int argc, char **argv)
{
  assert (argc == 4);
  const std::string mode = argv[1];
  reserveMiB = strtoull (argv[2], nullptr, 10);
  persistMode = strtoull (argv[3], nullptr, 10);
  rootLba = mode == "dual" ? 23658752 : 131328;
  reset ();
  makeManifest ();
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
  if (mode == "split") {
    testRoot (layout);
    testSplit (layout, true);
    testSplit (layout, false);
    return 0;
  }
  publish (layout);
  uint64_t first = 0, length = 0;
  if (mode == "legacy" || mode == "dual") {
    assert (!layout.q8bV2 && layout.userdataFirst == rootLba && layout.userdataLast == logEnd - 1);
    assert (native_ufs_store_open (2621521, &first, &why) && first == 28362415);
    assert (native_ufs_log_open (&first, &length, &why) && first == logFirst && length == 8192);
    assert (native_ufs_export_blocks () == 65536 && native_ufs_export_write (0, 1, buffer.data ()));
    assert (medium.count (31172352) && !hostInWindow (31172351, 1));
  } else {
    assert (!native_ufs_store_open (layout.q8bV2 ? storeBlocks : 2621521, nullptr, &why));
    assert (!gStoreOpen && !gStoreRegionBlocks && !writes);
    assert (native_ufs_log_open (&first, &length, &why) == (mode != "reserve"));
    assert (!native_ufs_export_blocks ());
  }
}
