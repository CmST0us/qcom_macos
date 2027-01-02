// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host fixture. Compile this translation unit with the Sheng package include path.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <vector>
#include "ShengAdsp.h"

struct IOSimpleLock { bool ready, held; };
static void IOSimpleLockInit(IOSimpleLock *l) { assert(!l->ready); l->ready = true; }
static void IOSimpleLockDestroy(IOSimpleLock *l) { assert(!l->held); l->ready = false; }
static void IOSimpleLockLock(IOSimpleLock *l) { assert(l->ready && !l->held); l->held = true; }
static void IOSimpleLockUnlock(IOSimpleLock *l) { assert(l->held); l->held = false; }
constexpr unsigned NSEC_PER_MSEC = 1000000;
static uint64_t nowMs;
static uint64_t mach_absolute_time() { return nowMs * 24000; }
static void clock_interval_to_deadline(unsigned ms, unsigned scale, uint64_t *end) {
    assert(scale == NSEC_PER_MSEC);
    *end = (nowMs + ms) * 24000;
}

#define RADXA_Q8B_TYPEC_POLICY_TEST
#include "../package/RadxaQ8BTypeCPolicy.cpp"

struct ShengAdspChannel {};
namespace peer {
ShengAdspChannel link;
ShengAdspClient client;
unsigned registrations, version = 0x120;
bool full, replyOnSend;
std::deque<std::vector<uint32_t>> requests;

void deliver(const uint32_t *words, unsigned length) {
    // GLINK gives the client a byte buffer, with a callback-only lifetime.
    uint8_t bytes[545];
    assert(length < sizeof(bytes));
    memcpy(bytes + 1, words, length);
    client.receive(nullptr, bytes + 1, length);
}

void advance(unsigned ms = 100) {
    nowMs += ms;
    radxa_q8b_typec_policy_poll();
}

unsigned unknown(unsigned index, bool online = false) {
    RadxaQ8BTypeCState s = {};
    s.connected = s.host = s.hpd = s.hpdIrq = true;
    s.dpLanes = 4;
    assert(!radxa_q8b_typec_policy_get(index, &s));
    assert(radxa_q8b_typec_policy_online() == online);
    assert(s.linkUp == online);
    assert(!s.connected && !s.host && !s.hpd && !s.hpdIrq && !s.dpLanes);
    return s.generation;
}

RadxaQ8BTypeCState get(unsigned index) {
    RadxaQ8BTypeCState s;
    assert(radxa_q8b_typec_policy_get(index, &s));
    assert(s.linkUp && radxa_q8b_typec_policy_online());
    return s;
}

void expect(const std::vector<uint32_t> &msg) {
    assert(!requests.empty() && requests.front() == msg);
    requests.pop_front();
}

void panReply() {
    uint32_t response[] = {32780, 1, 0x15};
    deliver(response, sizeof(response));
}

void panAck(unsigned index) {
    expect({32780, 1, 0x15, 0x11, index, 0});
    panReply();
}

void event(unsigned index, unsigned cc, unsigned mux, unsigned dp, unsigned svid = 0xff01) {
    uint32_t msg[] = {32780, 2, (svid << 16) | 0x16, index | (cc << 8) | (mux << 16), 0, dp, 0, 0};
    deliver(msg, sizeof(msg));
}

void notify(unsigned cci) {
    uint32_t msg[] = {32779, 2, 0x13, cci, 0, 0};
    deliver(msg, sizeof(msg));
}

void readReply(uint32_t cci, uint32_t status = 0, unsigned count = 0, bool reversed = false,
               unsigned error = 0) {
    expect({32779, 1, 0x11});
    uint32_t msg[136] = {32779, 1, 0x11, version, cci, 0, 0, status, count, reversed ? 0x400000u : 0u};
    const unsigned words = version < 0x200 ? 16 : 136;
    msg[words - 1] = error;
    deliver(msg, words * 4);
}

void writeRequest(uint32_t control) {
    std::vector<uint32_t> packet(version < 0x200 ? 16 : 136);
    packet[0] = 32779;
    packet[1] = 1;
    packet[2] = 0x12;
    packet[5] = control;
    expect(packet);
}

void writeReply(unsigned error = 0) {
    uint32_t msg[] = {32779, 1, 0x12, error};
    deliver(msg, sizeof(msg));
}

void ack(bool change = false) {
    writeRequest(change ? 0x30004 : 0x20004);
    writeReply();
    readReply(0x20000000);
}

void init(unsigned count = 2) {
    writeRequest(0x10005);
    notify(0x80000000); // notification before WRITE reply
    assert(requests.empty());
    writeReply();
    readReply(0x10000000); // busy, poll the same command
    assert(requests.empty());
    advance();
    readReply(0x80000000);
    ack();
    writeRequest(6);
    writeReply();
    readReply(0x80001000, 0, count);
    ack();
    writeRequest(0xd8050005);
    writeReply();
    readReply(0x80000000);
    ack();
}

void status(unsigned connector, uint32_t value, bool change = false, bool reversed = false) {
    writeRequest((connector << 16) | 0x12);
    writeReply();
    const unsigned length = version < 0x200 ? 9 : 11;
    readReply(0x80000000 | (length << 8) | (change ? connector << 1 : 0), value, 0, reversed);
    ack(change);
}

void offline() {
    requests.clear(); // RadxaQ8BAdsp flushes the queue before the down callback
    client.state(nullptr, 0);
    unknown(0);
    unknown(1);
    event(1, 0, 2, 0xc5);
    writeReply();
    advance();
    assert(requests.empty());
}

constexpr uint32_t hostSink = 0x40280000, deviceSource = 0x20380000, cableUfp = 0x80380000;
constexpr uint32_t connectChange = 1u << 14;

void bringUp() {
    unknown(0);
    radxa_q8b_typec_policy_start(); // allocation failure
    radxa_q8b_typec_policy_start();
    radxa_q8b_typec_policy_start();
    assert(registrations == 2 && requests.empty());
    assert(!radxa_q8b_typec_policy_get(0, nullptr));
    unknown(2);
    full = true;
    client.state(nullptr, 1);
    unknown(1, true);
    assert(requests.empty());
    full = false;
    advance();
    expect({32780, 1, 0x15, 0x10, 0, 0});
    // Two connectors report their initial Alt Mode before UCSI is ready.
    event(1, 0, 3, 0x44);
    event(0, 1, 2, 0x43);
    const unsigned first = unknown(0, true);
    panReply();
    readReply(0x10000000);
    panAck(1);
    panAck(0);
    assert(requests.empty());
    advance();
    readReply(0);
    init();
    status(1, hostSink | (3u << 16) | connectChange);
    unknown(1, true);
    status(2, deviceSource);
    auto a = get(0), b = get(1);
    assert(a.generation == first); // initial attach has no old session to retire
    assert(a.connected && a.host && a.dfp && a.usbData && a.dataRoleKnown && !a.source);
    assert(a.powerMode == 3 && !b.powerMode && !b.request);
    assert(a.dpLanes == 4 && a.dpPin == 3 && a.hpd && !a.hpdIrq && a.orientationKnown && a.flipped);
    assert(b.connected && !b.host && !b.dfp && b.source && b.dataRoleKnown && !b.flipped);
    assert(b.dpLanes == 2 && b.dpPin == 4 && b.hpd && !b.hpdIrq);
    assert(requests.empty());
}

void attention() {
    uint32_t malformed[] = {32780, 2, 0xff010016, 0, 0, 0, 0, 0};
    deliver(malformed, 11);
    deliver(malformed, 31);
    malformed[0] = 32778;
    deliver(malformed, 32);
    event(2, 1, 2, 0xc3);
    assert(requests.empty() && get(0).hpd);
    event(0, 1, 2, 0xc3);
    event(0, 1, 2, 0x43); // a repeated level must not erase the IRQ
    event(1, 0, 3, 0xc4);
    assert(requests.size() == 1);
    panAck(0);
    panAck(1);
    panAck(0);
    assert(get(1).hpdIrq && !get(1).hpdIrq);
    assert(get(0).hpdIrq && !get(0).hpdIrq);
    event(1, 0, 3, 0x84); // IRQ is invalid with HPD low
    panAck(1);
    event(1, 0, 3, 0x44);
    panAck(1);
    auto b = get(1);
    assert(b.hpd && b.hpdDropped && !b.hpdIrq && !get(1).hpdDropped);
    event(0, 1, 2, 0x45);
    panAck(0);
    event(1, 0, 3, 0x46);
    panAck(1);
    assert(get(0).dpPin == 5 && get(1).dpPin == 6);
    full = true;
    event(0, 1, 2, 0x45);
    full = false;
    assert(requests.empty());
    advance();
    panAck(0);
    const unsigned session = get(0).generation;
    notify(2);
    readReply(2);
    status(1, 0x40580000, true); // DFP to a DP-only adapter, USB data flag clear
    auto dpOnly = get(0);
    assert(dpOnly.connected && dpOnly.source && dpOnly.dfp && !dpOnly.usbData && !dpOnly.host);
    assert(dpOnly.hpd && dpOnly.dpLanes == 4 && dpOnly.generation == session);
    event(1, 0, 1, 0xff, 0);
    panAck(1);
    status(2, cableUfp);
    b = get(1);
    assert(b.host && b.source && !b.dpLanes && !b.hpd && !b.hpdIrq && b.hpdDropped);
    event(0, 2, 0, 0xff); // safe mux, confirm unplug through UCSI
    panAck(0);
    unknown(0, true);
    status(1, 0);
    auto a = get(0);
    assert(!a.connected && !a.host && !a.orientationKnown && !a.hpd && !a.dpLanes);
    assert(a.generation != session && get(1).generation == b.generation);
    assert(get(1).host && requests.empty());
}

void changes() {
    notify(2);
    readReply(2);
    writeRequest(0x10012);
    uint32_t truncated[] = {32779, 1, 0x12};
    deliver(truncated, sizeof(truncated));
    assert(requests.empty());
    writeReply(1);
    assert(requests.empty());
    advance();
    writeRequest(0x10012);
    writeReply();
    readReply(0x80000902, hostSink);
    writeRequest(0x30004);
    writeReply();
    readReply(0x80000902, hostSink); // previous CCI still visible during ACK
    assert(requests.empty());
    notify(0x20000004);
    readReply(0x20000004); // next change on connector 2
    writeRequest(0x20012);
    writeReply();
    readReply(0xc0000004);
    ack(); // a failed status read acknowledges only the command
    unknown(1, true);
    assert(get(0).host && requests.empty());
    advance(1000);
    status(2, 0x60180000, true); // powered cable without UFP
    assert(!get(1).host && !get(1).dataRoleKnown);
    notify(4);
    readReply(4);
    writeRequest(0x20012);
    writeReply();
    event(1, 1, 3, 0x44);
    readReply(0x80000904, 0); // stale query, newer PAN must survive
    panAck(1);
    ack();
    status(2, cableUfp, true);
    assert(get(1).dpLanes == 2 && get(1).host && get(1).flipped);
    assert(requests.empty());
}

void rapidReconnect() {
    const unsigned other = get(0).generation, before = get(1).generation;
    notify(4);
    readReply(4);
    status(2, cableUfp | connectChange, true); // same CC, mux and roles, no intervening unplug sample
    auto b = get(1);
    assert(b.generation == before + 1 && b.host && b.flipped && b.dpPin == 4 && b.hpd);
    status(2, cableUfp | connectChange); // still latched after the change ACK
    assert(get(1).generation == before + 1 && requests.empty());

    advance(2000);
    status(1, hostSink);
    status(2, cableUfp | connectChange); // periodic reread of the same latch
    assert(get(1).generation == before + 1);
    event(1, 1, 3, 0x04);
    panAck(1);
    event(1, 1, 3, 0xc4);
    panAck(1);
    b = get(1);
    assert(b.generation == before + 1 && b.hpd && b.hpdDropped && b.hpdIrq);

    notify(4);
    readReply(4);
    status(2, cableUfp | (1u << 11), true); // partner update clears Connect Change
    assert(get(1).generation == before + 1);
    notify(4);
    readReply(4);
    writeRequest(0x20012);
    event(1, 2, 0, 0);
    panAck(1);
    event(1, 1, 3, 0xc4);
    panAck(1);
    writeReply();
    readReply(0x80000904, cableUfp | connectChange); // stale query cannot consume the edge
    ack();
    assert(unknown(1, true) == before + 1);
    status(2, cableUfp | connectChange, true);
    b = get(1);
    assert(b.generation == before + 2 && b.host && b.flipped && b.dpLanes == 2 && b.dpPin == 4);
    assert(b.hpd && b.hpdDropped && b.hpdIrq && !get(1).hpdIrq);
    status(2, cableUfp); // post-ACK read sees the latch clear before the next poll
    notify(4);
    readReply(4);
    status(2, cableUfp | connectChange, true);
    status(2, cableUfp);
    assert(get(1).generation == before + 3);
    assert(get(0).generation == other && get(0).host && requests.empty());
}

void recover() {
    const unsigned first = get(0).generation, second = get(1).generation;
    notify(2);
    expect({32779, 1, 0x11});
    advance(5000); // lost CCI read has no connector owner
    assert(get(0).generation == first && get(1).generation == second);
    readReply(0x80000900, 0); // drain an old unplug completion without applying it
    ack();
    assert(get(0).host && get(1).hpd && get(1).dpLanes == 2);
    writeRequest(0x10012);
    writeReply();
    readReply(0x08000000); // actual PPM reset with GLINK still up
    assert(unknown(0, true) == first + 1 && unknown(1, true) == second + 1);
    expect({32780, 1, 0x15, 0x10, 0, 0});
    panReply();
    readReply(0);
    init();
    status(1, hostSink);
    status(2, 0);
    assert(!get(0).orientationKnown && !get(0).dpLanes);
    advance(2000); // missed notification, CI arrives during the periodic scan
    writeRequest(0x10012);
    writeReply();
    readReply(0x80000902, 0);
    ack();
    status(2, deviceSource);
    status(1, hostSink, true);
    assert(get(0).host && get(1).source);
    const unsigned before = get(0).generation;
    notify(2);
    readReply(2);
    // Lose the pending status request. The consumer misses the down
    // callback completely, but must still retire the previous controller.
    requests.clear();
    client.state(nullptr, 0);
    version = 0x200;
    replyOnSend = true;
    client.state(nullptr, 1);
    readReply(0, 0, 0, false, 1);
    assert(requests.empty());
    advance();
    readReply(0);
    init(1);
    status(1, cableUfp, false, true);
    auto a = get(0);
    assert(a.flipped && a.orientationKnown && a.host && a.source && !a.dpLanes);
    assert(a.generation != before);
    unknown(1, true);
    assert(requests.empty() && registrations == 2);

    notify(2);
    readReply(2);
    writeRequest(0x10012);
    writeReply();
    readReply(0x80000b02, cableUfp, 0, true);
    writeRequest(0x30004);
    advance(5000); // lost ACK response, status itself was valid
    assert(get(0).generation == a.generation && get(0).host);
    version = 0x210;
    readReply(0); // VERSION changed during recovery on the same GLINK channel
    assert(unknown(0, true) == a.generation + 1);
    expect({32780, 1, 0x15, 0x10, 0, 0});
    writeRequest(0x10005);
    offline();
}

void powerReadings() {
    version = 0x210;
    client.state(nullptr, 1);
    expect({32780, 1, 0x15, 0x10, 0, 0});
    panReply();
    readReply(0);
    init(1);
    writeRequest(0x10012);
    writeReply();
    expect({32779, 1, 0x11});
    uint32_t msg[136] = {32779, 1, 0x11, version, 0x80001300, 0, 0,
                         hostSink | (3u << 16), 0x10019064};
    // Bits 89..144: ready, 10 mA units, 1500 mA peak, 900 mA average,
    // 20 mV units and 5000 mV. Both scales and sample values cross bytes.
    msg[9] = (1u << 25) | (2u << 26) | ((150u & 7) << 29);
    msg[10] = (150u >> 3) | (90u << 13) | (4u << 29);
    msg[11] = 250u << 1;
    deliver(msg, sizeof(msg));
    ack();
    auto s = get(0);
    assert(s.powerReading && s.peakMa == 1500 && s.averageMa == 900 && s.vbusMv == 5000);
    assert(s.request == 0x10019064 && s.host && !s.source);
    notify(2);
    readReply(2);
    status(1, hostSink, true);
    s = get(0);
    assert(!s.powerReading && !s.vbusMv && !s.averageMa && !s.peakMa && !s.request);
    offline();
}

void independentExpiry() {
    version = 0x110;
    client.state(nullptr, 1);
    expect({32780, 1, 0x15, 0x10, 0, 0});
    panReply();
    readReply(0);
    init();
    status(1, hostSink);
    status(2, cableUfp);
    const unsigned first = get(0).generation, second = get(1).generation;
    notify(2);
    readReply(2);
    writeRequest(0x10012);
    writeReply();
    expect({32779, 1, 0x11});
    advance(5000); // only connector 1 lost its status response
    assert(unknown(0, true) == first && get(1).generation == second && get(1).host);
    readReply(0x80000902, 0);
    ack(); // drain the command, leave its connector change pending for retry
    assert(unknown(0, true) == first);
    status(2, cableUfp);
    advance(1000);
    status(1, hostSink, true);
    assert(get(0).host && get(0).generation == first && get(1).generation == second);

    notify(2);
    readReply(2);
    writeRequest(0x10012);
    writeReply();
    readReply(0x80000302); // truncated MESSAGE_IN cannot supply the partner type
    ack();
    assert(unknown(0, true) == first);
    advance(5000);
    assert(unknown(0, true) != first);
    assert(get(1).host && get(1).generation == second);
    status(2, cableUfp);
    status(1, 0, true);
    assert(!get(0).connected && requests.empty());
    offline();
}
} // namespace peer

