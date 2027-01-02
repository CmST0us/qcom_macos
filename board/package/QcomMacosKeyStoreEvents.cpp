// SPDX-License-Identifier: BSD-2-Clause-Patent
// QcomMacos 27.3 (26C5035r) AppleKeyStore service, AppleKeyStoreUserClient, and
// AKSFileVaultServices (gQcomMacosFVServices) implementation.
//
// Keeps third_party/UniXNU clean while adding full password-bound FileVault / SecureToken
// verifier & access-token lifecycle (selectors 74..85 and 13-slot AKSFileVaultServices),
// scalar-pointer unlock (selector 9), _aks_pack_data verification (selector 42),
// protection classes 10 (cku) & 11 (dku), and RAM-scoped backoff timestamps.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSSymbol.h>
#if defined(KERNEL) && !defined(NATIVE_AKS_HOST_TEST)
#include <pexpert/pexpert.h>
#include <sys/kauth.h>
#include <sys/random.h>
#endif
#include "NativeKeyStoreCrypto.h"
#include "NativeKeyStoreKeybag.h"
#include "NativeKeyStoreKeybagFile.h"
#include "NativeKeyStorePasscodePolicy.h"
#include "NativeKeyStoreRefKey.h"
#include "QcomMacosFileVaultServices.h"
#ifdef QCOM_MACOS_KEYSTORE_TRACE
#ifdef NATIVE_AKS_HOST_TEST
#include <cstdio>
#else
#include <libkern/libkern.h>
#endif
extern "C" int proc_selfpid(void);
extern "C" void proc_selfname(char *, int);
extern "C" int qcom_macos_console_login_enabled(void);
#endif
#ifdef NATIVE_AKS_HOST_TEST
extern "C" uint32_t kauth_getuid(void);
#endif

extern "C" void native_keyevents_open_refused(void);
extern "C" bool native_aks_state_enabled(void);
extern "C" uint32_t native_aks_lock_state(void);
extern "C" int native_aks_per_user_not_found(void) __attribute__((weak_import));
extern "C" int native_aks_soft_screen_lock(void) __attribute__((weak_import));
extern "C" __attribute__((weak)) int native_aks_ref_key_enabled(void) { return -1; }
extern "C" __attribute__((weak)) int native_aks_keybag_enabled(void) { return -1; }
extern "C" __attribute__((weak)) int native_aks_passcode_reset(void) { return -1; }
extern "C" __attribute__((weak)) uint64_t native_aks_keybag_now_seconds(void) { return 0; }
extern "C" __attribute__((weak)) bool native_aks_keybag_write_slot(uint32_t slotIndex, const uint8_t slotData[4096]) {
    (void)slotIndex;
    (void)slotData;
    return false;
}
extern "C" __attribute__((weak)) void *native_aks_keybag_alloc_scratch(size_t bytes) {
    (void)bytes;
    return nullptr;
}
extern "C" __attribute__((weak)) void native_aks_keybag_free_scratch(void *ptr, size_t bytes) {
    (void)ptr;
    (void)bytes;
}
extern "C" __attribute__((weak)) void native_aks_keybag_lock(void) {}
extern "C" __attribute__((weak)) void native_aks_keybag_unlock(void) {}
extern "C" __attribute__((weak)) int native_aks_keybag_copyin(uint64_t uaddr, void *dst, size_t len) {
    (void)uaddr;
    (void)dst;
    (void)len;
    return 14;  // EFAULT
}
extern "C" void native_aks_call(uint32_t selector, int32_t result);
extern "C" void native_aks_call_detail(uint32_t selector, uint32_t scalar_in_count, uint64_t scalar_in0, int32_t result) __attribute__((weak_import));
extern "C" void native_aks_opened(void);
extern "C" size_t native_aks_device_id(uint8_t *out, size_t capacity);

namespace {
constexpr uint32_t kSelSaveBag = 3, kSelLoadBag = 6, kSelLockState = 7, kSelLockDevice = 8, kSelUnlockDevice = 9, kSelGetSystem = 14;
constexpr uint32_t kSelDeviceState = 17, kSelGetConfiguration = 31, kSelLockDeviceNow = 32, kSelStashCreate = 34, kSelExtendedDeviceState = 35;
constexpr uint32_t kSelWrapKey = 10, kSelUnwrapKey = 11, kSelChangeSecret = 15, kSelBagUuid = 23, kSelGeneration = 40;
constexpr uint32_t kSelVerifyPassword = 42, kSelRefKey = 43;
constexpr uint32_t kSelFvNewVek = 74, kSelFvUnwrapVek = 75, kSelFvNewKek = 76, kSelFvRewrapKek = 77;
constexpr uint32_t kSelFvGetSize = 78, kSelFvImport = 79, kSelFvSetProtection = 84, kSelFvGetBlobState = 85;
constexpr uint32_t kSelChangeSecretEpilogue = 88, kSelSeSupportInRm = 94, kSelSeSupportInRmIsSet = 107;
constexpr uint32_t kSelMementoGetState = 139, kSelGetInternalState = 142, kSelCacheFlow = 160;

constexpr uint32_t kFvOpEnableSysProt = 1, kFvOpBindKek2 = 2, kFvOpBindKek3 = 3, kFvOpBindKek12 = 12;
constexpr uint32_t kFvOpNoop5 = 5, kFvOpDeleteVerifier = 11, kFvOpNoop14 = 14, kFvOpNoop15 = 15, kFvOpNoop22 = 22;
constexpr uint32_t kFvOpGrantOwnership = 16, kFvOpOwnersExist = 17, kFvOpLockVolumeBag = 25, kFvOpSidpStatus = 26;

constexpr size_t kMaxPasscodeBytes = 256, kMaxPackedVerifyBytes = 528;
constexpr size_t kTagBytes = 8, kMaxKeyBytes = 256;
constexpr uint64_t kUnlockedSinceBoot = 4;
constexpr uint32_t kStateFlags = 4;
constexpr uint64_t kSystemHandle = 0;
constexpr int32_t kSystemKeychainHandle = -6;
constexpr int32_t kSessionHandle = -3;
constexpr IOReturn kAksError = (IOReturn)0xe00002bc;
constexpr IOReturn kAksUnsupported = (IOReturn)0xe00002c7;
constexpr IOReturn kAksDecodeError = (IOReturn)0xe00002ca;
constexpr IOReturn kAksNotPermitted = (IOReturn)0xe00002e2;
constexpr IOReturn kAksNotFound = (IOReturn)0xe00002f0;

volatile uint32_t gSoftDeviceLocked = 0;
volatile bool gFallbackOwnership = false;
unixnu::aks_keybag::KeybagEngine gKeybag;
using unixnu::aks_crypto::Sha256;

struct KeybagLockGuard {
    KeybagLockGuard() { native_aks_keybag_lock(); }
    ~KeybagLockGuard() { native_aks_keybag_unlock(); }
    KeybagLockGuard(const KeybagLockGuard &) = delete;
    KeybagLockGuard &operator=(const KeybagLockGuard &) = delete;
};

struct KeybagSnapshot {
    bool initialized = false;
    bool corrupted = false;
    bool hasPasscode = false;
    uint8_t salt[unixnu::aks_keybag::kSaltBytes] = {};
    unixnu::aks_keybag::KdfParams kdf;
};

KeybagSnapshot snapshotKeybag() {
    KeybagLockGuard guard;
    KeybagSnapshot s;
    s.initialized = gKeybag.isInitialized();
    s.corrupted = gKeybag.isCorrupted();
    s.hasPasscode = gKeybag.hasPasscode();
    if (s.initialized && s.hasPasscode) {
        memcpy(s.salt, gKeybag.activeSalt(), sizeof s.salt);
        s.kdf = gKeybag.activeKdfParams();
    }
    return s;
}

bool keybagModeEnabled() {
    int mode = native_aks_keybag_enabled();
    if (mode >= 0) return mode > 0;
#if defined(KERNEL) && !defined(NATIVE_AKS_HOST_TEST)
    uint32_t arg = 0;
    if (PE_parse_boot_argn("aks-keybag", &arg, sizeof arg)) return arg != 0;
#endif
    return false;
}

bool passcodeResetRequested() {
    int mode = native_aks_passcode_reset();
    if (mode >= 0) return mode > 0;
#if defined(KERNEL) && !defined(NATIVE_AKS_HOST_TEST)
    uint32_t arg = 0;
    if (PE_parse_boot_argn("passcode-reset", &arg, sizeof arg)) return arg != 0;
#endif
    return false;
}

bool perUserNotFoundEnabled() {
    if (&native_aks_per_user_not_found) {
        int mode = native_aks_per_user_not_found();
        if (mode >= 0) return mode > 0;
    }
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    return true;
#else
    return false;
#endif
}

bool softScreenLockEnabled() {
    if (&native_aks_soft_screen_lock) {
        int mode = native_aks_soft_screen_lock();
        if (mode >= 0) return mode > 0;
    }
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    return true;
#else
    return false;
#endif
}

bool refKeyEnabled() {
    int mode = native_aks_ref_key_enabled();
    if (mode >= 0) return mode > 0;
#if defined(KERNEL) && !defined(NATIVE_AKS_HOST_TEST)
    uint32_t arg = 0;
    if (PE_parse_boot_argn("aks-refkey", &arg, sizeof arg)) return arg != 0;
#endif
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    return false;
#else
    return true;
#endif
}

bool isPerUserBag(uint64_t rawHandle) {
    uint32_t low = static_cast<uint32_t>(rawHandle);
    int32_t bag = 0;
    __builtin_memcpy(&bag, &low, sizeof bag);
    return bag < kSessionHandle && bag != kSystemKeychainHandle;
}

// The V1 store owns only the device credential. An explicit user bag and
// a user's current session must never authenticate against another owner.
// Resolve the session from the kernel credential, never a caller-supplied UID.
bool userCredentialTarget(uint64_t handle) {
    if (isPerUserBag(handle)) return true;
    return static_cast<int32_t>(handle) == kSessionHandle && kauth_getuid() != 0;
}

IOReturn missingUserBag() {
    return perUserNotFoundEnabled() ? kAksNotFound : kAksUnsupported;
}

uint32_t normalizeProtectionClass(uint32_t rawClass) {
    if (rawClass == 10u) return 7u;  // cku -> CompleteUnlessOpen
    if (rawClass == 11u) return 8u;  // dku -> AfterFirstUnlock
    return rawClass;
}

bool expectsDataIdentityFile() {
#if defined(KERNEL) && !defined(NATIVE_AKS_HOST_TEST)
    uint32_t fileMode = 0;
    return PE_parse_boot_argn("aks-data-identity", &fileMode, sizeof fileMode) && fileMode >= 1u;
#else
    return false;
#endif
}

// Re-derives until the 32B Data identity file is available when aks-data-identity>=1,
// preventing an early pre-mount query from freezing the 8B DT fallback for the boot.
bool deviceKey(uint8_t key[32]) {
    static uint8_t cached[32];
    static volatile bool ready = false;
    if (__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) {
        memcpy(key, cached, 32u);
        return true;
    }
    uint8_t id[32] = {};
    size_t n = native_aks_device_id(id, sizeof id);
    if (!n) return false;
    static const char domain[] = "UniXNU AppleKeyStore v1";
    Sha256 hash;
    hash.update(domain, sizeof domain - 1);
    hash.update(id, n);
    uint8_t derived[32];
    hash.final(derived);
    unixnu::aks_crypto::wipeMemory(id, sizeof id);
    if (n == 32u || !expectsDataIdentityFile()) {
        memcpy(cached, derived, 32u);
        __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
    }
    memcpy(key, derived, 32u);
    unixnu::aks_crypto::wipeMemory(derived, sizeof derived);
    return true;
}

void wrapTag(const uint8_t key[32], const uint8_t *plain, size_t n, uint8_t tag[kTagBytes]) {
    uint8_t digest[32];
    const uint8_t label = 'T';
    Sha256 hash;
    hash.update(key, 32);
    hash.update(&label, 1);
    if (plain && n) hash.update(plain, n);
    hash.final(digest);
    for (size_t i = 0; i < kTagBytes; ++i) tag[i] = digest[i];
}

void wrapStream(const uint8_t key[32], const uint8_t tag[kTagBytes], const uint8_t *in, uint8_t *out, size_t n) {
    const uint8_t label = 'S';
    for (size_t at = 0; at < n; at += 32) {
        uint8_t counter[4] = {(uint8_t)(at >> 5), (uint8_t)(at >> 13), (uint8_t)(at >> 21), (uint8_t)(at >> 29)};
        uint8_t digest[32];
        Sha256 hash;
        hash.update(key, 32);
        hash.update(&label, 1);
        hash.update(tag, kTagBytes);
        hash.update(counter, 4);
        hash.final(digest);
        for (size_t i = 0; i < 32 && at + i < n; ++i) out[at + i] = in[at + i] ^ digest[i];
    }
}

void sha256Parts(const uint8_t *p0, size_t n0, const uint8_t *p1, size_t n1,
                 const uint8_t *p2, size_t n2, const uint8_t *p3, size_t n3,
                 uint8_t digestOut[32]) {
    Sha256 hash;
    if (p0 && n0) hash.update(p0, n0);
    if (p1 && n1) hash.update(p1, n1);
    if (p2 && n2) hash.update(p2, n2);
    if (p3 && n3) hash.update(p3, n3);
    hash.final(digestOut);
}

bool refKeyRandomBytes(uint8_t *dst, size_t len) {
#if defined(KERNEL) && !defined(NATIVE_AKS_HOST_TEST)
    read_random(dst, static_cast<unsigned int>(len));
    return true;
#else
    static volatile uint64_t counter = 1;
    uint8_t key[32];
    if (!deviceKey(key)) return false;
    static const char domain[] = "UXRK-RNG";
    for (size_t off = 0; off < len; off += 32) {
        uint64_t seq = __atomic_fetch_add(&counter, 1u, __ATOMIC_RELAXED);
        uint8_t seqLe[8];
        for (unsigned i = 0; i < 8; ++i) seqLe[i] = static_cast<uint8_t>(seq >> (8 * i));
        uint8_t digest[32];
        Sha256 hash;
        hash.update(key, sizeof key);
        hash.update(domain, sizeof domain - 1);
        hash.update(seqLe, sizeof seqLe);
        hash.final(digest);
        size_t take = (len - off < 32) ? (len - off) : 32;
        memcpy(dst + off, digest, take);
    }
    unixnu::aks_refkey::wipeBytes(key, sizeof key);
    return true;
#endif
}

IOReturn writeOutput(IOExternalMethodArguments *args, const uint8_t *data, size_t n) {
    if (args->structureOutputDescriptor) {
        IOMemoryDescriptor *memory = args->structureOutputDescriptor;
        if (n > memory->getLength()) return kIOReturnNoSpace;
        IOReturn prep = memory->prepare();
        if (prep != kIOReturnSuccess) return prep;
        size_t wrote = memory->writeBytes(0, data, n);
        memory->complete();
        if (wrote != n) return kIOReturnVMError;
        args->structureOutputDescriptorSize = (uint32_t)n;
        return kIOReturnSuccess;
    }
    if (!args->structureOutput || n > args->structureOutputSize) return kIOReturnNoSpace;
    for (size_t i = 0; i < n; ++i) ((uint8_t *)args->structureOutput)[i] = data[i];
    args->structureOutputSize = (uint32_t)n;
    return kIOReturnSuccess;
}

void clearOutputLength(IOExternalMethodArguments *args) {
    if (args->structureOutputDescriptor) args->structureOutputDescriptorSize = 0;
    else args->structureOutputSize = 0;
}

bool kbRandomBytes(void *, uint8_t *dst, size_t len) { return refKeyRandomBytes(dst, len); }
bool kbDeviceKey(void *, uint8_t out[32]) { return deviceKey(out); }
uint64_t kbNowSeconds(void *) { return native_aks_keybag_now_seconds(); }
void *kbAllocScratch(void *, size_t bytes) { return native_aks_keybag_alloc_scratch(bytes); }
void kbFreeScratch(void *, void *ptr, size_t bytes) { native_aks_keybag_free_scratch(ptr, bytes); }
bool kbWriteSlot(void *, uint32_t slotIndex, const uint8_t slotData[4096]) {
    // Strip uptime-relative blockedUntilSec on disk while keeping it live in RAM.
    unixnu::aks_keybag::SlotImage img;
    if (slotData && img.decode(slotData) && img.blockedUntilSec != 0u) {
        img.blockedUntilSec = 0u;
        uint8_t sanitized[unixnu::aks_keybag::kSlotSize];
        img.encode(sanitized);
        img.clear();
        const bool ok = native_aks_keybag_write_slot(slotIndex, sanitized);
        unixnu::aks_crypto::wipeMemory(sanitized, sizeof sanitized);
        return ok;
    }
    img.clear();
    return native_aks_keybag_write_slot(slotIndex, slotData);
}

unixnu::aks_keybag::KeybagCallbacks makeKeybagCallbacks() {
    unixnu::aks_keybag::KeybagCallbacks cb;
    cb.ctx = nullptr;
    cb.randomBytes = kbRandomBytes;
    cb.deviceKey = kbDeviceKey;
    cb.nowSeconds = kbNowSeconds;
    cb.allocScratch = kbAllocScratch;
    cb.freeScratch = kbFreeScratch;
    cb.writeSlot = kbWriteSlot;
    return cb;
}

enum class KeybagOp : uint32_t {
    Load = 1, ScalarUnlock, ContextUnlock, StructureUnlock, Verify, VerifyWithContext,
    KernelVerify, SetPasscode, RemovePasscode, EmptyUnlock,
};

#ifdef QCOM_MACOS_KEYSTORE_TRACE
// No request bytes, lengths, handles or derived values cross this boundary.
// KeybagLockGuard serializes producers. Only the short copy races the UART reader.
struct KeybagEvent {
    uint32_t seq, up;
    int pid;
    KeybagOp op;
    uint32_t scope, result, before, after, delay;
    uint32_t caller, role;
};
constexpr unsigned kEventCapacity = 32;
KeybagEvent keybagEvents[kEventCapacity];
bool eventsBusy;
unsigned eventSequence;
unsigned publishedSequence;

uint32_t keybagScope(uint64_t handle) {
    const int32_t value = static_cast<int32_t>(handle);
    if (value == 0) return 0;
    if (value == kSystemKeychainHandle) return 1;
    if (isPerUserBag(handle)) return 2;
    if (value == kSessionHandle) return 3;
    return 4;
}

uint32_t keybagResult(int32_t rc) {
    using namespace unixnu::aks_keybag;
    if (rc == kStatusSuccess) return 0;
    if (rc == kStatusWrongPasscode) return 1;
    if (rc == kStatusBlocked) return 2;
    if (rc == kStatusNotPermitted) return 3;
    if (rc == kStatusUnsupported) return 4;
    if (rc == kStatusBadArgument) return 5;
    if (rc == kStatusNotFound) return 7;
    return 6;
}

// Process names are diagnostic hints only. Neither the names nor UIDs are exported.
uint32_t keybagRole() {
    char name[32] = {};
    proc_selfname(name, sizeof name);
    if (!strcmp(name, "securityd")) return 1;
    if (!strcmp(name, "loginwindow")) return 2;
    if (!strcmp(name, "opendirectoryd")) return 3;
    if (!strcmp(name, "coreauthd")) return 4;
    if (!strcmp(name, "authorizationhost")) return 5;
    return 0;
}
#endif

// Observe a single transition while holding the same lock as the state change.
// A slot load establishes a baseline. It is never a failed authentication.
struct KeybagRequest {
    KeybagLockGuard guard;
#ifdef QCOM_MACOS_KEYSTORE_TRACE
    uint32_t before = gKeybag.failedAttempts();
#endif

