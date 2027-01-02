// SPDX-License-Identifier: BSD-2-Clause-Patent
// One CoreAudio timeline with a selectable physical display sink. The control
// worker owns graph transitions. The PCM thread only submits to the live graph.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include "RadxaQ8BAudioReach.h"
#include "RadxaQ8BDpAudio.h"
#include "RadxaQ8BAudioRing.h"

extern "C" {
#ifdef QCOM_MACOS_BUILD_VIDEO
extern volatile uint32_t vt_host_frames_in, vt_host_frames_out, vt_host_frames_dropped, vt_host_error_stage;
extern volatile int32_t vt_host_error_value;
#endif
int radxa_q8b_audio_service_start(void);
bool radxa_q8b_audio_running(void);
unsigned radxa_q8b_audio_pull(int16_t *, unsigned, uint64_t);
void radxa_q8b_audio_routes(unsigned);
unsigned radxa_q8b_audio_selection(void);
void radxa_q8b_audio_service_status(char *, unsigned);
int radxa_q8b_audio_dma_prepare(void **, uint32_t *);
void radxa_q8b_audio_dma_release(void);
void radxa_q8b_adsp_start(void);
void radxa_q8b_adsp_stop(void);
bool radxa_q8b_adsp_idle(void);
void radxa_q8b_adsp_status(char *, unsigned);
}

