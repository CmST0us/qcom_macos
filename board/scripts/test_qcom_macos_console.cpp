// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run the console worker with a virtual clock and a short-writing UART.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <zlib.h>

using thread_t = void *;
using wait_result_t = int;
constexpr int KERN_SUCCESS = 0;
constexpr unsigned NSEC_PER_MSEC = 1000000, NSEC_PER_SEC = 1000000000;
static uint64_t now;
static uint64_t mach_absolute_time() { return now; }
static void clock_interval_to_deadline(unsigned n, unsigned scale, uint64_t *out) {
    *out = now + uint64_t(n) * scale;
}
static void IOSleep(unsigned ms);
static void *IOMallocZero(size_t n) { return calloc(1, n); }
static void *IOMallocData(size_t n) { return malloc(n); }
static void IOFree(void *p, size_t) { free(p); }
static void IOFreeData(void *p, size_t) { free(p); }
static std::map<std::string, uint64_t> args;
static bool PE_parse_boot_argn(const char *key, void *value, int size) {
    auto found = args.find(key);
    if (found == args.end()) return false;
    assert(size == 4 || size == 8);
    memcpy(value, &found->second, size);
    return true;
}
static int kernel_thread_start(void (*)(void *, int), void *, thread_t *) { return -1; }
static void thread_deallocate(thread_t) {}
static thread_t current_thread() { return nullptr; }
static void thread_terminate(thread_t) {}

#define QCOM_MACOS_CONSOLE_TEST
#define QCOM_MACOS_BUILD_RADIO
#define QCOM_MACOS_BUILD_ADRENO
#include "../package/QcomMacosConsole.cpp"

namespace {
const std::string prefix = "Q8B q8b-1234abcd ";
const char *radio = "[q8b-radio] stage=7 rc=0";
const char *bluetooth = "[q8b-bt] ready=1 open=1 hci=12 vendor=2 tx=8 rx=22 reset=1 version=1 fail=0";
std::string btNote;
const char *lan = "[q8b-lan] stop=1 ready=3 idle=3 master=0";
const char *graphics = "[q8b-gpu] mode=4 stage=92";
const char *display = "[q8b-dpu] mode=3 rc=0";
std::string wire, scenario;
unsigned stalls, turns;
bool requested, slow;

std::string row(const char *body) { return prefix + body + "\r\n"; }

#ifdef QCOM_MACOS_BOOT_BENCH
unsigned aksReads;
unsigned bytesBeforeStall;
const char *updateDuringWrite;

std::string aksEvent(unsigned seq) {
    return "[q8b-aks] seq=" + std::to_string(seq) +
           " up=32 pid=42 op=2 scope=1 result=0 before=0 after=0 delay=0";
}
#endif

void stopRadio() {
    radio = scenario == "failed" ? "[q8b-radio] stage=8 rc=-1" : "[q8b-radio] stage=8 rc=0";
    qcom_macos_console_radio_stop();
}

void stopGpu() {
    graphics = scenario == "failed" ? "[q8b-gpu] mode=4 stage=59 stop=1/52/1/0"
                                    : "[q8b-gpu] mode=4 stage=55 stop=0/0/0/0";
    display = "[q8b-dpu] mode=3 rc=0 stop=1";
    radxa_q8b_gpu_point(scenario == "failed" ? 59 : 55);
}
}

#ifdef QCOM_MACOS_BOOT_BENCH
extern "C" unsigned qcom_macos_aks_event_after(unsigned last, char *out, unsigned cap) {
    ++aksReads;
    if (last == 48) return 0;
    // The first retained sequence need not be one.
    const unsigned next = last ? last + 1 : 41;
    const auto event = aksEvent(next);
    assert(event.size() < cap);
    memcpy(out, event.c_str(), event.size() + 1);
    if (aksReads == 2) stalls = 5; // Fail the second line after the first succeeds.
    return next;
}
#endif

