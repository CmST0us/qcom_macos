// SPDX-License-Identifier: MIT
// Offline: link qcom_macos_bt_h4.c and qcom_macos_btusb_hci.c. Only the PTY is real.
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "../runtime/qcom_macos_bt_h4.h"
#include "../runtime/qcom_macos_radio_trial.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <paths.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

struct bytes {
    const uint8_t *p;
    size_t left;
};

#define BYTES(array) ((struct bytes){array, sizeof array})

struct mock {
    struct qcom_macos_btusb bt;
    int fd, peer;
    volatile sig_atomic_t stop;
    uint64_t ticks, boot_ms;
    struct bytes host, expected, events, acl;
    struct bytes stale_events, stale_acl;
    size_t first_interrupt, buffered_at_write;
    unsigned fragments, interrupts, reads, writes;
    int event_error, read_error, write_error;
    bool short_write, cancel_wait, disconnect, live;
    pthread_t owner;
};

static char trace[4096], summary[241];

void qcom_macos_radio_note(const char *fmt, ...)
{
    va_list ap;
    char line[256];
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    assert(n > 9 && n <= 240 && !strncmp(line, "[q8b-bt] ", 9));
    for (int i = 0; i < n; ++i) assert(line[i] >= ' ' && line[i] <= '~');
    static const char prefix[] = "[q8b-bt] h4 opcode=";
    if (!strncmp(line, prefix, sizeof prefix - 1)) {
        size_t used = strlen(trace);
        int added = snprintf(trace + used, sizeof trace - used, "%s\n", line + sizeof prefix - 1);
        assert(added > 0 && (size_t)added < sizeof trace - used);
    } else {
        int rc, end = 0;
        unsigned long long commands, events, in, out;
        assert(sscanf(line, "[q8b-bt] h4 rc=%d commands=%llu events=%llu acl_in=%llu acl_out=%llu%n",
                      &rc, &commands, &events, &in, &out, &end) == 5 && end == n);
        memcpy(summary, line, (size_t)n + 1);
    }
}

static void advance(struct bytes *b, size_t n)
{
    assert(n <= b->left);
    b->p += n;
    b->left -= n;
}

