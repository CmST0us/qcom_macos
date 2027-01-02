// SPDX-License-Identifier: MIT
// Offline: link qcom_macos_btusb_hci.c and qcom_macos_btusb_peer.c, never the USB backend.
// Optional arguments are real, uncompressed MT7925 Bluetooth images.
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../runtime/qcom_macos_btusb.h"
#include "../runtime/qcom_macos_btusb_internal.h"
#include "../runtime/qcom_macos_ble_peer.h"

enum scenario {
    Normal, IncompleteList, Warm, Partial, Busy, BadChip, ShortTransfer, WrongWmt,
    StalledBlock, WrongReset, FailedReset, Silent, NoMatch, WrongUuid, Ambiguous, CancelScan,
    ConnectTimeout, WrongPeer, BadHandle, AttError, WrongCid, BadAck, NoDisconnect, CancelRead,
    Resident, WarmNoStatus, WarmSilent, FunctionBusy, FunctionStuck, FunctionFailed, FunctionOff, ShortStatus,
    CancelBlock, CancelFunction, ResetOutTimeout
};

struct mock {
    enum scenario scenario;
    const uint8_t *fw;
    unsigned index, offset, queries, blocks, bytes, controls, recoveries;
    unsigned reset, version, stop, connect, cancel, disconnect, writes, read_count;
    unsigned enables, status_queries;
    bool listening, pending, empty_poll, ep_option, scanning, query_function;
    uint8_t op, flag, events[512], acl[128];
    size_t event_bytes, acl_bytes;
    uint64_t clock;
    volatile sig_atomic_t stop_signal;
    struct qcom_macos_ble_peer peer;
};

static const uint8_t address[] = {1, 2, 3, 4, 5, 0xc2};
static const uint8_t reader[16] = {0x55};
static const uint16_t link = 0x0234;

static unsigned le16(const uint8_t *p)
{
    return p[0] + 256u * p[1];
}

static unsigned le32(const uint8_t *p)
{
    return le16(p) + 65536u * le16(p + 2);
}

static void put32(uint8_t *p, unsigned value)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(value >> (8 * i));
}

static void queue(struct mock *m, const uint8_t *p, size_t n)
{
    assert(n <= sizeof m->events - m->event_bytes);
    memcpy(m->events + m->event_bytes, p, n);
    m->event_bytes += n;
}

static void advertise(struct mock *m)
{
    if (m->scenario == Silent) return;
    // A two-record event with the target second, a duplicate, a corrupt
    // batch containing a plausible first target, and an unrelated LE event.
    uint8_t report[28] = {0, 1};
    memcpy(report + 2, address, 6);
    report[8] = 18;
    report[9] = 17;
    report[10] = m->scenario == IncompleteList ? 6 : 7;
    memcpy(report + 11, qcom_macos_ble_service_uuid_le, 16);
    const uint8_t corrupt[] = {0x3e, 30, 2, 2};
    queue(m, corrupt, sizeof corrupt);
    queue(m, report, sizeof report);
    if (m->scenario == NoMatch) report[10] = 0xff;
    if (m->scenario == WrongUuid) report[26] ^= 1;
    const uint8_t batch[14] = {0x3e, 40, 2, 2, 3, 0};
    queue(m, batch, sizeof batch);
    queue(m, report, sizeof report);
    const uint8_t one[] = {0x3e, 30, 2, 1};
    if (m->scenario == Ambiguous) report[2]++;
    queue(m, one, sizeof one);
    queue(m, report, sizeof report);
    const uint8_t other[] = {0x3e, 2, 0x04, 1};
    queue(m, other, sizeof other);
}

