// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

class IOService;
struct Q8BAdrenoCp;

struct Q8BGpuClients {
    uint32_t opens, closes, submit, done, failed, method, result;
    uint32_t probePid, probeSubmit, probeDone, compositor, compositeDone, appDone;
};

bool q8b_gpu_publish(Q8BAdrenoCp &cp, unsigned mode, unsigned bits);
bool q8b_gpu_healthy();
bool q8b_gpu_native();
void q8b_gpu_clients(Q8BGpuClients &stats);
void q8b_gpu_client_probe(int pid, bool started);
extern "C" void q8b_gpu_point(unsigned point);
extern "C" void q8b_gpu_request_uart();
