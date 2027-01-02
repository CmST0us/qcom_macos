// SPDX-License-Identifier: MIT
// A single LE central connection to the Q8B test peripheral, at ATT MTU 23.
#include "qcom_macos_btusb_internal.h"
#include "qcom_macos_ble_peer.h"

enum {
    ScanMs = 5000, ConnectMs = 8000, ReplyMs = 3000,
    ScanEnable = 0x200c, CreateConnection = 0x200d, CancelConnection = 0x200e,
    Disconnect = 0x0406, AttCid = 4, AttMtu = 23,
};

// Addresses never leave the lifetime of this probe.
struct target {
    uint8_t type, address[6];
    bool found, ambiguous;
};

static bool service_ad(const uint8_t *data, size_t length)
{
    bool found = false;
    while (length) {
        unsigned size = *data++;
        --length;
        if (!size) break;
        if (size > length) return false;
        if (data[0] == 0x06 || data[0] == 0x07) {
            if ((size - 1) % 16) return false;
            for (unsigned i = 1; i < size; i += 16)
                if (!memcmp(data + i, qcom_macos_ble_service_uuid_le, 16)) found = true;
        }
        data += size;
        length -= size;
    }
    return found;
}

static bool advertising_reports(const uint8_t *e, int n, struct target *peer,
                                struct qcom_macos_btusb_result *out)
{
    // Commit a batch only once all Num_Reports records, including RSSI,
    // account for the complete HCI parameter payload.
    if (n < 4 || !e[3] || e[3] > 25) return false;
    struct target next = *peer;
    unsigned matches = 0;
    int pos = 4;
    for (unsigned i = 0; i < e[3]; ++i) {
        if (n - pos < 10) return false;
        const uint8_t *r = e + pos;
        unsigned size = r[8];
        if (size > 31 || pos + 10 + (int)size > n || r[0] > 4 || r[1] > 3) return false;
        pos += 10 + size;
        // ADV_IND or SCAN_RSP, using the reported public or random address.
        if ((r[0] != 0 && r[0] != 4) || r[1] > 1 || !service_ad(r + 9, size)) continue;
        ++matches;
        if (next.found && (next.type != r[1] || memcmp(next.address, r + 2, 6)))
            next.ambiguous = true;
        next.found = true;
        next.type = r[1];
        memcpy(next.address, r + 2, 6);
    }
    if (pos != n) return false;
    *peer = next;
    out->matches += matches;
    out->scan.reports += e[3];
    ++out->scan.events;
    return true;
}

static int scan(struct qcom_macos_btusb *bt, struct target *peer, struct qcom_macos_btusb_result *out)
{
    // Default event mask plus LE Meta. Enable Connection Complete and
    // Advertising Report. Active scanning also obtains UUIDs in scan responses.
    const uint8_t mask[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0x1f, 0, 0x20};
    const uint8_t le_mask[8] = {3};
    const uint8_t params[] = {1, 0x30, 0, 0x30, 0, 0, 0};
    const uint8_t start[] = {1, 0}, stop[] = {0, 0};
    const uint8_t host_support[] = {1, 0};
    out->scan.stage = "le-host";
    int rc = qcom_macos_btusb_complete(bt, 0x0c6d, host_support, sizeof host_support, NULL, 0);
    if (rc) return rc;
    out->scan.stage = "event-mask";
    rc = qcom_macos_btusb_complete(bt, 0x0c01, mask, sizeof mask, NULL, 0);
    if (rc) return rc;
    out->scan.stage = "le-mask";
    rc = qcom_macos_btusb_complete(bt, 0x2001, le_mask, sizeof le_mask, NULL, 0);
    if (rc) return rc;
    out->scan.stage = "scan-params";
    rc = qcom_macos_btusb_complete(bt, 0x200b, params, sizeof params, NULL, 0);
    if (rc) return rc;
    out->scan.stage = "scan-enable";
    rc = qcom_macos_btusb_complete(bt, ScanEnable, start, sizeof start, NULL, 0);
    if (!rc) {
        out->scan.stage = "scan";
        uint64_t deadline = now_ms(bt) + ScanMs;
        for (;;) {
            uint8_t e[QCOM_MACOS_BTUSB_EVENT];
            int n = qcom_macos_btusb_until(bt, e, deadline);
            if (n == -ETIMEDOUT) break;
            if (n < 0 || e[0] == 0x10) {
                rc = n < 0 ? n : -EIO;
                break;
            }
            if (n >= 3 && e[0] == 0x3e && e[2] == 2 && !advertising_reports(e, n, peer, out))
                ++out->scan.malformed;
        }
    }
    // A lost enable ACK can still leave the controller scanning.
    const volatile sig_atomic_t *cancel = bt->cancel;
    bt->cancel = NULL;
    int stopped = qcom_macos_btusb_complete(bt, ScanEnable, stop, sizeof stop, NULL, 0);
    if (stopped) qcom_macos_btusb_complete(bt, 0x0c03, NULL, 0, NULL, 0);
    else ++out->scan.stopped;
    bt->cancel = cancel;
    if (rc) return rc;
    if (stopped) {
        out->scan.stage = "scan-stop";
        return stopped;
    }
    if (cancelled(bt)) return -ECANCELED;
    if (!peer->found) return -ENOENT;
    if (peer->ambiguous) return -EEXIST;
    return 0;
}

