// SPDX-License-Identifier: GPL-2.0-only
// The replay driver includes the pinned guest and firmware from QcomIris/tests/vthost_host.cpp.
#include <functional>
#include "../runtime/qcom_macos_hdr10.h"

// SPS from a local x265 Main10 3840x2160p60 fixture, VUI 9/16/9.
static constexpr uint8_t kMain10Sps[] = {
    0x42, 0x01, 0x01, 0x22, 0x20, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00,
    0x03, 0x00, 0x00, 0x03, 0x00, 0x99, 0xa0, 0x01, 0xe0, 0x20, 0x02, 0x1c,
    0x4d, 0x96, 0xe9, 0x29, 0x30, 0xbc, 0x05, 0xa8, 0x48, 0x80, 0x48, 0x20,
    0x00, 0x00, 0x03, 0x00, 0x20, 0x00, 0x00, 0x07, 0x81,
};
static constexpr uint8_t kMastering[24] = {
    0x21, 0x34, 0x9b, 0xaa, 0x19, 0x96, 0x08, 0xfc, 0x8a, 0x48, 0x39, 0x08,
    0x3d, 0x13, 0x40, 0x42, 0x00, 0x98, 0x96, 0x80, 0x00, 0x00, 0x00, 0x32,
};
static constexpr uint8_t kLight[4] = {0x03, 0xe8, 0x01, 0x90};

struct GuestHarness;
struct qcom_iris_session;
struct FwBuf;
static void checkQcomMacosCapabilities(GuestHarness &guest);
static void encoderRawDone(qcom_iris_session *session, const FwBuf &input);
static bool directModeTest;
static bool rejectSurfaceMap;
static bool holdDecodeWindow;   // guarded by gDeviceLock
#define main copyModeReplay
#include "vt_fixture.inc"
#undef main

static bool ready = true;
static bool limited = false;
extern "C" volatile uint32_t radxa_q8b_iris_frames[4];
extern "C" char vt_host_trace[64][112];
extern "C" volatile uint32_t vt_host_trace_count;

// Called under gDeviceLock by the simulated firmware, before it emits the bitstream.
static FwBuf lastRaw;
static bool holdRaw;
static void encoderRawDone(qcom_iris_session *session, const FwBuf &input) {
    lastRaw = input;
    if (holdRaw) {
        IOLockWakeup(&gDeviceLock, &lastRaw, false);
        return;
    }
    fwDeliverBufferDone(session, HFI_BUFFER_RAW, HFI_PORT_RAW, input.index, input.addr, 0, 0, input.timestamp, 0);
}

bool qcomMacosDeviceReady() { return ready && QcomIrisDeviceReady(); }

bool qcomMacosBootArg(const char *arg, void *dst, int length) {
    if (directModeTest && !strcmp(arg, "vt-direct")) return false;  // use VtHost's production default
    if (length >= 4 && (!strcmp(arg, "vt-av1") ||
                        (limited && (!strcmp(arg, "vt-hevc") || !strcmp(arg, "vt-vp9"))))) {
        const int enabled = !strcmp(arg, "vt-av1");
        memcpy(dst, &enabled, sizeof enabled);
        return true;
    }
    return PE_parse_boot_argn(arg, dst, length);
}

static void savePropertyList(const GuestMsg &msg, uint32_t key, const char *file) {
    Param plist;
    CHECK(param(msg.raw.data(), uint32_t(msg.raw.size()), key, plist) && plist.type == cc("=pls"));
    FILE *fp = fopen(file, "wb");
    CHECK(fp && fwrite(plist.value, 1, plist.size, fp) == plist.size);
    CHECK(fclose(fp) == 0);
}

// Extract the sample description from the first Eemt. The small fixture's datv is a single
// bplist00 data object with a one-byte extended length. Reuse its bytes for the decoder.
static std::vector<uint8_t> sampleDescription(const std::vector<uint8_t> &sample, uint32_t codec,
                                              uint16_t width, uint16_t height) {
    Atom node = {0, sample.data(), uint32_t(sample.size())};
    for (uint32_t tag : {cc("sbuf"), cc("fdsc"), cc("extn"), cc("dict"), cc("keyv"),
                         cc("dict"), cc("keyv"), cc("datv")})
        CHECK(find(node.body, node.size, tag, node));
    CHECK(node.size >= 11 && !memcmp(node.body, "bplist00", 8));
    CHECK(node.body[8] == 0x4f && node.body[9] == 0x10 && node.body[10] <= node.size - 11);
    return makeImageDesc(codec, width, height, codec == cc("avc1") ? cc("avcC") : cc("hvcC"),
                         node.body + 11, node.body[10]);
}

