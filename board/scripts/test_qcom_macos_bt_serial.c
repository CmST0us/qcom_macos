// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline cdev callbacks only. System is cu.BLTH, Transport is q8b-bth4.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
// The native LP64 tty requests carry the same payload as XNU's _64 requests.
#define user_termios termios
#define TIOCGETA_64 TIOCGETA
#define TIOCSETA_64 TIOCSETA
#define TIOCSETAW_64 TIOCSETAW
#define TIOCSETAF_64 TIOCSETAF
#else
#include <sys/sysmacros.h>
struct user_termios {
    uint64_t c_iflag, c_oflag, c_cflag, c_lflag;
    uint8_t c_cc[20];
    uint64_t c_ispeed, c_ospeed;
};
#define TIOCGETA_64 _IOR('t', 19, struct user_termios)
#define TIOCSETA_64 _IOW('t', 20, struct user_termios)
#define TIOCSETAW_64 _IOW('t', 21, struct user_termios)
#define TIOCSETAF_64 _IOW('t', 22, struct user_termios)
#define TIOCFLUSH _IOW('t', 16, int)
#define TIOCDRAIN _IO('t', 94)
#define TIOCSDTR _IO('t', 121)
#define TIOCCDTR _IO('t', 120)
enum { FREAD = 1, FWRITE = 2, PZERO = 22, PCATCH = 0x100 };
#endif

#define IO_NDELAY 0x0010
#define LCK_GRP_DECLARE(name, label) const char name[] __attribute__((unused)) = label
#define LCK_MTX_DECLARE(name, group) pthread_mutex_t name = PTHREAD_MUTEX_INITIALIZER

struct proc {
    int pid;
    const char *name;
};

static struct proc clients[] = {{101, "bluetoothd"}, {102, "QcomMacosRadio"}, {103, "q8b-radio-test"}};

static int reporter = 102;
static int proc_selfpid(void) { return reporter; }
static int proc_pid(struct proc *p) { return p->pid; }

static void proc_name(int pid, char *name, int size)
{
    for (unsigned i = 0; i < sizeof clients / sizeof clients[0]; ++i)
        if (clients[i].pid == pid) snprintf(name, (size_t)size, "%s", clients[i].name);
}

static _Thread_local bool locked;

static void lck_mtx_lock(pthread_mutex_t *lock)
{
    assert(!locked && !pthread_mutex_lock(lock));
    locked = true;
}

static void lck_mtx_unlock(pthread_mutex_t *lock)
{
    assert(locked && !pthread_mutex_unlock(lock));
    locked = false;
}

struct waiter {
    void *channel;
    bool ready;
    struct waiter *next;
};

static struct waiter *waiters;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static _Thread_local int (*sleep_step)(void);
static _Thread_local int (*copy_step)(void);

static void wakeup(void *channel)
{
    assert(locked);
    for (struct waiter *w = waiters; w; w = w->next)
        if (w->channel == channel) w->ready = true;
    assert(!pthread_cond_broadcast(&changed));
}

// A scheduled step runs after wait registration and before lock reacquisition.
// Unscripted stream I/O uses real threads and must wake on the right channel.
static int msleep(void *channel, pthread_mutex_t *lock, int priority, const char *reason,
                  struct timespec *timeout)
{
    assert(locked && priority == (PZERO | PCATCH));
    if (!strcmp(reason, "blth-open")) assert(timeout && timeout->tv_sec == 35);
    else if (!strcmp(reason, "blth-drain")) assert(timeout && timeout->tv_sec == 1);
    else assert(!strcmp(reason, "blth-io") && !timeout);
    struct waiter w = {.channel = channel, .next = waiters};
    waiters = &w;
    int rc = 0;
    if (sleep_step) {
        int (*step)(void) = sleep_step;
        sleep_step = NULL;
        lck_mtx_unlock(lock);
        rc = step();
        lck_mtx_lock(lock);
        assert(rc || w.ready);
    } else {
        assert(!timeout);
        while (!w.ready) assert(!pthread_cond_wait(&changed, lock));
    }
    struct waiter **link = &waiters;
    while (*link != &w) link = &(*link)->next;
    *link = w.next;
    return rc;
}

