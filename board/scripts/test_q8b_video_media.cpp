// SPDX-License-Identifier: GPL-2.0-only
// Link the real IrisMedia, IrisSession, IrisBuffers and IrisHfi. Record the Gen2
// command stream and inject firmware responses through the kernel-stub interface.
#include <cassert>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <kern/thread.h>
#include "QcomIrisDevice.h"
#include "IrisMedia.h"

namespace {
constexpr unsigned Enc = IrisMediaEncoder, Dec = IrisMediaDecoder;
enum : uint32_t {
    EnumFmt = 2, GFmt = 4, SFmt = 5, ReqBufs = 8, QueryBuf = 9, StreamOn = 18, StreamOff = 19,
    GParm = 21, SParm = 22, GCtrl = 27, SCtrl = 28, EnumSizes = 74, EncoderCmd = 77,
    Capture = 9, Output = 10, UserPtr = 2, Key = 8, Error = 0x40, Last = 0x100000,
    H264 = 0x34363248, Hevc = 0x43564548, Vp9 = 0x30395056, Av1 = 0x31305641,
    Nv12 = 0x3231564e, P010 = 0x30313050, BFrames = 0x9909ca, Bitrate = 0x9909cf,
    FrameRc = 0x9909d7, ForceKey = 0x9909e5, AvcLevel = 0x990a67, AvcProfile = 0x990a6b,
    HevcMinQp = 0x990b58, HevcProfile = 0x990b67, HevcLevel = 0x990b68,
};
constexpr int IoError = 5, Busy = 16, Invalid = 22;

// 64-bit Linux single-plane mplane ABI, independent of the driver's definitions.
struct Format {
    uint32_t type, pad, width, height, fourcc, field, colorspace;
    struct { uint32_t size, stride, reserved[3]; } plane[8];
    uint8_t planes, flags, ycbcr, quantization, xfer, reserved[15];
};
struct Buffer {
    uint32_t index, type, bytesused, flags, field, pad;
    int64_t frame, usec;
    uint8_t timecode[16];
    uint32_t sequence, memory;
    uint64_t planes;
    uint32_t length, reserved[3];
    struct { uint32_t used, length; uint64_t user; uint32_t offset, reserved[11]; } plane;
};
static_assert(sizeof(Format) == 208 && sizeof(Buffer) == 152);

struct Packet {
    uint32_t type, port, payloadType, value, second;
    qcom_iris_hfi_buffer buffer;
};
struct Event {
    uint32_t kind, id, type;
    Buffer buffer;
};
IOLock deviceLock;
qcom_iris_core core;
qcom_iris_session *session;
std::vector<Packet> sent;
std::vector<Event> events;
uint32_t nextAddress = 0x25800000, failProperty;
unsigned mappings, allocations, failCapture;
bool failMap;
uint32_t closingId;
void (*eventThread)(void *, wait_result_t);
std::jmp_buf idle;

template<typename T>
int io(unsigned device, uint32_t id, uint32_t op, T &payload) {
    return iris_media_ioctl(device, id, op, &payload, sizeof payload, sizeof payload);
}

Format format(uint32_t type, uint32_t codec, uint32_t w = 1920, uint32_t h = 1080) {
    Format f = {};
    f.type = type;
    f.fourcc = codec;
    f.width = w;
    f.height = h;
    f.planes = 1;
    return f;
}

const Packet &last(uint32_t type, uint32_t port) {
    for (auto it = sent.rbegin(); it != sent.rend(); ++it)
        if (it->type == type && it->port == port) return *it;
    std::abort();
}

std::vector<qcom_iris_hfi_buffer> clientBuffers(uint32_t type) {
    std::vector<qcom_iris_hfi_buffer> result;
    for (const auto &p : sent) {
        if (p.type != HFI_CMD_BUFFER || p.buffer.type != type) continue;
        assert(p.port == (type == HFI_BUFFER_RAW ? HFI_PORT_RAW : HFI_PORT_BITSTREAM));
        assert(p.buffer.base_address >= 0x25800000 && (p.buffer.flags & HFI_BUF_HOST_FLAGS_CB_NON_SECURE));
        result.push_back(p.buffer);
    }
    return result;
}

void respond(uint32_t type, uint32_t port, const qcom_iris_hfi_buffer *buffer = nullptr, uint32_t picture = 0) {
    alignas(8) uint8_t bytes[256];
    qcom_iris_hfi_writer writer;
    qcom_iris_hfi_begin(&writer, bytes, sizeof bytes, session->session_id, 1);
    if (picture)
        qcom_iris_hfi_add(&writer, HFI_PROP_PICTURE_TYPE, 0, HFI_PAYLOAD_U32, port, 0, &picture, sizeof picture);
    if (type == HFI_CMD_SETTINGS_CHANGE) {
        const uint32_t depth = (10u << 16) | 10;
        qcom_iris_hfi_add(&writer, HFI_PROP_LUMA_CHROMA_BIT_DEPTH, 0, HFI_PAYLOAD_U32, port, 0, &depth, sizeof depth);
    }
    qcom_iris_hfi_add(&writer, type, HFI_FW_FLAGS_SUCCESS, buffer ? HFI_PAYLOAD_STRUCTURE : HFI_PAYLOAD_NONE,
                      port, 1, buffer, buffer ? sizeof *buffer : 0);
    assert(qcom_iris_hfi_valid(bytes, qcom_iris_hfi_size(&writer)));
    IOLockLock(&deviceLock);
    qcom_iris_session_handle(session, bytes);
    IOLockUnlock(&deviceLock);
}

void sink(void *, const uint8_t *data, uint32_t size) {
    assert(!deviceLock.held && size >= 8);
    Event event = {};
    memcpy(&event.kind, data, 4);
    memcpy(&event.id, data + 4, 4);
    if (event.kind == 1) {
        assert(size == 8 + sizeof(Buffer));
        memcpy(&event.buffer, data + 8, sizeof(Buffer));
    } else if (event.kind == 2) {
        assert(size == 12);
        memcpy(&event.type, data + 8, 4);
    } else {
        assert(!event.kind && size == 8);
    }
    events.push_back(event);
}

void pump() {
    // Match the pinned kernel-stub harness. A sleep marks the end of the current event batch.
    events.clear();
    assert(eventThread && !deviceLock.held);
    if (!setjmp(idle)) eventThread(nullptr, 0);
    assert(deviceLock.held == 1);
    IOLockUnlock(&deviceLock);
}
} // namespace

