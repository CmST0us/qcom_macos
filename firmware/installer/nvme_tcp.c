/* UEFI 2.11 §28.1 TCP4. One asynchronous token at a time; buffers remain
 * owned by the caller until completion, cancellation or a protocol reset. */
#include "nvme_tcp.h"

static EFI_BOOT_SERVICES *services;
static EFI_SERVICE_BINDING_PROTOCOL *binding;
static EFI_HANDLE listen_handle, peer_handle;
static EFI_TCP4_PROTOCOL *listener, *peer;
static EFI_EVENT completion;
static volatile BOOLEAN completed;

static void notify(EFI_EVENT event, void *context) {
    completed = TRUE;
}

static UINT64 milliseconds(void) {
    UINT64 ticks, frequency;
    __asm__ volatile ("mrs %0, cntvct_el0" : "=r"(ticks));
    __asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(frequency));
    return ticks / (frequency / 1000);
}

static EFI_STATUS wait_for(EFI_TCP4_PROTOCOL *tcp, EFI_TCP4_COMPLETION_TOKEN *token, UINT64 deadline) {
    while (!completed) {
        tcp->Poll(tcp);
        if (!completed && milliseconds() >= deadline) {
            /* Cancel only covers accept and I/O. Close also needs the reset path. */
            if (tcp->Cancel(tcp, token) != EFI_SUCCESS && !completed)
                tcp->Configure(tcp, NULL);
            return EFI_TIMEOUT;
        }
    }
    return token->Status;
}

static int same_ip(EFI_IPv4_ADDRESS a, EFI_IPv4_ADDRESS b) {
    for (unsigned i = 0; i < 4; ++i)
        if (a.Addr[i] != b.Addr[i]) return 0;
    return 1;
}

static EFI_STATUS select_interface(EFI_IPv4_ADDRESS local) {
    EFI_HANDLE *nics = NULL;
    UINTN count = 0;
    EFI_STATUS status = services->LocateHandleBuffer(ByProtocol, (EFI_GUID *)&gEfiTcp4SbProtocolGuid,
                                                     NULL, &count, &nics);
    if (status) return status;
    EFI_HANDLE found = NULL;
    for (UINTN i = 0; i < count; ++i) {
        EFI_IP4_CONFIG2_PROTOCOL *ip = NULL;
        if (services->HandleProtocol(nics[i], (EFI_GUID *)&gEfiIp4Config2ProtocolGuid, (void **)&ip))
            continue;
        static UINT64 storage[512];
        EFI_IP4_CONFIG2_INTERFACE_INFO *info = (void *)storage;
        UINTN bytes = sizeof(storage);
        if (ip->GetData(ip, Ip4Config2DataTypeInterfaceInfo, &bytes, info) ||
            bytes < sizeof(*info) || !same_ip(info->StationAddress, local)) continue;
        if (found) {
            services->FreePool(nics);
            return EFI_INVALID_PARAMETER;
        }
        found = nics[i];
    }
    services->FreePool(nics);
    if (!found) return EFI_NOT_FOUND;
    return services->HandleProtocol(found, (EFI_GUID *)&gEfiTcp4SbProtocolGuid, (void **)&binding);
}

EFI_STATUS nvme_tcp_open(EFI_SYSTEM_TABLE *system, EFI_IPv4_ADDRESS local, EFI_IPv4_ADDRESS remote) {
    services = system->BootServices;
    EFI_STATUS status = select_interface(local);
    if (status) return status;
    status = services->CreateEvent(EVT_NOTIFY_SIGNAL, TPL_CALLBACK, notify, NULL, &completion);
    if (status) return status;
    status = binding->CreateChild(binding, &listen_handle);
    if (status) return status;
    status = services->HandleProtocol(listen_handle, (EFI_GUID *)&gEfiTcp4ProtocolGuid, (void **)&listener);
    if (status) return status;
    EFI_TCP4_OPTION options = {
        .ReceiveBufferSize = 1024 * 1024, .SendBufferSize = 128 * 1024, .EnableWindowScaling = TRUE
    };
    EFI_TCP4_CONFIG_DATA config = {
        .TimeToLive = 64, .AccessPoint = {.UseDefaultAddress = TRUE, .StationPort = 54572},
        .ControlOption = &options
    };
    if (listener->Configure(listener, &config)) {
        config.ControlOption = NULL;
        status = listener->Configure(listener, &config);
        if (status) return status;
    }
    EFI_TCP4_LISTEN_TOKEN token = {.CompletionToken.Event = completion};
    completed = FALSE;
    status = listener->Accept(listener, &token);
    if (status) return status;
    system->ConOut->OutputString(system->ConOut, u"Q8B listening 54572\r\n");
    status = wait_for(listener, &token.CompletionToken, milliseconds() + 180000);
    if (status) return status;
    peer_handle = token.NewChildHandle;
    status = services->HandleProtocol(peer_handle, (EFI_GUID *)&gEfiTcp4ProtocolGuid, (void **)&peer);
    if (status) return status;
    EFI_TCP4_CONFIG_DATA connection = {0};
    status = peer->GetModeData(peer, NULL, &connection, NULL, NULL, NULL);
    if (status) return status;
    if (!same_ip(connection.AccessPoint.StationAddress, local) ||
        !same_ip(connection.AccessPoint.RemoteAddress, remote)) return EFI_INVALID_PARAMETER;
    return EFI_SUCCESS;
}

EFI_STATUS nvme_tcp_receive(void *destination, UINTN length) {
    UINT8 *position = destination;
    UINT64 deadline = milliseconds() + 120000;
    while (length) {
        UINT32 request = length > 262144 ? 262144 : (UINT32)length;
        EFI_TCP4_RECEIVE_DATA data = {
            .DataLength = request, .FragmentCount = 1, .FragmentTable = {{request, position}}
        };
        EFI_TCP4_IO_TOKEN token = {.CompletionToken.Event = completion, .Packet.RxData = &data};
        completed = FALSE;
        EFI_STATUS status = peer->Receive(peer, &token);
        if (status) return status;
        status = wait_for(peer, &token.CompletionToken, deadline);
        if (status) return status;
        if (!data.DataLength || data.DataLength > request) return EFI_DEVICE_ERROR;
        position += data.DataLength;
        length -= data.DataLength;
    }
    return EFI_SUCCESS;
}

EFI_STATUS nvme_tcp_send(void *source, UINT32 length) {
    EFI_TCP4_TRANSMIT_DATA data = {
        .Push = TRUE, .DataLength = length, .FragmentCount = 1, .FragmentTable = {{length, source}}
    };
    EFI_TCP4_IO_TOKEN token = {.CompletionToken.Event = completion, .Packet.TxData = &data};
    completed = FALSE;
    EFI_STATUS status = peer->Transmit(peer, &token);
    if (status) return status;
    return wait_for(peer, &token.CompletionToken, milliseconds() + 30000);
}

void nvme_tcp_close(void) {
    if (peer) {
        EFI_TCP4_CLOSE_TOKEN token = {.CompletionToken.Event = completion};
        completed = FALSE;
        if (!peer->Close(peer, &token))
            wait_for(peer, &token.CompletionToken, milliseconds() + 3000);
        peer->Configure(peer, NULL);
    }
    if (peer_handle) binding->DestroyChild(binding, peer_handle);
    if (listener) listener->Configure(listener, NULL);
    if (listen_handle) binding->DestroyChild(binding, listen_handle);
    if (completion) services->CloseEvent(completion);
}
