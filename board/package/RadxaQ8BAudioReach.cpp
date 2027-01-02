// SPDX-License-Identifier: BSD-2-Clause-Patent
// Armbian qcom/sc8280xp/SC8280XP-Radxa-Dragon-Q8B-tplg.bin
// SHA-256 737787a3b6a52ff9b66e1f5208e98c6491180130ffbff4a770c40cca34f63ee6
// Same blob as linux-firmware 466e500db134, qcom/sc8280xp/radxa/dragon-q8b.
// Board routes from linux-msm/audioreach-topology v1.0.5,
// SC8280XP-Radxa-Dragon-Q8B.m4 and the stream-vol-playback and
// device-display-port-playback subgraphs. Wire layout and order follow Linux
// v7.0 sound/soc/qcom/qdsp6/{topology,audioreach,q6apm,q6apm-dai,q6apm-lpass-dais}.c.
#include "RadxaQ8BAudioReach.h"
#include "RadxaQ8BDpAudio.h"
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
constexpr uint32_t kDpSink = 0x07001069;

// Local reply ports are GPR APPS addresses, independent of LPASS DAIs.
// Use the dynamic range from drivers/soc/qcom/apr.c for USB-C. Keep DP2's
// existing client port, PCM base and graph-open offset.
struct Path {
    uint32_t dptx, stream, device, writer, deviceLog, port, offset, bytes;
    constexpr uint32_t decoder() const { return writer + 1; }
    constexpr uint32_t converter() const { return writer + 2; }
    constexpr uint32_t volume() const { return writer + 3; }
    constexpr uint32_t mfc() const { return writer + 4; }
    constexpr uint32_t streamLog() const { return writer + 5; }
    constexpr uint32_t sink() const { return deviceLog + 1; }
    constexpr uint32_t scratch() const { return bytes == kPage ? AR_STREAM_SLOTS * kPeriod : kPage; }
};
constexpr Path paths[] = {
    // DPTX, FE SG, BE SG, WR_SH, BE LOG, APPS port, DMA offset, MAP bytes
    {0, 0x4002, 0x4012, 0x6010, 0x6120, 0x10000000, 2 * kPage, kPage},     // MM2, RX_0 (104)
    {1, 0x4003, 0x4013, 0x6020, 0x6130, 0x10000001, 3 * kPage, kPage},     // MM3, RX_1 (129)
    {2, 0x4004, 0x4014, 0x6030, 0x6140, 0x2001,              0, 2 * kPage} // MM4, RX_2 (130)
};
static_assert(sizeof paths / sizeof *paths == RADXA_Q8B_DP_OUTPUTS);
// q6apm-dai uses SID_MASK_DEFAULT (0xf) for the address tag. The SMMU
// still matches the complete SID. No carries into the tag are permitted.
constexpr uint64_t kTag = uint64_t(0xc01 & 0xf) << 32;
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
        p.ports[i] = {id, 1, 0x08001015, 8, modules[i].id == AR_MOD_WR_SHMEM ? 0u : 1u,
                      modules[i].id == kDpSink ? 0u : 1u};
    }
    for (unsigned i = 0; i < L; ++i) p.edges[i] = edges[i];
    return p;
}

