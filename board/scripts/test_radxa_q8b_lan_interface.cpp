// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the production controller against a small, synchronous IOKit model.
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using UInt32 = uint32_t;
using UInt64 = uint64_t;
using IOMediumType = unsigned;
using IOOptionBits = uint32_t;
using IOReturn = int;
constexpr int kIOReturnSuccess = 0, kIOReturnError = -1, kIOReturnBadArgument = -2;
constexpr int kOSReturnSuccess = 0, MBUF_DONTWAIT = 1;
constexpr unsigned kIONetworkFeatureNoBSDWait = 1, kIONetworkLinkValid = 1, kIONetworkLinkActive = 2;
constexpr unsigned kIONetworkInterfaceRegisteredState = 1, kIONetworkInterfaceDisabledState = 4;
constexpr unsigned kIOMediumOptionFullDuplex = 1u << 16, kIOMediumEthernetAuto = 0;
constexpr unsigned kIOMediumEthernet10BaseT = 10, kIOMediumEthernet100BaseTX = 100;
constexpr unsigned kIOMediumEthernet1000BaseT = 1000, kIOMediumEthernet2500BaseT = 2500;
constexpr auto kIOPrimaryInterface = "IOPrimaryInterface";
constexpr auto kIOBuiltin = "IOBuiltin";

namespace model {
bool familyReady, failPost, failLink, failCopy, failAlloc;
unsigned constructors, pre, post;
std::atomic<unsigned> objects{0}, packets{0};
thread_local bool spinning;
using Hook = void (*)();
thread_local Hook onLink, onCopyIn, onCopyOut;
void fire(Hook &hook)
{
    assert(!spinning);
    if (hook) std::exchange(hook, nullptr)();
}
} // namespace model

using IOLock = std::mutex;
using IOSimpleLock = std::mutex;
static IOLock *IOLockAlloc() { return new IOLock; }
static void IOLockFree(IOLock *lock) { delete lock; }
static void IOLockLock(IOLock *lock) { lock->lock(); }
static void IOLockUnlock(IOLock *lock) { lock->unlock(); }
static void IOSimpleLockInit(IOSimpleLock *) {}
static void IOSimpleLockLock(IOSimpleLock *lock)
{
    assert(!model::spinning);
    lock->lock();
    model::spinning = true;
}
static void IOSimpleLockUnlock(IOSimpleLock *lock)
{
    assert(model::spinning);
    model::spinning = false;
    lock->unlock();
}

struct Packet {
    explicit Packet(size_t size) : bytes(size) { ++model::packets; }
    ~Packet() { --model::packets; }
    std::vector<uint8_t> bytes;
    Packet *next = nullptr;
};
using mbuf_t = Packet *;
static size_t mbuf_pkthdr_len(mbuf_t m) { return m->bytes.size(); }
static mbuf_t mbuf_nextpkt(mbuf_t m) { return m->next; }
static void mbuf_setnextpkt(mbuf_t m, mbuf_t next) { m->next = next; }
static void mbuf_freem(mbuf_t m)
{
    assert(!model::spinning && !m->next);
    delete m;
}
static void mbuf_freem_list(mbuf_t m)
{
    while (m) {
        auto *next = std::exchange(m->next, nullptr);
        mbuf_freem(m);
        m = next;
    }
}
static int mbuf_copydata(mbuf_t m, size_t offset, size_t n, void *out)
{
    model::fire(model::onCopyOut);
    assert(!offset && n == m->bytes.size());
    if (model::failCopy) return EIO;
    memcpy(out, m->bytes.data(), n);
    return 0;
}
static int mbuf_copyback(mbuf_t m, size_t offset, size_t n, const void *in, int flags)
{
    model::fire(model::onCopyIn);
    assert(!offset && n == m->bytes.size() && flags == MBUF_DONTWAIT);
    if (model::failCopy) return EIO;
    memcpy(m->bytes.data(), in, n);
    return 0;
}

