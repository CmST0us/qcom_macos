// One board per process. fd 0 carries one Ethernet frame per Unix datagram.
#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#include <glib.h>
#include <libslirp.h>

enum { HEADER_LEN = 14, MTU = 1500, FRAME_MAX = HEADER_LEN + MTU };

struct timer {
    void *data;
    int64_t expires_ms;
    bool armed;
};

struct adapter {
    struct timer timers[SLIRP_TIMER_NUM];
    uint64_t rx, tx, dropped, errors;
};

static volatile sig_atomic_t stopping;

static void stop(int signo)
{
    (void)signo;
    stopping = 1;
}

static void guest_error(const char *message, void *opaque)
{
    (void)message;
    struct adapter *adapter = opaque;
    adapter->errors++;
}

// Library warnings can contain guest data. Keep only a count.
static void slirp_log(const char *domain, GLogLevelFlags level, const char *message,
                      void *opaque)
{
    (void)domain;
    (void)message;
    struct adapter *adapter = opaque;
    if (level & (G_LOG_LEVEL_WARNING | G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_ERROR))
        adapter->errors++;
}

static slirp_ssize_t send_packet(const void *frame, size_t len, void *opaque)
{
    struct adapter *adapter = opaque;
    if (len >= HEADER_LEN && len <= FRAME_MAX) {
        ssize_t sent = send(STDIN_FILENO, frame, len, MSG_DONTWAIT);
        if (sent == (ssize_t)len) {
            adapter->tx++;
            return sent;
        }
        if (sent < 0 && (errno == EPIPE || errno == ECONNRESET || errno == ENOTCONN)) {
            stopping = 1;
        } else if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                   errno != ENOBUFS && errno != EINTR) {
            adapter->dropped++;
            return -1;
        }
    }
    // Dropping on backpressure lets the same thread keep servicing input and TCP.
    adapter->dropped++;
    return (slirp_ssize_t)len;
}

static int64_t clock_ns(void *opaque)
{
    (void)opaque;
    return g_get_monotonic_time() * 1000;
}

static void *new_timer(SlirpTimerId id, void *data, void *opaque)
{
    struct adapter *adapter = opaque;
    struct timer *timer = &adapter->timers[id];
    timer->data = data;
    return timer;
}

static void free_timer(void *handle, void *opaque)
{
    (void)opaque;
    struct timer *timer = handle;
    timer->armed = false;
}

static void mod_timer(void *handle, int64_t expires_ms, void *opaque)
{
    (void)opaque;
    struct timer *timer = handle;
    timer->expires_ms = expires_ms;
    timer->armed = true;
}

static uint32_t service_timers(Slirp *slirp, struct adapter *adapter)
{
    // Bound the parent lifetime check even when the network is idle.
    uint32_t timeout = 250;
    int64_t now_ms = g_get_monotonic_time() / 1000;
    for (int id = 0; id < SLIRP_TIMER_NUM; id++) {
        struct timer *timer = &adapter->timers[id];
        if (!timer->armed)
            continue;
        if (timer->expires_ms <= now_ms) {
            timer->armed = false;
            slirp_handle_timer(slirp, id, timer->data);
            timeout = 0;
        } else if (timer->expires_ms - now_ms < timeout) {
            timeout = (uint32_t)(timer->expires_ms - now_ms);
        }
    }
    return timeout;
}

// The single-threaded loop rebuilds its entire descriptor list before each poll.
static void socket_changed(slirp_os_socket fd, void *opaque)
{
    (void)fd;
    (void)opaque;
}

static void notify(void *opaque)
{
    (void)opaque;
}

static int add_poll(slirp_os_socket fd, int events, void *opaque)
{
    GArray *fds = opaque;
    struct pollfd pfd = {.fd = fd};
    if (events & SLIRP_POLL_IN)  pfd.events |= POLLIN;
    if (events & SLIRP_POLL_OUT) pfd.events |= POLLOUT;
    if (events & SLIRP_POLL_PRI) pfd.events |= POLLPRI;
    g_array_append_val(fds, pfd);
    return (int)fds->len - 1;
}

static int get_revents(int index, void *opaque)
{
    GArray *fds = opaque;
    short ready = g_array_index(fds, struct pollfd, index).revents;
    int events = 0;
    if (ready & POLLIN)  events |= SLIRP_POLL_IN;
    if (ready & POLLOUT) events |= SLIRP_POLL_OUT;
    if (ready & POLLPRI) events |= SLIRP_POLL_PRI;
    if (ready & POLLHUP) events |= SLIRP_POLL_HUP;
    if (ready & (POLLERR | POLLNVAL)) events |= SLIRP_POLL_ERR;
    return events;
}