extern "C" unsigned qcom_macos_radio_status(char *out, unsigned cap) { return snprintf(out, cap, "%s", radio); }
extern "C" void qcom_macos_bt_note(const char *note) { btNote = note; }
extern "C" unsigned qcom_macos_bt_status(char *out, unsigned cap) {
    return btNote.empty() ? 0 : snprintf(out, cap, "%s", bluetooth);
}
extern "C" unsigned qcom_macos_wifi_status(char *, unsigned) { return 0; }
extern "C" unsigned qcom_macos_wifi_client_status(char *, unsigned) { return 0; }
extern "C" unsigned radxa_q8b_lan_stop_status(char *out, unsigned cap) {
    return scenario == "lan" ? snprintf(out, cap, "%s", lan) : 0;
}
extern "C" unsigned radxa_q8b_lan_status(char *, unsigned) { return 0; }
extern "C" unsigned radxa_q8b_gpu_status(char *out, unsigned cap) { return snprintf(out, cap, "%s", graphics); }
extern "C" unsigned radxa_q8b_dpu_status(char *out, unsigned cap, char *vb, unsigned) {
    if (vb) vb[0] = 0;
    return snprintf(out, cap, "%s", display);
}
extern "C" unsigned qcom_macos_ui_status(char *out, unsigned cap) { return snprintf(out, cap, "[q8b-ui] ws=1"); }
extern "C" void qcom_macos_live_memory(char *out, unsigned) { out[0] = 0; }
extern "C" void radxa_q8b_usb_live(char *out, unsigned) { out[0] = 0; }
extern "C" bool qcom_macos_radio_join(const uint8_t *, unsigned) { return false; }
extern "C" bool qcom_macos_ethernet_link(bool) { return false; }
extern "C" bool qcom_macos_ethernet_receive(const uint8_t *, unsigned) { return false; }
extern "C" unsigned qcom_macos_ethernet_take(uint8_t *, unsigned) { return 0; }
extern "C" int qcom_macos_input_report(bool, const uint8_t *) { return 0; }
extern "C" unsigned radxa_q8b_display_generation() { return 42; }
extern "C" unsigned radxa_q8b_display_preview(uint16_t *out, unsigned scale, unsigned left, unsigned top) {
    if (scale == 1) {
        assert(left == 1280 && top == 720);
        memset(out, 0x51, 640 * 360 * 2);
    } else {
        assert(scale == 6 && !left && !top);
        memset(out, 0x51, 320 * 180 * 2);
    }
    return 42;
}

extern "C" bool radxa_q8b_uart_init() { return scenario != "offline"; }
extern "C" bool radxa_q8b_uart_init_tx() { return scenario == "resident"; }
extern "C" unsigned radxa_q8b_uart_read(uint8_t *out, unsigned cap) {
    assert(!uartIdle);
#ifdef QCOM_MACOS_BOOT_BENCH
    if (scenario == "bench") {
        gpuRequestedUart = true; // End this worker turn after its heartbeat.
        return 0;
    }
#endif
    if (scenario != "frame" || sequence) return 0;
    Command request = {{'Q','8','I','1'}, {}, 1, {3, 6}, 0};
    memcpy(request.tag, tag + 4, 8);
    assert(cap >= sizeof request);
    request.checksum = crc32(0, reinterpret_cast<const Bytef *>(&request), sizeof request - 4);
    memcpy(out, &request, sizeof request);
    return sizeof request;
}

extern "C" unsigned radxa_q8b_uart_write(const uint8_t *bytes, unsigned n) {
    assert(!uartIdle && n);
#ifdef QCOM_MACOS_BOOT_BENCH
    if (updateDuringWrite) {
        qcom_macos_console_login_note(updateDuringWrite);
        updateDuringWrite = nullptr;
    }
#endif
    if (stalls) {
        --stalls;
        return 0;
    }
    if (scenario == "frame" && !requested && wire.find("FRAME 1 ") != std::string::npos) {
        // Preempt a real FRAME mid-header. All synchronous callers expire
        // before the worker resumes. None may insert bytes into the frame.
        requested = true;
        const size_t before = wire.size();
        const uint64_t start = now;
        stopRadio();
        radxa_q8b_gpu_request_uart();
        stopGpu();
        assert(wire.size() == before && !gpu.sent && now - start <= 500ull * NSEC_PER_MSEC);
    }
    if (n > 9) n = 9;
    if (slow) n = 1;
#ifdef QCOM_MACOS_BOOT_BENCH
    if (bytesBeforeStall) {
        if (n > bytesBeforeStall) n = bytesBeforeStall;
        bytesBeforeStall -= n;
        if (!bytesBeforeStall) stalls = 5;
    }
#endif
    now += slow ? 4 * NSEC_PER_MSEC : n * 87000;
    wire.append(reinterpret_cast<const char *>(bytes), n);
    return n;
}