static void hci_command(struct mock *m, const uint8_t *cmd, unsigned length)
{
    unsigned op = le16(cmd);
    assert(m->listening && length == 3u + cmd[2]);
    uint8_t done[] = {0x0e, 4, 1, cmd[0], cmd[1], 0, 13, 0x34, 0x12, 12, 0x46, 0, 0xfe, 0xab};
    const uint8_t status[] = {0x0f, 4, 0, 1, cmd[0], cmd[1]};
    switch (op) {
    case 0x0c03:
        ++m->reset;
        if (m->scenario == WrongReset) done[3]++;
        if (m->scenario == FailedReset) done[5] = 1;
        break;
    case 0x1001:
        ++m->version;
        done[1] = 12;
        break;
    case 0x0c6d:
        assert(length == 5 && cmd[3] == 1 && cmd[4] == 0);
        break;
    case 0x0c01:
        assert(length == 11 && (cmd[10] & 0x20) && (cmd[3] & 0x10));
        break;
    case 0x2001:
        assert(length == 11 && (cmd[3] & 3) == 3);
        break;
    case 0x200b:
        assert(length == 10 && le16(cmd + 4) >= le16(cmd + 6));
        break;
    case 0x200c:
        assert(length == 5 && cmd[4] == 0);
        m->scanning = cmd[3];
        if (!m->scanning) ++m->stop;
        queue(m, done, 6);
        if (m->scanning) advertise(m);
        return;
    case 0x200d: {
        assert(m->stop && !m->scanning && length == 28 && cmd[7] == 0 && cmd[8] == 1);
        assert(!memcmp(cmd + 9, address, 6));
        ++m->connect;
        queue(m, status, sizeof status);
        if (m->scenario == ConnectTimeout) return;
        uint8_t connected[21] = {0x3e, 19, 1, 0, 0x34, 2, 0, 1};
        memcpy(connected + 8, address, 6);
        if (m->scenario == WrongPeer) connected[8]++;
        queue(m, connected, sizeof connected);
        return;
    }
    case 0x200e:
        ++m->cancel;
        break;
    case 0x0406: {
        ++m->disconnect;
        assert(length == 6 && le16(cmd + 3) == link && cmd[5] == 0x13);
        queue(m, status, sizeof status);
        const uint8_t disconnected[] = {5, 4, 0, 0x34, 2, 0x16};
        if (m->scenario != NoDisconnect) queue(m, disconnected, sizeof disconnected);
        return;
    }
    default:
        assert(!"unexpected HCI command");
    }
    queue(m, done, done[1] + 2);
}

static void wmt_command(struct mock *m, const uint8_t *cmd, unsigned length)
{
    assert(!m->listening && length >= 8 && length == 3u + cmd[2] && cmd[3] == 1);
    assert(le16(cmd + 5) == length - 7);
    m->pending = true;
    m->empty_poll = true;
    m->op = cmd[4];
    m->flag = 0;
    unsigned count = le32(m->fw + 44);
    const uint8_t *map = m->fw + 96 + m->index * 64;
    while (m->index < count && !le32(map + 16)) {
        ++m->index;
        map += 64;
    }
    if (m->op == 6) {
        assert(length == 9);
        m->query_function = cmd[7] == 4;
        if (m->query_function) {
            assert(!cmd[8]);
            ++m->status_queries;
        } else {
            assert(m->index == count && m->ep_option && !cmd[7] && cmd[8] == 1);
            ++m->enables;
        }
        return;
    }
    assert(m->op == 1 && m->index < count);
    if (!cmd[7]) {
        assert(length == 61 && !cmd[8] && !memcmp(cmd + 9, map + 12, 52));
        ++m->queries;
        if (m->scenario == Busy || (m->scenario == Partial && m->queries == 1)) m->flag = 1;
        else if (m->scenario == Resident || (m->scenario == Partial && !m->index)) {
            m->flag = 2;
            ++m->index;
        }
        return;
    }
    unsigned remaining = le32(map + 16) - m->offset;
    unsigned n = remaining > 250 ? 250 : remaining;
    assert(length == 8 + n);
    assert(cmd[7] == (m->offset == 0 ? 1 : (n == remaining ? 3 : 2)));
    assert(!memcmp(cmd + 8, m->fw + le32(map + 4) + m->offset, n));
    ++m->blocks;
    m->offset += n;
    m->bytes += n;
    if (n == remaining) {
        ++m->index;
        m->offset = 0;
    }
}

