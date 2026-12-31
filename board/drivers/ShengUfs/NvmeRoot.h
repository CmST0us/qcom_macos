// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// Bound once by the root worker, before publishing any media. Queue ownership
// stays with the NVMe driver. Only GPT I/O uses native namespace sectors.
struct NvmeRoot {
  uint32_t sectorBytes;
  uint32_t commandBlocks;
  uint64_t sectorCount;
  bool (*readSectors) (uint64_t, uint32_t, void *);
  bool (*read4k) (uint64_t, uint32_t, void *);
  bool (*write4k) (uint64_t, uint32_t, const void *);
  bool (*flush) ();
  bool (*readPreviousLog) (uint64_t, uint32_t, void *);
  unsigned gptFailure = 0;

  bool active () const { return sectorBytes != 0; }
  bool writeProtected () const { return __atomic_load_n (&gptFailure, __ATOMIC_ACQUIRE) != 0; }
  uint64_t alignedBlocks () const {
    return sectorCount / (4096 / sectorBytes) & ~uint64_t (255);
  }
};
static NvmeRoot gNvme = {};
