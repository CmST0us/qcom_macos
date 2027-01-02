// SPDX-License-Identifier: MIT
// The mount task starts the USB H4 relay. Diagnostic images also run a job.
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include "qcom_macos_radio_trial.h"
#include "qcom_macos_btusb.h"
#include "qcom_macos_bt_h4.h"
#include "qcom_macos_btusb_internal.h"
#include "../package/QcomMacosBtAddress.h"
#include <sys/ioctl.h>
#include <sys/stat.h>
#if !QCOM_MACOS_H4_RELAY_ONLY
#include <pthread.h>
#include "qcom_macos_bt_compat.h"
#include "qcom_macos_radio_net.h"
#include "qcom_macos_radio_cw.h"
#include "qcom_macos_cw_log.h"
extern int qcom_macos_bt_publish(uint64_t interface_id);
extern void qcom_macos_bt_observe(unsigned seconds, const volatile sig_atomic_t *cancel, uint64_t ready_ms);
#endif

extern const uint8_t mtk_fw_bt[];
extern const unsigned mtk_fw_bt_len;
extern const uint8_t ax210_fw_bt_sfi[];
extern const unsigned ax210_fw_bt_sfi_len;
extern const uint8_t ax210_fw_bt_ddc[];
extern const unsigned ax210_fw_bt_ddc_len;
static volatile sig_atomic_t stop_requested;
static int report_error;

