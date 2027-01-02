// SPDX-License-Identifier: MIT
#include "qcom_macos_bt_h4.h"
#include "qcom_macos_btusb_internal.h"
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

extern void qcom_macos_radio_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

enum {
    Command = 1, Acl = 2, Event = 4,
    Reset = 0x0c03, ReadLocalVersion = 0x1001, CommandLogLimit = 32,
    HostBatch = 16, IdleMs = 8, BulkReadMs = 2, BulkWriteMs = 1000, StallMs = 5000,
    // One maximal HCI ACL frame, plus the rest of the read completing it.
    InputBytes = 1 + 4 + UINT16_MAX + QCOM_MACOS_BTUSB_PACKET,
};

struct stream {
    uint8_t data[InputBytes];
    size_t used;
    uint64_t changed;
};

struct init_request {
    size_t first_byte; // Earliest possible reply in the USB event stream.
    unsigned pending;
    unsigned order; // Host command number, or zero for an ambiguous/invalid request.
};

struct bridge {
    struct qcom_macos_btusb *bt;
    int fd;
    struct stream host, acl;
    uint8_t output[2 * InputBytes];
    size_t offset, queued;
    uint64_t written, event_changed, next_bulk, deadline;
    bool host_backlog;
    unsigned long long commands, events, acl_in, acl_out;
    struct init_request reset, version;
    size_t event_bytes;
};

static unsigned wait_ms(struct bridge *h, unsigned limit)
{
    uint64_t now = now_ms(h->bt);
    if (now >= h->deadline) return 0;
    uint64_t left = h->deadline - now;
    return left < limit ? (unsigned)left : limit;
}

static bool init_opcode(uint16_t op)
{
    switch (op) {
    case 0x0c01: case Reset: // Set Event Mask, Reset
    case ReadLocalVersion: case 0x1002: case 0x1003: case 0x1004: case 0x1005: case 0x1009:
    case 0x2001: case 0x2002: case 0x2003: case 0x2060:
        return true;
    default:
        return false;
    }
}

static void track_request(struct bridge *h, uint16_t op, uint8_t length)
{
    if (op != Reset && op != ReadLocalVersion) return;
    struct init_request *req = op == Reset ? &h->reset : &h->version;
    // A coalesced USB read may already contain part or all of a later event.
    // It cannot answer a command sent after its first byte arrived.
    if (!req->pending) req->first_byte = h->event_bytes + h->bt->buffered;
    ++req->pending;
    // Neither command takes parameters. Overlapping identical opcodes have
    // no transaction ID, so drain their replies without claiming success.
    req->order = !length && req->pending == 1 && h->commands <= CommandLogLimit
                 ? (unsigned)h->commands : 0;
}

static bool consume_request(struct bridge *h, uint16_t op)
{
    struct init_request *req = op == Reset ? &h->reset : &h->version;
    struct init_request *other = op == Reset ? &h->version : &h->reset;
    if (!req->pending || h->event_bytes < req->first_byte) return false;
    --req->pending;
    if (!req->order) return false;
    if (other->pending && other->order && other->order < req->order) {
        other->order = 0; // Reversed completions cannot prove either exchange.
        return false;
    }
    return true;
}

static void note_response(struct bridge *h, const uint8_t *event, size_t len)
{
    if (len < 2 || len != 2u + event[1]) return;
    uint16_t op;
    if (event[0] == 0x0e && len >= 5) {
        op = get_le16(event + 3);
    } else if (event[0] == 0x0f && len == 6) {
        if (!event[2]) return; // Command Status accepted, still awaiting completion.
        op = get_le16(event + 4);
    } else {
        return;
    }
    if (!init_opcode(op)) return;
    // Even a malformed completion with an identifiable opcode consumes the
    // request. Keep real controller errors visible regardless of matching.
    bool tracked = op == Reset || op == ReadLocalVersion;
    bool matched = tracked && consume_request(h, op);
    if (len < 6) return;
    uint8_t status = event[0] == 0x0e ? event[5] : event[2];
    if (!status && tracked) {
        if (!matched) return;
        if (op == Reset && len != 6) return;
        const bool intel = h->bt->chip == QCOM_MACOS_BT_AX210;
        if (op == ReadLocalVersion &&
            (len != 14 ||
             (intel ? (event[6] < 11 || get_le16(event + 10) != 2)
                    : (event[6] != 13 || get_le16(event + 10) != 70))))
            return;
    }
    qcom_macos_radio_note("[q8b-bt] h4 opcode=0x%04x status=0x%02x", op, status);
}