int IOLockSleep(IOLock *, void *, int) { std::longjmp(idle, 1); }
int kernel_thread_start(void (*fn)(void *, wait_result_t), void *, thread_t *thread) {
    eventThread = fn;
    *thread = nullptr;
    return KERN_SUCCESS;
}

bool QcomIrisDeviceReady() { return true; }
IOLock *QcomIrisDeviceLock() { return &deviceLock; }
qcom_iris_core *QcomIrisDeviceCore() { return &core; }
int qcom_iris_core_get(qcom_iris_core *) { return 0; }
void qcom_iris_core_put(qcom_iris_core *) {}
int qcom_iris_core_init(qcom_iris_core *c) {
    c->state = QcomIrisCoreInit;
    c->num_vpp_pipe = 4;
    return 0;
}
uint32_t qcom_iris_core_session_id(qcom_iris_core *c) { return ++c->next_session_id; }
int qcom_iris_core_add_session(qcom_iris_core *, qcom_iris_session *s) {
    assert(!session && s->num_vpp_pipe == 4);
    session = s;
    return 0;
}
void qcom_iris_core_remove_session(qcom_iris_core *, qcom_iris_session *s) {
    assert(s == session);
    session = nullptr;
}
int QcomIrisDeviceMap(IOMemoryDescriptor *memory, uint64_t offset, uint64_t length, QcomIrisBuffer *map) {
    assert(deviceLock.held && !offset && length && length <= memory->getLength());
    if (failMap) return -12;
    *map = {memory, nextAddress, offset, length, nullptr, nullptr};
    nextAddress += (uint32_t(length) + 4095) & ~4095u;
    ++mappings;
    return 0;
}
void QcomIrisDeviceRelease(QcomIrisBuffer *map) {
    assert(deviceLock.held && mappings && map->memory);
    --mappings;
}
int QcomIrisDeviceAllocateInternal(uint32_t bytes, uint64_t *addr, void **handle) {
    *addr = nextAddress;
    nextAddress += (bytes + 4095) & ~4095u;
    *handle = reinterpret_cast<void *>(uintptr_t(*addr));
    ++allocations;
    return 0;
}
void QcomIrisDeviceReleaseInternal(void *handle) {
    assert(allocations && handle);
    --allocations;
}
int QcomIrisDeviceSend(const void *bytes, uint32_t size) {
    assert(deviceLock.held && qcom_iris_hfi_valid(bytes, size));
    for (auto *p = qcom_iris_hfi_next(bytes, nullptr); p; p = qcom_iris_hfi_next(bytes, p)) {
        if (failProperty == p->type) return -IoError;
        Packet entry = {};
        entry.type = p->type;
        entry.port = p->port;
        entry.payloadType = p->payload_info;
        if (p->size >= sizeof(*p) + 4) entry.value = p->payload[0];
        if (p->size >= sizeof(*p) + 8) entry.second = p->payload[1];
        if (p->type == HFI_CMD_BUFFER) {
            assert(p->size >= sizeof(*p) + sizeof(entry.buffer));
            memcpy(&entry.buffer, p->payload, sizeof(entry.buffer));
            if (entry.buffer.type == HFI_BUFFER_BITSTREAM && failCapture && !--failCapture) return -IoError;
        }
        sent.push_back(entry);
    }
    return 0;
}
bool QcomIrisDeviceWait(qcom_iris_session *s, unsigned) {
    assert(s == session && !sent.empty() && deviceLock.held == 1);
    IOLockUnlock(&deviceLock);
    if (closingId) {
        uint32_t type = Output;
        assert(iris_media_close(Enc, closingId) == Busy);
        assert(io(Enc, closingId, StreamOn, type) == Busy);
    }
    respond(sent.back().type, sent.back().port);
    IOLockLock(&deviceLock);
    return s->responded;
}
void QcomIrisDeviceSignal(qcom_iris_session *s) { assert(s == session); }

