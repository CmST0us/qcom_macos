#ifndef QCOM_MACOS_FB_TCP_H
#define QCOM_MACOS_FB_TCP_H

#include "fb_uefi_ext.h"
#include "fb_proto.h"

#define FB_TCP_PORT 5554

typedef struct {
    EFI_BOOT_SERVICES *bs;
    EFI_SYSTEM_TABLE *st;
    EFI_SERVICE_BINDING_PROTOCOL *sb;
    EFI_HANDLE listen_handle;
    EFI_TCP4_PROTOCOL *listener;
    EFI_HANDLE conn_handle;
    EFI_TCP4_PROTOCOL *conn;
    EFI_IPv4_ADDRESS ip;
    int listening;
    int connected;

    EFI_TCP4_LISTEN_TOKEN accept_tok;
    volatile int accept_done;

    EFI_TCP4_IO_TOKEN rx_tok;
    EFI_TCP4_RECEIVE_DATA rx_data;
    volatile int rx_done;
    UINT8 *rx_buf;

    EFI_TCP4_IO_TOKEN tx_tok;
    EFI_TCP4_TRANSMIT_DATA tx_data;
    volatile int tx_done;

    EFI_TCP4_CLOSE_TOKEN close_tok;
    volatile int close_done;

    /* Fastboot TCP v1 framing state */
    int hs_sent;
    UINT8 hs_buf[4];
    UINTN hs_len;
    int hs_done;
    UINT8 hdr_buf[8];
    UINTN hdr_len;
    UINT64 pkt_rem;
    UINT8 cmd_buf[512];
    UINTN cmd_len;
    int cmd_mode;

    fb_ctx_t *fb;
} fb_tcp_t;

EFI_STATUS fb_tcp_start(fb_tcp_t *t, EFI_SYSTEM_TABLE *st, fb_ctx_t *fb);
void fb_tcp_poll(fb_tcp_t *t);
int fb_tcp_send(void *user, const void *data, size_t len);
void fb_tcp_stop(fb_tcp_t *t);

#endif
