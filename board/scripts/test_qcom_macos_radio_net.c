// SPDX-License-Identifier: MIT
// Offline fixtures replace IOKit, configd, interface enumeration, sockets and
// the monotonic clock. Only local CF containers and DNS parsing are real.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOBSD.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkController.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <SystemConfiguration/SCDynamicStoreCopyDHCPInfo.h>
#include <arpa/inet.h>
#include <arpa/nameser.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_media.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PAGE "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>"
#define REPLY "HTTP/1.1 200 OK\r\nContent-Length: 68\r\n\r\n" PAGE
static const char expected[] =
    "GET /hotspot-detect.html HTTP/1.0\r\nHost: captive.apple.com\r\n"
    "Connection: close\r\nCache-Control: no-cache\r\n\r\n";

enum io_phase { no_block, dns_read, http_connect, http_write, http_read };
enum path_update {
    stable, replace_address, replace_dns, replace_name, replace_index, alternate_dns, drop_link, lose_dns
};
enum { wifi_index = 19, port0_index = 3, max_notes = 40 };
enum service_config { missing_service, disabled_service, manual_ipv4, no_ipv4_protocol, disabled_ipv4, dhcp_ipv4 };
enum pref_step { unlocked, lock_prefs, create_service, set_defaults, add_service, commit_prefs, apply_prefs };

static _Thread_local struct fixture {
    bool lan, port0_up, duplicate_tag, stale_index, invalid_link, same_source, dhcp_dns, wrong_dns, no_route;
    bool other_class, other_interface, link_down, no_ipv4, wrong_device, stale;
    bool expired, no_start, finite_lease, no_lease, no_dns, extra_service, extra_address;
    bool reject_scope, reject_bind, connect_error, bad_page, cancel_io;
    bool reconnect, truncated, tcp_dns, connecting;
    bool commission, admin_down, replace_during_lock, fail_refresh, no_gateway;
    CFTypeRef transport_tag;
    enum service_config service;
    enum pref_step step, fail_once;
    unsigned calls[apply_prefs + 1];
    enum io_phase block;
    enum path_update change;
    unsigned sockets, closes, scoped, bound, connects, completions, queries, requests;
    unsigned lookups, frees, objects, refreshes, leases, early_leases, options;
    unsigned port1_index, scope, port0_scopes;
    size_t sent, received;
    uint64_t now, stop, change_at, ready_at, stalled_port0_at, request_at[16], note_at[max_notes];
    sig_atomic_t cancel;
    uint8_t query[NS_PACKETSZ];
    char logs[max_notes][241];
    unsigned notes;
} sim;

// By default the update happens at the first HTTP reply. A scheduled update
// can also interrupt the normal success interval or a failed probe's backoff.
static bool changed(void)
{
    return sim.change_at ? sim.now >= sim.change_at : sim.requests > 0;
}

static bool new_address(void)
{
    return sim.change == replace_address && changed();
}

static bool new_server(void)
{
    if (sim.change == alternate_dns) return sim.requests % 2;
    return sim.change == replace_dns && changed();
}

static struct in_addr ip(const char *text)
{
    struct in_addr a;
    assert(inet_pton(AF_INET, text, &a) == 1);
    return a;
}

static unsigned bsd_index(const char *name)
{
    if (!strcmp(name, "en17")) return wifi_index;
    if (!strcmp(name, "en0") || !strcmp(name, "en2")) return sim.port1_index;
    assert(!strcmp(name, "en1"));
    return port0_index;
}

static struct ifaddrs entry(char *name, void *addr, struct ifaddrs *next)
{
    return (struct ifaddrs){ .ifa_name = name, .ifa_addr = addr, .ifa_next = next,
                             .ifa_flags = IFF_UP | IFF_RUNNING };
}

static int interfaces(struct ifaddrs **out)
{
    static _Thread_local struct sockaddr_dl port0 = { .sdl_family = AF_LINK, .sdl_index = port0_index };
    static _Thread_local struct sockaddr_dl port1 = { .sdl_family = AF_LINK };
    static _Thread_local struct sockaddr_dl radio = { .sdl_family = AF_LINK, .sdl_index = wifi_index };
    static _Thread_local struct sockaddr_in spare = { .sin_family = AF_INET };
    static _Thread_local struct sockaddr_in wired = { .sin_family = AF_INET };
    static _Thread_local struct sockaddr_in alias = { .sin_family = AF_INET };
    static _Thread_local struct sockaddr_in source = { .sin_family = AF_INET };
    static _Thread_local struct ifaddrs list[7];
    assert(sim.sockets == sim.closes && sim.lookups == sim.frees && !sim.objects);
    if (sim.stalled_port0_at) sim.port0_up = sim.now >= sim.stalled_port0_at;
    if (sim.reconnect) sim.link_down = sim.now >= 1000 && sim.now < 3000;
    if (sim.change == drop_link && changed()) sim.link_down = true;
    // en1 is the spare jack. Port 1 has an unrelated BSD unit and all three
    // interfaces can share a subnet, even an address on separate networks.
    char *wired_name = sim.change == replace_name && changed() ? "en2" : "en0";
    sim.port1_index = sim.change == replace_index && changed() ? 4 : 2;
    port1.sdl_index = sim.stale_index ? 99 : sim.port1_index;
    spare.sin_addr = ip("10.10.10.8");
    wired.sin_addr = ip(sim.same_source ? "10.10.10.5" : "10.10.10.7");
    alias.sin_addr = ip("10.10.10.4");
    source.sin_addr = ip("10.10.10.5");
    if (new_address()) (sim.lan ? &wired : &source)->sin_addr = ip("10.10.10.6");
    if (sim.no_ipv4) (sim.lan ? &wired : &source)->sin_addr = ip("169.254.10.2");
    list[0] = entry("en1", &port0, &list[1]);
    list[1] = entry("en1", &spare, &list[2]);
    list[2] = entry(wired_name, &port1, &list[3]);
    list[3] = entry(wired_name, &wired, &list[4]);
    if (sim.admin_down) list[2].ifa_flags = list[3].ifa_flags = 0;
    list[4] = entry("en17", &radio, sim.extra_address ? &list[5] : &list[6]);
    list[5] = entry("en17", &alias, &list[6]);
    list[6] = entry("en17", &source, NULL);
    *out = list;
    ++sim.lookups;
    return 0;
}

static CFMutableDictionaryRef match_name(const char *name)
{
    CFMutableDictionaryRef match = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
    CFDictionarySetValue(match, CFSTR("name"), name);
    return match;
}

static io_service_t matching(CFDictionaryRef match)
{
    unsigned index = bsd_index(CFDictionaryGetValue(match, CFSTR("name")));
    CFRelease(match);
    ++sim.objects;
    return index;
}

static kern_return_t parent(io_registry_entry_t interface, io_registry_entry_t *controller)
{
    assert(interface == sim.port1_index || interface == port0_index || interface == wifi_index);
    *controller = interface + 100;
    ++sim.objects;
    return KERN_SUCCESS;
}

static bool conforms(io_object_t object, const char *class_name)
{
    unsigned target = sim.lan ? sim.port1_index : wifi_index;
    if (object < 100) {
        assert(!strcmp(class_name, kIOEthernetInterfaceClass));
        return object != target || !sim.other_interface;
    }
    assert(!strcmp(class_name, object == 100 + wifi_index ? "QcomMacosEthernet" : kIOEthernetControllerClass));
    return object != 100 + target || !sim.other_class;
}

