// SPDX-License-Identifier: BSD-2-Clause-Patent
// CoreAudio writes ahead on a fixed 24 MHz timeline. A single worker owns
// the AudioReach graphs and DP audio packets, including stop and teardown.
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include "RadxaQ8BAudioReach.h"
#include "RadxaQ8BDpAudio.h"
#include "ShengAudioAbi.h"

extern "C" {
extern volatile uint32_t vt_host_frames_in, vt_host_frames_out, vt_host_frames_dropped, vt_host_error_stage;
extern volatile int32_t vt_host_error_value;
int radxa_q8b_audio_service_start(void);
bool radxa_q8b_audio_running(void);
unsigned radxa_q8b_audio_pull(int16_t *, unsigned, uint64_t);
void radxa_q8b_audio_online(bool);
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
int16_t samples[kFrames * SHENG_AUDIO_OUT_CHANNELS];
int stage, error;
unsigned periods, audible, resyncs;
bool stopping, finished;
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
    radxa_q8b_audio_online(false);
    IOLog("[q8b-audio] failed step=%d rc=%d\n", at, rc);
}

int startPort() {
    // LPASS requires the display clock and packetizer at GRAPH_START.
    // Both probe and playback unwind in reverse order through stopPort().
    step(Display);
    int rc = radxa_q8b_dp_audio_start();
    if (rc) return rc;
    step(Port);
    return qcom_macos_reach_start();
}

int stopPort(int playbackError) {
    const int graphError = qcom_macos_reach_stop();
    int displayError = radxa_q8b_dp_audio_stop();
    if (displayError) {
        IOSleep(1);
        displayError = radxa_q8b_dp_audio_stop();
    }
    if (playbackError) return playbackError;
    return graphError ? graphError : displayError;
}

// Only a successful DSP completion with the DP packetizer enabled qualifies
// the physical output. Until then the commissioning HAL identifies as a test clock.
int probe() {
    int rc = qcom_macos_reach_register();
    if (rc) return rc;
    radxa_q8b_adsp_start();
    step(Graph);
    rc = qcom_macos_reach_init(buffer, iova);
    if (rc || stopRequested()) return rc ? rc : -ECANCELED;
    rc = startPort();
    if (!rc) {
        step(Prime);
        bzero(samples, sizeof(samples));
        for (unsigned i = 0; i < 2; ++i) {
            rc = qcom_macos_reach_write(samples, kFrames);
            if (rc) break;
        }
        if (rc >= 0) rc = qcom_macos_reach_wait_done(500);
    }
    rc = stopPort(rc);
    if (!rc) {
        step(Ready);
        radxa_q8b_audio_online(true);
    }
    return rc;
}

// Keep at most two periods ahead. If the client disappears, the next start
// resumes on the current host time, never the last queued period.
int pump(bool hardware) {
    uint64_t next = mach_absolute_time();
    uint64_t blocked = 0;
    unsigned queued = 0;
    bool pending = false;
    unsigned count = 0;
    while (!stopRequested() && radxa_q8b_audio_running()) {
        const uint64_t now = mach_absolute_time();
        if (hardware && queued - qcom_macos_reach_completed() >= 2) {
            if (!blocked) blocked = now;
            if (now - blocked > 25 * kPeriod) return -ETIMEDOUT;
            IOSleep(1);
            continue;
        }
        if (next > now + (hardware ? kPeriod : 0)) {
            IOSleep(1);
            continue;
        }
        if (!pending) {
            if (next + kPeriod < now) {
                next = now;
                __atomic_fetch_add(&resyncs, 1u, __ATOMIC_RELAXED);
            }
            count = radxa_q8b_audio_pull(samples, kFrames, next);
            pending = true;
        }
        if (hardware) {
            const int rc = qcom_macos_reach_write(samples, kFrames);
            if (rc < 0) return rc;
            if (rc > 0) {
                if (!blocked) blocked = now;
                if (now - blocked > 25 * kPeriod) return -ETIMEDOUT;
                IOSleep(1);
                continue;
            }
            ++queued;
            __atomic_fetch_add(&periods, 1u, __ATOMIC_RELAXED);
            if (count) __atomic_fetch_add(&audible, 1u, __ATOMIC_RELAXED);
        }
        pending = false;
        blocked = 0;
        next += kPeriod;
    }
    return 0;
}

void worker(void *, wait_result_t) {
    bool hardware = false;
    if (buffer) {
        step(Dsp);
        int rc = probe();
        if (rc) fail(rc);
        else hardware = true;
    }
    while (!stopRequested()) {
        if (!radxa_q8b_audio_running()) {
            IOSleep(5);
            continue;
        }
        int rc = 0;
        if (hardware) {
            rc = startPort();
            if (!rc) step(Playing);
        }
        if (!rc) rc = pump(hardware);
        if (hardware) {
            rc = stopPort(rc);
            if (rc) {
                fail(rc);
                hardware = false;
            } else step(Ready);
        }
    }
    radxa_q8b_audio_online(false);
    if (buffer) {
        int rc = qcom_macos_reach_shutdown();
        radxa_q8b_adsp_stop();
        if (!rc && radxa_q8b_adsp_idle()) radxa_q8b_audio_dma_release();
    }
    step(Stopped);
    __atomic_store_n(&finished, true, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}
} // namespace

extern "C" void radxa_q8b_audio_init() {
    unsigned enable = 0, diagnostic = 0, nvme = 0;
    if (!PE_parse_boot_argn("q8b-audio", &enable, sizeof enable) || enable != 1 ||
        !PE_parse_boot_argn("q8b-commission", &diagnostic, sizeof diagnostic) || diagnostic != 1 ||
        !PE_parse_boot_argn("q8b-nvme", &nvme, sizeof nvme) || nvme != 1) return;
    step(Service);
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
    qcom_macos_reach_status(graph, sizeof graph);
    radxa_q8b_dp_audio_status(display, sizeof display);
    const int n = snprintf(row, cap, "[q8b-audio] step=%d rc=%d hal=%s adsp=%s graph=%s pcm=%u/%u/%u "
        "vtio=%u/%u/%u/%u/%d %s",
        current, __atomic_load_n(&error, __ATOMIC_RELAXED), service, dsp, graph,
        __atomic_load_n(&periods, __ATOMIC_RELAXED), __atomic_load_n(&audible, __ATOMIC_RELAXED),
        __atomic_load_n(&resyncs, __ATOMIC_RELAXED), vt_host_frames_in, vt_host_frames_out,
        vt_host_frames_dropped, vt_host_error_stage, vt_host_error_value, display);
    return n > 0 && unsigned(n) < cap;
}
