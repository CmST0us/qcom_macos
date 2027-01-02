// SPDX-License-Identifier: BSD-2-Clause-Patent
// Radxa Dragon Q8B v1.30, schematic sheets SMB2351_1_2 and TYPEC.
// Protocol references (wire formats and semantics only):
//   USB-IF UCSI, sections 4 and 6 (CCI, CONTROL, initialization and status).
//   Linux v7.0 include/linux/soc/qcom/pmic_glink.h,
//   drivers/soc/qcom/pmic_glink{,_altmode}.c, drivers/usb/typec/ucsi/ucsi{.h,_glink.c}
//   and drivers/phy/qualcomm/phy-qcom-qmp-combo.c (DP pin allocation).
//   Documentation/devicetree/bindings/soc/qcom/qcom,pmic-glink.yaml
//   defines the active orientation GPIO level as CC2. Both Q8B inputs
//   (USB0 GPIO166 and USB1 GPIO49) are active high in the Radxa DTS.
// The PMIC negotiates PD and enters alternate modes autonomously.
#include "RadxaQ8BTypeCPolicy.h"
#include "ShengAdsp.h"
#ifndef RADXA_Q8B_TYPEC_POLICY_TEST
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#endif

namespace {
constexpr unsigned kPorts = 2;
constexpr uint32_t kUsbc = 32779, kPan = 32780;
constexpr uint32_t kRequestResponse = 1, kIndication = 2;
constexpr uint32_t kRead = 0x11, kWrite = 0x12, kNotify = 0x13;
constexpr uint32_t kPanWrite = 0x15, kPanNotify = 0x16;
constexpr uint32_t kPanEnable = 0x10, kPanAck = 0x11;
constexpr unsigned kHeader = 12, kTrailer = 4;
constexpr unsigned kV1Bytes = kHeader + 48 + kTrailer;
constexpr unsigned kV2Bytes = kHeader + 528 + kTrailer;
constexpr unsigned kTimeoutMs = 5000, kRefreshMs = 2000, kPollMs = 100, kRetryMs = 1000;
static_assert(kV2Bytes <= SHENG_ADSP_MAX_MESSAGE);
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__);

// UCSI CONTROL. Only notification, capability, status and ACK commands.
constexpr uint32_t kAck = 4, kNotifications = 5, kCapability = 6, kStatus = 0x12;
constexpr uint32_t kAckChange = 1u << 16, kAckCompletion = 1u << 17;
constexpr uint32_t kBasic = kNotifications | (1u << 16); // command completion
constexpr uint32_t kEvents = kBasic | (1u << 18) | (1u << 27) | (1u << 28) |
                            (1u << 30) | (1u << 31); // power mode, partner, direction, connect, error
// UCSI CCI.
constexpr uint32_t kUnsupported = 1u << 25, kCancelled = 1u << 26, kReset = 1u << 27;
constexpr uint32_t kBusy = 1u << 28, kAcked = 1u << 29, kError = 1u << 30, kComplete = 1u << 31;

uint32_t word(const uint8_t *bytes) {
    uint32_t value;
    __builtin_memcpy(&value, bytes, sizeof(value));
    return value;
}

uint64_t after(unsigned ms) {
    uint64_t end;
    clock_interval_to_deadline(ms, NSEC_PER_MSEC, &end);
    return end;
}

struct Port {
    bool known, reportedHpd, connectChangeLatched;
    unsigned generation;
    uint64_t retryAt, expireAt;
    RadxaQ8BTypeCState value;

    void disconnect() {
        if (value.connected) ++generation;
        connectChangeLatched = false;
        expireAt = 0;
        value = {};
        value.hpdDropped = reportedHpd;
    }
};

// A GLINK write response only confirms the transfer. Keep CONTROL until
// a subsequent READ sees the corresponding command or ACK completion.
struct Ucsi {
    unsigned version, portCount, nextPort;
    unsigned dirty, change; // bit mask of ports to read, one-based CCI connector
    uint32_t setup, control, transfer;
    bool pending, notified, servicingChange, staleStatus;
    uint64_t deadline, retryAt, refreshAt;
};

// PAN write completions carry no transaction ID. Allow one in flight,
// retaining the ACKs owed on both ports while a previous one completes.
struct Pan {
    bool enabled;
    unsigned owed[kPorts], nextPort;
    uint32_t command;
    uint64_t deadline, retryAt;
};