static int control(void *ctx, uint8_t type, uint8_t req, uint16_t value, uint16_t idx,
                   uint8_t *p, uint16_t length, unsigned ms)
{
    struct mock *m = ctx;
    assert(ms && ms <= 1000);
    ++m->controls;
    unsigned reg = (unsigned)value << 16 | idx;
    if (type == 0xc0 && req == 0x63) {
        assert(length == 4 && (reg == 0x70010200 || reg == 0x80021004));
        unsigned id = m->scenario == BadChip ? 0x7922 : 0x7925;
        put32(p, reg == 0x70010200 ? id : 0x4200);
        return m->scenario == ShortTransfer ? 3 : 4;
    }
    if (type == 0xde) {
        assert(req == 1 && length == 4);
        put32(p, reg == 0x70002510 ? 0x100 : 0);
        return 4;
    }
    if (type == 0x5e) {
        assert(req == 2 && length == 4);
        if (reg == 0x74011890) {
            assert(le32(p) == 0x10001);
            m->ep_option = true;
        } else {
            assert(reg == 0x70028610 || reg == 0x74000024 || reg == 0x74000308);
        }
        return 4;
    }
    if (type == 0x21 || (type == 0x20 && req == 0xe0)) {
        assert(!reg && (type == 0x20 || !req) && length == 3 && le16(p) == 0x1001);
        if (m->scenario == ResetOutTimeout) return -ETIMEDOUT;
        hci_command(m, p, length);
        return length;
    }
    if (type == 0x20) {
        assert(!reg && !req && length >= 3);
        if (le16(p) == 0x0c03 && m->scenario == ResetOutTimeout) return -ETIMEDOUT;
        if (le16(p) == 0xfc6f) wmt_command(m, p, length);
        else hci_command(m, p, length);
        return length;
    }
    assert(type == 0xc0 && req == 1 && value == 0x30 && !idx && length == 64 && m->pending);
    if (((m->scenario == Warm || m->scenario == WarmNoStatus) && m->op == 1) ||
        m->scenario == WarmSilent || (m->scenario == StalledBlock && m->blocks && !m->recoveries)) {
        m->clock += ms;
        return -ETIMEDOUT;
    }
    if (m->empty_poll) {
        m->empty_poll = false;
        return 0;
    }
    m->pending = false;
    uint8_t reply[] = {0xe4, 5, 2, m->op, 1, 0, m->flag, 4, 4};
    if (m->scenario == WrongWmt) reply[3]++;
    if (m->op == 6) {
        if (m->scenario == FunctionFailed) reply[6] = 1;
        if (m->scenario == CancelFunction) m->stop_signal = 1;
        if (m->scenario == Warm || m->scenario == FunctionBusy || m->scenario == FunctionStuck ||
            m->scenario == FunctionOff) {
            reply[1] = 7;
            reply[4] = 3;
            if (m->scenario == FunctionOff) reply[8] = 0;
            if (m->scenario == FunctionStuck || (m->scenario == FunctionBusy && !m->query_function))
                reply[8] = 0x20;
        } else if (m->scenario == ShortStatus) {
            reply[1] = 6;
            reply[4] = 2;
        }
    } else if (m->scenario == CancelBlock && m->blocks) {
        m->stop_signal = 1;
    }
    unsigned size = 2 + reply[1];
    memcpy(p, reply, size);
    return (int)size;
}

static int interrupt_in(void *ctx, uint8_t *p, unsigned ms)
{
    struct mock *m = ctx;
    assert(m->listening && ms);
    if (!m->event_bytes) {
        m->clock += ms;
        if (m->scenario == CancelScan && m->scanning) m->stop_signal = 1;
        return -ETIMEDOUT;
    }
    size_t n = ++m->read_count % 2 ? 1 : 32;
    if (n > m->event_bytes) n = m->event_bytes;
    memcpy(p, m->events, n);
    m->event_bytes -= n;
    memmove(m->events, m->events + n, m->event_bytes);
    return (int)n;
}

