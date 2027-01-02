// SPDX-License-Identifier: MIT
// Build the one-shot QcomMacosNet helper or the QcomMacosRadio diagnostic workers.
#ifndef QCOM_MACOS_NETWORK_SETUP
#define QCOM_MACOS_NETWORK_SETUP 0
#endif

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOBSD.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkController.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <errno.h>
#include <sys/socket.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "qcom_macos_radio_transport.h"

#if QCOM_MACOS_NETWORK_SETUP
#define PREFERENCES_NAME CFSTR("QcomMacosNet")
#else
#include "qcom_macos_radio_net.h"
#include <SystemConfiguration/SCDynamicStoreCopyDHCPInfo.h>
#include <arpa/inet.h>
#include <arpa/nameser.h>
#include <fcntl.h>
#include <net/if_media.h>
#include <stdlib.h>

extern void qcom_macos_radio_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define PREFERENCES_NAME CFSTR("QcomMacosRadio")
#define PROBE_HOST "captive.apple.com"
enum {
    max_servers = 3, poll_slice_ms = 100, dns_ms = 2000, http_ms = 5000,
    recheck_ms = 60000,
    // The two LAN ports share a worker. Leave room for a full transaction
    // on the other jack before the normal one-minute recheck falls due.
    lan_recheck_ms = recheck_ms - max_servers * dns_ms - http_ms
};
#endif

enum { restore_ms = 20000, commission_ms = 180000 };
enum transport { tc9563_0 = 0, tc9563_1 = 1, wifi_port };

struct path {
    enum transport port;
    char name[IFNAMSIZ];
    unsigned index;
    unsigned flags;
#if !QCOM_MACOS_NETWORK_SETUP
    struct in_addr source;
    struct in_addr servers[max_servers];
    unsigned count;
#endif
};

enum stage {
    wait_interface, wait_link, wait_ipv4, wait_dhcp, wait_resolver,
    path_changed, probe_dns, probe_http, bad_content, online
};

static uint64_t now_ms(void)
{
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1000000;
}

static bool ethernet_name(const char *name)
{
    if (!name || strncmp(name, "en", 2) || !name[2]) return false;
    size_t length = strnlen(name, IFNAMSIZ);
    return length < IFNAMSIZ && strspn(name + 2, "0123456789") == length - 2;
}

// Resolve the exact BSD name back to the registered interface. Its immediate
// provider owns both QcomMacosTransport and the link bits published by setLinkStatus.
static enum stage port_state(const char *name, enum transport port)
{
    CFMutableDictionaryRef match = IOBSDNameMatching(kIOMainPortDefault, 0, name);
    if (!match) return wait_interface;
    io_service_t interface = IOServiceGetMatchingService(kIOMainPortDefault, match);
    if (!interface) return wait_interface;
    io_registry_entry_t controller = IO_OBJECT_NULL;
    bool found = IOObjectConformsTo(interface, kIOEthernetInterfaceClass) &&
                 IORegistryEntryGetParentEntry(interface, kIOServicePlane, &controller) == KERN_SUCCESS;
    IOObjectRelease(interface);
    if (!found || !controller) return wait_interface;

    enum stage result = wait_interface;
    CFTypeRef transport = IORegistryEntryCreateCFProperty(controller, CFSTR("QcomMacosTransport"), NULL, 0);
    bool wireless = port == wifi_port;
    bool matched;
    if (wireless) {
        matched = qcom_macos_is_wifi_transport(transport);
    } else {
        CFStringRef tag = port == tc9563_0 ? CFSTR("TC9563-0") : CFSTR("TC9563-1");
        matched = transport && CFEqual(transport, tag);
    }
    if (matched && IOObjectConformsTo(controller, wireless ? "QcomMacosEthernet" : kIOEthernetControllerClass)) {
        result = wait_link;
#if !QCOM_MACOS_NETWORK_SETUP
        CFTypeRef link = IORegistryEntryCreateCFProperty(controller, CFSTR(kIOLinkStatus), NULL, 0);
        int bits = 0;
        const int active = IFM_AVALID | IFM_ACTIVE;
        if (link && CFGetTypeID(link) == CFNumberGetTypeID() &&
            CFNumberGetValue(link, kCFNumberIntType, &bits) && (bits & active) == active)
            result = wait_ipv4;
        if (link) CFRelease(link);
#endif
    }
    if (transport) CFRelease(transport);
    IOObjectRelease(controller);
    return result;
}

// The BSD unit number is assigned at boot. Reject ambiguous transport tags
// and stale indices before looking up a service, even with the cable unplugged.
static enum stage find_port(struct path *path, const struct ifaddrs *list)
{
    enum stage result = wait_interface;
    for (const struct ifaddrs *it = list; it; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_LINK || !ethernet_name(it->ifa_name))
            continue;
        enum stage state = port_state(it->ifa_name, path->port);
        if (state == wait_interface) continue;
        unsigned index = ((const struct sockaddr_dl *)it->ifa_addr)->sdl_index;
        if (path->index || !index || if_nametoindex(it->ifa_name) != index) return wait_interface;
        strlcpy(path->name, it->ifa_name, sizeof path->name);
        path->index = index;
        path->flags = it->ifa_flags;
        result = state;
    }
    return result;
}