IOSimpleLock lock;
struct Guard {
    Guard() { IOSimpleLockLock(&lock); }
    ~Guard() { IOSimpleLockUnlock(&lock); }
};
ShengAdspChannel *channel;
bool registrationClaimed, sending, up;
unsigned linkGeneration;
Port ports[kPorts];
Ucsi ucsi;
Pan pan;

void forgetConnectors() {
    for (auto &port : ports) {
        port.known = false;
        port.retryAt = 0;
        port.disconnect();
    }
    ucsi = {};
    ucsi.setup = kBasic;
}

uint32_t statusCommand(unsigned index) {
    return kStatus | ((index + 1) << 16);
}

void statusFailed(unsigned index) {
    auto &port = ports[index];
    port.known = false;
    port.retryAt = after(kRetryMs);
    ucsi.dirty |= 1u << index;
    // Only the failed port expires, and retries cannot extend its deadline.
    if (port.value.connected && !port.expireAt) port.expireAt = after(kTimeoutMs);
}

void readStatus(unsigned index, const uint8_t *data, unsigned length) {
    auto &port = ports[index];
    auto &s = port.value;
    const uint32_t status = word(data);
    const unsigned partner = status >> 29;
    port.known = true;
    port.expireAt = 0;
    if (!(status & (1u << 19))) {
        port.disconnect();
        return;
    }
    // A detach and reattach can collapse into one connected snapshot.
    // Count the latched Connect Change once, keeping any newer PAN state.
    const bool connectChange = (status & (1u << 14)) != 0;
    if (s.connected && connectChange && !port.connectChangeLatched) ++port.generation;
    port.connectChangeLatched = connectChange;
    s.connected = true;
    s.source = (status & (1u << 20)) != 0;
    s.powerMode = (status >> 16) & 7;
    s.request = s.powerMode == 3 && length >= 8 ? word(data + 4) : 0;
    // GET_CONNECTOR_STATUS bits 89..144, units of 5 mA and 5 mV
    // multiplied by the reported scales. Older PPMs have no measurements.
    s.powerReading = ucsi.version >= 0x210 && length >= 19 && (data[11] & 2);
    s.vbusMv = s.averageMa = s.peakMa = 0;
    if (s.powerReading) {
        const unsigned currentUnit = 5 * ((data[11] >> 2) & 7);
        const uint32_t voltage = word(data + 15);
        const unsigned voltageUnit = 5 * ((voltage >> 5) & 15);
        s.peakMa = currentUnit * ((word(data + 11) >> 5) & 0xffff);
        s.averageMa = currentUnit * ((word(data + 13) >> 5) & 0xffff);
        s.vbusMv = voltageUnit * ((voltage >> 9) & 0xffff);
    }
    s.usbData = (status & (1u << 21)) != 0;
    s.dfp = partner == 2 || partner == 4;
    s.dataRoleKnown = s.dfp || partner == 1;
    s.host = s.dfp && s.usbData;
    if (ucsi.version >= 0x200 && length >= 11) {
        s.orientationKnown = true;
        s.flipped = (data[10] & 0x40) != 0; // UCSI 2.0 bit 86
    }
}

void altmode(const uint8_t *data, uint32_t opcode) {
    const unsigned index = data[12];
    if (index >= kPorts) return;
    if (!pan.owed[0] && !pan.owed[1]) pan.nextPort = index;
    ++pan.owed[index];

    auto &port = ports[index];
    auto &s = port.value;
    const unsigned orientation = data[13], mux = data[14];
    const unsigned svid = opcode >> 16;
    const unsigned pin = data[20] & 0x3f;
    unsigned lanes = 0;
    if (svid == 0xff01) {
        if (mux == 2 && (pin == 3 || pin == 5)) lanes = 4; // C, E
        if (mux == 3 && (pin == 4 || pin == 6)) lanes = 2; // D, F
    }
    const bool hpd = lanes && (data[20] & 0x40);
    const bool pendingIrq = s.hpdIrq && s.dpPin == pin && s.flipped == (orientation == 1);
    const bool topologyChanged = !mux || !port.known || !s.connected || lanes != s.dpLanes ||
                                 (s.orientationKnown && orientation <= 1 && s.flipped != (orientation == 1));
    if (!hpd && port.reportedHpd) s.hpdDropped = true;
    s.hpdIrq = hpd && (pendingIrq || (data[20] & 0x80));
    s.hpd = hpd;
    s.dpPin = lanes ? pin : 0;
    s.dpLanes = lanes;
    s.orientationKnown = mux != 0 && orientation <= 1;
    s.flipped = s.orientationKnown && orientation == 1;

    // A safe mux can mean DP exit. Resolve physical attach and roles
    // through GET_CONNECTOR_STATUS, including PAN before initial discovery.
    if (topologyChanged) {
        if (s.connected != (mux != 0)) port.known = false;
        ucsi.dirty |= 1u << index;
        if (ucsi.control == statusCommand(index)) ucsi.staleStatus = true;
    }
}

