// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// One instance per TC9563 port. Serialize both ports on the same sleepable
// worker. Keep both BAR4 mappings live through stop(), after DMA is idle.
class RadxaQ8BLanPhy {
public:
    bool start(uintptr_t sharedSfr, uintptr_t portSfr, unsigned port);
    // Poll every 500 ms. Returns full-duplex Mb/s, 0 while negotiating or
    // disconnected, and -1 on failure (quiesce DMA, stop, then retry).
    int link();
    void stop();

private:
    uintptr_t shared_ = 0;
    uintptr_t sfr_ = 0;
    unsigned port_ = 0;
    int speed_ = 0;
    bool baseX_ = false;
    bool multiGig_ = false;
};