// Drive the same efrm path with returned pool surfaces and inspect the actual RAW
// USERPTRs, including the nonzero plane offset and the bytes flushed per QBUF.
static void check4kInputs(GuestHarness &g, uint32_t codec, bool hdr, const std::function<void(unsigned, uint32_t)> &send) {
    constexpr uint32_t width = 3840, height = 2160, rows = 2176;
    const uint32_t stride = hdr ? 7680 : width;
    const uint32_t yBytes = stride * rows, rawBytes = yBytes + stride * 1088;
    const uint32_t format = hdr ? cc("x420") : (codec == cc("avc1") ? cc("420v") : cc("420f"));
    const char bottom[] = "ExtendedPixelsBottom";
    CHECK(g.epbaCount == 1);
    CHECK(containsBytes(g.lastEpbaRaw, reinterpret_cast<const uint8_t *>(bottom), sizeof bottom - 1) == directModeTest);
    const uint32_t firstLog = vt_host_trace_count;
    auto make = [&](uint32_t id) { return createSurface(id, format, width, height, true); };
    auto *visible = make(900);
    auto *padded = make(901);
    padded->height = rows;
    auto submit = [&](unsigned i, FakeSurface *surface, bool aligned, unsigned uses = 1) {
        const bool direct = directModeTest && aligned;
        const uint8_t y = uint8_t(16 + i), uv = uint8_t(144 + i);
        surface->mem[surface->plane0Off] = y;
        surface->mem[surface->plane1Off] = uv;
        send(i, surface->id);
        g.waitCondition([&] { return g.eemtCount >= i + 1; });
        CHECK(!g.lastEemtErr && g.eemtCount == i + 1);
        IOLockLock(&gDeviceLock);
        CHECK(gFwSessions.size() == 1 && lastRaw.timestamp == i + 1);
        const FwSession &fw = gFwSessions.begin()->second;
        // HFI uses samples, while the memory and USERPTR sizes use bytes.
        CHECK(fw.sawFrameRate == (60u << 16) && fw.sawStrideScanline == ((width << 16) | rows));
        if (hdr) {
            CHECK(fw.colorFormat == HFI_COLOR_FMT_P010 && fw.sawProfile == 2);
            CHECK(fw.sawSignalColorInfo == 0x35091009);
        }
        CHECK(lastRaw.size == rawBytes && lastRaw.data_size == rawBytes);
        CHECK(fw.lastInputData.size() == rawBytes && fw.lastInputData[0] == y && fw.lastInputData[yBytes] == uv);
        const auto &mapping = gIovaMap.at(uint32_t(lastRaw.addr));
        CHECK(mapping.bytes == rawBytes && mapping.desc->refs == 2);
        CHECK(mapping.desc->ownsBacking == !direct);
        if (direct) {
            CHECK(mapping.cpu == surface->mem + surface->plane0Off);
            CHECK(mapping.desc->flushes == uses && mapping.desc->flushed == uint64_t(rawBytes) * uses);
        } else {
            CHECK(fw.lastInputData[stride * height] == 0);
            CHECK(fw.lastInputData[yBytes + stride * (height / 2) + (hdr ? 1 : 0)] == 0x80);
        }
        const uint32_t iova = mapping.iova;
        IOLockUnlock(&gDeviceLock);
        return iova;
    };
    const uint32_t first = submit(0, visible, true);
    const uint32_t second = submit(1, padded, true);
    const uint32_t again = submit(2, visible, true, 2);
    if (directModeTest) CHECK(first != second && first == again);
    auto *shortTail = make(902);
    --shortTail->size;
    submit(3, shortTail, false);
    auto *packed = make(903);
    packed->plane1Off = packed->plane0Off + stride * height;
    submit(4, packed, false);
    auto *unaligned = make(904);
    unaligned->plane0Off -= 64;
    unaligned->plane1Off -= 64;
    submit(5, unaligned, false);
    auto *refused = make(905);
    IOLockLock(&gDeviceLock);
    rejectSurfaceMap = directModeTest;
    IOLockUnlock(&gDeviceLock);
    submit(6, refused, false);
    CHECK(!rejectSurfaceMap);
    submit(7, refused, true);
    auto *zeroOffset = make(906);
    zeroOffset->plane0Off = 0;
    zeroOffset->plane1Off = yBytes;
    submit(8, zeroOffset, true);
    auto *wide = createSurface(907, format, width + 128, height, true);
    wide->width = width;
    submit(9, wide, false);
    submit(10, make(908), true);
    if (directModeTest) {
        // Hold the last RAW completion across CAPTURE. VT must not see Eemt yet.
        IOLockLock(&gDeviceLock);
        holdRaw = true;
        IOLockUnlock(&gDeviceLock);
        auto *held = make(909);
        send(11, held->id);
        IOLockLock(&gDeviceLock);
        uint64_t deadline;
        clock_interval_to_deadline(2000, kMillisecondScale, &deadline);
        while (lastRaw.timestamp != 12)
            CHECK(IOLockSleepDeadline(&gDeviceLock, &lastRaw, deadline, THREAD_UNINT) != THREAD_TIMED_OUT);
        CHECK(iovaToCpu(lastRaw.addr) == held->mem + held->plane0Off && held->refCount == 1);
        IOLockUnlock(&gDeviceLock);
        {
            std::unique_lock<std::mutex> lock(g.mu);
            CHECK(!g.cv.wait_for(lock, std::chrono::milliseconds(30), [&] { return g.eemtCount > 11; }));
        }
        IOLockLock(&gDeviceLock);
        holdRaw = false;
        encoderRawDone(findCoreSession(gFwSessions.begin()->first), lastRaw);
        IOLockUnlock(&gDeviceLock);
        g.waitCondition([&] { return g.eemtCount == 12; });
    } else submit(11, make(909), true);
    unsigned layouts = 0, markers = 0;
    CHECK(vt_host_trace_count - firstLog <= 64);
    for (uint32_t i = firstLog; i < vt_host_trace_count; ++i) {
        const char *line = vt_host_trace[i % 64];
        if (strstr(line, "enc 3840x2160")) ++layouts;
        if (strstr(line, directModeTest ? "direct=1" : "direct=0")) ++markers;
    }
    CHECK(layouts == 1 && markers == 1);
    printf("PASS: 4K60 %s, %s\n", hdr ? "HDR10 x420" : (format == cc("420v") ? "420v" : "420f"),
           directModeTest ? "direct, reuse, flush, fallback and delayed RAW" : "forced copy");
}