void writeControl(uint32_t control) {
    ucsi.control = control;
    ucsi.transfer = kWrite;
}

void completeCommand(uint32_t cci, const uint8_t *message) {
    const uint32_t control = ucsi.control;
    const unsigned length = (cci >> 8) & 0xff;
    const bool failed = (cci & (kUnsupported | kCancelled | kError)) ||
                        length > (ucsi.version < 0x200 ? 16u : 255u);
    uint32_t ack = kAck | kAckCompletion;
    if (control == kBasic) {
        if (!failed) ucsi.setup = kCapability;
    } else if (control == kCapability) {
        if (!failed && length == 16 && (message[4] & 0x7f)) {
            const unsigned count = message[4] & 0x7f;
            ucsi.portCount = count < kPorts ? count : kPorts;
            ucsi.setup = kEvents;
        }
    } else if (control == kEvents) {
        // A PPM rejecting the extended mask can still report status by poll.
        ucsi.setup = 0;
        ucsi.dirty = (1u << ucsi.portCount) - 1;
        ucsi.refreshAt = after(kRefreshMs);
    } else if ((control & 0xff) == kStatus) {
        const unsigned connector = control >> 16;
        const unsigned index = connector - 1;
        if (failed || length < 4) {
            statusFailed(index);
        } else if (!ucsi.staleStatus && (ucsi.change != connector || ucsi.servicingChange)) {
            // If CI first appeared during this query, its MESSAGE_IN may
            // predate the change. selectCommand will query that port again.
            readStatus(index, message, length);
            if (ucsi.change == connector) {
                ack |= kAckChange;
                ucsi.change = 0;
                // Sample the latch after ACK so a second attach need not
                // wait for the next periodic poll to see it clear.
                if (ports[index].connectChangeLatched) ucsi.dirty |= 1u << index;
            }
        }
    }
    // An unadvanced setup step (for example, zero ports while charger_pd
    // starts) is retried after its ACK without spinning on the DSP thread.
    if (control && control == ucsi.setup) ucsi.refreshAt = after(kRetryMs);
    // Drain a completion inherited at link-up without attributing its
    // MESSAGE_IN to either port. Never ACK a change for a failed query.
    writeControl(ack);
}

void readBuffer(const uint8_t *buffer) {
    const uint32_t cci = word(buffer + 4);
    if (cci & kBusy) {
        ucsi.retryAt = after(kPollMs);
        return;
    }
    if ((cci & kReset) && !ucsi.setup) {
        // Firmware restarted independently of GLINK.
        forgetConnectors();
        pan.enabled = false;
        return;
    }
    const bool ack = (ucsi.control & 0xff) == kAck;
    if (ucsi.control && (cci & (kAcked | kComplete)) != (ack ? kAcked : kComplete)) {
        // The register may still contain the previous completion, including
        // a CI that this ACK is about to clear.
        ucsi.retryAt = after(kPollMs);
        return;
    }
    ucsi.deadline = 0;
    const unsigned connector = (cci >> 1) & 0x7f;
    if (connector && connector <= kPorts) ucsi.change = connector;
    if (cci & kComplete) {
        completeCommand(cci, buffer + 16);
        return;
    }
    ucsi.control = 0;
    ucsi.transfer = 0;
}

