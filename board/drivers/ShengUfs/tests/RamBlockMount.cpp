// SPDX-License-Identifier: BSD-2-Clause-Patent
// check_qcom_macos_layout.py extracts the patched NativeRamBlock methods. Only the
// kernel environment and the medium are replaced for deterministic faults.
#include "TrialHost.inc"
#include "DirectDisk.h"
#include <utility>

struct IOLock { bool held = false; };
struct IORWLock : IOLock {};
static void IOLockLock(IOLock *lock) { assert(!lock->held); lock->held = true; }
static void IOLockUnlock(IOLock *lock) { assert(lock->held); lock->held = false; }
static void IOLockFree(IOLock *lock) { assert(!lock->held); delete lock; }
static void IORWLockFree(IORWLock *lock) { assert(!lock->held); delete lock; }
static void IORWLockRead(IORWLock *lock) { IOLockLock(lock); }
static void IORWLockWrite(IORWLock *lock) { IOLockLock(lock); }
static void IORWLockUnlock(IORWLock *lock) { IOLockUnlock(lock); }
static void IOLockWakeup(IOLock *, void *, bool) {}
static void IOLockSleep(IOLock *, void *, int) { assert(false); }
static uint64_t mach_absolute_time() { return 1; }
using IOReturn = int;
enum { kIOReturnSuccess = 0, kIOReturnNotReady, kIOReturnIOError, kIODirectionOut, THREAD_UNINT };
struct IOBlockStorageDevice {
  virtual IOReturn doSynchronizeCache() = 0;
  void free() {}
};
struct IOMemoryDescriptor {
  uint8_t page[4096] = {};
  bool writing = true;
  int getDirection() { return writing ? kIODirectionOut : 0; }
  uint64_t readBytes(uint64_t pos, void *out, uint64_t bytes) {
    assert(pos + bytes <= sizeof(page));
    memcpy(out, page + pos, bytes);
    return bytes;
  }
  uint64_t writeBytes(uint64_t pos, const void *in, uint64_t bytes) {
    assert(pos + bytes <= sizeof(page));
    memcpy(page + pos, in, bytes);
    return bytes;
  }
};
using thread_call_t = void *;
static thread_call_t thread_call_allocate(void (*)(), void *ctx) { return ctx; }
static void thread_call_cancel_wait(thread_call_t) {}
static void thread_call_free(thread_call_t) {}
static bool refused;
static void IOLog(const char *format, ...) {
  if (strstr(format, "persistent store refused:")) refused = true;
}

#ifndef __APPLE__
#define weak_import weak
#endif
extern "C" {
#include "RamGlobals.inc"
}

constexpr uint64_t fullPages = 26806988;
static_assert(persist::kQcomMacosDataPages == fullPages);
constexpr uint64_t legacyPages = 2621440;
static struct Medium {
  uint64_t pages;
  unsigned mode = 2;
  bool reject = false, init = false, fua = true;
  unsigned gptChecks = 0, opens = 0, writes = 0, syncs = 0;
  unsigned failGpt = 0, failRead = 0, failWrite = 0, failSync = 0;
  std::vector<std::pair<uint64_t, uint32_t>> reads;
  std::vector<uint8_t> bytes;
} disk;

static bool PE_parse_boot_argn(const char *key, void *out, size_t bytes) {
  if ((!disk.init || strcmp(key, "data-init-empty")) && (!disk.fua || strcmp(key, "data-fua"))) return false;
  assert(bytes == sizeof(uint32_t));
  *static_cast<uint32_t *>(out) = 1;
  return true;
}

struct NativeRamBlock : IOBlockStorageDevice {
  static void flushTimer() { assert(false); }
  void armFlush() { assert(false); }
#include "RamAttach.inc"
  void free();
};
#include "RamDirect.inc"
#include "RamFree.inc"

extern "C" unsigned native_ufs_store_mode() { return disk.mode; }
extern "C" unsigned native_ufs_store_gpt_check() { return ++disk.gptChecks == disk.failGpt ? 8 : 0; }
extern "C" int native_ufs_store_open(uint64_t blocks, uint64_t *first, const char **why) {
  ++disk.opens;
  assert(blocks == persist::windowBlocks(disk.pages));
  *why = "injected refusal";
  if (disk.reject) return 0;
  *first = 4430080;
  return 1;
}

extern "C" int native_ufs_store_read(uint64_t block, uint32_t n, void *dst) {
  assert(n && n <= 256 && (block + n) * 4096 <= disk.bytes.size());
  disk.reads.emplace_back(block, n);
  if (disk.reads.size() == disk.failRead) return 0;
  memcpy(dst, disk.bytes.data() + block * 4096, n * 4096);
  return 1;
}

