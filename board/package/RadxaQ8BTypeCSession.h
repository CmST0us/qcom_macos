// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apply one connector snapshot in sleepable context. Power direction never
// selects the USB role. AUX can be live even with no USB partner.
#pragma once
#include "RadxaQ8BTypeCPolicy.h"

struct RadxaQ8BTypeCSession {
    enum Role : unsigned { None, Host, Device };

    Role role = None;
    unsigned lanes = 0, generation = 0;
    bool flipped = false, routed = false, video = false, displayOwned = false;
    int phy = 0, usb = 0, dp = 0;

    static Role dataRole(const RadxaQ8BTypeCState &s) {
        if (!s.connected || !s.dataRoleKnown || !s.usbData) return None;
        return s.host ? Host : Device;
    }

    template <typename Port>
    bool apply(Port &port, const RadxaQ8BTypeCState &s) {
        const Role wanted = dataRole(s);
        const unsigned allocation = s.connected ? s.dpLanes : 0;
        const bool needed = wanted != None || allocation;
        const bool remux = routed && (!needed || flipped != s.flipped || lanes != allocation ||
                                      generation != s.generation);
        const bool display = allocation && s.hpd;
        if (displayOwned && (remux || !display || s.hpdDropped || !video)) {
            port.audio(false);
            video = false;
            dp = port.display(flipped, 0, false);
            if (dp) return false; // LINK and its scanout still own the PHY.
            displayOwned = false;
        }
        // Once termination starts the previous child cannot be reused, even
        // if the partner switches back to its old role before the next poll.
        if (port.pendingHalt || (role != None && (remux || wanted != role))) {
            usb = port.detach();
            if (usb) return false;
            role = None;
        }
        if (remux) {
            phy = port.isolate();
            if (phy) return false;
            routed = false;
            lanes = 0;
        }
        if (!needed) {
            usb = dp = phy = 0;
            return true;
        }
        if (!routed) {
            phy = port.route(s.flipped, allocation);
            if (phy < 0) return false;
            routed = true;
            generation = s.generation;
            lanes = allocation;
            flipped = s.flipped;
        }
        if (wanted != role) {
            usb = port.attach(wanted);
            if (!usb) role = wanted;
        } else {
            usb = 0;
        }
        // Keep a working hub during HPD changes, and a working display on
        // xHCI start failure. IRQ_HPD may trigger link training in place.
        if (display && (!video || s.hpdIrq)) {
            if (video) port.audio(false);
            displayOwned = true;
            dp = port.display(flipped, lanes, s.hpdIrq);
            video = !dp;
            if (video) port.audio(true);
        }
        return !usb && !dp;
    }
};
