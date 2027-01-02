// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <kern/clock.h>
#include <sys/systm.h>

// A multi-line TCP diagnostic may leave the current printk line open.
// Record an independent uptime timestamp and a whole event in one call,
// matching the signed helper's records in BootDiagExport.c.
static inline void qcom_macos_network_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
static inline void qcom_macos_network_log(const char *format, ...) {
    char line[256];
    va_list args;
    va_start(args, format);
    const int length = vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (length <= 0 || unsigned(length) >= sizeof line) return;
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    printf("\n[%5llu.%06u]: %s", (unsigned long long)(ns / 1000000000), unsigned(ns / 1000 % 1000000), line);
}
