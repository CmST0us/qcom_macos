// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host peer for the actual worker entry points and controller callbacks.
#include <cassert>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include "../package/RadxaQ8BUsbDevice.h"
#include "../package/RadxaQ8BUsbPorts.h"

using IOReturn = int;
using OSReturn = int;
using IOLock = std::mutex;
constexpr int kOSReturnSuccess = 0, kIOReturnSuccess = 0, kIOReturnOffline = 1;
constexpr int kIOReturnBusy = 2, kIOReturnNotPermitted = 3, kIOReturnNotReady = 4;
constexpr int kIOInterruptTypeLevel = 1, kIOMapInhibitCache = 2, kIOServiceSynchronous = 4;
static IOLock *IOLockAlloc() { return new IOLock; }
static void IOLockFree(IOLock *lock) { delete lock; }
static void IOLockLock(IOLock *lock) { lock->lock(); }
static void IOLockUnlock(IOLock *lock) { lock->unlock(); }
static void IOSleep(unsigned) {}
static void IOLog(const char *, ...) {}
#define OSDynamicCast(type, value) dynamic_cast<type *>(value)
#define OSTypeAlloc(type) new type
#define OSSafeReleaseNULL(value) do { if (value) (value)->release(); (value) = nullptr; } while (0)
#define OSDeclareDefaultStructors(type)
#define OSDefineMetaClassAndStructors(type, parent)

struct OSObject {
    virtual ~OSObject() = default;
    virtual void release() const {}
};
struct OSString : OSObject {
    std::string text;
    explicit OSString(const char *value) : text(value) {}
    bool isEqualTo(const char *other) const { return text == other; }
};
struct OSData : OSObject {
    std::vector<uint8_t> data;
    explicit OSData(uint32_t word) : data(sizeof word) { memcpy(data.data(), &word, sizeof word); }
    explicit OSData(const char *str) : data(str, str + strlen(str) + 1) {}
    const void *getBytesNoCopy() const { return data.data(); }
    unsigned getLength() const { return unsigned(data.size()); }
    bool isEqualTo(OSString *s) const { return s->isEqualTo(reinterpret_cast<const char *>(data.data())); }
};
struct OSNumber : OSObject {
    uint64_t value;
    explicit OSNumber(uint64_t n) : value(n) {}
    uint64_t unsigned64BitValue() const { return value; }
};
struct OSArray : OSObject {
    std::vector<OSObject *> objects;
    explicit OSArray(OSObject *object) : objects{object} {}
    unsigned getCount() const { return unsigned(objects.size()); }
    OSObject *getObject(unsigned i) const { return objects.at(i); }
};
struct OSDictionary : OSObject {
    std::map<std::string, OSObject *> items;
    OSObject *getObject(const char *key) const {
        auto entry = items.find(key);
        return entry == items.end() ? nullptr : entry->second;
    }
};
struct OSSymbol : OSObject {
    static const OSSymbol *withCString(const char *s) {
        assert(strcmp(s, "AppleUSBXDCI") == 0);
        static OSSymbol symbol;
        return &symbol;
    }
};

static unsigned loads, classes, frees, terminations;
static bool failLoad, failStart, rejectTerminate, deferDetach, holdPower;
static struct { const char *name; } g_kernel_kmod_info{"kernel"};
static int OSKextLoadKextWithIdentifier(const char *name) {
    assert(strcmp(name, "com.apple.driver.AppleUSBXDCI") == 0);
    ++loads;
    return failLoad ? 1 : 0;
}
static void radxa_q8b_usb_device_static_init() { ++classes; }
struct OSMetaClass {
    static const OSMetaClass *getMetaClassWithName(const OSSymbol *);
    static void *preModLoad(const char *) { return &classes; }
    static int postModLoad(void *handle) { return handle == &classes && classes == 1 ? 0 : 1; }
    unsigned getClassSize() const;
};

struct IOMemoryMap {
    uint32_t words[kRadxaQ8BUsbDeviceSize / 4] = {};
    unsigned length = sizeof words, references = 0;
    uint32_t base;
    explicit IOMemoryMap(unsigned index) : base(radxaUsbC[index].core + kRadxaQ8BUsbDeviceOffset) {
        words[0x120 / 4] = 0x33310000;
        words[0x110 / 4] = (21u << 19) | (2u << 12);
        words[0x140 / 4] = (64u << 8) | 2;
        words[0x144 / 4] = 1u << 15;
        words[0x14c / 4] = (8u << 18) | (16u << 12) | 6;
        words[0x15c / 4] = 2048u << 16;
        words[0x70c / 4] = 1u << 22;
        words[0x10c / 4] = (1u << 26) | 0x40;
        words[0x700 / 4] = 0x100;
    }
    uint32_t getPhysicalAddress() const { return base; }
    uintptr_t getVirtualAddress() { return reinterpret_cast<uintptr_t>(words); }
    unsigned getLength() const { return length; }
};