struct Graphs {
    Open<6, 5> playback;
    Open<2, 2> device;
};
constexpr Graphs makeGraphs(const Path &p) {
    const Module playback[] = {
        {AR_MOD_WR_SHMEM, p.writer}, {AR_MOD_PCM_DEC, p.decoder()}, {AR_MOD_PCM_CNV, p.converter()},
        {0x0700101b, p.volume()}, {0x07001015, p.mfc()}, {0x0700101a, p.streamLog()}
    };
    const Edge links[] = {
        {p.writer, 1, p.decoder(), 2}, {p.decoder(), 1, p.converter(), 2},
        {p.converter(), 1, p.volume(), 2}, {p.volume(), 1, p.mfc(), 2}, {p.mfc(), 1, p.streamLog(), 2}
    };
    // The mixer adds the cross-graph connection to the destination's OPEN.
    const Module device[] = {{0x0700101a, p.deviceLog}, {kDpSink, p.sink()}};
    const Edge outputs[] = {{p.streamLog(), 1, p.deviceLog, 2}, {p.deviceLog, 1, p.sink(), 2}};
    return {graph(p.stream, 2, 2, playback, links), graph(p.device, 1, 3, device, outputs)};
}
constexpr Graphs graphs[] = {makeGraphs(paths[0]), makeGraphs(paths[1]), makeGraphs(paths[2])};
static_assert(sizeof(Graphs::playback) == 496 && sizeof(Graphs::device) == 320);
// One DSP MAP per endpoint. Even an unacknowledged OPEN leaves the other
// two rings and scratch areas available for streaming and hotplug.
constexpr bool disjointRegions() {
    for (const Path &p : paths) {
        if (p.offset + p.bytes > kBytes || p.scratch() < AR_STREAM_SLOTS * kPeriod ||
            p.scratch() + sizeof(Graphs::playback) > p.bytes) return false;
        for (const Path &other : paths)
            if (p.dptx != other.dptx && p.offset < other.offset + other.bytes &&
                other.offset < p.offset + p.bytes) return false;
    }
    return true;
}
static_assert(disjointRegions());

enum Stage : int {
    Register = 1, Link, Framework, Map, OpenStream, OpenDevice, DeviceFormat,
    PcmFormat, StreamFormat, WriterFormat, Ready, Prepare, Start, Playing,
    Write, FirstDone, Stop, Close, Unmap, Closed, PrepareStream, StartStream
};
struct Status {
    int stage, rc;
    uint32_t dsp, queued, completed;
};

// The control worker owns one synchronous request at a time. WRITE_DONE
// can arrive for any live port, even before sheng_adsp_send returns. Never
// send or sleep with this lock held.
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
} bus;

struct Receiver {
    ArStream stream;
    int fault;
    Status diag;
    bool containsAudio[AR_STREAM_SLOTS];
    uint32_t played;
};

ShengAdspChannel *channel;
uint32_t token;
struct Mapping {
    unsigned generation;
    uint8_t *dma;
    uint64_t base;
    uint32_t handle;
    bool streamOpen, deviceOpen, ready, started, uncertain;
    bool deviceStarted, refreshFormat;
};

struct Endpoint {
    const Path path;
    Mapping route = {};
    Receiver rx = {};

    void stage(Stage step);
    int fail(Stage step, int rc, uint32_t dsp = 0);
    int command(Stage step, uint32_t bytes, uint32_t expected = GPR_OP_BASIC_RESULT,
                uint32_t *value = nullptr, unsigned timeout = 1000);
    int connect();
    int openGraph(Stage step, const void *data, uint32_t size, bool &opened);
    template<unsigned N>
    int configure(Stage step, const ArParam (&params)[N], uint32_t target = GPR_PORT_APM);
    int formats();
    int setup();
    int commandGraph(Stage step, uint32_t opcode, uint32_t subgraph);
    int retire(Stage step, uint32_t opcode);
    int init(void *dma, uint32_t iova);
    int start();
    int write(const int16_t *samples, unsigned frames);
    int waitDone(unsigned timeout);
    int stop();
    int close();
};
Endpoint endpoints[] = {{paths[0]}, {paths[1]}, {paths[2]}};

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

void Endpoint::stage(Stage step) {
    Guard guard;
    if (!rx.diag.rc) rx.diag.stage = step;
}

int Endpoint::fail(Stage step, int rc, uint32_t dsp) {
    Guard guard;
    rx.diag.stage = -int(step);
    rx.diag.rc = rc;
    rx.diag.dsp = dsp;
    return rc;
}