static CFTypeRef property(io_registry_entry_t controller, CFStringRef key)
{
    unsigned index = controller - 100;
    bool target = index == (sim.lan ? sim.port1_index : wifi_index);
    if (CFEqual(key, CFSTR("QcomMacosTransport"))) {
        if (target && sim.transport_tag) return CFRetain(sim.transport_tag);
        if (index == wifi_index) return CFRetain(CFSTR("MT7925-PCIe"));
        if (index == port0_index && !sim.duplicate_tag) return CFRetain(CFSTR("TC9563-0"));
        return CFRetain(CFSTR("TC9563-1"));
    }
    assert(CFEqual(key, CFSTR(kIOLinkStatus)));
    bool down = index == port0_index ? !sim.port0_up : target && sim.link_down;
    int bits = IFM_AVALID | (down ? 0 : IFM_ACTIVE);
    if (target && sim.invalid_link) bits &= ~IFM_AVALID;
    return CFNumberCreate(NULL, kCFNumberIntType, &bits);
}

static CFArrayRef array(CFStringRef one, CFStringRef two)
{
    const void *elements[] = {one, two};
    return CFArrayCreate(NULL, elements, two ? 2 : 1, &kCFTypeArrayCallBacks);
}

static CFArrayRef services(void)
{
    // Make the competing service appear first, independent of interface order.
    const void *keys[4];
    CFIndex count = 0;
    CFStringRef wifi = CFSTR("State:/Network/Service/radio/IPv4");
    CFStringRef wired = CFSTR("State:/Network/Service/wired/IPv4");
    keys[count++] = sim.lan ? wifi : wired;
    keys[count++] = CFSTR("State:/Network/Service/spare/IPv4");
    if (sim.extra_service) keys[count++] = CFSTR("State:/Network/Service/early/IPv4");
    keys[count++] = sim.lan ? wired : wifi;
    return CFArrayCreate(NULL, keys, count, &kCFTypeArrayCallBacks);
}

static CFDictionaryRef state_for(CFStringRef key)
{
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                                         &kCFTypeDictionaryValueCallBacks);
    if (CFEqual(key, CFSTR("State:/Network/Global/IPv4"))) {
        assert(sim.commission);
        CFDictionarySetValue(d, kSCDynamicStorePropNetPrimaryInterface, CFSTR("en0"));
        if (!sim.no_gateway) CFDictionarySetValue(d, kSCPropNetIPv4Router, CFSTR("10.10.10.1"));
        return d;
    }
    bool wired = CFStringHasPrefix(key, CFSTR("State:/Network/Service/wired/"));
    bool spare = CFStringHasPrefix(key, CFSTR("State:/Network/Service/spare/"));
    bool early = CFStringHasPrefix(key, CFSTR("State:/Network/Service/early/"));
    bool radio = CFStringHasPrefix(key, CFSTR("State:/Network/Service/radio/"));
    assert(wired || spare || early || radio);
    bool target = sim.lan ? wired : radio;
    if (CFStringHasSuffix(key, CFSTR("/IPv4"))) {
        CFStringRef name = wired ? CFSTR("en0") : spare ? CFSTR("en1") : CFSTR("en17");
        if (wired && sim.change == replace_name && changed()) name = CFSTR("en2");
        CFStringRef address = CFSTR("10.10.10.5");
        if (wired) address = sim.same_source ? CFSTR("10.10.10.5") : CFSTR("10.10.10.7");
        else if (spare) address = CFSTR("10.10.10.8");
        else if (early && sim.extra_address) address = CFSTR("10.10.10.4");
        if (target && new_address()) address = CFSTR("10.10.10.6");
        if (target && sim.stale) address = CFSTR("10.10.10.9");
        if (target && sim.wrong_device) name = sim.lan ? CFSTR("en17") : CFSTR("en0");
        CFDictionarySetValue(d, kSCPropInterfaceName, name);
        CFArrayRef ips = wired || spare ? array(address, NULL) : array(CFSTR("10.10.10.8"), address);
        CFDictionarySetValue(d, kSCPropNetIPv4Addresses, ips);
        CFRelease(ips);
    } else {
        assert(CFStringHasSuffix(key, CFSTR("/DNS")) && (target || early || (spare && sim.port0_up)));
        CFStringRef server = new_server() ? CFSTR("10.10.10.2") : CFSTR("10.10.10.1");
        if (wired) server = new_server() ? CFSTR("10.10.10.13") : CFSTR("10.10.10.11");
        else if (spare) server = CFSTR("10.10.10.12");
        if (sim.dhcp_dns) server = CFSTR("10.10.10.254"); // stale service entity
        if (early || (target && (sim.no_dns || (sim.change == lose_dns && changed()))))
            server = CFSTR("127.0.0.1");
        if (target && sim.wrong_dns)
            CFDictionarySetValue(d, kSCPropInterfaceName, sim.lan ? CFSTR("en17") : CFSTR("en0"));
        CFArrayRef dns = array(CFSTR("::1"), server);
        CFDictionarySetValue(d, kSCPropNetDNSServerAddresses, dns);
        CFRelease(dns);
    }
    return d;
}

static CFDateRef lease_date, lease_end;
static CFDataRef option_dns;

static CFDictionaryRef lease_for(CFStringRef service)
{
    bool early = CFEqual(service, CFSTR("early"));
    bool spare = CFEqual(service, CFSTR("spare"));
    if (early) {
        assert(sim.extra_service);
        ++sim.early_leases;
    } else {
        if (spare) assert(sim.lan && sim.port0_up);
        else assert(CFEqual(service, sim.lan ? CFSTR("wired") : CFSTR("radio")));
        ++sim.leases;
        if (!spare && sim.no_lease) return NULL;
    }
    CFMutableDictionaryRef lease = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                                             &kCFTypeDictionaryValueCallBacks);
    if (!early && sim.dhcp_dns && !sim.no_dns) {
        struct in_addr server = ip(new_server() ? "10.10.10.2" : "10.10.10.1");
        if (spare) server = ip("10.10.10.12");
        else if (sim.lan) server = ip(new_server() ? "10.10.10.13" : "10.10.10.11");
        CFDataRef option = CFDataCreate(NULL, (const UInt8 *)&server, sizeof server);
        CFDictionarySetValue(lease, CFSTR("dns"), option);
        CFRelease(option);
    } else if (!early && option_dns) {
        CFDictionarySetValue(lease, CFSTR("dns"), option_dns);
    }
    return lease;
}

static CFDataRef option_for(CFDictionaryRef lease, UInt8 code)
{
    assert(lease && code == 6);
    ++sim.options;
    return CFDictionaryGetValue(lease, CFSTR("dns"));
}

// Preferences are local CF objects. List the disabled spare first to
// exercise matching by BSD name even when the target service is missing.
static CFArrayRef current_services(SCNetworkSetRef set)
{
    assert(sim.step == lock_prefs && CFEqual(set, CFSTR("current")));
    if (sim.replace_during_lock) sim.port1_index = 4;
    return array(CFSTR("en1"), sim.service == missing_service ? NULL : CFSTR("en0"));
}

static SCNetworkProtocolRef copy_protocol(SCNetworkServiceRef service, CFStringRef type)
{
    assert(CFEqual(service, CFSTR("en0")) && CFEqual(type, kSCNetworkProtocolTypeIPv4));
    if (sim.service == no_ipv4_protocol) return NULL;
    CFMutableDictionaryRef config = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                                              &kCFTypeDictionaryValueCallBacks);
    CFStringRef method = sim.service == manual_ipv4 ? kSCValNetIPv4ConfigMethodManual : kSCValNetIPv4ConfigMethodDHCP;
    CFDictionarySetValue(config, kSCPropNetIPv4ConfigMethod, method);
    return (SCNetworkProtocolRef)config;
}