static CFTypeRef field(CFDictionaryRef dict, CFStringRef key, CFTypeID type)
{
    if (!dict || CFGetTypeID(dict) != CFDictionaryGetTypeID()) return NULL;
    CFTypeRef value = CFDictionaryGetValue(dict, key);
    return value && CFGetTypeID(value) == type ? value : NULL;
}

#if !QCOM_MACOS_NETWORK_SETUP
static bool unicast(struct in_addr address)
{
    uint32_t ip = ntohl(address.s_addr);
    return (ip >> 24) && !IN_LOOPBACK(ip) && !IN_LINKLOCAL(ip) &&
           !IN_MULTICAST(ip) && !IN_BADCLASS(ip);
}

static bool address_at(CFArrayRef addresses, CFIndex i, struct in_addr *out)
{
    CFStringRef text = CFArrayGetValueAtIndex(addresses, i);
    char buf[INET_ADDRSTRLEN];
    return CFGetTypeID(text) == CFStringGetTypeID() &&
           CFStringGetCString(text, buf, sizeof buf, kCFStringEncodingASCII) &&
           inet_pton(AF_INET, buf, out) == 1 && unicast(*out);
}

static void read_servers(struct path *path, SCDynamicStoreRef store, CFStringRef service,
                         CFStringRef name, CFDictionaryRef lease)
{
    // Option 6 belongs to this lease. A service DNS entity can still contain
    // the previous network's servers while configd publishes a new lease.
    CFDataRef option = DHCPInfoGetOptionData(lease, 6);
    if (option) {
        CFIndex size = CFDataGetLength(option);
        if (size % 4) return;
        for (CFIndex i = 0; i < size && path->count < max_servers; i += 4) {
            struct in_addr server;
            memcpy(&server, CFDataGetBytePtr(option) + i, sizeof server);
            if (unicast(server)) path->servers[path->count++] = server;
        }
        return;
    }

    // When the option is absent, only accept DNS on the same IPv4 service.
    CFStringRef key = SCDynamicStoreKeyCreateNetworkServiceEntity(
        NULL, kSCDynamicStoreDomainState, service, kSCEntNetDNS);
    if (!key) return;
    CFDictionaryRef dns = SCDynamicStoreCopyValue(store, key);
    CFRelease(key);
    CFArrayRef servers = field(dns, kSCPropNetDNSServerAddresses, CFArrayGetTypeID());
    CFTypeRef device = servers ? CFDictionaryGetValue(dns, kSCPropInterfaceName) : NULL;
    if (servers && (!device || CFEqual(device, name))) {
        for (CFIndex i = 0; i < CFArrayGetCount(servers) && path->count < max_servers; ++i)
            if (address_at(servers, i, &path->servers[path->count])) ++path->count;
    }
    if (dns) CFRelease(dns);
}

static bool service_matches(CFDictionaryRef ipv4, CFStringRef name, struct in_addr source)
{
    CFStringRef device = field(ipv4, kSCPropInterfaceName, CFStringGetTypeID());
    CFArrayRef addresses = field(ipv4, kSCPropNetIPv4Addresses, CFArrayGetTypeID());
    if (!device || !CFEqual(device, name) || !addresses) return false;
    for (CFIndex i = 0; i < CFArrayGetCount(addresses); ++i) {
        struct in_addr address;
        if (address_at(addresses, i, &address) && address.s_addr == source.s_addr) return true;
    }
    return false;
}

static enum stage read_lease(struct path *path, SCDynamicStoreRef store, CFStringRef service,
                             CFStringRef name)
{
    CFDictionaryRef lease = SCDynamicStoreCopyDHCPInfo(store, service);
    if (!lease) return wait_dhcp;
    CFDateRef expires = DHCPInfoGetLeaseExpirationTime(lease);
    bool active = DHCPInfoGetLeaseStartTime(lease) &&
                  (!expires || CFDateGetAbsoluteTime(expires) > CFAbsoluteTimeGetCurrent());
    if (active) read_servers(path, store, service, name, lease);
    CFRelease(lease);
    if (!active) return wait_dhcp;
    return path->count ? probe_dns : wait_resolver;
}

