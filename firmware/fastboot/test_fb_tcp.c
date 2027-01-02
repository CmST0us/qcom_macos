/* Host test. Include the transport for its private UEFI SNP layout and link
 * with fb_proto.c. Run with and without -DQCOM_MACOS_FASTBOOT_QEMU_SLIRP=1. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fb_tcp.c"

enum failure {
    NONE, NO_CONFIG, BAD_SIZE, SHORT_READ, READ_ERROR, NO_BINDING, CREATE_ERROR,
    NO_TCP, CONFIGURE_ERROR, ACCEPT_ERROR, MAPPING_PENDING, ROUTE_TABLE_GREW
};

struct nic {
    struct snp net;
    struct snp_mode mode;
    EFI_DEVICE_PATH_PROTOCOL path;
    EFI_IP4_CONFIG2_PROTOCOL config;
    EFI_IP4_CONFIG2_POLICY policy;
    EFI_SERVICE_BINDING_PROTOCOL binding;
    EFI_TCP4_PROTOCOL tcp;
    EFI_IPv4_ADDRESS address;
    EFI_TCP4_LISTEN_TOKEN *token;
    enum failure failure;
    BOOLEAN no_snp, parent_snp, carrier, bad_status, configured, child, accepted;
    unsigned ready_after, reads, creates, resets;
};

#define NIC(ptr, member) ((struct nic *)((UINT8 *)(ptr) - offsetof(struct nic, member)))

static struct nic nics[3];
static UINTN count;
static unsigned waits, pools, events, fail_allocation, fail_event;
static fb_tcp_t transport;
static fb_ctx_t protocol;

static EFI_STATUS allocate(EFI_MEMORY_TYPE type, UINTN size, void **out) {
    assert(type == EfiLoaderData && size);
    if (fail_allocation && !--fail_allocation) return EFI_OUT_OF_RESOURCES;
    *out = malloc(size);
    assert(*out);
    ++pools;
    return EFI_SUCCESS;
}

static EFI_STATUS release(void *buffer) {
    assert(pools && buffer);
    --pools;
    free(buffer);
    return EFI_SUCCESS;
}

static EFI_STATUS create_event(UINT32 type, UINTN tpl, EFI_EVENT_NOTIFY notify, void *ctx,
                               EFI_EVENT *event) {
    assert(type == EVT_NOTIFY_SIGNAL && tpl == TPL_CALLBACK && notify && ctx);
    if (fail_event && !--fail_event) return EFI_OUT_OF_RESOURCES;
    *event = malloc(1);
    assert(*event);
    ++events;
    return EFI_SUCCESS;
}

static EFI_STATUS close_event(EFI_EVENT event) {
    assert(events && event);
    --events;
    free(event);
    return EFI_SUCCESS;
}

static EFI_STATUS stall(UINTN usec) {
    assert(usec == 100000 && waits < 100);
    ++waits;
    return EFI_SUCCESS;
}

static EFI_STATUS locate(EFI_LOCATE_SEARCH_TYPE type, EFI_GUID *guid, void *key,
                         UINTN *length, EFI_HANDLE **out) {
    assert(type == ByProtocol && !key && !memcmp(guid, &gEfiTcp4SbProtocolGuid, sizeof(*guid)));
    EFI_STATUS status = allocate(EfiLoaderData, (count + 1) * sizeof(**out), (void **)out);
    if (EFI_ERROR(status)) return status;
    *length = count;
    for (UINTN i = 0; i < count; ++i) (*out)[i] = &nics[i];
    return EFI_SUCCESS;
}

static EFI_STATUS locate_parent(EFI_GUID *guid, EFI_DEVICE_PATH_PROTOCOL **path, EFI_HANDLE *out) {
    struct nic *nic = NIC(*path, path);
    assert(!memcmp(guid, &gEfiSimpleNetworkProtocolGuid, sizeof(*guid)));
    if (!nic->parent_snp) return EFI_NOT_FOUND;
    *out = &nic->path;
    return EFI_SUCCESS;
}

static EFI_STATUS handle(EFI_HANDLE h, EFI_GUID *guid, void **out) {
    struct nic *nic = h;
    if (!memcmp(guid, &gEfiTcp4ProtocolGuid, sizeof(*guid))) {
        nic = NIC(h, tcp);
        assert(nic->child);
        if (nic->failure == NO_TCP) return EFI_NOT_FOUND;
        *out = &nic->tcp;
    } else if (!memcmp(guid, &gEfiSimpleNetworkProtocolGuid, sizeof(*guid))) {
        for (UINTN i = 0; i < count; ++i) {
            if (h == &nics[i].path) {
                *out = &nics[i].net;
                return EFI_SUCCESS;
            }
        }
        if (nic->no_snp || nic->parent_snp) return EFI_UNSUPPORTED;
        *out = &nic->net;
    } else if (!memcmp(guid, &gEfiDevicePathProtocolGuid, sizeof(*guid))) {
        *out = &nic->path;
    } else if (!memcmp(guid, &gEfiIp4Config2ProtocolGuid, sizeof(*guid))) {
        if (nic->failure == NO_CONFIG) return EFI_NOT_FOUND;
        *out = &nic->config;
    } else {
        assert(!memcmp(guid, &gEfiTcp4SbProtocolGuid, sizeof(*guid)));
        if (nic->failure == NO_BINDING) return EFI_NOT_FOUND;
        *out = &nic->binding;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS refresh(struct snp *net, UINT32 *interrupts, void **recycled) {
    assert(!interrupts && !recycled);
    if (NIC(net, net)->bad_status) return EFI_DEVICE_ERROR;
    net->Mode->MediaPresent = NIC(net, net)->carrier;
    return EFI_SUCCESS;
}

static EFI_STATUS get_data(EFI_IP4_CONFIG2_PROTOCOL *config, EFI_IP4_CONFIG2_DATA_TYPE type,
                           UINTN *size, void *data) {
    struct nic *nic = NIC(config, config);
    if (type == Ip4Config2DataTypePolicy) {
        assert(data && *size == sizeof(nic->policy));
        *(EFI_IP4_CONFIG2_POLICY *)data = nic->policy;
        return EFI_SUCCESS;
    }
    assert(type == Ip4Config2DataTypeInterfaceInfo);
    EFI_IP4_CONFIG2_INTERFACE_INFO *info = data;
    if (!data) {
        ++nic->reads;
        *size = nic->failure == BAD_SIZE ? sizeof(*info) - 1 : sizeof(*info) + 12;
        return EFI_BUFFER_TOO_SMALL;
    }
    assert(*size == sizeof(*info) + 12);
    if (nic->failure == READ_ERROR) return EFI_DEVICE_ERROR;
    if (nic->failure == ROUTE_TABLE_GREW && !waits) {
        *size += 12;
        return EFI_BUFFER_TOO_SMALL;
    }
    memset(info, 0, *size);
    if (waits >= nic->ready_after) info->StationAddress = nic->address;
    if (nic->failure == SHORT_READ) *size = sizeof(*info) - 1;
    return EFI_SUCCESS;
}

static EFI_STATUS create_child(EFI_SERVICE_BINDING_PROTOCOL *binding, EFI_HANDLE *out) {
    struct nic *nic = NIC(binding, binding);
    assert(!nic->child && !*out);
    ++nic->creates;
    if (nic->failure == CREATE_ERROR) return EFI_OUT_OF_RESOURCES;
    *out = &nic->tcp;
    nic->child = TRUE;
    return EFI_SUCCESS;
}

static EFI_STATUS destroy_child(EFI_SERVICE_BINDING_PROTOCOL *binding, EFI_HANDLE child) {
    struct nic *nic = NIC(binding, binding);
    assert(nic->child && !nic->configured);
    if (child == &nic->accepted) {
        assert(nic->accepted);
        nic->accepted = FALSE;
    } else {
        assert(child == &nic->tcp && !nic->accepted);
        nic->child = FALSE;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS configure(EFI_TCP4_PROTOCOL *tcp, EFI_TCP4_CONFIG_DATA *config) {
    struct nic *nic = NIC(tcp, tcp);
    assert(nic->child);
    if (!config) {
        ++nic->resets;
        nic->configured = FALSE;
        nic->token = NULL;
        return EFI_SUCCESS;
    }
    assert(!nic->configured && config->TimeToLive == 64);
    EFI_TCP4_ACCESS_POINT *ap = &config->AccessPoint;
    assert(!ap->ActiveFlag && ap->StationPort == FB_TCP_PORT);
    if (ap->UseDefaultAddress) {
        assert(waits >= nic->ready_after && nic->address.Addr[0]);
    } else {
        assert(QCOM_MACOS_FASTBOOT_QEMU_SLIRP && count == 1 && !nic->address.Addr[0]);
        assert(!memcmp(ap->StationAddress.Addr, (UINT8[]){10, 0, 2, 15}, 4));
        assert(!memcmp(ap->SubnetMask.Addr, (UINT8[]){255, 255, 255, 0}, 4));
    }
    nic->configured = TRUE;
    if (nic->failure == MAPPING_PENDING && !waits) return EFI_NO_MAPPING;
    return nic->failure == CONFIGURE_ERROR ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static EFI_STATUS accept_client(EFI_TCP4_PROTOCOL *tcp, EFI_TCP4_LISTEN_TOKEN *token) {
    struct nic *nic = NIC(tcp, tcp);
    assert(nic->configured && !token->NewChildHandle && token->CompletionToken.Event);
    nic->token = token;
    return nic->failure == ACCEPT_ERROR ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static EFI_BOOT_SERVICES services = {
    .AllocatePool = allocate, .FreePool = release, .Stall = stall,
    .CreateEvent = create_event, .CloseEvent = close_event,
    .LocateHandleBuffer = locate, .HandleProtocol = handle, .LocateDevicePath = (void *)locate_parent
};
static EFI_SYSTEM_TABLE system_table = {.BootServices = &services};

static void setup(UINTN number) {
    assert(!pools && !events && number <= sizeof(nics) / sizeof(nics[0]));
    count = number;
    waits = fail_event = fail_allocation = 0;
    memset(nics, 0, sizeof(nics));
    for (UINTN i = 0; i < count; ++i) {
        struct nic *nic = &nics[i];
        nic->net.Mode = &nic->mode;
        nic->net.GetStatus = refresh;
        nic->mode.MediaPresentSupported = TRUE;
        nic->carrier = TRUE;
        nic->config.GetData = get_data; /* Read-only. Any policy/address write fails the test. */
        nic->policy = Ip4Config2PolicyDhcp;
        nic->address = (EFI_IPv4_ADDRESS){{192, 0, 2, (UINT8)(10 + i)}};
        nic->binding.CreateChild = create_child;
        nic->binding.DestroyChild = destroy_child;
        nic->tcp.Configure = configure;
        nic->tcp.Accept = accept_client;
    }
}

