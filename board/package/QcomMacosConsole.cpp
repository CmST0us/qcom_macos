// SPDX-License-Identifier: BSD-2-Clause-Patent
// The diagnostic worker lends the UART to shutdown only between complete packets.
// All reports are taps or moves, so link loss cannot leave held buttons.
#include "RadxaQ8BUart.h"
#include "QcomMacosEthernet.h"
#include "QcomMacosNvmeHost.h"
#ifndef QCOM_MACOS_CONSOLE_TEST
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/zlib.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#endif
#include "QcomMacosSignIn.h"

extern "C" unsigned qcom_macos_ui_status(char *, unsigned);
extern "C" void qcom_macos_live_memory(char *, unsigned);
#ifdef QCOM_MACOS_BUILD_AUDIO
extern "C" bool radxa_q8b_audio_status(char *, unsigned);
#endif
extern "C" void radxa_q8b_usb_live(char *, unsigned);
#ifdef QCOM_MACOS_BUILD_TYPEC
extern "C" unsigned radxa_q8b_typec_status(unsigned, char *, unsigned);
#endif
#ifdef QCOM_MACOS_BUILD_VIDEO
extern "C" volatile int32_t native_video_stats[24];
extern "C" volatile uint32_t radxa_q8b_iris_frames[4], vt_paravirt_stage, vt_paravirt_messages, vt_host_errors;
#endif
#ifdef QCOM_MACOS_BUILD_RADIO
extern "C" unsigned qcom_macos_radio_status(char *, unsigned);
extern "C" void qcom_macos_bt_note(const char *);
extern "C" unsigned qcom_macos_bt_status(char *, unsigned);
extern "C" unsigned qcom_macos_wifi_status(char *, unsigned);
extern "C" unsigned qcom_macos_wifi_client_status(char *, unsigned);
extern "C" unsigned radxa_q8b_lan_status(char *, unsigned);
extern "C" unsigned radxa_q8b_lan_stop_status(char *, unsigned);
extern "C" bool qcom_macos_radio_join(const uint8_t *, unsigned);
#ifdef QCOM_MACOS_BOOT_BENCH
extern "C" int qcom_macos_console_login_enabled();
extern "C" unsigned qcom_macos_aks_event_after(unsigned last, char *out, unsigned cap);
#endif
#endif
#ifdef QCOM_MACOS_BUILD_ADRENO
#include "RadxaQ8BDpu.h"
extern "C" unsigned radxa_q8b_gpu_status(char *, unsigned);
#endif
extern "C" unsigned radxa_q8b_display_preview(uint16_t *, unsigned, unsigned, unsigned);
extern "C" unsigned radxa_q8b_display_generation();
extern "C" int qcom_macos_input_report(bool, const uint8_t *);
#ifdef QCOM_MACOS_BOOT_BENCH
extern "C" int qcom_macos_schedule_reboot();
#endif

namespace {
struct Command {
    char magic[4], tag[8];
    uint32_t sequence;
    uint8_t data[8];
    uint32_t checksum;
};
static_assert(sizeof(Command) == 28, "Q8B console request size");
char tag[16];
uint32_t sequence;
#ifdef QCOM_MACOS_BOOT_BENCH
bool commissioning, restartScheduled;
bool earlyOutputBusy, earlyOutputClosed;
// A controller failure also takes out the disk-backed log. Preserve the
// first failed command in memory without ever taking the UART or disk lock.
char nvmeFailure[256];
bool nvmeFailureClaimed, nvmeFailureReady;

void rememberNvmeFailure(const char *message) {
    constexpr char prefix[] = "[q8b-nvme] ";
    if (strncmp(message, prefix, sizeof prefix - 1)) return;
    const char *reason = message + sizeof prefix - 1;
    if (strncmp(reason, "timeout q=", 10) && strncmp(reason, "controller q=", 13) &&
        strncmp(reason, "unexpected completion q=", 24) && strncmp(reason, "command status q=", 17)) return;
    if (__atomic_test_and_set(&nvmeFailureClaimed, __ATOMIC_ACQUIRE)) return;
    unsigned n = 0;
    while (n + 1 < sizeof nvmeFailure && message[n] >= ' ' && message[n] <= '~') {
        nvmeFailure[n] = message[n];
        ++n;
    }
    nvmeFailure[n] = 0;
    __atomic_store_n(&nvmeFailureReady, true, __ATOMIC_RELEASE);
}

bool benchBoot(uint64_t attempt) {
    auto matches = [](const char *key, unsigned expected) {
        unsigned value = 0;
        return PE_parse_boot_argn(key, &value, sizeof value) && value == expected;
    };
    unsigned unused = 0;
    if (!attempt || !matches("q8b-commission", 1) || !matches("data-persist", 2) ||
        !matches("q8b-apfs", 1) || !matches("data-fua", 1) ||
        !matches("q8b-usb", 1) || !matches("log-display", 1)) return false;
    const char *excluded[] = {"q8b-ram", "autoreset", "q8b-uart", "data-reset", "data-init-empty",
                              "q8b-login-trace", "build-tag"};
    for (const char *key : excluded) {
        if (PE_parse_boot_argn(key, &unused, sizeof unused)) return false;
    }
    return true;
}
#endif
struct Checkpoint {
    unsigned current, sent;