// USB reads can outlive the host fd. Discard raw fragments while waiting
// for the first complete host frame, then drain both endpoints to idle
// before submitting it. Nothing received here can be a reply to this host.
static int drain_previous(struct bridge *h, bool starting)
{
    struct qcom_macos_btusb *bt = h->bt;
    uint8_t packet[QCOM_MACOS_BTUSB_PACKET];
    do {
        if (cancelled(bt)) return -ECANCELED;
        unsigned wait = wait_ms(h, BulkReadMs);
        if (!wait) break;
        int acl = bt->io.bulk(bt->io.context, true, packet, sizeof packet, wait);
        if (acl < 0 && acl != -ETIMEDOUT) return acl;
        if (acl > QCOM_MACOS_BTUSB_PACKET) return -EOVERFLOW;
        if (cancelled(bt)) return -ECANCELED;
        // Check the continuously armed interrupt last, right before TX.
        wait = wait_ms(h, h->host.used && !starting ? 1 : IdleMs);
        if (!wait) break;
        int event = bt->io.interrupt(bt->io.context, packet, wait);
        if (event < 0 && event != -ETIMEDOUT) return event;
        if (event > QCOM_MACOS_BTUSB_PACKET) return -EOVERFLOW;
        if (event <= 0 && acl <= 0) return 0;
    } while (starting && now_ms(bt) - h->host.changed < StallMs);
    return starting ? -ETIMEDOUT : 0;
}

static int send_frame(struct bridge *h, uint8_t *frame, size_t size)
{
    struct qcom_macos_btusb *bt = h->bt;
    if (!h->commands && !h->acl_out) {
        int rc = drain_previous(h, true);
        if (rc) return rc;
    }
    if (cancelled(bt)) return -ECANCELED;
    if (now_ms(bt) >= h->deadline) return -ETIMEDOUT;
    if (frame[0] == Command) {
        uint16_t op = get_le16(frame + 1);
        if (h->commands < CommandLogLimit && init_opcode(op))
            qcom_macos_radio_note("[q8b-bt] h4 opcode=0x%04x", op);
        int rc = qcom_macos_btusb_send(bt, op, frame + 4, frame[3]);
        if (rc) return rc;
        ++h->commands;
        track_request(h, op, frame[3]);
    } else {
        unsigned wait = wait_ms(h, BulkWriteMs);
        if (!wait) return -ETIMEDOUT;
        int n = bt->io.bulk(bt->io.context, false, frame + 1, (uint16_t)size, wait);
        if (n < 0) return n;
        if ((size_t)n != size) return -EIO; // Never replay an ambiguous USB write.
        ++h->acl_out;
        h->next_bulk = 0;
    }
    return 0;
}

static void consume(struct stream *s, size_t count)
{
    s->used -= count;
    if (s->used) memmove(s->data, s->data + count, s->used);
}

static int host_error(ssize_t n)
{
    if (!n || errno == EIO || errno == ENXIO) return -EPIPE;
    if (errno == EAGAIN || errno == EINTR) return 0;
    return -errno;
}

static int from_host(struct bridge *h)
{
    struct stream *s = &h->host;
    if (!h->host_backlog) {
        ssize_t n = read(h->fd, s->data + s->used, QCOM_MACOS_BTUSB_PACKET);
        if (n <= 0) return host_error(n);
        s->used += (size_t)n;
        s->changed = now_ms(h->bt);
    }

    // Bound each turn so a continuous host stream also gets its events.
    size_t at = 0;
    unsigned frames = 0;
    for (; frames < HostBatch && at < s->used; ++frames) {
        uint8_t *p = s->data + at;
        if (p[0] != Command && p[0] != Acl) return -EPROTO;
        if (s->used - at < (p[0] == Command ? 4u : 5u)) break;
        size_t size = p[0] == Command ? 3u + p[3] : 4u + get_le16(p + 3);
        if (size > UINT16_MAX) return -EMSGSIZE; // bulk() takes a 16-bit transfer size.
        if (s->used - at < 1 + size) break;
        int rc = send_frame(h, p, size);
        if (rc) return rc;
        at += 1 + size;
    }
    if (at) {
        consume(s, at);
        s->changed = now_ms(h->bt);
    }
    h->host_backlog = frames == HostBatch && s->used;
    return 0;
}

// Only complete frames enter the ring. A short host write can never splice
// an interrupt event into the middle of a fragmented ACL packet.
static void enqueue(struct bridge *h, uint8_t type, const uint8_t *data, size_t length)
{
    if (!h->queued) h->written = now_ms(h->bt);
    size_t pos = (h->offset + h->queued) % sizeof h->output;
    h->output[pos] = type;
    pos = (pos + 1) % sizeof h->output;
    size_t first = sizeof h->output - pos;
    if (first > length) first = length;
    memcpy(h->output + pos, data, first);
    if (first < length) memcpy(h->output, data + first, length - first);
    h->queued += 1 + length;
}

static int flush_output(struct bridge *h)
{
    if (!h->queued) return 0;
    size_t contiguous = sizeof h->output - h->offset;
    if (contiguous > h->queued) contiguous = h->queued;
    ssize_t n = write(h->fd, h->output + h->offset, contiguous);
    if (n <= 0) return host_error(n);
    h->queued -= (size_t)n;
    h->offset = (h->offset + (size_t)n) % sizeof h->output;
    h->written = now_ms(h->bt);
    return 0;
}