// Require the state service to own the IPv4 address observed by getifaddrs.
static enum stage lease_state(struct path *path)
{
    SCDynamicStoreRef store = SCDynamicStoreCreate(NULL, CFSTR("QcomMacosRadio"), NULL, NULL);
    if (!store) return wait_dhcp;
    CFArrayRef keys = SCDynamicStoreCopyKeyList(store, CFSTR("^State:/Network/Service/[^/]+/IPv4$"));
    CFStringRef name = CFStringCreateWithCString(NULL, path->name, kCFStringEncodingASCII);
    enum stage result = wait_dhcp;
    for (CFIndex i = 0; keys && name && i < CFArrayGetCount(keys); ++i) {
        CFStringRef key = CFArrayGetValueAtIndex(keys, i);
        CFDictionaryRef ipv4 = SCDynamicStoreCopyValue(store, key);
        bool matches = service_matches(ipv4, name, path->source);
        if (ipv4) CFRelease(ipv4);
        if (!matches) continue;

        CFArrayRef parts = CFStringCreateArrayBySeparatingStrings(NULL, key, CFSTR("/"));
        if (!parts) continue;
        if (CFArrayGetCount(parts) == 5) {
            enum stage state = read_lease(path, store, CFArrayGetValueAtIndex(parts, 3), name);
            if (state > result) result = state;
        }
        CFRelease(parts);
        if (result == probe_dns) break;
    }
    if (name) CFRelease(name);
    if (keys) CFRelease(keys);
    CFRelease(store);
    return result;
}

static enum stage inspect(struct path *path)
{
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) != 0) return wait_interface;
    enum stage result = find_port(path, list);
    if (result == wait_ipv4) {
        const unsigned up = IFF_UP | IFF_RUNNING;
        for (const struct ifaddrs *it = list; it; it = it->ifa_next) {
            if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET ||
                (it->ifa_flags & up) != up || (it->ifa_flags & IFF_LOOPBACK) ||
                strcmp(it->ifa_name, path->name) != 0) continue;
            // Keep the best lease and its source together while checking aliases.
            struct path candidate = *path;
            candidate.source = ((const struct sockaddr_in *)it->ifa_addr)->sin_addr;
            if (!unicast(candidate.source)) continue;
            enum stage state = lease_state(&candidate);
            if (state > result) {
                *path = candidate;
                result = state;
            }
            if (result == probe_dns) break;
        }
    }
    freeifaddrs(list);
    return result;
}
#endif

static bool same_interface(const struct path *path)
{
    return if_nametoindex(path->name) == path->index &&
           port_state(path->name, path->port) != wait_interface;
}

static SCNetworkInterfaceRef copy_interface(const struct path *path)
{
    CFArrayRef interfaces = SCNetworkInterfaceCopyAll();
    if (!interfaces) return NULL;
    SCNetworkInterfaceRef found = NULL;
    for (CFIndex i = 0; i < CFArrayGetCount(interfaces); ++i) {
        SCNetworkInterfaceRef interface = CFArrayGetValueAtIndex(interfaces, i);
        CFStringRef name = SCNetworkInterfaceGetBSDName(interface);
        char buf[IFNAMSIZ];
        if (name && CFStringGetCString(name, buf, sizeof buf, kCFStringEncodingASCII) &&
            strcmp(buf, path->name) == 0 && same_interface(path)) {
            found = (SCNetworkInterfaceRef)CFRetain(interface);
            break;
        }
    }
    CFRelease(interfaces);
    return found;
}

#if !QCOM_MACOS_NETWORK_SETUP
static void refresh_dhcp(const struct path *path)
{
    SCNetworkInterfaceRef interface = copy_interface(path);
    if (!interface) return;
    if (port_state(path->name, path->port) == wait_ipv4)
        SCNetworkInterfaceForceConfigurationRefresh(interface);
    CFRelease(interface);
}
#endif

// A migrated location may still describe Ethernet at the BSD unit now used
// by native Wi-Fi. Check all services of the actual interface type before
// allowing an interface-wide DHCP refresh.
static const char *current_service(CFArrayRef services, CFStringRef name, CFStringRef type)
{
    const char *state = "missing";
    for (CFIndex i = 0; i < CFArrayGetCount(services); ++i) {
        SCNetworkServiceRef service = CFArrayGetValueAtIndex(services, i);
        SCNetworkInterfaceRef interface = SCNetworkServiceGetInterface(service);
        CFStringRef device = interface ? SCNetworkInterfaceGetBSDName(interface) : NULL;
        if (!device || !CFEqual(name, device)) continue;
        CFStringRef service_type = SCNetworkInterfaceGetInterfaceType(interface);
        if (!service_type || !CFEqual(type, service_type)) continue;
        if (!SCNetworkServiceGetEnabled(service)) return "disabled";
        SCNetworkProtocolRef ipv4 = SCNetworkServiceCopyProtocol(service, kSCNetworkProtocolTypeIPv4);
        if (!ipv4) return "manual";
        CFDictionaryRef config = SCNetworkProtocolGetConfiguration(ipv4);
        CFStringRef method = field(config, kSCPropNetIPv4ConfigMethod, CFStringGetTypeID());
        bool dhcp = SCNetworkProtocolGetEnabled(ipv4) && method &&
                    CFEqual(method, kSCValNetIPv4ConfigMethodDHCP);
        CFRelease(ipv4);
        if (!dhcp) return "manual";
        state = "dhcp";
    }
    return state;
}

