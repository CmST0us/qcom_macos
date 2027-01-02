// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS H4 serial ABI reference: UniXNU/QcaBluetooth 2e10ce0c, src/qbt_tty.c.
// Copyright (c) 2026, UniXNU contributors. See ../UNIXNU-LICENSE.
//
// The front endpoint belongs to the system HCI transport. The other end
// belongs exclusively to the USB worker after controller initialization.
// This driver transports bytes only. It never generates a controller reply.
#ifndef QCOM_MACOS_SERIAL_TEST
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/filio.h>
#include <sys/proc.h>
#include <sys/select.h>
#include <sys/termios.h>
#include <sys/ttycom.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#endif
#include "QcomMacosBtAddress.h"

extern int qcom_macos_bt_publish_h4(const struct qcom_macos_bt_address *address);

enum { System = 0, Transport = 1, Capacity = 16384, Chunk = 512 };
#define QCOM_MACOS_IOSSIOSPEED _IOW('T', 2, uint64_t)
_Static_assert(sizeof(struct user_termios) == 72, "macOS 64-bit serial ABI");

struct endpoint {
    bool opened, disconnected, reading, writing;
    bool read_select, write_select;
    struct selinfo readers, writers;
    unsigned head, length;
    uint8_t input[Capacity];
    uint64_t received, sent;
};

static struct endpoint side[2];
static struct user_termios settings;
static int modem;
static bool registered, stopping, quiesced;
static struct h4_session {
    int relay_pid;
    bool published, bluetoothd;
    unsigned hci, vendor, reset, version, failed;
} h4;
static unsigned epoch, unknown_ioctls;
static LCK_GRP_DECLARE(serial_group, "QcomMacos.blth");
static LCK_MTX_DECLARE(serial_lock, &serial_group);

static void notify_read(struct endpoint *ep)
{
    wakeup(&ep->length);
    if (ep->read_select) {
        ep->read_select = false;
        selwakeup(&ep->readers);
    }
}

static void notify_write(struct endpoint *ep)
{
    wakeup(&ep->sent);
    if (ep->write_select) {
        ep->write_select = false;
        selwakeup(&ep->writers);
    }
}

static void reset_stream(void)
{
    ++epoch;
    for (int i = 0; i < 2; ++i) {
        struct endpoint *ep = &side[i];
        ep->head = ep->length = 0;
        bzero(ep->input, sizeof(ep->input));
        notify_read(ep);
        notify_write(ep);
    }
    wakeup(&side[Transport].opened);
}

static int serial_open(dev_t dev, int flags, int type, struct proc *p)
{
    unsigned index = (unsigned)minor(dev);
    if (index > Transport) return ENXIO;
    char process[32] = {0};
    proc_name(proc_pid(p), process, sizeof(process));
    if (index == Transport && strcmp(process, "QcomMacosRadio")) return EPERM;
    lck_mtx_lock(&serial_lock);
    struct endpoint *ep = &side[index];
    int rc = 0;
    if (stopping || (index == System && quiesced)) rc = ENXIO;
    else if (ep->opened || side[index ^ 1].disconnected) rc = EBUSY;
    else {
        if (index == Transport) {
            quiesced = false;
            h4 = (struct h4_session){.relay_pid = proc_pid(p)};
        }
        ep->opened = true;
        ep->disconnected = false;
        ep->received = ep->sent = 0;
        if (index == System) {
            settings = (struct user_termios){
                .c_cflag = CS8 | CREAD | CLOCAL | CRTSCTS, .c_ispeed = 115200, .c_ospeed = 115200,
            };
            modem = TIOCM_DTR | TIOCM_RTS;
            // The stock daemon may open before launchd starts our worker.
            // Only an actual HCI-ready USB session can complete this open.
            if (!side[Transport].opened) {
                struct timespec timeout = {35, 0};
                rc = msleep(&side[Transport].opened, &serial_lock, PZERO | PCATCH, "blth-open", &timeout);
                if (!rc && (!side[Transport].opened || ep->disconnected || stopping)) rc = ENXIO;
                if (rc == EWOULDBLOCK) rc = ETIMEDOUT;
            }
            h4.bluetoothd = !rc && !strcmp(process, "bluetoothd");
        }
        if (rc) {
            ep->opened = false;
            ep->disconnected = false;
        }
        reset_stream();
    }
    lck_mtx_unlock(&serial_lock);
    printf("[q8b-blth] open=%u pid=%d rc=%d\n", index, proc_pid(p), rc);
    return rc;
}