static uint64_t clock_ms(void *ctx)
{
    struct mock *m = ctx;
    if (!m->live) return m->ticks;
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void delay(void *ctx, unsigned ms)
{
    struct mock *m = ctx;
    assert(ms <= 20);
    if (m->live) usleep(ms * 1000);
    else m->ticks += ms;
}

static int timeout(struct mock *m, unsigned ms)
{
    assert(ms);
    delay(m, ms);
    return -ETIMEDOUT;
}

static int receive(struct bytes *b, uint8_t *dst, size_t count)
{
    if (count > b->left) count = b->left;
    memcpy(dst, b->p, count);
    advance(b, count);
    return (int)count;
}

static int interrupt_in(void *ctx, uint8_t *dst, unsigned ms)
{
    struct mock *m = ctx;
    assert(pthread_equal(m->owner, pthread_self()) && ms);
    if (m->host.left && m->ticks >= m->boot_ms) {
        size_t n = ++m->fragments <= 2 ? 1 : m->host.left;
        assert(write(m->peer, m->host.p, n) == (ssize_t)n);
        advance(&m->host, n);
    }
    if (m->cancel_wait) m->stop = 1;
    if (m->disconnect && m->writes && !m->events.left && !m->acl.left && m->peer >= 0) {
        assert(!close(m->peer));
        m->peer = -1;
    }
    if (m->event_error) return m->event_error;
    if (m->stale_events.left) return receive(&m->stale_events, dst, QCOM_MACOS_BTUSB_PACKET);
    if (!m->writes) return timeout(m, ms);
    ++m->interrupts;
    if (!m->events.left || m->interrupts == 2) return timeout(m, ms);
    if (m->interrupts == 1)
        return receive(&m->events, dst, m->first_interrupt ? m->first_interrupt : 1);
    return receive(&m->events, dst, QCOM_MACOS_BTUSB_PACKET);
}

static int sent(struct mock *m, uint8_t type, const uint8_t *p, uint16_t n)
{
    assert(pthread_equal(m->owner, pthread_self()));
    assert(!m->stale_events.left && !m->stale_acl.left);
    assert(m->expected.left >= (size_t)n + 1 && m->expected.p[0] == type);
    assert(!memcmp(m->expected.p + 1, p, n));
    m->buffered_at_write = m->bt.buffered;
    advance(&m->expected, (size_t)n + 1);
    ++m->writes;
    if (m->write_error) return m->write_error;
    return m->short_write ? n - 1 : n;
}

static int control(void *ctx, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                   uint8_t *data, uint16_t length, unsigned ms)
{
    assert(type == 0x20 && !request && !value && !index && ms);
    assert(length >= 3 && length == 3 + data[2]);
    return sent(ctx, 1, data, length);
}

static int bulk(void *ctx, bool input, uint8_t *p, uint16_t length, unsigned ms)
{
    struct mock *m = ctx;
    assert(pthread_equal(m->owner, pthread_self()) && ms);
    if (!input) {
        assert(length >= 4 && length == 4 + p[2] + (p[3] << 8));
        return sent(m, 2, p, length);
    }
    assert(length == QCOM_MACOS_BTUSB_PACKET && ms <= 10);
    if (m->read_error) return m->read_error;
    if (m->stale_acl.left) return receive(&m->stale_acl, p, length);
    if (!m->writes) return timeout(m, ms);
    ++m->reads;
    if (!m->acl.left || m->reads == 2) return timeout(m, ms);
    return receive(&m->acl, p, m->reads == 1 ? 2 : length);
}

static void start(struct mock *m)
{
    trace[0] = summary[0] = 0;
    m->owner = pthread_self();
    m->bt.io = (struct qcom_macos_btusb_transport){
        .context = m, .control = control, .bulk = bulk,
        .interrupt = interrupt_in, .now_ms = clock_ms, .delay_ms = delay,
    };
    m->bt.cancel = &m->stop;
    // The master stands in for the caller-owned board character device.
    m->fd = posix_openpt(O_RDWR | O_NOCTTY);
    assert(m->fd >= 0);
    assert(!fcntl(m->fd, F_SETFL, O_NONBLOCK));
    assert(!fcntl(m->fd, F_SETFD, FD_CLOEXEC));
    assert(!grantpt(m->fd) && !unlockpt(m->fd));
    char name[128];
    assert(!ptsname_r(m->fd, name, sizeof name));
    m->peer = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC);
    assert(m->peer >= 0);
    struct termios tty;
    assert(!tcgetattr(m->peer, &tty));
    cfmakeraw(&tty);
    tty.c_iflag &= ~(IXON | IXOFF | IXANY);
    assert(!tcsetattr(m->peer, TCSANOW, &tty));
}

static void finish(struct mock *m)
{
    assert(!m->bt.buffered);
    if (m->peer >= 0) assert(!close(m->peer));
    int flags = fcntl(m->fd, F_GETFL);
    assert(flags >= 0 && (flags & O_ACCMODE) == O_RDWR && (flags & O_NONBLOCK));
    assert(fcntl(m->fd, F_GETFD) == FD_CLOEXEC);
    assert(!close(m->fd));
}

static void read_exact(int fd, uint8_t *data, size_t count)
{
    while (count) {
        ssize_t n = read(fd, data, count);
        assert(n > 0);
        count -= (size_t)n;
        data += n;
    }
}

static void expect_empty(int fd)
{
    assert(!fcntl(fd, F_SETFL, O_NONBLOCK));
    uint8_t extra;
    assert(read(fd, &extra, 1) < 0 && errno == EAGAIN);
}