static const char *configure_service(const struct path *path, int *error, bool *apply_pending)
{
    const char *state = "unavailable";
    SCNetworkInterfaceRef interface = copy_interface(path);
    if (!interface) return state;
    CFStringRef type = SCNetworkInterfaceGetInterfaceType(interface);
    SCPreferencesRef prefs = NULL;
    SCNetworkSetRef set = NULL;
    CFArrayRef services = NULL;
    bool locked = false;
    CFStringRef expected = path->port == wifi_port ? kSCNetworkInterfaceTypeIEEE80211
                                                  : kSCNetworkInterfaceTypeEthernet;
    if (!type || !CFEqual(type, expected)) goto out;
    // Setup Assistant can own the lock or create the current location while
    // interfaces register. Read a fresh snapshot only after acquiring the lock.
    prefs = SCPreferencesCreate(NULL, PREFERENCES_NAME, NULL);
    if (!prefs || !(locked = SCPreferencesLock(prefs, false))) goto out;
    set = SCNetworkSetCopyCurrent(prefs);
    if (!set || !(services = SCNetworkSetCopyServices(set))) goto out;
    if (!same_interface(path)) goto out;
    state = current_service(services, SCNetworkInterfaceGetBSDName(interface), type);
    if (!strcmp(state, "missing")) {
        SCNetworkServiceRef service = SCNetworkServiceCreate(prefs, interface);
        bool ok = service && SCNetworkServiceEstablishDefaultConfiguration(service) &&
                  SCNetworkSetAddService(set, service) && SCPreferencesCommitChanges(prefs);
        if (!ok) *error = SCError();
        if (service) CFRelease(service);
        state = ok ? "created" : "failed";
    }
    // A failed apply can leave a committed service, including native Wi-Fi.
    // Retry the notification against the current preferences without recreating it.
    if (!strcmp(state, "created") || (apply_pending && *apply_pending && !strcmp(state, "dhcp"))) {
        bool applied = SCPreferencesApplyChanges(prefs);
        if (apply_pending) *apply_pending = !applied;
        if (!applied) {
            *error = SCError();
            state = "failed";
        }
    }
out:
    if (!strcmp(state, "unavailable")) *error = SCError();
    if (services) CFRelease(services);
    if (set) CFRelease(set);
    if (locked) SCPreferencesUnlock(prefs);
    if (prefs) CFRelease(prefs);
    if (path->port != wifi_port && !strcmp(state, "dhcp") && !(path->flags & IFF_UP)) {
        if (!same_interface(path)) {
            state = "unavailable";
        } else if (SCNetworkInterfaceForceConfigurationRefresh(interface)) {
            state = "refresh";
        } else {
            *error = SCError();
            state = "failed";
        }
    }
    CFRelease(interface);
    return state;
}

static bool retry_service(const char *state)
{
    return !strcmp(state, "unavailable") || !strcmp(state, "failed");
}

#if QCOM_MACOS_NETWORK_SETUP
struct setup_port {
    bool seen, done, apply_pending;
};

static void setup_service(enum transport port, struct setup_port *setup, const struct ifaddrs *list)
{
    if (setup->done) return;
    struct path path = { .port = port };
    if (find_port(&path, list) == wait_interface) return;
    setup->seen = true;
    int error = 0;
    const char *state = configure_service(&path, &error, &setup->apply_pending);
    setup->done = !retry_service(state);
}

int main(void)
{
    struct setup_port lan0 = {0}, lan1 = {0}, wifi = {0};
    uint64_t start = now_ms();
    uint64_t until = start + commission_ms;
    uint64_t next = start;
    for (;;) {
        uint64_t now = now_ms();
        if (now >= until) break;
        if (now < next) {
            if (poll(NULL, 0, (int)(next - now)) < 0 && errno != EINTR) return 1;
            continue;
        }

        struct ifaddrs *list = NULL;
        if (getifaddrs(&list) == 0) {
            setup_service(tc9563_1, &lan1, list);
            setup_service(tc9563_0, &lan0, list);
            setup_service(wifi_port, &wifi, list);
            freeifaddrs(list);
            if (lan0.done && lan1.done && wifi.done) return 0;
        }
        next = now + 5000;
        if (next > until) next = until;
    }
    // The E-Key slot is optional. Give a late AX210 the full registration window.
    return lan0.done && lan1.done && !wifi.seen ? 0 : 1;
}
#else
// Network waits share an absolute deadline, including partial I/O and EINTR.
struct deadline {
    const volatile sig_atomic_t *cancel;
    uint64_t end;
};

static struct deadline within(struct deadline session, unsigned milliseconds)
{
    uint64_t end = now_ms() + milliseconds;
    if (end < session.end) session.end = end;
    return session;
}