static int bulk(void *ctx, bool input, uint8_t *p, uint16_t length, unsigned ms)
{
    struct mock *m = ctx;
    assert(ms && m->connect == 1 && !m->disconnect);
    if (input) {
        if (!m->acl_bytes) {
            m->clock += ms;
            return -ETIMEDOUT;
        }
        size_t n = m->acl_bytes > 10 ? 10 : m->acl_bytes;
        assert(n <= length);
        memcpy(p, m->acl, n);
        m->acl_bytes -= n;
        memmove(m->acl, m->acl + n, m->acl_bytes);
        return (int)n;
    }
    assert(length >= 9 && le16(p) == link && le16(p + 2) + 4 == length);
    assert(le16(p + 4) + 8 == length && le16(p + 6) == 4 && !m->acl_bytes);
    ++m->writes;
    if (m->writes == 1) {
        const uint8_t request[] = {8, 1, 0, 255, 255};
        assert(length == 29 && !memcmp(p + 8, request, sizeof request));
        assert(!memcmp(p + 13, qcom_macos_ble_characteristic_uuid_le, 16));
        if (m->scenario == CancelRead) {
            m->stop_signal = 1;
            return length;
        }
        if (m->scenario == AttError) {
            const uint8_t error[] = {0x34, 0x22, 9, 0, 5, 0, 4, 0, 1, 8, 0, 0, 5};
            memcpy(m->acl, error, sizeof error);
            m->acl_bytes = sizeof error;
            return length;
        }
        assert(qcom_macos_ble_peer_read(&m->peer, reader, 0) == QCOM_MACOS_BLE_OK);
        // Unrelated handle, then the correct Read By Type response split
        // across both a USB transfer boundary and an ACL continuation.
        const uint8_t prefix[] = {
            0x35, 0x22, 5, 0, 1, 0, 4, 0, 0x13,
            0x34, 0x22, 8, 0, 20, 0, 4, 0, 9, 18, 0x78, 0x56,
            0x34, 0x12, 16, 0
        };
        memcpy(m->acl, prefix, sizeof prefix);
        if (m->scenario == BadHandle) m->acl[19] = m->acl[20] = 0;
        if (m->scenario == WrongCid) m->acl[15] = 5;
        memcpy(m->acl + sizeof prefix, m->peer.nonce, 16);
        m->acl_bytes = sizeof prefix + 16;
    } else {
        assert(m->writes == 2 && length == 27 && p[8] == 0x12 && le16(p + 9) == 0x5678);
        assert(qcom_macos_ble_peer_write(&m->peer, reader, 0, 1, p + 11, 16) == QCOM_MACOS_BLE_OK);
        uint8_t ack[] = {0x34, 0x22, 5, 0, 1, 0, 4, 0, 0x13};
        if (m->scenario == BadAck) ack[8] = 0x1b;
        memcpy(m->acl, ack, sizeof ack);
        m->acl_bytes = sizeof ack;
    }
    return length;
}

static uint64_t now(void *ctx) { return ((struct mock *)ctx)->clock; }
static void delay(void *ctx, unsigned ms) { ((struct mock *)ctx)->clock += ms; }
static void listen_hci(void *ctx) { ((struct mock *)ctx)->listening = true; }

static int resync(void *ctx)
{
    struct mock *m = ctx;
    assert(++m->recoveries == 1);
    m->index = m->offset = 0;
    m->pending = m->listening = false;
    return 0;
}