// USB endpoints have independent ordering. Verify every byte and H4 boundary.
static void check_forwarded(int fd, struct bytes ev, struct bytes data)
{
    while (ev.left || data.left) {
        uint8_t type, frame[QCOM_MACOS_BTUSB_EVENT];
        read_exact(fd, &type, 1);
        assert(type == 2 || type == 4);
        struct bytes *b = type == 4 ? &ev : &data;
        assert(b->left >= (type == 4 ? 2u : 4u));
        size_t n = type == 4 ? 2u + b->p[1] : 4u + b->p[2] + (b->p[3] << 8);
        assert(n <= b->left && n <= sizeof frame);
        read_exact(fd, frame, n);
        assert(!memcmp(b->p, frame, n));
        advance(b, n);
    }
    expect_empty(fd);
}

static void test_relay_boot_args(void)
{
    struct qcom_macos_radio_options options;
    char usb_only[] = "q8b-usb=1 bt-transport-override=1 no-lc=1";
    assert(qcom_macos_radio_args(usb_only, &options));
    assert(options.resident && options.system_bt && options.h4 && !options.wlan && !options.lan);
    assert(!options.commissioning && !options.seconds);

    char disabled[] = "q8b-usb=1 bt-transport-override=1 no-lc=1 q8b-radio=0 q8b-wlan=0 "
                      "q8b-commission=0 data-persist=2 q8b-apfs=1";
    assert(qcom_macos_radio_args(disabled, &options) && options.resident && options.h4 && !options.commissioning);

    char with_network[] = "q8b-nvme=1 q8b-usb=1 q8b-radio=1 q8b-wlan=1 q8b-lan=1 "
                          "bt-transport-override=1 no-lc=1 data-persist=2 q8b-apfs=1";
    assert(qcom_macos_radio_args(with_network, &options));
    assert(options.resident && options.h4 && options.wlan && options.lan && !options.commissioning);

    char ram[] = "q8b-ram=1 data-persist=0 q8b-login-trace=1 autoreset=160 "
                 "q8b-radio=1 q8b-usb=1 bt-transport-override=1";
    assert(qcom_macos_radio_args(ram, &options) && options.h4 && !options.resident);
    char missing_usb[] = "q8b-apfs=1 data-persist=2 bt-transport-override=1";
    char conflicting[] = "q8b-apfs=1 data-persist=2 q8b-usb=1 bt-transport-override=1 q8b-wmt=1";
    char repeated[] = "q8b-apfs=1 data-persist=2 q8b-usb=1 bt-transport-override=1 q8b-usb=1";
    char timed[] = "q8b-apfs=1 data-persist=2 q8b-usb=1 bt-transport-override=1 autoreset=160";
    assert(!qcom_macos_radio_args(missing_usb, &options));
    assert(!qcom_macos_radio_args(conflicting, &options));
    assert(!qcom_macos_radio_args(repeated, &options));
    assert(!qcom_macos_radio_args(timed, &options));
}

static void test_wire(void)
{
    static const uint8_t host[] = {
        1, 3, 0x0c, 0,
        1, 0x0c, 0x04, 6, 0, 0xff, 3, 0x11, 0x13, 0x0d,
        2, 0x12, 0x20, 5, 0, 0x0a, 0x13, 0xff, 0, 3,
        2, 0x12, 0x10, 0, 0,
        1, 0x42, 0xfc, 1, 0xfe,
    };
    static const uint8_t events[] = {
        0x0e, 4, 1, 3, 0x0c, 0x0c,                 // nonzero Command Complete
        0x0f, 4, 1, 1, 1, 0x10,                    // nonzero Command Status
        0x17, 6, 0, 0xff, 3, 0x11, 0x13, 0x0d,     // Link Key Request
        0x0e, 4, 1, 0x0c, 4, 0x05,
        0xff, 3, 0x7f, 0, 0xfe, 0x10, 1, 0x01,
    };
    static const uint8_t acl[] = {
        0x34, 0x22, 4, 0, 0x13, 0, 0xff, 0x0d,
        0x34, 0x12, 3, 0, 0xa5, 3, 0x0a,
    };
    struct mock m = {.host = BYTES(host), .expected = BYTES(host),
                     .events = BYTES(events), .acl = BYTES(acl)};
    start(&m);
    assert(!qcom_macos_bt_h4_run(&m.bt, m.fd, 100));
    assert(!m.expected.left && !m.events.left && !m.acl.left && !m.bt.buffered);
    assert(m.reads >= 3);
    assert(!strcmp(trace, "0x0c03\n0x0c03 status=0x0c\n0x1001 status=0x01\n"));
    assert(!strcmp(summary, "[q8b-bt] h4 rc=0 commands=3 events=6 acl_in=2 acl_out=2"));
    check_forwarded(m.peer, BYTES(events), BYTES(acl));
    finish(&m);
}

