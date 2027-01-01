// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Included by NativeUfs.cpp so the source storage runtime registers this
// metaclass with its deferred IOBlockStorageDevice parent.

// SourceStorage holds the startup reference for the lifetime of this boot.
static IOService *gNativeApfsDevice;
#if __has_include(<Q8BRecoveryBuild.h>)
class NativeUfsData;
static NativeUfsData *gRecoveryDevice;
extern "C" void q8b_recovery_shutdown (void);
#endif

extern "C" int native_q8b_apfs_active (void)
{
  return __atomic_load_n (&gNativeApfsDevice, __ATOMIC_ACQUIRE) != nullptr;
}

// kern_exec asks for this proof only when the native APFS volume is larger
// than the 1 TiB ceiling of the memory-backed provider.
extern "C" int native_q8b_nvme_data_size_valid (uint64_t bytes)
{
  return gNvme.active () && native_q8b_apfs_active () &&
         bytes / q8bV3::kBlockBytes == q8bV3::dataBlocks () && !(bytes % q8bV3::kBlockBytes);
}

class NativeUfsData : public IOBlockStorageDevice {
  OSDeclareDefaultStructors (NativeUfsData)
  // One 128 KiB buffer per in-flight request, independent of disk capacity.
  // A pending flush closes admission until all borrowed buffers return.
  IOLock *gate = nullptr;
  uint8_t *stages[kRegionSlots] = {};
  uint32_t allocated = 0, available = 0;
  unsigned flushers = 0;
  bool online = false;
  bool forceUnitAccess = false;
  enum class Flush { Sync, Stop, Complete };
  IOReturn flush (Flush purpose);
#if __has_include(<Q8BRecoveryBuild.h>)
  // Account for the installer's full blank pass without holding up boot for a
  // second disk scan. Merge overlapping probes and out-of-order completions.
  // A gap can never be filled by counting duplicate reads. Excess fragmentation
  // loses proof of coverage, never permission to overwrite an unchecked block.
  struct BlankScan {
    struct Range { uint64_t first, end; };
    Range ranges[4 * kRegionSlots];
    unsigned used = 0;

    void observe (uint64_t first, uint64_t count)
    {
      uint64_t end = first + count;
      for (unsigned i = 0; i < used;) {
        const Range range = ranges[i];
        if (first > range.end || end < range.first) {
          ++i;
          continue;
        }
        if (range.first < first) first = range.first;
        if (range.end > end) end = range.end;
        ranges[i] = ranges[--used];
      }
      if (used < sizeof (ranges) / sizeof (ranges[0])) ranges[used++] = { first, end };
    }