static struct qcom_macos_btusb_result run(enum scenario mode, const uint8_t *fw, size_t length, int expected)
{
    struct mock m = {.scenario = mode, .fw = fw, .peer.nonce = {0xff, 0x80, 0, 1, 2, 3, 4, 5, 6}};
    struct qcom_macos_btusb bt = {
        .io = {.context = &m, .control = control, .interrupt = interrupt_in, .bulk = bulk,
               .now_ms = now, .delay_ms = delay, .begin_hci = listen_hci, .resync = resync},
        .cancel = &m.stop_signal,
    };
    struct qcom_macos_btusb_result out;
    int rc = qcom_macos_btusb_probe(&bt, fw, length, &out);
    assert(rc == expected);
    if (rc == -EINVAL) assert(!m.controls);
    if (mode == Busy) assert(m.queries == 20 && !m.blocks);
    if (mode == ConnectTimeout) assert(m.cancel == 1 && m.reset == 2);
    if (rc == -ENOENT || mode == Ambiguous || mode == CancelScan) assert(m.stop && !m.connect);
    if (mode == WrongPeer) assert(m.disconnect && !m.writes);
    if (mode == BadHandle || mode == AttError || mode == WrongCid) assert(m.writes == 1);
    if (mode == BadAck || mode == NoDisconnect) assert(m.disconnect && m.writes == 2);
    if (m.writes) assert(m.disconnect && !m.scanning);
    if (!rc) {
        assert(out.setup.resets == 1 && out.setup.version.hci == 13 && out.setup.version.lmp == 12);
        assert(out.setup.version.revision == 0x1234 && out.setup.version.subversion == 0xabfe);
        assert(out.setup.version.manufacturer == 0x46 && out.setup.firmware_version == 0x4200);
        assert(out.scan.events == 2 && out.scan.reports == 3 && out.scan.malformed == 1);
        assert(out.scan.stopped && out.matches == 2 && out.connected && out.nonce_reads);
        assert(out.write_acks && out.disconnected && m.peer.phase == QCOM_MACOS_BLE_MATCHED);
        assert(m.disconnect == 1 && m.stop == 1 && m.writes == 2 && !strcmp(out.stage, "done"));
    }
    return out;
}

static struct qcom_macos_btusb_setup load(enum scenario mode, const uint8_t *fw, size_t length, int expected)
{
    struct mock m = {.scenario = mode, .fw = fw};
    // The loader has no HCI delivery, interrupt read or ACL callbacks.
    struct qcom_macos_btusb bt = {
        .io = {.context = &m, .control = control, .now_ms = now, .delay_ms = delay, .resync = resync},
        .cancel = &m.stop_signal,
    };
    struct qcom_macos_btusb_setup setup;
    assert(qcom_macos_btusb_load_wmt(&bt, fw, length, &setup) == expected);
    assert(!m.listening && !m.version && !m.reset && !m.connect && !m.writes);
    assert(!setup.resets && !setup.versions && !setup.version.hci);
    assert(setup.retries == m.recoveries);
    if (expected == -EINVAL) assert(!m.controls);
    if (mode == Warm || mode == WarmNoStatus || mode == WarmSilent) {
        assert(m.status_queries == 1 && !m.enables && !m.blocks && !setup.queries);
        assert(setup.warm == (mode == Warm));
    }
    if (mode == WarmSilent) assert(m.recoveries == 1 && m.queries == 2);
    if (mode == FunctionBusy) assert(m.status_queries == 1);
    if (mode == FunctionStuck) {
        assert(m.enables == 2 && m.recoveries == 1);
        assert(m.status_queries > 0 && m.status_queries <= 200);
    }
    if (mode == CancelBlock) assert(m.blocks == 1 && !m.enables && !m.recoveries);
    if (mode == CancelFunction) assert(m.enables == 1 && !m.recoveries);
    if (!expected && mode != Warm) {
        assert(m.enables == 1 && m.ep_option && !m.pending && !setup.warm);
        if (!m.recoveries) assert(setup.bytes == m.bytes);
    }
    return setup;
}

