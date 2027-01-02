#include "fb_tcp.h"

#define FB_TCP_RX_BUF_SIZE 16384U
#define FB_IP_POLLS 100U
#define EFI_NO_MAPPING (EFI_ERROR_BIT | 17ULL)

#ifndef QCOM_MACOS_FASTBOOT_QEMU_SLIRP
#define QCOM_MACOS_FASTBOOT_QEMU_SLIRP 0
#endif

/* UEFI Simple Network Protocol. Only GetStatus and Mode are used here. */
struct snp_mode {
    UINT32 State, HwAddressSize, MediaHeaderSize, MaxPacketSize, NvRamSize, NvRamAccessSize;
    UINT32 ReceiveFilterMask, ReceiveFilterSetting, MaxMCastFilterCount, MCastFilterCount;
    EFI_MAC_ADDRESS MCastFilter[16], CurrentAddress, BroadcastAddress, PermanentAddress;
    UINT8 IfType;
    BOOLEAN MacAddressChangeable, MultipleTxSupported, MediaPresentSupported, MediaPresent;
};

struct snp {
    UINT64 Revision;
    void *Start, *Stop, *Initialize, *Reset, *Shutdown, *ReceiveFilters;
    void *StationAddress, *Statistics, *MCastIpToMac, *NvData;
    EFI_STATUS (*GetStatus)(struct snp *, UINT32 *, void **);
    void *Transmit, *Receive;
    EFI_EVENT WaitForPacket;
    struct snp_mode *Mode;
};

_Static_assert(offsetof(struct snp, GetStatus) == 88, "UEFI SNP GetStatus offset");
_Static_assert(offsetof(struct snp, Mode) == 120, "UEFI SNP Mode offset");
_Static_assert(offsetof(struct snp_mode, MediaPresent) == 652, "UEFI SNP media offset");

typedef EFI_STATUS (*locate_device_path_fn)(EFI_GUID *, EFI_DEVICE_PATH_PROTOCOL **, EFI_HANDLE *);

enum nic_link { LINK_UP, LINK_UNKNOWN, LINK_DOWN };

static enum nic_link link_state(EFI_BOOT_SERVICES *bs, EFI_HANDLE nic) {
    struct snp *net = NULL;
    EFI_GUID *guid = (EFI_GUID *)&gEfiSimpleNetworkProtocolGuid;
    EFI_STATUS status = bs->HandleProtocol(nic, guid, (void **)&net);
    if (EFI_ERROR(status) && bs->LocateDevicePath) {
        /* A network service may be on a child of the physical SNP handle. */
        locate_device_path_fn locate = (locate_device_path_fn)bs->LocateDevicePath;
        EFI_DEVICE_PATH_PROTOCOL *path = NULL;
        EFI_HANDLE parent = NULL;
        status = bs->HandleProtocol(nic, (EFI_GUID *)&gEfiDevicePathProtocolGuid, (void **)&path);
        if (EFI_ERROR(status) || !path || EFI_ERROR(locate(guid, &path, &parent)) || !parent)
            return LINK_UNKNOWN;
        status = bs->HandleProtocol(parent, guid, (void **)&net);
    }
    if (EFI_ERROR(status) || !net || !net->Mode || !net->Mode->MediaPresentSupported)
        return LINK_UNKNOWN;

    /* Refresh media without consuming interrupt status or recycled TX buffers. */
    if (net->GetStatus) status = net->GetStatus(net, NULL, NULL);
    if (!net->Mode->MediaPresent) return LINK_DOWN;
    return EFI_ERROR(status) ? LINK_UNKNOWN : LINK_UP;
}

static void notify_flag(EFI_EVENT ev, void *ctx) {
    (void)ev;
    if (ctx) *(volatile int *)ctx = 1;
}

static void zero_bytes(void *p, UINTN n) {
    UINT8 *b = (UINT8 *)p;
    for (UINTN i = 0; i < n; i++) b[i] = 0;
}

static int ip_is_zero(EFI_IPv4_ADDRESS ip) {
    return ip.Addr[0] == 0 && ip.Addr[1] == 0 && ip.Addr[2] == 0 && ip.Addr[3] == 0;
}