// Only a commit survives unlocking. Applying the committed service brings
// the simulated port online on the next poll.
static Boolean preference_call(enum pref_step step)
{
    assert(sim.commission && step == sim.step + 1);
    ++sim.calls[step];
    if (step == sim.fail_once && sim.calls[step] == 1) return false;
    sim.step = step;
    if (step == commit_prefs) sim.service = dhcp_ipv4;
    if (step == apply_prefs) sim.admin_down = sim.link_down = false;
    return true;
}

static SCNetworkServiceRef create_wired(SCPreferencesRef prefs, SCNetworkInterfaceRef interface)
{
    assert(CFEqual(prefs, CFSTR("prefs")) && CFEqual(interface, CFSTR("en0")));
    assert(sim.service == missing_service);
    if (!preference_call(create_service)) return NULL;
    return (SCNetworkServiceRef)CFRetain(interface);
}

static Boolean unlock_preferences(SCPreferencesRef prefs)
{
    assert(CFEqual(prefs, CFSTR("prefs")) && sim.step != unlocked);
    sim.step = unlocked;
    return true;
}

static int refresh(SCNetworkInterfaceRef interface)
{
    assert(CFEqual((CFStringRef)interface, sim.lan ? CFSTR("en0") : CFSTR("en17")));
    if (sim.commission) {
        assert(sim.service == dhcp_ipv4 && sim.step == unlocked);
        if (sim.fail_refresh && !sim.refreshes) {
            ++sim.refreshes;
            return 0;
        }
        sim.admin_down = sim.link_down = sim.no_ipv4 = false;
    } else {
        assert(!sim.link_down && sim.now == 5000 + 30000 * sim.refreshes);
    }
    ++sim.refreshes;
    return 1;
}

static int open_socket(int family, int type, int protocol)
{
    assert(family == AF_INET && !protocol && (type == SOCK_STREAM || type == SOCK_DGRAM));
    assert(sim.sockets == sim.closes && !sim.cancel);
    ++sim.sockets;
    sim.scope = 0;
    sim.sent = sim.received = 0;
    return type;
}

static int set_option(int level, int option, const void *value, socklen_t size)
{
    if (level == SOL_SOCKET) {
        assert(option == SO_NOSIGPIPE && *(const int *)value);
        return 0;
    }
    assert(level == IPPROTO_IP && option == IP_BOUND_IF && size == sizeof(unsigned));
    assert(!sim.scope);
    sim.scope = *(const unsigned *)value;
    if (sim.scope == port0_index) {
        assert(sim.lan && sim.port0_up);
        ++sim.port0_scopes;
    } else {
        assert(!sim.link_down && sim.scope == (sim.lan ? sim.port1_index : wifi_index));
    }
    ++sim.scoped;
    return sim.reject_scope ? -1 : 0;
}

static int bind_local(const struct sockaddr_in *local)
{
    assert(sim.scoped == sim.sockets && !sim.reject_scope);
    assert(local->sin_family == AF_INET && !local->sin_port);
    struct in_addr source = ip(new_address() ? "10.10.10.6" : "10.10.10.5");
    if (sim.scope == sim.port1_index && !new_address()) source = ip(sim.same_source ? "10.10.10.5" : "10.10.10.7");
    if (sim.scope == port0_index) source = ip("10.10.10.8");
    assert(local->sin_addr.s_addr == source.s_addr);
    ++sim.bound;
    return sim.reject_bind ? -1 : 0;
}

static int connect_remote(int fd, const struct sockaddr_in *remote)
{
    assert(sim.bound == sim.sockets && !sim.reject_bind);
    ++sim.connects;
    sim.tcp_dns = fd == SOCK_STREAM && ntohs(remote->sin_port) == 53;
    if (fd == SOCK_DGRAM || sim.tcp_dns) {
        assert(ntohs(remote->sin_port) == 53);
        struct in_addr server = ip(new_server() ? "10.10.10.2" : "10.10.10.1");
        if (sim.scope == sim.port1_index) server = ip(new_server() ? "10.10.10.13" : "10.10.10.11");
        if (sim.scope == port0_index) server = ip("10.10.10.12");
        assert(remote->sin_addr.s_addr == server.s_addr);
        if (sim.no_route && sim.scope != port0_index) {
            errno = ENETUNREACH;
            return -1;
        }
        return 0;
    }
    struct in_addr peer = ip("17.1.2.3");
    if (sim.scope == sim.port1_index) peer = ip("17.1.2.4");
    if (sim.scope == port0_index) peer = ip("17.1.2.5");
    assert(ntohs(remote->sin_port) == 80 && remote->sin_addr.s_addr == peer.s_addr);
    sim.connecting = true;
    errno = EINPROGRESS;
    return -1;
}

static int finish_connect(int fd, int level, int option, int *value, socklen_t *size)
{
    assert(fd == SOCK_STREAM && sim.connecting && level == SOL_SOCKET);
    assert(option == SO_ERROR && *size == sizeof *value);
    ++sim.completions;
    sim.connecting = false;
    *value = sim.connect_error ? ECONNREFUSED : 0;
    return 0;
}

static int close_socket(int fd)
{
    assert((fd == SOCK_DGRAM || fd == SOCK_STREAM) && sim.sockets == sim.closes + 1);
    sim.connecting = false;
    ++sim.closes;
    return 0;
}

static int advance(struct pollfd *pfd, int delay)
{
    assert(delay > 0 && delay <= 100);
    bool blocked = pfd->fd == SOCK_DGRAM && sim.block == dns_read && pfd->events == POLLIN;
    if (pfd->fd == SOCK_STREAM && !sim.tcp_dns) {
        if (sim.connecting) {
            assert(pfd->events == POLLOUT);
            blocked = sim.block == http_connect || (sim.stalled_port0_at && sim.scope == port0_index);
        } else if (pfd->events == POLLOUT && sim.block == http_write) {
            blocked = sim.sent > 0;
            if (!blocked) sim.now += 50;
        } else if (pfd->events == POLLIN && sim.block == http_read) {
            blocked = sim.received > 0;
            if (!blocked) sim.now += 50;
        }
    }
    // The kernel can report readiness even when the caller resumes too late.
    if (blocked && sim.ready_at) {
        sim.now = sim.ready_at;
        pfd->revents = pfd->events;
        return 1;
    }
    if (pfd->fd < 0 || blocked) {
        sim.now += delay;
        if ((blocked && sim.cancel_io) || sim.now >= sim.stop) sim.cancel = 1;
        return 0;
    }
    pfd->revents = pfd->events;
    return 1;
}

static ssize_t write_packet(int fd, const void *data, size_t length)
{
    assert(sim.connects == sim.sockets && !sim.connecting && !sim.cancel);
    if (sim.tcp_dns) {
        assert(sim.truncated && length == 37 && ns_get16(data) == 35);
        assert(!memcmp((const uint8_t *)data + 2, sim.query, 35));
    } else if (fd == SOCK_DGRAM) {
        const uint8_t *packet = data;
        assert(length == 35 && ns_get16(packet + 2) == 0x100 && ns_get16(packet + 4) == 1);
        assert(!memcmp(packet + 12, "\7captive\5apple\3com\0\0\1\0\1", length - 12));
        memcpy(sim.query, data, length);
        ++sim.queries;
    } else {
        assert(!sim.connect_error);
        assert(sim.sent + length == sizeof expected - 1);
        assert(!memcmp(data, expected + sim.sent, length));
        if (length > 9) length = 9;
        else {
            assert(sim.requests < 16);
            sim.request_at[sim.requests++] = sim.now;
        }
    }
    sim.sent += length;
    return (ssize_t)length;
}