namespace {
enum Step : int { Off, Service, Mapping, Dsp, Graph, Port, Display, Prime, Ready, Playing, Stopped };
constexpr unsigned kFrames = SHENG_AUDIO_PERIOD_FRAMES;
constexpr uint64_t kPeriod = uint64_t(kFrames) * (24000000 / SHENG_AUDIO_RATE);
static_assert(kPeriod == 240000 && SHENG_AUDIO_OUT_CHANNELS == 2);
constexpr unsigned kSamples = kFrames * SHENG_AUDIO_OUT_CHANNELS;
static_assert((1u << RADXA_Q8B_DP_HDMI) == RadxaQ8BAudioSourceHDMI);
const int16_t silence[kSamples] = {};
int16_t samples[kSamples];
unsigned primary = RADXA_Q8B_DP_HDMI;
int stage, error;
unsigned periods, audible, resyncs;
bool stopping, finished, pumpFinished;
void *buffer;
uint32_t iova;

bool stopRequested() {
    return __atomic_load_n(&stopping, __ATOMIC_ACQUIRE);
}

void step(Step next) {
    __atomic_store_n(&stage, int(next), __ATOMIC_RELEASE);
}

void fail(int rc) {
    const int at = __atomic_load_n(&stage, __ATOMIC_ACQUIRE);
    __atomic_store_n(&error, rc, __ATOMIC_RELAXED);
    __atomic_store_n(&stage, -at, __ATOMIC_RELEASE);
    radxa_q8b_audio_routes(0);
    IOLog("[q8b-audio] failed step=%d rc=%d\n", at, rc);
}

// The handoff lock covers a pull and its non-waiting WRITE submissions.
// Retire a feed before STOP. Keep all waits for DSP replies outside the lock.
struct Feed {
    unsigned index, connection, queued;
    uint64_t next, blocked;
    bool pending, audible;
    int fault;
};
IOLock handoff;
Feed feed;

unsigned activeOutput() {
    return feed.connection ? 1u << feed.index : 0;
}

void setFeed(unsigned index, unsigned connection) {
    IOLockLock(&handoff);
    if (connection || feed.index == index) {
        feed = {};
        feed.index = index;
        feed.connection = connection;
    }
    IOLockUnlock(&handoff);
}

int feedError() {
    IOLockLock(&handoff);
    const int rc = feed.fault;
    IOLockUnlock(&handoff);
    return rc;
}

// Preserve an unsent period until the DSP accepts it. In particular, a
// full two-period queue must not advance out_consumed every 10 ms.
void pumpPeriod(uint64_t now, bool softwareOnly) {
    if (!softwareOnly && (!feed.connection || feed.fault ||
        feed.connection != radxa_q8b_dp_audio_connection(feed.index))) return;
    if (!feed.next) feed.next = now;
    if (!feed.pending) {
        if (feed.next > now + (softwareOnly ? 0 : kPeriod)) return;
        if (feed.next + kPeriod < now) {
            feed.next = now;
            __atomic_fetch_add(&resyncs, 1u, __ATOMIC_RELAXED);
        }
        feed.audible = radxa_q8b_audio_pull(samples, kFrames, feed.next) != 0;
        feed.next += kPeriod;
        if (softwareOnly) return;
        feed.pending = true;
    }
    int rc = 1;
    if (feed.queued - qcom_macos_reach_completed_port(feed.index) < 2)
        rc = qcom_macos_reach_write_port(feed.index, samples, kFrames);
    if (rc > 0) {
        if (!feed.blocked) feed.blocked = now;
        if (now - feed.blocked > 25 * kPeriod) feed.fault = -ETIMEDOUT;
        return;
    }
    feed.pending = false;
    feed.blocked = 0;
    feed.fault = rc;
    if (rc) return;
    ++feed.queued;
    __atomic_fetch_add(&periods, 1u, __ATOMIC_RELAXED);
    if (feed.audible) __atomic_fetch_add(&audible, 1u, __ATOMIC_RELAXED);
}

void pump(bool softwareOnly = false) {
    while (!stopRequested()) {
        if (!radxa_q8b_audio_running()) {
            IOSleep(5);
            continue;
        }
        IOLockLock(&handoff);
        pumpPeriod(mach_absolute_time(), softwareOnly);
        IOLockUnlock(&handoff);
        IOSleep(1);
    }
}

void pcmWorker(void *, wait_result_t) {
    pump();
    __atomic_store_n(&pumpFinished, true, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

struct Output {
    unsigned connection;
    bool ready;
    uint64_t retryAt, checkAt;
    int failure;
};
Output ports[RADXA_Q8B_DP_OUTPUTS];

// Advertise every qualified sink, including inactive choices in CoreAudio.
void publish(unsigned selected = RADXA_Q8B_DP_HDMI, Step at = Display, int rc = 0) {
    unsigned routes = 0;
    for (unsigned i = 0; i < RADXA_Q8B_DP_OUTPUTS; ++i)
        if (ports[i].ready && ports[i].connection == radxa_q8b_dp_audio_connection(i))
            routes |= 1u << i;
    if (routes) {
        const unsigned active = activeOutput() & routes;
        const unsigned chosen = active ? active : radxa_q8b_audio_output(radxa_q8b_audio_selection(), routes);
        selected = __builtin_ctz(chosen);
        at = active ? Playing : Ready;
        rc = 0;
    }
    __atomic_store_n(&primary, selected, __ATOMIC_RELEASE);
    __atomic_store_n(&error, rc, __ATOMIC_RELAXED);
    __atomic_store_n(&stage, rc ? -int(at) : int(at), __ATOMIC_RELEASE);
    radxa_q8b_audio_routes(routes);
}

int stopPort(unsigned index) {
    setFeed(index, 0);
    const int graphError = qcom_macos_reach_stop_port(index);
    if (graphError) {
        // CLOSE retries an unacknowledged STOP while clocks are still held.
        const int rc = qcom_macos_reach_close_port(index);
        if (rc) IOLog("[q8b-audio] DP%u graph shutdown rc=%d\n", index, rc);
    }
    int displayError = radxa_q8b_dp_audio_stop_port(index);
    if (displayError) {
        IOSleep(1);
        displayError = radxa_q8b_dp_audio_stop_port(index);
    }
    return graphError ? graphError : displayError;
}

int startPort(unsigned index, Step &at) {
    const Output &out = ports[index];
    // Acquire the configured graph before touching the live display clocks.
    at = Graph;
    int rc = qcom_macos_reach_open_port(index, buffer, iova);
    if (rc || stopRequested()) return rc ? rc : -ECANCELED;
    // The board requires the display clock and packetizer at GRAPH_START.
    at = Display;
    rc = radxa_q8b_dp_audio_start_port(index, out.connection);
    if (rc) return rc;
    if (stopRequested() || out.connection != radxa_q8b_dp_audio_connection(index)) return -ECANCELED;
    at = Port;
    return qcom_macos_reach_start_port(index);
}

// A connected display qualifies only after a successful DSP completion.
int probe(unsigned index, Step &at) {
    int rc = startPort(index, at);
    if (rc) return rc;
    at = Prime;
    for (unsigned i = 0; i < 2; ++i) {
        if (ports[index].connection != radxa_q8b_dp_audio_connection(index)) return -ECANCELED;
        rc = qcom_macos_reach_write_port(index, silence, kFrames);
        if (rc < 0) return rc;
        if (rc && !i) return -EAGAIN;
    }
    rc = qcom_macos_reach_wait_port(index, 500);
    return rc ? rc : stopPort(index);
}

void detach(unsigned index) {
    Output &out = ports[index];
    out.ready = false;
    publish();
    const int stopped = stopPort(index);
    const int closed = qcom_macos_reach_close_port(index);
    if (stopped || closed)
        IOLog("[q8b-audio] DP%u detach stop=%d close=%d\n", index, stopped, closed);
    out = {};
}

// A disconnected owner must release LINK even when another route is selected.
unsigned refreshConnections() {
    unsigned candidates = 0;
    for (unsigned i = 0; i < RADXA_Q8B_DP_OUTPUTS; ++i) {
        Output &out = ports[i];
        const unsigned connection = radxa_q8b_dp_audio_connection(i);
        if (connection != out.connection) {
            if (out.connection) detach(i);
            out.connection = connection;
        }
        // A fresh attachment may take over immediately. Retry a failed
        // probe at idle rather than interrupt a working output to test it.
        if (connection && (!out.failure || (!activeOutput() && mach_absolute_time() >= out.retryAt)))
            candidates |= 1u << i;
    }
    return candidates;
}

void updatePort(unsigned index, unsigned selected) {
    Output &out = ports[index];
    const unsigned connection = out.connection;
    if (!connection) return;
    const unsigned bit = 1u << index;
    const bool playing = activeOutput() == bit;
    const bool wanted = selected == bit;
    if (mach_absolute_time() < out.retryAt) return;

    Step at = Dsp;
    int rc = qcom_macos_reach_error_port(index);
    if (rc && !out.ready) return; // The ADSP worker signals channel availability.
    if (!rc && !out.ready) {
        rc = probe(index, at);
        if (!rc && connection == radxa_q8b_dp_audio_connection(index)) {
            out.ready = true;
            out.failure = 0;
            publish();
        }
    }
    if (stopRequested() || connection != radxa_q8b_dp_audio_connection(index)) {
        detach(index);
        return;
    }

    if (!rc && playing) {
        at = Playing;
        rc = feedError();
        if (!rc && wanted && mach_absolute_time() >= out.checkAt) {
            // Revalidate the running link without programming it again.
            at = Display;
            rc = radxa_q8b_dp_audio_start_port(index, connection);
            out.checkAt = mach_absolute_time() + 25 * kPeriod;
        }
    }
    if (!rc && wanted && !playing && radxa_q8b_audio_running()) {
        rc = startPort(index, at);
        if (!rc) {
            out.checkAt = mach_absolute_time() + 25 * kPeriod;
            out.failure = 0;
            setFeed(index, connection);
        }
    } else if (!rc && !wanted && playing) {
        at = Port;
        rc = stopPort(index);
    }
    if (rc) {
        out.ready = false;
        if (out.failure != rc) IOLog("[q8b-audio] DP%u failed step=%d rc=%d\n", index, int(at), rc);
        out.failure = rc;
        publish(index, at, rc);
        const int stopped = stopPort(index);
        // Keep the configured, stopped graphs when waiting for a display.
        if (stopped || at != Display) {
            const int closed = qcom_macos_reach_close_port(index);
            if (stopped || closed)
                IOLog("[q8b-audio] DP%u recovery stop=%d close=%d\n", index, stopped, closed);
        }
        // Avoid a tight loop on an absent HDMI stream or a sink losing sync.
        // A new USB-C connection bypasses this retry interval.
        out.retryAt = mach_absolute_time() + 100 * kPeriod;
    } else if (wanted != playing) {
        publish();
    }
}

void serviceOutputs() {
    const unsigned candidates = refreshConnections();
    const unsigned selected = radxa_q8b_audio_running()
        ? radxa_q8b_audio_output(radxa_q8b_audio_selection(), candidates) : 0;
    // A second DP GRAPH_START can also stall the first running sink.
    // Serialize the complete STOP and START, including silent probes.
    const unsigned active = activeOutput();
    if (active && active != selected) updatePort(__builtin_ctz(active), 0);
    if (selected) {
        updatePort(__builtin_ctz(selected), selected);
        return;
    }
    for (unsigned i = 0; i < RADXA_Q8B_DP_OUTPUTS && !stopRequested(); ++i) {
        if (radxa_q8b_audio_running()) break;
        updatePort(i, 0);
    }
}

void control() {
    radxa_q8b_adsp_start();
    while (!stopRequested()) {
        serviceOutputs();
        IOSleep(5);
    }
    radxa_q8b_audio_routes(0);
    while (!__atomic_load_n(&pumpFinished, __ATOMIC_ACQUIRE)) IOSleep(1);
    for (unsigned i = 0; i < RADXA_Q8B_DP_OUTPUTS; ++i) {
        const int rc = stopPort(i);
        if (rc) IOLog("[q8b-audio] DP%u shutdown rc=%d\n", i, rc);
    }
    const int rc = qcom_macos_reach_shutdown();
    if (rc) IOLog("[q8b-audio] retain DMA after graph shutdown rc=%d\n", rc);
    radxa_q8b_adsp_stop();
    if (!rc && radxa_q8b_adsp_idle()) radxa_q8b_audio_dma_release();
}

void worker(void *, wait_result_t) {
    IOLockInlineInit(&handoff);
    thread_t thread = nullptr;
    if (buffer) {
        step(Dsp);
        int rc = qcom_macos_reach_register();
        if (!rc && kernel_thread_start(pcmWorker, nullptr, &thread) != KERN_SUCCESS) rc = -ENOMEM;
        if (rc) {
            fail(rc);
            radxa_q8b_audio_dma_release();
        }
    }
    if (thread) {
        thread_deallocate(thread);
        control();
    } else {
        pump(true); // Maintain the software timeline when hardware setup failed.
    }
    IOLockInlineDestroy(&handoff);
    step(Stopped);
    __atomic_store_n(&finished, true, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}
} // namespace

extern "C" void radxa_q8b_audio_init() {
#ifndef QCOM_MACOS_DISPLAY_AUDIO
    unsigned enable = 0;
    if (!PE_parse_boot_argn("q8b-audio", &enable, sizeof enable) || enable != 1) return;
#endif
    int expected = Off;
    if (!__atomic_compare_exchange_n(&stage, &expected, int(Service), false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
#ifdef QCOM_MACOS_DISPLAY_AUDIO
    IOLog("RadxaQ8B display audio DP0/DP1/HDMI\n");
#endif
    IOLog("Q8B-HDMI-AUDIO-1\n");
    int rc = radxa_q8b_audio_service_start();
    if (rc) {
        fail(rc);
        return;
    }
    step(Mapping);
    rc = radxa_q8b_audio_dma_prepare(&buffer, &iova);
    if (rc) fail(rc);
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, nullptr, &thread) != KERN_SUCCESS) {
        if (buffer) radxa_q8b_audio_dma_release();
        fail(-ENOMEM);
        __atomic_store_n(&finished, true, __ATOMIC_RELEASE);
        return;
    }
    thread_deallocate(thread);
}

extern "C" void radxa_q8b_audio_shutdown() {
    int current = __atomic_load_n(&stage, __ATOMIC_ACQUIRE);
    if (current == Off || current == -Service) return;
    __atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
    for (unsigned n = 0; n < 1600 && !__atomic_load_n(&finished, __ATOMIC_ACQUIRE); ++n) IOSleep(5);
}

extern "C" bool radxa_q8b_audio_status(char *row, unsigned cap) {
    const int current = __atomic_load_n(&stage, __ATOMIC_ACQUIRE);
    if (current == Off) return false;
    char service[112] = {}, dsp[128] = {}, graph[160] = {}, display[192] = {};
    radxa_q8b_audio_service_status(service, sizeof service);
    radxa_q8b_adsp_status(dsp, sizeof dsp);
    const unsigned index = __atomic_load_n(&primary, __ATOMIC_ACQUIRE);
    qcom_macos_reach_status_port(index, graph, sizeof graph);
    radxa_q8b_dp_audio_status_port(index, display, sizeof display);
    const int n = snprintf(row, cap, "[q8b-audio] step=%d rc=%d hal=%s adsp=%s graph=%s pcm=%u/%u/%u "
        "vtio=%u/%u/%u/%u/%d %s port=%u played=%u/%u/%u",
        current, __atomic_load_n(&error, __ATOMIC_RELAXED), service, dsp, graph,
        __atomic_load_n(&periods, __ATOMIC_RELAXED), __atomic_load_n(&audible, __ATOMIC_RELAXED),
        __atomic_load_n(&resyncs, __ATOMIC_RELAXED),
#ifdef QCOM_MACOS_BUILD_VIDEO
        vt_host_frames_in, vt_host_frames_out, vt_host_frames_dropped, vt_host_error_stage, vt_host_error_value,
#else
        0u, 0u, 0u, 0u, 0,
#endif
        display, index, qcom_macos_reach_played_port(0), qcom_macos_reach_played_port(1),
        qcom_macos_reach_played_port(RADXA_Q8B_DP_HDMI));
    return n > 0 && unsigned(n) < cap;
}