    int32_t finish(KeybagOp op, int32_t rc, uint64_t handle = 0) const {
#ifdef QCOM_MACOS_KEYSTORE_TRACE
        if (!qcom_macos_console_login_enabled() || eventSequence == UINT32_MAX) return rc;
        const unsigned seq = ++eventSequence;
        const auto cb = makeKeybagCallbacks();
        const unsigned uid = kauth_getuid();
        const KeybagEvent event = {
            seq, static_cast<uint32_t>(native_aks_keybag_now_seconds()), proc_selfpid(),
            op, keybagScope(handle), keybagResult(rc), before, gKeybag.failedAttempts(),
            gKeybag.blockedRemainingSec(cb), uid == 0 ? 0u : uid < 501 ? 1u : 2u, keybagRole(),
        };
        // Never wait for diagnostics during an authentication. Missing records
        // remain visible as sequence gaps, including after ring wraparound.
        if (!__atomic_test_and_set(&eventsBusy, __ATOMIC_ACQUIRE)) {
            keybagEvents[(seq - 1) % kEventCapacity] = event;
            publishedSequence = seq;
            __atomic_clear(&eventsBusy, __ATOMIC_RELEASE);
        }
#else
        (void)op;
        (void)handle;
#endif
        return rc;
    }
};

// ---- FileVault Environment Adapter ---------------------------------------------------------

bool fvDeviceKey(void *, uint8_t out[32]) { return deviceKey(out); }
bool fvRandomBytes(void *, uint8_t *dst, size_t len) { return refKeyRandomBytes(dst, len); }

uint32_t fvFailedAttempts(void *) {
    if (!keybagModeEnabled()) return 0u;
    KeybagLockGuard guard;
    return gKeybag.isInitialized() ? gKeybag.failedAttempts() : 0u;
}

uint32_t fvBackoffSeconds(void *) {
    if (!keybagModeEnabled()) return 0u;
    auto cb = makeKeybagCallbacks();
    KeybagLockGuard guard;
    return gKeybag.isInitialized() ? gKeybag.blockedRemainingSec(cb) : 0u;
}

bool fvIsCorrupted(void *) {
    if (!keybagModeEnabled()) return false;
    KeybagLockGuard guard;
    return gKeybag.isInitialized() && gKeybag.isCorrupted();
}

int32_t fvEnrollOwnership(void *, const uint8_t tag[32]) {
    auto cb = makeKeybagCallbacks();
    KeybagLockGuard guard;
    if (gKeybag.isInitialized()) {
        int32_t rc = gKeybag.enrollOwnershipTag(tag, cb);
        if (rc == unixnu::aks_keybag::kStatusSuccess) {
            __atomic_store_n(&gFallbackOwnership, true, __ATOMIC_RELEASE);
            return qcom_macos_fv::kFvOk;
        }
        if (gKeybag.isCorrupted()) return qcom_macos_fv::kFvNotPermitted;
    }
    __atomic_store_n(&gFallbackOwnership, true, __ATOMIC_RELEASE);
    return qcom_macos_fv::kFvOk;
}

bool fvHasOwnership(void *) {
    KeybagLockGuard guard;
    if (gKeybag.isInitialized() && gKeybag.hasOwnership()) return true;
    return __atomic_load_n(&gFallbackOwnership, __ATOMIC_ACQUIRE);
}

int32_t fvLockVolumeBag(void *) {
    KeybagLockGuard guard;
    if (gKeybag.isInitialized() && gKeybag.hasPasscode()) return gKeybag.lock();
    return qcom_macos_fv::kFvOk;
}

qcom_macos_fv::FvEnv makeFvEnv() {
    qcom_macos_fv::FvEnv env;
    env.deviceKey = fvDeviceKey;
    env.randomBytes = fvRandomBytes;
    env.failedAttempts = fvFailedAttempts;
    env.backoffSeconds = fvBackoffSeconds;
    env.isCorrupted = fvIsCorrupted;
    env.enrollOwnership = fvEnrollOwnership;
    env.hasOwnership = fvHasOwnership;
    env.lockVolumeBag = fvLockVolumeBag;
    return env;
}

// Copies DER input either from structureInput or from userland scalarInput[addrIdx, lenIdx].
IOReturn copyFvDerInput(const IOExternalMethodArguments *args, uint32_t addrIdx, uint32_t lenIdx,
                        uint8_t buf[qcom_macos_fv::kMaxFvDerInputBytes], size_t &lenOut) {
    lenOut = 0;
    if (args->structureInput && args->structureInputSize > 0u) {
        if (args->structureInputSize > qcom_macos_fv::kMaxFvDerInputBytes) return kIOReturnBadArgument;
        memcpy(buf, args->structureInput, args->structureInputSize);
        lenOut = args->structureInputSize;
        return kIOReturnSuccess;
    }
    if (!args->scalarInput || args->scalarInputCount <= lenIdx) return kIOReturnBadArgument;
    const uint64_t uaddr = args->scalarInput[addrIdx];
    const uint64_t ulen = args->scalarInput[lenIdx];
    if (ulen > qcom_macos_fv::kMaxFvDerInputBytes) return kIOReturnBadArgument;
    if (ulen == 0u) return kIOReturnSuccess;
    if (uaddr == 0u || native_aks_keybag_copyin(uaddr, buf, static_cast<size_t>(ulen)) != 0) {
        return kIOReturnBadArgument;
    }
    lenOut = static_cast<size_t>(ulen);
    return kIOReturnSuccess;
}

// ---- 13-Slot AKSFileVaultServices Platform Callbacks ---------------------------------------

void extractDataSlice(const aks_fv_data_s *d, const uint8_t *&ptrOut, size_t &lenOut) {
    if (d && d->data && d->len > 0u) {
        ptrOut = static_cast<const uint8_t *>(d->data);
        lenOut = d->len;
    } else {
        ptrOut = nullptr;
        lenOut = 0u;
    }
}

int pfFvNewVek(aks_fv_param_s *params, aks_fv_data_s *passcode, aks_fv_data_s *verifier,
               const uint8_t *uuid, aks_fv_data_s *wvekOut, aks_fv_key_s *vekKeyOut) {
    if (!wvekOut || !wvekOut->data) return qcom_macos_fv::kFvBadArg;
    if (wvekOut->len < qcom_macos_fv::kWvekBlobBytes) return qcom_macos_fv::kFvNoSpace;
    if (vekKeyOut && (!vekKeyOut->key || vekKeyOut->key_len < qcom_macos_fv::kRawKeyBytes)) {
        return vekKeyOut->key ? qcom_macos_fv::kFvNoSpace : qcom_macos_fv::kFvBadArg;
    }
    const uint8_t *passPtr = nullptr, *verPtr = nullptr;
    size_t passLen = 0, verLen = 0;
    extractDataSlice(passcode, passPtr, passLen);
    extractDataSlice(verifier, verPtr, verLen);

    uint8_t wvek[qcom_macos_fv::kWvekBlobBytes], rawVek[32];
    uint32_t keyFlags = 1u;
    int32_t rc = qcom_macos_fv::opNewVek(makeFvEnv(), params, passPtr, passLen, verPtr, verLen, uuid,
                                  nullptr, false, wvek, rawVek, keyFlags);
    if (rc == qcom_macos_fv::kFvOk) {
        memcpy(wvekOut->data, wvek, qcom_macos_fv::kWvekBlobBytes);
        wvekOut->len = qcom_macos_fv::kWvekBlobBytes;
        if (vekKeyOut) {
            memcpy(vekKeyOut->key, rawVek, 32u);
            vekKeyOut->key_len = 32u;
            vekKeyOut->flags = keyFlags;
        }
    }
    unixnu::aks_crypto::wipeMemory(wvek, sizeof wvek);
    unixnu::aks_crypto::wipeMemory(rawVek, sizeof rawVek);
    return rc;
}

int pfFvUnwrapVekOpts(aks_fv_param_s *params, uint32_t opts, aks_fv_data_s *passcode,
                      aks_fv_data_s *verifier, aks_fv_data_s *wvekIn, aks_fv_key_s *vekKeyOut) {
    if (!wvekIn || !wvekIn->data || !vekKeyOut || !vekKeyOut->key) return qcom_macos_fv::kFvBadArg;
    if (vekKeyOut->key_len < qcom_macos_fv::kRawKeyBytes) return qcom_macos_fv::kFvNoSpace;
    const uint8_t *passPtr = nullptr, *verPtr = nullptr;
    size_t passLen = 0, verLen = 0;
    extractDataSlice(passcode, passPtr, passLen);
    extractDataSlice(verifier, verPtr, verLen);

    uint8_t rawVek[32];
    uint32_t keyFlags = 1u;
    int32_t rc = qcom_macos_fv::opUnwrapVek(makeFvEnv(), params, opts, passPtr, passLen, verPtr, verLen,
                                     static_cast<const uint8_t *>(wvekIn->data), wvekIn->len,
                                     rawVek, keyFlags);
    if (rc == qcom_macos_fv::kFvOk) {
        memcpy(vekKeyOut->key, rawVek, 32u);
        vekKeyOut->key_len = 32u;
        vekKeyOut->flags = keyFlags;
    }
    unixnu::aks_crypto::wipeMemory(rawVek, sizeof rawVek);
    return rc;
}

int pfFvUnwrapVek(aks_fv_param_s *params, aks_fv_data_s *passcode, aks_fv_data_s *verifier,
                  aks_fv_data_s *wvekIn, aks_fv_key_s *vekKeyOut) {
    return pfFvUnwrapVekOpts(params, 0u, passcode, verifier, wvekIn, vekKeyOut);
}

int pfFvNewKek(aks_fv_param_s *params, uint32_t kekType, aks_fv_data_s *passcode,
               const uint8_t *uuid, aks_fv_data_s *wkekOut) {
    if (!wkekOut || !wkekOut->data) return qcom_macos_fv::kFvBadArg;
    if (wkekOut->len < qcom_macos_fv::kWkekBlobBytes) return qcom_macos_fv::kFvNoSpace;
    const uint8_t *passPtr = nullptr;
    size_t passLen = 0;
    extractDataSlice(passcode, passPtr, passLen);

    uint8_t wkek[qcom_macos_fv::kWkekBlobBytes];
    int32_t rc = qcom_macos_fv::opNewKek(makeFvEnv(), params, kekType, passPtr, passLen, uuid, wkek);
    if (rc == qcom_macos_fv::kFvOk) {
        memcpy(wkekOut->data, wkek, qcom_macos_fv::kWkekBlobBytes);
        wkekOut->len = qcom_macos_fv::kWkekBlobBytes;
    }
    unixnu::aks_crypto::wipeMemory(wkek, sizeof wkek);
    return rc;
}

int pfFvRewrapKek(aks_fv_param_s *params, aks_fv_data_s *oldPasscode, aks_fv_data_s *oldWkek,
                  const uint8_t *uuid, aks_fv_data_s *newPasscode, aks_fv_data_s *newWkekOut) {
    if (!oldWkek || !oldWkek->data || !newWkekOut || !newWkekOut->data) return qcom_macos_fv::kFvBadArg;
    if (newWkekOut->len < qcom_macos_fv::kWkekBlobBytes) return qcom_macos_fv::kFvNoSpace;
    const uint8_t *oldPtr = nullptr, *newPtr = nullptr;
    size_t oldLen = 0, newLen = 0;
    extractDataSlice(oldPasscode, oldPtr, oldLen);
    extractDataSlice(newPasscode, newPtr, newLen);

    uint8_t wkek[qcom_macos_fv::kWkekBlobBytes];
    int32_t rc = qcom_macos_fv::opRewrapKek(makeFvEnv(), params, oldPtr, oldLen,
                                     static_cast<const uint8_t *>(oldWkek->data), oldWkek->len,
                                     uuid, newPtr, newLen, wkek);
    if (rc == qcom_macos_fv::kFvOk) {
        memcpy(newWkekOut->data, wkek, qcom_macos_fv::kWkekBlobBytes);
        newWkekOut->len = qcom_macos_fv::kWkekBlobBytes;
    }
    unixnu::aks_crypto::wipeMemory(wkek, sizeof wkek);
    return rc;
}

int pfFvGetSize(aks_fv_param_s *, uint32_t type, size_t *sizeOut) {
    if (!sizeOut) return qcom_macos_fv::kFvBadArg;
    *sizeOut = qcom_macos_fv::blobSizeForType(type);
    return qcom_macos_fv::kFvOk;
}

int pfFvNewMediaKey(aks_fv_param_s *params, aks_fv_key_s *rawKeyOut, aks_fv_data_s *wrappedOut) {
    return pfFvNewVek(params, nullptr, nullptr, nullptr, wrappedOut, rawKeyOut);
}

int pfFvUnwrapMediaKey(aks_fv_param_s *params, aks_fv_data_s *wrappedIn, aks_fv_key_s *rawKeyOut) {
    return pfFvUnwrapVekOpts(params, 0u, nullptr, nullptr, wrappedIn, rawKeyOut);
}

int pfFvGetBlobState(aks_fv_param_s *, aks_fv_data_s *blob, aks_fv_blob_state_s *stateOut) {
    if (!blob || !blob->data || !stateOut) return qcom_macos_fv::kFvBadArg;
    return qcom_macos_fv::opGetBlobState(makeFvEnv(), static_cast<const uint8_t *>(blob->data),
                                  blob->len, *stateOut);
}

int pfFvSetProtection(aks_fv_param_s *, uint32_t op, uint64_t,
                      aks_fv_data_s *d1, aks_fv_data_s *d2, aks_fv_data_s *d3, aks_fv_data_s *out) {
    const auto env = makeFvEnv();
    const uint8_t *p1 = nullptr, *p2 = nullptr, *p3 = nullptr;
    size_t l1 = 0, l2 = 0, l3 = 0;
    extractDataSlice(d1, p1, l1);
    extractDataSlice(d2, p2, l2);
    extractDataSlice(d3, p3, l3);

    if (op == kFvOpEnableSysProt) {
        if (!out || !out->data) return qcom_macos_fv::kFvBadArg;
        if (out->len < qcom_macos_fv::kWvekBlobBytes) return qcom_macos_fv::kFvNoSpace;
        uint8_t updated[qcom_macos_fv::kWvekBlobBytes];
        int32_t rc = qcom_macos_fv::opEnableSystemProtectionOnWvek(env, p3, l3, updated);
        if (rc == qcom_macos_fv::kFvOk) {
            memcpy(out->data, updated, qcom_macos_fv::kWvekBlobBytes);
            out->len = qcom_macos_fv::kWvekBlobBytes;
        }
        unixnu::aks_crypto::wipeMemory(updated, sizeof updated);
        return rc;
    }
    if (op == kFvOpBindKek2 || op == kFvOpBindKek3 || op == kFvOpBindKek12) {
        if (!out || !out->data) return qcom_macos_fv::kFvBadArg;
        if (out->len < qcom_macos_fv::kWvekBlobBytes) return qcom_macos_fv::kFvNoSpace;
        uint8_t updated[qcom_macos_fv::kWvekBlobBytes];
        int32_t rc = qcom_macos_fv::opBindKekToWvek(env, p1, l1, p2, l2, p3, l3, updated);
        if (rc == qcom_macos_fv::kFvOk) {
            memcpy(out->data, updated, qcom_macos_fv::kWvekBlobBytes);
            out->len = qcom_macos_fv::kWvekBlobBytes;
        }
        unixnu::aks_crypto::wipeMemory(updated, sizeof updated);
        return rc;
    }
    if (op == kFvOpGrantOwnership) {
        uint8_t ownerTag[32] = {};
        if (p1 && l1) unixnu::aks_crypto::sha256(p1, l1, ownerTag);
        int32_t rc = env.enrollOwnership(env.ctx, ownerTag);
        unixnu::aks_crypto::wipeMemory(ownerTag, sizeof ownerTag);
        if (rc == qcom_macos_fv::kFvOk && out && out->data && out->len >= 1u) {
            static_cast<uint8_t *>(out->data)[0] = 1u;
            out->len = 1u;
        }
        return rc;
    }
    if (op == kFvOpOwnersExist) {
        const bool has = env.hasOwnership(env.ctx);
        if (out && out->data && out->len >= 1u) {
            static_cast<uint8_t *>(out->data)[0] = has ? 1u : 0u;
            out->len = 1u;
        }
        return has ? qcom_macos_fv::kFvOk : qcom_macos_fv::kFvNotFound;
    }
    if (op == kFvOpLockVolumeBag) {
        return env.lockVolumeBag(env.ctx);
    }
    if (op == kFvOpSidpStatus) {
        static constexpr uint8_t kSidpInner[5] = {0x30, 0x03, 0x04, 0x01, 0x00};
        if (out && out->data && out->len >= sizeof kSidpInner) {
            memcpy(out->data, kSidpInner, sizeof kSidpInner);
            out->len = sizeof kSidpInner;
        }
        return qcom_macos_fv::kFvOk;
    }
    if (op == kFvOpNoop5 || op == kFvOpDeleteVerifier || op == kFvOpNoop14 ||
        op == kFvOpNoop15 || op == kFvOpNoop22) {
        if (out) out->len = 0u;
        return qcom_macos_fv::kFvOk;
    }
    return qcom_macos_fv::kFvUnsupported;
}

int pfFvNewSiblingVek(aks_fv_param_s *params, aks_fv_data_s *parentWvek, const uint8_t *uuid,
                      aks_fv_data_s *siblingWvekOut, aks_fv_key_s *siblingVekOut) {
    if (!parentWvek || !parentWvek->data || parentWvek->len != qcom_macos_fv::kWvekBlobBytes) {
        return qcom_macos_fv::kFvBadArg;
    }
    if (!siblingWvekOut || !siblingWvekOut->data) return qcom_macos_fv::kFvBadArg;
    if (siblingWvekOut->len < qcom_macos_fv::kWvekBlobBytes) return qcom_macos_fv::kFvNoSpace;
    uint8_t devKey[32];
    const auto env = makeFvEnv();
    int32_t rc = qcom_macos_fv::checkEnvReady(env, devKey, false);
    if (rc != qcom_macos_fv::kFvOk) return rc;
    const auto *parentBytes = static_cast<const uint8_t *>(parentWvek->data);
    if (!qcom_macos_fv::verifyWvekHeaderAndMac(devKey, parentBytes, parentWvek->len)) {
        unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
        return qcom_macos_fv::kFvError;
    }
    uint8_t wvek[qcom_macos_fv::kWvekBlobBytes], rawVek[32];
    uint32_t keyFlags = 1u;
    rc = qcom_macos_fv::opNewVek(env, params, nullptr, 0u, nullptr, 0u, uuid, nullptr, false,
                          wvek, rawVek, keyFlags);
    if (rc == qcom_macos_fv::kFvOk) {
        // Inherit protection flags & authorized KEK slots from parent WVEK.
        qcom_macos_fv::storeLe16(wvek + 6, qcom_macos_fv::loadLe16(parentBytes + 6));
        unixnu::aks_crypto::storeLe32(wvek + 8, unixnu::aks_crypto::loadLe32(parentBytes + 8));
        memcpy(wvek + 104, parentBytes + 104, qcom_macos_fv::kMaxKekSlots * 16u);
        qcom_macos_fv::computeWvekMac32(devKey, wvek, wvek + 224);
        memcpy(siblingWvekOut->data, wvek, qcom_macos_fv::kWvekBlobBytes);
        siblingWvekOut->len = qcom_macos_fv::kWvekBlobBytes;
        if (siblingVekOut) {
            if (!siblingVekOut->key || siblingVekOut->key_len < 32u) {
                rc = siblingVekOut->key ? qcom_macos_fv::kFvNoSpace : qcom_macos_fv::kFvBadArg;
            } else {
                memcpy(siblingVekOut->key, rawVek, 32u);
                siblingVekOut->key_len = 32u;
                siblingVekOut->flags = keyFlags;
            }
        }
    }
    unixnu::aks_crypto::wipeMemory(wvek, sizeof wvek);
    unixnu::aks_crypto::wipeMemory(rawVek, sizeof rawVek);
    unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
    return rc;
}

int pfFvDeriveVekKey(aks_fv_param_s *, int selector, aks_fv_data_s *wvekIn, aks_fv_key_s *derivedOut) {
    if (!wvekIn || !wvekIn->data || !derivedOut || !derivedOut->key) return qcom_macos_fv::kFvBadArg;
    if (derivedOut->key_len < 32u) return qcom_macos_fv::kFvNoSpace;
    uint8_t devKey[32];
    int32_t rc = qcom_macos_fv::checkEnvReady(makeFvEnv(), devKey, false);
    if (rc != qcom_macos_fv::kFvOk) return rc;
    const auto *wvek = static_cast<const uint8_t *>(wvekIn->data);
    if (!qcom_macos_fv::verifyWvekHeaderAndMac(devKey, wvek, wvekIn->len)) {
        unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
        return qcom_macos_fv::kFvError;
    }
    uint8_t wrapKey[32], rawVek[32];
    qcom_macos_fv::deriveVekWrapKey(devKey, wvek + 16, wvek + 32, wrapKey);
    const bool ok = unixnu::aks_crypto::aes256KeyUnwrap(wrapKey, wvek + 64, 40u, rawVek);
    unixnu::aks_crypto::wipeMemory(wrapKey, sizeof wrapKey);
    unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
    if (!ok) {
        unixnu::aks_crypto::wipeMemory(rawVek, sizeof rawVek);
        return qcom_macos_fv::kFvError;
    }
    uint8_t selLe[4];
    unixnu::aks_crypto::storeLe32(selLe, static_cast<uint32_t>(selector));
    uint8_t derived[32];
    unixnu::aks_crypto::hmacSha256(rawVek, 32u, selLe, sizeof selLe, derived);
    memcpy(derivedOut->key, derived, 32u);
    derivedOut->key_len = 32u;
    derivedOut->flags = 1u;
    unixnu::aks_crypto::wipeMemory(rawVek, sizeof rawVek);
    unixnu::aks_crypto::wipeMemory(derived, sizeof derived);
    return qcom_macos_fv::kFvOk;
}

int pfFvUnwrapAndMigrateVek(aks_fv_param_s *params, uint32_t opts, aks_fv_data_s *passcode,
                            aks_fv_data_s *verifier, aks_fv_data_s *wvekIn,
                            aks_fv_key_s *vekKeyOut, aks_fv_data_s *migratedWvekOut) {
    int rc = pfFvUnwrapVekOpts(params, opts, passcode, verifier, wvekIn, vekKeyOut);
    if (rc == qcom_macos_fv::kFvOk && migratedWvekOut) {
        // No blob migration required on v1 format.
        migratedWvekOut->len = 0u;
    }
    return rc;
}

IOReturn wrapKey(IOExternalMethodArguments *args) {
    size_t n = args->structureInputSize;
    if (args->scalarInputCount != 2 || !args->scalarOutput || args->scalarOutputCount != 1 || !args->structureInput ||
        !n || n > kMaxKeyBytes) return kIOReturnBadArgument;
    if (keybagModeEnabled()) {
        KeybagLockGuard guard;
        if (gKeybag.isInitialized() && gKeybag.hasPasscode()) {
            uint8_t kbBlob[unixnu::aks_keybag::kWrapMaxBlobBytes];
            size_t outLen = 0;
            uint32_t pclass = normalizeProtectionClass(static_cast<uint32_t>(args->scalarInput[1]));
            int32_t krc = gKeybag.wrapKey(pclass, static_cast<const uint8_t *>(args->structureInput), n,
                                          kbBlob, sizeof kbBlob, outLen);
            if (krc != unixnu::aks_keybag::kStatusSuccess) {
                unixnu::aks_crypto::wipeMemory(kbBlob, sizeof kbBlob);
                return static_cast<IOReturn>(krc);
            }
            IOReturn rc = writeOutput(args, kbBlob, outLen);
            unixnu::aks_crypto::wipeMemory(kbBlob, sizeof kbBlob);
            if (rc == kIOReturnSuccess) args->scalarOutput[0] = args->scalarInput[1];
            return rc;
        }
    }
    uint8_t key[32], blob[kTagBytes + kMaxKeyBytes];
    if (!deviceKey(key)) return kAksError;
    wrapTag(key, (const uint8_t *)args->structureInput, n, blob);
    wrapStream(key, blob, (const uint8_t *)args->structureInput, blob + kTagBytes, n);
    IOReturn rc = writeOutput(args, blob, kTagBytes + n);
    if (rc == kIOReturnSuccess) args->scalarOutput[0] = args->scalarInput[1];
    return rc;
}

IOReturn unwrapKey(IOExternalMethodArguments *args) {
    size_t n = args->structureInputSize;
    if (args->scalarInputCount != 2 || args->scalarOutputCount != 0 || !args->structureInput) {
        return kIOReturnBadArgument;
    }
    const uint8_t *blob = static_cast<const uint8_t *>(args->structureInput);
    if (unixnu::aks_keybag::KeybagEngine::isKeybagBlob(blob, n)) {
        if (!keybagModeEnabled()) return kAksError;
        uint8_t plain[unixnu::aks_keybag::kWrapMaxPlainBytes];
        size_t outLen = 0;
        int32_t krc = unixnu::aks_keybag::kStatusError;
        {
            KeybagLockGuard guard;
            if (!gKeybag.isInitialized()) return kAksError;
            uint32_t pclass = normalizeProtectionClass(static_cast<uint32_t>(args->scalarInput[1]));
            krc = gKeybag.unwrapKey(pclass, blob, n, plain, sizeof plain, outLen);
        }
        if (krc != unixnu::aks_keybag::kStatusSuccess) {
            unixnu::aks_crypto::wipeMemory(plain, sizeof plain);
            return static_cast<IOReturn>(krc);
        }
        IOReturn rc = writeOutput(args, plain, outLen);
        unixnu::aks_crypto::wipeMemory(plain, sizeof plain);
        return rc;
    }
    if (n <= kTagBytes || n > kTagBytes + kMaxKeyBytes) return kIOReturnBadArgument;
    uint8_t key[32], plain[kMaxKeyBytes], tag[kTagBytes];
    if (!deviceKey(key)) return kAksError;
    n -= kTagBytes;
    wrapStream(key, blob, blob + kTagBytes, plain, n);
    wrapTag(key, plain, n, tag);
    uint8_t difference = 0;
    for (size_t i = 0; i < kTagBytes; ++i) difference |= (uint8_t)(tag[i] ^ blob[i]);
    return difference ? kAksError : writeOutput(args, plain, n);
}

IOReturn bagUuid(IOExternalMethodArguments *args) {
    uint8_t key[32], digest[32];
    if (!deviceKey(key)) return kAksError;
    const uint8_t label = 'U';
    Sha256 hash;
    hash.update(key, 32);
    hash.update(&label, 1);
    hash.final(digest);
    args->scalarOutputCount = 0;
    return writeOutput(args, digest, 16);
}

IOReturn refKeyCall(IOExternalMethodArguments *args) {
    if (!refKeyEnabled()) return kAksUnsupported;
    if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0 ||
        !args->structureInput || !args->structureInputSize) {
        return kIOReturnBadArgument;
    }
    const unixnu::aks_refkey::CryptoOps crypto = {
        deviceKey,
        sha256Parts,
        wrapTag,
        wrapStream,
        refKeyRandomBytes,
    };
    uint8_t outRaw[3584];
    unixnu::aks_refkey::DerBuf outBuf{outRaw, sizeof outRaw};
    int32_t bag = static_cast<int32_t>(static_cast<uint32_t>(args->scalarInput[0]));
    int32_t rc = unixnu::aks_refkey::handleRefKeyMethod(
        crypto, bag, static_cast<const uint8_t *>(args->structureInput), args->structureInputSize, outBuf);
    if (rc != unixnu::aks_refkey::kReturnSuccess) {
        unixnu::aks_refkey::wipeBytes(outRaw, sizeof outRaw);
        return static_cast<IOReturn>(rc);
    }
    IOReturn writeRc = kIOReturnSuccess;
    if (outBuf.len > 0) {
        writeRc = writeOutput(args, outBuf.data, outBuf.len);
    } else {
        clearOutputLength(args);
    }
    unixnu::aks_refkey::wipeBytes(outRaw, sizeof outRaw);
    return writeRc;
}

}  // namespace