struct Object {
    std::atomic<unsigned> refs{1};
    Object() { ++model::objects; }
    virtual ~Object() { --model::objects; }
    void retain() { ++refs; }
    void release()
    {
        assert(!model::spinning);
        if (!--refs) delete this;
    }
};
#define OSSafeReleaseNULL(obj) do { if (obj) std::exchange(obj, nullptr)->release(); } while (0)
#define OSDeclareDefaultStructors(cls)
#define OSDefineMetaClassAndStructors(cls, base)
#define OSTypeAlloc(cls) new cls
#define IOLog(...) ((void)0)
static struct { const char *name; } g_kernel_kmod_info{"kernel"};
struct OSMetaClass {
    static void *preModLoad(const char *) { ++model::pre; return &model::pre; }
    static int postModLoad(void *handle)
    {
        assert(handle == &model::pre && model::constructors == 1);
        ++model::post;
        return model::failPost ? -1 : kOSReturnSuccess;
    }
};
static void radxa_q8b_lan_static_init()
{
    assert(model::pre == 1 && !model::post);
    ++model::constructors;
}

struct OSDictionary : Object {
    std::vector<Object *> entries;
    static OSDictionary *withCapacity(unsigned) { return new OSDictionary; }
    ~OSDictionary() override { for (auto *entry : entries) entry->release(); }
};
struct IONetworkMedium : Object {
    unsigned type;
    UInt64 rate;
    static IONetworkMedium *medium(unsigned type, UInt64 rate, unsigned, unsigned)
    {
        auto *medium = new IONetworkMedium;
        medium->type = type;
        medium->rate = rate;
        return medium;
    }
    static bool addMedium(OSDictionary *dict, IONetworkMedium *medium)
    {
        medium->retain();
        dict->entries.push_back(medium);
        return true;
    }
};
static bool qcom_macos_load_network_family() { return model::familyReady; }
struct IOService : Object {
    std::string tag, location;
    bool primary = false, builtin = false, registered = false;
    static IOService *getResourceService() { static IOService provider; return &provider; }
    bool init(void *) { return true; }
    bool attach(IOService *) { retain(); return true; }
    void detach(IOService *) { release(); }
    void registerService() { assert(!model::spinning); registered = true; }
    void setLocation(const char *value) { location = value; }
    bool setProperty(const char *name, const char *value)
    {
        assert(!strcmp(name, "QcomMacosTransport"));
        tag = value;
        return true;
    }
    bool setProperty(const char *name, bool value)
    {
        if (!strcmp(name, kIOBuiltin)) builtin = value;
        else { assert(!strcmp(name, kIOPrimaryInterface)); primary = value; }
        return true;
    }
    virtual bool start(IOService *) { return true; }
    virtual void stop(IOService *) {}
};
struct IOEthernetAddress { uint8_t bytes[6]; };
struct IONetworkInterface : IOService {
    unsigned state = kIONetworkInterfaceRegisteredState, delivered = 1;
    unsigned unit = 0;
    std::vector<uint8_t> last;
    bool init(void *) { return true; }
    unsigned getUnitNumber() const { return unit; }
    unsigned getInterfaceState() const { return state; }
    virtual IOReturn attachToDataLinkLayer(IOOptionBits, void *) { return kIOReturnSuccess; }
    unsigned inputPacket(mbuf_t m, unsigned n)
    {
        assert(!model::spinning && n == m->bytes.size());
        last = m->bytes;
        mbuf_freem(m);
        return delivered;
    }
};
struct IOEthernetInterface : IONetworkInterface {};
struct IOEthernetController : IOService {
    OSDictionary *dict = nullptr;
    IONetworkInterface *nic = nullptr;
    UInt64 rate = 0;
    unsigned notifications = 0;
    ~IOEthernetController() override { assert(!nic); OSSafeReleaseNULL(dict); }
    bool publishMediumDictionary(OSDictionary *media)
    {
        media->retain();
        dict = media;
        return true;
    }
    bool setSelectedMedium(const IONetworkMedium *medium)
    {
        return medium->type == kIOMediumEthernetAuto && medium->rate == 2500000000ULL;
    }
    virtual IONetworkInterface *createInterface() { return new IONetworkInterface; }
    bool attachInterface(IONetworkInterface **out, bool startMatching)
    {
        assert(!startMatching);
        *out = nic = createInterface();
        return nic != nullptr;
    }
    void detachInterface(IONetworkInterface *target) { assert(target == nic); nic = nullptr; }
    bool setLinkStatus(UInt32 bits, const IONetworkMedium *medium, UInt64 speed)
    {
        assert(bits == (kIONetworkLinkValid | (speed ? kIONetworkLinkActive : 0)));
        if (speed) {
            assert(medium && medium->rate == speed);
            assert(medium->type == (kIOMediumOptionFullDuplex | (speed / 1000000)));
        } else assert(!medium);
        ++notifications;
        model::fire(model::onLink);
        if (model::failLink) return false;
        rate = speed;
        return true;
    }
    void freePacket(mbuf_t packet) { mbuf_freem(packet); }
    mbuf_t allocatePacketNoWait(unsigned n) { return model::failAlloc ? nullptr : new Packet(n); }
    virtual UInt32 getFeatures() const = 0;
    virtual UInt32 getDebuggerLinkStatus() = 0;
    virtual IOReturn getHardwareAddress(IOEthernetAddress *) = 0;
    virtual IOReturn enable(IONetworkInterface *) = 0;
    virtual IOReturn disable(IONetworkInterface *) = 0;
    virtual IOReturn setPromiscuousMode(bool) = 0;
    virtual IOReturn setMulticastMode(bool) = 0;
    virtual IOReturn setMulticastList(IOEthernetAddress *, UInt32) = 0;
    virtual UInt32 outputPacket(mbuf_t, void *) = 0;
};

