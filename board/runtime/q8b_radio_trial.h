// SPDX-License-Identifier: MIT
#pragma once
#include <stdbool.h>
#include <string.h>

#ifndef Q8B_H4_RELAY_ONLY
#define Q8B_H4_RELAY_ONLY 0
#endif

#ifdef __APPLE__
#include <sys/sysctl.h>
#if !Q8B_H4_RELAY_ONLY
#include "q8b_login_trial.h"
#endif
#endif

struct q8b_radio_options {
    bool system_bt, wlan, wmt_only, h4, auto_usb, lan, commissioning;
    bool resident;
    unsigned seconds;
};

static inline bool q8b_radio_flag(bool *flag, const char *value)
{
    if (*flag || !value || strcmp(value, "1")) return false;
    *flag = true;
    return true;
}

static inline bool q8b_radio_args(char *args, struct q8b_radio_options *options)
{
    bool radio = false, usb = false, network_valid = true;
    bool timed = false;
    struct q8b_radio_options selected = {0};
    char *value;
    while ((value = strsep(&args, " \t\r\n"))) {
        const char *key = strsep(&value, "=");
        if (!strcmp(key, "q8s")) return false;
        if (!strcmp(key, "q8b-ram") || !strcmp(key, "autoreset")) {
            timed = true;
        } else if (!strcmp(key, "q8b-usb")) {
            if (!q8b_radio_flag(&usb, value)) return false;
        } else if (!strcmp(key, "bt-transport-override")) {
            if (selected.system_bt || !value || (strcmp(value, "0") && strcmp(value, "1"))) return false;
            selected.system_bt = true;
            selected.h4 = !strcmp(value, "1");
        } else if (!strcmp(key, "q8b-wmt")) {
            if (!q8b_radio_flag(&selected.wmt_only, value)) return false;
        } else if (!strcmp(key, "q8b-radio")) {
            network_valid &= q8b_radio_flag(&radio, value);
        } else if (!strcmp(key, "q8b-wlan")) {
            network_valid &= q8b_radio_flag(&selected.wlan, value);
        } else if (!strcmp(key, "q8b-lan")) {
            network_valid &= q8b_radio_flag(&selected.lan, value);
        } else if (!strcmp(key, "q8b-commission")) {
            network_valid &= q8b_radio_flag(&selected.commissioning, value);
        }
    }
    if (!usb || (selected.wmt_only && selected.h4)) return false;
    selected.resident = !timed;
    // Only the diagnostic workers use the network selectors. USB H4 can
    // operate even when no PCIe network controller is enabled.
    if (!radio || !network_valid) {
        if (!selected.resident || !selected.h4) return false;
        selected.commissioning = false;
    }
    if (selected.wmt_only && !selected.system_bt) {
        selected.auto_usb = true;
        selected.system_bt = true;
    }
    *options = selected;
    return true;
}

#ifdef __APPLE__
// The mount task and its child must agree on the transport and lifetime.
static inline bool q8b_radio_boot(struct q8b_radio_options *options)
{
    char args[2048];
    size_t size = sizeof args;
    if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) || !size || size > sizeof args ||
        strnlen(args, size) != size - 1 || !q8b_radio_args(args, options))
        return false;
#if Q8B_H4_RELAY_ONLY
    return options->resident && options->h4;
#else
    if (options->resident) return options->h4 || options->commissioning;

    enum q8b_login_volume volume;
    options->seconds = q8b_login_trial_options(&volume);
    return options->seconds && volume != Q8B_RESUME_UFS;
#endif
}
#endif