static int serial_close(dev_t dev, int flags, int type, struct proc *p)
{
    unsigned index = (unsigned)minor(dev);
    if (index > Transport) return ENXIO;
    lck_mtx_lock(&serial_lock);
    struct endpoint *ep = &side[index];
    struct endpoint *peer = &side[index ^ 1];
    const uint64_t received = ep->received, sent = ep->sent;
    ep->opened = ep->disconnected = false;
    if (index == System) h4.bluetoothd = false;
    if (index == Transport && quiesced) {
        ep->head = ep->length = 0;
        bzero(ep->input, sizeof(ep->input));
        notify_read(ep);
        notify_write(ep);
    } else {
        if (peer->opened) peer->disconnected = true;
        reset_stream();
    }
    lck_mtx_unlock(&serial_lock);
    printf("[q8b-blth] close=%u rx=%llu tx=%llu\n", index,
           (unsigned long long)received, (unsigned long long)sent);
    return 0;
}

static bool ended(const struct endpoint *ep)
{
    return stopping || !ep->opened || ep->disconnected;
}

// The relay already matches Reset and Read Local Version completions to
// outstanding commands and validates the controller version on the USB side.
void qcom_macos_bt_note(const char *note)
{
    unsigned hci = 0, vendor = 0, opcode = 0, status = 0;
    char extra;
    const bool identity = sscanf(note, "system=h4 rc=0 hci=%3u vendor=%5u%c", &hci, &vendor, &extra) == 2 &&
                          hci <= 255 && vendor <= 65535;
    const bool response = strlen(note) == sizeof("h4 opcode=0x0000 status=0x00") - 1 &&
                          sscanf(note, "h4 opcode=0x%4x status=0x%2x%c", &opcode, &status, &extra) == 2;
    if (!identity && !response) return;

    lck_mtx_lock(&serial_lock);
    if (h4.published && !quiesced && !ended(&side[Transport]) && proc_selfpid() == h4.relay_pid) {
        if (identity) {
            h4.hci = hci;
            h4.vendor = vendor;
        } else if (h4.bluetoothd && !ended(&side[System]) && side[Transport].received) {
            if (status) ++h4.failed;
            else if (opcode == 0x0c03) ++h4.reset;
            else if (opcode == 0x1001) ++h4.version;
        }
    }
    lck_mtx_unlock(&serial_lock);
}

unsigned qcom_macos_bt_status(char *row, unsigned cap)
{
    if (!__atomic_load_n(&registered, __ATOMIC_ACQUIRE)) return 0;
    lck_mtx_lock(&serial_lock);
    const struct h4_session sample = h4;
    const unsigned ready = sample.published && !quiesced && !ended(&side[Transport]);
    const unsigned open = sample.bluetoothd && !quiesced && !ended(&side[System]);
    // Count bytes consumed by the opposite endpoint, excluding queued or flushed writes.
    const uint64_t tx = open ? side[Transport].received : 0;
    const uint64_t rx = open ? side[System].received : 0;
    lck_mtx_unlock(&serial_lock);
    int n = snprintf(row, cap, "[q8b-bt] ready=%u open=%u hci=%u vendor=%u tx=%llu rx=%llu reset=%u version=%u fail=%u",
                     ready, open, sample.hci, sample.vendor, (unsigned long long)tx, (unsigned long long)rx,
                     sample.reset, sample.version, sample.failed);
    return n > 0 && (unsigned)n < cap ? (unsigned)n : 0;
}