static size_t dns_reply(uint8_t *packet)
{
    // An unrelated A followed by a compressed CNAME and its matching A.
    static const uint8_t records[] = {
        1, 'x', 0xc0, 20, 0,1, 0,1, 0,0,0,9, 0,4, 17,9,9,9,
        0xc0, 12, 0,5, 0,1, 0,0,0,9, 0,4, 1,'y',0xc0,20,
        0xc0, 65, 0,1, 0,1, 0,0,0,9, 0,4, 17,1,2,3
    };
    memcpy(packet, sim.query, 35);
    ns_put16(0x8180, packet + 2);
    ns_put16(3, packet + 6);
    memcpy(packet + 35, records, sizeof records);
    if (sim.scope == sim.port1_index) packet[35 + sizeof records - 1] = 4;
    if (sim.scope == port0_index) packet[35 + sizeof records - 1] = 5;
    return 35 + sizeof records;
}

static ssize_t read_packet(int fd, void *data, size_t capacity)
{
    if (fd == SOCK_DGRAM) {
        assert(sim.sent == 35 && capacity >= 100);
        size_t size = dns_reply(data);
        if (sim.truncated) ((uint8_t *)data)[2] |= 2;
        return (ssize_t)size;
    }
    if (sim.tcp_dns) {
        uint8_t frame[128];
        size_t size = dns_reply(frame + 2);
        ns_put16((unsigned)size, frame);
        assert(sim.sent == 37 && capacity && sim.received < size + 2);
        *(uint8_t *)data = frame[sim.received++];
        return 1;
    }
    assert(sim.sent == sizeof expected - 1);
    const char *reply = sim.bad_page ? "HTTP/1.1 200 OK\r\n\r\nlogin Success" : REPLY;
    size_t length = strlen(reply) - sim.received;
    if (length > 7) length = 7;
    assert(length <= capacity);
    memcpy(data, reply + sim.received, length);
    sim.received += length;
    return (ssize_t)length;
}

#define IOBSDNameMatching(p, o, n) match_name(n)
#define IOServiceGetMatchingService(p, d) matching(d)
#define IOObjectConformsTo conforms
#define IORegistryEntryGetParentEntry(obj, plane, out) parent(obj, out)
#define IORegistryEntryCreateCFProperty(obj, key, a, opts) property(obj, key)
#define IOObjectRelease(obj) ((void)(obj), --sim.objects)
#define getifaddrs interfaces
#define freeifaddrs(list) ((void)(list), ++sim.frees)
#define if_nametoindex bsd_index
#define SCDynamicStoreCreate(...) ((SCDynamicStoreRef)CFRetain(CFSTR("store")))
#define SCDynamicStoreCopyKeyList(...) services()
#define SCDynamicStoreKeyCreateNetworkServiceEntity(a, domain, service, entity) \
    CFStringCreateWithFormat(a, NULL, CFSTR("%@/Network/Service/%@/%@"), domain, service, entity)
#define SCDynamicStoreCopyValue(store, key) ((void)(store), state_for(key))
#define SCDynamicStoreCopyDHCPInfo(store, service) lease_for(service)
#define DHCPInfoGetLeaseStartTime(lease) (sim.no_start ? NULL : lease_date)
#define DHCPInfoGetLeaseExpirationTime(lease) (sim.expired ? lease_date : sim.finite_lease ? lease_end : NULL)
#define DHCPInfoGetOptionData option_for
#define CFAbsoluteTimeGetCurrent() (sim.now / 1000.0)
#define SCNetworkInterfaceCopyAll() (sim.lan ? array(CFSTR("en1"), CFSTR("en0")) : array(CFSTR("en0"), CFSTR("en17")))
#define SCNetworkInterfaceGetBSDName(i) ((CFStringRef)(i))
#define SCNetworkInterfaceGetInterfaceType(i) kSCNetworkInterfaceTypeEthernet
#define SCNetworkInterfaceForceConfigurationRefresh refresh
#define SCPreferencesCreate(a, name, id) ((SCPreferencesRef)CFRetain(CFSTR("prefs")))
#define SCPreferencesLock(prefs, wait) (assert(!(wait)), preference_call(lock_prefs))
#define SCPreferencesUnlock unlock_preferences
#define SCNetworkSetCopyCurrent(prefs) ((SCNetworkSetRef)CFRetain(CFSTR("current")))
#define SCNetworkSetCopyServices current_services
#define SCNetworkServiceGetInterface(s) ((SCNetworkInterfaceRef)(s))
#define SCNetworkServiceGetEnabled(s) (CFEqual(s, CFSTR("en0")) && sim.service != disabled_service)
#define SCNetworkServiceCopyProtocol copy_protocol
#define SCNetworkProtocolGetConfiguration(p) ((CFDictionaryRef)(p))
#define SCNetworkProtocolGetEnabled(p) (sim.service != disabled_ipv4)
#define SCNetworkServiceCreate create_wired
#define SCNetworkServiceEstablishDefaultConfiguration(s) preference_call(set_defaults)
#define SCNetworkSetAddService(set, s) preference_call(add_service)
#define SCPreferencesCommitChanges(prefs) preference_call(commit_prefs)
#define SCPreferencesApplyChanges(prefs) preference_call(apply_prefs)
#define SCError() kSCStatusFailed
#define clock_gettime_nsec_np(id) (sim.now * 1000000)
#define poll(pfd, count, ms) advance(pfd, ms)
#define socket open_socket
#define fcntl(fd, cmd, flags) ((flags) == O_NONBLOCK ? 0 : -1)
#define setsockopt(fd, level, opt, value, size) set_option(level, opt, value, size)
#define bind(fd, addr, len) bind_local((const struct sockaddr_in *)(addr))
#define connect(fd, addr, len) connect_remote(fd, (const struct sockaddr_in *)(addr))
#define getsockopt finish_connect
#define send(fd, data, length, flags) write_packet(fd, data, length)
#define recv(fd, data, size, flags) read_packet(fd, data, size)
#define close close_socket
#include "../runtime/qcom_macos_radio_net.c"

void qcom_macos_radio_note(const char *fmt, ...)
{
    assert(sim.notes < max_notes);
    sim.note_at[sim.notes] = sim.now;
    char *line = sim.logs[sim.notes++];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(line, 241, fmt, args);
    va_end(args);
    assert(n > 10 && n <= 240 && !strncmp(line, sim.lan ? "[q8b-lan] " : "[q8b-net] ", 10));
    assert(strspn(line, "[]-_ abcdefghijklmnopqrstuvwxyz0123456789=") == (size_t)n);
    assert(!strstr(line, "en0") && !strstr(line, "en1") && !strstr(line, "en2") && !strstr(line, "radio") &&
           !strstr(line, "wired") && !strstr(line, "spare") && !strstr(line, "captive"));
    if (strstr(line, " service=")) {
        assert(sim.commission && strstr(line, " result=") && !strstr(line, "stage="));
    } else if (strstr(line, "stage=online ")) {
        if (sim.lan) assert(strstr(line, "iface=1 link=1 dhcp=1 ipv4=1 bound=1 dns=1 http=200 content=1 tx="));
        else assert(strstr(line, "dhcp=1 ipv4=1 dns=1 http=200 content=1 tx="));
        assert(strstr(line, " rx=") && strstr(line, "online=1"));
    } else {
        assert(strstr(line, "online=0") && !strstr(line, "online=1"));
        if (sim.lan) assert(strstr(line, "http=0 content=0 tx=0 rx=0"));
    }
}