static EFI_STATUS nic_address(EFI_BOOT_SERVICES *bs, EFI_HANDLE nic, EFI_IPv4_ADDRESS *out_ip) {
    EFI_IP4_CONFIG2_PROTOCOL *cfg = NULL;
    EFI_STATUS st = bs->HandleProtocol(nic, (EFI_GUID *)&gEfiIp4Config2ProtocolGuid, (void **)&cfg);
    if (EFI_ERROR(st)) return st;
    if (!cfg || !cfg->GetData) return EFI_NOT_FOUND;

    UINTN sz = 0;
    st = cfg->GetData(cfg, Ip4Config2DataTypeInterfaceInfo, &sz, NULL);
    if (st != EFI_BUFFER_TOO_SMALL) return EFI_ERROR(st) ? st : EFI_DEVICE_ERROR;
    if (sz < sizeof(EFI_IP4_CONFIG2_INTERFACE_INFO)) return EFI_DEVICE_ERROR;
    EFI_IP4_CONFIG2_INTERFACE_INFO *info = NULL;
    st = bs->AllocatePool(EfiLoaderData, sz, (void **)&info);
    if (EFI_ERROR(st)) return st;
    if (!info) return EFI_OUT_OF_RESOURCES;
    st = cfg->GetData(cfg, Ip4Config2DataTypeInterfaceInfo, &sz, info);
    if (!EFI_ERROR(st) && sz < sizeof(*info)) st = EFI_DEVICE_ERROR;
    if (!EFI_ERROR(st)) *out_ip = info->StationAddress;
    bs->FreePool(info);
    if (EFI_ERROR(st) || !ip_is_zero(*out_ip)) return st;

    /* A policy change can discard manual addresses, routes and DNS servers.
     * Wait for an existing DHCP policy only. */
    EFI_IP4_CONFIG2_POLICY policy;
    sz = sizeof(policy);
    st = cfg->GetData(cfg, Ip4Config2DataTypePolicy, &sz, &policy);
    if (EFI_ERROR(st)) return st;
    if (sz != sizeof(policy)) return EFI_DEVICE_ERROR;
    if (policy == Ip4Config2PolicyDhcp) return EFI_NOT_READY;
    return policy == Ip4Config2PolicyStatic ? EFI_SUCCESS : EFI_UNSUPPORTED;
}

static EFI_STATUS arm_accept(fb_tcp_t *t) {
    t->accept_done = 0;
    t->accept_tok.NewChildHandle = NULL;
    t->accept_tok.CompletionToken.Status = EFI_SUCCESS;
    return t->listener->Accept(t->listener, &t->accept_tok);
}

static EFI_STATUS arm_rx(fb_tcp_t *t) {
    t->rx_done = 0;
    t->rx_data.UrgentFlag = FALSE;
    t->rx_data.DataLength = FB_TCP_RX_BUF_SIZE;
    t->rx_data.FragmentCount = 1;
    t->rx_data.FragmentTable[0].FragmentLength = FB_TCP_RX_BUF_SIZE;
    t->rx_data.FragmentTable[0].FragmentBuffer = t->rx_buf;
    t->rx_tok.Packet.RxData = &t->rx_data;
    t->rx_tok.CompletionToken.Status = EFI_SUCCESS;
    return t->conn->Receive(t->conn, &t->rx_tok);
}

static int tx_sync(fb_tcp_t *t, const void *buf, UINT32 len) {
    if (!t->connected || !t->conn) return -1;
    if (len == 0) return 0;

    t->tx_done = 0;
    t->tx_data.Push = TRUE;
    t->tx_data.Urgent = FALSE;
    t->tx_data.DataLength = len;
    t->tx_data.FragmentCount = 1;
    t->tx_data.FragmentTable[0].FragmentLength = len;
    t->tx_data.FragmentTable[0].FragmentBuffer = (void *)buf;
    t->tx_tok.Packet.TxData = &t->tx_data;
    t->tx_tok.CompletionToken.Status = EFI_SUCCESS;

    EFI_STATUS st = t->conn->Transmit(t->conn, &t->tx_tok);
    if (EFI_ERROR(st)) return -1;

    for (UINTN i = 0; i < 200000 && !t->tx_done; i++) {
        (void)t->conn->Poll(t->conn);
        if (!t->tx_done) t->bs->Stall(50);
    }
    if (!t->tx_done || EFI_ERROR(t->tx_tok.CompletionToken.Status)) return -1;
    return 0;
}

int fb_tcp_send(void *user, const void *data, size_t len) {
    fb_tcp_t *t = (fb_tcp_t *)user;
    if (!t->connected || !t->conn) return -1;
    UINT64 sz = (UINT64)len;
    UINT8 hdr[8];
    for (int i = 0; i < 8; i++) {
        hdr[i] = (UINT8)((sz >> ((7 - i) * 8)) & 0xffU);
    }
    if (tx_sync(t, hdr, 8) != 0) return -1;
    if (len > 0 && tx_sync(t, data, (UINT32)len) != 0) return -1;
    return 0;
}