class IOService : public OSObject {
public:
    OSDictionary properties;
    IOMemoryMap *mapping = nullptr;
    IOService *provider = nullptr;
    int interrupt = kIOInterruptTypeLevel;
    bool inactive = false;
    unsigned power = 0;
    OSObject *getProperty(const char *name) const { return properties.getObject(name); }
    OSObject *copyProperty(const char *name) const { return getProperty(name); }
    bool setProperty(const char *name, char *value, unsigned bytes) {
        return strcmp(name, "configuration-string") == 0 && bytes == sizeof("standardBringup") &&
               strcmp(value, "standardBringup") == 0;
    }
    bool setProperty(const char *name, bool value) {
        return value && (!strcmp(name, "u1-init-disable") || !strcmp(name, "u2-init-disable"));
    }
    int getInterruptType(int source, int *type) { assert(source == 0); *type = interrupt; return 0; }
    IOMemoryMap *mapDeviceMemoryWithIndex(unsigned i, int flags) {
        assert(i == 0 && flags == kIOMapInhibitCache);
        if (mapping) ++mapping->references;
        return mapping;
    }
    bool init() { return true; }
    bool attach(IOService *parent) { provider = parent; return true; }
    IOService *getProvider() const { return provider; }
    void detach(IOService *parent) { assert(provider == parent); provider = nullptr; }
    bool isInactive() const { return inactive; }
    unsigned getPowerState() const { return power; }
    int changePowerStateWithOverrideTo(unsigned state, unsigned) {
        assert(state == 0);
        if (!holdPower) power = state;
        return 0;
    }
    bool terminate(int flags) {
        assert(flags == kIOServiceSynchronous && !inactive);
        ++terminations;
        if (rejectTerminate) return false;
        inactive = true;
        if (!deferDetach) detach(provider);
        return true;
    }
    void release() const override { assert(!provider); delete this; }
};

struct AppleUSBXDCI : IOService {
    static inline OSMetaClass gMetaClass;
    IOMemoryMap *xdciMap = nullptr;
    volatile uint32_t *xdciRegisters = nullptr;
    unsigned xdciInterrupters = 0, xdciPowerDownScale = 0, xdciNumP = 0, xdciMaxSpeed = 0;
    int resetResult = 0;
    ~AppleUSBXDCI() override {
        if (xdciMap) --xdciMap->references;
        ++frees;
    }
    virtual bool start(IOService *parent) {
        assert(provider == parent && xdciMap && xdciRegisters);
        XDCI_PARAMETERS();
        return !failStart;
    }
    virtual bool XDCI_KEEP_CONFIGURATIONS() = 0;
    virtual bool XDCI_TRANSPORT_ACTIVE() = 0;
    virtual uint32_t XDCI_DESIRED_POWER() { return 4; }
    virtual IOReturn XDCI_POWER_ON() = 0;
    virtual IOReturn XDCI_POWER_OFF() = 0;
    virtual void XDCI_PARAMETERS() = 0;
    virtual IOReturn XDCI_CONTROLLER_RESET() { return resetResult; }
    uint32_t XDCI_PERIODIC_ACTIVE() { return 1; }
    virtual uint32_t XDCI_PERIODIC_USAGE() = 0;
    virtual void XDCI_PERIODIC_SET(uint32_t) = 0;
};
unsigned OSMetaClass::getClassSize() const { return sizeof(AppleUSBXDCI); }
const OSMetaClass *OSMetaClass::getMetaClassWithName(const OSSymbol *) { return &AppleUSBXDCI::gMetaClass; }

#define RADXA_Q8B_USB_DEVICE_TEST
#include "../package/RadxaQ8BUsbDevice.cpp"

struct Provider : IOService {
    IOMemoryMap window;
    OSData vendor, product, manufacturer{"Host fixture"}, model{"USB fixture"};
    OSString speed{"high-speed"};
    explicit Provider(unsigned i) : window(i), vendor(window.length), product(i + 1) {
        mapping = &window;
        properties.items = {{"vendor-id", &vendor}, {"product-id", &product},
                            {"manufacturer-string", &manufacturer}, {"product-string", &model}};
    }
};