__attribute__((used, section("__TEXT,__info_plist")))
static const char info_plist[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<plist version=\"1.0\"><dict>"
    "<key>CFBundleIdentifier</key><string>org.unixnu.QcomMacos.radio</string>"
    "<key>CFBundleName</key><string>QcomMacos Radio</string>"
    "<key>NSBluetoothAlwaysUsageDescription</key>"
    "<string>Power on the RadxaQ8B Bluetooth controller and check its connection to macOS.</string>"
    "</dict></plist>";

static void stop(int sig)
{
    stop_requested = sig;
}

void qcom_macos_radio_note(const char *format, ...)
{
    char line[256];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (length <= 0 || (size_t)length >= sizeof line) {
        __atomic_store_n(&report_error, EINVAL, __ATOMIC_RELAXED);
        return;
    }
    if (sysctlbyname("kern.q8b_radio_note", NULL, NULL, line, (size_t)length))
        __atomic_store_n(&report_error, errno, __ATOMIC_RELAXED);
}

static uint64_t uptime(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / NSEC_PER_SEC;
}

#if !QCOM_MACOS_H4_RELAY_ONLY
static void *network(void *unused)
{
    (void)unused;
    @autoreleasepool {
        qcom_macos_radio_net(&stop_requested);
    }
    return NULL;
}

static void *wired_network(void *unused)
{
    (void)unused;
    @autoreleasepool {
        radxa_q8b_lan_net(&stop_requested);
    }
    return NULL;
}

static void *corewlan(void *context)
{
    @autoreleasepool {
        unsigned deadline = *(const unsigned *)context;
        // Bound the diagnostics so boot-time log collection can run before
        // the service exits, including on a slow or unresponsive framework.
        qcom_macos_radio_cw(&stop_requested, MIN(deadline - 10, 165u));
        qcom_macos_cw_log(&stop_requested, deadline);
    }
    return NULL;
}

static void *commission_wifi(void *unused)
{
    (void)unused;
    @autoreleasepool {
        qcom_macos_wifi_commission(&stop_requested);
    }
    return NULL;
}

static void *commission_scans(void *unused)
{
    (void)unused;
    @autoreleasepool {
        // Let the system perform its own first scan, auto-join and DHCP.
        while (!stop_requested && uptime() < 45) usleep(100000);
        qcom_macos_wifi_scan_commission(&stop_requested, 165);
    }
    return NULL;
}

static int commission_networks(struct qcom_macos_radio_options options)
{
    signal(SIGTERM, stop);
    signal(SIGINT, stop);
    bool wifi = options.wlan && options.commissioning;
    pthread_t connection, observer;
    int net_rc = wifi ? pthread_create(&connection, NULL, commission_wifi, NULL) : 0;
    int scan_rc = wifi ? pthread_create(&observer, NULL, commission_scans, NULL) : 0;
    if (net_rc) qcom_macos_radio_note("[q8b-net] thread=%d", net_rc);
    if (scan_rc) qcom_macos_radio_note("[q8b-net] cw_thread=%d", scan_rc);
    if (options.lan) radxa_q8b_lan_commission(&stop_requested);
    if (wifi && !scan_rc) pthread_join(observer, NULL);
    if (wifi && !net_rc) pthread_join(connection, NULL);
    return net_rc || scan_rc ? 2 : 0;
}

static int usb_bluetooth(unsigned seconds, struct qcom_macos_radio_options options)
{
    if (options.wmt_only || options.h4) {
        // Only the launchd job has the system bootstrap namespace. The
        // early process either released USB or is still pumping H4.
        uint64_t ready_ms = 0;
        size_t size = sizeof ready_ms;
        int rc = sysctlbyname("kern.q8b_bt_handoff", &ready_ms, &size, NULL, 0) ? -errno : 0;
        if (!rc && (size != sizeof ready_ms || !ready_ms || ready_ms > (uptime() + 1) * 1000)) rc = -ENXIO;
        if (options.h4) qcom_macos_radio_note("[q8b-bt] system=relay rc=%d", rc);
        else qcom_macos_radio_note("[q8b-bt] system=preload rc=%d", rc);
        if (options.auto_usb) qcom_macos_radio_note("[q8b-bt] system=auto rc=%d", rc);
        if (!rc) qcom_macos_bt_observe(seconds, &stop_requested, ready_ms);
        return rc;
    }
    // launchd can run the job before the hub has announced interface zero.
    struct qcom_macos_btusb_result result = {0};
    int rc = -ENODEV;
    while (!stop_requested && uptime() + 25 < seconds) {
        rc = qcom_macos_btusb_run_cancelable(mtk_fw_bt, mtk_fw_bt_len, &result, &stop_requested);
        if (rc != -ENODEV && rc != -EBUSY) break;
        if (strcmp(result.stage, "usb-open") || uptime() > 75) break;
        sleep(2);
    }
    qcom_macos_radio_note("[q8b-bt] rc=%d hci=%u vendor=%u reports=%u complete=%u", rc,
                   result.setup.version.hci, result.setup.version.manufacturer, result.scan.reports,
                   !rc && result.connected && result.nonce_reads && result.write_acks && result.disconnected);
    if (options.system_bt && !stop_requested && result.interface_id && (rc == 0 || rc == -ENOENT) &&
        result.scan.stopped && uptime() + 35 < seconds) {
        int published = qcom_macos_bt_publish(result.interface_id);
        if (published) return published;
        qcom_macos_bt_observe(seconds, &stop_requested, 0);
    }
    return rc;
}
#endif

static int h4_bluetooth(unsigned seconds)
{
    struct stat out;
    if (fstat(STDOUT_FILENO, &out) || !S_ISFIFO(out.st_mode)) return -EINVAL;
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, stop);
    signal(SIGINT, stop);
    qcom_macos_radio_note("[q8b-bt] relay=1");
    while (seconds && !stop_requested && uptime() < 18) usleep(50000);
    // Try immediately. On an early mount, allow the xHCI worker and its hub
    // to enumerate through the previous six-second startup point.
    uint64_t open_deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 2ull * NSEC_PER_SEC;
    if (seconds) open_deadline = 75ull * NSEC_PER_SEC;
    else if (open_deadline < 6ull * NSEC_PER_SEC) open_deadline = 6ull * NSEC_PER_SEC;
    struct qcom_macos_btusb bt = {0};
    struct qcom_macos_btusb_setup setup = {0};
    int rc = -ENODEV;
    while (!stop_requested && (!seconds || uptime() + 35 < seconds)) {
        rc = qcom_macos_btusb_open(&bt);
        if (bt.open_cleanup_error || (rc != -ENODEV && rc != -EBUSY) ||
            clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= open_deadline) break;
        usleep(seconds ? 2000000 : 250000);
    }
    if (rc) return rc;
    bt.cancel = &stop_requested;
    const bool intel = bt.chip == QCOM_MACOS_BT_AX210;
    if (intel) {
        rc = qcom_macos_btusb_intel_setup(&bt, ax210_fw_bt_sfi, ax210_fw_bt_sfi_len,
                                   ax210_fw_bt_ddc, ax210_fw_bt_ddc_len, &setup, true);
        qcom_macos_radio_note("[q8b-btusb] intel cnvi_top=0x%08x cnvr_top=0x%08x cnvi_bt=0x%08x img=%u sbe=%u rc=%d stage=%s",
                       setup.intel_cnvi_top, setup.intel_cnvr_top, setup.intel_cnvi_bt,
                       setup.intel_img_type, setup.intel_sbe_type, rc, setup.stage ?: "");
    } else {
        rc = qcom_macos_btusb_load_wmt(&bt, mtk_fw_bt, mtk_fw_bt_len, &setup);
    }
    if (!rc) {
        // Exercise the same release boundary as the system USB driver.
        // No open pipe or buffered bytes can carry an old reply forward.
        rc = qcom_macos_btusb_reopen(&bt);
        qcom_macos_radio_note("[q8b-bt] system=reopen rc=%d", rc);
    }
    if (!rc) {
        uint64_t begin = seconds ? now_ms(&bt) : 0;
        rc = qcom_macos_btusb_resume_hci(&bt, &setup);
        qcom_macos_radio_note("[q8b-bt] system=resume rc=%d stage=%s", rc, setup.stage);
        if (!rc && seconds) {
            uint64_t resumed = now_ms(&bt);
            int control_rc;
            int check = qcom_macos_btusb_check_version(&bt, &setup.version, false, &control_rc);
            qcom_macos_radio_note("[q8b-bt] system=recipient device_ms=%llu ep0=%d rc=%d intf_ms=%llu",
                           (unsigned long long)(resumed - begin), control_rc, check,
                           (unsigned long long)(now_ms(&bt) - resumed));
            if (!check) {
                uint64_t sent = now_ms(&bt);
                check = qcom_macos_btusb_check_version(&bt, &setup.version, true, &control_rc);
                qcom_macos_radio_note("[q8b-bt] system=legacy ep0=%d rc=%d ms=%llu",
                               control_rc, check, (unsigned long long)(now_ms(&bt) - sent));
            }
        }
    }
    qcom_macos_radio_note("[q8b-btusb] queries=%u sections=%u skipped=%u blocks=%u bytes=%u retries=%u "
                   "warm=%u resets=%u versions=%u", setup.queries, setup.sections, setup.skipped,
                   setup.blocks, setup.bytes, setup.retries, setup.warm, setup.resets, setup.versions);
    // Publish the backend only after the real controller accepted HCI Reset
    // and reported its version. The system opens its normal cu.BLTH port.
    int port = -1;
    const bool valid_version = intel
        ? (setup.version.hci >= 11 && setup.version.manufacturer == 2)
        : (setup.version.hci == 13 && setup.version.manufacturer == 70);
    if (!rc && !valid_version) rc = -ENODEV;
    if (!rc) {
        port = open("/dev/q8b-bth4", O_NOFOLLOW | O_CLOEXEC | O_RDWR | O_NONBLOCK | O_NOCTTY);
        if (port < 0) rc = -errno;
    }
    if (!rc) {
        uint8_t little[6];
        rc = qcom_macos_btusb_complete(&bt, 0x1009, NULL, 0, little, sizeof little);
        if (!rc) {
            struct qcom_macos_bt_address address;
            for (unsigned i = 0; i < sizeof little; ++i) address.bytes[i] = little[5 - i];
            if (ioctl(port, QCOM_MACOS_BT_H4_READY, &address)) rc = -errno;
        }
        qcom_macos_radio_note("[q8b-bt] system=address rc=%d", rc);
        if (rc) close(port);
    }
    qcom_macos_radio_note("[q8b-bt] system=h4 rc=%d hci=%u vendor=%u", rc, setup.version.hci,
                   setup.version.manufacturer);
    if (!rc) {
        // Only the timed trial requires the diagnostic sysctl to be available.
        if (stop_requested || (seconds && __atomic_load_n(&report_error, __ATOMIC_RELAXED)) ||
            write(STDOUT_FILENO, "R", 1) != 1) rc = -EIO;
        close(STDOUT_FILENO);
        if (!rc) {
            if (!seconds) {
                rc = qcom_macos_bt_h4_run(&bt, port, 0);
                if (rc == -ECANCELED && stop_requested) rc = 0;
            } else {
                uint64_t end = (uint64_t)(seconds - 14) * 1000;
                uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / NSEC_PER_MSEC;
                rc = now < end ? qcom_macos_bt_h4_run(&bt, port, (unsigned)(end - now)) : -ETIMEDOUT;
            }
        }
        if (!rc) (void)ioctl(port, QCOM_MACOS_BT_H4_QUIESCE);
        int removed = close(port) ? -errno : 0;
        qcom_macos_radio_note("[q8b-bt] system=h4_close rc=%d", removed);
        if (!rc) rc = removed;
    }
    int closed = qcom_macos_btusb_close(&bt);
    if (!rc) rc = closed;
    if (!rc && seconds) rc = __atomic_load_n(&report_error, __ATOMIC_RELAXED);
    return rc;
}