extern "C" ShengAdspChannel *sheng_adsp_channel(const char *name, uint32_t size, uint32_t count,
                                                int initiator, const ShengAdspClient *cb, void *context) {
    assert(!strcmp(name, "PMIC_RTR_ADSP_APPS") && size >= 544 && count >= 2 && !initiator);
    assert(cb && cb->state && cb->receive && !context);
    if (++peer::registrations == 1) return nullptr;
    peer::client = *cb;
    return &peer::link;
}

extern "C" int sheng_adsp_send(ShengAdspChannel *ch, const void *bytes, uint32_t size) {
    assert(ch == &peer::link && !lock.held && size % 4 == 0);
    if (peer::full) return -1;
    std::vector<uint32_t> msg(size / 4);
    memcpy(msg.data(), bytes, size);
    if (peer::replyOnSend) {
        peer::replyOnSend = false;
        assert(msg == std::vector<uint32_t>({32780, 1, 0x15, 0x10, 0, 0}));
        peer::panReply();
    } else {
        peer::requests.push_back(msg);
    }
    return 0;
}

int main() {
    peer::bringUp();
    peer::attention();
    peer::changes();
    peer::rapidReconnect();
    peer::recover();
    peer::powerReadings();
    peer::independentExpiry();
    puts("Q8B Type-C UCSI/PAN PASS");
}
