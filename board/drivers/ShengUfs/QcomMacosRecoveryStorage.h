// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Included by RootLayout.h only for the isolated Recovery kernel.
namespace qcomMacosRecovery {
static_assert (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "Recovery transaction byte order");
static_assert (QCOM_MACOS_RECOVERY_TXN_BLOCK == qcomMacosV3::kSystemLast &&
               QCOM_MACOS_RECOVERY_TXN_BLOCK + 1 == qcomMacosV3::kDataFirst, "Recovery guard page");

// Set once before controller startup. A zero attempt is the GPT-only trial.
struct Boot {
  uint64_t attempt;
  uint32_t nsid; // Only this kernel uses zero for the explicitly selected UFS LUN 0.
};
static Boot boot;
static qcom_macos_recovery_transaction prepared;

static bool parseHex (const char *text, size_t length, uint64_t &number)
{
  if (length < 3 || length > 18 || text[0] != '0' || text[1] != 'x') return false;
  uint64_t value = 0;
  for (size_t i = 2; i < length; ++i) {
    const unsigned c = static_cast<unsigned char> (text[i]);
    value <<= 4;
    if (c >= '0' && c <= '9') value |= c - '0';
    else if (c >= 'a' && c <= 'f') value |= c - 'a' + 10;
    else if (c >= 'A' && c <= 'F') value |= c - 'A' + 10;
    else return false;
  }
  number = value;
  return value != 0;
}

// The loader emits either decimal or 0x-prefixed native namespace IDs.
// Reject octal, broadcast and overflow before matching Identify Namespace.
static bool parseNamespace (const char *text, size_t length, uint32_t &nsid)
{
  if (!length || length > 10) return false;
  uint64_t value = 0;
  if (*text == '0') {
    if (!parseHex (text, length, value)) return false;
  } else {
    for (size_t i = 0; i < length; ++i) {
      if (text[i] < '0' || text[i] > '9') return false;
      value = value * 10 + static_cast<unsigned> (text[i] - '0');
    }
  }
  if (!value || value >= UINT32_MAX) return false;
  nsid = static_cast<uint32_t> (value);
  return true;
}

// PE_parse_boot_argn alone accepts duplicates and truncated integer values.
// Require one literal value for each selector and forbid mixed boot modes.
static bool parseSelection (const char *args, uint64_t mode, bool nvme, Boot &result)
{
  const struct { const char *key, *value; } rules[] = {
    { "q8b-nvme", nvme ? "1" : "0" }, { "q8b-nsid", nvme ? "" : nullptr },
    { "q8b-ufs-lun", nvme ? nullptr : "0" },
    { "q8b-recovery", mode == 1 ? "1" : "2" }, { "q8b-job", mode == 1 ? "" : nullptr },
    { "q8b-ram", "1" }, { "data-persist", "0" },
    { "native-source-storage", "1" }, { "native-ufs-root", "1" }, { "log", "0" }, { "log-reserve", "32" },
    { "q8b-apfs", nullptr }, { "q8s", nullptr }, { "data-reset", nullptr }, { "data-init-empty", nullptr }
  };
  Boot candidate = {};
  for (const auto &rule : rules) {
    const size_t key = strlen (rule.key);
    bool found = false;
    for (const char *p = args; *p;) {
      while (*p == ' ' || *p == '\t') ++p;
      const char *word = p;
      while (*p && *p != ' ' && *p != '\t') ++p;
      const size_t length = static_cast<size_t> (p - word);
      if (length < key || memcmp (word, rule.key, key) || (length > key && word[key] != '=')) continue;
      if (found || !rule.value || length == key) return false;
      const char *value = word + key + 1;
      const size_t bytes = length - key - 1;
      if (!strcmp (rule.key, "q8b-job")) {
        if (!parseHex (value, bytes, candidate.attempt)) return false;
      } else if (!strcmp (rule.key, "q8b-nsid")) {
        if (!parseNamespace (value, bytes, candidate.nsid)) return false;
      } else if (bytes != strlen (rule.value) || memcmp (value, rule.value, bytes)) return false;
      found = true;
    }
    if (rule.value && !found) return false;
  }
  result = candidate;
  return true;
}

static bool bootArguments (const char *args, uint64_t mode, Boot &result)
{
  if (!args || (mode != 1 && mode != 2)) return false;
  return parseSelection (args, mode, true, result) || (mode == 1 && parseSelection (args, mode, false, result));
}

static void digest (const void *bytes, size_t length, uint8_t out[32])
{
  SHA256_CTX context;
  SHA256_Init (&context);
  SHA256_Update (&context, bytes, length);
  SHA256_Final (out, &context);
}

static bool matchesDigest (const void *bytes, size_t length, const uint8_t expected[32])
{
  uint8_t hash[32];
  digest (bytes, length, hash);
  return !memcmp (hash, expected, sizeof (hash));
}

static bool allZero (const uint8_t *bytes, size_t length)
{
  return !bytes[0] && !memcmp (bytes, bytes + 1, length - 1);
}

static bool validGeometry ()
{
  return boot.nsid ? qcomMacosV3::validNvmeGeometry () : qcomMacosV3::validUfsGeometry ();
}

static bool matchesController ()
{
  if (!boot.nsid) {
    uint8_t descriptor[255] = {};
    uint32_t length = 0;
    if (hostQueryReadDesc (0, 0, descriptor, sizeof (descriptor), &length) != kIOReturnSuccess ||
        length <= 0x16 || descriptor[0] <= 0x16 || descriptor[0] > length || descriptor[1] || !descriptor[0x16])
      return false;
    const uint8_t index = descriptor[0x16];
    // iSerialNumber is a string descriptor index. Preserve embedded NULs,
    // byte order and padding inside bLength, excluding only the two header bytes.
    const bool identified = hostQueryReadDesc (5, index, descriptor, sizeof (descriptor), &length) == kIOReturnSuccess &&
                            length > 2 && descriptor[0] > 2 && descriptor[0] <= length && descriptor[1] == 5 &&
                            !allZero (descriptor + 2, descriptor[0] - 2) &&
                            matchesDigest (descriptor + 2, descriptor[0] - 2, prepared.controller);
    for (volatile uint8_t &byte : descriptor) byte = 0;
    return identified;
  }
  uint8_t serial[20];
  const bool identified = qcom_macos_nvme_recovery_serial (serial) &&
                          matchesDigest (serial, sizeof (serial), prepared.controller);
  for (volatile uint8_t &byte : serial) byte = 0;
  return identified;
}

static bool matchesDisk (uint8_t *scratch)
{
  if (!validGeometry () || prepared.nsid != boot.nsid ||
      prepared.sector != (boot.nsid ? gNvme.sectorBytes : qcomMacosV3::kBlockBytes) ||
      prepared.sectors != (boot.nsid ? gNvme.sectorCount : qcomMacosV3::lunBlocks) ||
      prepared.first != qcomMacosV3::kDataFirst || prepared.blocks != qcomMacosV3::dataBlocks () ||
      (!boot.nsid && hostLun0Blocks () != qcomMacosV3::lunBlocks) || !matchesController ()) return false;
  const size_t primary = qcomMacosV3::kTableBytes + 2 * prepared.sector;
  const size_t backup = qcomMacosV3::kTableBytes + prepared.sector;
  if (boot.nsid) {
    if (!qcomMacosV3::readNvmeTables (scratch)) return false;
  } else {
    constexpr uint32_t tail = qcomMacosV3::kTableBlocks + 1;
    if (hostRead4k (0, 0, tail + 1, scratch) != kIOReturnSuccess ||
        hostRead4k (0, qcomMacosV3::lunBlocks - tail, tail, scratch + primary) != kIOReturnSuccess) return false;
  }
  return matchesDigest (scratch, primary, prepared.primary) &&
         matchesDigest (scratch + primary, backup, prepared.backup);
}

static bool prepare (uint8_t *scratch)
{
  static constexpr uint8_t systemIndex[32] = QCOM_MACOS_RECOVERY_SYSTEM_INDEX;
  return boot.attempt && validGeometry () &&
         hostRead4k (0, QCOM_MACOS_RECOVERY_TXN_BLOCK, 1, &prepared) == kIOReturnSuccess &&
         !memcmp (prepared.magic, QCOM_MACOS_RECOVERY_MAGIC, sizeof (prepared.magic)) &&
         prepared.version == QCOM_MACOS_RECOVERY_VERSION && prepared.phase == QCOM_MACOS_RECOVERY_PREPARED &&
         prepared.attempt == boot.attempt && !memcmp (prepared.system_index, systemIndex, sizeof (systemIndex)) &&
         !allZero (prepared.boot_index, sizeof (prepared.boot_index)) &&
         allZero (prepared.nxsb, sizeof (prepared.nxsb)) && allZero (prepared.reserved, sizeof (prepared.reserved)) &&
         matchesDigest (&prepared, offsetof (qcom_macos_recovery_transaction, checksum), prepared.checksum) &&
         matchesDisk (scratch);
}

// Never adopt a replacement record even when it has a valid checksum.
static bool unchanged (uint8_t *scratch)
{
  return boot.attempt && prepared.attempt == boot.attempt && !gNvme.writeProtected () &&
         hostRead4k (0, QCOM_MACOS_RECOVERY_TXN_BLOCK, 1, scratch) == kIOReturnSuccess &&
         !memcmp (scratch, &prepared, sizeof (prepared)) && matchesDisk (scratch);
}
} // namespace qcomMacosRecovery