static void close_conn(fb_tcp_t *t) {
    if (t->conn) {
        if (t->conn->Cancel) (void)t->conn->Cancel(t->conn, NULL);
        t->close_done = 0;
        t->close_tok.AbortOnClose = TRUE;
        if (!EFI_ERROR(t->conn->Close(t->conn, &t->close_tok))) {
            for (UINTN i = 0; i < 2000 && !t->close_done; i++) {
                (void)t->conn->Poll(t->conn);
                if (!t->close_done) t->bs->Stall(100);
            }
        }
        /* Workaround EDK2 Tcp4 PCB leak before DestroyChild. */
        (void)t->conn->Configure(t->conn, NULL);
        t->conn = NULL;
    }
    if (t->conn_handle && t->sb) {
        (void)t->sb->DestroyChild(t->sb, t->conn_handle);
        t->conn_handle = NULL;
    }
    t->connected = 0;
    t->hs_sent = 0;
    t->hs_len = 0;
    t->hs_done = 0;
    t->hdr_len = 0;
    t->pkt_rem = 0;
    t->cmd_len = 0;
    t->cmd_mode = 0;
    if (t->fb) fb_proto_reset_connection(t->fb);
    if (t->listener && t->listening) {
        (void)arm_accept(t);
    }
}

static int feed_stream(fb_tcp_t *t, const UINT8 *buf, UINTN len) {
    UINTN off = 0;
    while (off < len && t->connected && t->fb->pending_action == FB_ACT_NONE) {
        if (!t->hs_done) {
            while (off < len && t->hs_len < 4) {
                t->hs_buf[t->hs_len++] = buf[off++];
            }
            if (t->hs_len == 4) {
                if (t->hs_buf[0] != 'F' || t->hs_buf[1] != 'B' ||
                    t->hs_buf[2] != '0' || t->hs_buf[3] != '1') {
                    return -1;
                }
                t->hs_done = 1;
            }
            continue;
        }

        if (t->pkt_rem == 0) {
            while (off < len && t->hdr_len < 8) {
                t->hdr_buf[t->hdr_len++] = buf[off++];
            }
            if (t->hdr_len == 8) {
                UINT64 pkt_len = 0;
                for (int i = 0; i < 8; i++) {
                    pkt_len = (pkt_len << 8) | (UINT64)t->hdr_buf[i];
                }
                t->hdr_len = 0;
                if (pkt_len == 0) continue;
                t->pkt_rem = pkt_len;
                t->cmd_mode = (!t->fb->expecting_data && pkt_len < sizeof(t->cmd_buf));
                t->cmd_len = 0;
            }
            continue;
        }

        UINTN avail = len - off;
        UINTN take = ((UINT64)avail < t->pkt_rem) ? avail : (UINTN)t->pkt_rem;
        if (t->fb->expecting_data) {
            (void)fb_proto_feed_data(t->fb, buf + off, take);
            off += take;
            t->pkt_rem -= take;
        } else if (t->cmd_mode) {
            for (UINTN i = 0; i < take; i++) {
                if (t->cmd_len < sizeof(t->cmd_buf)) t->cmd_buf[t->cmd_len++] = buf[off + i];
            }
            off += take;
            t->pkt_rem -= take;
            if (t->pkt_rem == 0) {
                fb_proto_handle_packet(t->fb, t->cmd_buf, t->cmd_len);
                t->cmd_len = 0;
                t->cmd_mode = 0;
            }
        } else {
            /* Unexpected oversized non-data frame; drain safely. */
            off += take;
            t->pkt_rem -= take;
        }
    }
    return 0;
}

static void release_listener(fb_tcp_t *t) {
    if (t->listener) (void)t->listener->Configure(t->listener, NULL);
    /* Accept can complete between the last poll and shutdown. */
    if (t->accept_tok.NewChildHandle) {
        (void)t->sb->DestroyChild(t->sb, t->accept_tok.NewChildHandle);
        t->accept_tok.NewChildHandle = NULL;
    }
    if (t->listen_handle) (void)t->sb->DestroyChild(t->sb, t->listen_handle);
    t->listener = NULL;
    t->listen_handle = NULL;
    t->sb = NULL;
}