// A writer appends to its peer's queue. A reader consumes its own. Keep
// uiomove outside the lock, and recheck the session before committing it.
static int serial_io(dev_t dev, struct uio *uio, int flags, bool writing)
{
    const unsigned index = (unsigned)minor(dev);
    if (index > Transport) return ENXIO;
    struct endpoint *ep = &side[index], *peer = &side[index ^ 1];
    struct endpoint *queue = writing ? peer : ep;
    bool *busy = writing ? &ep->writing : &ep->reading;
    uint8_t buffer[Chunk];
    int rc = 0;
    lck_mtx_lock(&serial_lock);
    if (*busy) {
        lck_mtx_unlock(&serial_lock);
        return EAGAIN;
    }
    *busy = true;
    const user_ssize_t initial = uio_resid(uio);
    while (uio_resid(uio) > 0) {
        if (ended(ep)) { rc = ENXIO; break; }
        if (index == System && quiesced && writing) {
            unsigned n = (unsigned)MIN((user_ssize_t)Chunk, uio_resid(uio));
            lck_mtx_unlock(&serial_lock);
            rc = uiomove((char *)buffer, (int)n, uio);
            lck_mtx_lock(&serial_lock);
            if (rc) break;
            ep->sent += n;
            continue;
        }
        unsigned available = writing ? Capacity - queue->length : queue->length;
        if ((!peer->opened && !(index == System && quiesced && !writing && available)) || !available) {
            if (initial != uio_resid(uio)) break;
            if (flags & IO_NDELAY) { rc = EAGAIN; break; }
            void *wait = writing ? (void *)&ep->sent : (void *)&ep->length;
            rc = msleep(wait, &serial_lock, PZERO | PCATCH, "blth-io", NULL);
            if (rc) break;
            continue;
        }
        const unsigned pos = writing ? (queue->head + queue->length) % Capacity : queue->head;
        unsigned n = MIN(available, MIN(Chunk, Capacity - pos));
        if (uio_resid(uio) < (user_ssize_t)n) n = (unsigned)uio_resid(uio);
        const unsigned generation = epoch;
        if (!writing) memcpy(buffer, queue->input + pos, n);
        lck_mtx_unlock(&serial_lock);
        rc = uiomove((char *)buffer, (int)n, uio);
        lck_mtx_lock(&serial_lock);
        if (rc) break;
        if (epoch != generation || ended(ep)) { rc = EIO; break; }
        if (writing) {
            memcpy(queue->input + pos, buffer, n);
            queue->length += n;
            ep->sent += n;
            notify_read(peer);
        } else {
            queue->head = (pos + n) % Capacity;
            queue->length -= n;
            ep->received += n;
            notify_write(peer);
        }
    }
    *busy = false;
    lck_mtx_unlock(&serial_lock);
    return rc;
}

static int serial_read(dev_t dev, struct uio *uio, int flags)
{
    return serial_io(dev, uio, flags, false);
}

static int serial_write(dev_t dev, struct uio *uio, int flags)
{
    return serial_io(dev, uio, flags, true);
}

static int serial_select(dev_t dev, int which, void *wql, struct proc *p)
{
    const unsigned index = (unsigned)minor(dev);
    if (index > Transport) return 0;
    struct endpoint *ep = &side[index], *peer = &side[index ^ 1];
    lck_mtx_lock(&serial_lock);
    bool ready = ended(ep);
    if (!ready && which == FREAD) {
        ready = ep->length != 0;
        if (!ready) {
            ep->read_select = true;
            selrecord(p, &ep->readers, wql);
        }
    } else if (!ready && which == FWRITE) {
        ready = (index == System && quiesced) || (peer->opened && peer->length < Capacity);
        if (!ready) {
            ep->write_select = true;
            selrecord(p, &ep->writers, wql);
        }
    }
    lck_mtx_unlock(&serial_lock);
    return ready;
}