static void IOSleep(unsigned ms) {
    now += uint64_t(ms) * NSEC_PER_MSEC;
    if (scenario == "retired" && ms == 10) {
        assert(++turns <= 3);
        now += 3ull * NSEC_PER_SEC;
        return;
    }
    if (scenario == "retired") return;
    assert(now < 2ull * NSEC_PER_SEC);
    if (ms != 10) return;
    assert(scenario != "frame");
    assert(uartIdle && ++turns <= 2);
    if (turns == 1) {
        wire.clear();
        if (scenario == "late") {
            qcom_macos_console_radio_stop();
            assert(wire.empty());
        } else {
            stalls = 6;
            stopRadio();
            assert(wire == row(radio) + (scenario == "lan" ? row(lan) : ""));
        }
        radxa_q8b_usb_point(20);
        return;
    }
    assert(wire.find(row("USB point=20")) != std::string::npos);
    radxa_q8b_gpu_request_uart();
    if (scenario == "absent") return;
    if (scenario == "late") radio = "[q8b-radio] stage=8 rc=0";
    radxa_q8b_gpu_point(48);
    stopGpu();
    assert(gpu.sent == (scenario == "failed" ? 59u : 55u));
    stopGpu();
}

#ifdef QCOM_MACOS_BOOT_BENCH
static void checkReportReplay() {
    const char *locked = "[q8b-login] up=42 status=0 scanned=1 kinds=200 od=0 pam=0 account=1025";
    const auto complete = row(locked);
    // A bare CRLF would turn the truncated account=102 into a valid result.
    const auto partial = complete.substr(0, complete.size() - 3);
    wire.clear();
    qcom_macos_console_login_note(locked);
    bytesBeforeStall = partial.size();
    loginReport.send();
    assert(wire == partial);
    stalls = 5;
    loginReport.send();
    assert(wire == partial && !stalls);
    loginReport.send();
    loginReport.send();
    assert(wire == partial + "!\r\n" + complete);

    // Publish while the previous snapshot is in flight, on both completion paths.
    const char *older = "[q8b-policy] up=32";
    const char *newer = "[q8b-policy] up=47";
    for (bool fail : {false, true}) {
        wire.clear();
        qcom_macos_console_login_note(older);
        updateDuringWrite = newer;
        stalls = fail ? 5 : 0;
        policyReport.send();
        policyReport.send();
        policyReport.send();
        assert(wire == (fail ? "!\r\n" : row(older)) + row(newer));
    }
    wire.clear();
}

static void checkAksReplay() {
    auto heartbeat = [] {
        wire.clear();
        console(nullptr, 0);
        assert(gpuRequestedUart && takeUart());
        gpuRequestedUart = false;
        assert(wire.find(prefix + "LIVE ") != std::string::npos);
    };
    args["login-log"] = 0;
    heartbeat();
    assert(wire.find(row(bluetooth)) != std::string::npos);
    assert(wire.find(row("[q8b-nvme-health] seq=1") + row("[q8b-nvme-link] fault=1")) != std::string::npos);
    assert(!aksReads && wire.find("[q8b-aks]") == std::string::npos);
    args["login-log"] = 1;
    commissioning = false;
    heartbeat();
    assert(wire.find("[q8b-bt]") == std::string::npos);
    assert(wire.find("[q8b-nvme-") == std::string::npos);
    assert(!aksReads && wire.find("[q8b-aks]") == std::string::npos);
    commissioning = true;

    heartbeat();
    assert(aksReads == 2 && wire.find(row(aksEvent(41).c_str()) + "!\r\n") != std::string::npos);
    assert(wire.find("[q8b-aks] seq=42") == std::string::npos);
    heartbeat();
    std::string retry;
    for (unsigned seq = 42; seq <= 47; ++seq) retry += row(aksEvent(seq).c_str());
    assert(aksReads == 8 && wire.find(retry) != std::string::npos);
    heartbeat();
    assert(aksReads == 10 && wire.find(row(aksEvent(48).c_str())) != std::string::npos);
    heartbeat();
    assert(aksReads == 11 && wire.find("[q8b-aks]") == std::string::npos);
    wire.clear();
}
#endif