#if !QCOM_MACOS_H4_RELAY_ONLY
static int run(unsigned seconds, struct qcom_macos_radio_options options)
{
    signal(SIGTERM, stop);
    signal(SIGINT, stop);
    qcom_macos_radio_note("[q8b-bt] helper=1");
    pthread_t thread;
    int started = pthread_create(&thread, NULL, network, NULL);
    if (started) qcom_macos_radio_note("[q8b-net] thread=%d", started);
    pthread_t wired;
    int lan_error = options.lan ? pthread_create(&wired, NULL, wired_network, NULL) : 0;
    if (lan_error) qcom_macos_radio_note("[q8b-net] lan_thread=%d", lan_error);
    pthread_t observer;
    unsigned deadline = seconds - 10;
    int cw_error = options.wlan ? pthread_create(&observer, NULL, corewlan, &deadline) : 0;
    if (cw_error) qcom_macos_radio_note("[q8b-net] cw_thread=%d", cw_error);
    int rc = usb_bluetooth(seconds, options);
    while (!stop_requested && uptime() + 10 < seconds) sleep(1);
    stop_requested = 1;
    if (options.wlan && !cw_error) pthread_join(observer, NULL);
    if (options.lan && !lan_error) pthread_join(wired, NULL);
    if (!started) pthread_join(thread, NULL);
    int error = __atomic_load_n(&report_error, __ATOMIC_RELAXED);
    if (error) return error;
    return (started || cw_error || lan_error) ? 2 : rc ? 3 : 0;
}