static int connect_peer(struct qcom_macos_btusb *bt, const struct target *peer, uint16_t *handle)
{
    // Direct initiator, 30 ms scan window, 15-30 ms interval, 4 s supervision.
    uint8_t params[25] = {0x30, 0, 0x30, 0, 0, peer->type};
    memcpy(params + 6, peer->address, 6);
    put_le16(params + 13, 12);
    put_le16(params + 15, 24);
    put_le16(params + 19, 400);
    int rc = qcom_macos_btusb_send(bt, CreateConnection, params, sizeof params);
    if (rc && rc != -ETIMEDOUT) return rc;
    uint64_t deadline = now_ms(bt) + ConnectMs;
    bool accepted = false;
    while (!rc) {
        uint8_t e[QCOM_MACOS_BTUSB_EVENT];
        int n = qcom_macos_btusb_until(bt, e, deadline);
        if (n < 0 || e[0] == 0x10) {
            rc = n < 0 ? n : -EIO;
            break;
        }
        if (e[0] == 0x0f && n == 6 && get_le16(e + 4) == CreateConnection) {
            if (e[2]) return -ECONNREFUSED;
            accepted = true;
        }
        if (e[0] != 0x3e || n < 4 || (e[2] != 1 && e[2] != 0x0a)) continue;
        if (e[3]) return -ECONNREFUSED;
        if (n != (e[2] == 1 ? 21 : 33) || get_le16(e + 4) > 0x0eff) {
            rc = -EPROTO;
            break;
        }
        *handle = get_le16(e + 4);
        if (!accepted || e[6] != 0 || e[7] != peer->type || memcmp(e + 8, peer->address, 6))
            return -EPROTO;
        return 0;
    }
    // A late successful connection can race Create Connection Cancel. Reset
    // this exclusively owned controller before releasing an unknown handle.
    const volatile sig_atomic_t *cancel = bt->cancel;
    bt->cancel = NULL;
    qcom_macos_btusb_complete(bt, CancelConnection, NULL, 0, NULL, 0);
    qcom_macos_btusb_complete(bt, 0x0c03, NULL, 0, NULL, 0);
    bt->cancel = cancel;
    return rc;
}

static int disconnect_peer(struct qcom_macos_btusb *bt, uint16_t handle)
{
    uint8_t cmd[3] = {0, 0, 0x13};
    put_le16(cmd, handle);
    int rc = qcom_macos_btusb_send(bt, Disconnect, cmd, sizeof cmd);
    if (rc) return rc;
    uint64_t deadline = now_ms(bt) + ReplyMs;
    for (;;) {
        uint8_t e[QCOM_MACOS_BTUSB_EVENT];
        int n = qcom_macos_btusb_until(bt, e, deadline);
        if (n < 0) return n;
        if (e[0] == 5 && n == 6 && get_le16(e + 3) == handle) return e[2] ? -EIO : 0;
        if (e[0] == 0x0f && n == 6 && get_le16(e + 4) == Disconnect && e[2]) return -EIO;
        if (e[0] == 0x10) return -EIO;
    }
}

static int send_att(struct qcom_macos_btusb *bt, uint16_t handle, const uint8_t *pdu, uint16_t length)
{
    if (cancelled(bt)) return -ECANCELED;
    uint8_t packet[8 + AttMtu];
    if (length > AttMtu) return -EMSGSIZE;
    put_le16(packet, handle); // host to controller, PB=00, non-flushable start
    put_le16(packet + 2, 4 + length);
    put_le16(packet + 4, length);
    put_le16(packet + 6, AttCid);
    memcpy(packet + 8, pdu, length);
    int n = bt->io.bulk(bt->io.context, false, packet, 8 + length, 1000);
    if (n < 0) return n;
    return (unsigned)n == 8 + length ? 0 : -EIO;
}

struct att_rx {
    uint8_t data[AttMtu];
    unsigned used, size;
};

