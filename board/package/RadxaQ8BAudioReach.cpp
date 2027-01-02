// SPDX-License-Identifier: BSD-2-Clause-Patent
// Armbian qcom/sc8280xp/SC8280XP-Radxa-Dragon-Q8B-tplg.bin
// SHA-256 737787a3b6a52ff9b66e1f5208e98c6491180130ffbff4a770c40cca34f63ee6
// MultiMedia4 (3) -> DISPLAY_PORT_RX_2 (130). Wire layout and order follow
// Linux sound/soc/qcom/qdsp6/{topology,audioreach,q6apm,q6apm-dai,q6apm-lpass-dais}.c.
#include "RadxaQ8BAudioReach.h"
#include "ShengAdsp.h"
#include "ShengAudioOob.h"
#include "ShengAudioStream.h"
#ifndef RADXA_Q8B_AUDIO_REACH_TEST
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include <sys/systm.h>
#endif

namespace {
constexpr uint32_t kPage = 16384, kBytes = 4 * kPage;
constexpr uint32_t kRate = 48000, kFrames = 480, kPeriod = kFrames * 2 * sizeof(int16_t);
constexpr uint32_t kPort = 0x2001, kStream = 0x4004, kDevice = 0x4014;
constexpr uint32_t kWriter = 0x6030, kDecoder = 0x6031, kConverter = 0x6032;
constexpr uint32_t kVolume = 0x6033, kMfc = 0x6034, kStreamLog = 0x6035;
constexpr uint32_t kDeviceLog = 0x6140, kSink = 0x6141;
// q6apm-dai uses SID_MASK_DEFAULT (0xf) for the address tag. The SMMU
// still matches the complete SID. No carries into the tag are permitted.
constexpr uint64_t kTag = uint64_t(0xc01 & 0xf) << 32;
static_assert(AR_STREAM_SLOTS * kPeriod <= kPage);
static_assert(GPR_MAX_PACKET <= SHENG_ADSP_MAX_MESSAGE);

// Each OPEN has one subgraph and one container. Parameter lengths include
// the 8-byte padding used by q6apm. All fields are little-endian on arm64e.
struct Module { uint32_t id, instance; };
struct Ports { uint32_t instance, count, property, bytes, inputs, outputs; };
struct Edge { uint32_t source, output, sink, input; };

template<unsigned N, unsigned L>
struct Open {
    uint32_t subgraph[16], container[20], list[8];
    Module modules[N];
    uint32_t properties[5];
    Ports ports[N];
    uint32_t portPad, connections[5];
    Edge edges[L];
    uint32_t edgePad;
};

template<unsigned N, unsigned L>
constexpr Open<N, L> graph(uint32_t sg, uint32_t direction, uint32_t capability,
                           const Module (&modules)[N], const Edge (&edges)[L]) {
    Open<N, L> p = {
        {AR_APM_IID, 0x08001001, 48, 0, 1, sg, 3, 0x0800100e, 4, 2,
         0x0800100f, 4, direction, 0x08001010, 4, 1},
        {AR_APM_IID, 0x08001000, 64, 0, 1, sg, 4, 0x08001011, 8, 1, capability,
         0x08001012, 4, 1, 0x08001013, 4, 8192, 0x08001014, 4, GPR_DOMAIN_ADSP},
        {AR_APM_IID, 0x08001002, 16 + 8 * N, 0, 1, sg, sg, N}, {},
        {AR_APM_IID, 0x08001003, 8 + 24 * N, 0, N}, {}, 0,
        {AR_APM_IID, 0x08001004, 8 + 16 * L, 0, L}, {}, 0
    };
    for (unsigned i = 0; i < N; ++i) {
        const auto id = modules[i].instance;
        p.modules[i] = modules[i];
        p.ports[i] = {id, 1, 0x08001015, 8, id == kWriter ? 0u : 1u, id == kSink ? 0u : 1u};
    }
    for (unsigned i = 0; i < L; ++i) p.edges[i] = edges[i];
    return p;
}

constexpr Module kPlaybackModules[] = {
    {AR_MOD_WR_SHMEM, kWriter}, {AR_MOD_PCM_DEC, kDecoder}, {AR_MOD_PCM_CNV, kConverter},
    {0x0700101b, kVolume}, {0x07001015, kMfc}, {0x0700101a, kStreamLog}
};
constexpr Edge kPlaybackLinks[] = {
    {kWriter, 1, kDecoder, 2}, {kDecoder, 1, kConverter, 2}, {kConverter, 1, kVolume, 2},
    {kVolume, 1, kMfc, 2}, {kMfc, 1, kStreamLog, 2}
};
// The mixer adds the cross-graph connection to the destination's OPEN.
constexpr Module kDpModules[] = {{0x0700101a, kDeviceLog}, {0x07001069, kSink}};
constexpr Edge kDpLinks[] = {{kStreamLog, 1, kDeviceLog, 2}, {kDeviceLog, 1, kSink, 2}};
constexpr auto kPlayback = graph(kStream, 2, 2, kPlaybackModules, kPlaybackLinks);
constexpr auto kDp = graph(kDevice, 1, 3, kDpModules, kDpLinks);
static_assert(sizeof(kPlayback) == 496 && sizeof(kDp) == 320);

enum Stage : int {
    Register = 1, Link, Framework, Map, OpenStream, OpenDevice, DeviceFormat,
    PcmFormat, StreamFormat, WriterFormat, Ready, Prepare, Start, Playing,
    Write, FirstDone, Stop, Close, Unmap, Closed
};
struct Status {
    int stage, rc;
    uint32_t dsp, queued, completed;
};

// Only the owner thread issues commands and touches DMA. The ADSP thread
// may respond before sheng_adsp_send returns. Never send or sleep with the
// lock held. The lock and channel have the same lifetime as the ADSP client.
IOSimpleLock lock;
bool lockReady;
struct Guard {
    Guard() { IOSimpleLockLock(&lock); }
    ~Guard() { IOSimpleLockUnlock(&lock); }
};
struct {
    bool up, answered;
    unsigned generation;
    GprCommand expected;
    uint32_t status, value;
    ArStream stream;
    int fault;
    Status diag;
} rx;

ShengAdspChannel *channel;
uint32_t token;
struct {
    unsigned generation;
    uint8_t *dma;
    uint64_t base;
    uint32_t handle;
    bool streamOpen, deviceOpen, ready, started, uncertain;
} route;

uint64_t deadline(unsigned ms) {
    uint64_t end;
    clock_interval_to_deadline(ms, NSEC_PER_MSEC, &end);
    return end;
}

void barrier() {
#ifdef RADXA_Q8B_AUDIO_REACH_TEST
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#else
    asm volatile("dsb sy" ::: "memory");
#endif
}

void stage(Stage step) {
    Guard guard;
    if (!rx.diag.rc) rx.diag.stage = step;
}

int fail(Stage step, int rc, uint32_t dsp = 0) {
    Guard guard;
    rx.diag.stage = -int(step);
    rx.diag.rc = rc;
    rx.diag.dsp = dsp;
    return rc;
}

void state(void *, int up) {
    Guard guard;
    rx.up = up != 0;
    if (!up) {
        ++rx.generation;
        rx.fault = -ENOTCONN;
        if (rx.diag.stage == Playing || rx.diag.stage == Ready)
            rx.diag = {-Link, rx.fault, 0, rx.diag.queued, rx.diag.completed};
        ar_stream_retire(&rx.stream);
    }
}

void receive(void *, const uint8_t *data, uint32_t length) {
    ArAnswer a;
    if (ar_parse(data, length, &a) <= ArUnknown) return;
    Guard guard;
    if (!rx.up) return;
    if (a.kind == ArWriteDone || (a.kind == ArBasicResult && a.result_opcode == AR_OP_WRITE)) {
        uint32_t slot;
        int result = ar_stream_error(&rx.stream, &a) ? -1 : 0;
        // WRITE_DONE_V2 includes all four metadata words even for PCM.
        if (a.kind == ArWriteDone && a.payload_bytes == 32)
            result = ar_stream_complete(&rx.stream, &a, &slot);
        if (result > 0) ++rx.diag.completed;
        if (result < 0) {
            rx.fault = -EIO;
            rx.diag.stage = -Write;
            rx.diag.rc = rx.fault;
            rx.diag.dsp = a.status;
        }
        return;
    }
    if (rx.answered || !ar_answer_matches(&rx.expected, &a)) return;
    if (a.kind == ArBasicResult) {
        // A basic success alone supplies neither a handle nor SPF state.
        if (!a.status && rx.expected.expected_opcode != GPR_OP_BASIC_RESULT) return;
        rx.status = a.status;
    } else {
        if (a.payload_bytes != 4 || (a.kind != ArFrameworkState && a.kind != ArMapped)) return;
        rx.value = a.kind == ArMapped ? a.handle : a.status;
    }
    rx.answered = true;
}

uint32_t nextToken() {
    // Never allow a late completion to acquire a new identity after restart.
    return token == UINT32_MAX ? 0 : ++token;
}

uint8_t packet[GPR_MAX_PACKET];
int command(Stage step, uint32_t bytes, uint32_t expected = GPR_OP_BASIC_RESULT,
            uint32_t *value = nullptr, unsigned timeout = 1000) {
    stage(step);
    GprCommand request;
    if (gpr_command_init(&request, packet, bytes, expected) != GprOk || !request.token)
        return fail(step, -EINVAL);
    {
        Guard guard;
        rx.expected = request;
        rx.answered = false;
        rx.status = rx.value = 0;
    }
    const auto end = deadline(timeout);
    bool sent = false;
    int rc = -ETIMEDOUT;
    uint32_t status = 0;
    for (;;) {
        {
            Guard guard;
            if (!rx.up || rx.generation != route.generation) {
                rc = -ENOTCONN;
                break;
            }
            if (sent && rx.answered) {
                status = rx.status;
                if (value) *value = rx.value;
                rc = status ? -EIO : 0;
                break;
            }
        }
        if (mach_absolute_time() >= end) break;
        if (!sent) {
            const int result = sheng_adsp_send(channel, packet, bytes);
            if (!result) {
                sent = true;
                continue;
            }
            if (result != -1) {
                rc = -EINVAL;
                break;
            }
        }
        IOSleep(1);
    }
    // Without a terminal MAP or out-of-band OPEN response, the DSP may
    // still own the region. Never overwrite or release it on a local timeout.
    if (sent && rc && !status && (step == Map || step == OpenStream || step == OpenDevice))
        route.uncertain = true;
    return rc ? fail(step, rc, status) : 0;
}

int connect() {
    stage(Link);
    const auto end = deadline(6000);
    for (;;) {
        {
            Guard guard;
            if (rx.up) {
                route.generation = rx.generation;
                rx.fault = 0;
                break;
            }
        }
        if (mach_absolute_time() >= end) return fail(Link, -ETIMEDOUT);
        IOSleep(5);
    }
    const auto readyBy = deadline(3000);
    do {
        GprPacket query = {};
        query.src_domain = GPR_DOMAIN_APPS;
        query.dst_domain = GPR_DOMAIN_ADSP;
        query.src_port = query.dst_port = GPR_PORT_APM;
        query.token = nextToken();
        query.opcode = GPR_OP_APM_GET_SPF_STATE;
        const uint32_t emptyHeader[4] = {};
        uint32_t ready = 0;
        const auto bytes = gpr_encode(packet, sizeof packet, &query, emptyHeader, sizeof emptyHeader);
        const int rc = command(Framework, bytes, GPR_OP_APM_SPF_STATE, &ready, 300);
        if (rc == -ENOTCONN || rc == -EINVAL) return rc;
        if (!rc && ready == 1) {
            Guard guard;
            rx.diag = {Framework, 0, 0, 0, 0};
            return 0;
        }
        if (rc && mach_absolute_time() >= readyBy) return rc;
        IOSleep(50);
    } while (mach_absolute_time() < readyBy);
    return fail(Framework, -ETIMEDOUT);
}

int openGraph(Stage step, const void *graphData, uint32_t size, bool &opened) {
    // The 536-byte in-band FE request exceeds the 512-byte GPR codec limit.
    // Keep the entire second page exclusive until the basic result arrives.
    const auto *input = static_cast<const uint8_t *>(graphData);
    auto *scratch = route.dma + kPage;
    memcpy(scratch, input, size);
    barrier();
    const auto n = ar_oob_command(packet, sizeof packet, GPR_PORT_APM, nextToken(), AR_OP_GRAPH_OPEN,
                                  route.base + kPage, route.handle, size);
    int rc = command(step, n);
    if (rc) return rc;
    opened = true;
    barrier();
    return ar_oob_response(input, scratch, size) ? 0 : fail(step, -EPROTO);
}

template<typename T>
ArParam param(uint32_t instance, uint32_t id, const T &body) {
    return {instance, id, sizeof(T), reinterpret_cast<const uint8_t *>(&body)};
}

template<unsigned N>
int configure(Stage step, const ArParam (&params)[N], uint32_t target = GPR_PORT_APM) {
    const auto port = target == GPR_PORT_APM ? GPR_PORT_APM : kPort;
    return command(step, ar_set_cfg(packet, sizeof packet, port, nextToken(), target, params, N));
}

int formats() {
    constexpr uint32_t enable = 1;
    constexpr uint32_t deviceLog[] = {0x19ab, 1, 0}, streamLog[] = {0x19af, 1, 0};
    struct Hardware { uint32_t rate; uint16_t bits, channels; uint32_t format, pad; };
    constexpr Hardware hw = {kRate, 16, 2, 1, 0};
    constexpr uint32_t factor[] = {1, 0};
    constexpr uint32_t dp[] = {0, 0, 2, 0}; // stereo CA, MST, DPTX, alignment
    const ArParam device[] = {
        param(kDeviceLog, 0x08001026, enable), param(kDeviceLog, 0x08001031, deviceLog),
        param(kSink, 0x08001017, hw), param(kSink, 0x08001018, factor), param(kSink, 0x08001154, dp)
    };
    int rc = configure(DeviceFormat, device);
    if (rc) return rc;

    constexpr ArFormat pcm = {kRate, 16, 2};
    rc = command(PcmFormat, ar_config_playback_stream_ids(packet, sizeof packet, GPR_PORT_APM,
                                                         nextToken(), kDecoder, kConverter, &pcm));
    if (rc) return rc;

    struct MfcFormat { uint32_t rate; uint16_t bits, channels, left, right; };
    constexpr MfcFormat mfc = {kRate, 16, 2, 1, 2};
    constexpr uint32_t unity = 0x2000; // Q13 master gain, reserved high half
    const ArParam stream[] = {
        param(kVolume, 0x08001035, unity), param(kMfc, 0x08001024, mfc),
        param(kStreamLog, 0x08001026, enable), param(kStreamLog, 0x08001031, streamLog)
    };
    rc = configure(StreamFormat, stream);
    if (rc) return rc;

    // Linux counts only payload_media_fmt_pcm plus two channel bytes (18)
    // in the nested header. The enclosing parameter is 32 bytes including pad.
    struct WriterFormatData {
        uint32_t format, media, bytes, rate;
        uint16_t bits, alignment, sampleBits, q, endian, channels;
        uint8_t left, right, pad[2];
    };
    constexpr WriterFormatData input = {1, 0x09001000, 18, kRate, 16, 1, 16, 15, 1, 2, 1, 2, {}};
    static_assert(sizeof(input) == 32);
    const ArParam writer[] = {param(kWriter, 0x0800100c, input)};
    return configure(WriterFormat, writer, kWriter);
}

int setup() {
    int rc = connect();
    if (rc) return rc;
    rc = command(Map, ar_map(packet, sizeof packet, GPR_PORT_APM, nextToken(), route.base, kBytes),
                 AR_OP_MEM_MAP_DONE, &route.handle);
    if (rc) return rc;
    if (!route.handle) {
        route.uncertain = true;
        return fail(Map, -EPROTO);
    }
    rc = openGraph(OpenStream, &kPlayback, sizeof kPlayback, route.streamOpen);
    if (rc) return rc;
    rc = openGraph(OpenDevice, &kDp, sizeof kDp, route.deviceOpen);
    return rc ? rc : formats();
}

int manage(Stage step, uint32_t opcode) {
    // Prepare the sink first. Retire the source first on STOP/CLOSE.
    constexpr uint32_t forward[] = {kDevice, kStream};
    constexpr uint32_t reverse[] = {kStream, kDevice};
    const auto *order = step == Stop || step == Close ? reverse : forward;
    const unsigned count = route.deviceOpen ? 2 : 1;
    return command(step, ar_graph_command_list(packet, sizeof packet, GPR_PORT_APM, nextToken(),
                                               opcode, order, count));
}

int stop() {
    if (!route.started) return 0;
    {
        Guard guard;
        ar_stream_retire(&rx.stream);
    }
    const int rc = manage(Stop, AR_OP_GRAPH_STOP);
    if (rc) {
        route.ready = false;
        return rc;
    }
    route.started = false;
    stage(Ready);
    return 0;
}
} // namespace