static void check_released(void)
{
    assert(sim.sockets == sim.closes && sim.scoped == sim.sockets && !sim.connecting);
    assert(sim.lookups == sim.frees && !sim.objects && sim.step == unlocked);
}

static void run(struct fixture fixture, const char *stage)
{
    sim = fixture;
    if (!sim.stop) sim.stop = 1000;
    if (sim.lan) radxa_q8b_lan_net(&sim.cancel);
    else qcom_macos_radio_net(&sim.cancel);
    check_released();
    assert(sim.cancel && sim.now <= sim.stop + 100);
    if (!fixture.cancel && !sim.cancel_io) assert(sim.now >= sim.stop);
    if (stage) assert(sim.notes && strstr(sim.logs[0], stage));
    else assert(!sim.notes);
}

static void check_idle(struct fixture fixture, const char *stage)
{
    fixture.stop = 66000;
    run(fixture, stage);
    assert(!sim.sockets && !sim.queries && !sim.requests);
    for (unsigned i = 0; i < sim.notes; ++i) assert(strstr(sim.logs[i], stage));
}

static void check_wifi_transport(CFStringRef tag)
{
    run((struct fixture){ .transport_tag = tag, .stop = 61000 }, "stage=online");
    assert(sim.notes == 2 && sim.queries == 2 && sim.requests == 2 && sim.request_at[1] == 60000);
    assert(sim.scoped == 4 && sim.bound == 4 && sim.scope == wifi_index);
    check_idle((struct fixture){ .transport_tag = tag, .other_class = true }, "stage=interface");
    check_idle((struct fixture){ .transport_tag = tag, .other_interface = true }, "stage=interface");
    check_idle((struct fixture){ .transport_tag = tag, .link_down = true }, "stage=link");
    assert(!sim.refreshes && !sim.leases);
    check_idle((struct fixture){ .transport_tag = tag, .wrong_device = true }, "stage=dhcp");
    assert(!sim.leases);
}

static void check_states(void)
{
    assert(ethernet_name("en0") && ethernet_name("en123"));
    assert(!ethernet_name("en") && !ethernet_name("en1a") && !ethernet_name("utun1"));
    run((struct fixture){ .cancel = 1 }, NULL);
    assert(!sim.lookups);
    check_wifi_transport(CFSTR("MT7925-PCIe"));
    check_wifi_transport(CFSTR("AX210-PCIe"));
    check_idle((struct fixture){ .transport_tag = CFSTR("TC9563-10") }, "stage=interface");
    check_idle((struct fixture){ .transport_tag = CFSTR("MT7925-PCIe-other") }, "stage=interface");
    check_idle((struct fixture){ .transport_tag = CFSTR("AX210-PCIe-other") }, "stage=interface");
    check_idle((struct fixture){ .transport_tag = CFSTR("AX211-PCIe") }, "stage=interface");
    check_idle((struct fixture){ .transport_tag = kCFBooleanTrue }, "stage=interface");
    check_idle((struct fixture){ .no_ipv4 = true }, "stage=ipv4");
    assert(sim.refreshes == 3 && !sim.leases);
    check_idle((struct fixture){ .stale = true }, "stage=dhcp");
    assert(!sim.leases);
    check_idle((struct fixture){ .no_lease = true }, "stage=dhcp");
    assert(sim.refreshes == 3 && !sim.options);
    check_idle((struct fixture){ .no_start = true, .finite_lease = true }, "stage=dhcp");
    check_idle((struct fixture){ .expired = true }, "stage=dhcp");
    check_idle((struct fixture){ .no_dns = true }, "stage=resolver dhcp=1 ipv4=1");
    assert(sim.refreshes == 3 && sim.options == sim.leases);
    check_idle((struct fixture){ .wrong_dns = true, .same_source = true }, "stage=resolver");

    // A finite lease expires exactly when the next retry would start.
    run((struct fixture){ .finite_lease = true, .bad_page = true, .stop = 6000 }, "stage=content");
    assert(sim.requests == 1 && sim.queries == 1 && sim.notes == 2);
    assert(sim.note_at[1] == 2000 && strstr(sim.logs[1], "stage=dhcp dhcp=0 ipv4=1"));
    run((struct fixture){ .finite_lease = true, .block = http_read, .stop = 6000 }, "stage=dhcp");
    assert(sim.notes == 1 && sim.requests == 1 && strstr(sim.logs[0], "timeout=0"));
}

static void check_candidates(void)
{
    // The early lease has no usable DNS, on either the same IP or another alias.
    for (unsigned i = 0; i < 2; ++i) {
        struct fixture pair = { .extra_service = true, .extra_address = i != 0 };
        run(pair, "stage=online");
        assert(sim.early_leases == 2 && sim.leases == 2 && sim.options == 4);
        assert(sim.queries == 1 && sim.requests == 1);
        pair.no_lease = true;
        check_idle(pair, "stage=resolver dhcp=1 ipv4=1");
        assert(sim.early_leases && sim.leases == sim.early_leases && sim.refreshes == 3);
        struct path best = { .port = wifi_port };
        assert(inspect(&best) == wait_resolver && !best.count);
        assert(best.source.s_addr == ip(i ? "10.10.10.4" : "10.10.10.5").s_addr);
    }

    struct in_addr servers[] = { ip("127.0.0.1"), ip("10.10.10.1") };
    option_dns = CFDataCreate(NULL, (const UInt8 *)servers, sizeof servers - 1);
    check_idle((struct fixture){0}, "stage=resolver");
    CFRelease(option_dns);
    option_dns = CFDataCreate(NULL, (const UInt8 *)servers, sizeof servers);
    run((struct fixture){ .no_dns = true, .extra_service = true }, "stage=online");
    assert(sim.options == 4 && sim.queries == 1 && sim.requests == 1);
    CFRelease(option_dns);
    option_dns = NULL;
}

static void check_timeout(enum io_phase phase, uint64_t ready_at)
{
    uint64_t end = phase == dns_read ? dns_ms : http_ms;
    run((struct fixture){ .block = phase, .ready_at = ready_at, .stop = end + 1000 },
        phase == dns_read ? "stage=dns" : "stage=http");
    assert(sim.notes == 1 && sim.note_at[0] == (ready_at ? ready_at : end));
    assert(strstr(sim.logs[0], "timeout=1") && sim.queries == 1);
    assert(sim.completions == (phase == http_write || phase == http_read));
    assert(sim.requests == (phase == http_read));
    if (phase == http_connect) assert(!sim.sent);
    if (phase == http_write) assert(sim.sent == 9);
    if (phase == http_read) assert(sim.received == 7);
}

static void check_transport(void)
{
    run((struct fixture){ .reject_scope = true, .stop = 7000 }, "stage=dns");
    assert(sim.scoped == 3 && !sim.bound && !sim.connects && !sim.queries && !sim.requests);
    run((struct fixture){ .reject_bind = true, .stop = 7000 }, "stage=dns");
    assert(sim.bound == 3 && !sim.connects && !sim.queries && !sim.requests);
    run((struct fixture){ .connect_error = true }, "stage=http");
    assert(sim.completions == 1 && !sim.sent && !sim.requests && strstr(sim.logs[0], "timeout=0"));
    for (enum io_phase phase = dns_read; phase <= http_read; ++phase) {
        check_timeout(phase, 0);
        check_timeout(phase, phase == dns_read ? dns_ms : http_ms + 1);
        run((struct fixture){ .block = phase, .cancel_io = true }, NULL);
        assert(sim.now == (phase == http_write || phase == http_read ? 150 : 100));
        assert(sim.closes == (phase == dns_read ? 1 : 2));
    }
    run((struct fixture){ .truncated = true }, "stage=online");
    assert(sim.queries == 1 && sim.requests == 1 && sim.closes == 3);
}