static void check_init(struct bytes host, struct bytes events, const char *notes)
{
    struct mock m = {.expected = host, .events = events};
    start(&m);
    assert(write(m.peer, host.p, host.left) == (ssize_t)host.left);
    assert(!qcom_macos_bt_h4_run(&m.bt, m.fd, 100));
    assert(!m.expected.left && !m.events.left && !m.bt.buffered);
    if (strcmp(trace, notes)) {
        fprintf(stderr, "Expected H4 notes\n%sReceived\n%s", notes, trace);
        exit(1);
    }
    check_forwarded(m.peer, events, (struct bytes){0});
    finish(&m);
}

static void check_init_order(struct bytes host, struct bytes events, size_t early)
{
    // Submit Reset first. Queue Read Local Version for the following host
    // turn, after the interrupt containing Reset's complete event (6 bytes).
    struct mock m = {.expected = host, .events = events, .first_interrupt = 6 + early,
                     .host = {host.p + 4, host.left - 4}, .fragments = 2};
    start(&m);
    assert(write(m.peer, host.p, 4) == 4);
    assert(!qcom_macos_bt_h4_run(&m.bt, m.fd, 100));
    assert(m.writes == 2 && m.buffered_at_write == early && !m.expected.left && !m.events.left);
    assert(!strcmp(trace, early ? "0x0c03\n0x0c03 status=0x00\n0x1001\n"
                               : "0x0c03\n0x0c03 status=0x00\n0x1001\n0x1001 status=0x00\n"));
    check_forwarded(m.peer, events, (struct bytes){0});
    finish(&m);
}