static int serial_ioctl(dev_t dev, u_long command, caddr_t data, int flags, struct proc *p)
{
    const unsigned index = (unsigned)minor(dev);
    if (index > Transport) return ENXIO;
    struct endpoint *ep = &side[index], *peer = &side[index ^ 1];
    int rc = 0, value = 0;
    lck_mtx_lock(&serial_lock);
    if (ended(ep)) {
        lck_mtx_unlock(&serial_lock);
        return ENXIO;
    }
    if (command == TIOCDRAIN || command == TIOCSETAW_64 || command == TIOCSETAF_64) {
        if (peer->length) {
            const unsigned generation = epoch;
            struct timespec timeout = {1, 0};
            rc = msleep(&ep->sent, &serial_lock, PZERO | PCATCH, "blth-drain", &timeout);
            if (!rc && ended(ep)) rc = ENXIO;
            if (!rc && generation != epoch) rc = EIO;
            if (!rc && peer->length) rc = EAGAIN;
            if (rc) {
                lck_mtx_unlock(&serial_lock);
                return rc;
            }
        }
    }
    switch (command) {
    case QCOM_MACOS_BT_H4_READY: {
        // IORegistry publication can synchronously cause a client open.
        // Keep it outside the FIFO lock. The backend fd pins this session.
        lck_mtx_unlock(&serial_lock);
        if (index != Transport) return ENOTTY;
        rc = qcom_macos_bt_publish_h4((const struct qcom_macos_bt_address *)data);
        lck_mtx_lock(&serial_lock);
        if (!rc) h4.published = true;
        break;
    }
    case QCOM_MACOS_BT_H4_QUIESCE:
        if (index != Transport) rc = ENOTTY;
        else quiesced = true;
        break;
    case TIOCGETA_64:
        memcpy(data, &settings, sizeof(settings));
        break;
    case TIOCSETA_64:
    case TIOCSETAW_64:
    case TIOCSETAF_64:
        memcpy(&settings, data, sizeof(settings));
        if (command == TIOCSETAF_64) {
            ++epoch;
            ep->head = ep->length = 0;
            notify_write(peer);
        }
        break;
    case QCOM_MACOS_IOSSIOSPEED: {
        uint64_t speed;
        memcpy(&speed, data, sizeof(speed));
        settings.c_ispeed = settings.c_ospeed = speed;
        break;
    }
    case TIOCFLUSH:
        memcpy(&value, data, sizeof(value));
        ++epoch;
        if (!value || value & FREAD) ep->head = ep->length = 0;
        if (!value || value & FWRITE) peer->head = peer->length = 0;
        notify_write(ep);
        notify_write(peer);
        break;
    case TIOCDRAIN:
        break;
    case TIOCOUTQ:
    case FIONREAD:
        value = (int)(command == TIOCOUTQ ? peer->length : ep->length);
        memcpy(data, &value, sizeof(value));
        break;
    case TIOCMSET:
    case TIOCMBIS:
    case TIOCMBIC:
        memcpy(&value, data, sizeof(value));
        if (command == TIOCMSET) modem = value;
        else if (command == TIOCMBIS) modem |= value;
        else modem &= ~value;
        break;
    case TIOCSDTR: modem |= TIOCM_DTR; break;
    case TIOCCDTR: modem &= ~TIOCM_DTR; break;
    case TIOCMGET:
        value = modem;
        if (peer->opened && !ended(ep)) value |= TIOCM_CTS | TIOCM_CAR | TIOCM_DSR;
        memcpy(data, &value, sizeof(value));
        break;
    case TIOCEXCL: case TIOCNXCL: case FIONBIO: case FIOASYNC:
        break;
    default:
        rc = ENOTTY;
        if (unknown_ioctls++ < 8)
            printf("[q8b-blth] ioctl=%lx rc=%d\n", command, rc);
        break;
    }
    lck_mtx_unlock(&serial_lock);
    return rc;
}

#ifndef QCOM_MACOS_SERIAL_TEST
static const struct cdevsw transport_device = {
    .d_open = serial_open, .d_close = serial_close, .d_read = serial_read, .d_write = serial_write,
    .d_ioctl = serial_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = serial_select,
    .d_mmap = eno_mmap, .d_strategy = eno_strat, .d_reserved_1 = eno_getc, .d_reserved_2 = eno_putc,
};

void qcom_macos_bt_serial_init(void)
{
    int number = cdevsw_add(-1, &transport_device);
    if (number < 0) {
        printf("[q8b-blth] register=0\n");
        return;
    }
    (void)cdevsw_setkqueueok(number, &transport_device, 0);
    void *back = devfs_make_node(makedev(number, Transport), DEVFS_CHAR, UID_ROOT, GID_WHEEL,
                                 0600, "q8b-bth4");
    void *front = back ? devfs_make_node(makedev(number, System), DEVFS_CHAR, UID_ROOT, GID_WHEEL,
                                         0600, "cu.BLTH") : NULL;
    if (!front) {
        if (back) devfs_remove(back);
        cdevsw_remove(number, &transport_device);
    }
    __atomic_store_n(&registered, front != NULL, __ATOMIC_RELEASE);
    printf("[q8b-blth] register=%u\n", front != NULL);
}

void qcom_macos_bt_serial_stop(void)
{
    lck_mtx_lock(&serial_lock);
    stopping = true;
    quiesced = false;
    reset_stream();
    lck_mtx_unlock(&serial_lock);
}
#endif