struct transaction {
    const struct path *path;
    bool bound, timeout;
    size_t received;
};

static bool wait_for(int fd, short events, struct deadline limit)
{
    while (!*limit.cancel) {
        uint64_t now = now_ms();
        if (now >= limit.end) return false;
        int ms = limit.end - now > poll_slice_ms ? poll_slice_ms : (int)(limit.end - now);
        struct pollfd pfd = { .fd = fd, .events = events };
        int rc = poll(&pfd, 1, ms);
        if (rc > 0)
            return !*limit.cancel && !(pfd.revents & POLLNVAL) && now_ms() < limit.end;
        if (rc < 0 && errno != EINTR) break;
    }
    return false;
}

static int connect_bound(struct transaction *io, int type, struct in_addr peer, uint16_t port,
                         struct deadline limit)
{
    if (*limit.cancel || now_ms() >= limit.end) return -1;
    const struct path *path = io->path;
    int fd = socket(AF_INET, type, 0);
    if (fd < 0) return -1;
    int on = 1;
    struct sockaddr_in local = { .sin_len = sizeof local, .sin_family = AF_INET,
                                 .sin_addr = path->source };
    struct sockaddr_in remote = { .sin_len = sizeof remote, .sin_family = AF_INET,
                                  .sin_addr = peer, .sin_port = htons(port) };
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on) < 0 ||
        setsockopt(fd, IPPROTO_IP, IP_BOUND_IF, &path->index, sizeof path->index) < 0 ||
        bind(fd, (struct sockaddr *)&local, sizeof local) < 0) goto fail;
    io->bound = true;
    if (connect(fd, (struct sockaddr *)&remote, sizeof remote) < 0) {
        int error = 0;
        socklen_t size = sizeof error;
        if (errno != EINPROGRESS || !wait_for(fd, POLLOUT, limit) ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0 || error) goto fail;
    }
    return fd;
fail:
    close(fd);
    return -1;
}