// Match qcom_macos_video.c's burst and session boundary. Only compressed samples cross from encode to decode.
static void roundTrip(GuestHarness &g, uint32_t codec, uint16_t width, uint16_t height, bool hdr = false) {
    constexpr unsigned frames = 12;
    const uint32_t in = vt_host_frames_in, out = vt_host_frames_out;
    const unsigned index = codec == cc("avc1") ? 0 : 1;
    const uint32_t encoded = radxa_q8b_iris_frames[index], decoded = radxa_q8b_iris_frames[index + 2];
    uint8_t uuid[16] = {0x78};
    auto packet = [&](uint32_t type) {
        std::vector<uint8_t> msg(HeaderBytes);
        Writer w(msg.data(), uint32_t(msg.size()));
        w.header(type, FlagRequest, uuid, g.nextReq++);
        return msg;
    };
    auto submit = [&](const std::vector<uint8_t> &msg, uint32_t id = 0, int32_t expected = 0) {
        Header h;
        CHECK(header(msg.data(), uint32_t(msg.size()), h));
        CHECK(vt_host_message(g.host, msg.data(), uint32_t(msg.size()), &id, id ? 1 : 0) == 0);
        const GuestMsg reply = g.waitReply(h.type, h.request);
        int32_t err = -1;
        CHECK(paramS32(reply.raw.data(), uint32_t(reply.raw.size()), cc(",err"), err) && err == expected);
    };
    auto open = [&](uint32_t type) {
        auto msg = packet(type);
        uint8_t cod[4];
        put32(cod, codec);
        appendRawPara(msg, cc(",cod"), cc("=s32"), cod, sizeof cod);
        submit(msg);
    };
    auto hardware = [&](uint32_t type, const char *name, const char *file) {
        uint8_t buf[256];
        const uint64_t req = g.nextReq++;
        Plist p;
        Writer w(buf, sizeof buf);
        w.header(type, FlagRequest, uuid, req);
        w.plist(cc(",key"), p, p.string(name));
        CHECK(w.ok() && vt_host_message(g.host, buf, w.size(), nullptr, 0) == 0);
        savePropertyList(g.waitReply(type, req), cc(",val"), file);
    };
    g.resetStats();
    open(cc("+enc"));
    uint8_t size[8];
    put32(size, width);
    put32(size + 4, height);
    auto start = packet(cc("esta"));
    appendRawPara(start, cc(",vdi"), cc("=dat"), size, sizeof size);
    submit(start);
    if (hdr) {
        auto set = [&](const char *name, const void *bytes, uint32_t length = 0, int32_t expected = 0) {
            std::vector<uint8_t> msg(384);
            Writer w(msg.data(), uint32_t(msg.size()));
            Plist key, value;
            w.header(cc("eset"), FlagRequest, uuid, g.nextReq++);
            w.plist(cc(",key"), key, key.string(name));
            int v = length ? value.data(static_cast<const uint8_t *>(bytes), length) : value.string(static_cast<const char *>(bytes));
            w.plist(cc(",val"), value, v);
            CHECK(w.ok());
            msg.resize(w.size());
            submit(msg, 0, expected);
        };
        set("ProfileLevel", "HEVC_Main10_AutoLevel");
        // A prepare can precede the guest's final color properties.
        submit(packet(cc("epfr")));
        set("ColorPrimaries", "ITU_R_2020");
        set("TransferFunction", "SMPTE_ST_2084_PQ");
        set("YCbCrMatrix", "ITU_R_2020");
        set("MasteringDisplayColorVolume", kMastering, 23, -12902);
        set("MasteringDisplayColorVolume", kMastering, 24);
        set("ContentLightLevelInfo", kLight, 4);
    }
    // macOS requests the layout before setting the expected frame rate.
    const unsigned rate = width == 3840 ? 60 : 30;
    if (rate == 60) {
        std::vector<uint8_t> msg(256);
        Writer w(msg.data(), uint32_t(msg.size()));
        Plist key, value;
        w.header(cc("eset"), FlagRequest, uuid, g.nextReq++);
        w.plist(cc(",key"), key, key.string("ExpectedFrameRate"));
        w.plist(cc(",val"), value, value.integer(rate));
        CHECK(w.ok());
        msg.resize(w.size());
        submit(msg);
        if (codec == cc("avc1")) {
            submit(packet(cc("epfr")));
            submit(packet(cc("epfr")));
        }
    }
    hardware(cc("ecop"), "UsingHardwareAcceleratedVideoEncoder", "encoder.hw");
    auto sendFrame = [&](unsigned i, uint32_t id) {
        auto msg = packet(cc("efrm"));
        uint8_t frame[16] = {}, pts[24] = {}, duration[24] = {};
        put64(frame, i + 1);
        put64(pts, rate + i);
        put32(pts + 8, rate);
        put32(pts + 12, 1);
        memcpy(duration, pts, sizeof pts);
        put64(duration, 1);
        appendRawPara(msg, cc(",frm"), cc("=s64"), frame, 8);
        appendRawPara(msg, cc(",uui"), cc("=uui"), frame, 16);
        appendRawPara(msg, cc(",pts"), cc("=dat"), pts, 24);
        appendRawPara(msg, cc(",dur"), cc("=dat"), duration, 24);
        submit(msg, id);
    };
    if (width == 3840) {
        check4kInputs(g, codec, hdr, sendFrame);
    } else {
        for (unsigned i = 0; i < frames; ++i) {
            createSurface(900 + i, cc("420v"), width, height);
            sendFrame(i, 900 + i);
        }
    }
    submit(packet(cc("ecfr")));
    submit(packet(cc("einv")));
    g.sendSimple(cc("-enc"), uuid);
    destroyAllSurfaces();
    CHECK(g.eemtCount == frames && g.efdsCount == 1 && gIovaMap.empty());
    std::vector<std::vector<uint8_t>> samples;
    for (const auto &msg : g.received) {
        if (hdr && msg.h.type == cc("Efds")) savePropertyList(msg, cc(",ext"), "hdr10.ext");
        if (msg.h.type != cc("Eemt")) continue;
        Param sbf;
        CHECK(param(msg.raw.data(), uint32_t(msg.raw.size()), cc(",sbf"), sbf));
        samples.emplace_back(sbf.value, sbf.value + sbf.size);
        Atom sample, timing;
        CHECK(find(sbf.value, sbf.size, cc("sbuf"), sample));
        CHECK(find(sample.body, sample.size, cc("stia"), timing) && timing.size == 72);
        uint64_t pts, duration;
        memcpy(&duration, timing.body, 8);
        memcpy(&pts, timing.body + 24, 8);
        CHECK(duration == 1 && pts == rate - 1 + samples.size());
    }
    CHECK(samples.size() == frames);
    if (hdr) {
        Atom sample, data;
        CHECK(find(samples[0].data(), uint32_t(samples[0].size()), cc("sbuf"), sample));
        CHECK(find(sample.body, sample.size, cc("sdat"), data) && data.size > 6);
        const uint32_t bytes = be32(data.body);
        CHECK(bytes <= data.size - 4 && qcom_macos_hdr10_sei(data.body + 4, bytes, kMastering, kLight) == 3);
        CHECK(qcom_macos_hdr10_sps(kMain10Sps, sizeof kMain10Sps));
        const uint8_t depths[] = {0xfd, 0xfa, 0xfa, 0, 0, 0x0f, 3};
        CHECK(containsBytes(samples[0], depths, sizeof depths));
    }
    g.resetStats();
    g.poolWidth = width;
    g.poolHeight = height;
    g.poolFormat = hdr ? cc("x420") : cc("420v");
    gNextDecBitDepth = hdr ? 0x000a000a : 0x00080008;
    ++uuid[0];
    open(cc("+dec"));
    auto desc = sampleDescription(samples.front(), codec, width, height);
    auto decode = packet(cc("dsta"));
    appendRawPara(decode, cc(",fds"), cc("=fds"), desc.data(), uint32_t(desc.size()));
    submit(decode);
    hardware(cc("dcop"), "UsingHardwareAcceleratedVideoDecoder", "decoder.hw");
    IOLockLock(&gDeviceLock);
    holdDecodeWindow = width == 3840;
    IOLockUnlock(&gDeviceLock);
    for (unsigned i = 0; i < frames; ++i) {
        auto msg = packet(cc("dfrm"));
        uint8_t frame[8], flags[4];
        put64(frame, i + 1);
        put32(flags, 1);
        appendRawPara(msg, cc(",frm"), cc("=s64"), frame, 8);
        appendRawPara(msg, cc(",dfl"), cc("=s32"), flags, 4);
        appendRawPara(msg, cc(",sbf"), cc("=sbf"), samples[i].data(), uint32_t(samples[i].size()));
        submit(msg);
        if (width == 3840 && i == 3) {
            IOLockLock(&gDeviceLock);
            CHECK(holdDecodeWindow && gFwSessions.size() == 1);
            CHECK(gFwSessions.begin()->second.pendingInputs.size() == 3);
            IOLockUnlock(&gDeviceLock);
        }
    }
    submit(packet(cc("dfin")));
    submit(packet(cc("dinv")));
    g.sendSimple(cc("-dec"), uuid);
    destroyAllSurfaces();
    CHECK(g.demtCount == frames && !g.demtDropCount && gIovaMap.empty() && gFwSessions.empty());
    gNextDecBitDepth = 0x00080008;
    if (directModeTest) CHECK(g.dbufCount > frames);  // CAPTURE preallocates the initial pool
    CHECK(vt_host_frames_in - in == 2 * frames && vt_host_frames_out - out == 2 * frames);
    CHECK(radxa_q8b_iris_frames[index] - encoded == frames && radxa_q8b_iris_frames[index + 2] - decoded == frames);
    printf("PASS: %s %ux%u 12 Eemt samples -> 12 Demt replies\n", codec == cc("avc1") ? "AVC" : "HEVC", width, height);
}