extern "C" int qcom_macos_reach_register(void) {
    if (channel) return 0;
    if (!__atomic_load_n(&lockReady, __ATOMIC_ACQUIRE)) {
        IOSimpleLockInit(&lock);
        __atomic_store_n(&lockReady, true, __ATOMIC_RELEASE);
    }
    static const ShengAdspClient client = {state, receive};
    stage(Register);
    channel = sheng_adsp_channel("adsp_apps", GPR_MAX_PACKET, 20, 0, &client, nullptr);
    return channel ? 0 : fail(Register, -ENOMEM);
}

extern "C" int qcom_macos_reach_init(void *dma, uint32_t iova) {
    if (!dma || ((reinterpret_cast<uintptr_t>(dma) | iova) & (kPage - 1)) ||
        iova > UINT32_MAX - (kBytes - 1)) return -EINVAL;
    int rc = qcom_macos_reach_register();
    if (rc) return rc;
    if (route.dma) {
        if (route.dma != dma || route.base != (kTag | iova) || !route.ready) return -EBUSY;
        Guard guard;
        return rx.up && rx.generation == route.generation ? 0 : -ENOTCONN;
    }
    {
        Guard guard;
        rx.diag = {};
    }
    route.dma = static_cast<uint8_t *>(dma);
    route.base = kTag | iova;
    rc = setup();
    if (rc) {
        qcom_macos_reach_shutdown();
        return rc;
    }
    route.ready = true;
    stage(Ready);
    return 0;
}