extern "C" int native_ufs_store_readv(const NativeUfsStoreRun *runs, uint32_t count) {
  for (uint32_t i = 0; i < count; ++i) {
    if (!native_ufs_store_read(runs[i].rel, runs[i].blocks, runs[i].dst)) return 0;
  }
  return 1;
}

extern "C" int native_ufs_store_write(uint64_t block, uint32_t n, const void *src) {
  assert(disk.opens == 1 && disk.mode == 2);
  assert((disk.gptChecks == 1 && disk.init) || disk.gptChecks == 2);
  assert(n && (block + n) * 4096 <= disk.bytes.size());
  if (++disk.writes == disk.failWrite) return 0;
  memcpy(disk.bytes.data() + block * 4096, src, n * 4096);
  return 1;
}
extern "C" int native_ufs_store_write_cached(uint64_t, uint32_t, const void *) { assert(false); return 0; }
extern "C" int native_ufs_store_sync() { return ++disk.syncs != disk.failSync; }

struct Fixture {
  NativeRamBlock ram;
  explicit Fixture(uint64_t pages = fullPages) {
    assert(!outstanding);
    disk = {};
    refused = false;
    disk.pages = pages;
    // Only the header, bitmap and one page need backing storage.
    disk.bytes.resize((2 + persist::bitmapBlocks(pages)) * 4096);
    ram.gate = new IOLock;
    uint8_t packed[32] = {};
    memcpy(packed, "DBRDISK1", 8);
    persist::put32(packed + 8, 1);
    persist::put32(packed + 12, 4096);
    persist::put64(packed + 16, pages * 4096);
    uint64_t nonzero = 0;
    assert(ramPackedLayout(packed, sizeof(packed), &ram.sparse.bytes));
    assert(seedCountNonzero(packed, sizeof(packed), &nonzero) && !nonzero);
    ram.capacity = ram.sparse.bytes / 512;
    ram.online = true;
    ram.seedHash[0] = 0x76;
    ram.isBig = ram.sparse.bytes > (2ULL << 30);
    if (ram.isBig) ram.big.bytes = ram.sparse.bytes;
    else ram.sparse.pages = static_cast<uint8_t **>(IOMallocZero(pages * sizeof(uint8_t *)));
    persist::encodeHeader(disk.bytes.data(), pages, ram.seedHash, 1);
    native_ram_block_ready = 1;
    native_data_persist_state = 0;
    native_data_persist_gpt = 0xff;
    native_data_persist_gpt_after = 0xff;
    native_data_persist_loaded = 0;
    native_data_persist_present = 0;
    native_data_write_back = 0;
  }
  ~Fixture() {
    ram.free();
    allocationLimit = UINT32_MAX;
    assert(!outstanding);
  }
  void initialize() {
    disk.init = true;
    memset(disk.bytes.data(), 0, 4096);
    memcpy(disk.bytes.data(), "Q8BINIT2", 8);
  }
  void set(uint64_t page) {
    assert(page < 32768 * persist::bitmapBlocks(disk.pages));
    disk.bytes[4096 + page / 8] |= uint8_t(1U << (page % 8));
  }
  bool selected() {
    uint64_t base = 0, length = 0;
    uint8_t digest[32] = {};
    const bool ok = ram.seedInfo(&base, &length, digest);
    if (ok) assert(!base && length == disk.pages * 4096 && !memcmp(digest, ram.seedHash, 32));
    return ok;
  }
  void refuse(unsigned state = 4) {
    assert(ram.online && !selected());
    ram.attachStore();
    assert(refused && !selected() && !ram.online && !native_ram_block_ready && ram.storeAttached);
    assert(!ram.direct && !ram.overlay.active && !ram.stageCount && !ram.writeBack && !ram.flushCall);
    assert(native_data_persist_state == state && !native_data_persist_present);
    const unsigned calls = disk.gptChecks + disk.opens + disk.writes + disk.syncs + disk.reads.size();
    // A second lookup cannot reopen the device or turn a prior refusal into a seed-only mount.
    ram.attachStore();
    assert(!selected() && calls == disk.gptChecks + disk.opens + disk.writes + disk.syncs + disk.reads.size());
  }
};

