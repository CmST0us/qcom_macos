// SPDX-License-Identifier: BSD-2-Clause-Patent
// The diagnostic worker owns the UART until the timed reboot handoff.
// All reports are taps or moves, so link loss cannot leave held buttons.
#include "Q8BUart.h"
#include "Q8BEthernet.h"
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/zlib.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include "Q8BSignIn.h"

extern "C" unsigned q8b_ui_status(char *, unsigned);
extern "C" void q8b_live_memory(char *, unsigned);
extern "C" void q8b_usb_live(char *, unsigned);
#ifdef Q8B_BUILD_ADRENO
#include "Q8BDpu.h"
extern "C" unsigned q8b_gpu_status(char *, unsigned);
#endif
extern "C" unsigned q8b_display_preview(uint16_t *, unsigned);
extern "C" unsigned q8b_display_generation();
extern "C" int q8b_input_report(bool, const uint8_t *);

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
struct Checkpoint {
    unsigned current, sent;

    void update(unsigned point);
    void transmit(const char *source);
};
Checkpoint usbProgress;
#ifdef Q8B_BUILD_ADRENO
Checkpoint gpu;
bool gpuRequestedUart, gpuOwnsUart;
#endif

void Checkpoint::update(unsigned point) {
    if (!tag[0]) return;
    __atomic_store_n(&current, point, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 50; ++i) {
        if (__atomic_load_n(&sent, __ATOMIC_ACQUIRE) == point) return;
#ifdef Q8B_BUILD_ADRENO
        // The handoff can also complete while this point is pending. Emit
        // synchronously before PSCI can preempt the next console heartbeat.
        if (this == &gpu && __atomic_load_n(&gpuOwnsUart, __ATOMIC_ACQUIRE)) {
            transmit("GPU");
            return;
        }
#endif
        IOSleep(2);
    }
}

bool sendBytes(const uint8_t *bytes, unsigned count) {
    unsigned stalled = 0;
    while (count) {
        unsigned sent = q8b_uart_write(bytes, count);
        if (!sent) {
            if (++stalled > 4) return false;
            IOSleep(2);
            continue;
        }
        stalled = 0;
        bytes += sent;
        count -= sent;
    }
    return true;
}

bool line(const char *message) {
    char text[1024];
    int n = snprintf(text, sizeof text, "Q8B %s %s\r\n", tag, message);
    return n > 0 && (unsigned)n < sizeof text && sendBytes((const uint8_t *)text, (unsigned)n);
}

void Checkpoint::transmit(const char *source) {
    const unsigned point = __atomic_load_n(&current, __ATOMIC_ACQUIRE);
    if (!point || point == __atomic_load_n(&sent, __ATOMIC_RELAXED)) return;
#ifdef Q8B_BUILD_ADRENO
    if (this == &gpu && (point == 55 || point == 59)) {
        // Platform reset may preempt the next periodic heartbeat.
        char result[512];
        if (q8b_gpu_status(result, sizeof result) && !line(result)) return;
        if (q8b_dpu_status(result, sizeof result) && !line(result)) return;
    }
#endif
    char checkpoint[48];
    snprintf(checkpoint, sizeof checkpoint, "%s point=%u", source, point);
    if (line(checkpoint)) __atomic_store_n(&sent, point, __ATOMIC_RELEASE);
}

// Serial Ethernet is an optional peer on the same diagnostic UART. The
// console thread owns the FIFOs while online. Hex keeps a truncated frame from
// looking like a new input request or an unsolicited console record.
bool networkAllowed;
uint64_t networkUntil;
uint8_t packet[1514];
unsigned txPackets, rxPackets, netErrors;

void networkDown() {
    if (networkUntil) q8b_ethernet_link(false);
    networkUntil = 0;
}

bool receivePacket(unsigned size, uint32_t checksum) {
    if (size < 14 || size > sizeof packet) return false;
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
        unsigned n = q8b_uart_read(bytes, remaining < sizeof bytes ? remaining : sizeof bytes);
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
            if (used & 1) packet[used / 2] |= digit;
            else packet[used / 2] = static_cast<uint8_t>(digit << 4);
            ++used;
        }
    }
    return used == size * 2 && crc32(0, packet, size) == checksum &&
           q8b_ethernet_receive(packet, size);
}