int main() {
    Provider first(0), second(1);
    auto start = [&] { return radxa_q8b_usb_device_start(&first, 0); };
    assert(!start());
    failLoad = true;
    assert(!radxa_q8b_usb_device_init());
    failLoad = false;
    assert(radxa_q8b_usb_device_init() && radxa_q8b_usb_device_init() && loads == 2 && classes == 1);
    assert(!radxa_q8b_usb_device_start(nullptr, 0) && !radxa_q8b_usb_device_start(&first, 2));
    assert(!radxa_q8b_usb_device_start(&first, 1));
    assert(!radxa_q8b_usb_device_stop(nullptr) && !radxa_q8b_usb_device_stop(&first));
    first.interrupt = 0;
    assert(!start());
    first.interrupt = 1;
    --first.window.length;
    assert(!start());
    ++first.window.length;
    first.properties.items.erase("vendor-id");
    assert(!start());
    first.properties.items["vendor-id"] = &first.vendor;
    first.model.data.pop_back();
    assert(!start());
    first.model.data.push_back(0);
    auto *regs = first.window.words;
    regs[0x140 / 4] ^= 3;
    assert(!start());
    regs[0x140 / 4] ^= 3;
    regs[0x110 / 4] ^= 0x3000;
    assert(!start());
    regs[0x110 / 4] ^= 0x3000;
    failStart = true;
    assert(!start() && !first.window.references);
    failStart = false;
    auto *a = static_cast<AppleUSBXDCI *>(start());
    second.properties.items["maximum-speed"] = &second.speed;
    auto *b = static_cast<AppleUSBXDCI *>(radxa_q8b_usb_device_start(&second, 1));
    assert(a && b && a != b && !start());
    assert(a->xdciInterrupters == 1 && a->xdciNumP == 15 && a->xdciPowerDownScale == 21);
    assert(a->xdciMaxSpeed == 4 && b->xdciMaxSpeed == 2);
    assert(a->XDCI_POWER_ON() == kIOReturnNotPermitted);
    OSString function("AppleUSBMux"), company("Host fixture"), model("USB fixture");
    OSArray interfaces(&function);
    OSDictionary config, description;
    config.items["Interfaces"] = &interfaces;
    OSArray configs(&config);
    OSNumber vid(first.window.length), pid(first.product.data.front());
    description.items = {{"ConfigurationDescriptors", &configs}, {"vendorID", &vid},
                         {"productID", &pid}, {"manufacturerString", &company}, {"productString", &model}};
    a->properties.items["DeviceDescription"] = &description;
    assert(a->XDCI_POWER_ON() == 0 && a->XDCI_DESIRED_POWER() == 4);
    ++pid.value;
    assert(a->XDCI_POWER_ON() == kIOReturnNotPermitted);
    --pid.value;
    interfaces.objects.push_back(&function);
    assert(a->XDCI_POWER_ON() == kIOReturnNotPermitted);
    interfaces.objects.pop_back();
    a->resetResult = 7;
    assert(a->XDCI_CONTROLLER_RESET() == 7 && regs[0x700 / 4] == 0x100);
    a->resetResult = 0;
    assert(!a->XDCI_CONTROLLER_RESET() && !b->XDCI_CONTROLLER_RESET());
    assert(regs[0x700 / 4] == 0x105 && second.window.words[0x700 / 4] == 0x100);
    assert(regs[0x10c / 4] == 0x40 && regs[0x110 / 4] == ((21u << 19) | 0x2000));
    assert(!a->XDCI_KEEP_CONFIGURATIONS() && a->XDCI_PERIODIC_USAGE() == 1);

    const unsigned before = frees;
    a->power = 4;
    holdPower = true;
    assert(!radxa_q8b_usb_device_stop(a) && !terminations && frees == before);
    assert(!a->XDCI_TRANSPORT_ACTIVE() && !a->XDCI_DESIRED_POWER() && b->XDCI_TRANSPORT_ACTIVE());
    holdPower = false;
    regs[0x704 / 4] = 1u << 31;
    assert(!radxa_q8b_usb_device_stop(a) && !terminations);
    regs[0x704 / 4] = 0;
    regs[0x70c / 4] = 0;
    assert(!radxa_q8b_usb_device_stop(a) && !terminations);
    regs[0x70c / 4] = 1u << 22;
    rejectTerminate = true;
    assert(!radxa_q8b_usb_device_stop(a) && terminations == 1 && !start());
    rejectTerminate = false;
    deferDetach = true;
    assert(!radxa_q8b_usb_device_stop(a) && terminations == 2 && frees == before);
    assert(!radxa_q8b_usb_device_stop(a) && terminations == 2 && first.window.references == 1);
    a->detach(&first);
    deferDetach = false;
    assert(radxa_q8b_usb_device_stop(a) && frees == before + 1 && !first.window.references);
    assert(radxa_q8b_usb_device_stop(b) && !second.window.references);
    assert(radxa_q8b_usb_device_stop(start()) && !first.window.references);
}