static void test_init_replies(void)
{
    const uint8_t host[] = {1, 3, 0x0c, 0, 1, 1, 0x10, 0};
    const struct bytes reset = {host, 4}, version = {host + 4, 4};
    const uint8_t replies[] = {
        0x0e, 4, 1, 3, 0x0c, 0,
        0x0e, 12, 1, 1, 0x10, 0, 13, 0x34, 0x12, 12, 70, 0, 0xfe, 0xab,
    };
    const struct bytes reset_ok = {replies, 6}, version_ok = {replies + 6, 14};
    check_init_order(BYTES(host), BYTES(replies), 0);
    check_init_order(BYTES(host), BYTES(replies), 1);  // Version started before its request.
    check_init_order(BYTES(host), BYTES(replies), 14); // Entire version was already buffered.
    const uint8_t accepted[] = {0x0f, 4, 0, 1, 3, 0x0c, 0x0f, 4, 0, 1, 1, 0x10};
    check_init(BYTES(host), BYTES(accepted), "0x0c03\n0x1001\n");
    const uint8_t malformed_status[] = {0x0f, 3, 0, 1, 3, 0x0f, 5, 0, 1, 1, 0x10, 0};
    check_init(BYTES(host), BYTES(malformed_status), "0x0c03\n0x1001\n");
    uint8_t both[sizeof accepted + sizeof replies];
    memcpy(both, accepted, sizeof accepted);
    memcpy(both + sizeof accepted, replies, sizeof replies);
    check_init(BYTES(host), BYTES(both),
               "0x0c03\n0x1001\n0x0c03 status=0x00\n0x1001 status=0x00\n");
    check_init(reset, reset_ok, "0x0c03\n0x0c03 status=0x00\n");
    check_init(version, version_ok, "0x1001\n0x1001 status=0x00\n");
    const uint8_t mask[12] = {1, 1, 0x0c, 8};
    const uint8_t mask_ok[] = {0x0e, 4, 1, 1, 0x0c, 0};
    check_init(BYTES(mask), BYTES(mask_ok), "0x0c01\n0x0c01 status=0x00\n");

    // These are complete HCI frames with missing or excess return parameters.
    uint8_t bad[15] = {0};
    for (unsigned i = 0; i < 2; ++i) {
        struct bytes good = i ? version_ok : reset_ok;
        memcpy(bad, good.p, good.left);
        for (size_t n = 2; n <= good.left + 1; ++n) {
            if (n == good.left) continue;
            bad[1] = (uint8_t)(n - 2);
            check_init(i ? version : reset, (struct bytes){bad, n}, i ? "0x1001\n" : "0x0c03\n");
        }
    }
    const unsigned fields[] = {6, 10, 11}; // HCI version and both manufacturer bytes
    for (unsigned i = 0; i < sizeof fields / sizeof fields[0]; ++i) {
        memcpy(bad, version_ok.p, version_ok.left);
        bad[fields[i]] ^= 1;
        check_init(version, (struct bytes){bad, version_ok.left}, "0x1001\n");
    }

    const uint8_t params[] = {1, 3, 0x0c, 1, 0, 1, 1, 0x10, 1, 0};
    check_init(BYTES(params), BYTES(replies), "0x0c03\n0x1001\n");
    check_init(reset, version_ok, "0x0c03\n");
    check_init(version, reset_ok, "0x1001\n");
    uint8_t reversed[sizeof replies];
    memcpy(reversed, version_ok.p, version_ok.left);
    memcpy(reversed + version_ok.left, reset_ok.p, reset_ok.left);
    check_init(BYTES(host), BYTES(reversed), "0x0c03\n0x1001\n");

    // One request can yield at most one completion. A later success cannot
    // replace a terminal error or repair a malformed completion.
    const uint8_t duplicate[] = {0x0e, 4, 1, 3, 0x0c, 0, 0x0e, 4, 1, 3, 0x0c, 0};
    check_init(reset, BYTES(duplicate), "0x0c03\n0x0c03 status=0x00\n");
    const uint8_t overlap[] = {1, 3, 0x0c, 0, 1, 3, 0x0c, 0};
    check_init(BYTES(overlap), BYTES(duplicate), "0x0c03\n0x0c03\n");
    uint8_t failed[] = {0x0f, 4, 0x0c, 1, 3, 0x0c, 0x0e, 4, 1, 3, 0x0c, 0};
    check_init(reset, BYTES(failed), "0x0c03\n0x0c03 status=0x0c\n");
    memcpy(failed, reset_ok.p, reset_ok.left);
    failed[5] = 1;
    check_init(reset, BYTES(failed), "0x0c03\n0x0c03 status=0x01\n");
    uint8_t short_version[6 + 14] = {0x0e, 4, 1, 1, 0x10, 0};
    memcpy(short_version + 6, version_ok.p, version_ok.left);
    check_init(version, BYTES(short_version), "0x1001\n");
    short_version[5] = 0x0c;
    check_init(version, BYTES(short_version), "0x1001\n0x1001 status=0x0c\n");
}