static void test_reopen(void)
{
    struct mock m = {0};
    struct qcom_macos_btusb bt = {
        .io = {.context = &m, .control = control, .interrupt = interrupt_in, .now_ms = now, .begin_hci = listen_hci},
        .cancel = &m.stop_signal,
    };
    struct qcom_macos_btusb_setup setup = {0};
    m.scenario = ResetOutTimeout;
    assert(qcom_macos_btusb_resume_hci(&bt, &setup) == -ETIMEDOUT);
    assert(!setup.resets && !m.read_count && !m.reset && !m.version);
    assert(!strcmp(setup.stage, "hci-reset"));
    m.scenario = WrongReset;
    assert(qcom_macos_btusb_resume_hci(&bt, &setup) == -ETIMEDOUT);
    assert(m.read_count && m.reset == 1 && !setup.resets);
    assert(!strcmp(setup.stage, "reset-event"));
    m.scenario = Normal;
    assert(!qcom_macos_btusb_resume_hci(&bt, &setup));
    assert(setup.resets == 1 && setup.versions == 1 && setup.version.hci == 13);
    assert(qcom_macos_btusb_resume_hci(&bt, &setup) == -EINVAL);
    assert(!m.blocks && !m.queries && !m.enables && m.version == 1);
    int control_rc;
    assert(!qcom_macos_btusb_check_version(&bt, &setup.version, false, &control_rc) && !control_rc);
    assert(!qcom_macos_btusb_check_version(&bt, &setup.version, true, &control_rc) && !control_rc);
    setup.version.revision++;
    assert(qcom_macos_btusb_check_version(&bt, &setup.version, false, &control_rc) == -EPROTO && !control_rc);
    m.scenario = ResetOutTimeout;
    assert(qcom_macos_btusb_check_version(&bt, &setup.version, true, &control_rc) == -ETIMEDOUT);
    assert(control_rc == -ETIMEDOUT);
    m.scenario = Normal;
    setup = (struct qcom_macos_btusb_setup){.warm = 1};
    assert(!qcom_macos_btusb_resume_hci(&bt, &setup));
    assert(setup.warm == 1 && setup.versions == 2 && setup.resets == 1);
}

static void real_image(const char *path)
{
    FILE *file = fopen(path, "rb");
    assert(file && !fseek(file, 0, SEEK_END));
    long len = ftell(file);
    assert(len > 0 && len <= QCOM_MACOS_BTUSB_MAX_FIRMWARE);
    rewind(file);
    uint8_t *fw = malloc(len);
    assert(fw && fread(fw, 1, len, file) == (size_t)len);
    fclose(file);
    struct qcom_macos_btusb_result out = run(Normal, fw, len, 0);
    unsigned sections = 0, blocks = 0, bytes = 0;
    for (unsigned i = 0; i < le32(fw + 44); ++i) {
        unsigned size = le32(fw + 96 + i * 64 + 16);
        if (size) ++sections;
        blocks += (size + 249) / 250;
        bytes += size;
    }
    assert(out.setup.sections == sections && out.setup.blocks == blocks && out.setup.bytes == bytes);
    struct qcom_macos_btusb_setup loaded = load(Normal, fw, len, 0);
    assert(loaded.sections == sections && loaded.blocks == blocks && loaded.bytes == bytes);
    printf("PASS offline image size=%ld sections=%u blocks=%u bytes=%u\n", len, sections, blocks, bytes);
    free(fw);
}