extern "C" int qcom_macos_reach_start(void) {
    if (!route.ready) return -ENXIO;
    if (route.started) {
        Guard guard;
        return rx.fault;
    }
    {
        Guard guard;
        rx.diag = {};
        rx.fault = 0;
    }
    int rc = manage(Prepare, AR_OP_GRAPH_PREPARE);
    if (rc) return rc;
    route.started = true; // An unacknowledged START still needs STOP.
    rc = manage(Start, AR_OP_GRAPH_START);
    if (rc) {
        stop();
        return rc;
    }
    Guard guard;
    if (!rx.up || rx.generation != route.generation) return -ENOTCONN;
    if (!ar_stream_begin(&rx.stream, route.base, kPeriod, AR_STREAM_SLOTS,
                         route.handle, kPort, kWriter, 0)) return -EINVAL;
    rx.diag.stage = Playing;
    return 0;
}

extern "C" int qcom_macos_reach_write(const int16_t *samples, unsigned frames) {
    if (!samples || frames != kFrames) return -EINVAL;
    if (!route.started || !route.ready) return -ENXIO;
    uint32_t slot;
    if (token == UINT32_MAX) return fail(Write, -EOVERFLOW);
    uint32_t id;
    {
        Guard guard;
        if (rx.fault) return rx.fault;
        if (rx.stream.pending == rx.stream.slots) return 1;
        id = nextToken();
        if (!ar_stream_reserve(&rx.stream, id, &slot)) return 1;
    }
    const uint32_t offset = slot * kPeriod;
    memcpy(route.dma + offset, samples, kPeriod);
    barrier();
    // q6apm_write_async, DATA_BUFFER_V2, NO_TIMESTAMP, no metadata.
    const uint64_t addr = route.base + offset;
    const uint32_t body[] = {uint32_t(addr), uint32_t(addr >> 32), route.handle, kPeriod,
                             0, 0, 0xff00, 0, 0, 0, 0};
    GprPacket write = {};
    write.src_domain = GPR_DOMAIN_APPS;
    write.dst_domain = GPR_DOMAIN_ADSP;
    write.src_port = kPort;
    write.dst_port = kWriter;
    write.token = id;
    write.opcode = AR_OP_WRITE;
    const auto size = gpr_encode(packet, sizeof packet, &write, body, sizeof body);
    const int rc = sheng_adsp_send(channel, packet, size);
    Guard guard;
    if (rc) ar_stream_cancel(&rx.stream, slot);
    else ++rx.diag.queued;
    if (rx.fault) return rx.fault;
    if (rc == -1) return 1;
    return rc ? -EIO : 0;
}