static void checkFormats() {
    const uint32_t formats[] = {H264, Hevc, Vp9};
    for (unsigned device : {Dec, Enc}) {
        uint32_t id;
        assert(iris_media_open(device, &id) == 0);
        const uint32_t coded = device == Enc ? Capture : Output;
        for (unsigned i = 0; i < 4; ++i) {
            uint32_t desc[16] = {i, coded};
            const int r = io(device, id, EnumFmt, desc);
            if (i < (device == Enc ? 2u : 3u)) assert(!r && desc[11] == formats[i] && desc[2] == 1);
            else assert(r == Invalid);
        }
        uint32_t sizes[11] = {0, Av1};
        uint32_t raw[16] = {0, device == Enc ? Output : Capture};
        assert(!io(device, id, EnumFmt, raw) && raw[11] == Nv12 && !raw[2]);
        raw[0] = 1;
        assert(io(device, id, EnumFmt, raw) == Invalid);
        assert(iris_media_ioctl(device, id, EnumFmt, raw, 63, 63) == Invalid);
        assert(io(device, id, EnumSizes, sizes) == Invalid);
        sizes[1] = H264;
        assert(!io(device, id, EnumSizes, sizes) && sizes[3] == 128 && sizes[6] == 128);
        assert(sizes[4] == 8192 && sizes[7] == 8192 && sizes[5] == (device == Enc ? 2u : 1u));
        auto unsupported = format(coded, Av1);
        assert(io(device, id, SFmt, unsupported) == Invalid);
        auto tiny = format(coded, H264, 96, 96);
        assert(io(device, id, SFmt, tiny) == Invalid);
        auto oversized = format(coded, Hevc, 8192, 4352);
        assert(io(device, id, SFmt, oversized) == Invalid);
        assert(!session && sent.empty());
        assert(!iris_media_close(device, id));
    }
    for (auto codec : formats) {
        uint32_t id;
        assert(!iris_media_open(Dec, &id));
        auto f = format(Output, codec, 7680, 4320);
        assert(!io(Dec, id, SFmt, f) && f.plane[0].size > 0);
        assert(!io(Dec, id, GFmt, f) && f.fourcc == codec);
        uint32_t delay[] = {0x990b8e, 1};
        assert(!io(Dec, id, SCtrl, delay));
        if (codec == Hevc) {
            uint32_t src = Output;
            assert(!io(Dec, id, StreamOn, src));
            respond(HFI_CMD_SETTINGS_CHANGE, HFI_PORT_BITSTREAM);
            uint32_t raw[16] = {0, Capture};
            assert(!io(Dec, id, EnumFmt, raw) && raw[11] == P010);
            raw[0] = 1;
            assert(io(Dec, id, EnumFmt, raw) == Invalid);
            auto capture = format(Capture, 0);
            assert(!io(Dec, id, GFmt, capture) && capture.fourcc == P010);
            assert(capture.width == 7680 && capture.plane[0].stride == 15360);
            pump();
            assert(events.size() == 1 && events[0].id == id && events[0].type == 5);
        }
        assert(iris_media_close(Enc, id) == 2);
        assert(!iris_media_close(Dec, id));
    }
}

static Buffer request(uint32_t id, uint32_t type, uint32_t count) {
    uint32_t req[] = {count, type, UserPtr, 0, 0};
    assert(!io(Enc, id, ReqBufs, req) && req[0] == count);
    Buffer b = {};
    b.type = type;
    assert(!io(Enc, id, QueryBuf, b) && b.length == 1 && b.memory == UserPtr);
    assert(b.plane.length && !(b.plane.length & 4095));
    return b;
}