static void testResume() {
  Fixture f;
  for (uint64_t page : {0ULL, 7ULL, 8ULL, 63ULL, 64ULL, 32767ULL, 32768ULL, 8388607ULL,
                        8388608ULL, 16777216ULL, 25165824ULL, 26806987ULL}) f.set(page);
  const std::vector<std::pair<uint64_t, uint32_t>> expected = {
    {0, 1}, {1, 256}, {257, 256}, {513, 256}, {769, 51}
  };
  assert(!f.selected());
  f.ram.attachStore();
  assert(f.selected() && native_data_persist_state == 2 && f.ram.overlay.active && f.ram.direct);
  assert(disk.reads == expected && native_data_persist_loaded == 820 && native_data_persist_present == 12);
  assert(f.ram.overlay.has(fullPages - 1) && !f.ram.overlay.has(fullPages - 2));
  assert(!disk.writes && !disk.syncs && disk.gptChecks == 2 && !f.ram.writeBack);
  f.ram.attachStore();
  assert(f.selected() && disk.opens == 1 && disk.reads == expected);
  f.ram.directFailed = true;
  assert(!f.selected());
}

static void testBitmapEdges() {
  // Use a deliberately unaligned output pointer. Include exact byte, word,
  // bitmap block and transfer boundaries, plus a fully populated split disk.
  const uint64_t counts[] = {1, 7, 8, 9, 63, 64, 65, 32767, 32768, 32769, 524288,
                             8388607, 8388608, 8388609, fullPages};
  for (uint64_t pages : counts) {
    Fixture f(pages);
    const uint64_t blocks = persist::bitmapBlocks(pages);
    const size_t bytes = blocks * 4096;
    std::vector<uint8_t> out(bytes + 2, 0x5a);
    uint8_t *stored = disk.bytes.data() + 4096;
    memset(stored, 0xff, pages / 8);
    if (pages % 8) stored[pages / 8] = uint8_t((1U << (pages % 8)) - 1);
    NativeRamBlock::StoreOps ops;
    persist::Overlay overlay;
    auto open = [&] { return overlay.open(ops, pages, f.ram.seedHash, false, out.data() + 1); };
    assert(open() == persist::Open::Resumed && overlay.active && overlay.present == pages);
    assert(disk.reads.size() == 1 + (blocks + 255) / 256 && !memcmp(out.data() + 1, stored, bytes));
    if (pages < bytes * 8) {
      f.set(pages);
      assert(open() == persist::Open::Failed && !overlay.active && !overlay.present);
    }
    assert(out.front() == 0x5a && out.back() == 0x5a && !disk.writes);
  }
}

static void testFailures() {
  {
    Fixture f;
    disk.init = true;
    f.set(4);
    memset(disk.bytes.data(), 0, 4096);
    f.refuse(7);
    assert(!disk.writes && disk.bytes[4096] == 16);
  }
  {
    Fixture f;
    f.initialize();
    disk.init = false;
    f.refuse(7);
    assert(!disk.writes);
  }
  {
    Fixture f;
    f.initialize();
    disk.bytes[4095] = 1;
    f.refuse();
    assert(!disk.writes);
  }
  {
    Fixture f;
    f.refuse();  // A committed user volume can never have an empty map.
    assert(!disk.writes && disk.reads.size() == 5);
  }
  for (unsigned offset : {56U, 64U, 4095U}) {
    Fixture f;
    f.set(0);
    disk.bytes[offset] ^= 1;
    persist::put32(disk.bytes.data() + 60, persist::crc32(disk.bytes.data(), 60));
    f.refuse();
    assert(!disk.writes && disk.reads.size() == 1);
  }
  for (unsigned mode : {0U, 1U}) {
    Fixture f;
    disk.mode = mode;
    f.set(0);
    f.refuse();
    assert(!disk.gptChecks && !disk.opens && disk.reads.empty() && !disk.writes);
  }
  {
    Fixture f;
    disk.init = true;
    memset(disk.bytes.data(), 0, 4096);
    disk.failGpt = 1;
    f.refuse();
    assert(native_data_persist_gpt == 8 && native_data_persist_gpt_after == 0xff);
    assert(!disk.opens && disk.reads.empty() && !disk.writes && !disk.syncs);
  }
  {
    Fixture f;
    disk.reject = true;
    f.refuse();
    assert(disk.opens == 1 && disk.reads.empty() && !disk.writes);
  }
  for (unsigned limit : {0U, 1U}) {
    Fixture f;
    allocationLimit = limit;
    f.refuse();
    assert(disk.reads.empty() && !disk.writes);
  }
  for (unsigned call = 1; call <= 5; ++call) {
    Fixture f;
    f.set(0);
    disk.failRead = call;
    f.refuse();
    assert(disk.reads.size() == call && !disk.writes && !disk.syncs);
  }
  for (uint64_t page : {fullPages, fullPages + 3, fullPages + 4, 819 * uint64_t(32768) - 1}) {
    Fixture f;
    f.set(page);
    f.refuse();
    assert(!disk.writes && !disk.syncs);
  }
  for (unsigned offset : {0U, 24U, 60U}) {
    Fixture f;
    disk.init = true;
    disk.bytes[offset] ^= 1;
    if (offset == 24) persist::put32(disk.bytes.data() + 60, persist::crc32(disk.bytes.data(), 60));
    f.refuse(7);
    assert(!disk.writes && !disk.syncs);
  }
  for (bool blank : {false, true}) {
    Fixture f;
    disk.init = true;
    disk.fua = false;
    if (blank) f.initialize();
    else f.set(0);
    disk.failGpt = 2;
    f.refuse();
    assert(native_data_persist_gpt == 0 && native_data_persist_gpt_after == 8);
    assert(disk.writes == (blank ? 2U : 0U) && !native_data_write_back);
  }
  for (unsigned call : {1U, 2U}) {
    for (bool sync : {false, true}) {
      Fixture f;
      f.initialize();
      if (sync) disk.failSync = call;
      else disk.failWrite = call;
      f.refuse();
      assert(disk.writes == call && disk.syncs == (sync ? call : call - 1));
    }
  }
}

