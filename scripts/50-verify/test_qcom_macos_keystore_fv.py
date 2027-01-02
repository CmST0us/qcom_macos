"""Host C++17 and board-config verification for Q8B FileVault / SecureToken & AKSFileVaultServices."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import tomllib
import unittest

ROOT = Path(__file__).resolve().parents[2]
AKS_DIR = ROOT / "third_party/UniXNU/drivers/AppleKeyStoreState"
PKG_DIR = ROOT / "board/package"


IOKIT_STUB = r'''
#pragma once
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>

using UInt32 = uint32_t;
using task_t = void *;
using IOReturn = int;
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnNotReady = -7;
constexpr IOReturn kIOReturnBadArgument = -8;
constexpr IOReturn kIOReturnNoSpace = -9;
constexpr IOReturn kIOReturnNoMemory = -10;
constexpr IOReturn kIOReturnError = -11;
constexpr IOReturn kIOReturnVMError = -12;
constexpr IOReturn kIOReturnUnsupported = (IOReturn)0xe00002c7;

class OSDictionary {};
class OSObject {
public:
    virtual ~OSObject() = default;
    void release() { delete this; }
};

class OSSymbol : public OSObject {
    const char *s_;
public:
    explicit OSSymbol(const char *s) : s_(s) {}
    bool isEqualTo(const char *other) const {
        return s_ && other && strcmp(s_, other) == 0;
    }
};

class IOMemoryDescriptor {
public:
    uint8_t bytes[4096] = {};
    size_t length = 4096;
    int wireCount = 0;
    size_t getLength() const { return length; }
    IOReturn prepare() { ++wireCount; return kIOReturnSuccess; }
    IOReturn complete() { assert(wireCount > 0); --wireCount; return kIOReturnSuccess; }
    size_t writeBytes(size_t offset, const void *p, size_t n) {
        assert(wireCount > 0);
        if (offset + n > length) return 0;
        memcpy(bytes + offset, p, n);
        return n;
    }
};

struct IOExternalMethodArguments {
    const uint64_t *scalarInput = nullptr;
    uint32_t scalarInputCount = 0;
    uint64_t *scalarOutput = nullptr;
    uint32_t scalarOutputCount = 0;
    void *structureOutput = nullptr;
    uint32_t structureOutputSize = 0;
    IOMemoryDescriptor *structureOutputDescriptor = nullptr;
    uint32_t structureOutputDescriptorSize = 0;
    const void *structureInput = nullptr;
    uint32_t structureInputSize = 0;
};

struct IOExternalMethodDispatch {};
class IOService;

class IOUserClient : public OSObject {
public:
    virtual bool initWithTask(task_t, void *, UInt32, OSDictionary *) { return true; }
    bool attach(IOService *) { return true; }
    void detach(IOService *) {}
    virtual bool start(IOService *) { return true; }
    void terminate() {}
    virtual IOReturn clientClose() { return kIOReturnSuccess; }
    virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *,
                                    IOExternalMethodDispatch * = nullptr,
                                    OSObject * = nullptr, void * = nullptr) = 0;
};

#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, base)

class IOService : public OSObject {
public:
    const char *lastResource = nullptr;
    OSObject *lastResourceValue = nullptr;
    unsigned registered = 0;
    virtual bool start(IOService *) { return true; }
    virtual void stop(IOService *) {}
    void setName(const char *) {}
    bool setProperty(const char *, bool) { return true; }
    void publishResource(const char *key, OSObject *value = nullptr) {
        lastResource = key;
        lastResourceValue = value;
    }
    void registerService() { ++registered; }
    virtual IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) {
        return kIOReturnUnsupported;
    }
    virtual IOReturn callPlatformFunction(const char *, bool, void *, void *, void *, void *) {
        return kIOReturnUnsupported;
    }
    virtual IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) {
        return kIOReturnUnsupported;
    }
    virtual IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) {
        return kIOReturnUnsupported;
    }
};
'''


CPP_HARNESS = r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <IOKit/IOService.h>
#include <libkern/c++/OSSymbol.h>
#include "QcomMacosFileVaultServices.h"

extern "C" IOService *native_keyevents_allocate(void);
extern "C" const qcom_macos_fv::QcomMacosFVServicesTable gQcomMacosFVServices;
extern "C" int32_t native_aks_keybag_load_slots(const uint8_t *slot0, const uint8_t *slot1);
extern "C" int32_t native_aks_set_passcode_kernel(const uint8_t *, size_t, const uint8_t *, size_t, uint32_t);
extern "C" void native_aks_query_keybag_state(bool *, bool *, uint32_t *, uint32_t *);

static uint64_t g_now_sec = 1000;
static uint8_t g_slots[2][4096] = {};
static bool g_trace = true;
static uint32_t g_caller = 0;
static unsigned g_copies = 0;
extern "C" int proc_selfpid(void) { return 82; }
extern "C" void proc_selfname(char *name, int size) {
    assert(size >= 12);
    strcpy(name, "loginwindow");
}
extern "C" uint32_t kauth_getuid(void) { return g_caller; }
extern "C" int qcom_macos_console_login_enabled(void) { return g_trace; }
extern "C" unsigned qcom_macos_aks_event_after(unsigned, char *, unsigned);

extern "C" bool native_aks_state_enabled(void) { return true; }
extern "C" uint32_t native_aks_lock_state(void) { return 3; }
extern "C" void native_keyevents_open_refused(void) {}
extern "C" void native_aks_opened(void) {}
extern "C" void native_aks_call(uint32_t, int32_t) {}
extern "C" void native_aks_call_detail(uint32_t, uint32_t, uint64_t, int32_t) {}
extern "C" int native_aks_per_user_not_found(void) { return 1; }
extern "C" int native_aks_soft_screen_lock(void) { return 1; }
extern "C" int native_aks_keybag_enabled(void) { return 1; }
extern "C" uint64_t native_aks_keybag_now_seconds(void) { return g_now_sec; }
extern "C" bool native_aks_keybag_write_slot(uint32_t idx, const uint8_t data[4096]) {
    if (idx > 1u) return false;
    memcpy(g_slots[idx], data, 4096);
    return true;
}
extern "C" void *native_aks_keybag_alloc_scratch(size_t bytes) { return calloc(1, bytes); }
extern "C" void native_aks_keybag_free_scratch(void *p, size_t bytes) {
    if (p) { memset(p, 0, bytes); free(p); }
}
extern "C" int native_aks_keybag_copyin(uint64_t uaddr, void *dst, size_t len) {
    ++g_copies;
    if (!uaddr || !dst) return 14;
    memcpy(dst, reinterpret_cast<const void *>(static_cast<uintptr_t>(uaddr)), len);
    return 0;
}
extern "C" size_t native_aks_device_id(uint8_t *out, size_t cap) {
    assert(cap >= 32);
    for (size_t i = 0; i < 32; ++i) out[i] = static_cast<uint8_t>(0xA0u + i);
    return 32;
}

static size_t buildSeq(const aks_fv_data_s *items, size_t count, uint8_t *out, size_t cap) {
    size_t inner = 0;
    for (size_t i = 0; i < count; ++i) inner += qcom_macos_fv::derTlvBytes(items[i].len);
    qcom_macos_fv::DerOut w{out, cap};
    w.put(0x30u);
    w.putLen(inner);
    for (size_t i = 0; i < count; ++i) {
        w.putTlv(0x04u, static_cast<const uint8_t *>(items[i].data), items[i].len);
    }
    assert(w.ok);
    return w.n;
}

static void decodeSingleBlobDer(const uint8_t *der, size_t derLen, uint8_t *out, size_t &outLen) {
    const uint8_t *seq = nullptr, *val = nullptr;
    size_t seqLen = 0, cur = 0, vlen = 0;
    assert(qcom_macos_fv::derEnterSequence(der, derLen, seq, seqLen));
    assert(qcom_macos_fv::derReadOctet(seq, seqLen, cur, val, vlen));
    memcpy(out, val, vlen);
    outLen = vlen;
}

static void decodeBlobStateSet(const uint8_t *der, size_t derLen,
                               uint64_t &ktOut, uint64_t &flagsOut, uint64_t &muaOut,
                               bool &srIsOctet8, uint8_t kidOut[16]) {
    size_t cur = 0;
    uint8_t tag = 0;
    const uint8_t *setBody = nullptr;
    size_t setLen = 0;
    assert(qcom_macos_fv::derReadTlv(der, derLen, cur, tag, setBody, setLen) && tag == 0x31u);
    size_t sc = 0;
    srIsOctet8 = false;
    while (sc < setLen) {
        uint8_t etag = 0, ktag = 0, vtag = 0;
        const uint8_t *ebody = nullptr, *kval = nullptr, *vval = nullptr;
        size_t elen = 0, ec = 0, klen = 0, vlen = 0;
        assert(qcom_macos_fv::derReadTlv(setBody, setLen, sc, etag, ebody, elen) && etag == 0x30u);
        assert(qcom_macos_fv::derReadTlv(ebody, elen, ec, ktag, kval, klen) && ktag == 0x0cu);
        assert(qcom_macos_fv::derReadTlv(ebody, elen, ec, vtag, vval, vlen));
        auto keyIs = [&](const char *name) {
            return strlen(name) == klen && memcmp(kval, name, klen) == 0;
        };
        auto readInt = [&]() {
            assert(vtag == 0x02u && vlen >= 1u && vlen <= 9u);
            uint64_t v = 0;
            for (size_t i = 0; i < vlen; ++i) v = (v << 8) | vval[i];
            return v;
        };
        if (keyIs("kt")) ktOut = readInt();
        else if (keyIs("f")) flagsOut = readInt();
        else if (keyIs("mua")) muaOut = readInt();
        else if (keyIs("sr")) srIsOctet8 = (vtag == 0x04u && vlen == 8u);
        else if (keyIs("kid")) { assert(vtag == 0x04u && vlen == 16u); memcpy(kidOut, vval, 16u); }
    }
}

int main() {
    assert(native_aks_keybag_load_slots(nullptr, nullptr) == 0);
    char row[200] = {};
    assert(qcom_macos_aks_event_after(0, row, 8) == 0);
    assert(qcom_macos_aks_event_after(0, row, sizeof row) == 1);
    assert(strcmp(row, "[q8b-aks] seq=1 up=1000 pid=82 op=1 scope=0 result=0 before=0 after=0 delay=0 "
                       "caller=0 role=2") == 0);
    assert(qcom_macos_aks_event_after(1, row, sizeof row) == 0);

    // 1. Service publication & callPlatformFunction (both OSSymbol* and const char*)
    IOService provider;
    IOService *svc = native_keyevents_allocate();
    assert(svc && svc->start(&provider));
    assert(svc->lastResource && strcmp(svc->lastResource, "AKSFileVaultServices") == 0);
    assert(svc->lastResourceValue == svc && svc->registered == 1);

    const qcom_macos_fv::QcomMacosFVServicesTable *tbl1 = nullptr, *tbl2 = nullptr;
    OSSymbol sym("AKSFileVaultServices");
    assert(svc->callPlatformFunction(&sym, true, &tbl1, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    assert(svc->callPlatformFunction("AKSFileVaultServices", true, &tbl2, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    assert(tbl1 == &gQcomMacosFVServices && tbl2 == &gQcomMacosFVServices);

    // 2. All 13 AKSFileVaultServices slots (kernel APFS path)
    size_t vekSz = 0, kekSz = 0;
    assert(tbl1->fv_get_size(nullptr, 1u, &vekSz) == 0 && vekSz == 256u);
    assert(tbl1->fv_get_size(nullptr, 2u, &kekSz) == 0 && kekSz == 128u);

    const char *p1Str = "SetupPass-Alpha-1!";
    const char *p2Str = "ChangedPass-Beta-2!";
    const char *badStr = "WrongPass-Gamma-9!";
    uint8_t uuid[16];
    for (int i = 0; i < 16; ++i) uuid[i] = static_cast<uint8_t>(0x10 + i);

    aks_fv_data_s dP1{const_cast<char *>(p1Str), strlen(p1Str)};
    aks_fv_data_s dP2{const_cast<char *>(p2Str), strlen(p2Str)};
    aks_fv_data_s dBad{const_cast<char *>(badStr), strlen(badStr)};

    uint8_t wkekBuf[128] = {}, wvekBuf[256] = {}, rawVek1[64] = {}, rawVek2[64] = {};
    aks_fv_data_s dWkek{wkekBuf, sizeof wkekBuf};
    aks_fv_data_s dWvek{wvekBuf, sizeof wvekBuf};
    aks_fv_key_s kVek1{rawVek1, sizeof rawVek1, 0, 0};
    aks_fv_key_s kVek2{rawVek2, sizeof rawVek2, 0, 0};

    assert(tbl1->fv_new_kek(nullptr, 1u, &dP1, uuid, &dWkek) == 0 && dWkek.len == 128u);
    assert(tbl1->fv_new_vek(nullptr, &dP1, &dWkek, uuid, &dWvek, &kVek1) == 0);
    assert(dWvek.len == 256u && kVek1.key_len == 32u);

    // Wrong password rejected with 0xe00002ce; right password unwraps exact 32B VEK.
    assert(tbl1->fv_unwrap_vek(nullptr, &dBad, &dWkek, &dWvek, &kVek2) == (int)0xe00002ce);
    kVek2.key_len = sizeof rawVek2;
    assert(tbl1->fv_unwrap_vek(nullptr, &dP1, &dWkek, &dWvek, &kVek2) == 0);
    assert(kVek2.key_len == 32u && memcmp(rawVek1, rawVek2, 32u) == 0);

    // Rewrap KEK P1 -> P2 preserves KEK/kekId so existing WVEK unlocks with P2 and rejects P1.
    uint8_t wkek2Buf[128] = {};
    aks_fv_data_s dWkek2{wkek2Buf, sizeof wkek2Buf};
    assert(tbl1->fv_rewrap_kek(nullptr, &dBad, &dWkek, uuid, &dP2, &dWkek2) == (int)0xe00002ce);
    dWkek2.len = sizeof wkek2Buf;
    assert(tbl1->fv_rewrap_kek(nullptr, &dP1, &dWkek, uuid, &dP2, &dWkek2) == 0);
    memset(rawVek2, 0, sizeof rawVek2);
    kVek2.key_len = sizeof rawVek2;
    assert(tbl1->fv_unwrap_vek_opts(nullptr, 0u, &dP1, &dWkek2, &dWvek, &kVek2) == (int)0xe00002ce);
    kVek2.key_len = sizeof rawVek2;
    assert(tbl1->fv_unwrap_vek_opts(nullptr, 0u, &dP2, &dWkek2, &dWvek, &kVek2) == 0);
    assert(memcmp(rawVek1, rawVek2, 32u) == 0);

    // Media key, sibling VEK, derive VEK key, migrate VEK, blob state.
    uint8_t mediaBlob[256] = {}, mediaKey1[64] = {}, mediaKey2[64] = {};
    aks_fv_data_s dMedia{mediaBlob, sizeof mediaBlob};
    aks_fv_key_s kMedia1{mediaKey1, sizeof mediaKey1, 0, 0}, kMedia2{mediaKey2, sizeof mediaKey2, 0, 0};
    assert(tbl1->fv_new_media_key(nullptr, &kMedia1, &dMedia) == 0);
    assert(tbl1->fv_unwrap_media_key(nullptr, &dMedia, &kMedia2) == 0);
    assert(memcmp(mediaKey1, mediaKey2, 32u) == 0);

    uint8_t sibBlob[256] = {}, sibKey[64] = {}, derivedKey[64] = {}, migBlob[256] = {};
    aks_fv_data_s dSib{sibBlob, sizeof sibBlob}, dMig{migBlob, sizeof migBlob};
    aks_fv_key_s kSib{sibKey, sizeof sibKey, 0, 0}, kDer{derivedKey, sizeof derivedKey, 0, 0};
    assert(tbl1->fv_new_sibling_vek(nullptr, &dWvek, uuid, &dSib, &kSib) == 0);
    assert(tbl1->fv_derive_vek_key(nullptr, 7, &dWvek, &kDer) == 0 && kDer.key_len == 32u);
    kVek2.key_len = sizeof rawVek2;
    assert(tbl1->fv_unwrap_and_migrate_vek(nullptr, 0u, &dP2, &dWkek2, &dSib, &kVek2, &dMig) == 0);
    assert(memcmp(sibKey, rawVek2, 32u) == 0 && dMig.len == 0u);

    aks_fv_blob_state_s bst = {};
    assert(tbl1->fv_get_blob_state(nullptr, &dWvek, &bst) == 0 && bst.key_type == 1u && bst.mua == 10u);
    assert(tbl1->fv_get_blob_state(nullptr, &dWkek2, &bst) == 0 && bst.key_type == 2u && bst.mua == 10u);

    // 3. Full Userland AppleKeyStoreUserClient Setup Assistant & Password Change Lifecycle
    IOUserClient *uc = nullptr;
    assert(svc->newUserClient(nullptr, nullptr, 0, &uc) == kIOReturnSuccess && uc);

    // 3a. sel=78 (_aks_fv_get_size)
    {
        uint64_t sIn[1] = {2}, sOut[1] = {0};
        IOExternalMethodArguments a{};
        a.scalarInput = sIn; a.scalarInputCount = 1; a.scalarOutput = sOut; a.scalarOutputCount = 1;
        assert(uc->externalMethod(78, &a) == 0 && sOut[0] == 128u);
        sIn[0] = 1; a.scalarOutputCount = 1;
        assert(uc->externalMethod(78, &a) == 0 && sOut[0] == 256u);
    }

    // 3b. sel=76 (_aks_fv_new_verifier) via scalarInput pointer + OCTET_STRING aks_fv_param_s
    aks_fv_param_s fvParams = {0, 2, 0};
    uint8_t derReq[1024] = {}, derResp[1024] = {};
    uint8_t ucVerifier[128] = {};
    {
        aks_fv_data_s items[3] = {
            {&fvParams, sizeof fvParams},
            {const_cast<char *>(p1Str), strlen(p1Str)},
            {uuid, 16},
        };
        size_t reqLen = buildSeq(items, 3, derReq, sizeof derReq);
        uint64_t sIn[3] = {0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(derReq)), reqLen};
        IOExternalMethodArguments a{};
        a.scalarInput = sIn; a.scalarInputCount = 3;
        a.structureOutput = derResp; a.structureOutputSize = sizeof derResp;
        assert(uc->externalMethod(76, &a) == 0);
        size_t vlen = 0;
        decodeSingleBlobDer(derResp, a.structureOutputSize, ucVerifier, vlen);
        assert(vlen == 128u);
    }

    // 3c. sel=74 (_aks_fv_new_unbound_access_token: pass=empty, ver=empty, params.options=2)
    uint8_t ucToken[256] = {}, ucTokenVek[32] = {};
    {
        aks_fv_data_s items[4] = {
            {&fvParams, sizeof fvParams},
            {nullptr, 0},
            {nullptr, 0},
            {uuid, 16},
        };
        size_t reqLen = buildSeq(items, 4, derReq, sizeof derReq);
        uint64_t sIn[2] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(derReq)), reqLen};
        IOExternalMethodArguments a{};
        a.scalarInput = sIn; a.scalarInputCount = 2;
        a.structureOutput = derResp; a.structureOutputSize = sizeof derResp;
        assert(uc->externalMethod(74, &a) == 0);
        const uint8_t *seq = nullptr, *b0 = nullptr, *b1 = nullptr, *b2 = nullptr;
        size_t seqLen = 0, cur = 0, l0 = 0, l1 = 0, l2 = 0;
        assert(qcom_macos_fv::derEnterSequence(derResp, a.structureOutputSize, seq, seqLen));
        assert(qcom_macos_fv::derReadOctet(seq, seqLen, cur, b0, l0) && l0 == 256u);
        assert(qcom_macos_fv::derReadOctet(seq, seqLen, cur, b1, l1) && l1 == 32u);
        assert(qcom_macos_fv::derReadOctet(seq, seqLen, cur, b2, l2) && l2 == 4u);
        memcpy(ucToken, b0, 256u);
        memcpy(ucTokenVek, b1, 32u);
    }

    // 3d. sel=85 (_aks_fv_get_blob_state -> _aks_fv_is_access_token_unbound: kt==1, bit27==1, sr=OCTET8)
    {
        aks_fv_data_s items[2] = {{nullptr, 0}, {ucToken, sizeof ucToken}};
        size_t reqLen = buildSeq(items, 2, derReq, sizeof derReq);
        IOExternalMethodArguments a{};
        a.structureInput = derReq; a.structureInputSize = static_cast<uint32_t>(reqLen);
        a.structureOutput = derResp; a.structureOutputSize = sizeof derResp;
        assert(uc->externalMethod(85, &a) == 0);
        uint64_t kt = 0, fl = 0, mua = 0;
        bool srOk = false;
        uint8_t kid[16] = {};
        decodeBlobStateSet(derResp, a.structureOutputSize, kt, fl, mua, srOk, kid);
        assert(kt == 1u && ((fl >> 27) & 1u) == 1u && mua == 10u && srOk);
        assert(memcmp(kid, uuid, 16u) == 0);
    }

    // 3e. sel=84 op=3 (_aks_fv_bind_access_token) clears bit 27 and authorizes verifier
    uint8_t ucBoundToken[256] = {};
    {
        aks_fv_data_s items[4] = {
            {nullptr, 0},
            {const_cast<char *>(p1Str), strlen(p1Str)},
            {ucVerifier, sizeof ucVerifier},
            {ucToken, sizeof ucToken},
        };
        size_t reqLen = buildSeq(items, 4, derReq, sizeof derReq);
        uint64_t sIn[4] = {3, 0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(derReq)), reqLen};
        IOExternalMethodArguments a{};
        a.scalarInput = sIn; a.scalarInputCount = 4;
        a.structureOutput = derResp; a.structureOutputSize = sizeof derResp;
        assert(uc->externalMethod(84, &a) == 0);
        size_t blen = 0;
        decodeSingleBlobDer(derResp, a.structureOutputSize, ucBoundToken, blen);
        assert(blen == 256u);

        // Re-check sel=85: kt==1 and bit 27 is now 0 (bound!).
        aks_fv_data_s stItems[2] = {{nullptr, 0}, {ucBoundToken, sizeof ucBoundToken}};
        size_t stReqLen = buildSeq(stItems, 2, derReq, sizeof derReq);
        IOExternalMethodArguments sa{};
        sa.structureInput = derReq; sa.structureInputSize = static_cast<uint32_t>(stReqLen);
        sa.structureOutput = derResp; sa.structureOutputSize = sizeof derResp;
        assert(uc->externalMethod(85, &sa) == 0);
        uint64_t kt = 0, fl = 0, mua = 0;
        bool srOk = false;
        uint8_t kid[16] = {};
        decodeBlobStateSet(derResp, sa.structureOutputSize, kt, fl, mua, srOk, kid);
        assert(kt == 1u && ((fl >> 27) & 1u) == 0u && (fl & 4u) != 0u && srOk);
    }

    // 3f. sel=75 (_aks_fv_verify_user_opts): P1 passes, wrong pass -> 0xe00002ce
    auto callVerify75 = [&](const char *pw, const uint8_t ver[128], uint8_t vekOut[32]) -> IOReturn {
        aks_fv_data_s items[5] = {
            {nullptr, 0},
            {const_cast<char *>(pw), strlen(pw)},
            {const_cast<uint8_t *>(ver), 128},
            {ucBoundToken, sizeof ucBoundToken},
            {nullptr, 0},
        };
        size_t reqLen = buildSeq(items, 5, derReq, sizeof derReq);
        uint64_t sIn[3] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(derReq)), reqLen, 0};
        IOExternalMethodArguments a{};
        a.scalarInput = sIn; a.scalarInputCount = 3;
        a.structureOutput = derResp; a.structureOutputSize = sizeof derResp;
        IOReturn rc = uc->externalMethod(75, &a);
        if (rc == 0 && vekOut) {
            const uint8_t *seq = nullptr, *k = nullptr, *f = nullptr;
            size_t seqLen = 0, cur = 0, kl = 0, fl = 0;
            assert(qcom_macos_fv::derEnterSequence(derResp, a.structureOutputSize, seq, seqLen));
            assert(qcom_macos_fv::derReadOctet(seq, seqLen, cur, k, kl) && kl == 32u);
            assert(qcom_macos_fv::derReadOctet(seq, seqLen, cur, f, fl) && fl == 4u);
            memcpy(vekOut, k, 32u);
        }
        return rc;
    };
    uint8_t verifiedVek[32] = {};
    assert(callVerify75(badStr, ucVerifier, nullptr) == (IOReturn)0xe00002ce);
    assert(callVerify75(p1Str, ucVerifier, verifiedVek) == 0);
    assert(memcmp(verifiedVek, ucTokenVek, 32u) == 0);

    // 3g. sel=77 (_aks_fv_rewrap_verifier): P1 -> P2, then P2 passes sel=75 & P1 fails with 0xe00002ce
    uint8_t ucVerifier2[128] = {};
    {
        aks_fv_data_s badItems[5] = {
            {nullptr, 0},
            {const_cast<char *>(badStr), strlen(badStr)},
            {ucVerifier, sizeof ucVerifier},
            {uuid, 16},
            {const_cast<char *>(p2Str), strlen(p2Str)},
        };
        size_t badLen = buildSeq(badItems, 5, derReq, sizeof derReq);
        uint64_t badIn[2] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(derReq)), badLen};
        IOExternalMethodArguments ba{};
        ba.scalarInput = badIn; ba.scalarInputCount = 2;
        ba.structureOutput = derResp; ba.structureOutputSize = sizeof derResp;
        assert(uc->externalMethod(77, &ba) == (IOReturn)0xe00002ce);

        aks_fv_data_s okItems[5] = {
            {nullptr, 0},
            {const_cast<char *>(p1Str), strlen(p1Str)},
            {ucVerifier, sizeof ucVerifier},
            {uuid, 16},
            {const_cast<char *>(p2Str), strlen(p2Str)},
        };
        size_t okLen = buildSeq(okItems, 5, derReq, sizeof derReq);
        uint64_t okIn[2] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(derReq)), okLen};
        IOExternalMethodArguments oa{};
        oa.scalarInput = okIn; oa.scalarInputCount = 2;
        oa.structureOutput = derResp; oa.structureOutputSize = sizeof derResp;
        assert(uc->externalMethod(77, &oa) == 0);
        size_t v2Len = 0;
        decodeSingleBlobDer(derResp, oa.structureOutputSize, ucVerifier2, v2Len);
        assert(v2Len == 128u);
    }
    assert(callVerify75(p1Str, ucVerifier2, nullptr) == (IOReturn)0xe00002ce);
    memset(verifiedVek, 0, sizeof verifiedVek);
    assert(callVerify75(p2Str, ucVerifier2, verifiedVek) == 0);
    assert(memcmp(verifiedVek, ucTokenVek, 32u) == 0);

    // 3h. Ownership (op=17 -> 0xe00002f0 before op=16, 0 after) & SiDP status (op=26 -> nested DER 30 03 04 01 00)
    {
        uint64_t sIn[4] = {17, 0, 0, 0};
        IOExternalMethodArguments a{};
        a.scalarInput = sIn; a.scalarInputCount = 4;
        a.structureOutput = derResp; a.structureOutputSize = sizeof derResp;
        assert(uc->externalMethod(84, &a) == (IOReturn)0xe00002f0);

        sIn[0] = 16;
        a.structureOutputSize = sizeof derResp;
        assert(uc->externalMethod(84, &a) == 0);

        sIn[0] = 17;
        a.structureOutputSize = sizeof derResp;
        assert(uc->externalMethod(84, &a) == 0);

        sIn[0] = 26;
        a.structureOutputSize = sizeof derResp;
        assert(uc->externalMethod(84, &a) == 0);
        static constexpr uint8_t kExpectedSidpDer[9] = {
            0x30, 0x07, 0x04, 0x05, 0x30, 0x03, 0x04, 0x01, 0x00,
        };
        assert(a.structureOutputSize == sizeof kExpectedSidpDer);
        assert(memcmp(derResp, kExpectedSidpDer, sizeof kExpectedSidpDer) == 0);
        uint8_t sidp[32] = {1};
        size_t sidpLen = 0;
        decodeSingleBlobDer(derResp, a.structureOutputSize, sidp, sidpLen);
        assert(sidpLen == 5u && memcmp(sidp, kExpectedSidpDer + 4, 5u) == 0);

        uint8_t pfSidp[16] = {};
        aks_fv_data_s dPfSidp{pfSidp, sizeof pfSidp};
        assert(tbl1->fv_set_protection(nullptr, 26u, 0ULL, nullptr, nullptr, nullptr, &dPfSidp) == 0);
        assert(dPfSidp.len == 5u && memcmp(pfSidp, kExpectedSidpDer + 4, 5u) == 0);
    }

    // 4. Keybag passcode + sel=42 (_aks_pack_data), sel=9 (scalar pointer unlock), classes 10/11,
    //    and non-persistence of blockedUntilSec across reboot loadFromSlots.
    assert(native_aks_set_passcode_kernel(nullptr, 0,
                                          reinterpret_cast<const uint8_t *>(p2Str), strlen(p2Str),
                                          unixnu::aks_keybag::kKdfPbkdf2Sha256) == 0);
    unsigned cursor = qcom_macos_aks_event_after(1, row, sizeof row);
    assert(cursor == 2 && strstr(row, " op=8 scope=0 result=0 before=0 after=0 delay=0"));

    // An opaque system context is not a password. It must neither open the
    // keybag nor consume a retry, even when it resembles valid input.
    uint64_t context[4] = {0, reinterpret_cast<uintptr_t>(badStr), strlen(badStr), 1};
    IOExternalMethodArguments ctx{};
    ctx.scalarInput = context;
    ctx.scalarInputCount = 4;
    const auto contextResult = uc->externalMethod(9, &ctx);
    cursor = qcom_macos_aks_event_after(cursor, row, sizeof row);
    assert(cursor == 3 && strstr(row, " op=3 scope=0 result=4 before=0 after=0 delay=0"));
    assert(contextResult == kIOReturnUnsupported);

    // Replay the first sign-in sequence on the V1 device-only store.
    // User/session requests have no target here, even with a device credential.
    constexpr IOReturn missing = static_cast<IOReturn>(0xe00002f0);
    const unsigned copied = g_copies;
    uint8_t beforeSlots[sizeof g_slots];
    memcpy(beforeSlots, g_slots, sizeof g_slots);
    uint64_t user[4] = {0, reinterpret_cast<uintptr_t>(badStr), strlen(badStr), 0};
    IOExternalMethodArguments scoped{};
    scoped.scalarInput = user;
    scoped.scalarInputCount = 4;
    const uint64_t handles[] = {uint64_t(-501), uint32_t(-501), uint64_t(-502), uint32_t(-3)};
    for (uint64_t handle : handles) {
        user[0] = handle;
        g_caller = handle == uint32_t(-3) ? 501 : 0;
        assert(uc->externalMethod(9, &scoped) == missing);
        cursor = qcom_macos_aks_event_after(cursor, row, sizeof row);
        assert(cursor && strstr(row, " result=7 before=0 after=0 delay=0"));
        assert(strstr(row, g_caller ? " op=2 scope=3 " : " op=2 scope=2 "));
    }
    scoped.structureInput = p2Str;
    scoped.structureInputSize = strlen(p2Str);
    assert(uc->externalMethod(9, &scoped) == missing);
    cursor = qcom_macos_aks_event_after(cursor, row, sizeof row);
    assert(cursor && strstr(row, " op=4 scope=3 result=7 before=0 after=0 delay=0 caller=2 role=2"));
    uint64_t vOther[5] = {user[0], 0, 0, 0, 0};
    IOExternalMethodArguments other{};
    other.scalarInput = vOther;
    other.scalarInputCount = 5;
    assert(uc->externalMethod(42, &other) == missing);
    cursor = qcom_macos_aks_event_after(cursor, row, sizeof row);
    assert(cursor && strstr(row, " op=5 scope=3 result=7 before=0 after=0"));
    g_caller = 0;
    assert(g_copies == copied && !memcmp(beforeSlots, g_slots, sizeof g_slots));

    // Wrap & unwrap protection classes 10 (cku) and 11 (dku)
    const uint64_t kTestClasses[2] = {10ULL, 11ULL};
    for (uint64_t cls : kTestClasses) {
        uint8_t itemKey[32];
        for (int i = 0; i < 32; ++i) itemKey[i] = static_cast<uint8_t>(cls + i);
        uint64_t wIn[2] = {0, cls}, wOut[1] = {0};
        uint8_t wrapped[512] = {}, unwrapped[64] = {};
        IOExternalMethodArguments wa{};
        wa.scalarInput = wIn; wa.scalarInputCount = 2;
        wa.scalarOutput = wOut; wa.scalarOutputCount = 1;
        wa.structureInput = itemKey; wa.structureInputSize = sizeof itemKey;
        wa.structureOutput = wrapped; wa.structureOutputSize = sizeof wrapped;
        assert(uc->externalMethod(10, &wa) == 0 && wOut[0] == cls);

        IOExternalMethodArguments ua{};
        ua.scalarInput = wIn; ua.scalarInputCount = 2;
        ua.structureInput = wrapped; ua.structureInputSize = wa.structureOutputSize;
        ua.structureOutput = unwrapped; ua.structureOutputSize = sizeof unwrapped;
        assert(uc->externalMethod(11, &ua) == 0 && ua.structureOutputSize == 32u);
        assert(memcmp(itemKey, unwrapped, 32u) == 0);
    }

    // sel=42 with standard _aks_pack_data [itemCount=1, len, bytes[align4]]
    {
        namespace kb = unixnu::aks_keybag;
        constexpr uint64_t session = uint64_t(-3);
        constexpr uint64_t systemKeychain = uint64_t(-6);
        auto lockRequest = [uc](uint32_t selector, uint64_t handle, const char *pass = nullptr) {
            uint64_t input[] = {handle, reinterpret_cast<uintptr_t>(pass), pass ? strlen(pass) : 0};
            IOExternalMethodArguments args{};
            args.scalarInput = input;
            args.scalarInputCount = selector == 9 ? 3 : 1;
            return uc->externalMethod(selector, &args);
        };
        auto expectDevice = [uc](bool expectedLocked, uint32_t attempts, uint32_t delay = 0) {
            bool hasPasscode = false, locked = false;
            uint32_t failed = 0, blocked = 0;
            native_aks_query_keybag_state(&hasPasscode, &locked, &failed, &blocked);
            assert(hasPasscode && locked == expectedLocked && failed == attempts && blocked == delay);
            uint64_t device = 0, flags = 0;
            IOExternalMethodArguments state{};
            state.scalarInput = &device;
            state.scalarInputCount = 1;
            state.scalarOutput = &flags;
            state.scalarOutputCount = 1;
            assert(uc->externalMethod(7, &state) == 0);
            assert(bool(flags & kb::kStateLocked) == expectedLocked);
        };

        // A missing user's lock cannot latch the screen. A session lock can.
        assert(lockRequest(8, uint64_t(-501)) == missing);
        expectDevice(false, 0);
        assert(lockRequest(32, uint32_t(-502)) == missing);
        expectDevice(false, 0);
        g_caller = 501;
        assert(lockRequest(8, session) == 0);
        expectDevice(true, 0);
        g_caller = 0;

        uint32_t plen = static_cast<uint32_t>(strlen(p2Str));
        uint8_t packed[64] = {};
        unixnu::aks_crypto::storeLe32(packed + 0, 1u);
        unixnu::aks_crypto::storeLe32(packed + 4, plen);
        memcpy(packed + 8, p2Str, plen);
        uint64_t totalLen = 8u + ((plen + 3u) & ~3u);
        uint64_t vIn[5] = {0, 0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(packed)), totalLen, 0};
        IOExternalMethodArguments va{};
        va.scalarInput = vIn; va.scalarInputCount = 5;
        vIn[0] = systemKeychain;
        assert(uc->externalMethod(42, &va) == 0);
        expectDevice(true, 0);
        cursor = qcom_macos_aks_event_after(cursor, row, sizeof row);
        assert(cursor && strstr(row, " op=5 scope=1 result=0 before=0 after=0 delay=0"));
        vIn[0] = 0;
        assert(uc->externalMethod(42, &va) == 0);
        expectDevice(true, 0);
        cursor = qcom_macos_aks_event_after(cursor, row, sizeof row);
        assert(cursor && strstr(row, " op=5 scope=0 result=0 before=0 after=0 delay=0"));

        // Trigger 5 failures -> backoff 60s -> sel=75 also reports 0xe007c008 while blocked!
        uint32_t blen = static_cast<uint32_t>(strlen(badStr));
        memset(packed, 0, sizeof packed);
        unixnu::aks_crypto::storeLe32(packed + 0, 1u);
        unixnu::aks_crypto::storeLe32(packed + 4, blen);
        memcpy(packed + 8, badStr, blen);
        vIn[3] = 8u + ((blen + 3u) & ~3u);
        for (int i = 0; i < 4; ++i) {
            assert(uc->externalMethod(42, &va) == (IOReturn)0xe00002ce);
        }
        // Only the next genuine device failure may start the backoff.
        expectDevice(true, 4);
        assert(lockRequest(9, uint32_t(-501), badStr) == missing);
        expectDevice(true, 4);
        assert(uc->externalMethod(42, &va) == (IOReturn)0xe007c008);
        assert(callVerify75(p2Str, ucVerifier2, nullptr) == (IOReturn)0xe007c008);
        for (int i = 0; i < 6; ++i) {
            unsigned next = qcom_macos_aks_event_after(cursor, row, sizeof row);
            assert(next == cursor + 1);
            cursor = next;
        }
        assert(strstr(row, " op=5 scope=0 result=2 before=4 after=5 delay=60"));
        const uint64_t deviceHandles[] = {0, systemKeychain};
        for (uint64_t handle : deviceHandles) {
            assert(lockRequest(9, handle, p2Str) == kb::kStatusBlocked);
            expectDevice(true, 5, 60);
            cursor = qcom_macos_aks_event_after(cursor, row, sizeof row);
            assert(cursor && strstr(row, " result=2 before=5 after=5 delay=60"));
        }

        // Simulated reboot with low uptime clears stale persisted blockedUntilSec on disk.
        g_now_sec = 5;
        assert(native_aks_keybag_load_slots(g_slots[0], g_slots[1]) == 0);
        uint32_t failed = 0, blocked = 999;
        bool hasP = false, locked = false;
        native_aks_query_keybag_state(&hasP, &locked, &failed, &blocked);
        assert(hasP && locked && failed == 5u && blocked == 0u);
        cursor = qcom_macos_aks_event_after(cursor, row, sizeof row);
        assert(cursor && strstr(row, " up=5 pid=82 op=1 scope=0 result=0 before=5 after=5 delay=0"));
        context[1] = reinterpret_cast<uintptr_t>(p2Str);
        context[2] = strlen(p2Str);
        assert(uc->externalMethod(9, &ctx) == kIOReturnUnsupported);
        native_aks_query_keybag_state(&hasP, &locked, &failed, &blocked);
        assert(hasP && locked && failed == 5 && !blocked);
        cursor = qcom_macos_aks_event_after(cursor, row, sizeof row);
        assert(cursor && strstr(row, " op=3 scope=0 result=4 before=5 after=5 delay=0"));
        g_caller = 501;
        assert(uc->externalMethod(9, &scoped) == missing);
        native_aks_query_keybag_state(&hasP, &locked, &failed, &blocked);
        assert(hasP && locked && failed == 5 && !blocked);
        g_caller = 0;
        cursor = qcom_macos_aks_event_after(cursor, row, sizeof row);
        assert(cursor && strstr(row, " op=4 scope=3 result=7 before=5 after=5 delay=0"));

        // sel=9 unlock via scalarInput[1,2] userland pointer
        uint64_t uIn[3] = {
            0,
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p2Str)),
            strlen(p2Str),
        };
        IOExternalMethodArguments ula{};
        ula.scalarInput = uIn; ula.scalarInputCount = 3;
        assert(uc->externalMethod(9, &ula) == 0);
        native_aks_query_keybag_state(&hasP, &locked, &failed, &blocked);
        assert(hasP && !locked && failed == 0u && blocked == 0u);
        cursor = qcom_macos_aks_event_after(cursor, row, sizeof row);
        assert(cursor && strstr(row, " op=2 scope=0 result=0 before=5 after=0 delay=0"));
        IOExternalMethodArguments empty{};
        g_trace = false;
        assert(uc->externalMethod(9, &empty) == 0);
        assert(!qcom_macos_aks_event_after(0, row, sizeof row));
        g_trace = true;
        assert(!qcom_macos_aks_event_after(cursor, row, sizeof row));
        for (int i = 0; i < 35; ++i) assert(uc->externalMethod(9, &empty) == 0);
        assert(qcom_macos_aks_event_after(cursor, row, sizeof row) == cursor + 4);
        assert(strstr(row, " op=10 scope=0 result=0 before=0 after=0 delay=0"));

        // Exercise both callers through kauth_getuid with the same session handle.
        assert(lockRequest(32, session) == 0);
        assert(lockRequest(9, session) == kb::kStatusNotPermitted);
        expectDevice(true, 0);
        assert(lockRequest(9, systemKeychain, badStr) == kb::kStatusWrongPasscode);
        expectDevice(true, 1);
        assert(native_aks_keybag_load_slots(g_slots[0], g_slots[1]) == 0);
        expectDevice(true, 1);
        memcpy(beforeSlots, g_slots, sizeof g_slots);
        const unsigned copiesBeforeMissing = g_copies;
        const uint64_t missingHandles[] = {uint64_t(-502), session};
        for (uint64_t handle : missingHandles) {
            g_caller = handle == session ? 501 : 0;
            assert(lockRequest(9, handle, p2Str) == missing);
            expectDevice(true, 1);
            vIn[0] = handle;
            assert(uc->externalMethod(42, &va) == missing);
            expectDevice(true, 1);
            uint64_t change[12] = {handle, 0, 0, reinterpret_cast<uintptr_t>(p2Str), strlen(p2Str)};
            uint64_t output = 0;
            IOExternalMethodArguments remove{};
            remove.scalarInput = change;
            remove.scalarInputCount = 12;
            remove.scalarOutput = &output;
            remove.scalarOutputCount = 1;
            assert(uc->externalMethod(15, &remove) == missing);
            expectDevice(true, 1);
        }
        assert(g_copies == copiesBeforeMissing && !memcmp(beforeSlots, g_slots, sizeof g_slots));
        g_caller = 501;
        assert(lockRequest(9, session) == kb::kStatusNotPermitted);
        expectDevice(true, 1);
        assert(lockRequest(9, systemKeychain, p2Str) == 0);
        assert(lockRequest(9, session) == 0);
        expectDevice(false, 0);
        assert(lockRequest(8, session) == 0);
        assert(lockRequest(9, 0, badStr) == kb::kStatusWrongPasscode);
        expectDevice(true, 1);
        g_caller = 0;
        assert(lockRequest(9, session, badStr) == kb::kStatusWrongPasscode);
        expectDevice(true, 2);
        assert(lockRequest(9, session, p2Str) == 0);
        assert(lockRequest(9, session) == 0);
        expectDevice(false, 0);
    }

    uc->clientClose();
    delete uc;
    delete svc;
    return 0;
}
'''


class QcomMacosKeyStoreFvTests(unittest.TestCase):
    def test_board_toml_enables_no_effaceable_storage_and_embedded_keystore(self):
        cfg = tomllib.loads((ROOT / "board/board.toml").read_text(encoding="utf-8"))
        self.assertEqual(cfg["adt"]["defaults"]["u32"].get("no-effaceable-storage"), 1)
        self.assertNotIn("component:AppleKeyStoreState", cfg["kernel"]["archives"])
        self.assertEqual(cfg["kernel"]["embedded_components"].get("AppleKeyStoreState"),
                         "device:scripts/build-qcom-macos-services.py")

    def test_host_cpp_filevault_and_keystore_lifecycle(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        self.assertIsNotNone(cxx, "C++17 compiler required")
        with tempfile.TemporaryDirectory(prefix="qcom-macos-ks-fv-") as tmp:
            work = Path(tmp)
            (work / "IOKit").mkdir()
            (work / "libkern/c++").mkdir(parents=True)
            (work / "IOKit/IOService.h").write_text(IOKIT_STUB, encoding="utf-8")
            (work / "IOKit/IOUserClient.h").write_text("#pragma once\n#include <IOKit/IOService.h>\n",
                                                        encoding="utf-8")
            (work / "libkern/c++/OSSymbol.h").write_text("#pragma once\n#include <IOKit/IOService.h>\n",
                                                          encoding="utf-8")
            harness = work / "harness.cpp"
            harness.write_text(CPP_HARNESS, encoding="utf-8")
            binary = work / "test_fv"
            subprocess.run([
                cxx, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                "-DNATIVE_AKS_HOST_TEST=1", "-DXNU_TARGET_OS_OSX=1", "-DQCOM_MACOS_KEYSTORE_TRACE=1",
                "-I", str(work), "-I", str(AKS_DIR), "-I", str(PKG_DIR),
                str(PKG_DIR / "QcomMacosKeyStoreEvents.cpp"), str(harness),
                "-o", str(binary),
            ], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