static void encode(uint32_t codec) {
    sent.clear();
    uint32_t id;
    assert(!iris_media_open(Enc, &id));
    auto capture = format(Capture, Vp9);
    assert(io(Enc, id, SFmt, capture) == Invalid);
    auto raw = format(Output, P010);
    assert(io(Enc, id, SFmt, raw) == Invalid);
    raw = format(Output, Nv12, 1919, 1080);
    assert(io(Enc, id, SFmt, raw) == Invalid);
    raw = format(Output, Nv12);
    raw.plane[0].stride = UINT32_MAX;
    assert(io(Enc, id, SFmt, raw) == Invalid && sent.empty());

    const bool hevc = codec == Hevc;
    capture = format(Capture, codec);
    raw.plane[0].stride = 1984;
    raw.quantization = 2;
    if (hevc) assert(!io(Enc, id, SFmt, raw)); // raw-first client
    assert(!io(Enc, id, SFmt, capture));
    if (!hevc) {
        uint32_t desc[16] = {1, Output};
        uint32_t sizes[11] = {0, P010};
        auto wide = format(Output, P010);
        assert(io(Enc, id, EnumFmt, desc) == Invalid && io(Enc, id, EnumSizes, sizes) == Invalid);
        assert(io(Enc, id, SFmt, wide) == Invalid);
        assert(!io(Enc, id, SFmt, raw)); // VtHost order
    }
    assert(raw.width == 2048 && raw.height == 1088 && raw.plane[0].stride == 2048);
    assert(!io(Enc, id, GFmt, capture) && capture.width == 1920 && capture.height == 1080);
    assert(capture.quantization == 2 && !capture.plane[0].stride && session->encoder);
    assert(last(HFI_PROP_CODEC, HFI_PORT_NONE).value == (hevc ? HFI_CODEC_ENCODE_HEVC : HFI_CODEC_ENCODE_AVC));
    assert(sent.size() == 2 && sent[0].type == HFI_CMD_OPEN);

    uint32_t rate[51] = {Output, 0, 0, 2, UINT32_MAX};
    assert(!io(Enc, id, SParm, rate) && rate[4] == 240);
    rate[3] = 1001;
    rate[4] = 60000;
    assert(!io(Enc, id, SParm, rate) && rate[3] == 1 && rate[4] == 60);
    uint32_t profile[] = {hevc ? HevcProfile : AvcProfile, hevc ? 2u : 5u};
    assert(io(Enc, id, SCtrl, profile) == Invalid);
    profile[1] = hevc ? 0 : 4;
    assert(!io(Enc, id, SCtrl, profile));
    uint32_t bFrames[] = {BFrames, 1};
    assert(io(Enc, id, SCtrl, bFrames) == Invalid);
    uint32_t bitrate[] = {Bitrate, 8000000};
    assert(!io(Enc, id, SCtrl, bitrate));
    Buffer in = request(id, Output, 4), out = request(id, Capture, 6);
    assert(in.plane.length == raw.plane[0].size && out.plane.length == capture.plane[0].size);
    uint32_t rc[] = {FrameRc, 0};
    assert(io(Enc, id, SCtrl, rc) == Busy);
    auto resized = format(Output, Nv12, 640, 480);
    assert(io(Enc, id, SFmt, resized) == Busy);

    IOMemoryDescriptor input, captures[3];
    input.length = in.plane.length;
    in.frame = 0x123456789LL;
    in.plane.used = 16;
    assert(iris_media_qbuf(Enc, id, &in, &input) == Invalid && !mappings);
    in.plane.used = 2048 * 1088 * 3 / 2;
    in.plane.offset = 64;
    assert(iris_media_qbuf(Enc, id, &in, &input) == Invalid && !mappings);
    in.plane.offset = 0;
    --input.length;
    assert(iris_media_qbuf(Enc, id, &in, &input) == Invalid && !mappings);
    ++input.length;
    failMap = true;
    assert(iris_media_qbuf(Enc, id, &in, &input) == 12 && !mappings);
    failMap = false;
    assert(!iris_media_qbuf(Enc, id, &in, &input));
    assert(iris_media_qbuf(Enc, id, &in, &input) == Busy);
    for (unsigned i : {2u, 0u, 1u}) {
        out.index = i;
        out.plane.user = 0x5000 + i;
        captures[i].length = out.plane.length;
        assert(!iris_media_qbuf(Enc, id, &out, &captures[i]));
    }
    assert(sent.size() == 2 && mappings == 4 && input.flushed == in.plane.used);
    uint32_t src = Output, dst = Capture;
    uint32_t first = hevc ? dst : src, second = hevc ? src : dst;
    assert(!io(Enc, id, StreamOn, first) && clientBuffers(HFI_BUFFER_RAW).empty());
    assert(!io(Enc, id, StreamOn, second));
    assert(sent.back().type == HFI_CMD_BUFFER && sent.back().buffer.type == HFI_BUFFER_RAW);
    assert(!io(Enc, id, StreamOn, first));
    assert(io(Enc, id, SParm, rate) == Busy);
    assert(!io(Enc, id, GParm, rate) && rate[4] == 60);
    assert(last(HFI_PROP_FRAME_RATE, HFI_PORT_BITSTREAM).value == 60u << 16);
    assert(last(HFI_PROP_LEVEL, HFI_PORT_BITSTREAM).value == (hevc ? 7u : 14u)); // 1080p60 defaults
    assert(last(HFI_PROP_RAW_RESOLUTION, HFI_PORT_RAW).value == (1920u << 16 | 1080));
    assert(last(HFI_PROP_COLOR_FORMAT, HFI_PORT_RAW).value == HFI_COLOR_FMT_NV12);
    assert(last(HFI_PROP_PROFILE, HFI_PORT_BITSTREAM).value == profile[1]);
    assert(last(HFI_PROP_LINEAR_STRIDE_SCANLINE, HFI_PORT_RAW).value == (2048u << 16 | 1088));
    assert(last(HFI_PROP_LINEAR_STRIDE_SCANLINE, HFI_PORT_RAW).second == (2048u << 16 | 544));
    assert(last(HFI_PROP_SIGNAL_COLOR_INFO, HFI_PORT_RAW).value == 0x34000003);
    assert(last(HFI_PROP_BITSTREAM_RESOLUTION, HFI_PORT_BITSTREAM).value == (1920u << 16 | 1088));
    assert(last(HFI_PROP_CROP_OFFSETS, HFI_PORT_BITSTREAM).second == 8);
    const auto rawBuffers = clientBuffers(HFI_BUFFER_RAW), coded = clientBuffers(HFI_BUFFER_BITSTREAM);
    assert(rawBuffers.size() == 1 && rawBuffers[0].timestamp == uint64_t(in.frame));
    assert(coded.size() == 3 && coded[0].index == 2 && coded[1].index == 0 && coded[2].index == 1);
    assert(coded[0].buffer_size == out.plane.length && !coded[0].data_size);

    failProperty = HFI_PROP_TOTAL_BITRATE;
    bitrate[1] = 4000000;
    assert(io(Enc, id, SCtrl, bitrate) == IoError);
    failProperty = 0;
    assert(!io(Enc, id, GCtrl, bitrate) && bitrate[1] == 8000000);
    bitrate[1] = 6000000;
    assert(!io(Enc, id, SCtrl, bitrate) && sent.back().value == 6000000);
    uint32_t key[] = {ForceKey, 1};
    assert(!io(Enc, id, SCtrl, key) && sent.back().type == HFI_PROP_REQUEST_SYNC_FRAME);

    respond(HFI_CMD_BUFFER, HFI_PORT_RAW, &rawBuffers[0]);
    auto picture = coded[0];
    picture.timestamp = rawBuffers[0].timestamp;
    picture.data_size = 243;
    picture.data_offset = 64;
    auto stale = picture;
    stale.base_address += 4096;
    respond(HFI_CMD_BUFFER, HFI_PORT_BITSTREAM, &stale);
    respond(HFI_CMD_BUFFER, HFI_PORT_BITSTREAM, &picture, HFI_GEN2_PICTURE_IDR);
    respond(HFI_CMD_BUFFER, HFI_PORT_BITSTREAM, &picture, HFI_GEN2_PICTURE_IDR);
    pump();
    assert(events.size() == 2 && events[0].buffer.type == Output && events[1].id == id);
    const auto returned = events[1].buffer;
    assert(returned.index == 2 && returned.frame == in.frame && returned.flags == Key);
    assert(returned.plane.offset == 64 && returned.plane.used == 307 && returned.plane.user == 0x5002);

    uint32_t cmd[10] = {};
    assert(io(Enc, id, EncoderCmd, cmd) == Busy && session->state == QcomIrisStreaming);
    cmd[0] = 1;
    assert(!io(Enc, id, EncoderCmd, cmd) && sent.back().type == HFI_CMD_DRAIN && sent.back().port == HFI_PORT_RAW);
    assert(io(Enc, id, EncoderCmd, cmd) == Busy);
    respond(HFI_CMD_DRAIN, HFI_PORT_RAW);
    ++in.frame;
    assert(!iris_media_qbuf(Enc, id, &in, &input));
    auto end = coded[1];
    end.flags = HFI_BUF_FW_FLAG_LAST;
    respond(HFI_CMD_BUFFER, HFI_PORT_BITSTREAM, &end);
    pump();
    assert(events.size() == 2 && events[0].buffer.flags == Last && events[1].kind == 2 && events[1].type == 2);
    out.index = 0;
    assert(!iris_media_qbuf(Enc, id, &out, &captures[0]));
    assert(clientBuffers(HFI_BUFFER_RAW).size() == 1 && clientBuffers(HFI_BUFFER_BITSTREAM).size() == 3);
    cmd[0] = 0;
    assert(!io(Enc, id, EncoderCmd, cmd));
    assert(last(HFI_CMD_RESUME, HFI_PORT_RAW).value == HFI_CMD_DRAIN);
    assert(last(HFI_CMD_RESUME, HFI_PORT_BITSTREAM).value == HFI_CMD_DRAIN);
    const auto resumed = clientBuffers(HFI_BUFFER_BITSTREAM);
    assert(resumed.size() == 4 && resumed.back().index == 0); // slot 1 is still owned by firmware
    assert(clientBuffers(HFI_BUFFER_RAW).back().timestamp == uint64_t(in.frame));
    assert(input.flushes == 2 && mappings == 4);
    picture = coded[2];
    picture.data_offset = UINT32_MAX;
    picture.data_size = 2;
    respond(HFI_CMD_BUFFER, HFI_PORT_BITSTREAM, &picture);
    pump();
    assert(events.size() == 1 && events[0].buffer.flags == Error && events[0].buffer.plane.used == 0);

    // Drain again, then restart just the raw port, with a replacement descriptor at the same index.
    const auto nextInput = clientBuffers(HFI_BUFFER_RAW).back();
    respond(HFI_CMD_BUFFER, HFI_PORT_RAW, &nextInput);
    cmd[0] = 1;
    assert(!io(Enc, id, EncoderCmd, cmd));
    respond(HFI_CMD_DRAIN, HFI_PORT_RAW);
    respond(HFI_CMD_BUFFER, HFI_PORT_BITSTREAM, &end);
    pump();
    assert(events.size() == 3 && events[1].buffer.flags == Last && events[2].type == 2);
    closingId = id;
    assert(!io(Enc, id, StreamOff, src));
    assert(io(Enc, id, SFmt, resized) == Busy);
    auto full = format(Output, Nv12);
    full.plane[0].stride = 2048;
    full.quantization = 1;
    assert(!io(Enc, id, SFmt, full) && !io(Enc, id, StreamOn, src));
    assert(last(HFI_PROP_SIGNAL_COLOR_INFO, HFI_PORT_RAW).value == 0x36000003);
    assert(!session->sub_state && session->state == QcomIrisStreaming);
    IOMemoryDescriptor replacement;
    replacement.length = input.length;
    assert(!iris_media_qbuf(Enc, id, &in, &replacement) && mappings == 4);
    assert(clientBuffers(HFI_BUFFER_RAW).back().base_address != nextInput.base_address);
    assert(!io(Enc, id, StreamOff, src));
    uint32_t freeRaw[] = {0, Output, UserPtr, 0, 0};
    assert(!io(Enc, id, ReqBufs, freeRaw) && mappings == 3);
    assert(!iris_media_close(Enc, id) && !session && !mappings && !allocations);
    closingId = 0;
}