struct selinfo { unsigned records, wakes; };

static void selrecord(struct proc *p, struct selinfo *info, void *link)
{
    assert(locked && p && link == info);
    ++info->records;
}

static void selwakeup(struct selinfo *info)
{
    assert(locked && info->records > info->wakes);
    ++info->wakes;
}

typedef int64_t user_ssize_t;
struct uio {
    uint8_t *bytes;
    user_ssize_t remaining;
    int direction;
};

static user_ssize_t uio_resid(struct uio *uio) { return uio->remaining; }

static int uiomove(char *buffer, int count, struct uio *uio)
{
    assert(!locked && count > 0 && count <= uio->remaining);
    if (copy_step) {
        int (*step)(void) = copy_step;
        copy_step = NULL;
        int rc = step();
        if (rc) return rc;
    }
    if (uio->direction == FWRITE) memcpy(buffer, uio->bytes, (size_t)count);
    else memcpy(uio->bytes, buffer, (size_t)count);
    uio->bytes += count;
    uio->remaining -= count;
    return 0;
}

#define QCOM_MACOS_SERIAL_TEST
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter" // Fixed cdevsw signatures.
#include "../package/QcomMacosBtSerial.c"
#pragma clang diagnostic pop

int qcom_macos_bt_publish_h4(const struct qcom_macos_bt_address *address)
{
    assert(!locked);
    return address && address->bytes[5] == 1 ? 0 : EINVAL;
}

static dev_t device(unsigned end) { return makedev(37, end); }

static int open_end(unsigned end)
{
    int flags = FREAD | FWRITE;
    if (end == Transport) flags |= O_NONBLOCK;
    return serial_open(device(end), flags, S_IFCHR, &clients[end]);
}

static int close_end(unsigned end)
{
    return serial_close(device(end), FREAD | FWRITE, S_IFCHR, &clients[end]);
}

static void connect_pair(void)
{
    assert(!open_end(Transport));
    assert(!open_end(System));
}

static void close_pair(void)
{
    assert(!close_end(System));
    assert(!close_end(Transport));
}

static ssize_t transfer(unsigned end, int direction, void *data, size_t size, int flags)
{
    struct uio uio = {data, (user_ssize_t)size, direction};
    int rc = direction == FWRITE ? serial_write(device(end), &uio, flags)
                                 : serial_read(device(end), &uio, flags);
    assert(!locked && uio.remaining >= 0 && (size_t)uio.remaining <= size);
    return rc ? -rc : (ssize_t)size - uio.remaining;
}

static ssize_t put(unsigned end, const void *data, size_t size)
{
    return transfer(end, FWRITE, (void *)data, size, IO_NDELAY);
}

static ssize_t take(unsigned end, void *data, size_t size)
{
    return transfer(end, FREAD, data, size, IO_NDELAY);
}

static int control(unsigned end, u_long cmd, void *data)
{
    return serial_ioctl(device(end), cmd, data, FREAD | FWRITE, &clients[end]);
}

static int query(unsigned end, u_long cmd)
{
    int value = -1;
    assert(!control(end, cmd, &value));
    return value;
}

static int ready(unsigned end, int which)
{
    struct selinfo *info = which == FREAD ? &side[end].readers : &side[end].writers;
    return serial_select(device(end), which, info, &clients[end]);
}

static const uint8_t command[] = {1, 3, 0x0c, 0};
static const uint8_t event[] = {4, 0x0e, 4, 1, 3, 0x0c, 0x0c};
static int timed_out(void) { return EWOULDBLOCK; }
static int interrupted(void) { return EINTR; }
static int bad_address(void) { return EFAULT; }
static int close_worker(void) { return close_end(Transport); }
static int start_worker(void) { return open_end(Transport); }