    void update(unsigned point);
    void transmit(const char *source);
};
Checkpoint usbProgress;
#ifdef QCOM_MACOS_BUILD_ADRENO
Checkpoint gpu;
bool gpuRequestedUart;
#endif

#if defined(QCOM_MACOS_BUILD_ADRENO) || defined(QCOM_MACOS_BUILD_RADIO)
// Unavailable until init succeeds. A turn includes RX, FRAME header and
// payload, NET trailers and ACKs. A timeout never revokes an active turn.
bool uartIdle;

bool takeUart() {
    return __atomic_exchange_n(&uartIdle, false, __ATOMIC_ACQUIRE);
}

void releaseUart() {
    __atomic_store_n(&uartIdle, true, __ATOMIC_RELEASE);
}

bool waitForUart() {
    if (!tag[0]) return false;
    for (unsigned i = 0; i < 100; ++i) {
        if (takeUart()) return true;
        IOSleep(2);
    }
    return takeUart();
}
#endif

void Checkpoint::update(unsigned point) {
    if (!tag[0]) return;
    __atomic_store_n(&current, point, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 50; ++i) {
        if (__atomic_load_n(&sent, __ATOMIC_ACQUIRE) == point) return;
#ifdef QCOM_MACOS_BUILD_ADRENO
        // The handoff can also complete while this point is pending. Emit
        // synchronously before PSCI can preempt the next console heartbeat.
        if (this == &gpu && __atomic_load_n(&gpuRequestedUart, __ATOMIC_ACQUIRE) && takeUart()) {
            transmit("GPU");
            releaseUart();
            return;
        }
#endif
        IOSleep(2);
    }
}

bool sendBytes(const uint8_t *bytes, unsigned count, bool shutdown = false) {
    // A 512-byte status takes about 45 ms at 115200 8N1. Bound the whole
    // shutdown line even when GENI makes intermittent one-byte progress.
    uint64_t deadline = 0;
    if (shutdown) clock_interval_to_deadline(100, NSEC_PER_MSEC, &deadline);
    unsigned stalled = 0;
    while (count) {
        if (shutdown && mach_absolute_time() >= deadline) return false;
        unsigned sent = radxa_q8b_uart_write(bytes, count);
        if (!sent) {
            if (++stalled > (shutdown ? 50u : 4u)) return false;
            IOSleep(2);
            continue;
        }
        if (!shutdown) stalled = 0;
        bytes += sent;
        count -= sent;
    }
    return true;
}

bool line(const char *message, bool shutdown = false) {
    // Invalidate a truncated numeric field before terminating the partial line.
    static bool interrupted;
    char text[1024];
    int n = snprintf(text, sizeof text, "%sQ8B %s %s\r\n", interrupted ? "!\r\n" : "", tag, message);
    if (n <= 0 || (unsigned)n >= sizeof text) return false;
    interrupted = !sendBytes((const uint8_t *)text, (unsigned)n, shutdown);
    return !interrupted;
}

#if defined(QCOM_MACOS_BUILD_RADIO) || defined(QCOM_MACOS_BUILD_TYPEC)
// The log writer may retry QBH1. Sample the drivers only on the first TX turn.
void sendPeripheralReceipt() {
    static bool attempted;
    if (attempted) return;
    attempted = true;
    char row[512];
    auto send = [&] {
        char text[sizeof row + 8];
        const int n = snprintf(text, sizeof text, "\r\nQ8B %s\r\n", row);
        if (n > 0 && unsigned(n) < sizeof text)
            sendBytes(reinterpret_cast<const uint8_t *>(text), unsigned(n), true);
    };
#ifdef QCOM_MACOS_BUILD_TYPEC
    for (unsigned i = 0; i < 2; ++i)
        if (radxa_q8b_typec_status(i, row, sizeof row)) send();
#endif
#ifdef QCOM_MACOS_BUILD_RADIO
    unsigned radio = 0;
    if (PE_parse_boot_argn("q8b-radio", &radio, sizeof radio) && radio == 1 &&
        qcom_macos_radio_status(row, sizeof row)) send();
    if (qcom_macos_bt_status(row, sizeof row)) send();
    if (radxa_q8b_lan_status(row, sizeof row)) send();
#endif
}

#endif
#ifdef QCOM_MACOS_BUILD_RADIO
#ifdef QCOM_MACOS_BOOT_BENCH
// The helper runs independently of UART frame transfers. Keep the latest
// complete report per source until the console owns the wire again.
struct ConsoleReport {
    bool busy;
    unsigned published, sent;
    char text[256];

