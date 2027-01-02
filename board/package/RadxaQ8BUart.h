// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// One late worker owns init, read and write. Poll again later on zero progress.
// Raw octets, including CR, LF and NUL. Supply CRLF explicitly for text lines.
bool radxa_q8b_uart_init(void);
// Resident boot receipt only. Leave the RX sequencer and its FIFO alone.
bool radxa_q8b_uart_init_tx(void);
// Drain up to 64 bytes. RX polling and START_READ share a 500 us budget.
unsigned radxa_q8b_uart_read(uint8_t *bytes, unsigned capacity);
// At most 32 bytes, 4 ms total polling, 1 ms without progress. Advance by the result.
unsigned radxa_q8b_uart_write(const uint8_t *bytes, unsigned length);

// Cached row, including the last error. Returns bytes stored excluding the NUL,
// or zero before init or while another context is copying the snapshot.
unsigned radxa_q8b_uart_status(char *row, unsigned capacity);

#ifdef __cplusplus
}
#endif