static void test_boot_wait(void)
{
    // EAGAIN before the first host byte can last longer than a frame stall.
    const uint8_t cmd[] = {1, 0x42, 0xfc, 0};
    const uint8_t old_event[] = {0x0e, 4, 1, 3, 0x0c, 0};
    const uint8_t old_acl[] = {0x12, 0x20, 1, 0, 0xaa};
    struct mock m = {.boot_ms = 6000, .host = BYTES(cmd), .expected = BYTES(cmd),
                     .stale_events = BYTES(old_event), .stale_acl = BYTES(old_acl)};
    start(&m);
    assert(!qcom_macos_bt_h4_run(&m.bt, m.fd, 6200));
    assert(m.ticks == 6200 && m.writes == 1 && !m.expected.left);
    assert(!trace[0]);
    assert(!strcmp(summary, "[q8b-bt] h4 rc=0 commands=1 events=0 acl_in=0 acl_out=0"));
    expect_empty(m.peer); // The controller never answered this command.
    finish(&m);
}

static void test_reopen(void)
{
    const uint8_t host[] = {1, 1, 0x10, 0, 1, 3};
    const uint8_t event_head[] = {0x0e, 4, 1};
    const uint8_t acl_head[] = {0x34, 0x22};
    struct mock m = {.expected = {host, 4}, .events = BYTES(event_head), .acl = BYTES(acl_head),
                     .disconnect = true};
    start(&m);
    assert(write(m.peer, host, sizeof host) == (ssize_t)sizeof host);
    // Disconnect with a partial host command, interrupt event and ACL.
    assert(qcom_macos_bt_h4_run(&m.bt, m.fd, 100) == -EPIPE);
    assert(m.writes == 1 && !m.events.left && !m.acl.left && !m.expected.left);
    assert(!strcmp(trace, "0x1001\n"));
    assert(m.peer == -1);
    finish(&m);

    // Reuse the controller, with a queued event and late USB fragments.
    // The new command is already waiting before run gets its first turn.
    const uint8_t stale[] = {0x0e, 4, 1, 3, 0x0c, 0};
    const uint8_t late_events[] = {1, 0x10, 0, 0x0e, 4, 1, 3, 0x0c, 0};
    const uint8_t late_acl[] = {1, 0, 0xaa, 0x34, 0x22, 1, 0, 0xbb};
    const uint8_t cmd[] = {1, 3, 0x0c, 0};
    const uint8_t reply[] = {
        0x0e, 12, 1, 1, 0x10, 0, 13, 0x34, 0x12, 12, 70, 0, 0xfe, 0xab,
        0x0e, 4, 1, 3, 0x0c, 0x0c,
    };
    memcpy(m.bt.pending, stale, sizeof stale);
    m.bt.buffered = sizeof stale;
    m.stale_events = BYTES(late_events);
    m.stale_acl = BYTES(late_acl);
    m.disconnect = false;
    m.writes = m.interrupts = m.reads = 0;
    m.expected = BYTES(cmd);
    m.events = BYTES(reply);
    start(&m);
    assert(write(m.peer, cmd, sizeof cmd) == (ssize_t)sizeof cmd);
    assert(!qcom_macos_bt_h4_run(&m.bt, m.fd, 100));
    assert(m.writes == 1 && !m.expected.left && !m.events.left);
    assert(!strcmp(trace, "0x0c03\n0x0c03 status=0x0c\n"));
    assert(!strcmp(summary, "[q8b-bt] h4 rc=0 commands=1 events=2 acl_in=0 acl_out=0"));
    check_forwarded(m.peer, BYTES(reply), (struct bytes){0});
    finish(&m);
}

static void check_exit(struct mock m, unsigned duration, int result)
{
    start(&m);
    if (m.expected.left)
        assert(write(m.peer, m.expected.p, m.expected.left) == (ssize_t)m.expected.left);
    assert(qcom_macos_bt_h4_run(&m.bt, m.fd, duration) == result);
    assert(m.writes <= 1);
    if (m.stop) assert(!m.reads && !m.writes);
    finish(&m);
}