    void update(const char *row) {
        if (__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE)) return;
        snprintf(text, sizeof text, "%s", row);
        ++published;
        __atomic_clear(&busy, __ATOMIC_RELEASE);
    }
    void send() {
        if (__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE)) return;
        const unsigned version = published;
        char copy[sizeof text];
        memcpy(copy, text, sizeof copy);
        __atomic_clear(&busy, __ATOMIC_RELEASE);
        // Only the heartbeat advances sent. A newer publication stays pending during I/O.
        if (version != sent && copy[0] && line(copy)) sent = version;
    }
};
ConsoleReport lanReports[2], loginReport, policyReport, wifiConnection, wifiService, wifiCache, wifiScans[2];

void sendNetworkReports() {
    for (auto &report : lanReports) report.send();
    wifiCache.send();
    wifiService.send();
    for (auto &report : wifiScans) report.send();
    wifiConnection.send();
}

void sendAksEvents(char *message, unsigned cap) {
    if (!qcom_macos_console_login_enabled()) return;
    // Only the heartbeat owns this cursor. Retry an interrupted row on the next beat.
    static unsigned last = 0;
    for (unsigned sent = 0; sent < 6; ++sent) {
        const unsigned next = qcom_macos_aks_event_after(last, message, cap);
        if (!next || !line(message)) break;
        last = next;
    }
}
#endif

bool sendRadioStatus(bool stopOnly) {
    static bool radioStopSent;
    if (radioStopSent) return true;
    char result[512];
    constexpr char terminal[] = "[q8b-radio] stage=8 ";
    // radio_shutdown can time out. Only the driver's own terminal row
    // qualifies, including a failed stop with a nonzero rc.
    if (!qcom_macos_radio_status(result, sizeof result)) return true;
    if (strncmp(result, terminal, sizeof terminal - 1)) return stopOnly || line(result);
    radioStopSent = line(result, true);
    return radioStopSent;
}
#endif

void Checkpoint::transmit(const char *source) {
    const unsigned point = __atomic_load_n(&current, __ATOMIC_ACQUIRE);
    if (!point || point == __atomic_load_n(&sent, __ATOMIC_RELAXED)) return;
    bool terminal = false;
#ifdef QCOM_MACOS_BUILD_ADRENO
    terminal = this == &gpu && (point == 55 || point == 59);
    if (terminal) {
        // Platform reset may preempt the next periodic heartbeat.
        char result[512];
        bool complete = true;
#ifdef QCOM_MACOS_BUILD_RADIO
        complete = sendRadioStatus(true);
#endif
        // A stalled row must not suppress the other driver's evidence.
        if (!radxa_q8b_gpu_status(result, sizeof result) || !line(result, true)) complete = false;
        if (radxa_q8b_dpu_status(result, sizeof result) && !line(result, true)) complete = false;
        if (!complete) return;
    }
#endif
    char checkpoint[48];
    snprintf(checkpoint, sizeof checkpoint, "%s point=%u", source, point);
    if (line(checkpoint, terminal)) __atomic_store_n(&sent, point, __ATOMIC_RELEASE);
}

#ifdef QCOM_MACOS_BUILD_ADRENO
bool handoffUart() {
    if (!__atomic_load_n(&gpuRequestedUart, __ATOMIC_ACQUIRE)) return false;
    // A FRAME can outlive both bounded callers. Drain pending reports at
    // the packet boundary, before another sleep or the worker's last exit.
    usbProgress.transmit("USB");
#ifdef QCOM_MACOS_BUILD_RADIO
    sendRadioStatus(true);
#endif
    gpu.transmit("GPU");
    releaseUart();
    return true;
}
#endif

// Serial Ethernet is an optional peer on the same diagnostic UART. The
// console thread owns the FIFOs while online. Hex keeps a truncated frame from
// looking like a new input request or an unsolicited console record.
bool networkAllowed;
uint64_t networkUntil;
uint8_t packet[1514];
unsigned txPackets, rxPackets, netErrors;

void networkDown() {
    if (networkUntil) qcom_macos_ethernet_link(false);
    networkUntil = 0;
}

