// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

// Call on the transport worker with each ready TC9563 port's unicast MAC.
// Port 0 and port 1 may be published in either order.
// Publication needs the networking family, independent of other BSD interfaces.
// Repeating a successful publication with the same address is harmless.
bool radxa_q8b_lan_publish(unsigned port, const uint8_t address[6]);

// 0 means carrier lost. Report 10, 100, 1000 or 2500 Mbps full duplex.
// Notifications can synchronously re-enter enable/disable. Return the
// effective rate after callbacks so the worker arms DMA only for an
// enabled interface. Call outside the hardware lock.
bool radxa_q8b_lan_link(unsigned port, unsigned mbps, unsigned *activeMbps = nullptr);

// One frame without FCS (14..1514 bytes). Insufficient capacity leaves
// the head of the transmit FIFO queued. A zero return transmits nothing.
unsigned radxa_q8b_lan_take(unsigned port, uint8_t *out, unsigned capacity);
bool radxa_q8b_lan_receive(unsigned port, const uint8_t *frame, unsigned length);