static bool send_all(int fd, const void *data, size_t length, struct deadline limit)
{
    const uint8_t *p = data;
    while (length) {
        if (!wait_for(fd, POLLOUT, limit)) return false;
        ssize_t sent = send(fd, p, length, 0);
        if (sent < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (sent <= 0) return false;
        p += sent;
        length -= (size_t)sent;
    }
    return true;
}

static ssize_t receive(int fd, void *data, size_t size, struct deadline limit)
{
    while (wait_for(fd, POLLIN, limit)) {
        ssize_t n = recv(fd, data, size, 0);
        if (n >= 0 || (errno != EINTR && errno != EAGAIN)) return n;
    }
    return -1;
}

static bool read_exact(int fd, uint8_t *data, size_t size, struct deadline limit)
{
    while (size) {
        ssize_t n = receive(fd, data, size, limit);
        if (n <= 0) return false;
        data += n;
        size -= (size_t)n;
    }
    return true;
}

// Exclude local, shared, benchmark and documentation networks from HTTP.
static bool public_address(struct in_addr address)
{
    uint32_t ip = ntohl(address.s_addr);
    return unicast(address) && !IN_PRIVATE(ip) && (ip & 0xffc00000) != 0x64400000 &&
           (ip & 0xfffe0000) != 0xc6120000 && (ip >> 8) != 0xc00000 &&
           (ip >> 8) != 0xc00002 && (ip >> 8) != 0xc63364 && (ip >> 8) != 0xcb0071;
}

static bool dns_answer(const uint8_t *packet, int length, uint16_t id, unsigned attempt,
                       struct in_addr *peer)
{
    ns_msg msg;
    ns_rr rr;
    if (ns_initparse(packet, length, &msg) < 0 || ns_msg_id(msg) != id ||
        !ns_msg_getflag(msg, ns_f_qr) || ns_msg_getflag(msg, ns_f_opcode) ||
        ns_msg_getflag(msg, ns_f_tc) || ns_msg_getflag(msg, ns_f_rcode) ||
        ns_msg_count(msg, ns_s_qd) != 1 || ns_parserr(&msg, ns_s_qd, 0, &rr) < 0 ||
        ns_rr_class(rr) != ns_c_in || ns_rr_type(rr) != ns_t_a ||
        strcasecmp(ns_rr_name(rr), PROBE_HOST) != 0) return false;

    char owner[NS_MAXDNAME] = PROBE_HOST;
    for (unsigned depth = 0; depth < 8; ++depth) {
        struct in_addr addresses[8];
        unsigned count = 0;
        bool alias = false;
        for (int i = 0; i < ns_msg_count(msg, ns_s_an); ++i) {
            if (ns_parserr(&msg, ns_s_an, i, &rr) < 0) return false;
            if (ns_rr_class(rr) != ns_c_in || strcasecmp(ns_rr_name(rr), owner) != 0) continue;
            if (ns_rr_type(rr) == ns_t_cname) {
                int n = ns_name_uncompress(packet, packet + length, ns_rr_rdata(rr),
                                           owner, sizeof owner);
                if (n <= 0 || n != ns_rr_rdlen(rr)) return false;
                alias = true;
                break;
            }
            if (ns_rr_type(rr) != ns_t_a || ns_rr_rdlen(rr) != sizeof(struct in_addr)) continue;
            memcpy(&addresses[count], ns_rr_rdata(rr), sizeof addresses[count]);
            if (!public_address(addresses[count])) continue;
            ++count;
            if (count == sizeof addresses / sizeof addresses[0]) break;
        }
        if (alias) continue;
        if (!count) return false;
        *peer = addresses[attempt % count];
        return true;
    }
    return false;
}

// A connected datagram socket filters replies by server and port. Truncated
// responses use DNS-over-TCP on the same path and within the same deadline.
static bool resolve(struct transaction *io, struct in_addr server, unsigned attempt,
                    struct in_addr *peer, struct deadline limit)
{
    uint8_t frame[2 + NS_PACKETSZ] = {0};
    uint8_t *query = frame + 2;
    uint16_t id = (uint16_t)arc4random();
    ns_put16(id, query);
    ns_put16(0x0100, query + 2); // recursion desired
    ns_put16(1, query + 4);
    int name_len = ns_name_compress(PROBE_HOST, query + NS_HFIXEDSZ,
                                    NS_PACKETSZ - NS_HFIXEDSZ - NS_QFIXEDSZ, NULL, NULL);
    if (name_len < 0) return false;
    size_t end = NS_HFIXEDSZ + (size_t)name_len;
    ns_put16(ns_t_a, query + end);
    ns_put16(ns_c_in, query + end + 2);
    size_t length = end + NS_QFIXEDSZ;
    int fd = connect_bound(io, SOCK_DGRAM, server, 53, limit);
    if (fd < 0) return false;
    uint8_t packet[4096];
    ssize_t n = -1;
    if (send_all(fd, query, length, limit)) {
        do {
            n = receive(fd, packet, sizeof packet, limit);
        } while (n > 0 && (n < NS_HFIXEDSZ || ns_get16(packet) != id));
    }
    close(fd);
    if (n < NS_HFIXEDSZ) return false;
    if ((packet[2] & 0x82) != 0x82) return dns_answer(packet, (int)n, id, attempt, peer);

    fd = connect_bound(io, SOCK_STREAM, server, 53, limit);
    if (fd < 0) return false;
    ns_put16((unsigned)length, frame);
    bool ok = send_all(fd, frame, length + 2, limit) && read_exact(fd, packet, 2, limit);
    if (ok) {
        unsigned size = ns_get16(packet);
        ok = size >= NS_HFIXEDSZ && size <= sizeof packet &&
             read_exact(fd, packet, size, limit) && dns_answer(packet, (int)size, id, attempt, peer);
    }
    close(fd);
    return ok;
}

// HTTP/1.0, identity encoding and close delimit a small, fixed transaction.
// Only the complete success document counts. A redirect, login form, partial
// reply or a page merely containing the word "Success" is a failed probe.
static const char request[] =
    "GET /hotspot-detect.html HTTP/1.0\r\n"
    "Host: " PROBE_HOST "\r\n"
    "Connection: close\r\n"
    "Cache-Control: no-cache\r\n\r\n";

static bool success_page(const char *response, size_t length)
{
    static const char page[] = "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>";
    if (length < 16 || memchr(response, '\0', length) ||
        (strncmp(response, "HTTP/1.0 200 ", 13) && strncmp(response, "HTTP/1.1 200 ", 13))) return false;
    const char *end = response + length;
    const char *line = strstr(response, "\r\n");
    const char *headers = strstr(response, "\r\n\r\n");
    if (!headers || !line) return false;
    const char *body = headers + 4;
    bool has_length = false;
    while (line < headers) {
        const char *start = line + 2;
        line = strstr(start, "\r\n");
        if (!line || !memchr(start, ':', (size_t)(line - start)) ||
            !strncasecmp(start, "Transfer-Encoding:", 18)) return false;
        if (strncasecmp(start, "Content-Length:", 15)) continue;
        if (has_length) return false;
        has_length = true;
        const char *p = start + 15;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p < '0' || *p > '9') return false;
        size_t declared = 0;
        while (*p >= '0' && *p <= '9') {
            declared = declared * 10 + (unsigned)(*p++ - '0');
            if (declared > length) return false;
        }
        while (*p == ' ' || *p == '\t') ++p;
        if (p != line || declared != (size_t)(end - body)) return false;
    }
    while (end > body && (end[-1] == '\r' || end[-1] == '\n')) --end;
    return end - body == sizeof page - 1 && !strncasecmp(body, page, sizeof page - 1);
}