bool readHex(uint8_t *out, unsigned size, uint32_t checksum) {
    char ready[48];
    snprintf(ready, sizeof ready, "READY %u", sequence);
    if (!line(ready)) return false;

    uint64_t deadline;
    clock_interval_to_deadline(2, NSEC_PER_SEC, &deadline);
    uint64_t idle;
    clock_interval_to_deadline(250, NSEC_PER_MSEC, &idle);
    unsigned used = 0;
    uint8_t bytes[64];
    while (used < size * 2 && mach_absolute_time() < deadline) {
        unsigned remaining = size * 2 - used;
        unsigned n = radxa_q8b_uart_read(bytes, remaining < sizeof bytes ? remaining : sizeof bytes);
        if (!n) {
            if (mach_absolute_time() >= idle) return false;
            IOSleep(1);
            continue;
        }
        clock_interval_to_deadline(250, NSEC_PER_MSEC, &idle);
        for (unsigned i = 0; i < n; ++i) {
            unsigned c = bytes[i];
            unsigned digit;
            if ('0' <= c && c <= '9') digit = c - '0';
            else if ('a' <= c && c <= 'f') digit = c - 'a' + 10;
            else return false;
            if (used & 1) out[used / 2] |= digit;
            else out[used / 2] = static_cast<uint8_t>(digit << 4);
            ++used;
        }
    }
    return used == size * 2 && crc32(0, out, size) == checksum;
}

bool networkCommand(const uint8_t *data) {
    if (!networkAllowed) return false;
    uint16_t size;
    uint32_t checksum;
    memcpy(&size, data + 2, sizeof size);
    memcpy(&checksum, data + 4, sizeof checksum);
    if (data[1] == 2) {
        if (!networkUntil || size < 14 || size > sizeof packet ||
            !readHex(packet, size, checksum) || !qcom_macos_ethernet_receive(packet, size)) {
            ++netErrors;
            return false;
        }
        ++rxPackets;
    } else {
        if (size || checksum || data[1] > 1) return false;
        if (!data[1]) {
            networkDown();
            return true;
        }
        if (!qcom_macos_ethernet_link(true)) {
            networkDown();
            return false;
        }
    }
    clock_interval_to_deadline(30, NSEC_PER_SEC, &networkUntil);
    return true;
}

void sendPacket() {
    unsigned size = qcom_macos_ethernet_take(packet, sizeof packet);
    if (size < 14 || size > sizeof packet) return;
    // The host adapter provides only IPv4 and ARP.
    if (packet[12] != 8 || (packet[13] != 0 && packet[13] != 6)) return;
    static const char hex[] = "0123456789abcdef";
    static char message[2 * sizeof packet + 64];
    int header = snprintf(message, 64, "Q8B %s NET %u %08x ", tag, size,
                          (unsigned)crc32(0, packet, size));
    if (header < 0 || header >= 64) return;
    unsigned at = static_cast<unsigned>(header);
    for (unsigned i = 0; i < size; ++i) {
        message[at++] = hex[packet[i] >> 4];
        message[at++] = hex[packet[i] & 15];
    }
    bool ok = sendBytes((const uint8_t *)message, at);
    if (sendBytes((const uint8_t *)"\r\n", 2) && ok) ++txPackets;
    else ++netErrors;
}

// The kernel zlib requires a caller-owned workspace. Restrict it to a
// single, bounded allocation for one deflate stream at a time.
struct Scratch {
    uint8_t *base;
    size_t used;
    static constexpr size_t bytes = 320 * 1024;
    static voidpf allocate(voidpf context, uInt count, uInt size) {
        auto *scratch = static_cast<Scratch *>(context);
        size_t n = (size_t)count * size;
        if (!n || n > bytes - scratch->used) return nullptr;
        auto *data = scratch->base + scratch->used;
        scratch->used += (n + 15) & ~(size_t)15;
        return data;
    }
    static void recycle(voidpf, voidpf) {}
};

unsigned encode(const uint8_t *source, unsigned size, uint8_t *dest, unsigned capacity) {
    Scratch scratch = {static_cast<uint8_t *>(IOMallocZero(Scratch::bytes)), 0};
    if (!scratch.base) return 0;
    z_stream stream = {};
    stream.opaque = &scratch;
    stream.zalloc = Scratch::allocate;
    stream.zfree = Scratch::recycle;
    stream.next_in = const_cast<Bytef *>(source);
    stream.avail_in = size;
    stream.next_out = dest;
    stream.avail_out = capacity;
    unsigned written = 0;
    if (deflateInit2(&stream, Z_BEST_SPEED, Z_DEFLATED, 15, 7, Z_DEFAULT_STRATEGY) == Z_OK) {
        if (deflate(&stream, Z_FINISH) == Z_STREAM_END) written = (unsigned)stream.total_out;
        deflateEnd(&stream);
    }
    IOFree(scratch.base, Scratch::bytes);
    return written;
}

