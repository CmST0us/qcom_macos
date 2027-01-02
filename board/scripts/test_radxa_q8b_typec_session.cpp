// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/RadxaQ8BTypeCSession.h"
#include "../package/RadxaQ8BUsbPorts.h"
#include <cassert>
#include <cstdio>
#include <string>

using Session = RadxaQ8BTypeCSession;

struct Connector {
    std::string events;
    int phyResult = 0, usbResult = 0, dpResult = 0;
    bool failStop = false, pendingHalt = false;
    int route(bool flip, unsigned lanes) {
        events += flip ? "CC2" : "CC1";
        events += std::to_string(lanes);
        return phyResult;
    }
    int isolate() {
        events += "isolate";
        return 0;
    }
    int attach(Session::Role role) {
        events += role == Session::Host ? "host" : "device";
        return usbResult;
    }
    int detach() {
        events += "detach";
        pendingHalt = failStop;
        return failStop ? -1 : 0;
    }
    void audio(bool active) { events += active ? "sound" : "mute"; }
    int display(bool, unsigned lanes, bool irq) {
        events += !lanes ? "blank" : irq ? "irq" : "train";
        return dpResult;
    }
    void expect(const char *order) {
        if (events != order) std::fprintf(stderr, "%s != %s\n", events.c_str(), order);
        assert(events == order);
        events.clear();
    }
};

static void controllers() {
    static_assert(radxaUsbMp.bus == 0 && radxaUsbMp.irq == 165 && radxaUsbMp.sid == 0x800);
    static_assert(radxaUsbC[0].index() == 0 && radxaUsbC[0].irq == 835 && radxaUsbC[0].sid == 0x820);
    static_assert(radxaUsbC[1].index() == 1 && radxaUsbC[1].irq == 842 && radxaUsbC[1].sid == 0x860);
    RadxaQ8BXhciLayout mp, primary, secondary;
    assert(mp.decode(0x1100020, 0x06000340, 0x1000));
    assert(primary.decode(0x1100040, 0x02000120, 0x820));
    assert(secondary.decode(0x1100020, 0x02000210, 0x900));
    assert(mp.sourceMask() == 7 && mp.portOffset(5) == 0x470);
    assert(primary.sourceMask() == 1 && primary.portOffset(1) == 0x450);
    assert(secondary.sourceMask() == 3 && secondary.interrupter(1) == 0x940);
    assert(!secondary.decode(0x1100020, 0x02000210, 0xffffffe0));
    assert(!secondary.decode(0, 0x02000120, 0x1000));
    assert(!secondary.decode(0x20, 0x00000120, 0x1000));
    assert(!secondary.decode(0x20, 0x02000020, 0x1000));
    assert(!secondary.decode(0x20, 0x02000120, 0x400));
}

static void dock() {
    Session left, right;
    Connector a, b;
    RadxaQ8BTypeCState s = {};
    s.connected = true;
    assert(left.apply(a, s)); // charger
    a.expect("");
    s.dataRoleKnown = s.usbData = s.host = true;
    // A powered dock can supply power to the board while presenting a hub.
    s.source = false;
    s.dpLanes = 2;
    s.hpd = true;
    assert(left.apply(a, s));
    a.expect("CC12hosttrainsound");
    s.flipped = true;
    s.dpLanes = 4;
    s.usbData = false;
    assert(right.apply(b, s));
    b.expect("CC24trainsound");
    s.usbData = true;
    assert(right.apply(b, s));
    b.expect("host"); // USB2 alongside the four-lane DP link
    s.hpdIrq = true;
    assert(right.apply(b, s));
    b.expect("muteirqsound");
    s.hpdIrq = false;
    s.hpdDropped = true;
    assert(right.apply(b, s));
    b.expect("muteblanktrainsound");
    s.hpdDropped = false;
    s.hpd = false;
    assert(right.apply(b, s));
    b.expect("muteblank");
    assert(right.role == Session::Host && !right.video);
    s.hpd = true;
    s.dpLanes = 2;
    assert(right.apply(b, s));
    b.expect("detachisolateCC22hosttrainsound");
    ++s.generation;
    assert(right.apply(b, s));
    b.expect("muteblankdetachisolateCC22hosttrainsound");
    s.flipped = false;
    assert(right.apply(b, s));
    b.expect("muteblankdetachisolateCC12hosttrainsound");
    s.host = false;
    s.source = true;
    assert(right.apply(b, s));
    b.expect("detachdevice");
    assert(right.apply(b, {}));
    b.expect("muteblankdetachisolate");
    assert(left.video && left.role == Session::Host && left.lanes == 2);
    a.expect("");
}

static void recovery() {
    Connector c;
    Session session;
    RadxaQ8BTypeCState s = {};
    s.connected = s.dataRoleKnown = s.usbData = s.host = s.hpd = true;
    s.dpLanes = 2;
    c.phyResult = -1;
    assert(!session.apply(c, s));
    c.expect("CC12");
    c.phyResult = 1;
    c.usbResult = -1;
    assert(!session.apply(c, s));
    c.expect("CC12hosttrainsound");
    assert(session.video && session.role == Session::None);
    c.usbResult = 0;
    assert(session.apply(c, s));
    c.expect("host");
    // Stop has already started when the data role flips back. Finish it
    // and create a fresh host without interrupting the DP link.
    s.host = false;
    c.failStop = true;
    assert(!session.apply(c, s));
    c.expect("detach");
    s.host = true;
    c.failStop = false;
    assert(session.apply(c, s));
    c.expect("detachhost");
    assert(session.video && session.role == Session::Host && !c.pendingHalt);
    c.dpResult = -1;
    assert(!session.apply(c, {}));
    c.expect("muteblank");
    assert(session.displayOwned && session.routed);
    c.dpResult = 0;
    c.failStop = true;
    assert(!session.apply(c, {}));
    c.expect("muteblankdetach");
    c.failStop = false;
    assert(session.apply(c, {}));
    c.expect("detachisolate");
    assert(!session.displayOwned && !session.routed);
    c.dpResult = -1;
    assert(!session.apply(c, s));
    c.expect("CC12hosttrain");
    c.dpResult = 0;
    assert(session.apply(c, s));
    c.expect("muteblanktrainsound");
}

int main() {
    controllers();
    dock();
    recovery();
    std::puts("PASS: RadxaQ8B USB-C roles, dock, DP hotplug, clocks and bus isolation");
}