static void encode4k60(uint32_t codec, bool explicitLevel) {
    sent.clear();
    uint32_t id;
    assert(!iris_media_open(Enc, &id));
    auto coded = format(Capture, codec, 3840, 2160);
    auto raw = format(Output, Nv12, 3840, 2160);
    assert(!io(Enc, id, SFmt, coded) && !io(Enc, id, SFmt, raw));
    uint32_t rate[51] = {Output, 0, 0, 1, 60};
    uint32_t bitrate[] = {Bitrate, 32000000};
    assert(!io(Enc, id, SParm, rate) && !io(Enc, id, SCtrl, bitrate));

    const bool hevc = codec == Hevc;
    // V4L2 menu indices. A client may explicitly request HEVC 5.2 or AVC 6.0.
    uint32_t level[] = {hevc ? HevcLevel : AvcLevel, hevc ? 9u : 17u};
    if (explicitLevel) assert(!io(Enc, id, SCtrl, level));
    const uint32_t defaultLevel = hevc ? 8u : 16u; // HEVC 5.1, AVC 5.2
    const uint32_t expectedLevel = explicitLevel ? level[1] : defaultLevel;
    assert(request(id, Output, 4).plane.length == 3840 * 2176 * 3 / 2);
    assert(request(id, Capture, 6).plane.length == 3840 * 2176 * 3 / 4);
    uint32_t first = hevc ? Capture : Output, second = hevc ? Output : Capture;
    for (uint32_t port : {first, second}) {
        assert(!io(Enc, id, StreamOn, port));
        const auto &packet = last(HFI_PROP_LEVEL, HFI_PORT_BITSTREAM);
        assert(packet.payloadType == HFI_PAYLOAD_U32_ENUM && packet.value == expectedLevel);
    }
    const auto &fps = last(HFI_PROP_FRAME_RATE, HFI_PORT_BITSTREAM);
    assert(fps.payloadType == HFI_PAYLOAD_Q16 && fps.value == 60u << 16);
    assert(last(HFI_PROP_TOTAL_BITRATE, HFI_PORT_RAW).value == bitrate[1]);
    assert(last(HFI_PROP_STAGE, HFI_PORT_NONE).value == 2);
    assert(last(HFI_PROP_RAW_RESOLUTION, HFI_PORT_RAW).value == (3840u << 16 | 2160));
    assert(last(HFI_PROP_BITSTREAM_RESOLUTION, HFI_PORT_BITSTREAM).value == (3840u << 16 | (hevc ? 2176u : 2160u)));
    assert(last(HFI_PROP_CROP_OFFSETS, HFI_PORT_BITSTREAM).second == (hevc ? 16u : 0u));
    assert(!iris_media_close(Enc, id) && !session && !mappings && !allocations);
}