bool preview(const uint8_t *data) {
    unsigned scale = data[1], left = 0, top = 0;
    if (scale == 1) {
        left = data[2] | (data[3] << 8);
        top = data[4] | (data[5] << 8);
        if (left > 1280 || top > 720 || data[6] || data[7]) return false;
    } else if (scale != 3 && scale != 6) return false;
    const unsigned width = scale == 6 ? 320 : 640, height = scale == 6 ? 180 : 360;
    const unsigned size = width * height * 2;
    const unsigned capacity = size + 4096;
    auto *pixels = static_cast<uint16_t *>(IOMallocData(size));
    if (!pixels) return false;
    unsigned frame = 0;
    for (unsigned attempt = 0; !frame && attempt < 15; ++attempt) {
        frame = radxa_q8b_display_preview(pixels, scale, left, top);
        if (!frame) IOSleep(11);
    }
    auto *output = frame ? static_cast<uint8_t *>(IOMallocData(capacity)) : nullptr;
    unsigned length = output ? encode((const uint8_t *)pixels, size, output, capacity) : 0;
    IOFreeData(pixels, size);
    bool ok = false;
    if (length) {
        char header[96];
        snprintf(header, sizeof header, "FRAME %u %u %u %u %u %08x",
                 sequence, frame, width, height, length, (unsigned)crc32(0, output, length));
        if (line(header)) {
            ok = sendBytes(output, length);
            sendBytes((const uint8_t *)"\r\n", 2);
        }
    }
    if (output) IOFreeData(output, capacity);
    return ok;
}

bool dispatch(const uint8_t *data) {
#ifdef QCOM_MACOS_BOOT_BENCH
    if (commissioning && data[0] > 3) {
        static const uint8_t restart[8] = {6, 1};
        return !memcmp(data, restart, sizeof restart);
    }
#endif
#ifdef QCOM_MACOS_BUILD_RADIO
    if (data[0] == 5 && !networkAllowed) {
        uint16_t size;
        uint32_t checksum;
        memcpy(&size, data + 2, sizeof size);
        memcpy(&checksum, data + 4, sizeof checksum);
        uint8_t params[64] = {};
        if (data[1] != 1 || size <= 32 || size > sizeof params) return false;
        const bool joined = readHex(params, size, checksum) && qcom_macos_radio_join(params, size);
        for (volatile uint8_t &byte : params) byte = 0;
        return joined;
    }
#endif
    if (data[0] == 4) return networkCommand(data);
    if (data[0] == 3) return preview(data);
    uint8_t report[8] = {};
    if (data[0] == 1) {
        if (data[2] < 4 || data[2] > 0x65) return false;
        report[0] = data[1];
        report[2] = data[2];
        int rc = qcom_macos_input_report(false, report);
        IOSleep(25);
        report[0] = report[2] = 0;
        return qcom_macos_input_report(false, report) == 0 && !rc;
    }
    if (data[0] == 2) {
        if (data[1] > 7 || (data[3] | data[5]) & 0x80 || data[6] == 0x80) return false;
        memcpy(report, data + 1, 6);
        int rc = qcom_macos_input_report(true, report);
        if (!report[0]) return rc == 0;
        IOSleep(35);
        report[0] = report[5] = 0;
        return qcom_macos_input_report(true, report) == 0 && !rc;
    }
    return false;
}

void receive(const uint8_t *data, unsigned length) {
#ifdef QCOM_MACOS_BOOT_BENCH
    if (restartScheduled) return;
#endif
    static Command request;
    static unsigned used;
    auto *raw = reinterpret_cast<uint8_t *>(&request);
    for (unsigned i = 0; i < length; ++i) {
        raw[used++] = data[i];
        if (used < sizeof request) continue;
        if (memcmp(request.magic, "Q8I1", 4) || memcmp(request.tag, tag + 4, 8) ||
            crc32(0, raw, sizeof request - 4) != request.checksum) {
            memmove(raw, raw + 1, --used);
            continue;
        }
        used = 0;
        if (request.sequence <= sequence) continue;
        sequence = request.sequence;
        bool ok = dispatch(request.data);
        char ack[48];
        snprintf(ack, sizeof ack, "ACK %u %s", sequence, ok ? "OK" : "ERR");
        if (!line(ack)) continue;
#ifdef QCOM_MACOS_BOOT_BENCH
        // The shutdown thread needs this worker to release the UART first.
        if (commissioning && ok && request.data[0] == 6) {
            restartScheduled = qcom_macos_schedule_reboot();
            if (!restartScheduled) line("RESTART ERR");
            return;
        }
#endif
    }
}