    bool complete () const
    {
      return used == 1 && !ranges[0].first && ranges[0].end == q8bV3::dataBlocks ();
    }
  };
  BlankScan scan;
  bool failed = false;
  friend void q8b_recovery_shutdown (void);
  // RAM Data owns the normal persistence counters and mount callbacks.
  void nativeApfsError (uint32_t) { failed = true; }
#endif
public:
  bool start (IOService *provider) override;
  void stop (IOService *provider) override;
  void free () override;
  IOReturn doEjectMedia () override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia (UInt64) override { return kIOReturnUnsupported; }
  UInt32 doGetFormatCapacities (UInt64 *, UInt32) const override { return 0; }
  char *getVendorString () override { return const_cast<char *> ("Native"); }
  char *getProductString () override { return const_cast<char *> ("Q8B native APFS Data"); }
  char *getRevisionString () override { return const_cast<char *> ("1.0"); }
  char *getAdditionalDeviceInfoString () override { return const_cast<char *> (gNvme.active () ? "NVMe macos-data" : "UFS LUN 0 macos-data"); }
  IOReturn reportBlockSize (UInt64 *value) override { *value = q8bV3::kBlockBytes; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock (UInt64 *value) override { *value = q8bV3::dataBlocks () - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState (bool *present, bool *changed) override {
    *present = __atomic_load_n (&online, __ATOMIC_ACQUIRE);
    if (changed) *changed = false;
    return kIOReturnSuccess;
  }
  IOReturn reportEjectability (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportRemovability (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection (bool *value) override { *value = gNvme.writeProtected (); return kIOReturnSuccess; }
  IOReturn getWriteCacheState (bool *value) override { *value = !forceUnitAccess; return kIOReturnSuccess; }
  IOReturn setWriteCacheState (bool) override { return kIOReturnUnsupported; }
  IOReturn doSynchronizeCache () override { return flush (Flush::Sync); }
  IOReturn doSynchronize (UInt64 block, UInt64 count, IOOptionBits) override {
    if (block >= q8bV3::dataBlocks () || count > q8bV3::dataBlocks () - block) return kIOReturnBadArgument;
    return flush (Flush::Sync);
  }
#if __has_include(<Q8BRecoveryBuild.h>)
  IOReturn setProperties (OSObject *properties) override;
#endif
  IOReturn doAsyncReadWrite (IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) override;
};
OSDefineMetaClassAndStructors (NativeUfsData, IOBlockStorageDevice)

bool NativeUfsData::start (IOService *provider)
{
  if (!OSDynamicCast (NativeUfs, provider) || native_q8b_apfs_active () ||
      !IOBlockStorageDevice::start (provider)) return false;
  gate = IOLockAlloc ();
  if (gate && identifyInternalFlash (this)) {
    for (unsigned i = 0; i < kRegionSlots; ++i) {
      stages[i] = static_cast<uint8_t *> (IOMallocAligned (kDataMax, q8bV3::kBlockBytes));
      if (!stages[i]) break;
      allocated |= 1U << i;
    }
  }
  const char *failure = allocated ? openNativeApfs (stages[0]) : "Data resources unavailable";
#if __has_include(<Q8BRecoveryBuild.h>)
  if (!failure && (!setProperty ("autodiskmount", kOSBooleanFalse) ||
                   !setProperty ("Q8BRecoveryFirstBlock", q8bV3::kData.first, 64) ||
                   !setProperty ("Q8BRecoveryBlockCount", q8bV3::dataBlocks (), 64) ||
                   !setProperty ("Q8BRecoveryInitialize", kOSBooleanTrue))) failure = "Recovery grant publication";
#endif
  if (failure) {
    IOLog ("Q8B native APFS Data refused: %s\n", failure);
    nativeApfsError (4);
    IOBlockStorageDevice::stop (provider);
    return false;
  }
  uint64_t fua = 0;
  forceUnitAccess = gNvme.active () || (PE_parse_boot_argn ("data-fua", &fua, sizeof (fua)) && fua == 1);
  available = allocated;
  __atomic_store_n (&online, true, __ATOMIC_RELEASE);
  registerService ();
  // Matching is asynchronous. Wait only for device publication here. The
  // APFS volume and its BSD node are resolved later by the mount path.
  for (unsigned tick = 0; tick < 500 && !isInactive () && !(getState () & kIOServiceRegisteredState); ++tick)
    IOSleep (10);
  IOLockLock (gate);
  const bool published = online && !isInactive () && (getState () & kIOServiceRegisteredState);
  if (published) {
#if __has_include(<Q8BRecoveryBuild.h>)
    __atomic_store_n (&gRecoveryDevice, this, __ATOMIC_RELEASE);
#else
    // Matching may already have issued I/O. Keep any failure it reported.
    if (!native_data_persist_errors) __atomic_store_n (&native_data_persist_state, 2, __ATOMIC_RELEASE);
    __atomic_store_n (&gNativeApfsDevice, static_cast<IOService *> (this), __ATOMIC_RELEASE);
#endif
  }
  IOLockUnlock (gate);
  if (!published) {
    nativeApfsError (4);
    stop (provider);
    return false;
  }
  IOLog ("Q8B native APFS Data: first=%llu blocks=%llu block-size=%u fua=%u\n",
         q8bV3::kData.first, q8bV3::dataBlocks (), q8bV3::kBlockBytes, forceUnitAccess ? 1U : 0U);
  return true;
}

IOReturn NativeUfsData::doAsyncReadWrite (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                         IOStorageAttributes *attributes, IOStorageCompletion *completion)
{
  if (!buffer || !completion || !completion->action || !count || block >= q8bV3::dataBlocks () ||
      count > q8bV3::dataBlocks () - block || buffer->getLength () < count * q8bV3::kBlockBytes ||
      (buffer->getDirection () != kIODirectionIn && buffer->getDirection () != kIODirectionOut))
    return kIOReturnBadArgument;
  if (!gate) return kIOReturnNotReady;
  IOLockLock (gate);
  while (online && (!available || flushers)) IOLockSleep (gate, &available, THREAD_UNINT);
  if (!online) {
    IOLockUnlock (gate);
    return kIOReturnNotReady;
  }
  const unsigned index = static_cast<unsigned> (__builtin_ctz (available));
#if __has_include(<Q8BRecoveryBuild.h>)
  if (buffer->getDirection () == kIODirectionOut && !gStoreOpen && !failed) {
    if (!scan.complete ()) {
      IOLockUnlock (gate);
      return kIOReturnNotPermitted;
    }
    if (!q8bRecovery::enableWrites (stages[index])) failed = true;
  }
  if (failed) {
    IOLockUnlock (gate);
    return kIOReturnIOError;
  }
#endif
  available &= ~(1U << index);
  IOLockUnlock (gate);

  const bool fua = forceUnitAccess || (attributes && (attributes->options & kIOStorageOptionForceUnitAccess));
  uint64_t done = 0;
  const IOReturn status = nativeApfsTransfer (buffer, block, count, fua, stages[index], done);
  IOLockLock (gate);
  if (status != kIOReturnSuccess) nativeApfsError (5);
#if __has_include(<Q8BRecoveryBuild.h>)
  else if (!gStoreOpen && buffer->getDirection () == kIODirectionIn) scan.observe (block, count);
#endif
  available |= 1U << index;
  IOLockWakeup (gate, &available, !flushers);
  IOLockUnlock (gate);
  completion->action (completion->target, completion->parameter, status, done);
  return kIOReturnSuccess;
}

#if __has_include(<Q8BRecoveryBuild.h>)
IOReturn NativeUfsData::setProperties (OSObject *properties)
{
  if (IOUserClient::clientHasPrivilege (current_task (), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
    return kIOReturnNotPrivileged;
  auto *request = OSDynamicCast (OSDictionary, properties);
  if (!request || request->getCount () != 1) return kIOReturnBadArgument;
  const bool abort = request->getObject ("Q8BRecoveryAbort") != nullptr;
  auto *job = OSDynamicCast (OSNumber, request->getObject (abort ? "Q8BRecoveryAbort" : "Q8BRecoveryComplete"));
  if (!job || job->numberOfBits () != 64 || !q8bRecovery::boot.attempt ||
      job->unsigned64BitValue () != q8bRecovery::boot.attempt) return kIOReturnNotPermitted;
  return flush (abort ? Flush::Stop : Flush::Complete);
}
#endif

IOReturn NativeUfsData::flush (Flush purpose)
{
  if (!gate) return kIOReturnNotReady;
  const bool stopping = purpose != Flush::Sync;
  IOLockLock (gate);
#if __has_include(<Q8BRecoveryBuild.h>)
  if (purpose == Flush::Complete && (!online || isInactive () ||
      __atomic_load_n (&gRecoveryDevice, __ATOMIC_ACQUIRE) != this)) {
    IOLockUnlock (gate);
    return kIOReturnNotReady;
  }
#endif
  ++flushers;
  while (online && available != allocated) IOLockSleep (gate, &available, THREAD_UNINT);
  --flushers;
  IOReturn status = kIOReturnNotReady;
  if (online) {
    // Direct store writers do not borrow a stage. Serialize NVMe Flush
    // and, on stop, window closure with their final admission check.
    const bool serialize = gNvme.active () && !gHostPanic;
    if (serialize) IOLockLock (gStoreGptLock);
#if __has_include(<Q8BRecoveryBuild.h>)
    if (serialize && !gHostPanic && gNvme.flush ()) {
#else
    if (!gHostPanic && native_ufs_store_sync ()) {
      __atomic_fetch_add (&native_data_persist_syncs, 1, __ATOMIC_RELAXED);
#endif
      status = kIOReturnSuccess;
    } else {
      nativeApfsError (5);
      status = kIOReturnIOError;
    }
    if (stopping) {
      __atomic_store_n (&online, false, __ATOMIC_RELEASE);
#if __has_include(<Q8BRecoveryBuild.h>)
      const bool writable = gStoreOpen;
      __atomic_store_n (&gRecoveryDevice, static_cast<NativeUfsData *> (nullptr), __ATOMIC_RELEASE);
#else
      __atomic_store_n (&gNativeApfsDevice, static_cast<IOService *> (nullptr), __ATOMIC_RELEASE);
      if (native_data_persist_state == 2) __atomic_store_n (&native_data_persist_state, 0, __ATOMIC_RELEASE);
#endif
      closeNativeApfs ();
#if __has_include(<Q8BRecoveryBuild.h>)
      if (purpose == Flush::Complete && (!writable || failed || isInactive () || !q8bRecovery::confirm (stages[0])))
        status = kIOReturnIOError;
#endif
    }
    if (serialize) IOLockUnlock (gStoreGptLock);
  }
  IOLockWakeup (gate, &available, false);
  IOLockUnlock (gate);
#if __has_include(<Q8BRecoveryBuild.h>)
  if (stopping) removeProperty ("Q8BRecoveryInitialize");
#endif
  return status;
}

void NativeUfsData::stop (IOService *provider)
{
  flush (Flush::Stop);
  IOBlockStorageDevice::stop (provider);
}

#if __has_include(<Q8BRecoveryBuild.h>)
// Called from the RAM disk's clean reboot and power-off hook. Stop never
// synthesizes a completion receipt. A concurrent confirmation owns the GPT
// lock through its last readback, even after unpublishing the target.
extern "C" void q8b_recovery_shutdown (void)
{
  if (gHostPanic || !gNvme.active () || !__atomic_load_n (&gStoreGeometry.valid, __ATOMIC_ACQUIRE)) return;
  NativeUfsData *disk = __atomic_load_n (&gRecoveryDevice, __ATOMIC_ACQUIRE);
  if (disk && disk->flush (NativeUfsData::Flush::Stop) == kIOReturnIOError) return;
  IOLockLock (gStoreGptLock);
  // The GPT-only trial and a sealed target also need a final controller flush.
  if (!gHostPanic && !gStoreOpen && !gLogOpen && gNvme.flush ()) q8b_nvme_arm_shutdown ();
  IOLockUnlock (gStoreGptLock);
}
#endif

// Reboot must drain outstanding Data commands through the same barrier
// as filesystem sync. A stopped device has already drained its commands.
extern "C" int native_q8b_apfs_sync (void)
{
  IOService *disk = __atomic_load_n (&gNativeApfsDevice, __ATOMIC_ACQUIRE);
  return disk && static_cast<NativeUfsData *> (disk)->doSynchronizeCache () == kIOReturnSuccess;
}

void NativeUfsData::free ()
{
  // A timed-out controller may still own a DMA address until reset.
  if (!gHost.poisoned) {
    for (auto *stage : stages) if (stage) IOFreeAligned (stage, kDataMax);
  }
  if (gate) IOLockFree (gate);
  IOBlockStorageDevice::free ();
}

// Volume-group setup can attach System and Data to each other's containers.
// The primary provider chain continues to identify the physical backing disk.
static bool onNativeApfsDevice (IOService *media, IOService *disk)
{
  OSSharedPtr<IORegistryEntry> parent (media->copyParentEntry (gIOServicePlane), OSNoRetain);
  for (unsigned depth = 0; parent && depth < 64; ++depth) {
    if (parent.get () == disk) return true;
    if (parent->metaCast ("IOBlockStorageDevice")) return false;
    parent.reset (parent->copyParentEntry (gIOServicePlane), OSNoRetain);
  }
  return false;
}

extern "C" int native_q8b_apfs_volume (dev_t *device, char *path, size_t size, uint64_t *bytes)
{
  if (device) *device = NODEV;
  if (path && size) path[0] = 0;
  if (bytes) *bytes = 0;
  IOService *disk = __atomic_load_n (&gNativeApfsDevice, __ATOMIC_ACQUIRE);
  if (!disk || !device || !path || size < 6 || !bytes || disk->isInactive ()) return 0;

  // The mount hook makes one query. Let this disk's APFS and BSD matching
  // finish before deciding whether there is exactly one writable volume.
  if (disk->waitQuiet (5000000000ULL) != kIOReturnSuccess) return 0;
  OSSharedPtr<IORegistryIterator> children (IORegistryIterator::iterateOver (
      disk, gIOServicePlane, kIORegistryIterateRecursively), OSNoRetain);
  if (!children) return 0;
  OSSharedPtr<IOService> selected;
  while (IORegistryEntry *entry = children->getNextObject ()) {
    IOService *media = OSDynamicCast (IOService, entry);
    if (!media || media->isInactive () || !media->metaCast ("AppleAPFSVolume") ||
        !media->metaCast ("IOMedia") || !onNativeApfsDevice (media, disk)) continue;
    OSSharedPtr<OSObject> writable (media->copyProperty (kIOMediaWritableKey), OSNoRetain);
    if (writable.get () == kOSBooleanFalse) continue;
    if (writable.get () != kOSBooleanTrue || (selected && selected.get () != media)) return 0;
    selected.reset (media, OSRetain);
  }
  if (!children->isValid () || !selected) return 0;

  OSSharedPtr<OSObject> name (selected->copyProperty (kIOBSDNameKey), OSNoRetain);
  OSSharedPtr<OSObject> majorNumber (selected->copyProperty (kIOBSDMajorKey), OSNoRetain);
  OSSharedPtr<OSObject> minorNumber (selected->copyProperty (kIOBSDMinorKey), OSNoRetain);
  OSString *bsd = OSDynamicCast (OSString, name.get ());
  OSNumber *mjr = OSDynamicCast (OSNumber, majorNumber.get ());
  OSNumber *mnr = OSDynamicCast (OSNumber, minorNumber.get ());
  if (!bsd || !mjr || !mnr || mjr->unsigned64BitValue () > 255 || mnr->unsigned64BitValue () > 0xffffff ||
      !bsd->getLength () || bsd->getLength () > size - 6) return 0;
  const char *leaf = bsd->getCStringNoCopy ();
  if (!leaf || strlen (leaf) != bsd->getLength () || strncmp (leaf, "disk", 4)) return 0;
  const char *p = leaf + 4;
  for (;;) {
    if (*p < '0' || *p > '9') return 0;
    do { ++p; } while (*p >= '0' && *p <= '9');
    if (!*p) break;
    if (*p++ != 's') return 0;
  }
  const dev_t candidate = makedev (mjr->unsigned32BitValue (), mnr->unsigned32BitValue ());
  if (candidate == NODEV || selected->isInactive () ||
      __atomic_load_n (&gNativeApfsDevice, __ATOMIC_ACQUIRE) != disk) return 0;
  snprintf (path, size, "/dev/%s", leaf);
  *device = candidate;
  *bytes = q8bV3::dataBlocks () * q8bV3::kBlockBytes;
  return 1;
}
