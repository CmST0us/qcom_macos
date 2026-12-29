// SPDX-License-Identifier: MIT
#ifndef Q8B_BTUSB_INTERNAL_H
#define Q8B_BTUSB_INTERNAL_H

#include "q8b_btusb.h"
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

static inline uint64_t now_ms(struct q8b_btusb *bt)
{
    return bt->io.now_ms(bt->io.context);
}

static inline bool cancelled(struct q8b_btusb *bt)
{
    return bt->cancel && *bt->cancel;
}

int q8b_btusb_until(struct q8b_btusb *bt, uint8_t event[Q8B_BTUSB_EVENT], uint64_t deadline);
int q8b_btusb_complete(struct q8b_btusb *bt, uint16_t opcode, const uint8_t *params,
                        uint8_t length, uint8_t *reply, uint8_t expected);
int q8b_btusb_resume_hci(struct q8b_btusb *bt, struct q8b_btusb_setup *setup);
int q8b_btusb_check_version(struct q8b_btusb *bt, const struct q8b_btusb_version *version,
                             bool legacy, int *control_rc);

#endif
