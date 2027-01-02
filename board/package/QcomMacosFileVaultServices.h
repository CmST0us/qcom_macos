// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room freestanding C++17 FileVault / SecureToken engine & AKSFileVaultServices ABI
// for QcomMacos 27.3 (26C5035r) on unencrypted APFS Data (/defaults/no-effaceable-storage = 1).
//
// Shared between the XNU kernel service (QcomMacosKeyStoreEvents.cpp) and host unit tests.
// Uses only <stddef.h>, <stdint.h>, <string.h>, and NativeKeyStoreCrypto.h (zero STL, zero heap,
// zero FP/NEON).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "NativeKeyStoreCrypto.h"
#include "NativeKeyStoreKeybag.h"

struct aks_fv_param_s {
    uint64_t bag_or_group;
    uint64_t options;
    uint64_t reserved;
};
static_assert(sizeof(aks_fv_param_s) == 0x18, "aks_fv_param_s ABI size");

struct aks_fv_data_s {
    void *data;
    size_t len;
};
static_assert(sizeof(aks_fv_data_s) == 0x10, "aks_fv_data_s ABI size");

struct aks_fv_key_s {
    void *key;
    size_t key_len;
    uint32_t flags;
    uint32_t reserved;
};
static_assert(sizeof(aks_fv_key_s) == 0x18, "aks_fv_key_s ABI size");

// Exact 0x58-byte layout verified against AppleSEPKeyStore::_decode_fv_blob_state (26C5035r).
struct aks_fv_blob_state_s {
    uint32_t key_type;      // +0x00 ("kt": 1 = VEK/access token, 2 = KEK/verifier)
    uint8_t kid[16];        // +0x04 ("kid": 16B OCTET STRING)
    uint8_t id[16];         // +0x14 ("id":  16B OCTET STRING)
    uint32_t flags;         // +0x24 ("f":   bit 27 0x08000000 = unbound access token)
    uint32_t key_version;   // +0x28 ("kv":  1)
    uint32_t sfa;           // +0x2c ("sfa": failed attempts)
    uint32_t sfao;          // +0x30 ("sfao")
    uint32_t sb;            // +0x34 ("sb":  backoff seconds)
    uint32_t sbo;           // +0x38 ("sbo")
    uint32_t mua;           // +0x3c ("mua": max unlock attempts = 10)
    uint8_t sr[8];          // +0x40 ("sr":  8B OCTET STRING)
    uint64_t cap;           // +0x48 ("cap")
    uint32_t refc;          // +0x50 ("refc")
    uint8_t vgsg;           // +0x54 ("vgsg")
    uint8_t pad[3];         // +0x55..0x57
};
static_assert(sizeof(aks_fv_blob_state_s) == 0x58, "aks_fv_blob_state_s ABI size");