static void checkQcomMacosCapabilities(GuestHarness &g) {
    const uint8_t uuid[16] = {0x37};
    auto status = [&](uint32_t type, uint64_t request) {
        auto reply = g.waitReply(type, request);
        int32_t error = 0;
        CHECK(paramS32(reply.raw.data(), uint32_t(reply.raw.size()), cc(",err"), error));
        return error;
    };
    auto create = [&](uint32_t type, uint32_t codec) {
        uint8_t buf[128];
        const uint64_t req = g.nextReq++;
        Writer w(buf, sizeof buf);
        w.header(type, FlagRequest, uuid, req);
        if (codec) w.u32(cc(",cod"), codec);
        CHECK(w.ok() && vt_host_message(g.host, buf, w.size(), nullptr, 0) == 0);
        return status(type, req);
    };
    auto lists = [&](const char *decFile, const char *encFile) {
        savePropertyList(g.waitReply(cc("decs"), g.sendSimple(cc("decs"), uuid)), cc(",dec"), decFile);
        savePropertyList(g.waitReply(cc("encs"), g.sendSimple(cc("encs"), uuid)), cc(",enc"), encFile);
    };
    const uint32_t before = vt_host_sessions;
    lists("ready.dec", "ready.enc");
    ready = false;
    CHECK(!vt_host_available());
    lists("offline.dec", "offline.enc");
    CHECK(create(cc("+enc"), cc("avc1")) == -12908);
    CHECK(create(cc("+dec"), cc("avc1")) == -12906);
    ready = true;
    limited = true;
    lists("limited.dec", "limited.enc");
    CHECK(create(cc("+enc"), cc("hvc1")) == -12908);
    CHECK(create(cc("+dec"), cc("hev1")) == -12906);
    CHECK(create(cc("+dec"), cc("vp09")) == -12906);
    limited = false;
    CHECK(create(cc("+enc"), 0) == -12902);
    CHECK(create(cc("+dec"), cc("av01")) == -12906);
    for (uint32_t codec : {cc("vp09"), cc("av01"), cc("jpeg")})
        CHECK(create(cc("+enc"), codec) == -12908);
    CHECK(vt_host_sessions == before);

    CHECK(create(cc("+dec"), cc("hev1")) == 0);
    CHECK(status(cc("esta"), g.sendSimple(cc("esta"), uuid)) == -12903);
    CHECK(create(cc("+enc"), cc("hvc1")) == -12903);
    for (uint32_t codec : {cc("av01"), cc("avc1"), cc("hvc1")}) {
        const auto desc = makeImageDesc(codec, 640, 480, cc("av1C"), nullptr, 0);
        std::vector<uint8_t> msg(48);
        const uint64_t req = g.nextReq++;
        Writer w(msg.data(), uint32_t(msg.size()));
        w.header(cc("dsta"), FlagRequest, uuid, req);
        appendRawPara(msg, cc(",fds"), cc("=fds"), desc.data(), uint32_t(desc.size()));
        CHECK(vt_host_message(g.host, msg.data(), uint32_t(msg.size()), nullptr, 0) == 0);
        CHECK(status(cc("dsta"), req) == (codec == cc("hvc1") ? -12910 : -12906));
    }
    g.sendSimple(cc("-dec"), uuid);
    for (uint32_t codec : {cc("avc1"), cc("hvc1")}) {
        CHECK(create(cc("+enc"), codec) == 0);
        CHECK(status(cc("dsta"), g.sendSimple(cc("dsta"), uuid)) == -12903);
        auto supported = g.waitReply(cc("esup"), g.sendSimple(cc("esup"), uuid));
        savePropertyList(supported, cc(",sup"), codec == cc("avc1") ? "avc1.sup" : "hvc1.sup");
        g.sendSimple(cc("-enc"), uuid);
    }
    CHECK(gIovaMap.empty() && gFwSessions.empty());
    for (uint32_t codec : {cc("avc1"), cc("hvc1")}) {
        roundTrip(g, codec, 640, 480);
        roundTrip(g, codec, 1920, 1080);
        roundTrip(g, codec, 3840, 2160);
    }
    roundTrip(g, cc("hvc1"), 3840, 2160, true);
}

int main(int argc, char **argv) {
    if (argc == 1) return copyModeReplay();
    CHECK(argc == 2 && !strcmp(argv[1], "direct"));
    directModeTest = true;
    GuestHarness guest;
    CHECK(vt_host_available());
    guest.host = vt_host_client_open(&guest, GuestHarness::onHostSend, current_task(), proc_selfpid());
    CHECK(guest.host);
    checkQcomMacosCapabilities(guest);
    // Repeat the range changes, ForceKeyFrame and 52-surface LRU test with direct RAW input.
    testVtEncode(guest, cc("avc1"), 1920, 1080, cc("efin"));
    CHECK(gIovaMap.empty() && gFwSessions.empty());
    vt_host_client_close(guest.host);
    stopFwThread();
    CHECK(!vt_host_errors);
    puts("PASS: Q8B direct IOSurface replay");
    return 0;
}