static void test_queue(void)
{
    uint8_t host[41 * 5];
    for (unsigned i = 0; i < 41; ++i)
        memcpy(host + i * 5, (uint8_t[]){1, 0x42, 0xfc, 1, (uint8_t)i}, 5);
    struct mock m = {.expected = BYTES(host)};
    start(&m);
    assert(write(m.peer, host, sizeof host) == (ssize_t)sizeof host);
    assert(!qcom_macos_bt_h4_run(&m.bt, m.fd, 50));
    assert(m.writes == 41 && !m.expected.left && m.ticks == 50);
    finish(&m);

    // A peer that never drains the slave must time out, even with no
    // overall runtime limit. One large packet fills the kernel TTY queue.
    uint8_t acl[4 + UINT16_MAX] = {1, 0x20, 0xff, 0xff};
    const uint8_t cmd[] = {1, 0x42, 0xfc, 0};
    check_exit((struct mock){.expected = BYTES(cmd), .acl = BYTES(acl)}, 0, -ETIMEDOUT);
}

static void test_errors(void)
{
    const uint8_t cmd[] = {1, 0x42, 0xfc, 0};
    const uint8_t acl[] = {2, 0x34, 0x12, 1, 0, 0x7f};
    const uint8_t bad[] = {4, 1, 0};
    const uint8_t huge[] = {2, 1, 0, 0xfc, 0xff};
    const uint8_t partial[] = {1, 3};
    const uint8_t version[] = {1, 1, 0x10, 0};
    const uint8_t incomplete[] = {0x0e, 12, 1, 1, 0x10, 0, 13};
    assert(qcom_macos_bt_h4_run(NULL, -1, 0) == -EINVAL);
    struct mock invalid = {0};
    start(&invalid);
    assert(qcom_macos_bt_h4_run(&invalid.bt, -1, 1) == -EINVAL);
    assert(qcom_macos_bt_h4_run(&invalid.bt, invalid.peer, 1) == -EINVAL); // blocking
    int fd = open(_PATH_DEVNULL, O_RDONLY | O_NONBLOCK);
    assert(fd >= 0 && qcom_macos_bt_h4_run(&invalid.bt, fd, 1) == -EINVAL);
    assert(!close(fd));
    fd = open(_PATH_DEVNULL, O_RDWR | O_NONBLOCK);
    assert(fd >= 0 && qcom_macos_bt_h4_run(&invalid.bt, fd, 1) == -EPIPE); // EOF
    assert(!close(fd));
    assert(qcom_macos_bt_h4_run(&invalid.bt, fd, 1) == -EBADF);
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    assert(!fcntl(pair[0], F_SETFL, O_NONBLOCK));
    assert(qcom_macos_bt_h4_run(&invalid.bt, pair[0], 1) == -ENOTTY);
    assert(!close(pair[0]) && !close(pair[1]));
    finish(&invalid);

    struct mock idle = {0};
    start(&idle);
    assert(!qcom_macos_bt_h4_run(&idle.bt, idle.fd, 1));
    assert(idle.ticks == 1 && !idle.reads);
    finish(&idle);
    check_exit((struct mock){0}, 50, 0);
    check_exit((struct mock){.stop = 1}, 0, -ECANCELED);
    check_exit((struct mock){.cancel_wait = true}, 0, -ECANCELED);
    check_exit((struct mock){.expected = BYTES(cmd), .cancel_wait = true}, 0, -ECANCELED);
    check_exit((struct mock){.expected = BYTES(cmd), .disconnect = true}, 0, -EPIPE);
    check_exit((struct mock){.expected = BYTES(cmd), .short_write = true}, 0, -EIO);
    // Only host fd errors indicate a hangup. Keep USB transfer failures intact.
    check_exit((struct mock){.expected = BYTES(cmd), .write_error = -ENXIO}, 0, -ENXIO);
    check_exit((struct mock){.expected = BYTES(cmd), .write_error = -ETIMEDOUT}, 0, -ETIMEDOUT);
    check_exit((struct mock){.expected = BYTES(acl), .short_write = true}, 0, -EIO);
    check_exit((struct mock){.expected = BYTES(acl), .write_error = -ETIMEDOUT}, 0, -ETIMEDOUT);
    check_exit((struct mock){.expected = BYTES(bad)}, 0, -EPROTO);
    check_exit((struct mock){.expected = BYTES(huge)}, 0, -EMSGSIZE);
    check_exit((struct mock){.expected = BYTES(partial)}, 0, -ETIMEDOUT);
    check_exit((struct mock){.expected = BYTES(cmd), .events = BYTES(partial)}, 0, -ETIMEDOUT);
    check_exit((struct mock){.expected = BYTES(version), .events = BYTES(incomplete)}, 0, -ETIMEDOUT);
    assert(!strcmp(trace, "0x1001\n"));
    check_exit((struct mock){.expected = BYTES(cmd), .acl = BYTES(partial)}, 0, -ETIMEDOUT);
    check_exit((struct mock){.event_error = -ENODEV}, 0, -ENODEV);
    check_exit((struct mock){.event_error = QCOM_MACOS_BTUSB_PACKET + 1}, 0, -EOVERFLOW);
    check_exit((struct mock){.read_error = -EIO}, 0, -EIO);
    check_exit((struct mock){.read_error = QCOM_MACOS_BTUSB_PACKET + 1}, 0, -EOVERFLOW);
}

