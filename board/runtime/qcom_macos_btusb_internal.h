// SPDX-License-Identifier: MIT
#ifndef QCOM_MACOS_BTUSB_INTERNAL_H
#define QCOM_MACOS_BTUSB_INTERNAL_H

#include "qcom_macos_btusb.h"
#include <errno.h>
#include <string.h>

static inline uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static inline void put_le16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static inline uint64_t now_ms(struct qcom_macos_btusb *bt)
{
    return bt->io.now_ms(bt->io.context);
}

static inline bool cancelled(struct qcom_macos_btusb *bt)
{
    return bt->cancel && *bt->cancel;
}

int qcom_macos_btusb_until(struct qcom_macos_btusb *bt, uint8_t event[QCOM_MACOS_BTUSB_EVENT], uint64_t deadline);
int qcom_macos_btusb_complete(struct qcom_macos_btusb *bt, uint16_t opcode, const uint8_t *params,
                        uint8_t length, uint8_t *reply, uint8_t expected);
int qcom_macos_btusb_resume_hci(struct qcom_macos_btusb *bt, struct qcom_macos_btusb_setup *setup);
int qcom_macos_btusb_check_version(struct qcom_macos_btusb *bt, const struct qcom_macos_btusb_version *version,
                             bool legacy, int *control_rc);

#endif