int main(int argc, char **argv)
{
    test_reopen();
    uint8_t fw[224 + 501 + 250] = {0};
    put32(fw + 44, 2);
    put32(fw + 100, 224);
    put32(fw + 104, 501);
    put32(fw + 112, 501);
    put32(fw + 164, 224 + 501);
    put32(fw + 168, 250);
    put32(fw + 176, 250);
    for (size_t i = 224; i < sizeof fw; ++i) fw[i] = (uint8_t)i;

    assert(qcom_macos_btusb_validate(NULL, 1) == -EINVAL);
    for (size_t i = 0; i < sizeof fw; ++i) assert(qcom_macos_btusb_validate(fw, i) == -EINVAL);
    uint8_t bad[sizeof fw];
    memcpy(bad, fw, sizeof fw);
    put32(bad + 164, 0xffffffff);
    run(Normal, bad, sizeof bad, -EINVAL);
    put32(bad + 44, 0xffffffff);
    run(Normal, bad, sizeof bad, -EINVAL);
    load(Normal, bad, sizeof bad, -EINVAL);
    struct qcom_macos_btusb_setup setup = load(Normal, fw, sizeof fw, 0);
    assert(setup.queries == 2 && setup.sections == 2 && setup.blocks == 4 && setup.bytes == 751);
    setup = load(Resident, fw, sizeof fw, 0);
    assert(setup.queries == 2 && setup.skipped == 2 && !setup.blocks && !setup.bytes);
    setup = load(Partial, fw, sizeof fw, 0);
    assert(setup.queries == 3 && setup.skipped == 1 && setup.bytes == 250);
    load(Warm, fw, sizeof fw, 0);
    load(WarmNoStatus, fw, sizeof fw, -EPROTO);
    load(WarmSilent, fw, sizeof fw, -ETIMEDOUT);
    load(FunctionBusy, fw, sizeof fw, 0);
    load(FunctionStuck, fw, sizeof fw, -ETIMEDOUT);
    load(FunctionFailed, fw, sizeof fw, -EIO);
    load(FunctionOff, fw, sizeof fw, -EIO);
    load(ShortStatus, fw, sizeof fw, -EPROTO);
    load(BadChip, fw, sizeof fw, -ENODEV);
    load(ShortTransfer, fw, sizeof fw, -EIO);
    load(WrongWmt, fw, sizeof fw, -EPROTO);
    load(Busy, fw, sizeof fw, -EBUSY);
    load(CancelBlock, fw, sizeof fw, -ECANCELED);
    load(CancelFunction, fw, sizeof fw, -ECANCELED);
    setup = load(StalledBlock, fw, sizeof fw, 0);
    assert(setup.retries == 1 && setup.sections == 2 && setup.bytes == 751);
    puts("PASS offline WMT-only load, warm status, cancellation and bounded recovery");
    struct qcom_macos_btusb_result out = run(Normal, fw, sizeof fw, 0);
    assert(out.setup.sections == 2 && out.setup.bytes == 751 && out.setup.blocks == 4);
    run(IncompleteList, fw, sizeof fw, 0);
    out = run(Partial, fw, sizeof fw, 0);
    assert(out.setup.skipped == 1 && out.setup.blocks == 1 && out.setup.bytes == 250);
    out = run(Warm, fw, sizeof fw, 0);
    assert(out.setup.warm && !out.setup.blocks && out.setup.versions == 2);
    out = run(StalledBlock, fw, sizeof fw, 0);
    assert(out.setup.retries == 1 && out.setup.sections == 2);
    run(Busy, fw, sizeof fw, -EBUSY);
    run(BadChip, fw, sizeof fw, -ENODEV);
    run(ShortTransfer, fw, sizeof fw, -EIO);
    run(WrongWmt, fw, sizeof fw, -EPROTO);
    run(WrongReset, fw, sizeof fw, -ETIMEDOUT);
    run(FailedReset, fw, sizeof fw, -EIO);
    out = run(Silent, fw, sizeof fw, -ENOENT);
    assert(!out.matches && !out.scan.events && !out.scan.reports && out.scan.stopped);
    out = run(NoMatch, fw, sizeof fw, -ENOENT);
    assert(!out.matches && out.scan.reports == 3);
    run(WrongUuid, fw, sizeof fw, -ENOENT);
    run(Ambiguous, fw, sizeof fw, -EEXIST);
    run(CancelScan, fw, sizeof fw, -ECANCELED);
    run(ConnectTimeout, fw, sizeof fw, -ETIMEDOUT);
    run(WrongPeer, fw, sizeof fw, -EPROTO);
    run(BadHandle, fw, sizeof fw, -EPROTO);
    run(AttError, fw, sizeof fw, -EACCES);
    run(WrongCid, fw, sizeof fw, -ETIMEDOUT);
    out = run(CancelRead, fw, sizeof fw, -ECANCELED);
    assert(!out.nonce_reads && out.disconnected);
    out = run(BadAck, fw, sizeof fw, -ETIMEDOUT);
    assert(!out.write_acks && out.disconnected);
    out = run(NoDisconnect, fw, sizeof fw, -ETIMEDOUT);
    assert(out.write_acks && !out.disconnected);
    puts("PASS offline WMT, HCI, scan batches, target selection, ATT echo and cleanup");
    for (int i = 1; i < argc; ++i) real_image(argv[i]);
    return 0;
}