// One inbound HCI ACL frame. Other links, vendor diagnostics and other CIDs
// cannot supply any part of an ATT reply.
static int acl_fragment(struct att_rx *rx, uint16_t handle, const uint8_t *packet, unsigned n)
{
    uint16_t flags = get_le16(packet);
    if ((flags & 0x0fff) != handle || (flags & 0xc000)) return 0;
    unsigned pb = flags >> 12;
    const uint8_t *data = packet + 4;
    if (pb == 1) {
        if (!rx->size) return 0;
    } else {
        if (pb == 3 || n < 4 || rx->size) return -EPROTO;
        if (get_le16(data + 2) != AttCid) return 0;
        rx->size = get_le16(data);
        if (!rx->size || rx->size > AttMtu) return -EPROTO;
        data += 4;
        n -= 4;
    }
    if (n > rx->size - rx->used) return -EPROTO;
    memcpy(rx->data + rx->used, data, n);
    rx->used += n;
    return rx->used == rx->size ? (int)rx->size : 0;
}

static int read_att(struct qcom_macos_btusb *bt, uint16_t handle, uint8_t opcode,
                    uint8_t *reply, unsigned expected)
{
    uint64_t deadline = now_ms(bt) + ReplyMs;
    uint8_t bytes[2 * QCOM_MACOS_BTUSB_PACKET + 4];
    unsigned pending = 0;
    struct att_rx rx = {0};
    for (;;) {
        if (cancelled(bt)) return -ECANCELED;
        uint64_t now = now_ms(bt);
        if (now >= deadline) return -ETIMEDOUT;
        int n = bt->io.bulk(bt->io.context, true, bytes + pending, QCOM_MACOS_BTUSB_PACKET,
                            (unsigned)(deadline - now));
        if (n < 0) return n;
        if (n > QCOM_MACOS_BTUSB_PACKET) return -EOVERFLOW;
        pending += (unsigned)n;
        while (pending >= 4) {
            unsigned size = get_le16(bytes + 2);
            if (size > QCOM_MACOS_BTUSB_PACKET) return -EMSGSIZE;
            if (pending < size + 4) break;
            int length = acl_fragment(&rx, handle, bytes, size);
            if (length < 0) return length;
            if (length) {
                if (rx.data[0] == 1) return -EACCES; // ATT Error Response
                if (rx.data[0] == opcode) {
                    if ((unsigned)length != expected) return -EPROTO;
                    memcpy(reply, rx.data, expected);
                    return 0;
                }
                rx = (struct att_rx){0};
            }
            pending -= size + 4;
            memmove(bytes, bytes + size + 4, pending);
        }
    }
}

static int exchange(struct qcom_macos_btusb *bt, uint16_t handle, struct qcom_macos_btusb_result *out)
{
    uint8_t request[5 + 16] = {8, 1, 0, 0xff, 0xff};
    memcpy(request + 5, qcom_macos_ble_characteristic_uuid_le, 16);
    out->stage = "att-read";
    int rc = send_att(bt, handle, request, sizeof request);
    if (rc) return rc;
    uint8_t response[4 + QCOM_MACOS_BLE_NONCE_SIZE];
    rc = read_att(bt, handle, 9, response, sizeof response);
    if (rc) return rc;
    if (response[1] != 2 + QCOM_MACOS_BLE_NONCE_SIZE || !get_le16(response + 2)) return -EPROTO;
    ++out->nonce_reads;

    // Preserve the exact two handle bytes and all opaque nonce bytes.
    out->stage = "att-write";
    response[1] = 0x12;
    rc = send_att(bt, handle, response + 1, sizeof response - 1);
    if (rc) return rc;
    uint8_t ack;
    rc = read_att(bt, handle, 0x13, &ack, 1);
    if (!rc) ++out->write_acks;
    return rc;
}

int qcom_macos_btusb_probe(struct qcom_macos_btusb *bt, const uint8_t *fw, size_t length,
                    struct qcom_macos_btusb_result *out)
{
    *out = (struct qcom_macos_btusb_result){0};
    int rc = qcom_macos_btusb_init(bt, fw, length, &out->setup);
    out->stage = out->setup.stage;
    if (rc) return rc;
    struct target peer = {0};
    rc = scan(bt, &peer, out);
    out->stage = out->scan.stage;
    if (rc) return rc;
    out->stage = "connect";
    uint16_t handle = UINT16_MAX;
    rc = connect_peer(bt, &peer, &handle);
    if (!rc) {
        ++out->connected;
        rc = exchange(bt, handle, out);
    }
    if (handle != UINT16_MAX) {
        const volatile sig_atomic_t *cancel = bt->cancel;
        bt->cancel = NULL;
        int close_rc = disconnect_peer(bt, handle);
        if (close_rc) qcom_macos_btusb_complete(bt, 0x0c03, NULL, 0, NULL, 0);
        else ++out->disconnected;
        bt->cancel = cancel;
        if (!rc) {
            out->stage = close_rc ? "disconnect" : "done";
            rc = close_rc;
        }
    }
    return rc;
}