static void check_released(void) {
    assert(!pools && !events && !transport.rx_buf && !transport.listening);
    assert(!transport.sb && !transport.listener && !transport.listen_handle);
    for (UINTN i = 0; i < count; ++i) {
        assert(!nics[i].child && !nics[i].configured && !nics[i].accepted && !nics[i].token);
    }
}

static void expect_failure(EFI_STATUS expected) {
    EFI_STATUS status = fb_tcp_start(&transport, &system_table, &protocol);
    assert(EFI_ERROR(status) && (!expected || status == expected));
    check_released();
    fb_tcp_stop(&transport);
    check_released();
}

static void expect_nic(UINTN index) {
    struct nic *nic = &nics[index];
    assert(fb_tcp_start(&transport, &system_table, &protocol) == EFI_SUCCESS);
    assert(transport.listening && transport.listener == &nic->tcp && nic->token);
    assert(events == 4 && pools == 1);
    if (nic->address.Addr[0]) assert(!memcmp(&transport.ip, &nic->address, 4));
    else assert(!memcmp(transport.ip.Addr, (UINT8[]){10, 0, 2, 15}, 4));
    /* A completed accept belongs to the listener until poll takes it. */
    nic->accepted = TRUE;
    nic->token->NewChildHandle = &nic->accepted;
    transport.accept_done = 1;
    fb_tcp_stop(&transport);
    check_released();
    fb_tcp_stop(&transport);
    check_released();
}

