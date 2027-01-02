// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Small host substitutes for the IOKit interfaces used by NativeUfsData.h.
// The registry objects are owned by each test, including all property values.
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <sys/param.h>
#ifndef __APPLE__
#include <sys/sysmacros.h>
#endif

using UInt64 = uint64_t;
using UInt32 = uint32_t;
using IOOptionBits = uint32_t;
constexpr unsigned kIODirectionIn = 1, kIODirectionOut = 2, kIOStorageOptionForceUnitAccess = 1;
constexpr unsigned kIOServiceRegisteredState = 2, gIOServicePlane = 1, kIORegistryIterateRecursively = 1;
constexpr auto kIOMediaWritableKey = "Writable", kIOBSDNameKey = "BSD Name";
constexpr auto kIOBSDMajorKey = "BSD Major", kIOBSDMinorKey = "BSD Minor";
static void IOLog (const char *, ...) {}
static void IOSleep (unsigned) {}
static void *IOMallocAligned (size_t bytes, size_t alignment) { return aligned_alloc (alignment, bytes); }
static void IOFreeAligned (void *memory, size_t) { free (memory); }

struct IOLock {
  std::mutex mutex;
  std::condition_variable wake;
  std::atomic<unsigned> waiting {0};
};
static std::atomic<unsigned> sleepers;
static IOLock *IOLockAlloc () { return new IOLock; }
static void IOLockFree (IOLock *lock) { delete lock; }
static void IOLockLock (IOLock *lock) {
  ++lock->waiting;
  lock->mutex.lock ();
  --lock->waiting;
}
static void IOLockUnlock (IOLock *lock) { lock->mutex.unlock (); }
static void IOLockSleep (IOLock *lock, void *, int) {
  std::unique_lock<std::mutex> held (lock->mutex, std::adopt_lock);
  ++sleepers;
  lock->wake.wait (held);
  --sleepers;
  held.release ();
}
static void IOLockWakeup (IOLock *lock, void *, bool one) {
  if (one) lock->wake.notify_one ();
  else lock->wake.notify_all ();
}

struct IOMemoryDescriptor {
  std::vector<uint8_t> data;
  unsigned direction = kIODirectionIn;
  bool shortCopy = false;
  uint64_t getLength () const { return data.size (); }
  unsigned getDirection () const { return direction; }
  size_t readBytes (size_t offset, void *out, size_t length) {
    assert (offset + length <= data.size ());
    memcpy (out, data.data () + offset, length);
    return length - shortCopy;
  }
  size_t writeBytes (size_t offset, const void *in, size_t length) {
    assert (offset + length <= data.size ());
    memcpy (data.data () + offset, in, length);
    return length - shortCopy;
  }
};
struct IOStorageAttributes { unsigned options; };
struct IOStorageCompletion {
  void *target;
  void (*action) (void *, void *, IOReturn, uint64_t);
  void *parameter;
};