void console(void *, wait_result_t) {
    if (radxa_q8b_uart_init()) {
        uint8_t bytes[64];
        unsigned failures = 0;
        uint64_t heartbeat = 0;
#if defined(QCOM_MACOS_BUILD_ADRENO) || defined(QCOM_MACOS_BUILD_RADIO)
        releaseUart();
#endif
        while (failures < 3) {
#if defined(QCOM_MACOS_BUILD_ADRENO) || defined(QCOM_MACOS_BUILD_RADIO)
            if (!takeUart()) {
                IOSleep(2);
                continue;
            }
#endif
#ifdef QCOM_MACOS_BUILD_ADRENO
            if (handoffUart()) break;
#endif
            uint64_t now = mach_absolute_time();
            usbProgress.transmit("USB");
#ifdef QCOM_MACOS_BUILD_ADRENO
            gpu.transmit("GPU");
#endif
            if (networkUntil && now >= networkUntil) networkDown();
            if (now >= heartbeat) {
                char ui[384], memory[352], message[960], net[88] = {}, usb[96] = {};
                qcom_macos_ui_status(ui, sizeof ui);
                qcom_macos_live_memory(memory, sizeof memory);
                radxa_q8b_usb_live(usb, sizeof usb);
                if (networkAllowed)
                    snprintf(net, sizeof net, " net=%u ntx=%u nrx=%u nerr=%u",
                             networkUntil != 0, txPackets, rxPackets, netErrors);
#ifdef QCOM_MACOS_BOOT_BENCH
                if (commissioning)
                    snprintf(net, sizeof net, " restart=%u", restartScheduled ? 1u : 0u);
#endif
                snprintf(message, sizeof message, "LIVE %u %s%s frame=%u %s%s",
                         sequence, ui, usb, radxa_q8b_display_generation(), memory, net);
                failures = line(message) ? 0 : failures + 1;
#if defined(QCOM_MACOS_BUILD_TYPEC) && defined(QCOM_MACOS_BOOT_BENCH)
                if (!failures && commissioning) {
                    for (unsigned i = 0; i < 2; ++i)
                        if (radxa_q8b_typec_status(i, message, sizeof message)) line(message);
                }
#endif
#if defined(QCOM_MACOS_BUILD_AUDIO) && defined(QCOM_MACOS_BOOT_BENCH)
                if (!failures && commissioning && radxa_q8b_audio_status(message, sizeof message)) line(message);
#endif
#ifdef QCOM_MACOS_BOOT_BENCH
                if (!failures && commissioning) {
                    if (__atomic_load_n(&nvmeFailureReady, __ATOMIC_ACQUIRE)) line(nvmeFailure);
                    if (qcom_macos_nvme_health_status(message, sizeof message)) line(message);
                    if (qcom_macos_nvme_link_status(message, sizeof message)) line(message);
                }
#endif
#ifdef QCOM_MACOS_BUILD_VIDEO
                if (!failures && native_video_stats[0]) {
                    const volatile int32_t *s = native_video_stats;
                    snprintf(message, sizeof message,
                             "[q8b-vpu] stage=%d rc=%d iommu=%x/%d irq=%d power=%x/%x pas=%d "
                             "khz=%d core=%d/%x pm=%d/%d vt=%u/%u/%u enc=%u/%u dec=%u/%u buffers=%d",
                             s[0], s[1], s[2], s[15], s[3], s[14], s[11], s[10], s[18], s[5], s[6], s[8], s[9],
                             vt_paravirt_stage, vt_paravirt_messages, vt_host_errors,
                             radxa_q8b_iris_frames[0], radxa_q8b_iris_frames[1], radxa_q8b_iris_frames[2], radxa_q8b_iris_frames[3], s[17]);
                    line(message);
                }
#endif
#ifdef QCOM_MACOS_BUILD_RADIO
                if (!failures) sendRadioStatus(false);
                if (!failures && radxa_q8b_lan_status(message, sizeof message)) line(message);
#ifdef QCOM_MACOS_BOOT_BENCH
                if (!failures && commissioning) {
                    if (qcom_macos_bt_status(message, sizeof message)) line(message);
                    if (qcom_macos_wifi_status(message, sizeof message)) line(message);
                    if (qcom_macos_wifi_client_status(message, sizeof message)) line(message);
                    sendNetworkReports();
                    policyReport.send();
                    loginReport.send();
                    sendAksEvents(message, sizeof message);
                }
#endif
#endif
#ifdef QCOM_MACOS_BUILD_ADRENO
                if (!failures && radxa_q8b_gpu_status(message, sizeof message)) line(message);
                char vblank[384];
                if (!failures && radxa_q8b_dpu_status(message, sizeof message, vblank, sizeof vblank)) {
                    line(message);
                    if (vblank[0]) line(vblank);
                }
#endif
                clock_interval_to_deadline(3, NSEC_PER_SEC, &heartbeat);
            }
            unsigned n = radxa_q8b_uart_read(bytes, sizeof bytes);
            if (n) receive(bytes, n);
            if (networkUntil) sendPacket();
#ifdef QCOM_MACOS_BUILD_ADRENO
            if (handoffUart()) break;
#endif
#if defined(QCOM_MACOS_BUILD_ADRENO) || defined(QCOM_MACOS_BUILD_RADIO)
            releaseUart();
#endif
            IOSleep(10);
        }
        networkDown();
    }
    thread_terminate(current_thread());
}
}