static void testCompatibility() {
  {
    Fixture f;
    f.initialize();
    f.ram.attachStore();
    assert(f.selected() && native_data_persist_state == 3 && disk.writes == 2 && disk.syncs == 2);
  }
  {
    Fixture f(legacyPages);
    disk.init = true;
    memset(disk.bytes.data(), 0, 4096);
    f.ram.attachStore();
    assert(f.selected() && native_data_persist_state == 3 && disk.writes == 2);
  }
  {
    Fixture f(legacyPages);
    disk.fua = false;
    f.set(legacyPages - 1);
    f.ram.attachStore();
    assert(f.selected() && f.ram.direct && f.ram.writeBack && f.ram.stageCount == 16);
    assert(disk.reads.size() == 2 && disk.reads.back().second == 80 && native_data_persist_present == 1);
  }
  {
    Fixture f(legacyPages);
    disk.mode = 0;
    assert(f.ram.trial.open(f.ram.big, 2ULL << 30));
    f.ram.attachStore();
    assert(f.selected() && f.ram.storeAttached && !f.ram.direct && !native_data_persist_state);
    assert(!disk.opens && !disk.gptChecks && disk.reads.empty() && !disk.writes);
  }
  for (unsigned mode : {0U, 1U, 2U}) {
    Fixture f(9);
    disk.mode = mode;
    disk.reject = mode == 2;
    f.set(0);
    disk.bytes[8192] = 0x81;
    f.ram.attachStore();
    assert(f.selected() && !f.ram.direct && !disk.writes);
    if (mode == 1) assert(native_data_persist_state == 6 && f.ram.sparse.pages[0][0] == 0x81);
    else assert(!f.ram.sparse.pages[0]);
  }
}

static void testWriteThrough() {
  for (unsigned failure : {0U, 1U, 2U}) {
    Fixture f;
    f.set(5);
    NativeRamBlock &ram = f.ram;
    ram.bitLock = new IOLock;
    ram.flushMutex = new IOLock;
    ram.flushRw = new IORWLock;
    ram.poolLock = new IOLock;
    ram.rangeLock = new IOLock;
    ram.attachStore();
    assert(f.selected() && !ram.writeBack);
    disk.failWrite = failure;
    IOMemoryDescriptor buffer;
    buffer.page[35] = 0xc7;
    uint64_t actual = 0, waited = 0;
    auto io = [&] { return ram.directReadWrite(&buffer, 0, 4096, &actual, &waited); };
    if (!failure) {
      assert(io() == kIOReturnSuccess && actual == 4096 && ram.overlay.has(0));
      assert(disk.bytes[4096] == 33 && ram.doSynchronizeCache() == kIOReturnSuccess);
      buffer = {};
      buffer.writing = false;
      assert(io() == kIOReturnSuccess && buffer.page[35] == 0xc7);
      continue;
    }
    assert(io() == kIOReturnIOError && actual == 0 && !f.selected());
    assert(!ram.overlay.has(0) && disk.bytes[4096] == 32 && disk.writes == failure);
    assert(ram.doSynchronizeCache() == kIOReturnIOError && io() == kIOReturnIOError);
    buffer.writing = false;
    assert(io() == kIOReturnIOError && disk.reads.size() == 5 && disk.writes == failure);
  }
}

int main() {
  testResume();
  testBitmapEdges();
  testWriteThrough();
  testFailures();
  testCompatibility();
  puts("PASS: patched NativeRamBlock attach/seedInfo, 819 bitmap blocks in 4 batches, 15 bitmap sizes, GPT and I/O refusals, small disks and RAM trial");
}