static void encodeMain10(bool hdr10) {
    sent.clear();
    uint32_t id;
    assert(!iris_media_open(Enc, &id));
    auto capture = format(Capture, Hevc, 3840, 2160);
    assert(!io(Enc, id, SFmt, capture));
    const uint32_t mainSize = capture.plane[0].size;
    assert(mainSize == 3840 * 2176 * 3 / 4);
    uint32_t desc[16] = {1, Output};
    uint32_t sizes[11] = {0, P010};
    assert(!io(Enc, id, EnumFmt, desc) && desc[11] == P010 && !desc[2]);
    desc[0] = 2;
    assert(io(Enc, id, EnumFmt, desc) == Invalid);
    assert(!io(Enc, id, EnumSizes, sizes) && sizes[5] == 2 && sizes[8] == 2);

    // Exercise both a padded Main10 surface and a late upgrade from a negotiated NV12 layout.
    auto raw = format(Output, P010, 3840, 2160);
    raw.plane[0].stride = hdr10 ? 7680 : 7808;
    raw.quantization = 2;
    if (hdr10) {
        auto nv12 = format(Output, Nv12, 3840, 2160);
        nv12.quantization = 2;
        assert(!io(Enc, id, SFmt, nv12) && nv12.plane[0].size == 3840 * 2176 * 3 / 2);
        raw.colorspace = 10;
        raw.ycbcr = 6;
        raw.xfer = 7;
        auto invalid = raw;
        invalid.quantization = 1;
        assert(io(Enc, id, SFmt, invalid) == Invalid);
        invalid = raw;
        invalid.ycbcr = 0;
        assert(io(Enc, id, SFmt, invalid) == Invalid);
        invalid = raw;
        invalid.fourcc = Nv12;
        assert(io(Enc, id, SFmt, invalid) == Invalid);
        assert(!io(Enc, id, GFmt, nv12) && nv12.fourcc == Nv12 && !nv12.xfer);
    }
    const uint32_t stride = hdr10 ? 7680 : 7936;
    const uint32_t rawSize = stride * 2176 * 3 / 2;
    const uint32_t codedSize = (mainSize * 5 / 4 + 4095) & ~4095u;
    assert(!io(Enc, id, SFmt, raw) && raw.fourcc == P010 && raw.planes == 1);
    assert(raw.width == stride / 2 && raw.height == 2176 && raw.plane[0].stride == stride);
    assert(raw.plane[0].size == rawSize);
    assert(!io(Enc, id, GFmt, raw) && !io(Enc, id, GFmt, capture));
    assert(capture.width == 3840 && capture.height == 2160 && capture.plane[0].size == codedSize);
    for (const Format &f : {raw, capture}) {
        assert(f.quantization == 2 && f.colorspace == (hdr10 ? 10u : 0u));
        assert(f.ycbcr == (hdr10 ? 6 : 0) && f.xfer == (hdr10 ? 7 : 0));
    }
    uint32_t rate[51] = {Output, 0, 0, 1, 60};
    uint32_t profile[] = {HevcProfile, 0};
    uint32_t minQp[] = {HevcMinQp, 18};
    assert(!io(Enc, id, SParm, rate));
    assert(io(Enc, id, SCtrl, profile) == Invalid);
    assert(!io(Enc, id, GCtrl, profile) && profile[1] == 2);
    assert(!io(Enc, id, SCtrl, profile));
    assert(!io(Enc, id, SCtrl, minQp));

    auto in = request(id, Output, 4);
    auto nv12 = format(Output, Nv12, 3840, 2160);
    nv12.plane[0].stride = stride; // identical byte pitch, different depth and coded buffer size
    assert(io(Enc, id, SFmt, nv12) == Busy);
    auto out = request(id, Capture, 6);
    assert(in.plane.length == rawSize && out.plane.length == codedSize);
    IOMemoryDescriptor input, output;
    input.length = rawSize;
    output.length = codedSize;
    in.frame = 42;
    in.plane.used = rawSize / 2;
    assert(iris_media_qbuf(Enc, id, &in, &input) == Invalid && !mappings);
    in.plane.used = rawSize;
    assert(!iris_media_qbuf(Enc, id, &out, &output));
    uint32_t src = Output, dst = Capture;
    assert(!io(Enc, id, StreamOn, src) && !io(Enc, id, StreamOn, dst));
    assert(last(HFI_PROP_PROFILE, HFI_PORT_BITSTREAM).value == 2);
    // Only Gen2 uses the HEVC 10-bit QpBdOffset of 12 for each of I/P/B.
    assert(last(HFI_PROP_MIN_QP_PACKED, HFI_PORT_BITSTREAM).value == 0x071e1e1eu);
    assert(!io(Enc, id, GCtrl, minQp) && minQp[1] == 18);
    assert(last(HFI_PROP_LEVEL, HFI_PORT_BITSTREAM).value == 8);
    assert(last(HFI_PROP_FRAME_RATE, HFI_PORT_BITSTREAM).value == 60u << 16);
    assert(last(HFI_PROP_RAW_RESOLUTION, HFI_PORT_RAW).value == (3840u << 16 | 2160));
    assert(last(HFI_PROP_CROP_OFFSETS, HFI_PORT_BITSTREAM).second == 16);
    assert(last(HFI_PROP_COLOR_FORMAT, HFI_PORT_RAW).value == HFI_COLOR_FMT_P010);
    // set_format takes bytes. Gen2 encodes the padded sample count in the high 16 bits.
    assert(session->enc_stride == stride && session->src_width == stride / 2);
    const auto &rows = last(HFI_PROP_LINEAR_STRIDE_SCANLINE, HFI_PORT_RAW);
    const uint32_t pixels = stride / 2;
    assert(rows.value == (pixels << 16 | 2176) && rows.second == (pixels << 16 | 1088));
    const auto &color = last(HFI_PROP_SIGNAL_COLOR_INFO, HFI_PORT_RAW);
    // Limited range, with primaries 9, transfer 16 and matrix 9 only for HDR10.
    assert(color.payloadType == HFI_PAYLOAD_32_PACKED && color.value == (hdr10 ? 0x35091009u : 0x34000003u));

    assert(!iris_media_qbuf(Enc, id, &in, &input) && input.flushed == rawSize);
    const auto frames = clientBuffers(HFI_BUFFER_RAW);
    auto coded = clientBuffers(HFI_BUFFER_BITSTREAM);
    assert(frames.size() == 1 && frames[0].data_size == rawSize && frames[0].buffer_size == rawSize);
    assert(coded.size() == 1 && coded[0].buffer_size == codedSize);
    coded[0].timestamp = frames[0].timestamp;
    coded[0].data_size = 512;
    respond(HFI_CMD_BUFFER, HFI_PORT_RAW, &frames[0]);
    respond(HFI_CMD_BUFFER, HFI_PORT_BITSTREAM, &coded[0], HFI_GEN2_PICTURE_IDR);
    pump();
    assert(events.size() == 2 && events[0].buffer.type == Output && events[1].buffer.type == Capture);
    assert(events[1].buffer.frame == in.frame && events[1].buffer.flags == Key && events[1].buffer.plane.used == 512);

    // Either USERPTR pool pins the layout. Releasing both permits a return to Main without stale HDR tags.
    assert(!io(Enc, id, StreamOff, src) && !io(Enc, id, StreamOff, dst));
    uint32_t release[] = {0, Output, UserPtr, 0, 0};
    assert(!io(Enc, id, ReqBufs, release) && io(Enc, id, SFmt, nv12) == Busy);
    release[1] = Capture;
    assert(!io(Enc, id, ReqBufs, release) && !mappings);
    nv12.plane[0].stride = 3840;
    assert(!io(Enc, id, SFmt, nv12) && nv12.plane[0].size == 3840 * 2176 * 3 / 2);
    assert(!io(Enc, id, GFmt, capture) && capture.plane[0].size == mainSize);
    assert(!capture.colorspace && !capture.ycbcr && !capture.xfer && !session->color_described);
    assert(!io(Enc, id, GCtrl, profile) && !profile[1]);
    assert(!iris_media_close(Enc, id) && !session && !mappings && !allocations);
}