static int run(Slirp *slirp, struct adapter *adapter, pid_t parent, GArray *fds)
{
    while (!stopping && getppid() == parent) {
        uint32_t timeout = service_timers(slirp, adapter);
        g_array_set_size(fds, 0);
        add_poll(STDIN_FILENO, SLIRP_POLL_IN, fds);
        slirp_pollfds_fill_socket(slirp, &timeout, add_poll, fds);
        int result = poll((struct pollfd *)fds->data, fds->len, (int)timeout);
        int poll_error = errno;
        slirp_pollfds_poll(slirp, result < 0, get_revents, fds);
        if (result < 0) {
            if (poll_error == EINTR)
                continue;
            return 1;
        }

        short events = g_array_index(fds, struct pollfd, 0).revents;
        if (events & POLLIN) {
            // The extra byte distinguishes a truncated datagram from a full MTU.
            uint8_t frame[FRAME_MAX + 1];
            ssize_t len = recv(STDIN_FILENO, frame, sizeof(frame), MSG_DONTWAIT);
            if (len == 0 || (len < 0 && (errno == ECONNRESET || errno == ENOTCONN)))
                return 0;
            if (len < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                    continue;
                return 1;
            }
            if (len < HEADER_LEN || len > FRAME_MAX) {
                adapter->dropped++;
                continue;
            }
            adapter->rx++;
            slirp_input(slirp, frame, (int)len);
        }
        if (events & (POLLHUP | POLLERR | POLLNVAL))
            return (events & POLLNVAL) ? 1 : 0;
    }
    return 0;
}

int main(int argc, char **argv)
{
    (void)argv;
    pid_t parent = getppid();
    if (argc != 1) {
        fputs("qcom-macos-slirp: expected no arguments\n", stderr);
        return 1;
    }
    if (parent == 1)
        return 0;
    int type;
    socklen_t size = sizeof(type);
    struct sockaddr_storage addr;
    socklen_t addr_len = sizeof(addr);
    if (getsockopt(STDIN_FILENO, SOL_SOCKET, SO_TYPE, &type, &size) < 0 ||
        type != SOCK_DGRAM ||
        getsockname(STDIN_FILENO, (struct sockaddr *)&addr, &addr_len) < 0 ||
        addr.ss_family != AF_UNIX) {
        fputs("qcom-macos-slirp: fd 0 must be a Unix datagram socket\n", stderr);
        return 1;
    }

    // Darwin's default 4 KiB queue holds just two full Ethernet frames.
    int receive_buffer = 64 * 1024;
    (void)setsockopt(STDIN_FILENO, SOL_SOCKET, SO_RCVBUF, &receive_buffer,
                     sizeof(receive_buffer));
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, stop);
    signal(SIGTERM, stop);
    unsetenv("SLIRP_DEBUG");
    const SlirpConfig config = {
        .version = 6,
        .restricted = 0,
        .in_enabled = true,
        .in6_enabled = false,
        .vnetwork.s_addr = inet_addr("10.0.2.0"),
        .vnetmask.s_addr = inet_addr("255.255.255.0"),
        .vhost.s_addr = inet_addr("10.0.2.2"),
        .vdhcp_start.s_addr = inet_addr("10.0.2.15"),
        .vnameserver.s_addr = inet_addr("10.0.2.3"),
        .if_mtu = MTU,
        .if_mru = MTU,
        .disable_host_loopback = true,
    };
    const SlirpCb callbacks = {
        .send_packet = send_packet,
        .guest_error = guest_error,
        .clock_get_ns = clock_ns,
        .timer_new_opaque = new_timer,
        .timer_free = free_timer,
        .timer_mod = mod_timer,
        .register_poll_socket = socket_changed,
        .unregister_poll_socket = socket_changed,
        .notify = notify,
    };
    struct adapter adapter = {0};
    g_log_set_handler("Slirp", G_LOG_LEVEL_MASK, slirp_log, &adapter);
    Slirp *slirp = slirp_new(&config, &callbacks, &adapter);
    if (!slirp) {
        fputs("qcom-macos-slirp: slirp_new failed\n", stderr);
        return 1;
    }
    GArray *fds = g_array_new(false, false, sizeof(struct pollfd));
    int status = run(slirp, &adapter, parent, fds);
    g_array_free(fds, true);
    slirp_cleanup(slirp);
    fprintf(stderr, "qcom-macos-slirp: rx=%" PRIu64 " tx=%" PRIu64 " dropped=%" PRIu64
            " errors=%" PRIu64 "\n",
            adapter.rx, adapter.tx, adapter.dropped, adapter.errors + status);
    return status;
}