namespace qcom_macos_fv {

// 13-slot AKSFileVaultServices platform function table consumed by apfs.kext.
// Build-time verified PAC type discriminators on arm64e:
//   [0] 0x1fb5  [1] 0xbd41  [2] 0x0569  [3] 0x1fb5  [4] 0x392e
//   [5] 0xbcad  [6] 0xbcad  [7] 0xbcad  [8] 0xda2f  [9] 0x29cd
//  [10] 0xbd41 [11] 0xa0a9 [12] 0x51af
struct QcomMacosFVServicesTable {
    int (*fv_new_vek)(aks_fv_param_s *, aks_fv_data_s *, aks_fv_data_s *,
                      const uint8_t *, aks_fv_data_s *, aks_fv_key_s *);
    int (*fv_unwrap_vek)(aks_fv_param_s *, aks_fv_data_s *, aks_fv_data_s *,
                         aks_fv_data_s *, aks_fv_key_s *);
    int (*fv_new_kek)(aks_fv_param_s *, uint32_t, aks_fv_data_s *,
                      const uint8_t *, aks_fv_data_s *);
    int (*fv_rewrap_kek)(aks_fv_param_s *, aks_fv_data_s *, aks_fv_data_s *,
                         const uint8_t *, aks_fv_data_s *, aks_fv_data_s *);
    int (*fv_get_size)(aks_fv_param_s *, uint32_t, size_t *);
    int (*fv_new_media_key)(aks_fv_param_s *, aks_fv_key_s *, aks_fv_data_s *);
    int (*fv_unwrap_media_key)(aks_fv_param_s *, aks_fv_data_s *, aks_fv_key_s *);
    int (*fv_get_blob_state)(aks_fv_param_s *, aks_fv_data_s *, aks_fv_blob_state_s *);
    int (*fv_set_protection)(aks_fv_param_s *, uint32_t, uint64_t,
                             aks_fv_data_s *, aks_fv_data_s *, aks_fv_data_s *, aks_fv_data_s *);
    int (*fv_unwrap_vek_opts)(aks_fv_param_s *, uint32_t, aks_fv_data_s *,
                              aks_fv_data_s *, aks_fv_data_s *, aks_fv_key_s *);
    int (*fv_new_sibling_vek)(aks_fv_param_s *, aks_fv_data_s *, const uint8_t *,
                              aks_fv_data_s *, aks_fv_key_s *);
    int (*fv_derive_vek_key)(aks_fv_param_s *, int, aks_fv_data_s *, aks_fv_key_s *);
    int (*fv_unwrap_and_migrate_vek)(aks_fv_param_s *, uint32_t, aks_fv_data_s *,
                                     aks_fv_data_s *, aks_fv_data_s *, aks_fv_key_s *, aks_fv_data_s *);
};
static_assert(sizeof(QcomMacosFVServicesTable) == 13 * sizeof(void *), "13 AKSFileVaultServices slots");

constexpr uint32_t kWkekMagic = 0x4b563851u;       // 'Q8VK' LE
constexpr uint32_t kWvekMagic = 0x56563851u;       // 'Q8VV' LE
constexpr uint32_t kLegacyKekMagic = 0x56465855u;  // 'UXFV' LE
constexpr uint32_t kLegacyVekMagic = 0x54415855u;  // 'UXAT' LE

constexpr size_t kWkekBlobBytes = 128u;
constexpr size_t kWvekBlobBytes = 256u;
constexpr size_t kRawKeyBytes = 32u;
constexpr size_t kWrappedKeyBytes = 40u;  // RFC 3394 over 32B key
constexpr size_t kUuidBytes = 16u;
constexpr size_t kKekIdBytes = 16u;
constexpr size_t kSaltBytes = 32u;
constexpr size_t kMaxKekSlots = 6u;
constexpr uint16_t kBlobFormatVersion = 1u;
constexpr uint32_t kFvPbkdf2Iterations = 4096u;
constexpr size_t kMaxFvPasscodeBytes = 256u;
constexpr size_t kMaxFvDerInputBytes = 2048u;

// Blob Type IDs in _aks_fv_get_size & aks_fv_blob_state_s::key_type.
constexpr uint32_t kBlobTypeVek = 1u;
constexpr uint32_t kBlobTypeKek = 2u;

// WVEK state flags (aks_fv_blob_state_s::flags).
constexpr uint32_t kWvekFlagUserProtected = 0x00000004u;
constexpr uint32_t kWvekFlagSystemProtected = 0x00000008u;
constexpr uint32_t kWvekFlagDirectPasscode = 0x00000010u;
constexpr uint32_t kWvekFlagUnbound = 0x08000000u;  // bit 27 checked by _aks_fv_is_access_token_unbound

// Error codes matching AppleSEPKeyStore / libaks / PlistFile.bundle.
constexpr int32_t kFvOk = 0;
constexpr int32_t kFvError = static_cast<int32_t>(0xe00002bcu);
constexpr int32_t kFvNoSpace = static_cast<int32_t>(0xe00002bfu);
constexpr int32_t kFvBadArg = static_cast<int32_t>(0xe00002c2u);
constexpr int32_t kFvUnsupported = static_cast<int32_t>(0xe00002c7u);
constexpr int32_t kFvDecodeError = static_cast<int32_t>(0xe00002cau);
constexpr int32_t kFvWrongPasscode = static_cast<int32_t>(0xe00002ceu);
constexpr int32_t kFvNotPermitted = static_cast<int32_t>(0xe00002e2u);
constexpr int32_t kFvNotFound = static_cast<int32_t>(0xe00002f0u);
constexpr int32_t kFvBlocked = static_cast<int32_t>(0xe007c008u);

struct FvEnv {
    void *ctx = nullptr;
    bool (*deviceKey)(void *ctx, uint8_t out[32]) = nullptr;
    bool (*randomBytes)(void *ctx, uint8_t *dst, size_t len) = nullptr;
    uint32_t (*failedAttempts)(void *ctx) = nullptr;
    uint32_t (*backoffSeconds)(void *ctx) = nullptr;
    bool (*isCorrupted)(void *ctx) = nullptr;
    int32_t (*enrollOwnership)(void *ctx, const uint8_t tag[32]) = nullptr;
    bool (*hasOwnership)(void *ctx) = nullptr;
    int32_t (*lockVolumeBag)(void *ctx) = nullptr;
};

// ---- Definite-length DER helpers (supports multi-byte lengths >= 128 and >= 256) -----------

inline size_t derLenBytes(size_t l) {
    if (l < 0x80u) return 1u;
    if (l <= 0xffu) return 2u;
    if (l <= 0xffffu) return 3u;
    return 5u;
}

inline size_t derTlvBytes(size_t contentLen) {
    return 1u + derLenBytes(contentLen) + contentLen;
}

struct DerOut {
    uint8_t *p = nullptr;
    size_t cap = 0;
    size_t n = 0;
    bool ok = true;

    void put(uint8_t b) {
        if (p && n < cap) p[n++] = b;
        else ok = false;
    }

    void putBytes(const uint8_t *src, size_t len) {
        if (!len) return;
        if (!src || !p || n + len > cap) {
            ok = false;
            return;
        }
        memcpy(p + n, src, len);
        n += len;
    }

    void putLen(size_t l) {
        if (l < 0x80u) {
            put(static_cast<uint8_t>(l));
        } else if (l <= 0xffu) {
            put(0x81u);
            put(static_cast<uint8_t>(l));
        } else if (l <= 0xffffu) {
            put(0x82u);
            put(static_cast<uint8_t>(l >> 8));
            put(static_cast<uint8_t>(l));
        } else {
            put(0x84u);
            put(static_cast<uint8_t>(l >> 24));
            put(static_cast<uint8_t>(l >> 16));
            put(static_cast<uint8_t>(l >> 8));
            put(static_cast<uint8_t>(l));
        }
    }