struct client {
    int fd;
    struct bytes tx;
    const uint8_t *acl;
};

enum { AclSize = 4 + UINT16_MAX, Frames = 4 };

static void *slow_peer(void *ctx)
{
    struct client *client = ctx;
    while (client->tx.left) {
        ssize_t n = write(client->fd, client->tx.p, client->tx.left);
        assert(n > 0);
        advance(&client->tx, (size_t)n);
    }
    // Exceed the TTY high water mark and the entire bridge FIFO.
    usleep(200000);
    uint8_t frame[1 + AclSize];
    for (unsigned i = 0; i < Frames; ++i) {
        read_exact(client->fd, frame, sizeof frame);
        assert(frame[0] == 2 && !memcmp(frame + 1, client->acl + i * AclSize, AclSize));
    }
    assert(!close(client->fd));
    return NULL;
}

static void test_backpressure(void)
{
    uint8_t host[1 + UINT16_MAX + 4 + 255] = {2, 0x23, 0x21, 0xfb, 0xff};
    size_t at = 1 + UINT16_MAX;
    memcpy(host + at, (uint8_t[]){1, 0x42, 0xfc, 255}, 4);
    for (size_t i = 5; i < at; ++i) host[i] = (uint8_t)i;
    for (size_t i = at + 4; i < sizeof host; ++i) host[i] = (uint8_t)i;
    uint8_t *acl = malloc(AclSize * Frames);
    assert(acl);
    for (size_t i = 0; i < AclSize * Frames; ++i) acl[i] = (uint8_t)i;
    for (unsigned i = 0; i < Frames; ++i)
        memcpy(acl + i * AclSize, (uint8_t[]){(uint8_t)i, 0x20, 0xff, 0xff}, 4);
    struct mock m = {.live = true, .expected = BYTES(host), .acl = {acl, AclSize * Frames}};
    start(&m);
    struct client client = {.fd = m.peer, .tx = BYTES(host), .acl = acl};
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, slow_peer, &client));
    assert(qcom_macos_bt_h4_run(&m.bt, m.fd, 0) == -EPIPE);
    assert(!pthread_join(thread, NULL));
    m.peer = -1;
    assert(!m.expected.left && !m.acl.left && m.writes == 2);
    assert(strstr(summary, "commands=1 events=0 acl_in=4 acl_out=1"));
    finish(&m);
    free(acl);
}

int main(void)
{
    alarm(15);
    test_relay_boot_args();
    test_wire();
    test_init_replies();
    test_boot_wait();
    test_reopen();
    test_queue();
    test_errors();
    test_backpressure();
    alarm(0);
    puts("PASS offline H4 init replies, character fd, boot wait, reopen, USB framing, backpressure, timeouts, cancellation and hangup");
    return 0;
}