static void residentBoot() {
    args = {{"q8b-boot", 0x123456781234abcdull}, {"q8b-hid", 1}, {"data-persist", 2},
            {"q8b-apfs", 1}, {"data-fua", 1}, {"q8b-usb", 1}, {"log-display", 1}};
    assert(!configureConsole() && !tag[0] && !networkAllowed);
    qcom_macos_console_network_note("[q8b-bt] system=h4 rc=0 hci=12 vendor=2");
    assert(btNote == "system=h4 rc=0 hci=12 vendor=2" && wire.empty());
    if (scenario == "resident") {
        assert(qcom_macos_console_receipt("QBH1 test"));
        assert(wire == std::string("\r\nQ8B ") + bluetooth + "\r\n\r\nQ8B QBH1 test\r\n");
        wire.clear();
        assert(qcom_macos_console_receipt("QBH1 retry"));
        assert(wire == "\r\nQ8B QBH1 retry\r\n");
    }
#ifdef QCOM_MACOS_BOOT_BENCH
    qcom_macos_nvme_early_message("not commissioned");
    assert(wire.empty());
#endif
    args["q8b-commission"] = 1;
#ifdef QCOM_MACOS_BOOT_BENCH
    qcom_macos_nvme_early_message("post arm_vm_init\nignored second line");
    assert(wire == "[nvme-boot] post arm_vm_init\r\n");
    wire.clear();
    for (auto &entry : args) {
        const auto prior = entry.second;
        entry.second = 0;
        assert(!configureConsole() && !tag[0]);
        entry.second = prior;
    }
    for (const char *key : {"q8b-ram", "autoreset", "q8b-uart", "data-reset",
                            "q8b-login-trace", "build-tag"}) {
        args[key] = 1;
        assert(!configureConsole() && !tag[0]);
        args.erase(key);
    }
    args["q8b-radio"] = 1;
    assert(benchBoot(args["q8b-boot"]));
    args.erase("q8b-radio");
    qcom_macos_console_init();
    assert(commissioning && !networkAllowed && !strcmp(tag, "q8b-1234abcd"));
    qcom_macos_nvme_early_message("late message");
    assert(wire.empty());
    assert(!nvmeFailureReady);
    qcom_macos_nvme_early_message("[q8b-nvme] timeout q=1 cid=4\nignored");
    qcom_macos_nvme_early_message("[q8b-nvme] controller q=1 cid=5");
    assert(nvmeFailureReady && !strcmp(nvmeFailure, "[q8b-nvme] timeout q=1 cid=4"));
    assert(wire.empty());
    assert(qcom_macos_console_receipt("QBH1 test") == -1);
    releaseUart();
    assert(qcom_macos_console_receipt("QBH1 test") && wire == row("QBH1 test"));
    assert(takeUart());
    wire.clear();
    const char *online = "[q8b-lan] port=1 stage=online";
    const char *offline = "[q8b-lan] port=0 stage=link";
    qcom_macos_console_network_note("[q8b-lan] port=1 stage=dhcp");
    qcom_macos_console_network_note(offline);
    qcom_macos_console_network_note(online);
    qcom_macos_console_network_note("[q8b-lan] port=10 stage=link");
    qcom_macos_console_network_note("[q8b-net] diag=origin");
    qcom_macos_console_network_note("[q8b-net] scan=10 rc=0 count=0");
    const char *first = "[q8b-net] scan=1 rc=0 count=12";
    const char *second = "[q8b-net] scan=2 rc=0 count=14";
    const char *connected = "[q8b-net] stage=online dhcp=1 ipv4=1 dns=1 http=200 content=1 tx=106 rx=144 online=1";
    qcom_macos_console_network_note(first);
    qcom_macos_console_network_note(second);
    qcom_macos_console_network_note(connected);
    assert(wire.empty());
    sendNetworkReports();
    sendNetworkReports();
    assert(wire == row(offline) + row(online) + row(first) + row(second) + row(connected));
    wire.clear();
    assert(!qcom_macos_console_login_enabled());
    args["login-log"] = args["q8b-nvme"] = args["q8b-radio"] = 1;
    assert(qcom_macos_console_login_enabled());
    for (auto &entry : args) {
        const auto prior = entry.second;
        entry.second = 0;
        if (entry.first != "q8b-hid") assert(!qcom_macos_console_login_enabled());
        entry.second = prior;
    }
    qcom_macos_console_login_note("test");
    qcom_macos_console_login_note("[q8b-policy] up=32");
    policyReport.send();
    policyReport.send();
    loginReport.send();
    loginReport.send();
    assert(wire == row("[q8b-policy] up=32") + row("test"));
    checkReportReplay();
    checkAksReplay();
    uint8_t detail[8] = {3, 1, 0, 5, 208, 2};
    assert(dispatch(detail));
    const auto header = wire.substr(0, wire.find("\r\n"));
    assert(header.find(prefix + "FRAME 0 42 640 360 ") == 0);
    wire.clear();
    bytesBeforeStall = header.size();
    assert(!dispatch(detail));
    assert(wire == header);
    assert(line("ACK 0 ERR"));
    assert(wire == header + "!\r\n" + row("ACK 0 ERR"));
    wire.clear();
    for (unsigned offset : {2, 4, 6, 7}) {
        ++detail[offset];
        assert(!dispatch(detail));
        --detail[offset];
    }
    assert(wire.empty());
    auto send = [](unsigned seq, unsigned opcode, bool stale = false, bool bad = false) {
        Command request = {{'Q','8','I','1'}, {}, seq, {uint8_t(opcode), 1}, 0};
        memcpy(request.tag, stale ? "11223344" : tag + 4, 8);
        request.data[7] = bad;
        auto raw = reinterpret_cast<const Bytef *>(&request);
        request.checksum = crc32(0, raw, sizeof request - 4);
        receive(raw, sizeof request);
    };
    send(1, 6, true);
    assert(wire.empty() && !sequence);
    send(1, 4);
    send(2, 5);
    send(3, 6, false, true);
    assert(wire == row("ACK 1 ERR") + row("ACK 2 ERR") + row("ACK 3 ERR"));
    wire.clear();
    stalls = 5;
    send(4, 6);
    send(4, 6);
    assert(!requested && wire.empty());
    send(5, 6);
    send(6, 6);
    assert(requested && restartScheduled && sequence == 5);
#else
    assert(!configureConsole() && !tag[0]);
    const uint8_t restart[8] = {6, 1};
    assert(!dispatch(restart));
#endif
}