#define RADXA_Q8B_LAN_INTERFACE_TEST
#include "../package/RadxaQ8BLanInterface.cpp"

namespace {
constexpr uint8_t mac[2][6] = {{2, 1, 2, 3, 4, 5}, {2, 1, 2, 3, 4, 6}};

void removePort(unsigned index)
{
    auto *device = ports[index].device;
    device->stop(IOService::getResourceService());
    device->detach(IOService::getResourceService());
    assert(!ports[index].device);
}

void publication()
{
    constexpr uint8_t zero[6] = {}, group[6] = {1, 2, 3, 4, 5, 6};
    assert(!radxa_q8b_lan_publish(2, mac[0]) && !radxa_q8b_lan_publish(0, nullptr));
    assert(!radxa_q8b_lan_publish(1, zero) && !radxa_q8b_lan_publish(0, group));
    assert(!radxa_q8b_lan_link(0, 1000) && !radxa_q8b_lan_publish(1, mac[1]));
    assert(!radxa_q8b_lan_publish(0, mac[0]) && !model::pre);
    model::familyReady = true;
    std::thread first([] { assert(radxa_q8b_lan_publish(0, mac[0])); });
    std::thread second([] { assert(radxa_q8b_lan_publish(1, mac[1])); });
    first.join();
    second.join();
    assert(ports[0].device != ports[1].device && model::constructors == 1 && model::post == 1);
    for (unsigned i = 0; i < 2; ++i) {
        auto *device = ports[i].device;
        assert(radxa_q8b_lan_publish(i, mac[i]) && !radxa_q8b_lan_publish(i, mac[1 - i]));
        assert(device == ports[i].device && device->registered && device->builtin && !device->rate);
        assert(device->tag == (i ? "TC9563-1" : "TC9563-0") && device->location == (i ? "1" : "0"));
        assert(device->nic->registered && device->nic->builtin && device->nic->tag == device->tag);
        device->nic->unit = i;
        assert(device->nic->attachToDataLinkLayer(0, nullptr) == kIOReturnSuccess);
        assert(device->nic->primary == (i == 0));
        IOEthernetAddress address;
        assert(!device->getHardwareAddress(&address) && !memcmp(address.bytes, mac[i], 6));
        assert(device->getHardwareAddress(nullptr) == kIOReturnBadArgument);
    }
}

void links()
{
    auto *a = ports[0].device;
    auto *b = ports[1].device;
    unsigned active = 100;
    assert(!radxa_q8b_lan_link(2, 10, &active) && !active && !radxa_q8b_lan_link(1, 2000));
    assert(radxa_q8b_lan_link(1, 1000, &active) && !active && !b->rate);
    assert(b->outputPacket(new Packet(14), nullptr) == ENETDOWN);
    assert(!b->enable(b->nic) && b->rate == 1000000000);
    assert(radxa_q8b_lan_link(1, 1000, &active) && active == 1000);
    assert(!a->enable(a->nic) && !a->rate && a->outputPacket(new Packet(14), nullptr) == ENETDOWN);
    for (unsigned speed : {10u, 100u, 2500u, 1000u}) {
        assert(radxa_q8b_lan_link(0, speed) && a->rate == speed * 1000000ULL);
        const auto before = a->notifications;
        assert(radxa_q8b_lan_link(0, speed) && a->notifications == before);
    }
    model::onLink = [] {
        auto *dev = ports[0].device;
        assert(!dev->disable(dev->nic));
    };
    assert(radxa_q8b_lan_link(0, 100, &active) && !active && !a->rate && b->rate == 1000000000);
    assert(!a->enable(a->nic) && a->rate == 100000000);
    model::failLink = true;
    active = 100;
    assert(!radxa_q8b_lan_link(0, 10, &active) && !active && a->outputPacket(new Packet(14), nullptr) == ENETDOWN);
    model::failLink = false;
    assert(radxa_q8b_lan_link(0, 10) && a->rate == 10000000);
    assert(!a->disable(a->nic) && !a->rate);
    model::failLink = true;
    assert(a->enable(a->nic) == kIOReturnError);
    model::failLink = false;
    assert(radxa_q8b_lan_link(0, 1000) && !a->rate);
    assert(a->outputPacket(new Packet(14), nullptr) == ENETDOWN);
    assert(!a->enable(a->nic) && a->rate == 1000000000);
}

void frames()
{
    auto *a = ports[0].device;
    auto *b = ports[1].device;
    uint8_t bytes[1515] = {0xa5};
    assert(!radxa_q8b_lan_take(2, bytes, sizeof bytes) && !radxa_q8b_lan_receive(2, bytes, 14));
    assert(!radxa_q8b_lan_receive(0, nullptr, 14) && a->outputPacket(nullptr, nullptr) == EINVAL);
    for (unsigned size : {13u, 1515u}) {
        assert(a->outputPacket(new Packet(size), nullptr) == EMSGSIZE);
        assert(!radxa_q8b_lan_receive(0, bytes, size));
    }
    for (unsigned size : {14u, 1514u}) {
        assert(radxa_q8b_lan_receive(0, bytes, size));
        assert(a->nic->last.size() == size && !memcmp(a->nic->last.data(), bytes, size));
        assert(b->nic->last.empty());
        auto *packet = new Packet(size);
        packet->bytes.back() = 0x77;
        assert(!a->outputPacket(packet, nullptr));
        assert(!radxa_q8b_lan_take(0, nullptr, size) && !radxa_q8b_lan_take(0, bytes, size - 1));
        assert(!radxa_q8b_lan_take(1, bytes, size) && radxa_q8b_lan_take(0, bytes, size) == size);
        assert(bytes[size - 1] == 0x77 && !radxa_q8b_lan_take(0, bytes, size));
    }
    a->nic->state |= kIONetworkInterfaceDisabledState;
    assert(!radxa_q8b_lan_receive(0, bytes, 14));
    a->nic->state = 0;
    assert(!radxa_q8b_lan_receive(0, bytes, 14));
    a->nic->state = kIONetworkInterfaceRegisteredState;
    a->nic->delivered = 0;
    assert(!radxa_q8b_lan_receive(0, bytes, 14));
    a->nic->delivered = 1;
    model::failAlloc = true;
    assert(!radxa_q8b_lan_receive(0, bytes, 14));
    model::failAlloc = false;
    model::failCopy = true;
    assert(!radxa_q8b_lan_receive(0, bytes, 14));
    assert(!a->outputPacket(new Packet(14), nullptr) && !radxa_q8b_lan_take(0, bytes, 14));
    model::failCopy = false;
    assert(!model::packets);
    for (unsigned i = 0; i < queueDepth; ++i) assert(!a->outputPacket(new Packet(14), nullptr));
    assert(a->outputPacket(new Packet(14), nullptr) == ENOBUFS);
    assert(!b->outputPacket(new Packet(14), nullptr));
    model::onCopyOut = [] { assert(radxa_q8b_lan_link(0, 0) && radxa_q8b_lan_link(0, 1000)); };
    assert(!radxa_q8b_lan_take(0, bytes, 14) && !radxa_q8b_lan_take(0, bytes, 14));
    assert(radxa_q8b_lan_take(1, bytes, 14) == 14 && !model::packets);
    model::onCopyIn = [] {
        uint8_t nested[14] = {};
        assert(!radxa_q8b_lan_receive(0, nested, 14) && radxa_q8b_lan_receive(1, nested, 14));
        assert(radxa_q8b_lan_link(0, 0) && radxa_q8b_lan_link(0, 1000));
    };
    assert(!radxa_q8b_lan_receive(0, bytes, 14) && !model::packets);
}

void traffic(unsigned index)
{
    auto *dev = ports[index].device;
    constexpr unsigned count = 4096;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    std::thread producer([=] {
        for (unsigned seq = 0; seq < count; ) {
            auto *packet = new Packet(60);
            packet->bytes[0] = uint8_t(index);
            memcpy(&packet->bytes[1], &seq, sizeof seq);
            const auto result = dev->outputPacket(packet, nullptr);
            if (!result) ++seq;
            else { assert(result == ENOBUFS); std::this_thread::yield(); }
        }
    });
    for (unsigned seq = 0; seq < count; ++seq) {
        uint8_t bytes[60];
        while (!radxa_q8b_lan_take(index, bytes, sizeof bytes)) {
            assert(std::chrono::steady_clock::now() < deadline);
            std::this_thread::yield();
        }
        assert(bytes[0] == index && !memcmp(bytes + 1, &seq, sizeof seq));
        assert(radxa_q8b_lan_receive(index, bytes, sizeof bytes));
        assert(!memcmp(dev->nic->last.data(), bytes, sizeof bytes));
    }
    producer.join();
}

void replacement()
{
    uint8_t bytes[14] = {};
    model::onCopyIn = [] {
        removePort(0);
        assert(!radxa_q8b_lan_link(0, 1000));
        model::failLink = true;
        assert(!radxa_q8b_lan_publish(0, mac[0]) && !ports[0].device);
        model::failLink = false;
        assert(radxa_q8b_lan_publish(0, mac[0]) && model::constructors == 1);
    };
    assert(!radxa_q8b_lan_receive(0, bytes, 14) && !ports[0].device->rate);
    assert(radxa_q8b_lan_receive(1, bytes, 14) && !model::packets);
    removePort(0);
    removePort(1);
}
} // namespace

int main(int argc, char **argv)
{
    IOService::getResourceService();
    if (argc == 2 && !strcmp(argv[1], "post-failure")) {
        model::familyReady = model::failPost = true;
        assert(!radxa_q8b_lan_publish(0, mac[0]) && !radxa_q8b_lan_publish(1, mac[1]));
        assert(model::constructors == 1 && model::post == 1 && !model::packets);
    } else {
        publication();
        links();
        frames();
        std::thread a(traffic, 0), b(traffic, 1);
        a.join();
        b.join();
        replacement();
    }
    assert(model::objects == 1 && !model::packets);
    puts("PASS Q8B dual-port TC9563 controller");
}
