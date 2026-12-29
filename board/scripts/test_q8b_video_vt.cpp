// SPDX-License-Identifier: GPL-2.0-only
// The replay driver includes the pinned guest and firmware from QcomIris/tests/vthost_host.cpp.
#include <functional>

struct GuestHarness;
static void checkQ8bCapabilities(GuestHarness &guest);
static bool directModeTest;
#define main copyModeReplay
#include "vt_fixture.inc"
#undef main

static bool ready = true;
static bool limited = false;
extern "C" volatile uint32_t q8b_iris_frames[4];

bool q8bDeviceReady() { return ready && QcomIrisDeviceReady(); }

bool q8bBootArg(const char *arg, void *dst, int length) {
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

// Match q8b_video.c's burst and session boundary. Only compressed samples cross from encode to decode.
static void roundTrip(GuestHarness &g, uint32_t codec, uint16_t width, uint16_t height) {
    constexpr unsigned frames = 12;
    const uint32_t in = vt_host_frames_in, out = vt_host_frames_out;
    const unsigned index = codec == cc("avc1") ? 0 : 1;
    const uint32_t encoded = q8b_iris_frames[index], decoded = q8b_iris_frames[index + 2];
    uint8_t uuid[16] = {0x78};
    auto packet = [&](uint32_t type) {
        std::vector<uint8_t> msg(HeaderBytes);
        Writer w(msg.data(), uint32_t(msg.size()));
        w.header(type, FlagRequest, uuid, g.nextReq++);
        return msg;
    };
    auto submit = [&](const std::vector<uint8_t> &msg, uint32_t id = 0) {
        Header h;
        CHECK(header(msg.data(), uint32_t(msg.size()), h));
        CHECK(vt_host_message(g.host, msg.data(), uint32_t(msg.size()), &id, id ? 1 : 0) == 0);
        const GuestMsg reply = g.waitReply(h.type, h.request);
        int32_t err = -1;
        CHECK(paramS32(reply.raw.data(), uint32_t(reply.raw.size()), cc(",err"), err) && err == 0);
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
    hardware(cc("ecop"), "UsingHardwareAcceleratedVideoEncoder", "encoder.hw");
    for (unsigned i = 0; i < frames; ++i) {
        auto msg = packet(cc("efrm"));
        const uint32_t id = 900 + i;
        createSurface(id, cc("420v"), width, height);
        uint8_t frame[16] = {}, pts[24] = {}, duration[24] = {};
        put64(frame, i + 1);
        put64(pts, 30 + i);
        put32(pts + 8, 30);
        put32(pts + 12, 1);
        memcpy(duration, pts, sizeof pts);
        put64(duration, 1);
        appendRawPara(msg, cc(",frm"), cc("=s64"), frame, 8);
        appendRawPara(msg, cc(",uui"), cc("=uui"), frame, 16);
        appendRawPara(msg, cc(",pts"), cc("=dat"), pts, 24);
        appendRawPara(msg, cc(",dur"), cc("=dat"), duration, 24);
        submit(msg, id);
    }
    submit(packet(cc("ecfr")));
    submit(packet(cc("einv")));
    g.sendSimple(cc("-enc"), uuid);
    destroyAllSurfaces();
    CHECK(g.eemtCount == frames && g.efdsCount == 1 && gIovaMap.empty());
    std::vector<std::vector<uint8_t>> samples;
    for (const auto &msg : g.received) {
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
        CHECK(duration == 1 && pts == 29 + samples.size());
    }
    CHECK(samples.size() == frames);
    g.resetStats();
    g.poolWidth = width;
    g.poolHeight = height;
    g.poolFormat = cc("420v");
    ++uuid[0];
    open(cc("+dec"));
    auto desc = sampleDescription(samples.front(), codec, width, height);
    auto decode = packet(cc("dsta"));
    appendRawPara(decode, cc(",fds"), cc("=fds"), desc.data(), uint32_t(desc.size()));
    submit(decode);
    hardware(cc("dcop"), "UsingHardwareAcceleratedVideoDecoder", "decoder.hw");
    for (unsigned i = 0; i < frames; ++i) {
        auto msg = packet(cc("dfrm"));
        uint8_t frame[8], flags[4];
        put64(frame, i + 1);
        put32(flags, 1);
        appendRawPara(msg, cc(",frm"), cc("=s64"), frame, 8);
        appendRawPara(msg, cc(",dfl"), cc("=s32"), flags, 4);
        appendRawPara(msg, cc(",sbf"), cc("=sbf"), samples[i].data(), uint32_t(samples[i].size()));
        submit(msg);
    }
    submit(packet(cc("dfin")));
    submit(packet(cc("dinv")));
    g.sendSimple(cc("-dec"), uuid);
    destroyAllSurfaces();
    CHECK(g.demtCount == frames && !g.demtDropCount && gIovaMap.empty() && gFwSessions.empty());
    if (directModeTest) CHECK(g.dbufCount > frames);  // CAPTURE preallocates the initial pool
    CHECK(vt_host_frames_in - in == 2 * frames && vt_host_frames_out - out == 2 * frames);
    CHECK(q8b_iris_frames[index] - encoded == frames && q8b_iris_frames[index + 2] - decoded == frames);
    printf("PASS: %s %ux%u 12 Eemt samples -> 12 Demt replies\n", codec == cc("avc1") ? "AVC" : "HEVC", width, height);
}

static void checkQ8bCapabilities(GuestHarness &g) {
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
    }
}

int main(int argc, char **argv) {
    if (argc == 1) return copyModeReplay();
    CHECK(argc == 2 && !strcmp(argv[1], "direct"));
    directModeTest = true;
    GuestHarness guest;
    CHECK(vt_host_available());
    guest.host = vt_host_client_open(&guest, GuestHarness::onHostSend, current_task(), proc_selfpid());
    CHECK(guest.host);
    checkQ8bCapabilities(guest);
    vt_host_client_close(guest.host);
    stopFwThread();
    CHECK(!vt_host_errors);
    puts("PASS: Q8B direct IOSurface replay");
    return 0;
}