    void putTlv(uint8_t tag, const uint8_t *val, size_t len) {
        put(tag);
        putLen(len);
        putBytes(val, len);
    }
};

inline size_t derUnsignedContent(uint64_t v, uint8_t out[9]) {
    uint8_t raw[8];
    for (int i = 0; i < 8; ++i) raw[i] = static_cast<uint8_t>(v >> (56 - 8 * i));
    size_t start = 0;
    while (start < 7u && raw[start] == 0u) ++start;
    size_t n = 0;
    if (raw[start] & 0x80u) out[n++] = 0u;
    while (start < 8u) out[n++] = raw[start++];
    return n;
}

inline size_t derKvIntBytes(const char *key, uint64_t val) {
    uint8_t c[9];
    size_t kl = strlen(key);
    size_t il = derUnsignedContent(val, c);
    return derTlvBytes(derTlvBytes(kl) + derTlvBytes(il));
}

inline size_t derKvOctetBytes(const char *key, size_t valLen) {
    size_t kl = strlen(key);
    return derTlvBytes(derTlvBytes(kl) + derTlvBytes(valLen));
}

inline void derPutKvInt(DerOut &w, const char *key, uint64_t val) {
    uint8_t c[9];
    size_t kl = strlen(key);
    size_t il = derUnsignedContent(val, c);
    w.put(0x30u);
    w.putLen(derTlvBytes(kl) + derTlvBytes(il));
    w.putTlv(0x0cu, reinterpret_cast<const uint8_t *>(key), kl);
    w.putTlv(0x02u, c, il);
}

inline void derPutKvOctet(DerOut &w, const char *key, const uint8_t *val, size_t valLen) {
    size_t kl = strlen(key);
    w.put(0x30u);
    w.putLen(derTlvBytes(kl) + derTlvBytes(valLen));
    w.putTlv(0x0cu, reinterpret_cast<const uint8_t *>(key), kl);
    w.putTlv(0x04u, val, valLen);
}

inline bool derReadTlv(const uint8_t *buf, size_t bufLen, size_t &cursor,
                       uint8_t &tagOut, const uint8_t *&valOut, size_t &valLenOut) {
    if (!buf || cursor + 2u > bufLen) return false;
    tagOut = buf[cursor++];
    uint8_t first = buf[cursor++];
    size_t len = 0;
    if ((first & 0x80u) == 0u) {
        len = first;
    } else {
        size_t nBytes = first & 0x7fu;
        if (nBytes == 0u || nBytes > 4u || cursor + nBytes > bufLen) return false;
        for (size_t i = 0; i < nBytes; ++i) {
            len = (len << 8) | static_cast<size_t>(buf[cursor++]);
        }
    }
    if (len > bufLen - cursor) return false;
    valOut = buf + cursor;
    valLenOut = len;
    cursor += len;
    return true;
}

inline bool derEnterSequence(const uint8_t *buf, size_t bufLen,
                             const uint8_t *&seqBody, size_t &seqLen) {
    size_t cursor = 0;
    uint8_t tag = 0;
    if (!derReadTlv(buf, bufLen, cursor, tag, seqBody, seqLen)) return false;
    return tag == 0x30u;
}

// _der_utils_encode_fv_params encodes aks_fv_param_s as OCTET STRING (0..24 bytes).
// Also accepts SET (0x31) for synthetic callers.
inline bool derReadFvParams(const uint8_t *seq, size_t seqLen, size_t &cursor, aks_fv_param_s &out) {
    memset(&out, 0, sizeof out);
    uint8_t tag = 0;
    const uint8_t *val = nullptr;
    size_t len = 0;
    if (!derReadTlv(seq, seqLen, cursor, tag, val, len)) return false;
    if (tag == 0x04u) {
        if (len > sizeof(aks_fv_param_s)) return false;
        if (len > 0u) memcpy(&out, val, len);
        return true;
    }
    return tag == 0x31u;
}

inline bool derReadOctet(const uint8_t *seq, size_t seqLen, size_t &cursor,
                         const uint8_t *&valOut, size_t &lenOut) {
    uint8_t tag = 0;
    if (!derReadTlv(seq, seqLen, cursor, tag, valOut, lenOut)) return false;
    return tag == 0x04u;
}

inline size_t encodeFvSingleBlobDer(const uint8_t *blob, size_t blobLen, uint8_t *out, size_t cap) {
    const size_t inner = derTlvBytes(blobLen);
    DerOut w{out, cap};
    w.put(0x30u);
    w.putLen(inner);
    w.putTlv(0x04u, blob, blobLen);
    return w.ok ? w.n : 0u;
}

inline size_t encodeFvKeyOnlyDer(const uint8_t key[32], uint32_t keyFlags, uint8_t *out, size_t cap) {
    uint8_t flagsLe[4];
    unixnu::aks_crypto::storeLe32(flagsLe, keyFlags);
    const size_t inner = derTlvBytes(32u) + derTlvBytes(4u);
    DerOut w{out, cap};
    w.put(0x30u);
    w.putLen(inner);
    w.putTlv(0x04u, key, 32u);
    w.putTlv(0x04u, flagsLe, 4u);
    return w.ok ? w.n : 0u;
}

inline size_t encodeFvNewVekDer(const uint8_t wvek[kWvekBlobBytes], const uint8_t vek[32],
                                uint32_t keyFlags, uint8_t *out, size_t cap) {
    uint8_t flagsLe[4];
    unixnu::aks_crypto::storeLe32(flagsLe, keyFlags);
    const size_t inner = derTlvBytes(kWvekBlobBytes) + derTlvBytes(32u) + derTlvBytes(4u);
    DerOut w{out, cap};
    w.put(0x30u);
    w.putLen(inner);
    w.putTlv(0x04u, wvek, kWvekBlobBytes);
    w.putTlv(0x04u, vek, 32u);
    w.putTlv(0x04u, flagsLe, 4u);
    return w.ok ? w.n : 0u;
}

// Encodes exact 14-key DER SET expected by AppleSEPKeyStore::_decode_fv_blob_state (26C5035r).
// CRITICAL: "sr" MUST be an 8-byte OCTET STRING (0x04) and "kt" MUST be 1 for WVEK / 2 for WKEK.
inline size_t encodeFvBlobStateDer(const aks_fv_blob_state_s &st, uint8_t *out, size_t cap) {
    const size_t body =
        derKvIntBytes("kt", st.key_type) +
        derKvOctetBytes("kid", 16u) +
        derKvOctetBytes("id", 16u) +
        derKvIntBytes("f", st.flags) +
        derKvIntBytes("kv", st.key_version) +
        derKvOctetBytes("sr", 8u) +
        derKvIntBytes("sfa", st.sfa) +
        derKvIntBytes("sfao", st.sfao) +
        derKvIntBytes("mua", st.mua) +
        derKvIntBytes("sb", st.sb) +
        derKvIntBytes("sbo", st.sbo) +
        derKvIntBytes("cap", st.cap) +
        derKvIntBytes("refc", st.refc) +
        derKvIntBytes("vgsg", st.vgsg);
    DerOut w{out, cap};
    w.put(0x31u);
    w.putLen(body);
    derPutKvInt(w, "kt", st.key_type);
    derPutKvOctet(w, "kid", st.kid, 16u);
    derPutKvOctet(w, "id", st.id, 16u);
    derPutKvInt(w, "f", st.flags);
    derPutKvInt(w, "kv", st.key_version);
    derPutKvOctet(w, "sr", st.sr, 8u);
    derPutKvInt(w, "sfa", st.sfa);
    derPutKvInt(w, "sfao", st.sfao);
    derPutKvInt(w, "mua", st.mua);
    derPutKvInt(w, "sb", st.sb);
    derPutKvInt(w, "sbo", st.sbo);
    derPutKvInt(w, "cap", st.cap);
    derPutKvInt(w, "refc", st.refc);
    derPutKvInt(w, "vgsg", st.vgsg);
    return w.ok ? w.n : 0u;
}

// ---- Cryptographic WKEK ('Q8VK', 128 B) & WVEK ('Q8VV', 256 B) Engine ----------------------
//
// WKEK [0..127]:
//   [0..3]    magic 'Q8VK' (0x4b563851)
//   [4..5]    version (1)
//   [6..7]    kekType (uint16_t)
//   [8..11]   flags (uint32_t, default 1)
//   [12..15]  pbkdf2Iters (uint32_t)
//   [16..31]  uuid[16]
//   [32..63]  salt[32]
//   [64..103] wrappedKek[40] (RFC 3394 AES-256-KW of 32B KEK)
//   [104..119] kekId[16]     (first 16B of HMAC-SHA256(devKey, "Q8B-FV-KEKID-v1" || KEK))
//   [120..127] mac8[8]       (first 8B of HMAC-SHA256(devKey, "Q8B-FV-WKEK-MAC" || [0..119]))
//
// WVEK [0..255]:
//   [0..3]     magic 'Q8VV' (0x56563851)
//   [4..5]     version (1)
//   [6..7]     slotCount (0..6)
//   [8..11]    flags (kWvekFlag*)
//   [12..15]   keyFlags (1)
//   [16..31]   uuid[16]
//   [32..63]   salt[32]
//   [64..103]  wrappedVek[40] (RFC 3394 AES-256-KW of 32B VEK under device-bound key)
//   [104..199] kekSlots[6][16] (authorized kekIds / directPassIds)
//   [200..223] reserved[24]
//   [224..255] mac32[32]      (HMAC-SHA256(devKey, "Q8B-FV-WVEK-MAC" || [0..223]))

inline void storeLe16(uint8_t p[2], uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
}

inline uint16_t loadLe16(const uint8_t p[2]) {
    return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
}

inline void computeKekId(const uint8_t devKey[32], const uint8_t kek[32], uint8_t kekIdOut[16]) {
    static const uint8_t label[] = "Q8B-FV-KEKID-v1";
    uint8_t msg[sizeof(label) - 1u + 32u];
    memcpy(msg, label, sizeof(label) - 1u);
    memcpy(msg + sizeof(label) - 1u, kek, 32u);
    uint8_t digest[32];
    unixnu::aks_crypto::hmacSha256(devKey, 32u, msg, sizeof msg, digest);
    memcpy(kekIdOut, digest, 16u);
    unixnu::aks_crypto::wipeMemory(msg, sizeof msg);
    unixnu::aks_crypto::wipeMemory(digest, sizeof digest);
}

inline bool deriveKekWrapKey(const uint8_t devKey[32], const uint8_t *pass, size_t passLen,
                             const uint8_t salt[32], uint32_t iters,
                             uint8_t wrapKeyOut[32]) {
    if (passLen > kMaxFvPasscodeBytes || (passLen > 0u && !pass) || iters == 0u || iters > 200000u) {
        return false;
    }
    uint8_t pwKey[32];
    const uint8_t *pwPtr = passLen ? pass : nullptr;
    if (!unixnu::aks_crypto::pbkdf2HmacSha256(pwPtr, passLen, salt, 32u, iters, pwKey, sizeof pwKey)) {
        return false;
    }
    static const uint8_t label[] = "Q8B-FV-WKEK-WRAP-v1";
    uint8_t msg[sizeof(label) - 1u + 32u];
    memcpy(msg, label, sizeof(label) - 1u);
    memcpy(msg + sizeof(label) - 1u, pwKey, 32u);
    unixnu::aks_crypto::hmacSha256(devKey, 32u, msg, sizeof msg, wrapKeyOut);
    unixnu::aks_crypto::wipeMemory(pwKey, sizeof pwKey);
    unixnu::aks_crypto::wipeMemory(msg, sizeof msg);
    return true;
}

inline void computeWkekMac8(const uint8_t devKey[32], const uint8_t prefix120[120], uint8_t mac8Out[8]) {
    static const uint8_t label[] = "Q8B-FV-WKEK-MAC-v1";
    uint8_t msg[sizeof(label) - 1u + 120u];
    memcpy(msg, label, sizeof(label) - 1u);
    memcpy(msg + sizeof(label) - 1u, prefix120, 120u);
    uint8_t digest[32];
    unixnu::aks_crypto::hmacSha256(devKey, 32u, msg, sizeof msg, digest);
    memcpy(mac8Out, digest, 8u);
    unixnu::aks_crypto::wipeMemory(msg, sizeof msg);
    unixnu::aks_crypto::wipeMemory(digest, sizeof digest);
}

inline void deriveVekWrapKey(const uint8_t devKey[32], const uint8_t uuid[16],
                             const uint8_t salt[32], uint8_t wrapKeyOut[32]) {
    static const uint8_t label[] = "Q8B-FV-WVEK-WRAP-v1";
    uint8_t msg[sizeof(label) - 1u + 16u + 32u];
    memcpy(msg, label, sizeof(label) - 1u);
    memcpy(msg + sizeof(label) - 1u, uuid, 16u);
    memcpy(msg + sizeof(label) - 1u + 16u, salt, 32u);
    unixnu::aks_crypto::hmacSha256(devKey, 32u, msg, sizeof msg, wrapKeyOut);
    unixnu::aks_crypto::wipeMemory(msg, sizeof msg);
}

inline void computeWvekMac32(const uint8_t devKey[32], const uint8_t prefix224[224], uint8_t mac32Out[32]) {
    static const uint8_t label[] = "Q8B-FV-WVEK-MAC-v1";
    uint8_t msg[sizeof(label) - 1u + 224u];
    memcpy(msg, label, sizeof(label) - 1u);
    memcpy(msg + sizeof(label) - 1u, prefix224, 224u);
    unixnu::aks_crypto::hmacSha256(devKey, 32u, msg, sizeof msg, mac32Out);
    unixnu::aks_crypto::wipeMemory(msg, sizeof msg);
}

inline bool deriveDirectPassId(const uint8_t devKey[32], const uint8_t *pass, size_t passLen,
                               const uint8_t salt[32], uint8_t idOut[16]) {
    uint8_t wrapKey[32];
    if (!deriveKekWrapKey(devKey, pass, passLen, salt, kFvPbkdf2Iterations, wrapKey)) return false;
    static const uint8_t label[] = "Q8B-FV-DIRECT-PASS-v1";
    uint8_t digest[32];
    unixnu::aks_crypto::hmacSha256(wrapKey, 32u, label, sizeof(label) - 1u, digest);
    memcpy(idOut, digest, 16u);
    unixnu::aks_crypto::wipeMemory(wrapKey, sizeof wrapKey);
    unixnu::aks_crypto::wipeMemory(digest, sizeof digest);
    return true;
}

inline int32_t checkEnvReady(const FvEnv &env, uint8_t devKeyOut[32], bool checkBackoff) {
    if (env.isCorrupted && env.isCorrupted(env.ctx)) return kFvNotPermitted;
    if (checkBackoff && env.backoffSeconds && env.backoffSeconds(env.ctx) > 0u) return kFvBlocked;
    if (!env.deviceKey || !env.deviceKey(env.ctx, devKeyOut)) return kFvError;
    return kFvOk;
}

inline int32_t wrapRawKekToBlob(const FvEnv &env, const uint8_t devKey[32], uint32_t kekType,
                                const uint8_t rawKek[32], const uint8_t *pass, size_t passLen,
                                const uint8_t *uuid16, uint8_t wkekOut[kWkekBlobBytes]) {
    if (passLen > kMaxFvPasscodeBytes || (passLen > 0u && !pass)) return kFvBadArg;
    if (!env.randomBytes) return kFvError;
    uint8_t salt[32];
    if (!env.randomBytes(env.ctx, salt, sizeof salt)) return kFvError;
    uint8_t wrapKey[32];
    if (!deriveKekWrapKey(devKey, pass, passLen, salt, kFvPbkdf2Iterations, wrapKey)) {
        unixnu::aks_crypto::wipeMemory(salt, sizeof salt);
        return kFvBadArg;
    }
    memset(wkekOut, 0, kWkekBlobBytes);
    unixnu::aks_crypto::storeLe32(wkekOut + 0, kWkekMagic);
    storeLe16(wkekOut + 4, kBlobFormatVersion);
    storeLe16(wkekOut + 6, static_cast<uint16_t>(kekType & 0xffffu));
    unixnu::aks_crypto::storeLe32(wkekOut + 8, 1u);
    unixnu::aks_crypto::storeLe32(wkekOut + 12, kFvPbkdf2Iterations);
    if (uuid16) memcpy(wkekOut + 16, uuid16, 16u);
    memcpy(wkekOut + 32, salt, 32u);
    const bool ok = unixnu::aks_crypto::aes256KeyWrap(wrapKey, rawKek, 32u, wkekOut + 64);
    unixnu::aks_crypto::wipeMemory(wrapKey, sizeof wrapKey);
    unixnu::aks_crypto::wipeMemory(salt, sizeof salt);
    if (!ok) {
        unixnu::aks_crypto::wipeMemory(wkekOut, kWkekBlobBytes);
        return kFvError;
    }
    computeKekId(devKey, rawKek, wkekOut + 104);
    computeWkekMac8(devKey, wkekOut, wkekOut + 120);
    return kFvOk;
}

inline bool verifyWkekHeaderAndMac(const uint8_t devKey[32], const uint8_t *blob, size_t blobLen) {
    if (!blob || blobLen != kWkekBlobBytes) return false;
    if (unixnu::aks_crypto::loadLe32(blob) != kWkekMagic) return false;
    if (loadLe16(blob + 4) != kBlobFormatVersion) return false;
    uint8_t expectedMac[8];
    computeWkekMac8(devKey, blob, expectedMac);
    const bool ok = unixnu::aks_crypto::ctEqual(expectedMac, blob + 120, 8u);
    unixnu::aks_crypto::wipeMemory(expectedMac, sizeof expectedMac);
    return ok;
}

inline int32_t unwrapWkekBlob(const uint8_t devKey[32], const uint8_t *wkek, size_t wkekLen,
                              const uint8_t *pass, size_t passLen,
                              uint8_t rawKekOut[32], uint8_t kekIdOut[16]) {
    if (!verifyWkekHeaderAndMac(devKey, wkek, wkekLen)) return kFvError;
    if (passLen > kMaxFvPasscodeBytes || (passLen > 0u && !pass)) return kFvBadArg;
    const uint32_t iters = unixnu::aks_crypto::loadLe32(wkek + 12);
    uint8_t wrapKey[32];
    if (!deriveKekWrapKey(devKey, pass, passLen, wkek + 32, iters, wrapKey)) return kFvError;
    const bool unwrapped = unixnu::aks_crypto::aes256KeyUnwrap(wrapKey, wkek + 64, 40u, rawKekOut);
    unixnu::aks_crypto::wipeMemory(wrapKey, sizeof wrapKey);
    if (!unwrapped) {
        unixnu::aks_crypto::wipeMemory(rawKekOut, 32u);
        return kFvWrongPasscode;
    }
    uint8_t computedId[16];
    computeKekId(devKey, rawKekOut, computedId);
    const bool idMatch = unixnu::aks_crypto::ctEqual(computedId, wkek + 104, 16u);
    if (idMatch && kekIdOut) memcpy(kekIdOut, computedId, 16u);
    unixnu::aks_crypto::wipeMemory(computedId, sizeof computedId);
    if (!idMatch) {
        unixnu::aks_crypto::wipeMemory(rawKekOut, 32u);
        return kFvError;
    }
    return kFvOk;
}

inline bool verifyWvekHeaderAndMac(const uint8_t devKey[32], const uint8_t *blob, size_t blobLen) {
    if (!blob || blobLen != kWvekBlobBytes) return false;
    if (unixnu::aks_crypto::loadLe32(blob) != kWvekMagic) return false;
    if (loadLe16(blob + 4) != kBlobFormatVersion) return false;
    if (loadLe16(blob + 6) > kMaxKekSlots) return false;
    uint8_t expectedMac[32];
    computeWvekMac32(devKey, blob, expectedMac);
    const bool ok = unixnu::aks_crypto::ctEqual(expectedMac, blob + 224, 32u);
    unixnu::aks_crypto::wipeMemory(expectedMac, sizeof expectedMac);
    return ok;
}

inline void addKekIdToWvek(uint8_t wvek[kWvekBlobBytes], const uint8_t kekId[16]) {
    uint16_t count = loadLe16(wvek + 6);
    for (uint16_t i = 0; i < count && i < kMaxKekSlots; ++i) {
        if (unixnu::aks_crypto::ctEqual(wvek + 104 + i * 16u, kekId, 16u)) return;
    }
    if (count < kMaxKekSlots) {
        memcpy(wvek + 104 + count * 16u, kekId, 16u);
        storeLe16(wvek + 6, static_cast<uint16_t>(count + 1u));
    } else {
        // Rotate oldest slot if all 6 slots are full.
        memmove(wvek + 104, wvek + 120, (kMaxKekSlots - 1u) * 16u);
        memcpy(wvek + 104 + (kMaxKekSlots - 1u) * 16u, kekId, 16u);
    }
}

inline bool wvekHasKekId(const uint8_t wvek[kWvekBlobBytes], const uint8_t kekId[16]) {
    const uint16_t count = loadLe16(wvek + 6);
    bool found = false;
    for (uint16_t i = 0; i < count && i < kMaxKekSlots; ++i) {
        if (unixnu::aks_crypto::ctEqual(wvek + 104 + i * 16u, kekId, 16u)) found = true;
    }
    return found;
}

// ---- Core Operations Shared by AppleKeyStoreUserClient and AKSFileVaultServices ------------

inline int32_t opNewKek(const FvEnv &env, const aks_fv_param_s *, uint32_t kekType,
                        const uint8_t *pass, size_t passLen, const uint8_t *uuid16,
                        uint8_t wkekOut[kWkekBlobBytes]) {
    uint8_t devKey[32];
    int32_t rc = checkEnvReady(env, devKey, false);
    if (rc != kFvOk) return rc;
    uint8_t rawKek[32];
    if (!env.randomBytes || !env.randomBytes(env.ctx, rawKek, sizeof rawKek)) {
        unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
        return kFvError;
    }
    rc = wrapRawKekToBlob(env, devKey, kekType, rawKek, pass, passLen, uuid16, wkekOut);
    unixnu::aks_crypto::wipeMemory(rawKek, sizeof rawKek);
    unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
    return rc;
}

inline int32_t opRewrapKek(const FvEnv &env, const aks_fv_param_s *,
                           const uint8_t *oldPass, size_t oldPassLen,
                           const uint8_t *oldWkek, size_t oldWkekLen,
                           const uint8_t *uuid16,
                           const uint8_t *newPass, size_t newPassLen,
                           uint8_t newWkekOut[kWkekBlobBytes]) {
    if (!oldWkek || oldWkekLen == 0u || !newWkekOut) return kFvBadArg;
    uint8_t devKey[32];
    int32_t rc = checkEnvReady(env, devKey, true);
    if (rc != kFvOk) return rc;

    uint8_t rawKek[32], kekId[16];
    rc = unwrapWkekBlob(devKey, oldWkek, oldWkekLen, oldPass, oldPassLen, rawKek, kekId);
    if (rc != kFvOk) {
        unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
        return rc;
    }
    const uint16_t kekType = loadLe16(oldWkek + 6);
    const uint8_t *effectiveUuid = uuid16 ? uuid16 : (oldWkek + 16);
    rc = wrapRawKekToBlob(env, devKey, kekType, rawKek, newPass, newPassLen, effectiveUuid, newWkekOut);
    unixnu::aks_crypto::wipeMemory(rawKek, sizeof rawKek);
    unixnu::aks_crypto::wipeMemory(kekId, sizeof kekId);
    unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
    return rc;
}

inline int32_t opNewVek(const FvEnv &env, const aks_fv_param_s *params,
                        const uint8_t *pass, size_t passLen,
                        const uint8_t *verifier, size_t verifierLen,
                        const uint8_t *uuid16,
                        const uint8_t *importedRawVek,  // optional 32B raw VEK, else random
                        bool markUnboundIfNoCreds,
                        uint8_t wvekOut[kWvekBlobBytes],
                        uint8_t rawVekOut[32], uint32_t &keyFlagsOut) {
    if (!wvekOut) return kFvBadArg;
    uint8_t devKey[32];
    int32_t rc = checkEnvReady(env, devKey, (passLen > 0u || verifierLen > 0u));
    if (rc != kFvOk) return rc;
    if (!env.randomBytes) {
        unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
        return kFvError;
    }

    uint8_t authId[16] = {};
    bool hasAuthId = false;
    uint32_t flags = 0u;
    if (verifier && verifierLen > 0u) {
        if (pass && passLen > 0u) {
            uint8_t rawKek[32];
            rc = unwrapWkekBlob(devKey, verifier, verifierLen, pass, passLen, rawKek, authId);
            unixnu::aks_crypto::wipeMemory(rawKek, sizeof rawKek);
            if (rc != kFvOk) {
                unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
                return rc;
            }
        } else {
            if (!verifyWkekHeaderAndMac(devKey, verifier, verifierLen)) {
                unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
                return kFvError;
            }
            memcpy(authId, verifier + 104, 16u);
        }
        hasAuthId = true;
        flags = kWvekFlagUserProtected;
    } else if (pass && passLen > 0u) {
        flags = kWvekFlagUserProtected | kWvekFlagDirectPasscode;
    } else {
        const uint64_t opt = params ? params->options : 0ULL;
        if (markUnboundIfNoCreds || (opt & 0x82ULL) != 0ULL) {
            flags = kWvekFlagUnbound;
        } else {
            flags = kWvekFlagSystemProtected;
        }
    }

    uint8_t rawVek[32], salt[32];
    if (importedRawVek) {
        memcpy(rawVek, importedRawVek, 32u);
    } else if (!env.randomBytes(env.ctx, rawVek, sizeof rawVek)) {
        unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
        return kFvError;
    }
    if (!env.randomBytes(env.ctx, salt, sizeof salt)) {
        unixnu::aks_crypto::wipeMemory(rawVek, sizeof rawVek);
        unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
        return kFvError;
    }

    if ((flags & kWvekFlagDirectPasscode) != 0u) {
        if (!deriveDirectPassId(devKey, pass, passLen, salt, authId)) {
            unixnu::aks_crypto::wipeMemory(rawVek, sizeof rawVek);
            unixnu::aks_crypto::wipeMemory(salt, sizeof salt);
            unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
            return kFvBadArg;
        }
        hasAuthId = true;
    }

    uint8_t effUuid[16] = {};
    if (uuid16) memcpy(effUuid, uuid16, 16u);

    uint8_t wrapKey[32];
    deriveVekWrapKey(devKey, effUuid, salt, wrapKey);
    memset(wvekOut, 0, kWvekBlobBytes);
    unixnu::aks_crypto::storeLe32(wvekOut + 0, kWvekMagic);
    storeLe16(wvekOut + 4, kBlobFormatVersion);
    storeLe16(wvekOut + 6, 0u);
    unixnu::aks_crypto::storeLe32(wvekOut + 8, flags);
    unixnu::aks_crypto::storeLe32(wvekOut + 12, 1u);
    memcpy(wvekOut + 16, effUuid, 16u);
    memcpy(wvekOut + 32, salt, 32u);
    const bool ok = unixnu::aks_crypto::aes256KeyWrap(wrapKey, rawVek, 32u, wvekOut + 64);
    unixnu::aks_crypto::wipeMemory(wrapKey, sizeof wrapKey);
    unixnu::aks_crypto::wipeMemory(salt, sizeof salt);
    if (!ok) {
        unixnu::aks_crypto::wipeMemory(rawVek, sizeof rawVek);
        unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
        unixnu::aks_crypto::wipeMemory(wvekOut, kWvekBlobBytes);
        return kFvError;
    }
    if (hasAuthId) addKekIdToWvek(wvekOut, authId);
    computeWvekMac32(devKey, wvekOut, wvekOut + 224);

    if (rawVekOut) memcpy(rawVekOut, rawVek, 32u);
    keyFlagsOut = 1u;
    unixnu::aks_crypto::wipeMemory(authId, sizeof authId);
    unixnu::aks_crypto::wipeMemory(rawVek, sizeof rawVek);
    unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
    return kFvOk;
}

inline int32_t opUnwrapVek(const FvEnv &env, const aks_fv_param_s *, uint32_t,
                           const uint8_t *pass, size_t passLen,
                           const uint8_t *verifier, size_t verifierLen,
                           const uint8_t *wvek, size_t wvekLen,
                           uint8_t rawVekOut[32], uint32_t &keyFlagsOut) {
    if (!wvek || !rawVekOut) return kFvBadArg;
    uint8_t devKey[32];
    int32_t rc = checkEnvReady(env, devKey, (passLen > 0u || verifierLen > 0u));
    if (rc != kFvOk) return rc;

    if (!verifyWvekHeaderAndMac(devKey, wvek, wvekLen)) {
        unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
        return kFvError;
    }

    const uint16_t slotCount = loadLe16(wvek + 6);
    const uint32_t flags = unixnu::aks_crypto::loadLe32(wvek + 8);
    if (verifier && verifierLen > 0u) {
        uint8_t rawKek[32], kekId[16];
        rc = unwrapWkekBlob(devKey, verifier, verifierLen, pass, passLen, rawKek, kekId);
        unixnu::aks_crypto::wipeMemory(rawKek, sizeof rawKek);
        if (rc != kFvOk) {
            unixnu::aks_crypto::wipeMemory(kekId, sizeof kekId);
            unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
            return rc;
        }
        const bool authorized = (slotCount == 0u) || wvekHasKekId(wvek, kekId);
        unixnu::aks_crypto::wipeMemory(kekId, sizeof kekId);
        if (!authorized) {
            unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
            return kFvNotPermitted;
        }
    } else if (pass && passLen > 0u) {
        if ((flags & kWvekFlagDirectPasscode) != 0u && slotCount > 0u) {
            uint8_t passId[16];
            if (!deriveDirectPassId(devKey, pass, passLen, wvek + 32, passId)) {
                unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
                return kFvBadArg;
            }
            const bool match = wvekHasKekId(wvek, passId);
            unixnu::aks_crypto::wipeMemory(passId, sizeof passId);
            if (!match) {
                unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
                return kFvWrongPasscode;
            }
        } else if (slotCount > 0u) {
            unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
            return kFvNotPermitted;
        }
    } else {
        if (slotCount > 0u || (flags & (kWvekFlagUserProtected | kWvekFlagUnbound)) != 0u) {
            unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
            return kFvNotPermitted;
        }
    }

    uint8_t wrapKey[32];
    deriveVekWrapKey(devKey, wvek + 16, wvek + 32, wrapKey);
    const bool ok = unixnu::aks_crypto::aes256KeyUnwrap(wrapKey, wvek + 64, 40u, rawVekOut);
    unixnu::aks_crypto::wipeMemory(wrapKey, sizeof wrapKey);
    unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
    if (!ok) {
        unixnu::aks_crypto::wipeMemory(rawVekOut, 32u);
        return kFvError;
    }
    keyFlagsOut = unixnu::aks_crypto::loadLe32(wvek + 12);
    return kFvOk;
}

inline int32_t opBindKekToWvek(const FvEnv &env,
                               const uint8_t *pass, size_t passLen,
                               const uint8_t *verifier, size_t verifierLen,
                               const uint8_t *inWvek, size_t inWvekLen,
                               uint8_t outWvek[kWvekBlobBytes]) {
    if (!verifier || verifierLen == 0u || !inWvek || !outWvek) return kFvBadArg;
    uint8_t devKey[32];
    int32_t rc = checkEnvReady(env, devKey, passLen > 0u);
    if (rc != kFvOk) return rc;

    if (!verifyWvekHeaderAndMac(devKey, inWvek, inWvekLen)) {
        unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
        return kFvError;
    }

    uint8_t kekId[16];
    if (pass && passLen > 0u) {
        uint8_t rawKek[32];
        rc = unwrapWkekBlob(devKey, verifier, verifierLen, pass, passLen, rawKek, kekId);
        unixnu::aks_crypto::wipeMemory(rawKek, sizeof rawKek);
        if (rc != kFvOk) {
            unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
            return rc;
        }
    } else {
        if (!verifyWkekHeaderAndMac(devKey, verifier, verifierLen)) {
            unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
            return kFvError;
        }
        memcpy(kekId, verifier + 104, 16u);
    }

    uint8_t updated[kWvekBlobBytes];
    memcpy(updated, inWvek, kWvekBlobBytes);
    uint32_t flags = unixnu::aks_crypto::loadLe32(updated + 8);
    flags &= ~kWvekFlagUnbound;
    flags |= kWvekFlagUserProtected;
    unixnu::aks_crypto::storeLe32(updated + 8, flags);
    addKekIdToWvek(updated, kekId);
    computeWvekMac32(devKey, updated, updated + 224);
    memcpy(outWvek, updated, kWvekBlobBytes);
    unixnu::aks_crypto::wipeMemory(updated, sizeof updated);
    unixnu::aks_crypto::wipeMemory(kekId, sizeof kekId);
    unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
    return kFvOk;
}

inline int32_t opEnableSystemProtectionOnWvek(const FvEnv &env,
                                              const uint8_t *inWvek, size_t inWvekLen,
                                              uint8_t outWvek[kWvekBlobBytes]) {
    if (!inWvek || !outWvek) return kFvBadArg;
    uint8_t devKey[32];
    int32_t rc = checkEnvReady(env, devKey, false);
    if (rc != kFvOk) return rc;
    if (!verifyWvekHeaderAndMac(devKey, inWvek, inWvekLen)) {
        unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
        return kFvError;
    }
    uint8_t updated[kWvekBlobBytes];
    memcpy(updated, inWvek, kWvekBlobBytes);
    uint32_t flags = unixnu::aks_crypto::loadLe32(updated + 8);
    flags |= kWvekFlagSystemProtected;
    unixnu::aks_crypto::storeLe32(updated + 8, flags);
    computeWvekMac32(devKey, updated, updated + 224);
    memcpy(outWvek, updated, kWvekBlobBytes);
    unixnu::aks_crypto::wipeMemory(updated, sizeof updated);
    unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
    return kFvOk;
}

inline int32_t opGetBlobState(const FvEnv &env, const uint8_t *blob, size_t blobLen,
                              aks_fv_blob_state_s &stateOut) {
    if (!blob || blobLen < 4u) return kFvBadArg;
    memset(&stateOut, 0, sizeof stateOut);
    uint8_t devKey[32];
    int32_t rc = checkEnvReady(env, devKey, false);
    if (rc != kFvOk) return rc;

    const uint32_t magic = unixnu::aks_crypto::loadLe32(blob);
    if (magic == kWvekMagic) {
        if (!verifyWvekHeaderAndMac(devKey, blob, blobLen)) {
            unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
            return kFvError;
        }
        stateOut.key_type = kBlobTypeVek;
        stateOut.flags = unixnu::aks_crypto::loadLe32(blob + 8);
        memcpy(stateOut.kid, blob + 16, 16u);
    } else if (magic == kWkekMagic) {
        if (!verifyWkekHeaderAndMac(devKey, blob, blobLen)) {
            unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
            return kFvError;
        }
        stateOut.key_type = kBlobTypeKek;
        stateOut.flags = unixnu::aks_crypto::loadLe32(blob + 8);
        memcpy(stateOut.kid, blob + 16, 16u);
    } else if (magic == kLegacyVekMagic || magic == kLegacyKekMagic) {
        stateOut.key_type = (magic == kLegacyVekMagic) ? kBlobTypeVek : kBlobTypeKek;
        stateOut.flags = 0u;
        if (blobLen >= 20u) memcpy(stateOut.kid, blob + 4, 16u);
    } else {
        unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);
        return kFvError;
    }

    uint8_t idDigest[32];
    unixnu::aks_crypto::hmacSha256(devKey, 32u, blob, blobLen, idDigest);
    memcpy(stateOut.id, idDigest, 16u);
    unixnu::aks_crypto::wipeMemory(idDigest, sizeof idDigest);
    unixnu::aks_crypto::wipeMemory(devKey, sizeof devKey);

    stateOut.key_version = 1u;
    stateOut.sfa = env.failedAttempts ? env.failedAttempts(env.ctx) : 0u;
    stateOut.sb = env.backoffSeconds ? env.backoffSeconds(env.ctx) : 0u;
    stateOut.mua = 10u;
    return kFvOk;
}

inline size_t blobSizeForType(uint32_t type) {
    return (type == kBlobTypeKek) ? kWkekBlobBytes : kWvekBlobBytes;
}

}  // namespace qcom_macos_fv