extern "C" int qcom_macos_reach_wait_done(unsigned timeout_ms) {
    if (!route.started || !route.ready) return -ENXIO;
    const auto end = deadline(timeout_ms);
    for (;;) {
        {
            Guard guard;
            if (rx.fault) return rx.fault;
            if (rx.diag.completed) return 0;
        }
        if (mach_absolute_time() >= end) return fail(FirstDone, -ETIMEDOUT);
        IOSleep(1);
    }
}

extern "C" int qcom_macos_reach_stop(void) {
    return stop();
}

extern "C" int qcom_macos_reach_shutdown(void) {
    if (!route.dma) return 0;
    if (route.uncertain) return -EBUSY;
    route.ready = false;
    int rc = stop();
    if (rc) return rc;
    if (route.streamOpen) {
        rc = manage(Close, AR_OP_GRAPH_CLOSE);
        if (rc) return rc;
        route.deviceOpen = route.streamOpen = false;
    }
    if (route.handle) {
        rc = command(Unmap, ar_unmap(packet, sizeof packet, GPR_PORT_APM, nextToken(), route.handle));
        if (rc) return rc;
    }
    route = {};
    stage(Closed);
    return 0;
}

extern "C" uint32_t qcom_macos_reach_completed(void) {
    if (!__atomic_load_n(&lockReady, __ATOMIC_ACQUIRE)) return 0;
    Guard guard;
    return rx.diag.completed;
}

extern "C" void qcom_macos_reach_status(char *row, unsigned cap) {
    if (!row || !cap) return;
    Status status = {};
    if (__atomic_load_n(&lockReady, __ATOMIC_ACQUIRE)) {
        Guard guard;
        status = rx.diag;
    }
    snprintf(row, cap, "%d/%d/%u/%u/%u", status.stage, status.rc, status.dsp, status.queued, status.completed);
}