static EFI_STATUS listen_on(fb_tcp_t *t, EFI_HANDLE nic, BOOLEAN single_nic) {
    EFI_IPv4_ADDRESS ip;
    EFI_STATUS status = nic_address(t->bs, nic, &ip);
    if (EFI_ERROR(status)) return status;

    EFI_TCP4_CONFIG_DATA cfg = {
        .TimeToLive = 64,
        .AccessPoint = {.UseDefaultAddress = TRUE, .StationPort = FB_TCP_PORT}
    };
    if (QCOM_MACOS_FASTBOOT_QEMU_SLIRP && single_nic && ip_is_zero(ip)) {
        /* The single-NIC QEMU smoke test forwards from the local SLIRP subnet.
         * Scope the alias to this TCP4 child, never change IP4 Config2 policy. */
        ip = (EFI_IPv4_ADDRESS){{10, 0, 2, 15}};
        cfg.AccessPoint.UseDefaultAddress = FALSE;
        cfg.AccessPoint.StationAddress = ip;
        cfg.AccessPoint.SubnetMask = (EFI_IPv4_ADDRESS){{255, 255, 255, 0}};
    }
    if (!ip.Addr[0] || ip.Addr[0] == 127 || ip.Addr[0] >= 224) return EFI_NOT_FOUND;

    EFI_SERVICE_BINDING_PROTOCOL *sb = NULL;
    status = t->bs->HandleProtocol(nic, (EFI_GUID *)&gEfiTcp4SbProtocolGuid, (void **)&sb);
    if (EFI_ERROR(status)) return status;
    if (!sb) return EFI_NOT_FOUND;

    EFI_HANDLE child = NULL;
    status = sb->CreateChild(sb, &child);
    if (EFI_ERROR(status)) return status;
    if (!child) return EFI_DEVICE_ERROR;

    EFI_TCP4_PROTOCOL *listener = NULL;
    status = t->bs->HandleProtocol(child, (EFI_GUID *)&gEfiTcp4ProtocolGuid, (void **)&listener);
    if (EFI_ERROR(status) || !listener) {
        (void)sb->DestroyChild(sb, child);
        return EFI_ERROR(status) ? status : EFI_NOT_FOUND;
    }

    t->sb = sb;
    t->listen_handle = child;
    t->listener = listener;
    status = listener->Configure(listener, &cfg);
    if (!EFI_ERROR(status)) status = arm_accept(t);
    if (EFI_ERROR(status)) {
        release_listener(t);
        return status;
    }
    t->ip = ip;
    t->listening = 1;
    return EFI_SUCCESS;
}

static EFI_STATUS select_listener(fb_tcp_t *t, EFI_HANDLE *nics, UINTN count) {
    EFI_STATUS last_error = EFI_NOT_FOUND;
    /* Share one ten-second budget across any in-flight DHCP leases. Always
     * try known live links first, then drivers without media detection. */
    for (unsigned poll = 0; poll <= FB_IP_POLLS; ++poll) {
        BOOLEAN pending = FALSE;
        for (enum nic_link link = LINK_UP; link <= LINK_UNKNOWN; ++link) {
            for (UINTN i = 0; i < count; ++i) {
                if (!nics[i] || link_state(t->bs, nics[i]) != link) continue;
                EFI_STATUS status = listen_on(t, nics[i], count == 1);
                if (!EFI_ERROR(status)) return EFI_SUCCESS;
                if (status == EFI_NOT_READY || status == EFI_NO_MAPPING || status == EFI_BUFFER_TOO_SMALL) {
                    pending = TRUE;
                    continue;
                }
                nics[i] = NULL;
                if (status != EFI_NOT_FOUND) last_error = status;
            }
            /* An unknown link can still have a stale static address. */
            if (pending && poll < FB_IP_POLLS) break;
        }
        if (!pending) return last_error;
        if (poll < FB_IP_POLLS) t->bs->Stall(100000);
    }
    return EFI_TIMEOUT;
}