static void selection(void) {
    setup(2);
    nics[0].mode.MediaPresent = TRUE;
    nics[0].carrier = FALSE;
    nics[0].address = (EFI_IPv4_ADDRESS){{10, 0, 2, 15}};
    expect_nic(1);
    assert(!waits && !nics[0].reads && !nics[0].creates);

    setup(2);
    nics[0].parent_snp = TRUE;
    nics[0].carrier = FALSE;
    nics[1].no_snp = TRUE;
    expect_nic(1);
    assert(!nics[0].creates);

    setup(2);
    nics[0].mode.MediaPresent = TRUE;
    nics[0].bad_status = TRUE;
    nics[1].parent_snp = TRUE;
    expect_nic(1);

    setup(3);
    nics[0].no_snp = TRUE;
    nics[1].mode.MediaPresentSupported = FALSE;
    expect_nic(2);
    assert(!nics[0].creates && !nics[1].creates);

    setup(2);
    nics[0].carrier = FALSE;
    nics[1].mode.MediaPresentSupported = FALSE;
    expect_nic(1);

    setup(1);
    nics[0].no_snp = TRUE;
    nics[0].policy = Ip4Config2PolicyStatic;
    expect_nic(0);

    setup(1);
    nics[0].carrier = FALSE;
    expect_failure(EFI_NOT_FOUND);
    assert(!waits && !nics[0].creates);

    setup(2);
    nics[0].ready_after = 110;
    expect_nic(1);
    assert(!waits && !nics[0].creates);

    setup(2);
    nics[0].ready_after = 110;
    nics[1].ready_after = 35;
    expect_nic(1);
    assert(waits == 35 && !nics[0].creates);

    setup(2);
    nics[0].no_snp = TRUE;
    nics[0].policy = Ip4Config2PolicyStatic;
    nics[1].ready_after = 3;
    expect_nic(1);
    assert(waits == 3 && !nics[0].creates);

    setup(2);
    nics[0].no_snp = TRUE;
    nics[1].ready_after = 110;
    expect_nic(0);
    assert(waits == 100);

    setup(2);
    nics[0].ready_after = nics[1].ready_after = 110;
    expect_failure(EFI_TIMEOUT);
    assert(waits == 100 && !nics[0].creates && !nics[1].creates);

    setup(1);
    nics[0].address = (EFI_IPv4_ADDRESS){{0}};
    expect_failure(EFI_TIMEOUT);
    assert(waits == 100 && !nics[0].creates);

    setup(2);
    nics[0].policy = nics[1].policy = Ip4Config2PolicyStatic;
    nics[0].address = nics[1].address = (EFI_IPv4_ADDRESS){{0}};
    expect_failure(EFI_NOT_FOUND);
    assert(!waits && !nics[0].creates && !nics[1].creates);

    setup(1);
    nics[0].policy = Ip4Config2PolicyStatic;
    nics[0].address = (EFI_IPv4_ADDRESS){{0}};
    if (QCOM_MACOS_FASTBOOT_QEMU_SLIRP) expect_nic(0);
    else expect_failure(EFI_NOT_FOUND);
    assert(!waits && !nics[0].address.Addr[0]);

    const UINT8 invalid[] = {0, 127, 224, 255};
    for (UINTN i = 0; i < sizeof(invalid); ++i) {
        setup(2);
        nics[0].address.Addr[0] = invalid[i];
        expect_nic(1);
        assert(!nics[0].creates);
    }
}

static void failures(void) {
    setup(0);
    expect_failure(EFI_NOT_FOUND);
    setup(1);
    nics[0].failure = ROUTE_TABLE_GREW;
    expect_nic(0);
    assert(waits == 1 && nics[0].reads == 2);
    setup(1);
    nics[0].failure = MAPPING_PENDING;
    expect_nic(0);
    assert(waits == 1 && nics[0].creates == 2 && nics[0].resets == 2);
    for (unsigned i = 1; i <= 3; ++i) {
        setup(1);
        fail_allocation = i;
        expect_failure(EFI_OUT_OF_RESOURCES);
    }
    for (unsigned i = 1; i <= 4; ++i) {
        setup(1);
        fail_event = i;
        expect_failure(EFI_OUT_OF_RESOURCES);
    }
    for (enum failure fault = NO_CONFIG; fault <= ACCEPT_ERROR; ++fault) {
        setup(1);
        nics[0].failure = fault;
        expect_failure(0);
        setup(2);
        nics[0].failure = fault;
        expect_nic(1);
        assert(!waits && nics[0].resets == (unsigned)(fault >= CONFIGURE_ERROR));
    }
}

int main(void) {
    selection();
    failures();
    puts("[test_fb_tcp] PASS");
    return 0;
}
