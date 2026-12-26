#include "fb_tcp.h"

#define FB_TCP_RX_BUF_SIZE 16384U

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

static EFI_STATUS read_ip4_info(EFI_BOOT_SERVICES *bs, EFI_IP4_CONFIG2_PROTOCOL *cfg,
                                EFI_IPv4_ADDRESS *out_ip) {
    UINTN sz = 0;
    EFI_STATUS st = cfg->GetData(cfg, Ip4Config2DataTypeInterfaceInfo, &sz, NULL);
    if (st != EFI_BUFFER_TOO_SMALL || sz < sizeof(EFI_IP4_CONFIG2_INTERFACE_INFO)) {
        return EFI_ERROR(st) ? st : EFI_NOT_FOUND;
    }
    EFI_IP4_CONFIG2_INTERFACE_INFO *info = NULL;
    st = bs->AllocatePool(EfiLoaderData, sz, (void **)&info);
    if (EFI_ERROR(st) || !info) return st;
    st = cfg->GetData(cfg, Ip4Config2DataTypeInterfaceInfo, &sz, info);
    if (!EFI_ERROR(st) && out_ip) {
        *out_ip = info->StationAddress;
    }
    bs->FreePool(info);
    return st;
}

static EFI_STATUS configure_nic_ip(EFI_BOOT_SERVICES *bs, EFI_HANDLE nic, EFI_IPv4_ADDRESS *out_ip) {
    EFI_IP4_CONFIG2_PROTOCOL *cfg = NULL;
    EFI_STATUS st = bs->HandleProtocol(nic, (EFI_GUID *)&gEfiIp4Config2ProtocolGuid, (void **)&cfg);
    if (EFI_ERROR(st) || !cfg) return EFI_NOT_FOUND;

    EFI_IPv4_ADDRESS ip = {{0, 0, 0, 0}};
    (void)read_ip4_info(bs, cfg, &ip);
    if (!ip_is_zero(ip)) {
        *out_ip = ip;
        return EFI_SUCCESS;
    }

    /* Try DHCP first (~2s poll). */
    EFI_IP4_CONFIG2_POLICY policy = Ip4Config2PolicyDhcp;
    (void)cfg->SetData(cfg, Ip4Config2DataTypePolicy, sizeof(policy), &policy);
    for (int i = 0; i < 20; i++) {
        bs->Stall(100000);
        (void)read_ip4_info(bs, cfg, &ip);
        if (!ip_is_zero(ip)) {
            *out_ip = ip;
            return EFI_SUCCESS;
        }
    }

    /* Fallback to static QEMU SLIRP address 10.0.2.15/24, gw 10.0.2.2. */
    policy = Ip4Config2PolicyStatic;
    st = cfg->SetData(cfg, Ip4Config2DataTypePolicy, sizeof(policy), &policy);
    if (EFI_ERROR(st) && st != EFI_NOT_READY) return st;

    EFI_IP4_CONFIG2_MANUAL_ADDRESS manual = {
        .Address = {{10, 0, 2, 15}},
        .SubnetMask = {{255, 255, 255, 0}},
    };
    st = cfg->SetData(cfg, Ip4Config2DataTypeManualAddress, sizeof(manual), &manual);
    if (EFI_ERROR(st) && st != EFI_NOT_READY) return st;

    EFI_IPv4_ADDRESS gw = {{10, 0, 2, 2}};
    (void)cfg->SetData(cfg, Ip4Config2DataTypeGateway, sizeof(gw), &gw);

    for (int i = 0; i < 10; i++) {
        bs->Stall(50000);
        (void)read_ip4_info(bs, cfg, &ip);
        if (!ip_is_zero(ip)) {
            *out_ip = ip;
            return EFI_SUCCESS;
        }
    }
    return EFI_TIMEOUT;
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

EFI_STATUS fb_tcp_start(fb_tcp_t *t, EFI_SYSTEM_TABLE *st, fb_ctx_t *fb) {
    zero_bytes(t, sizeof(*t));
    t->bs = st->BootServices;
    t->st = st;
    t->fb = fb;

    EFI_STATUS status = t->bs->AllocatePool(EfiLoaderData, FB_TCP_RX_BUF_SIZE, (void **)&t->rx_buf);
    if (EFI_ERROR(status) || !t->rx_buf) return EFI_NOT_FOUND;

    status = t->bs->CreateEvent(EVT_NOTIFY_SIGNAL, TPL_CALLBACK, notify_flag,
                                (void *)&t->accept_done, &t->accept_tok.CompletionToken.Event);
    if (EFI_ERROR(status)) return status;
    status = t->bs->CreateEvent(EVT_NOTIFY_SIGNAL, TPL_CALLBACK, notify_flag,
                                (void *)&t->rx_done, &t->rx_tok.CompletionToken.Event);
    if (EFI_ERROR(status)) return status;
    status = t->bs->CreateEvent(EVT_NOTIFY_SIGNAL, TPL_CALLBACK, notify_flag,
                                (void *)&t->tx_done, &t->tx_tok.CompletionToken.Event);
    if (EFI_ERROR(status)) return status;
    status = t->bs->CreateEvent(EVT_NOTIFY_SIGNAL, TPL_CALLBACK, notify_flag,
                                (void *)&t->close_done, &t->close_tok.CompletionToken.Event);
    if (EFI_ERROR(status)) return status;

    EFI_HANDLE *handles = NULL;
    UINTN nh = 0;
    status = t->bs->LocateHandleBuffer(ByProtocol, (EFI_GUID *)&gEfiTcp4SbProtocolGuid,
                                       NULL, &nh, &handles);
    if (EFI_ERROR(status) || nh == 0 || !handles) return EFI_NOT_FOUND;

    EFI_STATUS last_err = EFI_NOT_FOUND;
    for (UINTN i = 0; i < nh; i++) {
        EFI_IPv4_ADDRESS ip = {{0, 0, 0, 0}};
        if (EFI_ERROR(configure_nic_ip(t->bs, handles[i], &ip))) {
            continue;
        }
        EFI_SERVICE_BINDING_PROTOCOL *sb = NULL;
        if (EFI_ERROR(t->bs->HandleProtocol(handles[i], (EFI_GUID *)&gEfiTcp4SbProtocolGuid,
                                            (void **)&sb)) || !sb) {
            continue;
        }
        EFI_HANDLE lh = NULL;
        if (EFI_ERROR(sb->CreateChild(sb, &lh)) || !lh) continue;
        EFI_TCP4_PROTOCOL *listener = NULL;
        if (EFI_ERROR(t->bs->HandleProtocol(lh, (EFI_GUID *)&gEfiTcp4ProtocolGuid,
                                            (void **)&listener)) || !listener) {
            (void)sb->DestroyChild(sb, lh);
            continue;
        }

        EFI_TCP4_CONFIG_DATA cfg;
        zero_bytes(&cfg, sizeof(cfg));
        cfg.TypeOfService = 0;
        cfg.TimeToLive = 64;
        cfg.AccessPoint.UseDefaultAddress = TRUE;
        cfg.AccessPoint.StationPort = FB_TCP_PORT;
        cfg.AccessPoint.ActiveFlag = FALSE;
        cfg.ControlOption = NULL;

        last_err = listener->Configure(listener, &cfg);
        if (EFI_ERROR(last_err)) {
            (void)sb->DestroyChild(sb, lh);
            continue;
        }

        t->sb = sb;
        t->listen_handle = lh;
        t->listener = listener;
        t->ip = ip;
        t->listening = 1;
        last_err = arm_accept(t);
        if (!EFI_ERROR(last_err)) {
            t->bs->FreePool(handles);
            return EFI_SUCCESS;
        }
        (void)listener->Configure(listener, NULL);
        (void)sb->DestroyChild(sb, lh);
        t->sb = NULL;
        t->listen_handle = NULL;
        t->listener = NULL;
        t->listening = 0;
    }
    t->bs->FreePool(handles);
    return last_err;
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
    if (t->listener) {
        (void)t->listener->Configure(t->listener, NULL);
        t->listener = NULL;
    }
    if (t->listen_handle && t->sb) {
        (void)t->sb->DestroyChild(t->sb, t->listen_handle);
        t->listen_handle = NULL;
    }
    if (t->accept_tok.CompletionToken.Event) t->bs->CloseEvent(t->accept_tok.CompletionToken.Event);
    if (t->rx_tok.CompletionToken.Event) t->bs->CloseEvent(t->rx_tok.CompletionToken.Event);
    if (t->tx_tok.CompletionToken.Event) t->bs->CloseEvent(t->tx_tok.CompletionToken.Event);
    if (t->close_tok.CompletionToken.Event) t->bs->CloseEvent(t->close_tok.CompletionToken.Event);
    if (t->rx_buf) { t->bs->FreePool(t->rx_buf); t->rx_buf = NULL; }
}
