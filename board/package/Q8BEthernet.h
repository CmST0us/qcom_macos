// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Shared by the primary interface and the two TC9563 ports.
bool q8b_load_network_family(void);
bool q8b_board_address(uint8_t mac[6]);

// Call from the transport worker after handshake, and with false on disconnect.
// Retry if the controller is not ready. Carrier takes effect only while enabled.
bool q8b_ethernet_link(bool up);
bool q8b_wireless_name(char *name, unsigned capacity);
void q8b_wireless_set_transport(void *context, const char *name);

// One Ethernet frame without FCS (14..1514 bytes). Zero leaves the FIFO intact
// when empty, busy or short of space. Discard any partial write on disconnect.
unsigned q8b_ethernet_take(uint8_t *out, unsigned capacity);
bool q8b_ethernet_receive(const uint8_t *frame, unsigned length);

#ifdef __cplusplus
}
#endif