static void expect_status(const char *expected)
{
    char row[192];
    assert(qcom_macos_bt_status(row, sizeof row) == strlen(expected));
    assert(!strcmp(row, expected));
    assert(!qcom_macos_bt_status(row, (unsigned)strlen(expected)));
}

static void test_receipt(void)
{
    const char *idle = "[q8b-bt] ready=0 open=0 hci=0 vendor=0 tx=0 rx=0 reset=0 version=0 fail=0";
    struct qcom_macos_bt_address address = {{2, 0, 0, 0, 0, 1}};
    uint8_t buf[32];
    char row[192];
    assert(!qcom_macos_bt_status(row, sizeof row));
    registered = true;
    assert(!open_end(Transport));
    assert(control(Transport, QCOM_MACOS_BT_H4_READY, NULL) == EINVAL);
    qcom_macos_bt_note("system=h4 rc=0 hci=13 vendor=70");
    expect_status(idle);
    assert(!control(Transport, QCOM_MACOS_BT_H4_READY, &address));
    qcom_macos_bt_note("system=h4 rc=0 hci=12 vendor=2");
    qcom_macos_bt_note("system=h4 rc=0 hci=13 vendor=70 extra");
    qcom_macos_bt_note("h4 opcode=0x0c03 status=0x00");
    expect_status("[q8b-bt] ready=1 open=0 hci=12 vendor=2 tx=0 rx=0 reset=0 version=0 fail=0");

    assert(!open_end(System));
    const uint8_t requests[] = {1, 3, 0x0c, 0, 1, 1, 0x10, 0};
    const uint8_t replies[] = {4, 0x0e, 4, 1, 3, 0x0c, 0,
                               4, 0x0e, 12, 1, 1, 0x10, 0, 12, 0, 0, 12, 2, 0, 0, 0};
    assert(put(System, requests, sizeof requests) == sizeof requests);
    expect_status("[q8b-bt] ready=1 open=1 hci=12 vendor=2 tx=0 rx=0 reset=0 version=0 fail=0");
    assert(take(Transport, buf, sizeof buf) == sizeof requests);
    reporter = 103;
    qcom_macos_bt_note("h4 opcode=0x0c03 status=0x0c");
    reporter = 102;
    qcom_macos_bt_note("h4 opcode=0x0c03");
    qcom_macos_bt_note("h4 opcode=0x0c03 status=0x00");
    qcom_macos_bt_note("h4 opcode=0x1001 status=0x00");
    assert(put(Transport, replies, sizeof replies) == sizeof replies);
    expect_status("[q8b-bt] ready=1 open=1 hci=12 vendor=2 tx=8 rx=0 reset=1 version=1 fail=0");
    assert(take(System, buf, sizeof buf) == sizeof replies);
    qcom_macos_bt_note("h4 opcode=0x1002 status=0x0c");
    expect_status("[q8b-bt] ready=1 open=1 hci=12 vendor=2 tx=8 rx=22 reset=1 version=1 fail=1");
    assert(!control(Transport, QCOM_MACOS_BT_H4_QUIESCE, NULL));
    expect_status("[q8b-bt] ready=0 open=0 hci=12 vendor=2 tx=0 rx=0 reset=1 version=1 fail=1");
    close_pair();

    assert(!open_end(Transport));
    assert(!serial_open(device(System), FREAD, S_IFCHR, &clients[2]));
    expect_status(idle);
    close_pair();
}