static enum stage http_probe(struct transaction *io, struct in_addr peer, struct deadline limit)
{
    int fd = connect_bound(io, SOCK_STREAM, peer, 80, limit);
    if (fd < 0) return probe_http;
    enum stage result = probe_http;
    char response[8192 + 1];
    size_t used = 0;
    if (send_all(fd, request, sizeof request - 1, limit)) {
        while (used < sizeof response) {
            ssize_t n = receive(fd, response + used, sizeof response - used, limit);
            if (n < 0) break;
            if (n == 0) {
                response[used] = '\0';
                result = success_page(response, used) ? online : bad_content;
                io->received = used;
                break;
            }
            used += (size_t)n;
            if (used == sizeof response) result = bad_content;
        }
    }
    close(fd);
    return result;
}

static bool same_path(const struct path *a, const struct path *b)
{
    return a->port == b->port && a->index == b->index && !strcmp(a->name, b->name) &&
           a->source.s_addr == b->source.s_addr && a->count == b->count &&
           !memcmp(a->servers, b->servers, a->count * sizeof a->servers[0]);
}

static enum stage probe(struct transaction *io, unsigned attempt, struct deadline session)
{
    const struct path *path = io->path;
    for (unsigned i = 0; i < path->count && !*session.cancel && now_ms() < session.end; ++i) {
        struct in_addr peer;
        struct deadline limit = within(session, dns_ms);
        if (!resolve(io, path->servers[i], attempt, &peer, limit)) {
            io->timeout = now_ms() >= limit.end;
            continue;
        }
        limit = within(session, http_ms);
        enum stage result = http_probe(io, peer, limit);
        io->timeout = result == probe_http && now_ms() >= limit.end;
        return result;
    }
    return probe_dns;
}

struct monitor {
    enum transport port;
    struct path previous;
    uint64_t next_probe, next_refresh, next_note;
    unsigned attempt, probes, errors;
    enum stage last;
    uint64_t configure_at;
    bool skip_refresh;
};

static const char *const stages[] = {
    "interface", "link", "ipv4", "dhcp", "resolver", "path_changed",
    "dns", "http", "content", "online"
};

// The bound HTTP probe proves reachability on this jack. Check separately
// which interface configd selected for ordinary IPv4 traffic.
static bool primary_ipv4(const struct path *path)
{
    SCDynamicStoreRef store = SCDynamicStoreCreate(NULL, CFSTR("QcomMacosRadio"), NULL, NULL);
    if (!store) return false;
    CFDictionaryRef global = SCDynamicStoreCopyValue(store, CFSTR("State:/Network/Global/IPv4"));
    CFStringRef name = field(global, kSCDynamicStorePropNetPrimaryInterface, CFStringGetTypeID());
    CFStringRef router = field(global, kSCPropNetIPv4Router, CFStringGetTypeID());
    char device[IFNAMSIZ], gateway[INET_ADDRSTRLEN];
    struct in_addr address;
    bool selected = name && router &&
            CFStringGetCString(name, device, sizeof device, kCFStringEncodingASCII) &&
            !strcmp(device, path->name) && if_nametoindex(device) == path->index &&
            CFStringGetCString(router, gateway, sizeof gateway, kCFStringEncodingASCII) &&
            inet_pton(AF_INET, gateway, &address) == 1 && unicast(address);
    if (global) CFRelease(global);
    CFRelease(store);
    return selected;
}

static void note_lan(const struct monitor *watch, enum stage state, const struct transaction *io,
                     bool commissioning)
{
    bool success = state == online;
    const char *route = "";
    if (commissioning && success)
        route = primary_ipv4(io->path) ? " primary=1" : " primary=0";
    qcom_macos_radio_note("[q8b-lan] port=%u stage=%s iface=%d link=%d dhcp=%d ipv4=%d bound=%d dns=%d "
                   "http=%d content=%d tx=%zu rx=%zu timeout=%d online=%d probes=%u errors=%u%s",
                   (unsigned)watch->port, stages[state], state >= wait_link, state >= wait_ipv4,
                   state >= wait_resolver, state >= wait_dhcp, io->bound, state >= probe_http,
                   success ? 200 : 0, success, success ? sizeof request - 1 : 0,
                   success ? io->received : 0, io->timeout, success, watch->probes, watch->errors, route);
}