#ifdef QCOM_MACOS_BOOT_BENCH
// The NVMe root must come up before the normal log volume is usable.
// Use the commissioning UART only until the console worker takes ownership.
// This can run before threads exist or during a panic. Never sleep or wait.
extern "C" void qcom_macos_nvme_early_message(const char *message) {
    unsigned enabled = 0;
    if (!message) return;
    if (__atomic_load_n(&earlyOutputClosed, __ATOMIC_ACQUIRE)) {
        if (commissioning) rememberNvmeFailure(message);
        return;
    }
    if (!PE_parse_boot_argn("q8b-commission", &enabled, sizeof enabled) || enabled != 1 ||
        __atomic_test_and_set(&earlyOutputBusy, __ATOMIC_ACQUIRE)) return;
    if (!__atomic_load_n(&earlyOutputClosed, __ATOMIC_ACQUIRE) && radxa_q8b_uart_init()) {
        char row[276];
        unsigned length = 0;
        while (length < 256 && message[length] && message[length] != '\n') ++length;
        const int size = snprintf(row, sizeof row, "[nvme-boot] %.*s\r\n", (int)length, message);
        for (int offset = 0, turn = 0; offset < size && size < (int)sizeof row && turn < 16; ++turn) {
            unsigned sent = radxa_q8b_uart_write(reinterpret_cast<const uint8_t *>(row + offset), size - offset);
            if (!sent) break;
            offset += sent;
        }
    }
    __atomic_clear(&earlyOutputBusy, __ATOMIC_RELEASE);
}
#endif

// BootDiagExport has already checked the reporting process, printable bytes
// and row length. Never do serial I/O from a sysctl handler.
extern "C" void qcom_macos_console_network_note(const char *row) {
#ifdef QCOM_MACOS_BUILD_RADIO
    if (!strncmp(row, "[q8b-bt] ", 9)) {
        qcom_macos_bt_note(row + 9);
        return;
    }
#endif
#if defined(QCOM_MACOS_BOOT_BENCH) && defined(QCOM_MACOS_BUILD_RADIO)
    if (!commissioning) return;
    // Do not relay arbitrary helper output or free-form diagnostics.
    if (!strncmp(row, "[q8b-net] ", 10)) {
        const char *field = row + 10;
        if (!strncmp(field, "cw=", 3)) wifiCache.update(row);
        else if (!strncmp(field, "service=", 8)) wifiService.update(row);
        else if (!strncmp(field, "scan=1 ", 7)) wifiScans[0].update(row);
        else if (!strncmp(field, "scan=2 ", 7)) wifiScans[1].update(row);
        else if (!strncmp(field, "stage=", 6)) wifiConnection.update(row);
        return;
    }
    constexpr char prefix[] = "[q8b-lan] port=";
    if (strncmp(row, prefix, sizeof prefix - 1)) return;
    const unsigned port = row[sizeof prefix - 1] - '0';
    if (port > 1 || row[sizeof prefix] != ' ') return;
    lanReports[port].update(row);
#else
    (void)row;
#endif
}

extern "C" int qcom_macos_console_login_enabled() {
#if defined(QCOM_MACOS_BOOT_BENCH) && defined(QCOM_MACOS_BUILD_RADIO)
    uint64_t attempt = 0;
    unsigned enabled = 0, nvme = 0, radio = 0;
    return PE_parse_boot_argn("login-log", &enabled, sizeof enabled) && enabled == 1 &&
           PE_parse_boot_argn("q8b-nvme", &nvme, sizeof nvme) && nvme == 1 &&
           PE_parse_boot_argn("q8b-radio", &radio, sizeof radio) && radio == 1 &&
           PE_parse_boot_argn("q8b-boot", &attempt, sizeof attempt) && benchBoot(attempt);
#else
    return 0;
#endif
}