void state(void *, int up) {
    Guard guard;
    bus.up = up != 0;
    if (up) return;
    ++bus.generation;
    for (Endpoint &output : endpoints) {
        Receiver &rx = output.rx;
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
    if (!bus.up) return;
    if (a.kind == ArWriteDone || (a.kind == ArBasicResult && a.result_opcode == AR_OP_WRITE)) {
        Receiver *receiver = nullptr;
        for (Endpoint &output : endpoints)
            if (a.src_port == output.path.writer && a.dst_port == output.path.port)
                receiver = &output.rx;
        if (!receiver) return;
        Receiver &rx = *receiver;
        uint32_t slot;
        int result = ar_stream_error(&rx.stream, &a) ? -1 : 0;
        // WRITE_DONE_V2 includes all four metadata words even for PCM.
        if (a.kind == ArWriteDone && a.payload_bytes == 32)
            result = ar_stream_complete(&rx.stream, &a, &slot);
        if (result > 0) {
            ++rx.diag.completed;
            if (rx.containsAudio[slot]) ++rx.played;
        }
        if (result < 0) {
            rx.fault = -EIO;
            rx.diag.stage = -Write;
            rx.diag.rc = rx.fault;
            rx.diag.dsp = a.status;
        }
        return;
    }
    if (bus.answered || !ar_answer_matches(&bus.expected, &a)) return;
    if (a.kind == ArBasicResult) {
        // A basic success alone supplies neither a handle nor SPF state.
        if (!a.status && bus.expected.expected_opcode != GPR_OP_BASIC_RESULT) return;
        bus.status = a.status;
    } else {
        if (a.payload_bytes != 4 || (a.kind != ArFrameworkState && a.kind != ArMapped)) return;
        bus.value = a.kind == ArMapped ? a.handle : a.status;
    }
    bus.answered = true;
}

uint32_t nextToken() {
    // The PCM and control workers share the token sequence across restarts.
    uint32_t current = __atomic_load_n(&token, __ATOMIC_RELAXED);
    while (current != UINT32_MAX) {
        if (__atomic_compare_exchange_n(&token, &current, current + 1, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return current + 1;
    }
    return 0;
}

uint8_t packet[GPR_MAX_PACKET];
int Endpoint::command(Stage step, uint32_t bytes, uint32_t expected,
                      uint32_t *value, unsigned timeout) {
    stage(step);
    GprCommand request;
    if (gpr_command_init(&request, packet, bytes, expected) != GprOk || !request.token)
        return fail(step, -EINVAL);
    {
        Guard guard;
        bus.expected = request;
        bus.answered = false;
        bus.status = bus.value = 0;
    }
    const auto end = deadline(timeout);
    bool sent = false;
    int rc = -ETIMEDOUT;
    uint32_t status = 0;
    for (;;) {
        {
            Guard guard;
            if (!bus.up || bus.generation != route.generation) {
                rc = -ENOTCONN;
                break;
            }
            if (sent && bus.answered) {
                status = bus.status;
                if (value) *value = bus.value;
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

int Endpoint::connect() {
    stage(Link);
    const auto end = deadline(6000);
    for (;;) {
        {
            Guard guard;
            if (bus.up) {
                route.generation = bus.generation;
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

int Endpoint::openGraph(Stage step, const void *graphData, uint32_t size, bool &opened) {
    // The 536-byte in-band FE request exceeds the 512-byte GPR codec limit.
    // Reserve the tail of this endpoint's mapping until the terminal result.
    const auto *input = static_cast<const uint8_t *>(graphData);
    auto *scratch = route.dma + path.scratch();
    memcpy(scratch, input, size);
    barrier();
    const auto n = ar_oob_command(packet, sizeof packet, GPR_PORT_APM, nextToken(), AR_OP_GRAPH_OPEN,
                                  route.base + path.scratch(), route.handle, size);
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
int Endpoint::configure(Stage step, const ArParam (&params)[N], uint32_t target) {
    const auto port = target == GPR_PORT_APM ? GPR_PORT_APM : path.port;
    return command(step, ar_set_cfg(packet, sizeof packet, port, nextToken(), target, params, N));
}

int Endpoint::formats() {
    constexpr uint32_t enable = 1;
    constexpr uint32_t deviceLog[] = {0x19ab, 1, 0}, streamLog[] = {0x19af, 1, 0};
    struct Hardware { uint32_t rate; uint16_t bits, channels; uint32_t format, pad; };
    constexpr Hardware hw = {kRate, 16, 2, 1, 0};
    constexpr uint32_t factor[] = {1, 0};
    const uint32_t dp[] = {0, 0, path.dptx, 0}; // stereo CA, MST, DPTX, alignment
    const ArParam device[] = {
        param(path.deviceLog, 0x08001026, enable), param(path.deviceLog, 0x08001031, deviceLog),
        param(path.sink(), 0x08001017, hw), param(path.sink(), 0x08001018, factor), param(path.sink(), 0x08001154, dp)
    };
    int rc = configure(DeviceFormat, device);
    if (rc) return rc;

    constexpr ArFormat pcm = {kRate, 16, 2};
    rc = command(PcmFormat, ar_config_playback_stream_ids(packet, sizeof packet, GPR_PORT_APM,
                                                         nextToken(), path.decoder(), path.converter(), &pcm));
    if (rc) return rc;

    struct MfcFormat { uint32_t rate; uint16_t bits, channels, left, right; };
    constexpr MfcFormat mfc = {kRate, 16, 2, 1, 2};
    constexpr uint32_t unity = 0x2000; // Q13 master gain, reserved high half
    const ArParam stream[] = {
        param(path.volume(), 0x08001035, unity), param(path.mfc(), 0x08001024, mfc),
        param(path.streamLog(), 0x08001026, enable), param(path.streamLog(), 0x08001031, streamLog)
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
    const ArParam writer[] = {param(path.writer, 0x0800100c, input)};
    return configure(WriterFormat, writer, path.writer);
}

int Endpoint::setup() {
    int rc = connect();
    if (rc) return rc;
    rc = command(Map, ar_map(packet, sizeof packet, GPR_PORT_APM, nextToken(), route.base, path.bytes),
                 AR_OP_MEM_MAP_DONE, &route.handle);
    if (rc) return rc;
    if (!route.handle) {
        route.uncertain = true;
        return fail(Map, -EPROTO);
    }
    const Graphs &pair = graphs[path.dptx];
    rc = openGraph(OpenStream, &pair.playback, sizeof pair.playback, route.streamOpen);
    if (rc) return rc;
    rc = openGraph(OpenDevice, &pair.device, sizeof pair.device, route.deviceOpen);
    return rc ? rc : formats();
}

int Endpoint::commandGraph(Stage step, uint32_t opcode, uint32_t subgraph) {
    return command(step, ar_graph_command(packet, sizeof packet, GPR_PORT_APM, nextToken(),
                                          opcode, subgraph));
}

int Endpoint::retire(Stage step, uint32_t opcode) {
    const uint32_t order[] = {path.stream, path.device};
    const bool includeDevice = step == Stop ? route.deviceStarted : route.deviceOpen;
    return command(step, ar_graph_command_list(packet, sizeof packet, GPR_PORT_APM, nextToken(),
                                               opcode, order, includeDevice ? 2 : 1));
}

int Endpoint::stop() {
    if (!route.started) return 0;
    {
        Guard guard;
        ar_stream_retire(&rx.stream);
    }
    const int rc = retire(Stop, AR_OP_GRAPH_STOP);
    if (rc) {
        route.ready = false;
        return rc;
    }
    route.started = route.deviceStarted = false;
    route.refreshFormat = true;
    stage(Ready);
    return 0;
}

int Endpoint::init(void *dma, uint32_t iova) {
    if (!dma || ((reinterpret_cast<uintptr_t>(dma) | iova) & (kPage - 1)) ||
        iova > UINT32_MAX - (kBytes - 1)) return -EINVAL;
    int rc = qcom_macos_reach_register();
    if (rc) return rc;
    auto *region = static_cast<uint8_t *>(dma) + path.offset;
    const uint64_t base = (kTag | iova) + path.offset;
    if (route.dma) {
        if (route.dma != region || route.base != base || !route.ready) return -EBUSY;
        Guard guard;
        return bus.up && bus.generation == route.generation ? 0 : -ENOTCONN;
    }
    {
        Guard guard;
        rx.diag = {};
    }
    route.dma = region;
    route.base = base;
    rc = setup();
    if (rc) {
        close();
        return rc;
    }
    route.ready = true;
    stage(Ready);
    return 0;
}

int Endpoint::start() {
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
    // Re-prepare a stopped route with its own sink format. Match q6apm-dai
    // and q6apm-lpass-dais: the PCM front end starts before the DP trigger.
    int rc = route.refreshFormat ? formats() : 0;
    if (!rc) rc = commandGraph(Prepare, AR_OP_GRAPH_PREPARE, path.device);
    if (!rc) rc = commandGraph(PrepareStream, AR_OP_GRAPH_PREPARE, path.stream);
    if (rc) return rc;
    // An unacknowledged START still needs STOP for that subgraph.
    route.started = true;
    rc = commandGraph(StartStream, AR_OP_GRAPH_START, path.stream);
    if (!rc) {
        route.deviceStarted = true;
        rc = commandGraph(Start, AR_OP_GRAPH_START, path.device);
    }
    if (rc) {
        stop();
        return rc;
    }
    Guard guard;
    if (!bus.up || bus.generation != route.generation) return -ENOTCONN;
    if (!ar_stream_begin(&rx.stream, route.base, kPeriod, AR_STREAM_SLOTS,
                         route.handle, path.port, path.writer, 0)) return -EINVAL;
    rx.diag.stage = Playing;
    return 0;
}

int Endpoint::write(const int16_t *samples, unsigned frames) {
    if (!samples || frames != kFrames) return -EINVAL;
    if (!route.started || !route.ready) return -ENXIO;
    uint32_t slot;
    uint32_t id;
    unsigned sample = 0;
    while (sample < frames * 2 && !samples[sample]) ++sample;
    {
        Guard guard;
        if (rx.fault) return rx.fault;
        if (rx.stream.pending == rx.stream.slots) return 1;
        id = nextToken();
        if (!id) return -EOVERFLOW;
        if (!ar_stream_reserve(&rx.stream, id, &slot)) return 1;
        rx.containsAudio[slot] = sample < frames * 2;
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
    write.src_port = path.port;
    write.dst_port = path.writer;
    write.token = id;
    write.opcode = AR_OP_WRITE;
    // The control worker can be waiting on another port's command.
    uint8_t data[GPR_HEADER_BYTES + sizeof body];
    const auto size = gpr_encode(data, sizeof data, &write, body, sizeof body);
    const int rc = sheng_adsp_send(channel, data, size);
    Guard guard;
    if (rc) ar_stream_cancel(&rx.stream, slot);
    else ++rx.diag.queued;
    if (rx.fault) return rx.fault;
    if (rc == -1) return 1;
    return rc ? -EIO : 0;
}

int Endpoint::waitDone(unsigned timeout_ms) {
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

int Endpoint::close() {
    if (!route.dma) return 0;
    if (route.uncertain) return -EBUSY;
    route.ready = false;
    int rc = stop();
    if (rc) return rc;
    if (route.streamOpen) {
        rc = retire(Close, AR_OP_GRAPH_CLOSE);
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

} // namespace

extern "C" int qcom_macos_reach_register(void) {
    if (channel) return 0;
    if (!__atomic_load_n(&lockReady, __ATOMIC_ACQUIRE)) {
        IOSimpleLockInit(&lock);
        __atomic_store_n(&lockReady, true, __ATOMIC_RELEASE);
    }
    static const ShengAdspClient client = {state, receive};
    for (Endpoint &output : endpoints) output.stage(Register);
    channel = sheng_adsp_channel("adsp_apps", GPR_MAX_PACKET, 20, 0, &client, nullptr);
    if (channel) return 0;
    for (Endpoint &output : endpoints) output.fail(Register, -ENOMEM);
    return -ENOMEM;
}

extern "C" int qcom_macos_reach_open_port(unsigned index, void *dma, uint32_t iova) {
    return index < RADXA_Q8B_DP_OUTPUTS ? endpoints[index].init(dma, iova) : -EINVAL;
}

extern "C" int qcom_macos_reach_start_port(unsigned index) {
    return index < RADXA_Q8B_DP_OUTPUTS ? endpoints[index].start() : -EINVAL;
}

extern "C" int qcom_macos_reach_write_port(unsigned index, const int16_t *samples, unsigned frames) {
    return index < RADXA_Q8B_DP_OUTPUTS ? endpoints[index].write(samples, frames) : -EINVAL;
}

extern "C" int qcom_macos_reach_wait_port(unsigned index, unsigned timeout_ms) {
    return index < RADXA_Q8B_DP_OUTPUTS ? endpoints[index].waitDone(timeout_ms) : -EINVAL;
}

extern "C" int qcom_macos_reach_stop_port(unsigned index) {
    return index < RADXA_Q8B_DP_OUTPUTS ? endpoints[index].stop() : -EINVAL;
}

extern "C" int qcom_macos_reach_close_port(unsigned index) {
    return index < RADXA_Q8B_DP_OUTPUTS ? endpoints[index].close() : -EINVAL;
}

extern "C" int qcom_macos_reach_error_port(unsigned index) {
    if (index >= RADXA_Q8B_DP_OUTPUTS) return -EINVAL;
    if (!__atomic_load_n(&lockReady, __ATOMIC_ACQUIRE)) return -ENOTCONN;
    Guard guard;
    const Endpoint &output = endpoints[index];
    if (!bus.up) return -ENOTCONN;
    if (!output.route.dma) return 0;
    if (output.route.generation != bus.generation) return -ENOTCONN;
    if (output.route.uncertain) return -EBUSY;
    return output.rx.fault;
}

extern "C" uint32_t qcom_macos_reach_completed_port(unsigned index) {
    if (index >= RADXA_Q8B_DP_OUTPUTS || !__atomic_load_n(&lockReady, __ATOMIC_ACQUIRE)) return 0;
    Guard guard;
    return endpoints[index].rx.diag.completed;
}

extern "C" uint32_t qcom_macos_reach_played_port(unsigned index) {
    if (index >= RADXA_Q8B_DP_OUTPUTS || !__atomic_load_n(&lockReady, __ATOMIC_ACQUIRE)) return 0;
    Guard guard;
    return endpoints[index].rx.played;
}

extern "C" void qcom_macos_reach_status_port(unsigned index, char *row, unsigned cap) {
    if (!row || !cap || index >= RADXA_Q8B_DP_OUTPUTS) return;
    Status status = {};
    if (__atomic_load_n(&lockReady, __ATOMIC_ACQUIRE)) {
        Guard guard;
        status = endpoints[index].rx.diag;
    }
    snprintf(row, cap, "%d/%d/%u/%u/%u", status.stage, status.rc, status.dsp, status.queued, status.completed);
}

extern "C" int qcom_macos_reach_shutdown(void) {
    int result = 0;
    for (Endpoint &output : endpoints) {
        const int rc = output.close();
        if (!result) result = rc;
    }
    return result;
}

extern "C" int qcom_macos_reach_init(void *dma, uint32_t iova) {
    return qcom_macos_reach_open_port(RADXA_Q8B_DP_HDMI, dma, iova);
}

extern "C" int qcom_macos_reach_start(void) {
    return qcom_macos_reach_start_port(RADXA_Q8B_DP_HDMI);
}

extern "C" int qcom_macos_reach_write(const int16_t *samples, unsigned frames) {
    return qcom_macos_reach_write_port(RADXA_Q8B_DP_HDMI, samples, frames);
}

extern "C" int qcom_macos_reach_wait_done(unsigned timeout_ms) {
    return qcom_macos_reach_wait_port(RADXA_Q8B_DP_HDMI, timeout_ms);
}

extern "C" int qcom_macos_reach_stop(void) {
    return qcom_macos_reach_stop_port(RADXA_Q8B_DP_HDMI);
}

extern "C" uint32_t qcom_macos_reach_completed(void) {
    return qcom_macos_reach_completed_port(RADXA_Q8B_DP_HDMI);
}

extern "C" void qcom_macos_reach_status(char *row, unsigned cap) {
    qcom_macos_reach_status_port(RADXA_Q8B_DP_HDMI, row, cap);
}
