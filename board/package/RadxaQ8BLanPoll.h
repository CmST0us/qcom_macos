// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "RadxaQ8BLanInterface.h"
#include "RadxaQ8BLanMac.h"

// Shared by the single MMIO worker and the offline two-port model.
struct RadxaQ8BLanPoll {
    static constexpr unsigned kRxBudget = 64, kTxBudget = 64;
    static constexpr unsigned kMaxRounds = 8;
    static constexpr unsigned kActiveDelayUs = 100, kIdleDelayMs = 1;
    static_assert(kRxBudget % RadxaQ8BLanMac::RxBatch::kLimit == 0);

    struct Queue {
        uint8_t tx[RadxaQ8BLanMac::kMaxFrame];
        unsigned queued = 0;
        uint64_t drops = 0;
    };

    // A full turn warrants an immediate retry. A full batch or a fresh
    // RBU warrants a brief wait for more traffic.
    enum Load { Idle, Active, Full, Stop };

    static Load service(unsigned index, RadxaQ8BLanMac &mac, Queue &queue, bool (*running)()) {
        const uint64_t before = mac.stats().rxUnavailable;
        unsigned scanned = 0;
        while (scanned < kRxBudget && running()) {
            const auto *batch = mac.receiveBatch();
            if (!batch) return Idle;
            scanned += batch->scanned;
            for (unsigned i = 0; i < batch->count; ++i) {
                const auto &frame = batch->frames[i];
                if (!radxa_q8b_lan_receive(index, frame.data, frame.length)) ++queue.drops;
            }
            if (batch->scanned < RadxaQ8BLanMac::RxBatch::kLimit) break;
        }
        // Keep the head frame across a full TX ring. RX errors spend the
        // same descriptor budget as good packets and cannot starve TX.
        unsigned sent = 0;
        while (sent < kTxBudget && running()) {
            if (!queue.queued) queue.queued = radxa_q8b_lan_take(index, queue.tx, sizeof queue.tx);
            if (!queue.queued || !running() || !mac.transmit(queue.tx, queue.queued)) break;
            queue.queued = 0;
            ++sent;
        }
        if (scanned == kRxBudget || sent == kTxBudget) return Full;
        if (scanned >= RadxaQ8BLanMac::RxBatch::kLimit || mac.stats().rxUnavailable != before) return Active;
        return Idle;
    }

    // Visit both ports before retrying either. Alternate the first port
    // and force a sleep even if the producer can keep both rings full.
    template<class Visit>
    Load round(bool (*running)(), Visit visit) {
        Load load = Idle;
        for (unsigned turn = 0; turn < 2; ++turn) {
            if (!running()) return Stop;
            const Load work = visit(first ^ turn);
            if (work == Stop) return Stop;
            if (work > load) load = work;
        }
        if (!running()) return Stop;
        first ^= 1;
        if (load != Idle && ++rounds < kMaxRounds) return load;
        rounds = 0;
        return Idle;
    }

private:
    unsigned first = 0, rounds = 0;
};