#ifdef QCOM_MACOS_KEYSTORE_TRACE
extern "C" unsigned qcom_macos_aks_event_after(unsigned last, char *out, unsigned cap) {
    if (!out || !cap || !qcom_macos_console_login_enabled() ||
        __atomic_test_and_set(&eventsBusy, __ATOMIC_ACQUIRE)) return 0;
    KeybagEvent next = {};
    for (const auto &event : keybagEvents) {
        if (event.seq > last && publishedSequence - event.seq < kEventCapacity &&
            (!next.seq || event.seq < next.seq)) next = event;
    }
    __atomic_clear(&eventsBusy, __ATOMIC_RELEASE);
    if (!next.seq) return 0;
    const int n = snprintf(out, cap, "[q8b-aks] seq=%u up=%u pid=%d op=%u scope=%u result=%u "
                          "before=%u after=%u delay=%u caller=%u role=%u", next.seq, next.up, next.pid,
                          static_cast<unsigned>(next.op), next.scope, next.result, next.before,
                          next.after, next.delay, next.caller, next.role);
    return n > 0 && static_cast<unsigned>(n) < cap ? next.seq : 0;
}
#endif

extern "C" const qcom_macos_fv::QcomMacosFVServicesTable gQcomMacosFVServices = {
    pfFvNewVek,
    pfFvUnwrapVek,
    pfFvNewKek,
    pfFvRewrapKek,
    pfFvGetSize,
    pfFvNewMediaKey,
    pfFvUnwrapMediaKey,
    pfFvGetBlobState,
    pfFvSetProtection,
    pfFvUnwrapVekOpts,
    pfFvNewSiblingVek,
    pfFvDeriveVekKey,
    pfFvUnwrapAndMigrateVek,
};

