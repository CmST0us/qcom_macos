// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

class IOService;
struct RadxaQ8BAdrenoCp;

struct RadxaQ8BGpuClients {
    uint32_t opens, closes, submit, done, failed, method, result;
    uint32_t probePid, probeSubmit, probeDone, compositor, compositeDone, appDone;
};

bool radxa_q8b_gpu_publish(RadxaQ8BAdrenoCp &cp, unsigned mode, unsigned bits);
bool radxa_q8b_gpu_healthy();
bool radxa_q8b_gpu_native();
void radxa_q8b_gpu_clients(RadxaQ8BGpuClients &stats);
void radxa_q8b_gpu_client_probe(int pid, bool started);
extern "C" void radxa_q8b_gpu_point(unsigned point);
extern "C" void radxa_q8b_gpu_request_uart();