EFI_STATUS fb_tcp_start(fb_tcp_t *t, EFI_SYSTEM_TABLE *st, fb_ctx_t *fb) {
    zero_bytes(t, sizeof(*t));
    t->bs = st->BootServices;
    t->st = st;

    EFI_HANDLE *handles = NULL;
    UINTN count = 0;
    EFI_STATUS status = t->bs->LocateHandleBuffer(ByProtocol, (EFI_GUID *)&gEfiTcp4SbProtocolGuid,
                                                  NULL, &count, &handles);
    if (EFI_ERROR(status)) return status;
    if (!count || !handles) {
        status = EFI_NOT_FOUND;
        goto done;
    }

    status = t->bs->AllocatePool(EfiLoaderData, FB_TCP_RX_BUF_SIZE, (void **)&t->rx_buf);
    if (EFI_ERROR(status)) goto done;
    if (!t->rx_buf) {
        status = EFI_OUT_OF_RESOURCES;
        goto done;
    }
    status = t->bs->CreateEvent(EVT_NOTIFY_SIGNAL, TPL_CALLBACK, notify_flag,
                                (void *)&t->accept_done, &t->accept_tok.CompletionToken.Event);
    if (EFI_ERROR(status)) goto done;
    status = t->bs->CreateEvent(EVT_NOTIFY_SIGNAL, TPL_CALLBACK, notify_flag,
                                (void *)&t->rx_done, &t->rx_tok.CompletionToken.Event);
    if (EFI_ERROR(status)) goto done;
    status = t->bs->CreateEvent(EVT_NOTIFY_SIGNAL, TPL_CALLBACK, notify_flag,
                                (void *)&t->tx_done, &t->tx_tok.CompletionToken.Event);
    if (EFI_ERROR(status)) goto done;
    status = t->bs->CreateEvent(EVT_NOTIFY_SIGNAL, TPL_CALLBACK, notify_flag,
                                (void *)&t->close_done, &t->close_tok.CompletionToken.Event);
    if (EFI_ERROR(status)) goto done;

    status = select_listener(t, handles, count);
    if (!EFI_ERROR(status)) t->fb = fb;
done:
    if (handles) t->bs->FreePool(handles);
    if (EFI_ERROR(status)) fb_tcp_stop(t);
    return status;
}

void fb_tcp_poll(fb_tcp_t *t) {
    if (!t->listening || !t->listener) return;
    if (!t->connected) {
        (void)t->listener->Poll(t->listener);
        if (t->accept_done) {
            t->accept_done = 0;
            if (EFI_ERROR(t->accept_tok.CompletionToken.Status) || !t->accept_tok.NewChildHandle) {
                (void)arm_accept(t);
                return;
            }
            EFI_TCP4_PROTOCOL *conn = NULL;
            EFI_STATUS st = t->bs->HandleProtocol(t->accept_tok.NewChildHandle,
                                                  (EFI_GUID *)&gEfiTcp4ProtocolGuid,
                                                  (void **)&conn);
            if (EFI_ERROR(st) || !conn) {
                (void)t->sb->DestroyChild(t->sb, t->accept_tok.NewChildHandle);
                (void)arm_accept(t);
                return;
            }
            t->conn_handle = t->accept_tok.NewChildHandle;
            t->accept_tok.NewChildHandle = NULL;
            t->conn = conn;
            t->connected = 1;
            t->hs_sent = 0;
            t->hs_len = 0;
            t->hs_done = 0;
            t->hdr_len = 0;
            t->pkt_rem = 0;
            t->cmd_len = 0;
            t->cmd_mode = 0;

            if (tx_sync(t, "FB01", 4) != 0) {
                close_conn(t);
                return;
            }
            t->hs_sent = 1;
            if (EFI_ERROR(arm_rx(t))) {
                close_conn(t);
                return;
            }
        }
        return;
    }

    (void)t->conn->Poll(t->conn);
    if (t->rx_done) {
        t->rx_done = 0;
        if (EFI_ERROR(t->rx_tok.CompletionToken.Status)) {
            close_conn(t);
            return;
        }
        UINT32 got = t->rx_data.DataLength;
        if (got == 0) {
            close_conn(t);
            return;
        }
        if (feed_stream(t, t->rx_buf, got) != 0) {
            close_conn(t);
            return;
        }
        if (t->connected && t->fb->pending_action == FB_ACT_NONE) {
            if (EFI_ERROR(arm_rx(t))) {
                close_conn(t);
            }
        }
    }
}

void fb_tcp_stop(fb_tcp_t *t) {
    t->listening = 0;
    close_conn(t);
    release_listener(t);
    if (t->accept_tok.CompletionToken.Event) t->bs->CloseEvent(t->accept_tok.CompletionToken.Event);
    if (t->rx_tok.CompletionToken.Event) t->bs->CloseEvent(t->rx_tok.CompletionToken.Event);
    if (t->tx_tok.CompletionToken.Event) t->bs->CloseEvent(t->tx_tok.CompletionToken.Event);
    if (t->close_tok.CompletionToken.Event) t->bs->CloseEvent(t->close_tok.CompletionToken.Event);
    if (t->rx_buf) t->bs->FreePool(t->rx_buf);
    zero_bytes(t, sizeof(*t));
}