extern "C" int32_t native_aks_keybag_load_slots(const uint8_t *slot0, const uint8_t *slot1) {
    auto cb = makeKeybagCallbacks();
    KeybagRequest request;
    if (passcodeResetRequested()) return gKeybag.reset(cb);

    uint8_t clean0[unixnu::aks_keybag::kSlotSize];
    uint8_t clean1[unixnu::aks_keybag::kSlotSize];
    const uint8_t *p0 = slot0;
    const uint8_t *p1 = slot1;
    unixnu::aks_keybag::SlotImage img;
    if (slot0 && img.decode(slot0) && img.blockedUntilSec != 0u) {
        img.blockedUntilSec = 0u;
        img.encode(clean0);
        p0 = clean0;
    }
    if (slot1 && img.decode(slot1) && img.blockedUntilSec != 0u) {
        img.blockedUntilSec = 0u;
        img.encode(clean1);
        p1 = clean1;
    }
    img.clear();
    int32_t rc = gKeybag.loadFromSlots(p0, p1, cb);
    unixnu::aks_crypto::wipeMemory(clean0, sizeof clean0);
    unixnu::aks_crypto::wipeMemory(clean1, sizeof clean1);
    return request.finish(KeybagOp::Load, rc);
}

extern "C" int32_t native_aks_verify_passcode_kernel(const uint8_t *passcode, size_t len) {
    if (!keybagModeEnabled()) return (int32_t)kAksUnsupported;
    KeybagSnapshot snap = snapshotKeybag();
    if (!snap.initialized) return (int32_t)kAksUnsupported;
    if (snap.corrupted) return (int32_t)unixnu::aks_keybag::kStatusNotPermitted;
    if (!snap.hasPasscode) return (int32_t)kAksNotFound;
    auto cb = makeKeybagCallbacks();
    unixnu::aks_keybag::PreparedKey prep;
    if (!unixnu::aks_keybag::KeybagEngine::derivePasscodeKey(cb, passcode, len, snap.salt, snap.kdf, prep)) {
        return (int32_t)kIOReturnBadArgument;
    }
    KeybagRequest request;
    return request.finish(KeybagOp::KernelVerify, gKeybag.verifyWithPrepared(prep, cb));
}