void receiveUcsi(const uint8_t *data, unsigned length, uint32_t type, uint32_t op) {
    if (op == kNotify && type == kIndication && length == 24) {
        // Notification is a hint. Read CCI and MESSAGE_IN together, even
        // when the indication races its corresponding WRITE response.
        ucsi.notified = true;
        if (ucsi.transfer == kRead) ucsi.retryAt = 0;
        return;
    }
    if (type != kRequestResponse || !ucsi.pending || op != ucsi.transfer) return;
    if (op == kWrite && length != 16) return;
    if (op == kRead && length != kV1Bytes && length != kV2Bytes) return;
    if (word(data + length - kTrailer)) {
        ucsi.pending = false;
        ucsi.retryAt = after(kPollMs);
        return;
    }
    if (op == kRead) {
        const unsigned version = word(data + kHeader) & 0xffff;
        if (version < 0x100 || length != (version < 0x200 ? kV1Bytes : kV2Bytes)) {
            ucsi.pending = false;
            ucsi.retryAt = after(kPollMs);
            return;
        }
        if (ucsi.version && version != ucsi.version) {
            forgetConnectors();
            pan.enabled = false;
        }
        ucsi.version = version;
    }
    ucsi.pending = false;
    ucsi.transfer = kRead;
    if (op == kRead) readBuffer(data + kHeader);
}

void receivePan(const uint8_t *data, unsigned length, uint32_t type, uint32_t op) {
    if (type == kIndication && (op & 0xff) == kPanNotify && length == 32) {
        altmode(data, op);
    } else if (type == kRequestResponse && (op & 0xff) == kPanWrite && pan.command) {
        // PAN has an opcode-only completion. Only UCSI specifies a
        // trailing return code. The payload of a PAN response is opaque.
        if (pan.command == kPanEnable) {
            pan.enabled = true;
        } else {
            --pan.owed[pan.nextPort];
            pan.nextPort ^= 1;
        }
        pan.command = 0;
    }
}

struct Packet {
    uint32_t words[kV2Bytes / 4];
    unsigned length;
};

bool preparePan(Packet &p, uint64_t now) {
    if (pan.command || now < pan.retryAt) return false;
    if (!pan.owed[pan.nextPort] && pan.owed[pan.nextPort ^ 1]) pan.nextPort ^= 1;
    if (pan.owed[pan.nextPort]) {
        pan.command = kPanAck;
        p.words[4] = pan.nextPort;
    } else if (!pan.enabled) {
        pan.command = kPanEnable;
    } else {
        return false;
    }
    pan.deadline = after(kTimeoutMs);
    p.words[0] = kPan;
    p.words[1] = kRequestResponse;
    p.words[2] = kPanWrite;
    p.words[3] = pan.command;
    p.length = 24;
    return true;
}

bool selectCommand(uint64_t now) {
    if (!ucsi.version || ucsi.notified) {
        ucsi.transfer = kRead;
        return true;
    }
    if (ucsi.setup) {
        if (now < ucsi.refreshAt) return false;
        writeControl(ucsi.setup);
        return true;
    }
    if (ucsi.change && ucsi.change <= ucsi.portCount) ucsi.dirty |= 1u << (ucsi.change - 1);
    for (unsigned i = 0; i < ucsi.portCount; ++i) {
        const unsigned index = (ucsi.nextPort + i) % ucsi.portCount;
        if (!(ucsi.dirty & (1u << index)) || now < ports[index].retryAt) continue;
        ucsi.dirty &= ~(1u << index);
        ucsi.nextPort = (index + 1) % ucsi.portCount;
        ucsi.servicingChange = ucsi.change == index + 1;
        ucsi.staleStatus = false;
        writeControl(statusCommand(index));
        return true;
    }
    return false;
}

bool prepareUcsi(Packet &p, uint64_t now) {
    if (ucsi.pending || now < ucsi.retryAt) return false;
    if (!ucsi.transfer && !selectCommand(now)) return false;
    p.words[0] = kUsbc;
    p.words[1] = kRequestResponse;
    p.words[2] = ucsi.transfer;
    if (ucsi.transfer == kWrite) {
        p.words[5] = ucsi.control; // CONTROL at buffer + 8, upper 32 bits zero
        p.length = ucsi.version < 0x200 ? kV1Bytes : kV2Bytes;
    } else {
        ucsi.notified = false;
        p.length = kHeader;
    }
    if (!ucsi.deadline) ucsi.deadline = after(kTimeoutMs);
    ucsi.pending = true;
    return true;
}