#ifdef QCOM_MACOS_BOOT_BENCH
extern "C" bool qcom_macos_nvme_health_status(char *out, unsigned cap) {
    return snprintf(out, cap, "[q8b-nvme-health] seq=1") > 0;
}

extern "C" bool qcom_macos_nvme_link_status(char *out, unsigned cap) {
    return snprintf(out, cap, "[q8b-nvme-link] fault=1") > 0;
}

extern "C" int qcom_macos_schedule_reboot() {
    assert(!requested && wire == "!\r\n" + row("ACK 5 OK"));
    requested = true;
    return 1;
}
#endif

int main(int argc, char **argv) {
    assert(argc == 2);
    scenario = argv[1];
    if (scenario == "resident" || scenario == "bench") {
        residentBoot();
        return 0;
    }
    strcpy(tag, "q8b-1234abcd");
    if (scenario == "partial" || scenario == "stalled") {
        releaseUart();
        radxa_q8b_gpu_request_uart();
        slow = scenario == "partial";
        if (!slow) stalls = 50;
        stopGpu();
        assert(!gpu.sent && now <= 208ull * NSEC_PER_MSEC);
        if (!slow) assert(wire == "!\r\n" + row(display));
        slow = false;
        stopGpu();
        const auto recovered = "\r\n" + row(graphics) + row(display) + row("GPU point=55");
        assert(gpu.sent == 55 && wire.find(recovered) != std::string::npos);
        return 0;
    }
    if (scenario == "retired") stalls = 15; // Three failed LIVE transmissions.
    console(nullptr, 0);
    if (scenario == "retired") {
        assert(turns == 3 && wire.empty());
        stopRadio();
        radxa_q8b_gpu_request_uart();
        stopGpu();
        assert(wire == "!\r\n" + row(radio) + row(graphics) + row(display) + row("GPU point=55"));
        return 0;
    }
    if (scenario == "offline") {
        stopRadio();
        radxa_q8b_gpu_request_uart();
        stopGpu();
        assert(wire.empty() && !gpu.sent && now <= 500ull * NSEC_PER_MSEC);
        return 0;
    }
    if (scenario == "absent") {
        assert(wire == row(radio) + row("USB point=20"));
        return 0;
    }
    const auto terminal = row(graphics) + row(display) + row(scenario == "failed" ? "GPU point=59" : "GPU point=55");
    if (scenario == "frame") {
        const auto header = wire.find("FRAME 1 ");
        assert(requested && header != std::string::npos);
        unsigned length, checksum;
        assert(sscanf(wire.c_str() + header, "FRAME 1 42 320 180 %u %x", &length, &checksum) == 2);
        const auto payload = wire.find("\r\n", header) + 2;
        assert(payload + length < wire.size());
        assert(crc32(0, reinterpret_cast<const Bytef *>(wire.data() + payload), length) == checksum);
        assert(wire.substr(payload + length) == "\r\n" + row("ACK 1 OK") + row(radio) + terminal);
    } else if (scenario == "late") {
        assert(wire == row("USB point=20") + row("GPU point=48") + row(radio) + terminal);
    } else if (scenario == "lan") {
        assert(wire == row(radio) + row(lan) + row("USB point=20") + row("GPU point=48") + terminal);
    } else {
        assert(wire == row(radio) + row("USB point=20") + row("GPU point=48") + terminal);
    }
    return 0;
}