static int preload(bool auto_usb)
{
    // Allow the hub and its first stable XHCI observation to arrive before
    // downloading WMT. The parent independently enforces a 14 s deadline.
    qcom_macos_radio_note("[q8b-bt] preload=1");
    while (uptime() < 18) usleep(50000);
    struct qcom_macos_btusb_result result = {0};
    int rc = qcom_macos_btusb_load(mtk_fw_bt, mtk_fw_bt_len, &result, &stop_requested);
    if (!rc && auto_usb && !result.bluetooth_only) return 3;
    if (!rc && !auto_usb && result.interface_id && !stop_requested) {
        // Validate the first HCI transactions through the asynchronous
        // device API, before the system takes ownership of this interface.
        struct qcom_macos_bt_compat_result probe = {0};
        // Two passes across seven alternates with fresh pipe queries can
        // take over 1.5 s. The mount parent bounds the entire preload at 14 s.
        int checked = qcom_macos_bt_compat(result.interface_id, &stop_requested, 3000, &probe);
        qcom_macos_radio_note("[q8b-bt] system=usb942 rc=%d step=%d usb=%u cleanup=%d reset=%d version=%d "
                       "hci=%d vendor=%d commands=%d idle=%u active=%u max_ms=%u",
                       checked, probe.stage, (unsigned)probe.usb_status, probe.cleanup_rc,
                       probe.reset, probe.version, probe.hci, probe.vendor, probe.commands,
                       probe.idle, probe.active, probe.max_ms);
        if (probe.cleanup_rc || stop_requested) return 3;
    }
    if (!rc && result.interface_id && !stop_requested)
        rc = qcom_macos_bt_publish(result.interface_id);
    return rc || !result.interface_id || __atomic_load_n(&report_error, __ATOMIC_RELAXED) ? 3 : 0;
}
#endif

int main(int argc, char **argv)
{
    @autoreleasepool {
        struct qcom_macos_radio_options options;
        if (!qcom_macos_radio_boot(&options)) return 64;
        if (argc == 2 && !strcmp(argv[1], "--relay") && options.h4 && (options.resident || uptime() < 30))
            return h4_bluetooth(options.seconds) ? 3 : 0;
#if !QCOM_MACOS_H4_RELAY_ONLY
        if (options.resident)
            return argc == 1 && options.commissioning ? commission_networks(options) : 64;
        if (argc == 2 && !strcmp(argv[1], "--preload") && options.wmt_only && uptime() < 30)
            return preload(options.auto_usb);
        if (argc == 1) return run(options.seconds, options);
#endif
        return 64;
    }
}