static void partialStart() {
    sent.clear();
    uint32_t id;
    assert(!iris_media_open(Enc, &id));
    auto f = format(Capture, H264);
    assert(!io(Enc, id, SFmt, f));
    auto buffer = request(id, Capture, 2);
    IOMemoryDescriptor memory[2];
    for (unsigned i = 0; i < 2; ++i) {
        memory[i].length = buffer.plane.length;
        buffer.index = i;
        assert(!iris_media_qbuf(Enc, id, &buffer, &memory[i]));
    }
    failCapture = 2;
    uint32_t dst = Capture;
    assert(io(Enc, id, StreamOn, dst) == IoError && io(Enc, id, StreamOn, dst) == IoError);
    assert(clientBuffers(HFI_BUFFER_BITSTREAM).size() == 1 && mappings == 2);
    pump();
    assert(events.size() == 1 && !events[0].kind && events[0].id == id);
    assert(!iris_media_close(Enc, id) && !session && !mappings && !allocations);
}

static void failedSetup() {
    sent.clear();
    uint32_t id;
    assert(!iris_media_open(Enc, &id));
    auto f = format(Capture, Hevc);
    assert(!io(Enc, id, SFmt, f));
    request(id, Output, 4);
    failProperty = HFI_PROP_TOTAL_BITRATE;
    uint32_t src = Output;
    assert(io(Enc, id, StreamOn, src) == IoError);
    failProperty = 0;
    for (const auto &p : sent) assert(p.type != HFI_CMD_START);
    pump();
    assert(events.size() == 1 && !events[0].kind && events[0].id == id);
    assert(!iris_media_close(Enc, id) && !session && !mappings && !allocations);
}

int main() {
    assert(iris_media_devices() == 2 && iris_media_is_up(Enc));
    iris_media_set_sink(Enc, sink, nullptr);
    iris_media_set_sink(Dec, sink, nullptr);
    checkFormats();
    failedSetup();
    for (auto codec : {H264, Hevc}) {
        encode4k60(codec, false);
        encode4k60(codec, true);
        encode(codec);
    }
    encodeMain10(false);
    encodeMain10(true);
    partialStart();
    puts("PASS Q8B IrisMedia Gen2 formats, AVC/HEVC 1080p60 and 4K60 packets, P010 Main10/HDR10, "
         "range, USERPTR, offsets, drain, retry and teardown");
}
