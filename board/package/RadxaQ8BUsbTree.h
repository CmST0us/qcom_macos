// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <IOKit/IOService.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSSharedPtr.h>
#include <libkern/c++/OSUnserialize.h>

struct RadxaQ8BUsbTree {
    unsigned ports, devices, hubs, interfaces, hid, keyboards, pointers, opened, receivers;
    unsigned receiverRoles, clients, keyEvents, pointerEvents, drops;
    unsigned bluetooth, storage, media;
};

namespace RadxaQ8BUsbTreeDetail {

constexpr unsigned maxDepth = 32;
constexpr unsigned maxEntries = 1024;
constexpr unsigned maxUsagePairs = 64;
constexpr unsigned keyboard = 1;
constexpr unsigned pointer = 2;

inline uint64_t number(OSObject *object) {
    auto *value = OSDynamicCast(OSNumber, object);
    return value ? value->unsigned64BitValue() : 0;
}

inline uint64_t property(IOService *service, const char *key) {
    OSSharedPtr<OSObject> value(service->copyProperty(key), OSNoRetain);
    return number(value.get());
}

inline unsigned bootRole(IOService *interface) {
    if (property(interface, "bInterfaceClass") != 3 || property(interface, "bInterfaceSubClass") != 1)
        return 0;
    switch (property(interface, "bInterfaceProtocol")) {
        case 1: return keyboard;
        case 2: return pointer;
        default: return 0;
    }
}

inline unsigned usageRole(uint64_t page, uint64_t usage) {
    if (page != 1) return 0; // Generic Desktop
    if (usage == 6) return keyboard;
    if (usage == 1 || usage == 2) return pointer;
    return 0;
}

inline unsigned hidRoles(IOService *hid) {
    unsigned roles = usageRole(property(hid, "PrimaryUsagePage"), property(hid, "PrimaryUsage"));
    OSSharedPtr<OSObject> value(hid->copyProperty("DeviceUsagePairs"), OSNoRetain);
    auto *pairs = OSDynamicCast(OSArray, value.get());
    if (!pairs) return roles;
    for (unsigned i = 0; i < pairs->getCount() && i < maxUsagePairs; ++i) {
        auto *pair = OSDynamicCast(OSDictionary, pairs->getObject(i));
        if (!pair) continue;
        roles |= usageRole(number(pair->getObject("DeviceUsagePage")), number(pair->getObject("DeviceUsage")));
    }
    return roles;
}

// 同一接口下的多个 HID 服务和多组用途合并到该接口，退出分支时结算一次。
struct Level {
    IOService *service;
    Level *interface;
    Level *receiver;
    unsigned roles;
    unsigned openedRoles;
    bool bound;
};

// IOHIDFamily publishes aggregate queue statistics through DebugState.
// Count only delivered events from a USB HID interface on this controller.
// Do not open the device, subscribe to reports, or read event data.
inline void eventCounts(IOService *client, const Level &parent, RadxaQ8BUsbTree &tree) {
    if (!parent.interface || !parent.interface->bound ||
        !client->metaCast("IOHIDEventServiceUserClient")) return;
    unsigned role = hidRoles(parent.service);
    if (!role) role = bootRole(parent.interface->service);
    if (role != keyboard && role != pointer) return;
    OSSharedPtr<OSObject> debug(client->copyProperty("DebugState"), OSNoRetain);
    OSSharedPtr<OSSerialize> xml(OSSerialize::withCapacity(1024), OSNoRetain);
    if (!debug || !xml || !debug->serialize(xml.get()) || xml->getLength() > 4096) return;
    OSSharedPtr<OSObject> object(OSUnserializeXML(xml->text(), xml->getLength()), OSNoRetain);
    auto *stats = OSDynamicCast(OSDictionary, object.get());
    if (!stats) return;
    unsigned queued = unsigned(number(stats->getObject("EnqueueEventCount")));
    unsigned dropped = unsigned(number(stats->getObject("DroppedEventCount")));
    ++tree.clients;
    tree.drops += dropped;
    if (queued > dropped) {
        if (role == keyboard) tree.keyEvents += queued - dropped;
        else tree.pointerEvents += queued - dropped;
    }
}

inline void observe(Level &level, RadxaQ8BUsbTree &tree) {
    IOService *service = level.service;
    if (service->metaCast("AppleUSBHostPort")) {
        ++tree.ports;
        level.interface = nullptr;
        level.receiver = nullptr;
    } else if (service->metaCast("IOUSBHostDevice")) {
        ++tree.devices;
        level.interface = nullptr;
        level.receiver = nullptr;
        if (property(service, "bDeviceClass") == 9) ++tree.hubs;
        if (((property(service, "idVendor") == 0x0e8d && property(service, "idProduct") == 0x7925) ||
             (property(service, "idVendor") == 0x8087 && property(service, "idProduct") == 0x0032)) &&
            (property(service, "locationID") & 0xffffff) == 0x320000) ++tree.bluetooth;
        if (property(service, "idVendor") == 0x1915 && property(service, "idProduct") == 0x1025) {
            ++tree.receivers;
            level.receiver = &level;
        }
    } else if (service->metaCast("IOUSBHostInterface")) {
        ++tree.interfaces;
        tree.storage += property(service, "bInterfaceClass") == 8;
        level.interface = &level;
    } else if (service->metaCast("IOMedia")) {
        tree.media += property(service, "Size") != 0;
    } else if (service->metaCast("IOHIDDevice") && (service->getState() & kIOServiceRegisteredState)) {
        // IOUSBHostHIDDevice 也走 IOHIDDevice 基类匹配，排除仅 attach 的探测阶段。
        ++tree.hid;
        Level &owner = level.interface ? *level.interface : level;
        owner.bound = true;
        owner.roles |= hidRoles(service);
    }
}

inline void countBinding(const Level &level, RadxaQ8BUsbTree &tree) {
    if (level.receiver == &level && level.openedRoles == (keyboard | pointer))
        ++tree.receiverRoles;
    if (!level.bound) return;
    unsigned roles = level.roles;
    if (level.interface == &level) {
        if (!roles) roles = bootRole(level.service);
        if (roles && level.service->isOpen()) {
            ++tree.opened;
            if (level.receiver) level.receiver->openedRoles |= roles;
        }
    }
    if (roles & keyboard) ++tree.keyboards;
    if (roles & pointer) ++tree.pointers;
}

inline bool scan(IOService *host, RadxaQ8BUsbTree &tree) {
    OSSharedPtr<IORegistryIterator> iter(IORegistryIterator::iterateOver(host, gIOServicePlane), OSNoRetain);
    OSSharedPtr<OSSet> seen(OSSet::withCapacity(32), OSNoRetain);
    if (!iter || !seen || !seen->setObject(host)) return false;

    // 手动进入子树以便整枝跳过 user client。迭代器和 seen 在本轮持有节点引用。
    Level path[maxDepth + 1] = {};
    path[0].service = host;
    unsigned depth = 0;
    unsigned entries = 0;
    for (;;) {
        IORegistryEntry *entry = iter->getNextObject();
        if (!entry) {
            if (!iter->isValid() || path[depth].service->isInactive()) return false;
            countBinding(path[depth], tree);
            if (!depth) return true;
            iter->exitEntry();
            --depth;
            continue;
        }

        if (++entries > maxEntries) return false;
        auto *service = OSDynamicCast(IOService, entry);
        if (!service || service->isInactive() || seen->containsObject(service)) continue;
        if (service->metaCast("IOUserClient")) {
            eventCounts(service, path[depth], tree);
            continue;
        }
        if (depth == maxDepth || !seen->setObject(service)) return false;
        path[depth + 1] = {service, path[depth].interface, path[depth].receiver, 0, 0, false};
        ++depth;
        observe(path[depth], tree);
        iter->enterEntry();
    }
}

} // namespace RadxaQ8BUsbTreeDetail

// 调用线程在本次扫描期间持有 host。热插拔使迭代失效时从空快照重试一次。
inline RadxaQ8BUsbTree radxaQ8BUsbScan(IOService *host) {
    if (!host || host->isInactive() || host->metaCast("IOUserClient")) return {};
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        RadxaQ8BUsbTree tree = {};
        if (RadxaQ8BUsbTreeDetail::scan(host, tree)) return tree;
    }
    return {};
}