// Either worker can advance the protocol. Reserve each transfer under
// the lock, then release it before enqueueing. An immediate response can
// arrive even before sheng_adsp_send returns.
void drive() {
    auto *link = __atomic_load_n(&channel, __ATOMIC_ACQUIRE);
    if (!link) return;
    {
        Guard guard;
        if (sending || !up) return;
        sending = true;
    }
    for (;;) {
        Packet p = {};
        unsigned session;
        {
            Guard guard;
            const auto now = mach_absolute_time();
            if (!up || (!preparePan(p, now) && !prepareUcsi(p, now))) {
                sending = false;
                return;
            }
            session = linkGeneration;
        }
        if (!sheng_adsp_send(link, p.words, p.length)) continue;
        Guard guard;
        if (linkGeneration != session) continue;
        if (p.words[0] == kPan) {
            pan.command = 0;
            pan.retryAt = after(kPollMs);
        } else {
            ucsi.pending = false;
            ucsi.retryAt = after(kPollMs);
        }
    }
}

void linkState(void *, int online) {
    {
        Guard guard;
        ++linkGeneration;
        up = online != 0;
        forgetConnectors();
        pan = {};
    }
    if (online) drive();
}

void receive(void *, const uint8_t *data, uint32_t length) {
    if (!data || length < kHeader) return;
    const auto owner = word(data), type = word(data + 4), op = word(data + 8);
    {
        Guard guard;
        if (!up) return;
        if (owner == kUsbc) receiveUcsi(data, length, type, op);
        else if (owner == kPan) receivePan(data, length, type, op);
        else return;
    }
    drive();
}
} // namespace

extern "C" void radxa_q8b_typec_policy_start(void) {
    if (__atomic_exchange_n(&registrationClaimed, true, __ATOMIC_ACQ_REL)) return;
    IOSimpleLockInit(&lock);
    static const ShengAdspClient client = {linkState, receive};
    auto *link = sheng_adsp_channel("PMIC_RTR_ADSP_APPS", 1024, 8, 0, &client, nullptr);
    if (!link) {
        IOSimpleLockDestroy(&lock);
        __atomic_store_n(&registrationClaimed, false, __ATOMIC_RELEASE);
        return;
    }
    __atomic_store_n(&channel, link, __ATOMIC_RELEASE);
    drive();
}

extern "C" void radxa_q8b_typec_policy_poll(void) {
    if (!__atomic_load_n(&channel, __ATOMIC_ACQUIRE)) return;
    {
        Guard guard;
        if (!up || sending) return;
        const auto now = mach_absolute_time();
        for (auto &port : ports) {
            if (port.expireAt && now >= port.expireAt) port.disconnect();
        }
        if (pan.command && now >= pan.deadline) pan.command = 0;
        if (ucsi.deadline && now >= ucsi.deadline) {
            if ((ucsi.control & 0xff) == kStatus) statusFailed((ucsi.control >> 16) - 1);
            // Drain any untagged completion before issuing another command.
            // Keep VERSION so a PPM restart is still detected on this read.
            ucsi.control = 0;
            ucsi.transfer = kRead;
            ucsi.pending = false;
            ucsi.deadline = ucsi.retryAt = 0;
        }
        if (!ucsi.setup && now >= ucsi.refreshAt) {
            ucsi.dirty |= (1u << ucsi.portCount) - 1;
            ucsi.refreshAt = after(kRefreshMs);
        }
    }
    drive();
}

extern "C" bool radxa_q8b_typec_policy_online(void) {
    if (!__atomic_load_n(&channel, __ATOMIC_ACQUIRE)) return false;
    Guard guard;
    return up;
}

extern "C" bool radxa_q8b_typec_policy_get(unsigned index, RadxaQ8BTypeCState *out) {
    if (!out) return false;
    *out = {};
    if (index >= kPorts || !__atomic_load_n(&channel, __ATOMIC_ACQUIRE)) return false;
    Guard guard;
    auto &port = ports[index];
    if (port.known) *out = port.value;
    out->linkUp = up;
    out->generation = port.generation;
    if (!port.known) return false;
    port.reportedHpd = out->hpd;
    port.value.hpdIrq = false;
    port.value.hpdDropped = false;
    return true;
}