static int read_acl(struct bridge *h)
{
    struct qcom_macos_btusb *bt = h->bt;
    struct stream *s = &h->acl;
    unsigned wait = wait_ms(h, BulkReadMs);
    if (!wait) return 0;
    int n = bt->io.bulk(bt->io.context, true, s->data + s->used, QCOM_MACOS_BTUSB_PACKET, wait);
    if (n == -ETIMEDOUT || !n) {
        h->next_bulk = now_ms(bt) + IdleMs;
        return 0;
    }
    if (n < 0) return n;
    if (n > QCOM_MACOS_BTUSB_PACKET) return -EOVERFLOW;
    s->used += (size_t)n;
    s->changed = now_ms(bt);
    size_t at = 0;
    while (s->used - at >= 4) {
        size_t size = 4u + get_le16(s->data + at + 2);
        if (s->used - at < size) break;
        enqueue(h, Acl, s->data + at, size);
        ++h->acl_in;
        at += size;
    }
    if (at) consume(s, at);
    return 0;
}

static int from_controller(struct bridge *h)
{
    struct qcom_macos_btusb *bt = h->bt;
    if (!h->commands && !h->acl_out) return drain_previous(h, false);
    // Reserve an event, the partial ACL and one USB read with one H4
    // indicator per possible frame. Backpressure stops both reads together.
    size_t reserve = QCOM_MACOS_BTUSB_EVENT + 1 + h->acl.used + QCOM_MACOS_BTUSB_PACKET +
                     1 + QCOM_MACOS_BTUSB_PACKET / 4;
    if (sizeof h->output - h->queued < reserve) {
        unsigned wait = wait_ms(h, IdleMs);
        if (bt->io.delay_ms) bt->io.delay_ms(bt->io.context, wait);
        else if (poll(NULL, 0, (int)wait) < 0 && errno != EINTR) return -errno;
        return 0;
    }

    // The interrupt stays armed across waits. Bulk is synchronous and a
    // zero timeout would block forever. Keep all transport calls serialized.
    uint8_t event[QCOM_MACOS_BTUSB_EVENT];
    size_t before = bt->buffered;
    bool active = h->host.used || h->queued || now_ms(bt) >= h->next_bulk;
    unsigned wait = wait_ms(h, active ? 1 : IdleMs);
    if (!wait) return 0;
    int n = qcom_macos_btusb_event(bt, event, wait);
    if (n < 0 && n != -ETIMEDOUT) return n;
    if (n > 0 || before != bt->buffered) h->event_changed = now_ms(bt);
    if (n > 0) {
        enqueue(h, Event, event, (size_t)n);
        if (++h->events <= 64) {
            note_response(h, event, (size_t)n);
            h->event_bytes += (size_t)n;
        }
        int rc = flush_output(h);
        if (rc) return rc;
    }
    if (cancelled(bt)) return -ECANCELED;
    if (now_ms(bt) >= h->next_bulk) return read_acl(h);
    return 0;
}

static int pump(struct bridge *h, unsigned duration_ms)
{
    struct qcom_macos_btusb *bt = h->bt;
    uint64_t start = now_ms(bt);
    h->deadline = duration_ms ? start + duration_ms : UINT64_MAX;
    h->event_changed = start;
    h->next_bulk = start + IdleMs;
    while (!cancelled(bt)) {
        int rc = flush_output(h);
        if (rc) return rc;
        uint64_t now = now_ms(bt);
        if ((h->host.used && now - h->host.changed >= StallMs) ||
            (bt->buffered && now - h->event_changed >= StallMs) ||
            (h->acl.used && now - h->acl.changed >= StallMs) ||
            (h->queued && now - h->written >= StallMs)) return -ETIMEDOUT;
        if (now >= h->deadline)
            return h->host.used || bt->buffered || h->acl.used || h->queued ? -ETIMEDOUT : 0;
        rc = from_host(h);
        if (!rc) rc = from_controller(h);
        if (rc) return rc;
    }
    return -ECANCELED;
}

int qcom_macos_bt_h4_run(struct qcom_macos_btusb *bt, int fd, unsigned duration_ms)
{
    if (!bt || !bt->io.now_ms || !bt->io.control || !bt->io.interrupt || !bt->io.bulk ||
        bt->buffered > sizeof bt->pending || fd < 0) return -EINVAL;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0) return -errno;
    if ((flags & O_ACCMODE) != O_RDWR || !(flags & O_NONBLOCK)) return -EINVAL;
    struct stat st;
    if (fstat(fd, &st)) return -errno;
    if (!S_ISCHR(st.st_mode)) return -ENOTTY;

    struct bridge *h = calloc(1, sizeof *h);
    if (!h) return -ENOMEM;
    h->bt = bt;
    h->fd = fd;
    bt->buffered = 0;
    int rc = pump(h, duration_ms);
    bt->buffered = 0;
    qcom_macos_radio_note("[q8b-bt] h4 rc=%d commands=%llu events=%llu acl_in=%llu acl_out=%llu",
                   rc, h->commands, h->events, h->acl_in, h->acl_out);
    free(h);
    return rc;
}
