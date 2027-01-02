// SPDX-License-Identifier: GPL-2.0-or-later
// Included by the Q8B Metal client. All list operations hold xr_mu.
#pragma once

enum { QCOM_MACOS_MAX_INFLIGHT = 3 };
static struct xh *xr_inflight;
static pthread_cond_t xr_retired = PTHREAD_COND_INITIALIZER;

#ifdef QCOM_MACOS_RENDER_HOST_TEST
unsigned long xm2v_qcom_macos_peak_inflight, xm2v_qcom_macos_throttles;
#endif

static void xr_request_status(struct xh *cb);

static void xr_retire(struct xh *cb) {
    struct xh **link = &xr_inflight;
    while (*link && *link != cb) link = &(*link)->next_inflight;
    if (!*link) return;
    *link = cb->next_inflight;
    cb->next_inflight = NULL;
    pthread_cond_broadcast(&xr_retired);
}

// Track submitted work, not handles the caller may still be encoding.
// A queue's serial survives reuse of both its address and its protocol ID.
static unsigned xr_queue_depth(uint64_t serial, struct xh **oldest) {
    unsigned count = 0;
    for (struct xh *cb = xr_inflight; cb; cb = cb->next_inflight) {
        if (cb->queue_serial != serial) continue;
        // An event may need a later CPU signal. Let its producer run.
        if (cb->waits_for_event) return 0;
        *oldest = cb;
        ++count;
    }
    return count;
}

static bool xr_queue_room(uint64_t serial) {
    // Completion callbacks normally wake us. A client can also submit
    // buffers with no handlers and never call waitUntilCompleted.
    const struct timespec interval = { .tv_nsec = 20 * 1000 * 1000 };
    while (!xr_dead) {
        struct xh *oldest = NULL;
        if (xr_queue_depth(serial, &oldest) < QCOM_MACOS_MAX_INFLIGHT) return true;
#ifdef QCOM_MACOS_RENDER_HOST_TEST
        __atomic_fetch_add(&xm2v_qcom_macos_throttles, 1, __ATOMIC_RELAXED);
#endif
        if (!oldest->waiters && !oldest->asked) {
            xr_request_status(oldest);
            xr_flush();
        }
        // Release the stream so responses, other queues and event signals
        // can make progress. Re-find every handle after waking.
        pthread_cond_timedwait_relative_np(&xr_retired, &xr_mu, &interval);
    }
    return false;
}

static void xr_submit(struct xh *cb) {
    cb->next_inflight = xr_inflight;
    xr_inflight = cb;
#ifdef QCOM_MACOS_RENDER_HOST_TEST
    struct xh *oldest = NULL;
    unsigned depth = xr_queue_depth(cb->queue_serial, &oldest);
    if (depth > __atomic_load_n(&xm2v_qcom_macos_peak_inflight, __ATOMIC_RELAXED))
        __atomic_store_n(&xm2v_qcom_macos_peak_inflight, depth, __ATOMIC_RELAXED);
#endif
}