static int32_t setDevicePasscode(const uint8_t *oldPass, size_t oldLen,
                                 const uint8_t *newPass, size_t newLen,
                                 uint32_t kdfId, uint64_t handle) {
    if (!keybagModeEnabled()) return (int32_t)kAksUnsupported;
    KeybagSnapshot snap = snapshotKeybag();
    if (!snap.initialized) return (int32_t)kAksUnsupported;
    if (snap.corrupted) return (int32_t)unixnu::aks_keybag::kStatusNotPermitted;
    auto cb = makeKeybagCallbacks();
    unixnu::aks_keybag::PreparedKey oldPrep;
    const unixnu::aks_keybag::PreparedKey *oldPtr = nullptr;
    if (snap.hasPasscode) {
        if (!unixnu::aks_keybag::KeybagEngine::derivePasscodeKey(cb, oldPass, oldLen, snap.salt, snap.kdf, oldPrep)) {
            return (int32_t)unixnu::aks_keybag::kStatusWrongPasscode;
        }
        oldPtr = &oldPrep;
    }
    uint8_t newSalt[unixnu::aks_keybag::kSaltBytes];
    if (!cb.randomBytes(cb.ctx, newSalt, sizeof newSalt)) return (int32_t)kAksError;
    unixnu::aks_keybag::KdfParams kp;
    kp.id = (kdfId == unixnu::aks_keybag::kKdfArgon2id)
                ? unixnu::aks_keybag::kKdfArgon2id
                : unixnu::aks_keybag::kKdfPbkdf2Sha256;
    unixnu::aks_keybag::PreparedKey newPrep;
    if (!unixnu::aks_keybag::KeybagEngine::derivePasscodeKey(cb, newPass, newLen, newSalt, kp, newPrep)) {
        unixnu::aks_crypto::wipeMemory(newSalt, sizeof newSalt);
        return (int32_t)kIOReturnBadArgument;
    }
    unixnu::aks_crypto::wipeMemory(newSalt, sizeof newSalt);
    KeybagRequest request;
    return request.finish(KeybagOp::SetPasscode, gKeybag.commitPasscodeChange(oldPtr, newPrep, cb), handle);
}

extern "C" int32_t native_aks_set_passcode_kernel(const uint8_t *oldPass, size_t oldLen,
                                                  const uint8_t *newPass, size_t newLen,
                                                  uint32_t kdfId) {
    return setDevicePasscode(oldPass, oldLen, newPass, newLen, kdfId, kSystemHandle);
}

static int32_t removeDevicePasscode(const uint8_t *oldPass, size_t oldLen, uint64_t handle) {
    if (!keybagModeEnabled()) return (int32_t)kAksUnsupported;
    KeybagSnapshot snap = snapshotKeybag();
    if (!snap.initialized) return (int32_t)kAksUnsupported;
    if (snap.corrupted) return (int32_t)unixnu::aks_keybag::kStatusNotPermitted;
    if (!snap.hasPasscode) return (int32_t)unixnu::aks_keybag::kStatusSuccess;
    auto cb = makeKeybagCallbacks();
    unixnu::aks_keybag::PreparedKey oldPrep;
    if (!unixnu::aks_keybag::KeybagEngine::derivePasscodeKey(cb, oldPass, oldLen, snap.salt, snap.kdf, oldPrep)) {
        return (int32_t)unixnu::aks_keybag::kStatusWrongPasscode;
    }
    KeybagRequest request;
    return request.finish(KeybagOp::RemovePasscode, gKeybag.removePasscode(oldPrep, cb), handle);
}

extern "C" int32_t native_aks_remove_passcode_kernel(const uint8_t *oldPass, size_t oldLen) {
    return removeDevicePasscode(oldPass, oldLen, kSystemHandle);
}

extern "C" int32_t native_aks_enroll_ownership_kernel(const uint8_t tag[32]) {
    if (!keybagModeEnabled()) return (int32_t)kAksUnsupported;
    return fvEnrollOwnership(nullptr, tag);
}

extern "C" void native_aks_query_keybag_state(bool *hasPasscodeOut, bool *lockedOut,
                                              uint32_t *failedOut, uint32_t *blockedSecOut) {
    auto cb = makeKeybagCallbacks();
    KeybagLockGuard guard;
    if (hasPasscodeOut) *hasPasscodeOut = gKeybag.isInitialized() && gKeybag.hasPasscode();
    if (lockedOut) *lockedOut = gKeybag.isInitialized() && gKeybag.isLocked();
    if (failedOut) *failedOut = gKeybag.isInitialized() ? gKeybag.failedAttempts() : 0u;
    if (blockedSecOut) *blockedSecOut = gKeybag.isInitialized() ? gKeybag.blockedRemainingSec(cb) : 0u;
}

extern "C" size_t native_aks_encode_state(uint8_t *out, size_t capacity, uint32_t lockState) {
    uint32_t flags = kStateFlags;
    uint32_t sls = lockState;
    if (keybagModeEnabled()) {
        KeybagLockGuard guard;
        if (gKeybag.isInitialized()) {
            flags = gKeybag.stateFlags();
            sls = gKeybag.lockState();
        }
    }
    struct Entry { const char *key; uint64_t value; };
    const Entry entries[] = {{"ss", flags}, {"sls", sls}, {"sb", 0}, {"sfa", 0}, {"sgs", 0},
                             {"sas", 0}, {"sgpe", 0}, {"srcd", 0}, {"sms", 0}, {"bh", 0}};
    size_t total = 0;
    for (const Entry &e : entries) total += qcom_macos_fv::derKvIntBytes(e.key, e.value);
    qcom_macos_fv::DerOut w{out, capacity};
    w.put(0x31u);
    w.putLen(total);
    for (const Entry &e : entries) qcom_macos_fv::derPutKvInt(w, e.key, e.value);
    return w.ok ? w.n : 0;
}

extern "C" size_t native_aks_encode_internal_state(uint8_t *out, size_t capacity, uint32_t lockState,
                                                   const uint8_t *userUuid16) {
    uint32_t flags = kStateFlags;
    uint32_t sls = lockState;
    uint32_t sfa = 0, sb = 0;
    if (keybagModeEnabled()) {
        auto cb = makeKeybagCallbacks();
        KeybagLockGuard guard;
        if (gKeybag.isInitialized()) {
            flags = gKeybag.stateFlags();
            sls = gKeybag.lockState();
            sfa = gKeybag.failedAttempts();
            sb = gKeybag.blockedRemainingSec(cb);
        }
    }
    struct Entry { const char *key; uint64_t value; };
    const Entry entries[] = {
        {"ss", flags}, {"sls", sls}, {"sb", sb}, {"sfa", sfa}, {"sgs", 0},
        {"sas", 0}, {"sgpe", 0}, {"srcd", 0}, {"sms", 0}, {"bh", 0},
        {"lt", 0}, {"cxw", 0}, {"sllt", 0}, {"slpu", 0}, {"slpa", 0},
        {"slmu", 0}, {"slma", 0},
    };
    size_t total = 0;
    for (const Entry &e : entries) total += qcom_macos_fv::derKvIntBytes(e.key, e.value);
    if (userUuid16) total += qcom_macos_fv::derKvOctetBytes("uuuid", 16);
    qcom_macos_fv::DerOut w{out, capacity};
    w.put(0x31u);
    w.putLen(total);
    for (const Entry &e : entries) qcom_macos_fv::derPutKvInt(w, e.key, e.value);
    if (userUuid16) qcom_macos_fv::derPutKvOctet(w, "uuuid", userUuid16, 16);
    return w.ok ? w.n : 0;
}

extern "C" size_t native_aks_encode_fv_blob_state(uint8_t *out, size_t capacity,
                                                  const uint8_t kid16[16], const uint8_t id16[16]) {
    aks_fv_blob_state_s st = {};
    st.key_type = qcom_macos_fv::kBlobTypeVek;
    st.key_version = 1u;
    st.sfa = fvFailedAttempts(nullptr);
    st.sb = fvBackoffSeconds(nullptr);
    st.mua = 10u;
    if (kid16) memcpy(st.kid, kid16, 16u);
    if (id16) memcpy(st.id, id16, 16u);
    return qcom_macos_fv::encodeFvBlobStateDer(st, out, capacity);
}

extern "C" size_t native_aks_encode_config(uint8_t *out, size_t capacity, const uint8_t *groupUuid, const uint8_t *userUuid) {
    size_t total = qcom_macos_fv::derKvIntBytes("etp", 172800) + qcom_macos_fv::derKvIntBytes("epp", 604800) +
                   qcom_macos_fv::derKvIntBytes("mua", 10) + qcom_macos_fv::derKvIntBytes("cf", 1) +
                   qcom_macos_fv::derKvIntBytes("bd", 5) + qcom_macos_fv::derKvIntBytes("gp", 0) +
                   qcom_macos_fv::derKvIntBytes("cpg", 0);
    if (groupUuid) total += qcom_macos_fv::derKvOctetBytes("guuid", 16);
    if (userUuid) total += qcom_macos_fv::derKvOctetBytes("uuuid", 16);
    qcom_macos_fv::DerOut w{out, capacity};
    w.put(0x31u);
    w.putLen(total);
    qcom_macos_fv::derPutKvInt(w, "etp", 172800);
    qcom_macos_fv::derPutKvInt(w, "epp", 604800);
    if (groupUuid) qcom_macos_fv::derPutKvOctet(w, "guuid", groupUuid, 16);
    qcom_macos_fv::derPutKvInt(w, "mua", 10);
    qcom_macos_fv::derPutKvInt(w, "cf", 1);
    qcom_macos_fv::derPutKvInt(w, "bd", 5);
    if (userUuid) qcom_macos_fv::derPutKvOctet(w, "uuuid", userUuid, 16);
    qcom_macos_fv::derPutKvInt(w, "gp", 0);
    qcom_macos_fv::derPutKvInt(w, "cpg", 0);
    return w.ok ? w.n : 0;
}

