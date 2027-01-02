// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// Start only after PCIe4 clock setup. Each worker owns a separate root port.
void radxa_q8b_lan_start();
void radxa_q8b_lan_shutdown();
extern "C" unsigned radxa_q8b_lan_status(char *out, unsigned capacity);
extern "C" unsigned radxa_q8b_lan_stop_status(char *out, unsigned capacity);