static void test_open(void)
{
    uint8_t buf[16];
    assert(open_end(2) == ENXIO && close_end(2) == ENXIO);
    assert(take(2, buf, 1) == -ENXIO && put(2, command, 1) == -ENXIO);
    assert(control(2, FIONREAD, buf) == ENXIO);
    assert(!serial_select(device(2), FREAD, NULL, &clients[0]));
    assert(serial_open(device(Transport), FREAD, S_IFCHR, &clients[2]) == EPERM);
    assert(take(Transport, buf, 1) == -ENXIO);
    sleep_step = timed_out;
    assert(open_end(System) == ETIMEDOUT);
    sleep_step = interrupted;
    assert(open_end(System) == EINTR);
    sleep_step = start_worker;
    assert(!open_end(System) && !sleep_step);
    assert(!put(System, NULL, 0) && !take(Transport, NULL, 0));
    assert(take(System, buf, 1) == -EAGAIN && take(Transport, buf, 1) == -EAGAIN);
    assert(put(System, command, sizeof command) == sizeof command);
    assert(serial_open(device(Transport), FREAD, S_IFCHR, &clients[2]) == EPERM);
    assert(open_end(System) == EBUSY && open_end(Transport) == EBUSY);
    assert(take(Transport, buf, sizeof buf) == sizeof command && !memcmp(buf, command, sizeof command));
    assert(!close_end(System));
    assert(put(Transport, event, sizeof event) == -ENXIO);
    assert(open_end(System) == EBUSY);
    assert(!close_end(Transport));

    assert(!open_end(Transport));
    assert(take(Transport, buf, 1) == -EAGAIN && put(Transport, event, 1) == -EAGAIN);
    unsigned wakes = side[Transport].writers.wakes;
    assert(!ready(Transport, FWRITE));
    assert(!open_end(System) && side[Transport].writers.wakes == wakes + 1);
    assert(ready(Transport, FWRITE) && !ready(Transport, FREAD));
    close_pair();
}

// Each direction carries different ACL data. Split the following H4 header
// two bytes before the ring boundary, then run both streams over several laps.
struct stream {
    unsigned from;
    size_t size;
    uint8_t bytes[4 * Capacity + 64];
};

static void make_stream(struct stream *s, unsigned from)
{
    s->from = from;
    for (unsigned lap = 0; lap < 4; ++lap) {
        for (unsigned frame = 0; frame < 16; ++frame) {
            unsigned size = frame == 15 ? 1017 : 1019;
            uint8_t header[] = {2, (uint8_t)(from + 1), 0x20, (uint8_t)size, (uint8_t)(size >> 8)};
            memcpy(s->bytes + s->size, header, sizeof header);
            s->size += sizeof header;
            for (unsigned i = 0; i < size; ++i)
                s->bytes[s->size++] = (uint8_t)(i + 31 * frame + 67 * lap + 113 * from);
        }
        if (!lap) assert(s->size == Capacity - 2);
        size_t size = from == System ? sizeof command : sizeof event;
        memcpy(s->bytes + s->size, from == System ? command : event, size);
        s->size += size;
    }
}

static void *produce(void *arg)
{
    struct stream *s = arg;
    for (size_t at = 0; at < s->size;) {
        size_t request = MIN(s->size - at, 997u);
        ssize_t n = transfer(s->from, FWRITE, s->bytes + at, request, 0);
        assert(n > 0 && (size_t)n <= request);
        at += (size_t)n;
    }
    return NULL;
}

static void *consume(void *arg)
{
    struct stream *s = arg;
    uint8_t buf[1301];
    for (size_t at = 0; at < s->size;) {
        ssize_t n = transfer(s->from ^ 1, FREAD, buf, sizeof buf, 0);
        assert(n > 0 && (size_t)n <= s->size - at);
        assert(!memcmp(buf, s->bytes + at, (size_t)n));
        at += (size_t)n;
    }
    return NULL;
}

static void test_duplex(void)
{
    struct stream streams[2] = {0};
    pthread_t readers[2], writers[2];
    connect_pair();
    for (unsigned i = 0; i < 2; ++i) {
        make_stream(&streams[i], i);
        assert(!pthread_create(&readers[i], NULL, consume, &streams[i]));
    }
    for (unsigned i = 0; i < 2; ++i)
        assert(!pthread_create(&writers[i], NULL, produce, &streams[i]));
    for (unsigned i = 0; i < 2; ++i) {
        assert(!pthread_join(writers[i], NULL));
        assert(!pthread_join(readers[i], NULL));
    }
    for (unsigned i = 0; i < 2; ++i) {
        assert(side[i].sent == streams[i].size && side[i ^ 1].received == streams[i].size);
        assert(!query(i, FIONREAD) && !query(i, TIOCOUTQ));
    }
    close_pair();
}