class AppleKeyStoreUserClient final : public IOUserClient {
    OSDeclareDefaultStructors(AppleKeyStoreUserClient)
public:
    IOReturn clientClose() override { terminate(); return kIOReturnSuccess; }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                            OSObject *, void *) override {
        IOReturn rc = kAksUnsupported;
        if (!args) rc = kAksError;
        else switch (selector) {
        case 0: case 4: case 5: case 12: case 13: case 26: case 27: case 55: case 101: case 102: case kSelCacheFlow:
            args->scalarOutputCount = 0;
            rc = kIOReturnSuccess;
            break;
        case kSelLockDevice:
        case kSelLockDeviceNow: {
            const bool kbActive = keybagModeEnabled();
            KeybagSnapshot snap = kbActive ? snapshotKeybag() : KeybagSnapshot{};
            const bool useKb = kbActive && snap.initialized && snap.hasPasscode;
            if (!softScreenLockEnabled() && !useKb) break;
            if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            if (isPerUserBag(args->scalarInput[0])) {
                rc = perUserNotFoundEnabled() ? kAksNotFound : kAksUnsupported;
                break;
            }
            if (useKb) {
                KeybagLockGuard guard;
                rc = static_cast<IOReturn>(gKeybag.lock());
                if (rc == kIOReturnSuccess) __atomic_store_n(&gSoftDeviceLocked, 1u, __ATOMIC_RELEASE);
                break;
            }
            __atomic_store_n(&gSoftDeviceLocked, 1u, __ATOMIC_RELEASE);
            rc = kIOReturnSuccess;
            break;
        }
        case kSelUnlockDevice: {
            args->scalarOutputCount = 0;
            const uint64_t handle = args->scalarInputCount && args->scalarInput ? args->scalarInput[0] : 0;
            const bool hasScalarData = (!args->structureInput || !args->structureInputSize) &&
                args->scalarInput && args->scalarInputCount >= 3 && args->scalarInput[2] != 0;
            // UniXNU AppleKeyStoreState #13: a tagged scalar payload names an
            // ACM context. This service cannot authenticate that kind of request.
            if (hasScalarData && args->scalarInputCount >= 4 && args->scalarInput[3]) {
                KeybagRequest request;
                rc = request.finish(KeybagOp::ContextUnlock, kAksUnsupported, handle);
                break;
            }
            KeybagOp op = KeybagOp::EmptyUnlock;
            if (hasScalarData) op = KeybagOp::ScalarUnlock;
            else if (args->structureInput && args->structureInputSize) op = KeybagOp::StructureUnlock;
            // An empty session probe still observes the device's screen lock.
            if (op == KeybagOp::EmptyUnlock ? isPerUserBag(handle) : userCredentialTarget(handle)) {
                KeybagRequest request;
                rc = request.finish(op, missingUserBag(), handle);
                break;
            }
            if (keybagModeEnabled()) {
                KeybagSnapshot snap = snapshotKeybag();
                if (snap.initialized && snap.hasPasscode) {
                    uint8_t copiedPass[kMaxPasscodeBytes] = {};
                    const uint8_t *pass = static_cast<const uint8_t *>(args->structureInput);
                    size_t passLen = args->structureInputSize;
                    if (hasScalarData) {
                        if (!args->scalarInput[1] || args->scalarInput[2] > kMaxPasscodeBytes ||
                            native_aks_keybag_copyin(args->scalarInput[1], copiedPass,
                                                     static_cast<size_t>(args->scalarInput[2])) != 0) {
                            unixnu::aks_crypto::wipeMemory(copiedPass, sizeof copiedPass);
                            rc = kIOReturnBadArgument;
                            break;
                        }
                        pass = copiedPass;
                        passLen = static_cast<size_t>(args->scalarInput[2]);
                    }
                    if (!pass || passLen == 0u) {
                        KeybagRequest request;
                        rc = request.finish(KeybagOp::EmptyUnlock,
                            gKeybag.isLocked() ? kAksNotPermitted : kIOReturnSuccess, handle);
                        break;
                    }
                    auto cb = makeKeybagCallbacks();
                    unixnu::aks_keybag::PreparedKey prep;
                    const bool ok = unixnu::aks_keybag::KeybagEngine::derivePasscodeKey(
                        cb, pass, passLen, snap.salt, snap.kdf, prep);
                    unixnu::aks_crypto::wipeMemory(copiedPass, sizeof copiedPass);
                    if (!ok) {
                        rc = kIOReturnBadArgument;
                        break;
                    }
                    KeybagRequest request;
                    rc = request.finish(op, gKeybag.unlockWithPrepared(prep, cb), handle);
                    if (rc == kIOReturnSuccess) __atomic_store_n(&gSoftDeviceLocked, 0u, __ATOMIC_RELEASE);
                    break;
                }
            }
            if (!softScreenLockEnabled()) {
                rc = kIOReturnSuccess;
                break;
            }
            bool hasPasscode = (args->scalarInputCount >= 3 && args->scalarInput &&
                                args->scalarInput[1] != 0 && args->scalarInput[2] != 0) ||
                               (args->structureInput && args->structureInputSize > 0);
            if (__atomic_load_n(&gSoftDeviceLocked, __ATOMIC_ACQUIRE) != 0 && !hasPasscode) {
                rc = kAksNotPermitted;
                break;
            }
            if (hasPasscode) __atomic_store_n(&gSoftDeviceLocked, 0u, __ATOMIC_RELEASE);
            rc = kIOReturnSuccess;
            break;
        }
        case kSelGetSystem:
            if (args->scalarOutputCount < 1 || !args->scalarOutput) { rc = kIOReturnBadArgument; break; }
            args->scalarOutput[0] = kSystemHandle;
            args->scalarOutputCount = 1;
            rc = kIOReturnSuccess;
            break;
        case kSelLockState:
            rc = (args->scalarInputCount == 1 && args->scalarOutputCount == 1 && args->scalarOutput)
                     ? kIOReturnSuccess : kIOReturnBadArgument;
            if (rc == kIOReturnSuccess) {
                uint64_t outFlags = kUnlockedSinceBoot;
                if (keybagModeEnabled()) {
                    KeybagLockGuard guard;
                    if (gKeybag.isInitialized()) outFlags = static_cast<uint64_t>(gKeybag.stateFlags());
                }
                args->scalarOutput[0] = outFlags;
            }
            break;
        case kSelDeviceState:
        case kSelExtendedDeviceState: {
            if (args->scalarInputCount > 1 || args->scalarOutputCount != 0 ||
                (args->scalarInputCount == 1 && !args->scalarInput)) {
                rc = kIOReturnBadArgument;
                break;
            }
            if (args->scalarInputCount == 1 && isPerUserBag(args->scalarInput[0]) && perUserNotFoundEnabled()) {
                rc = kAksNotFound;
                break;
            }
            uint8_t der[160];
            size_t n = native_aks_encode_state(der, sizeof der, native_aks_lock_state());
            if (!n) { rc = kIOReturnNoSpace; break; }
            rc = writeOutput(args, der, n);
            break;
        }
        case kSelWrapKey: rc = wrapKey(args); break;
        case kSelUnwrapKey: rc = unwrapKey(args); break;
        case kSelBagUuid: rc = bagUuid(args); break;
        case kSelGetConfiguration: {
            if (args->scalarInputCount > 1 || args->scalarOutputCount != 0 ||
                (args->scalarInputCount == 1 && !args->scalarInput)) {
                rc = kIOReturnBadArgument;
                break;
            }
            if (args->scalarInputCount == 1 && isPerUserBag(args->scalarInput[0]) && perUserNotFoundEnabled()) {
                rc = kAksNotFound;
                break;
            }
            uint8_t key[32], guuid[32], uuuid[32];
            const uint8_t *gp = nullptr, *up = nullptr;
            if (deviceKey(key)) {
                const uint8_t gl = 'G', ul = 'U';
                Sha256 hg, hu;
                hg.update(key, 32); hg.update(&gl, 1); hg.final(guuid);
                hu.update(key, 32); hu.update(&ul, 1); hu.final(uuuid);
                gp = guuid;
                up = uuuid;
            }
            uint8_t der[192];
            size_t n = native_aks_encode_config(der, sizeof der, gp, up);
            if (!n) { rc = kIOReturnNoSpace; break; }
            rc = writeOutput(args, der, n);
            break;
        }
        case kSelGeneration:
            if (args->scalarInputCount != 2 || !args->scalarOutput || args->scalarOutputCount != 1) { rc = kIOReturnBadArgument; break; }
            args->scalarOutput[0] = 0;
            rc = kIOReturnSuccess;
            break;
        case kSelChangeSecret: {
            if (!keybagModeEnabled()) break;
            if (args->scalarInputCount != 12 || !args->scalarInput ||
                args->scalarOutputCount < 1 || !args->scalarOutput) {
                rc = kIOReturnBadArgument;
                break;
            }
            const uint64_t handle = args->scalarInput[0];
            if (userCredentialTarget(handle)) {
                KeybagRequest request;
                const auto op = args->scalarInput[6] ? KeybagOp::SetPasscode : KeybagOp::RemovePasscode;
                rc = request.finish(op, missingUserBag(), handle);
                break;
            }
            if (args->scalarInput[8] != 0) {
                rc = kAksUnsupported;
                break;
            }
            const int64_t oldLenSigned = static_cast<int64_t>(args->scalarInput[4]);
            const int64_t newLenSigned = static_cast<int64_t>(args->scalarInput[6]);
            if (oldLenSigned < 0 || oldLenSigned > static_cast<int64_t>(kMaxPasscodeBytes) ||
                newLenSigned < 0 || newLenSigned > static_cast<int64_t>(kMaxPasscodeBytes)) {
                rc = kIOReturnBadArgument;
                break;
            }
            const size_t oldLen = static_cast<size_t>(oldLenSigned);
            const size_t newLen = static_cast<size_t>(newLenSigned);
            uint8_t oldBuf[kMaxPasscodeBytes] = {};
            uint8_t newBuf[kMaxPasscodeBytes] = {};
            bool copyOk = true;
            if (oldLen > 0 && (args->scalarInput[3] == 0 ||
                               native_aks_keybag_copyin(args->scalarInput[3], oldBuf, oldLen) != 0)) {
                copyOk = false;
            }
            if (copyOk && newLen > 0 && (args->scalarInput[5] == 0 ||
                                         native_aks_keybag_copyin(args->scalarInput[5], newBuf, newLen) != 0)) {
                copyOk = false;
            }
            if (!copyOk) {
                unixnu::aks_crypto::wipeMemory(oldBuf, sizeof oldBuf);
                unixnu::aks_crypto::wipeMemory(newBuf, sizeof newBuf);
                args->scalarOutputCount = 0;
                rc = kIOReturnBadArgument;
                break;
            }
            if (newLen == 0) {
                rc = static_cast<IOReturn>(removeDevicePasscode(oldBuf, oldLen, handle));
            } else {
                rc = static_cast<IOReturn>(setDevicePasscode(
                    oldBuf, oldLen, newBuf, newLen, unixnu::aks_keybag::kKdfArgon2id, handle));
            }
            unixnu::aks_crypto::wipeMemory(oldBuf, sizeof oldBuf);
            unixnu::aks_crypto::wipeMemory(newBuf, sizeof newBuf);
            if (rc == kIOReturnSuccess) {
                args->scalarOutput[0] = 0;
                args->scalarOutputCount = 1;
            } else {
                args->scalarOutputCount = 0;
            }
            break;
        }
        case kSelVerifyPassword: {
            if (!keybagModeEnabled()) break;
            if (args->scalarInputCount != 5 || !args->scalarInput) {
                rc = kIOReturnBadArgument;
                break;
            }
            const auto op = args->scalarInput[4] ? KeybagOp::VerifyWithContext : KeybagOp::Verify;
            if (userCredentialTarget(args->scalarInput[0])) {
                KeybagRequest request;
                rc = request.finish(op, missingUserBag(), args->scalarInput[0]);
                break;
            }
            KeybagSnapshot snap = snapshotKeybag();
            if (!snap.initialized) break;
            if (snap.corrupted) { rc = kAksNotPermitted; break; }
            if (!snap.hasPasscode) { rc = kAksNotFound; break; }
            const uint64_t packedAddr = args->scalarInput[2];
            const uint64_t packedLen = args->scalarInput[3];
            if (packedAddr == 0 || packedLen < 5u || packedLen > kMaxPackedVerifyBytes) {
                rc = kIOReturnBadArgument;
                break;
            }
            uint8_t packed[kMaxPackedVerifyBytes] = {};
            if (native_aks_keybag_copyin(packedAddr, packed, static_cast<size_t>(packedLen)) != 0) {
                unixnu::aks_crypto::wipeMemory(packed, sizeof packed);
                rc = kIOReturnBadArgument;
                break;
            }
            // Standard libaks _aks_pack_data layout: [u32 itemCount, u32 item0Len, u8 item0Bytes[align4]].
            // Also supports legacy synthetic 1-word header [u32 passLen, u8 passBytes...].
            const uint32_t w0 = unixnu::aks_crypto::loadLe32(packed);
            const uint8_t *passPtr = nullptr;
            uint32_t passLen = 0;
            if (packedLen >= 8u && w0 >= 1u && w0 <= 8u) {
                const uint32_t w1 = unixnu::aks_crypto::loadLe32(packed + 4);
                const uint64_t aligned = (static_cast<uint64_t>(w1) + 3ULL) & ~3ULL;
                if (w1 > 0u && w1 <= kMaxPasscodeBytes && 8ULL + aligned <= packedLen) {
                    passPtr = packed + 8;
                    passLen = w1;
                }
            }
            if (!passPtr && w0 > 0u && w0 <= kMaxPasscodeBytes && 4ULL + static_cast<uint64_t>(w0) <= packedLen) {
                passPtr = packed + 4;
                passLen = w0;
            }
            if (!passPtr || passLen == 0u) {
                unixnu::aks_crypto::wipeMemory(packed, sizeof packed);
                rc = kIOReturnBadArgument;
                break;
            }
            auto cb = makeKeybagCallbacks();
            unixnu::aks_keybag::PreparedKey prep;
            const bool derived = unixnu::aks_keybag::KeybagEngine::derivePasscodeKey(
                cb, passPtr, passLen, snap.salt, snap.kdf, prep);
            unixnu::aks_crypto::wipeMemory(packed, sizeof packed);
            if (!derived) {
                rc = kIOReturnBadArgument;
                break;
            }
            KeybagRequest request;
            rc = request.finish(op, gKeybag.verifyWithPrepared(prep, cb), args->scalarInput[0]);
            break;
        }
        case kSelSaveBag: {
            if (!keybagModeEnabled()) break;
            if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            if (isPerUserBag(args->scalarInput[0])) {
                rc = perUserNotFoundEnabled() ? kAksNotFound : kAksUnsupported;
                break;
            }
            constexpr size_t kSz = unixnu::aks_keybag::kSlotSize;
            uint8_t *slotBuf = static_cast<uint8_t *>(native_aks_keybag_alloc_scratch(kSz));
            if (!slotBuf) { rc = kIOReturnNoMemory; break; }
            bool exported = false;
            {
                KeybagLockGuard guard;
                exported = gKeybag.exportActiveSlot(slotBuf);
            }
            rc = exported ? writeOutput(args, slotBuf, kSz) : kAksNotPermitted;
            native_aks_keybag_free_scratch(slotBuf, kSz);
            break;
        }
        case kSelLoadBag: {
            if (!keybagModeEnabled()) break;
            if (args->scalarInputCount != 0 || args->scalarOutputCount < 1 || !args->scalarOutput) {
                rc = kIOReturnBadArgument;
                break;
            }
            const auto *blob = static_cast<const uint8_t *>(args->structureInput);
            if (!blob || !unixnu::aks_keybag::KeybagEngine::validateSlotBlob(blob, args->structureInputSize)) {
                args->scalarOutputCount = 0;
                rc = kAksNotPermitted;
                break;
            }
            args->scalarOutput[0] = kSystemHandle;
            args->scalarOutputCount = 1;
            rc = kIOReturnSuccess;
            break;
        }
        case kSelStashCreate: {
            if (!keybagModeEnabled()) break;
            if (args->scalarInputCount != 2 || !args->scalarInput ||
                args->scalarOutputCount < 1 || !args->scalarOutput) {
                rc = kIOReturnBadArgument;
                break;
            }
            if (isPerUserBag(args->scalarInput[0])) {
                args->scalarOutputCount = 0;
                rc = perUserNotFoundEnabled() ? kAksNotFound : kAksUnsupported;
                break;
            }
            KeybagLockGuard guard;
            if (!gKeybag.isInitialized() || gKeybag.isCorrupted()) {
                args->scalarOutputCount = 0;
                rc = kAksNotPermitted;
                break;
            }
            args->scalarOutput[0] = gKeybag.isLocked() ? 0u : 1u;
            args->scalarOutputCount = 1;
            rc = kIOReturnSuccess;
            break;
        }
        case kSelRefKey: rc = refKeyCall(args); break;
        case kSelFvNewVek: {
            if (!keybagModeEnabled()) break;
            if (args->scalarInputCount != 2 || (!args->scalarInput && !args->structureInput) ||
                args->scalarOutputCount != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            uint8_t derIn[qcom_macos_fv::kMaxFvDerInputBytes] = {};
            size_t derLen = 0;
            rc = copyFvDerInput(args, 0u, 1u, derIn, derLen);
            if (rc != kIOReturnSuccess) {
                unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                break;
            }
            aks_fv_param_s params = {};
            const uint8_t *pass = nullptr, *ver = nullptr, *uuid = nullptr;
            size_t passLen = 0, verLen = 0, uuidLen = 0;
            uint8_t uuid16[16] = {};
            if (derLen > 0u) {
                const uint8_t *seq = nullptr;
                size_t seqLen = 0, cur = 0;
                if (!qcom_macos_fv::derEnterSequence(derIn, derLen, seq, seqLen) ||
                    !qcom_macos_fv::derReadFvParams(seq, seqLen, cur, params) ||
                    !qcom_macos_fv::derReadOctet(seq, seqLen, cur, pass, passLen) ||
                    !qcom_macos_fv::derReadOctet(seq, seqLen, cur, ver, verLen) ||
                    !qcom_macos_fv::derReadOctet(seq, seqLen, cur, uuid, uuidLen) ||
                    uuidLen > 16u) {
                    unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                    rc = kAksDecodeError;
                    break;
                }
                if (uuid && uuidLen) memcpy(uuid16, uuid, uuidLen);
            }
            uint8_t wvek[qcom_macos_fv::kWvekBlobBytes], rawVek[32];
            uint32_t keyFlags = 1u;
            int32_t frc = qcom_macos_fv::opNewVek(makeFvEnv(), &params, pass, passLen, ver, verLen,
                                           uuid16, nullptr, (passLen == 0u && verLen == 0u),
                                           wvek, rawVek, keyFlags);
            unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
            if (frc != qcom_macos_fv::kFvOk) {
                unixnu::aks_crypto::wipeMemory(wvek, sizeof wvek);
                unixnu::aks_crypto::wipeMemory(rawVek, sizeof rawVek);
                rc = static_cast<IOReturn>(frc);
                break;
            }
            uint8_t derOut[320];
            size_t outLen = qcom_macos_fv::encodeFvNewVekDer(wvek, rawVek, keyFlags, derOut, sizeof derOut);
            unixnu::aks_crypto::wipeMemory(wvek, sizeof wvek);
            unixnu::aks_crypto::wipeMemory(rawVek, sizeof rawVek);
            rc = outLen ? writeOutput(args, derOut, outLen) : kIOReturnNoSpace;
            unixnu::aks_crypto::wipeMemory(derOut, sizeof derOut);
            break;
        }
        case kSelFvUnwrapVek: {
            if (!keybagModeEnabled()) break;
            if (args->scalarInputCount != 3 || (!args->scalarInput && !args->structureInput) ||
                args->scalarOutputCount != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            uint8_t derIn[qcom_macos_fv::kMaxFvDerInputBytes] = {};
            size_t derLen = 0;
            rc = copyFvDerInput(args, 0u, 1u, derIn, derLen);
            if (rc != kIOReturnSuccess || derLen == 0u) {
                unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                rc = (rc == kIOReturnSuccess) ? kIOReturnBadArgument : rc;
                break;
            }
            const uint32_t opts = args->scalarInput ? static_cast<uint32_t>(args->scalarInput[2]) : 0u;
            aks_fv_param_s params = {};
            const uint8_t *seq = nullptr, *pass = nullptr, *ver = nullptr, *wvek = nullptr, *acm = nullptr;
            size_t seqLen = 0, cur = 0, passLen = 0, verLen = 0, wvekLen = 0, acmLen = 0;
            if (!qcom_macos_fv::derEnterSequence(derIn, derLen, seq, seqLen) ||
                !qcom_macos_fv::derReadFvParams(seq, seqLen, cur, params) ||
                !qcom_macos_fv::derReadOctet(seq, seqLen, cur, pass, passLen) ||
                !qcom_macos_fv::derReadOctet(seq, seqLen, cur, ver, verLen) ||
                !qcom_macos_fv::derReadOctet(seq, seqLen, cur, wvek, wvekLen)) {
                unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                rc = kAksDecodeError;
                break;
            }
            if (cur < seqLen) (void)qcom_macos_fv::derReadOctet(seq, seqLen, cur, acm, acmLen);
            uint8_t rawVek[32];
            uint32_t keyFlags = 1u;
            int32_t frc = qcom_macos_fv::opUnwrapVek(makeFvEnv(), &params, opts, pass, passLen,
                                              ver, verLen, wvek, wvekLen, rawVek, keyFlags);
            unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
            if (frc != qcom_macos_fv::kFvOk) {
                unixnu::aks_crypto::wipeMemory(rawVek, sizeof rawVek);
                rc = static_cast<IOReturn>(frc);
                break;
            }
            uint8_t derOut[64];
            size_t outLen = qcom_macos_fv::encodeFvKeyOnlyDer(rawVek, keyFlags, derOut, sizeof derOut);
            unixnu::aks_crypto::wipeMemory(rawVek, sizeof rawVek);
            rc = outLen ? writeOutput(args, derOut, outLen) : kIOReturnNoSpace;
            unixnu::aks_crypto::wipeMemory(derOut, sizeof derOut);
            break;
        }
        case kSelFvNewKek: {
            if (!keybagModeEnabled()) break;
            if (args->scalarInputCount != 3 || (!args->scalarInput && !args->structureInput) ||
                args->scalarOutputCount != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            const uint32_t kekType = args->scalarInput ? static_cast<uint32_t>(args->scalarInput[0]) : 0u;
            uint8_t derIn[qcom_macos_fv::kMaxFvDerInputBytes] = {};
            size_t derLen = 0;
            rc = copyFvDerInput(args, 1u, 2u, derIn, derLen);
            if (rc != kIOReturnSuccess) {
                unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                break;
            }
            aks_fv_param_s params = {};
            const uint8_t *pass = nullptr, *uuid = nullptr;
            size_t passLen = 0, uuidLen = 0;
            uint8_t uuid16[16] = {};
            if (derLen > 0u) {
                const uint8_t *seq = nullptr;
                size_t seqLen = 0, cur = 0;
                if (!qcom_macos_fv::derEnterSequence(derIn, derLen, seq, seqLen) ||
                    !qcom_macos_fv::derReadFvParams(seq, seqLen, cur, params) ||
                    !qcom_macos_fv::derReadOctet(seq, seqLen, cur, pass, passLen) ||
                    !qcom_macos_fv::derReadOctet(seq, seqLen, cur, uuid, uuidLen) ||
                    uuidLen > 16u) {
                    unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                    rc = kAksDecodeError;
                    break;
                }
                if (uuid && uuidLen) memcpy(uuid16, uuid, uuidLen);
            }
            uint8_t wkek[qcom_macos_fv::kWkekBlobBytes];
            int32_t frc = qcom_macos_fv::opNewKek(makeFvEnv(), &params, kekType, pass, passLen, uuid16, wkek);
            unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
            if (frc != qcom_macos_fv::kFvOk) {
                unixnu::aks_crypto::wipeMemory(wkek, sizeof wkek);
                rc = static_cast<IOReturn>(frc);
                break;
            }
            uint8_t derOut[160];
            size_t outLen = qcom_macos_fv::encodeFvSingleBlobDer(wkek, sizeof wkek, derOut, sizeof derOut);
            unixnu::aks_crypto::wipeMemory(wkek, sizeof wkek);
            rc = outLen ? writeOutput(args, derOut, outLen) : kIOReturnNoSpace;
            unixnu::aks_crypto::wipeMemory(derOut, sizeof derOut);
            break;
        }
        case kSelFvRewrapKek: {
            if (!keybagModeEnabled()) break;
            if (args->scalarInputCount != 2 || (!args->scalarInput && !args->structureInput) ||
                args->scalarOutputCount != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            uint8_t derIn[qcom_macos_fv::kMaxFvDerInputBytes] = {};
            size_t derLen = 0;
            rc = copyFvDerInput(args, 0u, 1u, derIn, derLen);
            if (rc != kIOReturnSuccess || derLen == 0u) {
                unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                rc = (rc == kIOReturnSuccess) ? kIOReturnBadArgument : rc;
                break;
            }
            aks_fv_param_s params = {};
            const uint8_t *seq = nullptr, *oldPass = nullptr, *oldVer = nullptr, *uuid = nullptr, *newPass = nullptr;
            size_t seqLen = 0, cur = 0, oldPassLen = 0, oldVerLen = 0, uuidLen = 0, newPassLen = 0;
            if (!qcom_macos_fv::derEnterSequence(derIn, derLen, seq, seqLen) ||
                !qcom_macos_fv::derReadFvParams(seq, seqLen, cur, params) ||
                !qcom_macos_fv::derReadOctet(seq, seqLen, cur, oldPass, oldPassLen) ||
                !qcom_macos_fv::derReadOctet(seq, seqLen, cur, oldVer, oldVerLen) ||
                !qcom_macos_fv::derReadOctet(seq, seqLen, cur, uuid, uuidLen) ||
                !qcom_macos_fv::derReadOctet(seq, seqLen, cur, newPass, newPassLen) ||
                uuidLen > 16u) {
                unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                rc = kAksDecodeError;
                break;
            }
            uint8_t uuid16[16] = {};
            if (uuid && uuidLen) memcpy(uuid16, uuid, uuidLen);
            uint8_t newWkek[qcom_macos_fv::kWkekBlobBytes];
            int32_t frc = qcom_macos_fv::opRewrapKek(makeFvEnv(), &params, oldPass, oldPassLen,
                                              oldVer, oldVerLen, uuidLen ? uuid16 : nullptr,
                                              newPass, newPassLen, newWkek);
            unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
            if (frc != qcom_macos_fv::kFvOk) {
                unixnu::aks_crypto::wipeMemory(newWkek, sizeof newWkek);
                rc = static_cast<IOReturn>(frc);
                break;
            }
            uint8_t derOut[160];
            size_t outLen = qcom_macos_fv::encodeFvSingleBlobDer(newWkek, sizeof newWkek, derOut, sizeof derOut);
            unixnu::aks_crypto::wipeMemory(newWkek, sizeof newWkek);
            rc = outLen ? writeOutput(args, derOut, outLen) : kIOReturnNoSpace;
            unixnu::aks_crypto::wipeMemory(derOut, sizeof derOut);
            break;
        }
        case kSelFvGetSize: {
            if (!keybagModeEnabled()) break;
            if (args->scalarInputCount != 1 || !args->scalarInput ||
                args->scalarOutputCount < 1 || !args->scalarOutput) {
                rc = kIOReturnBadArgument;
                break;
            }
            args->scalarOutput[0] = qcom_macos_fv::blobSizeForType(static_cast<uint32_t>(args->scalarInput[0]));
            args->scalarOutputCount = 1;
            rc = kIOReturnSuccess;
            break;
        }
        case kSelFvImport: {
            if (!keybagModeEnabled()) break;
            if (args->scalarInputCount < 1 || !args->scalarInput || args->scalarOutputCount != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            const uint32_t importType = static_cast<uint32_t>(args->scalarInput[0]);
            uint8_t derIn[qcom_macos_fv::kMaxFvDerInputBytes] = {};
            size_t derLen = 0;
            rc = copyFvDerInput(args, 1u, 2u, derIn, derLen);
            if (rc != kIOReturnSuccess || derLen == 0u) {
                unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                rc = (rc == kIOReturnSuccess) ? kIOReturnBadArgument : rc;
                break;
            }
            aks_fv_param_s params = {};
            const uint8_t *seq = nullptr, *rawKey = nullptr, *uuid = nullptr;
            size_t seqLen = 0, cur = 0, rawKeyLen = 0, uuidLen = 0;
            if (!qcom_macos_fv::derEnterSequence(derIn, derLen, seq, seqLen) ||
                !qcom_macos_fv::derReadFvParams(seq, seqLen, cur, params) ||
                !qcom_macos_fv::derReadOctet(seq, seqLen, cur, rawKey, rawKeyLen) ||
                rawKeyLen != 32u ||
                !qcom_macos_fv::derReadOctet(seq, seqLen, cur, uuid, uuidLen) ||
                uuidLen > 16u) {
                unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                rc = kAksDecodeError;
                break;
            }
            uint8_t uuid16[16] = {};
            if (uuid && uuidLen) memcpy(uuid16, uuid, uuidLen);
            uint8_t derOut[320];
            size_t outLen = 0;
            int32_t frc = qcom_macos_fv::kFvOk;
            if (importType == qcom_macos_fv::kBlobTypeKek) {
                uint8_t devKey[32], wkek[qcom_macos_fv::kWkekBlobBytes];
                frc = qcom_macos_fv::checkEnvReady(makeFvEnv(), devKey, false);
                if (frc == qcom_macos_fv::kFvOk) {
                    frc = qcom_macos_fv::wrapRawKekToBlob(makeFvEnv(), devKey, 0u, rawKey, nullptr, 0u, uuid16, wkek);
                    if (frc == qcom_macos_fv::kFvOk) {
                        outLen = qcom_macos_fv::encodeFvSingleBlobDer(wkek, sizeof wkek, derOut, sizeof derOut);
                    }
                    unixnu::aks_crypto::wipeMemory(wkek, sizeof wkek);
                    unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
                }
            } else {
                uint8_t wvek[qcom_macos_fv::kWvekBlobBytes], outRaw[32];
                uint32_t kf = 1u;
                frc = qcom_macos_fv::opNewVek(makeFvEnv(), &params, nullptr, 0u, nullptr, 0u, uuid16,
                                       rawKey, false, wvek, outRaw, kf);
                if (frc == qcom_macos_fv::kFvOk) {
                    outLen = qcom_macos_fv::encodeFvSingleBlobDer(wvek, sizeof wvek, derOut, sizeof derOut);
                }
                unixnu::aks_crypto::wipeMemory(wvek, sizeof wvek);
                unixnu::aks_crypto::wipeMemory(outRaw, sizeof outRaw);
            }
            unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
            rc = (frc != qcom_macos_fv::kFvOk) ? static_cast<IOReturn>(frc)
                                        : (outLen ? writeOutput(args, derOut, outLen) : kIOReturnNoSpace);
            unixnu::aks_crypto::wipeMemory(derOut, sizeof derOut);
            break;
        }
        case kSelFvSetProtection: {
            if (!keybagModeEnabled()) break;
            if (args->scalarInputCount != 4 || !args->scalarInput || args->scalarOutputCount != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            const uint32_t subOp = static_cast<uint32_t>(args->scalarInput[0]);
            uint8_t derIn[qcom_macos_fv::kMaxFvDerInputBytes] = {};
            size_t derLen = 0;
            rc = copyFvDerInput(args, 2u, 3u, derIn, derLen);
            if (rc != kIOReturnSuccess) {
                unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                break;
            }

            aks_fv_param_s params = {};
            const uint8_t *d1 = nullptr, *d2 = nullptr, *d3 = nullptr;
            size_t l1 = 0, l2 = 0, l3 = 0;
            if (derLen > 0u) {
                const uint8_t *seq = nullptr;
                size_t seqLen = 0, cur = 0;
                if (qcom_macos_fv::derEnterSequence(derIn, derLen, seq, seqLen) &&
                    qcom_macos_fv::derReadFvParams(seq, seqLen, cur, params)) {
                    if (cur < seqLen) (void)qcom_macos_fv::derReadOctet(seq, seqLen, cur, d1, l1);
                    if (cur < seqLen) (void)qcom_macos_fv::derReadOctet(seq, seqLen, cur, d2, l2);
                    if (cur < seqLen) (void)qcom_macos_fv::derReadOctet(seq, seqLen, cur, d3, l3);
                } else if (subOp == kFvOpEnableSysProt || subOp == kFvOpBindKek2 ||
                           subOp == kFvOpBindKek3 || subOp == kFvOpBindKek12) {
                    unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                    rc = kAksDecodeError;
                    break;
                }
            }

            const bool canWriteOut =
                (args->structureOutput && args->structureOutputSize >= 5u) ||
                args->structureOutputDescriptor != nullptr;

            if (subOp == kFvOpEnableSysProt || subOp == kFvOpBindKek2 ||
                subOp == kFvOpBindKek3 || subOp == kFvOpBindKek12) {
                uint8_t updated[qcom_macos_fv::kWvekBlobBytes];
                int32_t frc = (subOp == kFvOpEnableSysProt)
                    ? qcom_macos_fv::opEnableSystemProtectionOnWvek(makeFvEnv(), d3, l3, updated)
                    : qcom_macos_fv::opBindKekToWvek(makeFvEnv(), d1, l1, d2, l2, d3, l3, updated);
                unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                if (frc != qcom_macos_fv::kFvOk) {
                    unixnu::aks_crypto::wipeMemory(updated, sizeof updated);
                    rc = static_cast<IOReturn>(frc);
                    break;
                }
                uint8_t derOut[320];
                size_t outLen = qcom_macos_fv::encodeFvSingleBlobDer(updated, sizeof updated, derOut, sizeof derOut);
                unixnu::aks_crypto::wipeMemory(updated, sizeof updated);
                rc = outLen ? writeOutput(args, derOut, outLen) : kIOReturnNoSpace;
                unixnu::aks_crypto::wipeMemory(derOut, sizeof derOut);
                break;
            }
            if (subOp == kFvOpOwnersExist) {
                unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                const bool hasOwner = fvHasOwnership(nullptr);
                uint8_t der[5] = {0x30, 0x03, 0x04, 0x01, static_cast<uint8_t>(hasOwner ? 1u : 0u)};
                if (canWriteOut) {
                    rc = writeOutput(args, der, sizeof der);
                    if (rc != kIOReturnSuccess) break;
                }
                rc = hasOwner ? kIOReturnSuccess : kAksNotFound;
                break;
            }
            if (subOp == kFvOpGrantOwnership) {
                uint8_t ownerTag[32];
                unixnu::aks_crypto::sha256(derIn, derLen, ownerTag);
                unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                rc = static_cast<IOReturn>(fvEnrollOwnership(nullptr, ownerTag));
                unixnu::aks_crypto::wipeMemory(ownerTag, sizeof ownerTag);
                uint8_t der[5] = {0x30, 0x03, 0x04, 0x01, 0x01};
                if (rc == kIOReturnSuccess) {
                    if (canWriteOut) rc = writeOutput(args, der, sizeof der);
                    else clearOutputLength(args);
                }
                break;
            }
            if (subOp == kFvOpLockVolumeBag) {
                unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                clearOutputLength(args);
                rc = static_cast<IOReturn>(fvLockVolumeBag(nullptr));
                break;
            }
            if (subOp == kFvOpSidpStatus) {
                unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                static constexpr uint8_t kSidpDer[9] = {
                    0x30, 0x07, 0x04, 0x05, 0x30, 0x03, 0x04, 0x01, 0x00,
                };
                if ((args->structureOutput && args->structureOutputSize >= sizeof kSidpDer) ||
                    args->structureOutputDescriptor != nullptr) {
                    rc = writeOutput(args, kSidpDer, sizeof kSidpDer);
                    if (rc != kIOReturnSuccess) break;
                } else {
                    clearOutputLength(args);
                }
                rc = kIOReturnSuccess;
                break;
            }
            if (subOp == kFvOpNoop5 || subOp == kFvOpDeleteVerifier || subOp == kFvOpNoop14 ||
                subOp == kFvOpNoop15 || subOp == kFvOpNoop22) {
                unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
                clearOutputLength(args);
                rc = fvIsCorrupted(nullptr) ? kAksNotPermitted : kIOReturnSuccess;
                break;
            }
            unixnu::aks_crypto::wipeMemory(derIn, sizeof derIn);
            rc = kAksUnsupported;
            break;
        }
        case kSelFvGetBlobState: {
            if (!keybagModeEnabled()) break;
            if (args->scalarInputCount != 0 || args->scalarOutputCount != 0 ||
                !args->structureInput || args->structureInputSize == 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            const auto *inBytes = static_cast<const uint8_t *>(args->structureInput);
            const size_t inLen = args->structureInputSize;
            const uint8_t *blob = inBytes;
            size_t blobLen = inLen;

            // Standard libaks _aks_fv_get_blob_state wraps [fv_params, blob] in SEQUENCE (0x30).
            const uint8_t *seq = nullptr;
            size_t seqLen = 0, cur = 0;
            aks_fv_param_s params = {};
            const uint8_t *parsedBlob = nullptr;
            size_t parsedBlobLen = 0;
            if (qcom_macos_fv::derEnterSequence(inBytes, inLen, seq, seqLen) &&
                qcom_macos_fv::derReadFvParams(seq, seqLen, cur, params) &&
                qcom_macos_fv::derReadOctet(seq, seqLen, cur, parsedBlob, parsedBlobLen)) {
                blob = parsedBlob;
                blobLen = parsedBlobLen;
            }

            aks_fv_blob_state_s st = {};
            int32_t frc = qcom_macos_fv::opGetBlobState(makeFvEnv(), blob, blobLen, st);
            if (frc != qcom_macos_fv::kFvOk) {
                rc = static_cast<IOReturn>(frc);
                break;
            }
            uint8_t der[320];
            size_t n = qcom_macos_fv::encodeFvBlobStateDer(st, der, sizeof der);
            rc = n ? writeOutput(args, der, n) : kIOReturnNoSpace;
            break;
        }
        case kSelChangeSecretEpilogue:
            if (!keybagModeEnabled()) break;
            args->scalarOutputCount = 0;
            rc = fvIsCorrupted(nullptr) ? kAksNotPermitted : kIOReturnSuccess;
            break;
        case kSelSeSupportInRm:
            if (!keybagModeEnabled()) break;
            args->scalarOutputCount = 0;
            rc = kIOReturnSuccess;
            break;
        case kSelSeSupportInRmIsSet:
            if (!keybagModeEnabled()) break;
            if (!args->scalarOutput || args->scalarOutputCount < 1) { rc = kIOReturnBadArgument; break; }
            args->scalarOutput[0] = 0;
            args->scalarOutputCount = 1;
            rc = kIOReturnSuccess;
            break;
        case kSelMementoGetState:
        case kSelGetInternalState: {
            if (!keybagModeEnabled()) break;
            if (args->scalarInputCount > 1 || args->scalarOutputCount != 0 ||
                (args->scalarInputCount == 1 && !args->scalarInput)) {
                rc = kIOReturnBadArgument;
                break;
            }
            if (args->scalarInputCount == 1 && isPerUserBag(args->scalarInput[0]) && perUserNotFoundEnabled()) {
                rc = kAksNotFound;
                break;
            }
            uint8_t key[32], uuuid[32];
            const uint8_t *up = nullptr;
            if (deviceKey(key)) {
                const uint8_t ul = 'U';
                Sha256 hu;
                hu.update(key, 32);
                hu.update(&ul, 1);
                hu.final(uuuid);
                up = uuuid;
                unixnu::aks_crypto::wipeMemory(key, sizeof key);
            }
            uint8_t der[384];
            size_t n = native_aks_encode_internal_state(der, sizeof der, native_aks_lock_state(), up);
            if (!n) { rc = kIOReturnNoSpace; break; }
            rc = writeOutput(args, der, n);
            break;
        }
        default: break;
        }
        uint32_t reportedInCount = (args && args->scalarInput) ? args->scalarInputCount : 0;
        uint64_t reportedIn0 = reportedInCount ? args->scalarInput[0] : 0;
        native_aks_call(selector, (int32_t)rc);
        if (&native_aks_call_detail) native_aks_call_detail(selector, reportedInCount, reportedIn0, (int32_t)rc);
        return rc;
    }
};
OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient)

class AppleKeyStore final : public IOService {
    OSDeclareDefaultStructors(AppleKeyStore)
    IOReturn open(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out) {
        if (out) *out = nullptr;
        if (!native_aks_state_enabled() || !out) { native_keyevents_open_refused(); return kIOReturnNotReady; }
        AppleKeyStoreUserClient *client = new AppleKeyStoreUserClient;
        if (!client) return kIOReturnNoMemory;
        if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
            client->release();
            return kIOReturnError;
        }
        if (!client->start(this)) {
            client->detach(this);
            client->release();
            return kIOReturnError;
        }
        native_aks_opened();
        *out = client;
        return kIOReturnSuccess;
    }
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        setName("Native keystore state service");
        if (!setProperty("NativeKeyStoreEvents", true) ||
            !setProperty("KeyOperationsAvailable", true)) {
            IOService::stop(provider);
            return false;
        }
        publishResource("AKSFileVaultServices", this);
        registerService();
        return true;
    }
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                  void *param1, void *param2, void *param3, void *param4) override {
        if (functionName && functionName->isEqualTo("AKSFileVaultServices")) {
            if (!param1) return kIOReturnBadArgument;
            *static_cast<const void **>(param1) = &gQcomMacosFVServices;
            return kIOReturnSuccess;
        }
        return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
    }
    IOReturn callPlatformFunction(const char *functionName, bool waitForFunction,
                                  void *param1, void *param2, void *param3, void *param4) override {
        if (functionName && strcmp(functionName, "AKSFileVaultServices") == 0) {
            if (!param1) return kIOReturnBadArgument;
            *static_cast<const void **>(param1) = &gQcomMacosFVServices;
            return kIOReturnSuccess;
        }
        return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
    }
    IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override {
        return open(t, s, type, p, out);
    }
    IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override {
        return open(t, s, type, nullptr, out);
    }
};
OSDefineMetaClassAndStructors(AppleKeyStore, IOService)
extern "C" IOService *native_keyevents_allocate(void) { return new AppleKeyStore; }
