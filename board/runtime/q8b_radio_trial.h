// SPDX-License-Identifier: MIT
#pragma once
#include <stdbool.h>
#include <string.h>

// The caller has already checked the RAM session and its deadline.
struct q8b_radio_options {
    bool system_bt, wlan, wmt_only, h4, auto_usb, lan, commissioning;
};

static inline bool q8b_radio_args(char *args, struct q8b_radio_options *options)
{
    bool radio = false, usb = false;
    struct q8b_radio_options selected = {0};
    char *value;
    while ((value = strsep(&args, " \t\r\n"))) {
        const char *key = strsep(&value, "=");
        if (!strcmp(key, "q8s")) return false;
        if (!strcmp(key, "q8b-radio")) {
            if (radio || !value || strcmp(value, "1")) return false;
            radio = true;
        } else if (!strcmp(key, "q8b-usb")) {
            if (usb || !value || strcmp(value, "1")) return false;
            usb = true;
        } else if (!strcmp(key, "bt-transport-override")) {
            if (selected.system_bt || !value || (strcmp(value, "0") && strcmp(value, "1"))) return false;
            selected.system_bt = true;
            selected.h4 = !strcmp(value, "1");
        } else if (!strcmp(key, "q8b-wmt")) {
            if (selected.wmt_only || !value || strcmp(value, "1")) return false;
            selected.wmt_only = true;
        } else if (!strcmp(key, "q8b-wlan")) {
            if (selected.wlan || !value || strcmp(value, "1")) return false;
            selected.wlan = true;
        } else if (!strcmp(key, "q8b-lan")) {
            if (selected.lan || !value || strcmp(value, "1")) return false;
            selected.lan = true;
        } else if (!strcmp(key, "q8b-commission")) {
            if (selected.commissioning || !value || strcmp(value, "1")) return false;
            selected.commissioning = true;
        }
    }
    if (!radio || !usb) return false;
    if (selected.wmt_only && selected.h4) return false;
    if (selected.wmt_only && !selected.system_bt) {
        selected.auto_usb = true;
        selected.system_bt = true;
    }
    *options = selected;
    return true;
}