static int flush_output(void)
{
    int direction = FWRITE;
    return control(System, TIOCFLUSH, &direction);
}

static int consume_command(void)
{
    uint8_t bytes[sizeof command];
    assert(take(Transport, bytes, sizeof bytes) == sizeof command);
    assert(!memcmp(bytes, command, sizeof command));
    return 0;
}

static void test_control(void)
{
    struct user_termios line;
    uint8_t bytes[sizeof event];
    connect_pair();
    struct qcom_macos_bt_address address = {{2, 0, 0, 0, 0, 1}};
    assert(control(System, QCOM_MACOS_BT_H4_READY, &address) == ENOTTY);
    assert(!control(Transport, QCOM_MACOS_BT_H4_READY, &address));
    assert(!control(System, TIOCGETA_64, &line));
    assert(line.c_ospeed == 115200 && line.c_ispeed == 115200);
    assert(put(Transport, event, sizeof event) == sizeof event);
    assert(query(System, FIONREAD) == sizeof event);
    assert(query(Transport, TIOCOUTQ) == sizeof event && ready(System, FREAD));
    copy_step = bad_address;
    assert(take(System, bytes, sizeof bytes) == -EFAULT);
    assert(query(System, FIONREAD) == sizeof event);
    assert(!control(System, TIOCSETAF_64, &line));
    assert(!query(System, FIONREAD) && !ready(System, FREAD));
    assert(put(System, command, sizeof command) == sizeof command);
    sleep_step = timed_out;
    assert(control(System, TIOCDRAIN, NULL) == EWOULDBLOCK);
    sleep_step = consume_command;
    assert(!control(System, TIOCDRAIN, NULL));
    copy_step = flush_output;
    assert(put(System, command, sizeof command) == -EIO);
    assert(!query(System, TIOCOUTQ));
    assert(put(System, command, sizeof command) == sizeof command);
    sleep_step = flush_output;
    assert(control(System, TIOCDRAIN, NULL) == EIO);
    assert(put(System, command, sizeof command) == sizeof command);
    sleep_step = close_worker;
    assert(control(System, TIOCDRAIN, NULL) == ENXIO);
    assert(control(System, FIONREAD, bytes) == ENXIO);
    assert(!close_end(System));
    connect_pair();
    assert(!query(System, TIOCOUTQ) && !query(System, FIONREAD));
    close_pair();
}

static void test_quiesce(void)
{
    uint8_t bytes[16];
    connect_pair();
    assert(control(System, QCOM_MACOS_BT_H4_QUIESCE, NULL) == ENOTTY);
    assert(!control(Transport, QCOM_MACOS_BT_H4_QUIESCE, NULL));
    assert(!close_end(Transport));
    assert(!ready(System, FREAD) && ready(System, FWRITE));
    assert(take(System, bytes, sizeof bytes) == -EAGAIN);
    assert(put(System, command, sizeof command) == (ssize_t)sizeof command);
    stopping = true;
    assert(take(System, bytes, sizeof bytes) == -ENXIO);
    assert(ready(System, FREAD) && ready(System, FWRITE));
    stopping = false;
    quiesced = false;
    assert(!close_end(System));
    connect_pair();
    assert(put(System, command, sizeof command) == (ssize_t)sizeof command);
    assert(take(Transport, bytes, sizeof bytes) == (ssize_t)sizeof command);
    close_pair();
}

int main(void)
{
    alarm(20);
    test_receipt();
    test_open();
    test_duplex();
    test_control();
    test_quiesce();
    assert(!locked && !waiters && !sleep_step && !copy_step);
    puts("PASS H4 serial startup, duplex streams, queue control, quiesce, disconnect and reopen");
    return 0;
}