// Return true to retry a replacement path immediately. Each port owns its
// lease, success interval, failure backoff and counters, even on a shared LAN.
static bool sample(struct monitor *watch, struct deadline session)
{
    const volatile sig_atomic_t *cancel = session.cancel;
    struct path path = { .port = watch->port };
    enum stage state = inspect(&path);
    if (*cancel || now_ms() >= session.end) return false;
    uint64_t now = now_ms();
    struct transaction io = { .path = &path };
    if (watch->configure_at && now >= watch->configure_at && state >= wait_link && state < probe_dns) {
        int error = 0;
        const char *service = configure_service(&path, &error, NULL);
        qcom_macos_radio_note("[q8b-lan] port=%u service=%s up=%u running=%u result=%d",
                       (unsigned)watch->port, service, !!(path.flags & IFF_UP),
                       !!(path.flags & IFF_RUNNING), error);
        watch->configure_at = retry_service(service) ? now + 10000 : 0;
        watch->skip_refresh = !strcmp(service, "disabled") || !strcmp(service, "manual");
        watch->next_note = now + 5000;
        watch->last = state;
        return false;
    }
    if (!watch->skip_refresh && !watch->configure_at &&
        (state == wait_ipv4 || state == wait_dhcp || state == wait_resolver)) {
        if (!watch->next_refresh) watch->next_refresh = now + 5000;
        if (now >= watch->next_refresh) {
            refresh_dhcp(&path);
            watch->next_refresh = now + 30000;
        }
    } else {
        watch->next_refresh = 0;
    }

    if (state != probe_dns || !same_path(&path, &watch->previous)) {
        watch->next_probe = 0;
        watch->attempt = 0;
        // Break the LAN success streak before probing a replacement path.
        // The poll itself ran no transaction, so both counters stay put.
        if (state == probe_dns && watch->port != wifi_port && watch->last == online)
            state = path_changed;
    }
    bool probed = state == probe_dns;
    if (probed) {
        if (now < watch->next_probe) return false;
        state = probe(&io, watch->attempt, session);
        if (*cancel || now_ms() >= session.end) return false;
        // Re-check the link and lease before attributing bytes to a path.
        struct path current = { .port = watch->port };
        enum stage after = inspect(&current);
        if (*cancel) return false;
        now = now_ms();
        if (after != probe_dns || !same_path(&path, &current)) {
            watch->next_probe = 0;
            watch->attempt = 0;
            state = after == probe_dns ? path_changed : after;
            io = (struct transaction){0};
        } else {
            watch->previous = path;
            if (state == online) {
                watch->attempt = 0;
                watch->next_probe = now + (watch->port == wifi_port ? recheck_ms : lan_recheck_ms);
            } else {
                watch->next_probe = now + (watch->attempt < 3 ? 2000u << watch->attempt : 15000u);
                ++watch->attempt;
            }
        }
        ++watch->probes;
        if (state != online) ++watch->errors;
    }

    bool changed = state != watch->last;
    if (changed || now >= watch->next_note || state == online || (probed && watch->port != wifi_port)) {
        if (watch->port != wifi_port) {
            note_lan(watch, state, &io, session.end != UINT64_MAX);
        } else if (state == online) {
            qcom_macos_radio_note("[q8b-net] stage=online dhcp=1 ipv4=1 dns=1 http=200 content=1 tx=%zu rx=%zu online=1",
                           sizeof request - 1, io.received);
        } else {
            qcom_macos_radio_note("[q8b-net] stage=%s dhcp=%d ipv4=%d dns=%d timeout=%d online=0",
                           stages[state], state >= wait_resolver, state >= wait_dhcp,
                           state >= probe_http, io.timeout);
        }
        watch->next_note = now + 15000;
    }
    watch->last = state;
    return state == path_changed && changed;
}

static void monitor_ports(struct monitor *ports, size_t count, const volatile sig_atomic_t *cancel,
                          uint64_t until)
{
    const struct deadline session = { cancel, until };
    while (cancel && !*cancel && now_ms() < until) {
        bool retry = false;
        for (size_t i = 0; i < count && !*cancel && now_ms() < until; ++i) {
            if (sample(&ports[i], session)) retry = true;
        }
        if (!retry) wait_for(-1, 0, within(session, 1000));
    }
}

void qcom_macos_radio_net(const volatile sig_atomic_t *cancel)
{
    struct monitor radio = { .port = wifi_port };
    monitor_ports(&radio, 1, cancel, UINT64_MAX);
}

void qcom_macos_wifi_commission(const volatile sig_atomic_t *cancel)
{
    struct monitor radio = { .port = wifi_port, .skip_refresh = true };
    monitor_ports(&radio, 1, cancel, now_ms() + commission_ms);
}

void radxa_q8b_lan_net(const volatile sig_atomic_t *cancel)
{
    struct monitor ports[] = { { .port = tc9563_1 }, { .port = tc9563_0 } };
    monitor_ports(ports, sizeof ports / sizeof ports[0], cancel, UINT64_MAX);
}

void radxa_q8b_lan_commission(const volatile sig_atomic_t *cancel)
{
    // Let configd finish restoring the active location first. Once installed,
    // the network service owns DHCP and link changes, including after this job exits.
    uint64_t start = now_ms();
    struct monitor ports[] = {
        { .port = tc9563_1, .configure_at = start + restore_ms },
        { .port = tc9563_0, .configure_at = start + restore_ms }
    };
    monitor_ports(ports, sizeof ports / sizeof ports[0], cancel, start + commission_ms);
}
#endif