#define OSDeclareDefaultStructors(type)
#define OSDefineMetaClassAndStructors(type, base)
#define OSDynamicCast(type, value) dynamic_cast<type *> (value)
enum { OSNoRetain, OSRetain };
template <class T> struct OSSharedPtr {
  T *ptr = nullptr;
  OSSharedPtr () = default;
  OSSharedPtr (T *p, int) : ptr (p) {}
  void reset (T *p, int) { ptr = p; }
  T *get () const { return ptr; }
  T *operator-> () const { return ptr; }
  explicit operator bool () const { return ptr != nullptr; }
};
struct OSObject { virtual ~OSObject () = default; };
static OSObject writableYes, writableNo;
static OSObject *const kOSBooleanTrue = &writableYes, *const kOSBooleanFalse = &writableNo;
struct OSString : OSObject {
  std::string value;
  unsigned getLength () const { return static_cast<unsigned> (value.size ()); }
  const char *getCStringNoCopy () const { return value.c_str (); }
};
struct OSNumber : OSObject {
  uint64_t value = 0;
  unsigned bits = 64;
  unsigned numberOfBits () const { return bits; }
  uint64_t unsigned64BitValue () const { return value; }
  uint32_t unsigned32BitValue () const { return static_cast<uint32_t> (value); }
};
#if __has_include(<QcomMacosRecoveryBuild.h>)
constexpr IOReturn kIOReturnNotPrivileged = 0xe00002c1, kIOReturnNotPermitted = 0xe00002e2;
static bool administrator = true;
static void *current_task () { return &administrator; }
constexpr auto kIOClientPrivilegeAdministrator = "root";
struct IOUserClient {
  static IOReturn clientHasPrivilege (void *task, const char *privilege) {
    assert (task == current_task () && !strcmp (privilege, "root"));
    return administrator ? kIOReturnSuccess : kIOReturnNotPrivileged;
  }
};
struct OSDictionary : OSObject {
  std::map<std::string, OSObject *> entries;
  size_t getCount () const { return entries.size (); }
  OSObject *getObject (const char *key) { return entries.count (key) ? entries.at (key) : nullptr; }
};
#endif
struct IORegistryEntry : OSObject {
  IORegistryEntry *parent = nullptr;
  std::string type;
  bool media = false;
  std::map<std::string, OSObject *> properties;
  std::vector<IORegistryEntry *> descendants;
  bool metaCast (const char *name) const { return name == type || (media && !strcmp (name, "IOMedia")); }
  IORegistryEntry *copyParentEntry (unsigned) { return parent; }
  OSObject *copyProperty (const char *key) { return properties[key]; }
#if __has_include(<QcomMacosRecoveryBuild.h>)
  std::map<std::string, OSNumber> numbers;
  bool setProperty (const char *key, OSObject *value) { properties[key] = value; return true; }
  bool setProperty (const char *key, UInt64 value, unsigned bits) {
    numbers[key].value = value;
    numbers[key].bits = bits;
    return setProperty (key, &numbers[key]);
  }
  void removeProperty (const char *key) { properties.erase (key); }
  virtual IOReturn setProperties (OSObject *) { return kIOReturnUnsupported; }
#endif
};
struct IORegistryIterator {
  std::vector<IORegistryEntry *> entries;
  size_t next = 0;
  bool valid = true;
  bool isValid () const { return valid; }
  static IORegistryIterator *iterateOver (IORegistryEntry *disk, unsigned, unsigned) {
    static IORegistryIterator iterator;
    iterator.entries = disk->descendants;
    iterator.next = 0;
    return &iterator;
  }
  IORegistryEntry *getNextObject () { return next < entries.size () ? entries[next++] : nullptr; }
};
struct IOService : IORegistryEntry {
  bool inactive = false, publish = true;
  unsigned state = 0;
  IOReturn quiet = kIOReturnSuccess;
  bool isInactive () const { return inactive; }
  unsigned getState () const { return state; }
  IOReturn waitQuiet (uint64_t timeout) const { assert (timeout > 0); return quiet; }
  void registerService () { if (publish) state |= kIOServiceRegisteredState; }
  virtual bool start (IOService *) { return true; }
  virtual void stop (IOService *) { inactive = true; }
  virtual void free () {}
};
struct NativeUfs : IOService {};
static bool identifyInternalFlash (IOService *) { return true; }
struct IOBlockStorageDevice : IOService {
  virtual IOReturn doEjectMedia () = 0;
  virtual IOReturn doFormatMedia (UInt64) = 0;
  virtual UInt32 doGetFormatCapacities (UInt64 *, UInt32) const = 0;
  virtual char *getVendorString () = 0;
  virtual char *getProductString () = 0;
  virtual char *getRevisionString () = 0;
  virtual char *getAdditionalDeviceInfoString () = 0;
  virtual IOReturn reportBlockSize (UInt64 *) = 0;
  virtual IOReturn reportMaxValidBlock (UInt64 *) = 0;
  virtual IOReturn reportMediaState (bool *, bool *) = 0;
  virtual IOReturn reportEjectability (bool *) = 0;
  virtual IOReturn reportRemovability (bool *) = 0;
  virtual IOReturn reportWriteProtection (bool *) = 0;
  virtual IOReturn getWriteCacheState (bool *) = 0;
  virtual IOReturn setWriteCacheState (bool) = 0;
  virtual IOReturn doSynchronizeCache () = 0;
  virtual IOReturn doSynchronize (UInt64, UInt64, IOOptionBits) = 0;
  virtual IOReturn doAsyncReadWrite (IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) = 0;
};

extern "C" {
volatile uint32_t native_data_persist_state, native_data_persist_header;
volatile uint32_t native_data_persist_gpt, native_data_persist_gpt_after;
volatile uint64_t native_data_persist_first_lba, native_data_persist_pages;
volatile uint64_t native_data_persist_loaded, native_data_persist_writes;
volatile uint64_t native_data_persist_syncs, native_data_persist_errors;
}