bool networkCommand(const uint8_t *data) {
    if (!networkAllowed) return false;
    uint16_t size;
    uint32_t checksum;
    memcpy(&size, data + 2, sizeof size);
    memcpy(&checksum, data + 4, sizeof checksum);
    if (data[1] == 2) {
        if (!networkUntil || !receivePacket(size, checksum)) {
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
        if (!q8b_ethernet_link(true)) {
            networkDown();
            return false;
        }
    }
    clock_interval_to_deadline(30, NSEC_PER_SEC, &networkUntil);
    return true;
}

void sendPacket() {
    unsigned size = q8b_ethernet_take(packet, sizeof packet);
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

bool preview(unsigned scale) {
    if (scale != 3 && scale != 6) return false;
    const unsigned size = (1920 / scale) * (1080 / scale) * 2;
    const unsigned capacity = size + 4096;
    auto *pixels = static_cast<uint16_t *>(IOMallocData(size));
    if (!pixels) return false;
    unsigned frame = 0;
    for (unsigned attempt = 0; !frame && attempt < 15; ++attempt) {
        frame = q8b_display_preview(pixels, scale);
        if (!frame) IOSleep(11);
    }
    auto *output = frame ? static_cast<uint8_t *>(IOMallocData(capacity)) : nullptr;
    unsigned length = output ? encode((const uint8_t *)pixels, size, output, capacity) : 0;
    IOFreeData(pixels, size);
    bool ok = false;
    if (length) {
        char header[96];
        snprintf(header, sizeof header, "FRAME %u %u %u %u %u %08x",
                 sequence, frame, 1920 / scale, 1080 / scale, length, (unsigned)crc32(0, output, length));
        ok = line(header) && sendBytes(output, length);
        sendBytes((const uint8_t *)"\r\n", 2);
    }
    if (output) IOFreeData(output, capacity);
    return ok;
}

bool dispatch(const uint8_t *data) {
    if (data[0] == 4) return networkCommand(data);
    if (data[0] == 3) return preview(data[1]);
    uint8_t report[8] = {};
    if (data[0] == 1) {
        if (data[2] < 4 || data[2] > 0x65) return false;
        report[0] = data[1];
        report[2] = data[2];
        int rc = q8b_input_report(false, report);
        IOSleep(25);
        report[0] = report[2] = 0;
        return q8b_input_report(false, report) == 0 && !rc;
    }
    if (data[0] == 2) {
        if (data[1] > 7 || (data[3] | data[5]) & 0x80 || data[6] == 0x80) return false;
        memcpy(report, data + 1, 6);
        int rc = q8b_input_report(true, report);
        if (!report[0]) return rc == 0;
        IOSleep(35);
        report[0] = report[5] = 0;
        return q8b_input_report(true, report) == 0 && !rc;
    }
    return false;
}

void receive(const uint8_t *data, unsigned length) {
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
        line(ack);
    }
}

void console(void *, wait_result_t) {
    if (q8b_uart_init()) {
        uint8_t bytes[64];
        unsigned failures = 0;
        uint64_t heartbeat = 0;
        while (failures < 3) {
#ifdef Q8B_BUILD_ADRENO
            if (__atomic_load_n(&gpuRequestedUart, __ATOMIC_ACQUIRE)) {
                // Between packets only. No UART access by this worker after
                // release, including while the network link is going down.
                __atomic_store_n(&gpuOwnsUart, true, __ATOMIC_RELEASE);
                break;
            }
#endif
            uint64_t now = mach_absolute_time();
            usbProgress.transmit("USB");
#ifdef Q8B_BUILD_ADRENO
            gpu.transmit("GPU");
#endif
            if (networkUntil && now >= networkUntil) networkDown();
            if (now >= heartbeat) {
                char ui[384], memory[352], message[960], net[88] = {}, usb[96] = {};
                q8b_ui_status(ui, sizeof ui);
                q8b_live_memory(memory, sizeof memory);
                q8b_usb_live(usb, sizeof usb);
                if (networkAllowed)
                    snprintf(net, sizeof net, " net=%u ntx=%u nrx=%u nerr=%u",
                             networkUntil != 0, txPackets, rxPackets, netErrors);
                snprintf(message, sizeof message, "LIVE %u %s%s frame=%u %s%s",
                         sequence, ui, usb, q8b_display_generation(), memory, net);
                failures = line(message) ? 0 : failures + 1;
#ifdef Q8B_BUILD_ADRENO
                if (!failures && q8b_gpu_status(message, sizeof message)) line(message);
                char vblank[384];
                if (!failures && q8b_dpu_status(message, sizeof message, vblank, sizeof vblank)) {
                    line(message);
                    if (vblank[0]) line(vblank);
                }
#endif
                clock_interval_to_deadline(3, NSEC_PER_SEC, &heartbeat);
            }
            unsigned n = q8b_uart_read(bytes, sizeof bytes);
            if (n) receive(bytes, n);
            if (networkUntil) sendPacket();
            IOSleep(10);
        }
        networkDown();
    }
    thread_terminate(current_thread());
}
}

// USB always uses the console worker. A missing console has a bounded wait.
extern "C" void q8b_usb_point(unsigned point) {
    usbProgress.update(point);
}
#ifdef Q8B_BUILD_ADRENO
extern "C" void q8b_gpu_request_uart() {
    __atomic_store_n(&gpuRequestedUart, true, __ATOMIC_RELEASE);
}

extern "C" void q8b_gpu_point(unsigned point) { gpu.update(point); }
#endif

extern "C" void q8b_console_init() {
    unsigned enabled = 0, hid = 0;
    if (!PE_parse_boot_argn("q8b-uart", &enabled, sizeof enabled) || enabled != 1 ||
        !PE_parse_boot_argn("q8b-hid", &hid, sizeof hid) || hid != 1) return;
    static bool scheduled = false;
    if (__atomic_exchange_n(&scheduled, true, __ATOMIC_RELAXED)) return;
    if (!PE_parse_boot_argn("build-tag", tag, sizeof tag) || strlen(tag) != 12 || strncmp(tag, "m3b-", 4)) return;
    unsigned ram = 0, persistent = 1;
    networkAllowed = q8b_persistent_login() ||
                     (PE_parse_boot_argn("q8b-ram", &ram, sizeof ram) && ram == 1 &&
                      PE_parse_boot_argn("data-persist", &persistent, sizeof persistent) && persistent == 0);
    thread_t thread = nullptr;
    if (kernel_thread_start(console, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