static void check_path_changes(void)
{
    run((struct fixture){ .change = drop_link, .stop = 7000 }, "stage=link");
    assert(sim.queries == 1 && sim.requests == 1 && sim.notes == 1 && !sim.refreshes);
    run((struct fixture){ .change = lose_dns }, "stage=resolver dhcp=1 ipv4=1");
    assert(sim.requests == 1 && sim.notes == 1);
    run((struct fixture){ .reconnect = true, .stop = 4000 }, "stage=online");
    assert(sim.requests == 2 && sim.queries == 2 && sim.notes == 3);
    assert(strstr(sim.logs[1], "stage=link") && strstr(sim.logs[1], "online=0"));
    assert(sim.request_at[1] == 3000 && strstr(sim.logs[2], "stage=online"));

    for (enum path_update change = replace_address; change <= replace_dns; ++change) {
        run((struct fixture){ .change = change }, "stage=path_changed dhcp=1 ipv4=1 dns=0 timeout=0");
        assert(sim.queries == 2 && sim.requests == 2 && sim.notes == 2);
        assert(sim.request_at[1] == 0 && strstr(sim.logs[1], "stage=online"));

        run((struct fixture){ .change = change, .change_at = 1000, .stop = 3000 }, "stage=online");
        assert(sim.requests == 2 && sim.request_at[1] == 1000 && sim.notes == 2);
        assert(strstr(sim.logs[1], "stage=online"));
        run((struct fixture){ .change = change, .change_at = 3000, .bad_page = true, .stop = 6000 },
            "stage=content");
        assert(sim.requests == 4 && sim.request_at[1] == 2000);
        assert(sim.request_at[2] == 3000 && sim.request_at[3] == 5000);
    }
    run((struct fixture){ .change = alternate_dns, .stop = 2000 }, "stage=path_changed dhcp=1");
    assert(sim.requests == 3 && sim.request_at[2] == 1000 && sim.notes == 1);
    run((struct fixture){ .change = replace_dns, .change_at = 1000, .block = dns_read, .stop = 5000 },
        "stage=path_changed dhcp=1 ipv4=1 dns=0 timeout=0");
    assert(sim.queries == 2 && !sim.requests && sim.notes == 2);
    assert(sim.note_at[0] == 2000 && sim.note_at[1] == 4000 && strstr(sim.logs[1], "timeout=1"));
    run((struct fixture){ .bad_page = true, .stop = 7000 }, "stage=content");
    assert(sim.queries == 3 && sim.requests == 3 && sim.notes == 1);
    run((struct fixture){ .stop = 61000 }, "stage=online");
    assert(sim.requests == 2 && sim.queries == 2 && sim.notes == 2);
    assert(sim.request_at[1] == 60000);
}

static void check_content(void)
{
#define CHECK_PAGE(text) success_page(text, sizeof(text) - 1)
    assert(CHECK_PAGE(REPLY) && CHECK_PAGE("HTTP/1.0 200 OK\r\n\r\n" PAGE "\n"));
    assert(!CHECK_PAGE("HTTP/1.1 302 Redirect\r\n\r\n" PAGE));
    assert(!CHECK_PAGE("HTTP/1.1 200 OK\r\nContent-Length: 69\r\n\r\n" PAGE));
    assert(!CHECK_PAGE("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" PAGE));
    assert(!CHECK_PAGE("HTTP/1.1 200 OK\r\n\r\n" PAGE "\0hidden"));
    assert(!CHECK_PAGE("HTTP/1.1 200 OK\r\n\r\n" PAGE "<form>"));
    assert(!CHECK_PAGE("HTTP/1.1 200 OK\r\n\r\nSuccess"));
    assert(!CHECK_PAGE("HTTP/1.1 200 OK\r\n\r\n<HTML>"));
    uint8_t packet[128];
    int size = (int)dns_reply(packet);
    uint16_t id = ns_get16(packet);
    struct in_addr peer;
    assert(dns_answer(packet, size, id, 0, &peer) && peer.s_addr == ip("17.1.2.3").s_addr);
    for (int n = 0; n < size; ++n) assert(!dns_answer(packet, n, id, 0, &peer));
    assert(!dns_answer(packet, size, id + 1, 0, &peer));
    packet[2] |= 2;
    assert(!dns_answer(packet, size, id, 0, &peer));
    packet[2] &= ~2;
    packet[13] = 'b';
    assert(!dns_answer(packet, size, id, 0, &peer));
    packet[13] = 'c';
    packet[size - 4] = 10;
    assert(!dns_answer(packet, size, id, 0, &peer));
    packet[size - 4] = 17;
    packet[66] = 'z';
    packet[70] = 12;
    assert(!dns_answer(packet, size, id, 0, &peer));
}

static void check_lan_discovery(void)
{
    radxa_q8b_lan_net(NULL);
    run((struct fixture){ .lan = true, .cancel = 1 }, NULL);
    assert(!sim.lookups);
    run((struct fixture){ .lan = true }, "port=1 stage=online");
    assert(sim.notes == 2 && sim.requests == 1 && !sim.port0_scopes);
    assert(!strcmp(sim.logs[0], "[q8b-lan] port=1 stage=online iface=1 link=1 dhcp=1 ipv4=1 "
                               "bound=1 dns=1 http=200 content=1 tx=106 rx=107 timeout=0 "
                               "online=1 probes=1 errors=0"));
    assert(!strcmp(sim.logs[1], "[q8b-lan] port=0 stage=link iface=1 link=0 dhcp=0 ipv4=0 "
                               "bound=0 dns=0 http=0 content=0 tx=0 rx=0 timeout=0 "
                               "online=0 probes=0 errors=0"));

    run((struct fixture){ .lan = true, .link_down = true, .port0_up = true }, "port=1 stage=link");
    assert(sim.notes == 2 && strstr(sim.logs[1], "port=0 stage=online"));
    assert(sim.port0_scopes == 2 && sim.scoped == 2 && sim.requests == 1);
    run((struct fixture){ .lan = true, .invalid_link = true }, "port=1 stage=link iface=1 link=0");
    assert(!sim.leases && !sim.sockets);

    const struct fixture missing[] = {
        { .lan = true, .transport_tag = CFSTR("TC9563-10") },
        { .lan = true, .transport_tag = CFSTR("AX210-PCIe") },
        { .lan = true, .other_class = true },
        { .lan = true, .other_interface = true },
        { .lan = true, .stale_index = true },
        { .lan = true, .duplicate_tag = true },
    };
    for (size_t i = 0; i < sizeof missing / sizeof missing[0]; ++i) {
        run(missing[i], "port=1 stage=interface iface=0 link=0");
        assert(!sim.sockets && !sim.leases && !sim.refreshes);
    }
    run((struct fixture){ .lan = true, .no_ipv4 = true }, "stage=ipv4 iface=1 link=1 dhcp=0 ipv4=0");
    assert(!sim.leases && !sim.sockets);
    run((struct fixture){ .lan = true, .wrong_device = true }, "stage=dhcp iface=1 link=1 dhcp=0 ipv4=1");
    assert(!sim.leases && !sim.sockets);
    run((struct fixture){ .lan = true, .stale = true }, "stage=dhcp");
    assert(!sim.leases && !sim.sockets);
    run((struct fixture){ .lan = true, .expired = true }, "stage=dhcp");
    assert(sim.leases && !sim.options && !sim.sockets);
    run((struct fixture){ .lan = true, .no_lease = true, .same_source = true, .stop = 66000 }, "stage=dhcp");
    assert(sim.refreshes == 3 && !sim.sockets);
    run((struct fixture){ .lan = true, .no_dns = true, .same_source = true }, "stage=resolver");
    assert(strstr(sim.logs[0], "dhcp=1 ipv4=1 bound=0 dns=0") && !sim.sockets);
    run((struct fixture){ .lan = true, .wrong_dns = true, .same_source = true }, "stage=resolver");
    assert(sim.leases && !sim.sockets);
}

