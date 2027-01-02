// SPDX-License-Identifier: MIT
#ifndef QCOM_MACOS_BT_H4_H
#define QCOM_MACOS_BT_H4_H

#include "qcom_macos_btusb.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Borrow an initialized controller and a fresh O_RDWR | O_NONBLOCK character
 * device exclusively for one session. The caller owns and closes the fd.
 * Discard pending USB input through the first idle interval before the
 * first host transfer. The controller must be quiescent at handoff.
 * Zero duration runs indefinitely. A clean time limit returns 0, cancellation
 * via bt->cancel returns -ECANCELED, a peer hangup returns -EPIPE, and a
 * stalled/unfinished transfer returns -ETIMEDOUT. Other errors are -errno. */
int qcom_macos_bt_h4_run(struct qcom_macos_btusb *bt, int fd, unsigned duration_ms);

#ifdef __cplusplus
}
#endif
#endif