extern "C" void qcom_macos_console_login_note(const char *row) {
#if defined(QCOM_MACOS_BOOT_BENCH) && defined(QCOM_MACOS_BUILD_RADIO)
    if (!commissioning || !qcom_macos_console_login_enabled()) return;
    if (!strncmp(row, "[q8b-policy] ", 13)) policyReport.update(row);
    else loginReport.update(row);
#else
    (void)row;
#endif
}

// USB always uses the console worker. A missing console has a bounded wait.
extern "C" void radxa_q8b_usb_point(unsigned point) {
    usbProgress.update(point);
}
#ifdef QCOM_MACOS_BUILD_RADIO
extern "C" void qcom_macos_console_radio_stop() {
    if (!waitForUart()) return;
    sendRadioStatus(true);
    char wired[128];
    if (radxa_q8b_lan_stop_status(wired, sizeof wired)) line(wired, true);
    releaseUart();
}
#endif
#ifdef QCOM_MACOS_BUILD_ADRENO
extern "C" void radxa_q8b_gpu_request_uart() {
    __atomic_store_n(&gpuRequestedUart, true, __ATOMIC_RELEASE);
    // Synchronize with the last console turn before reboot_kernel. Later
    // points can still acquire the UART if this wait expires during a FRAME.
    if (!waitForUart()) return;
#ifdef QCOM_MACOS_BUILD_RADIO
    sendRadioStatus(true);
#endif
    releaseUart();
}

extern "C" void radxa_q8b_gpu_point(unsigned point) { gpu.update(point); }
#endif

// Called by the log writer only after a full, synced QBH1 receipt. The
// ordinary installed image never launches a command worker or starts RX.
extern "C" int qcom_macos_console_receipt(const char *message) {
#ifdef QCOM_MACOS_BOOT_BENCH
    if (commissioning) {
        if (!takeUart()) return -1;  // An outstanding preview owns this turn.
        bool sent = line(message, true);
        releaseUart();
        return sent;
    }
#endif
    if (tag[0] || !radxa_q8b_uart_init_tx()) return 0;
#if defined(QCOM_MACOS_BUILD_RADIO) || defined(QCOM_MACOS_BUILD_TYPEC)
    sendPeripheralReceipt();
#endif
    char text[256];
    int n = snprintf(text, sizeof text, "\r\nQ8B %s\r\n", message);
    return n > 0 && (unsigned)n < sizeof text && sendBytes((const uint8_t *)text, n, true);
}

static bool configureConsole() {
    unsigned enabled = 0, hid = 0;
    if (!PE_parse_boot_argn("q8b-hid", &hid, sizeof hid) || hid != 1) return false;
    uint64_t attempt = 0;
    if (PE_parse_boot_argn("q8b-boot", &attempt, sizeof attempt)) {
#ifdef QCOM_MACOS_BOOT_BENCH
        if (!benchBoot(attempt)) return false;
        snprintf(tag, sizeof tag, "q8b-%08x", (unsigned)attempt);
        commissioning = true;
        return true;
#else
        return false;
#endif
    }
    if (!PE_parse_boot_argn("q8b-uart", &enabled, sizeof enabled) || enabled != 1 ||
        !PE_parse_boot_argn("build-tag", tag, sizeof tag) || strlen(tag) != 12 || strncmp(tag, "q8b-", 4))
        return false;
    unsigned ram = 0, persistent = 1;
    networkAllowed = qcom_macos_persistent_login() ||
                     (PE_parse_boot_argn("q8b-ram", &ram, sizeof ram) && ram == 1 &&
                      PE_parse_boot_argn("data-persist", &persistent, sizeof persistent) && persistent == 0);
    unsigned radio = 0;
    if (PE_parse_boot_argn("q8b-radio", &radio, sizeof radio) && radio) networkAllowed = false;
    return true;
}

extern "C" void qcom_macos_console_init() {
    static bool scheduled = false;
    if (__atomic_exchange_n(&scheduled, true, __ATOMIC_RELAXED) || !configureConsole()) return;
#ifdef QCOM_MACOS_BOOT_BENCH
    __atomic_store_n(&earlyOutputClosed, true, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 100 && __atomic_load_n(&earlyOutputBusy, __ATOMIC_ACQUIRE); ++i)
        IOSleep(1);
    if (__atomic_load_n(&earlyOutputBusy, __ATOMIC_ACQUIRE)) return;
#endif
    thread_t thread = nullptr;
    if (kernel_thread_start(console, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