static void check_lan_probes(void)
{
    // An unreachable primary may never borrow a successful spare or Wi-Fi path.
    run((struct fixture){ .lan = true, .port0_up = true, .dhcp_dns = true, .no_route = true,
                          .stop = 7000 }, "port=1 stage=dns");
    assert(sim.notes == 4 && sim.requests == 1 && sim.queries == 1 && sim.port0_scopes == 2);
    assert(strstr(sim.logs[0], "bound=1 dns=0") && strstr(sim.logs[0], "timeout=0 online=0 probes=1 errors=1"));
    assert(strstr(sim.logs[1], "port=0 stage=online") && strstr(sim.logs[1], "probes=1 errors=0"));
    assert(sim.note_at[2] == 2000 && sim.note_at[3] == 6000);
    assert(strstr(sim.logs[3], "port=1 stage=dns") && strstr(sim.logs[3], "probes=3 errors=3"));
    run((struct fixture){ .same_source = true, .no_route = true, .dhcp_dns = true }, "stage=dns");
    assert(!sim.queries && !sim.requests && sim.scoped == 1);

    // Port 0 comes up just before port 1 is due and stalls for the full HTTP
    // budget. Its failure must leave port 1's counters and freshness intact.
    run((struct fixture){ .lan = true, .stalled_port0_at = 48000, .stop = 55000 }, "port=1 stage=online");
    assert(sim.requests == 2 && sim.request_at[1] == 54000 && sim.queries == 3 && sim.notes == 7);
    assert(strstr(sim.logs[5], "port=0 stage=http") && strstr(sim.logs[5], "timeout=1 online=0 probes=1 errors=1"));
    assert(strstr(sim.logs[6], "port=1 stage=online") && strstr(sim.logs[6], "probes=2 errors=0"));

    run((struct fixture){ .lan = true, .reject_scope = true }, "stage=dns");
    assert(strstr(sim.logs[0], "bound=0 dns=0") && !sim.bound && !sim.connects);
    run((struct fixture){ .lan = true, .reject_bind = true }, "stage=dns");
    assert(strstr(sim.logs[0], "bound=0 dns=0") && sim.bound == 1 && !sim.connects);
    run((struct fixture){ .lan = true, .connect_error = true }, "stage=http");
    assert(strstr(sim.logs[0], "bound=1 dns=1 http=0") && !sim.requests && sim.queries == 1);
    run((struct fixture){ .lan = true, .bad_page = true }, "stage=content");
    assert(strstr(sim.logs[0], "online=0 probes=1 errors=1") && sim.requests == 1);
    run((struct fixture){ .lan = true, .block = dns_read, .stop = dns_ms + 1000 }, "stage=dns");
    assert(strstr(sim.logs[0], "timeout=1 online=0 probes=1 errors=1") && !sim.requests);
    run((struct fixture){ .lan = true, .block = http_read, .stop = http_ms + 1000 }, "stage=http");
    assert(strstr(sim.logs[0], "timeout=1 online=0 probes=1 errors=1") && sim.requests == 1);
    run((struct fixture){ .lan = true, .block = http_read, .cancel_io = true }, NULL);
    assert(sim.closes == 2 && sim.requests == 1);

    for (enum path_update change = replace_address; change <= replace_index; ++change) {
        run((struct fixture){ .lan = true, .change = change, .dhcp_dns = true }, "stage=path_changed");
        assert(strstr(sim.logs[0], "bound=0 dns=0") && strstr(sim.logs[0], "probes=1 errors=1"));
        assert(sim.notes == 3 && sim.requests == 2 && sim.request_at[1] == 0);
        assert(strstr(sim.logs[2], "online=1 probes=2 errors=1"));
    }
    run((struct fixture){ .lan = true, .change = drop_link }, "stage=link");
    assert(sim.requests == 1 && strstr(sim.logs[0], "online=0 probes=1 errors=1"));
    run((struct fixture){ .lan = true, .reconnect = true, .stop = 4000 }, "stage=online");
    assert(sim.notes == 4 && sim.requests == 2 && sim.request_at[1] == 3000);
    assert(strstr(sim.logs[2], "port=1 stage=link") && strstr(sim.logs[3], "online=1 probes=2 errors=0"));
}

static void check_lan_poll_changes(void)
{
    // Each change invalidates only port 1. Retry immediately, then start its
    // next success interval at the replacement probe, independent of port 0.
    for (enum path_update change = replace_address; change <= replace_index; ++change) {
        run((struct fixture){ .lan = true, .port0_up = true, .dhcp_dns = true,
                              .change = change, .change_at = 1000, .stop = lan_recheck_ms + 2000 },
            "port=1 stage=online");
        assert(sim.notes == 6 && sim.queries == 5 && sim.requests == 5 && sim.port0_scopes == 4);
        assert(sim.note_at[2] == 1000 && sim.request_at[2] == 1000);
        assert(!strcmp(sim.logs[2], "[q8b-lan] port=1 stage=path_changed iface=1 link=1 dhcp=1 ipv4=1 "
                                    "bound=0 dns=0 http=0 content=0 tx=0 rx=0 timeout=0 "
                                    "online=0 probes=1 errors=0"));
        assert(strstr(sim.logs[3], "port=1 stage=online") && strstr(sim.logs[3], "probes=2 errors=0"));
        assert(sim.request_at[3] == lan_recheck_ms && strstr(sim.logs[4], "port=0 stage=online"));
        assert(sim.request_at[4] == lan_recheck_ms + 1000 && strstr(sim.logs[5], "port=1 stage=online"));
        assert(strstr(sim.logs[5], "probes=3 errors=0"));
    }

    // Service DNS can also change exactly when both ports are due.
    run((struct fixture){ .lan = true, .port0_up = true, .change = replace_dns,
                          .change_at = lan_recheck_ms, .stop = lan_recheck_ms + 1000 }, "stage=online");
    assert(sim.notes == 5 && sim.requests == 4 && sim.queries == 4);
    assert(strstr(sim.logs[2], "port=1 stage=path_changed") && strstr(sim.logs[2], "probes=1 errors=0"));
    assert(strstr(sim.logs[3], "port=0 stage=online") && strstr(sim.logs[4], "port=1 stage=online"));

    // A previous failure already broke the streak. Only reset its backoff.
    run((struct fixture){ .lan = true, .bad_page = true, .change = replace_address,
                          .change_at = 1000, .stop = 2000 }, "stage=content");
    assert(sim.notes == 3 && sim.requests == 2 && sim.request_at[1] == 1000);
    assert(strstr(sim.logs[2], "stage=content") && strstr(sim.logs[2], "probes=2 errors=2"));
}

static void commission(struct fixture fixture)
{
    sim = fixture;
    sim.lan = sim.commission = true;
    // The watchdog must remain armed past the job's own three-minute limit.
    if (!sim.stop) sim.stop = sim.now + 181000;
    radxa_q8b_lan_commission(&sim.cancel);
    check_released();
    if (fixture.stop) assert(sim.cancel && sim.now == fixture.stop);
    else assert(!sim.cancel && sim.now == fixture.now + 180000);
}

static bool noted(uint64_t at, const char *text)
{
    for (unsigned i = 0; i < sim.notes; ++i)
        if (sim.note_at[i] == at && strstr(sim.logs[i], text)) return true;
    return false;
}

static void check_wifi_commission(void)
{
    sim = (struct fixture){ .transport_tag = CFSTR("AX210-PCIe"), .now = 7000, .stop = 188000 };
    qcom_macos_wifi_commission(&sim.cancel);
    check_released();
    assert(sim.now == 187000 && !sim.cancel && !sim.refreshes && !sim.calls[lock_prefs]);
    assert(sim.requests == 3 && sim.queries == 3 && sim.bound == 6 && sim.scoped == 6);
    assert(noted(7000, "stage=online") && noted(127000, "stage=online"));

    sim = (struct fixture){ .no_lease = true, .stop = 66000 };
    qcom_macos_wifi_commission(&sim.cancel);
    check_released();
    assert(sim.cancel && sim.now == 66000 && !sim.refreshes && !sim.calls[lock_prefs] && !sim.sockets);
    assert(noted(0, "stage=dhcp"));
}

static void check_lan_commission(void)
{
    radxa_q8b_lan_commission(NULL);
    commission((struct fixture){ .admin_down = true, .link_down = true, .stop = 19900 });
    assert(!sim.calls[lock_prefs] && !sim.refreshes && !sim.sockets);

    // A new device may acquire the same BSD name while preferences are read.
    commission((struct fixture){ .link_down = true, .replace_during_lock = true, .stop = 21000 });
    assert(noted(20000, "port=1 service=unavailable") && !sim.calls[create_service] && !sim.refreshes);

    // A live link without a lease would normally trigger periodic DHCP refreshes.
    const enum service_config preserve[] = { disabled_service, manual_ipv4, no_ipv4_protocol, disabled_ipv4 };
    for (size_t i = 0; i < sizeof preserve / sizeof preserve[0]; ++i) {
        commission((struct fixture){ .service = preserve[i], .no_lease = true, .stop = 66000 });
        assert(noted(20000, preserve[i] == disabled_service ? "port=1 service=disabled" : "port=1 service=manual"));
        assert(noted(20000, "port=0 service=disabled"));
        assert(sim.service == preserve[i] && sim.calls[lock_prefs] == 2);
        assert(!sim.calls[create_service] && !sim.refreshes && !sim.sockets);
    }

    commission((struct fixture){ .admin_down = true, .link_down = true });
    assert(noted(20000, "port=1 service=created up=0 running=0 result=0"));
    assert(noted(21000, "port=1 stage=online") && sim.requests == 4);
    assert(sim.service == dhcp_ipv4 && !sim.refreshes && !sim.port0_scopes);
    for (enum pref_step step = create_service; step <= apply_prefs; ++step) assert(sim.calls[step] == 1);

    commission((struct fixture){ .service = dhcp_ipv4, .admin_down = true, .link_down = true, .stop = 22000 });
    assert(noted(20000, "port=1 service=refresh up=0 running=0 result=0"));
    assert(sim.refreshes == 1 && !sim.calls[create_service] && noted(21000, "port=1 stage=online"));
    commission((struct fixture){ .service = dhcp_ipv4, .no_ipv4 = true, .stop = 28000 });
    assert(noted(20000, "port=1 service=dhcp up=1 running=1 result=0"));
    assert(sim.refreshes == 1 && !sim.calls[create_service] && noted(27000, "port=1 stage=online"));

    // Start after boot with both ports online to check the relative deadline.
    commission((struct fixture){ .port0_up = true, .now = 4500 });
    assert(noted(4500, "primary=1") && noted(4500, "primary=0"));
    assert(!sim.calls[lock_prefs] && !sim.refreshes && sim.requests == 8 && sim.queries == 8);
    assert(sim.port0_scopes == 8 && sim.request_at[7] == 4500 + 3 * lan_recheck_ms);
    commission((struct fixture){ .no_gateway = true, .stop = 1000 });
    assert(noted(0, "primary=0") && !noted(0, "primary=1"));
    // A second jack coming up just before exit must share the original budget.
    commission((struct fixture){ .stalled_port0_at = 179000 });
    assert(sim.port0_scopes && sim.now == 180000);
}

static void check_lan_retries(void)
{
    commission((struct fixture){ .service = dhcp_ipv4, .admin_down = true, .link_down = true,
                                 .fail_refresh = true, .stop = 32000 });
    assert(noted(20000, "port=1 service=failed") && noted(30000, "port=1 service=refresh"));
    assert(sim.refreshes == 2 && noted(31000, "port=1 stage=online"));
    for (enum pref_step fail = lock_prefs; fail <= apply_prefs; ++fail) {
        commission((struct fixture){ .admin_down = true, .link_down = true, .fail_once = fail, .stop = 32000 });
        assert(noted(20000, fail == lock_prefs ? "port=1 service=unavailable" : "port=1 service=failed"));
        assert(noted(20000, "up=0 running=0 result=1001"));
        assert(noted(20000, "port=0 service=disabled") && sim.calls[lock_prefs] == 3);
        // An apply failure leaves a committed service for the retry to find.
        if (fail == apply_prefs) {
            assert(sim.calls[create_service] == 1 && sim.calls[commit_prefs] == 1);
            assert(noted(30000, "port=1 service=refresh") && sim.refreshes == 1);
        } else {
            assert(noted(30000, "port=1 service=created") && !sim.refreshes);
            assert(sim.calls[create_service] == (fail == lock_prefs ? 1u : 2u));
        }
        assert(sim.calls[apply_prefs] == 1 && sim.service == dhcp_ipv4);
        assert(noted(31000, "port=1 stage=online") && sim.requests == 1);
    }
}

static void *parallel_lan(void *unused)
{
    (void)unused;
    run((struct fixture){ .lan = true, .port0_up = true, .same_source = true, .dhcp_dns = true,
                          .truncated = true, .stop = 61000 }, "port=1 stage=online");
    assert(sim.notes == 4 && sim.requests == 4 && sim.queries == 4);
    assert(sim.scoped == 12 && sim.port0_scopes == 6 && sim.bound == 12);
    assert(sim.request_at[2] == 49000 && sim.request_at[3] == 49000);
    assert(strstr(sim.logs[2], "port=1 stage=online") && strstr(sim.logs[2], "probes=2 errors=0"));
    assert(strstr(sim.logs[3], "port=0 stage=online") && strstr(sim.logs[3], "probes=2 errors=0"));
    return NULL;
}

static void check_parallel(void)
{
    // The same source appears under both services. Give each worker a stale
    // DNS entity, a distinct lease option, and truncated DNS requiring TCP.
    pthread_t worker;
    assert(pthread_create(&worker, NULL, parallel_lan, NULL) == 0);
    run((struct fixture){ .same_source = true, .dhcp_dns = true, .truncated = true, .stop = 61000 },
        "stage=online");
    assert(sim.notes == 2 && sim.requests == 2 && sim.queries == 2);
    assert(sim.scoped == 6 && sim.bound == 6 && sim.request_at[1] == 60000);
    assert(pthread_join(worker, NULL) == 0);
}

int main(void)
{
    lease_date = CFDateCreate(NULL, 0);
    lease_end = CFDateCreate(NULL, 2);
    check_states();
    check_candidates();
    check_transport();
    check_path_changes();
    check_content();
    check_lan_discovery();
    check_lan_probes();
    check_lan_poll_changes();
    check_lan_commission();
    check_wifi_commission();
    check_lan_retries();
    check_parallel();
    CFRelease(lease_end);
    CFRelease(lease_date);
    puts("[q8b-net] offline tests passed");
    return 0;
}
