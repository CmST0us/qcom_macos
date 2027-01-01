/* QCOM USB Device ABI and enumeration reference: qualcomm/fastboot.efi
 * b19f5861648d, src/proto/usb_device.rs, src/usb_device.rs and src/main.rs.
 * AbortXfer and OEM ownership follow QcomModulePkg/Include/Protocol/EFIUsbDevice.h.
 * The protocol methods take no This argument. Only the wire descriptors
 * use byte packing. Event payloads and the descriptor set use the EFI ABI.
 */
#include "fb_usb_efi.h"
#include "fb_uefi_ext.h"

enum {
    BULK_OUT = 0x01,
    BULK_IN = 0x81,
    COMMAND_BYTES = 4096,
    RECEIVE_BYTES = 1024 * 1024,
    RESPONSE_BYTES = 256,
    POLL_US = 50,
    SEND_TIMEOUT_US = 10 * 1000 * 1000,
    ABORT_TIMEOUT_US = 100 * 1000,
};

enum usb_event {
    USB_NO_EVENT,
    USB_STATE_CHANGE,
    USB_TRANSFER,
    USB_OEM_EVENT,
};

enum usb_state { USB_CONNECTED, USB_DISCONNECTED };
enum usb_transfer_status { USB_ACTIVE, USB_COMPLETE, USB_CANCELLED, USB_FAILED };

struct usb_transfer {
    UINT32 status;
    UINT8 endpoint;
    UINTN completed;
    void *buffer;
};

union usb_event_data {
    UINT32 state;
    struct usb_transfer transfer;
    struct {
        EFI_GUID guid;
        UINTN version;
        UINTN size;
        void *context;
    } oem;
};

struct usb_descriptor_set {
    const UINT8 *device;
    const UINT8 *const *configurations;
    const UINT8 *ss_device;
    const UINT8 *const *ss_configurations;
    const UINT8 *qualifier;
    const UINT8 *bos;
    UINT8 string_count;
    const void *const *strings;
};

struct qcom_usb_device {
    UINTN revision;
    void *Start;
    EFI_STATUS (*Send)(UINT8 endpoint, UINTN size, void *buffer);
    EFI_STATUS (*HandleEvent)(UINT32 *event, UINTN *size, union usb_event_data *data);
    EFI_STATUS (*AllocateTransferBuffer)(UINTN size, void **buffer);
    EFI_STATUS (*FreeTransferBuffer)(void *buffer);
    EFI_STATUS (*Stop)(void);
    EFI_STATUS (*AbortXfer)(UINT8 endpoint);
    void *SetEndpointStallState;
    EFI_STATUS (*StartEx)(const struct usb_descriptor_set *descriptors);
};

_Static_assert(offsetof(struct qcom_usb_device, StartEx) == 72, "QCOM StartEx slot");
_Static_assert(offsetof(struct usb_descriptor_set, strings) == 56, "QCOM string table");
_Static_assert(offsetof(struct usb_transfer, completed) == 8, "QCOM transfer count");
_Static_assert(sizeof(struct usb_transfer) == 24, "QCOM transfer outcome");
_Static_assert(sizeof(union usb_event_data) == 40, "QCOM event payload");

/* Little-endian USB descriptors. Both speeds expose one Fastboot interface
 * (ff/42/03), with the same device identity and string indices. */
#define USB_LE16(value) ((value) & 0xff), ((value) >> 8)
#define FASTBOOT_ID USB_LE16(0x18d1), USB_LE16(0xd00d), USB_LE16(0x0100)
#define FASTBOOT_INTERFACE 9, 4, 0, 0, 2, 0xff, 0x42, 0x03, 4

static const UINT8 hs_device[] = {
    18, 1, USB_LE16(0x0210), 0, 0, 0, 64, FASTBOOT_ID, 1, 2, 3, 1
};
static const UINT8 ss_device[] = {
    18, 1, USB_LE16(0x0300), 0, 0, 0, 9, FASTBOOT_ID, 1, 2, 3, 1
};
static const UINT8 qualifier[] = {
    10, 6, USB_LE16(0x0200), 0xff, 0xff, 0xff, 64, 1, 0
};
static const UINT8 hs_configuration[] = {
    9, 2, USB_LE16(32), 1, 1, 0, 0x80, 0x50,
    FASTBOOT_INTERFACE,
    7, 5, BULK_IN,  2, USB_LE16(512), 0,
    7, 5, BULK_OUT, 2, USB_LE16(512), 1,
};
static const UINT8 ss_configuration[] = {
    9, 2, USB_LE16(44), 1, 1, 0, 0x80, 0x10,
    FASTBOOT_INTERFACE,
    7, 5, BULK_IN,  2, USB_LE16(1024), 0,
    6, 0x30, 4, 0, 0, 0,  /* SuperSpeed endpoint companion */
    7, 5, BULK_OUT, 2, USB_LE16(1024), 0,
    6, 0x30, 4, 0, 0, 0,
};
static const UINT8 bos[] = {
    5, 0x0f, USB_LE16(42), 3,
    7, 0x10, 2, 6, 0, 0, 0,                         /* USB 2.0 extension */
    10, 0x10, 3, 0, USB_LE16(0x0e), 1, 7, 0x65, 0,  /* SuperSpeed */
    20, 0x10, 0x0a, 0, 1, 0, 0, 0, 0, 0x11, 0, 0,  /* SuperSpeedPlus */
    0x30, 0x40, 0x0a, 0, 0xb0, 0x40, 0x0a, 0,
};
_Static_assert(sizeof(hs_configuration) == 32, "USB 2 configuration length");
_Static_assert(sizeof(ss_configuration) == 44, "USB 3 configuration length");
_Static_assert(sizeof(bos) == 42, "USB BOS length");

/* The two header bytes replace the UTF-16 terminator in bLength. */
#define USB_STRING(name, text) \
    static const struct { \
        UINT8 length, type; \
        CHAR16 value[sizeof(text) / sizeof(CHAR16)]; \
    } name = {sizeof(text), 3, text}

static const UINT8 language[] = {4, 3, USB_LE16(0x0409)};
USB_STRING(manufacturer, u"Q8B");
USB_STRING(product, u"Q8B USB Fastboot");
USB_STRING(serial_number, u"Q8B-MACOS-01");
USB_STRING(interface_name, u"fastboot");

static const void *const strings[] = {
    language, &manufacturer, &product, &serial_number, &interface_name
};
static const UINT8 *const hs_configurations[] = {hs_configuration};
static const UINT8 *const ss_configurations[] = {ss_configuration};
static const struct usb_descriptor_set descriptors = {
    .device = hs_device,
    .configurations = hs_configurations,
    .ss_device = ss_device,
    .ss_configurations = ss_configurations,
    .qualifier = qualifier,
    .bos = bos,
    .string_count = sizeof(strings) / sizeof(strings[0]),
    .strings = strings,
};

typedef EFI_STATUS (*create_event_ex_fn)(UINT32, UINTN, EFI_EVENT_NOTIFY, const void *,
                                         const EFI_GUID *, EFI_EVENT *);
typedef EFI_STATUS (*signal_event_fn)(EFI_EVENT);

static void controller_notify(EFI_EVENT event, void *context) {
    (void)event;
    (void)context;
}

static EFI_STATUS initialize_controller(EFI_BOOT_SERVICES *bs) {
    static const EFI_GUID init_usb_controller = {
        0x1c0cffce, 0xfc8d, 0x4e44, {0x8c, 0x78, 0x9c, 0x9e, 0x5b, 0x53, 0x0d, 0x36}
    };
    create_event_ex_fn create = (create_event_ex_fn)bs->CreateEventEx;
    signal_event_fn signal = (signal_event_fn)bs->SignalEvent;
    if (!create || !signal || !bs->CloseEvent) return EFI_UNSUPPORTED;

    EFI_EVENT event;
    EFI_STATUS status = create(EVT_NOTIFY_SIGNAL, TPL_CALLBACK, controller_notify, NULL,
                               &init_usb_controller, &event);
    if (status) return status;
    status = signal(event);
    EFI_STATUS closed = bs->CloseEvent(event);
    return status ? status : closed;
}

/* Fastboot is host driven. We finish each IN before posting the next OUT,
 * so there is at most one request owned by the controller at any time. */
struct usb_session {
    EFI_BOOT_SERVICES *bs;
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL *input;
    struct qcom_usb_device *device;
    fb_ctx_t *fb;
    void *rx;
    void *tx;
    BOOLEAN connected;
    UINT8 pending_endpoint;
    UINTN requested;
    BOOLEAN aborting;
    EFI_STATUS send_status;
    BOOLEAN okay_sent;
};

/* fb_ops_t passes the backend's user pointer to every callback. Bind the
 * synchronous sender separately so storage callbacks keep their own user. */
static struct usb_session *active_session;

static EFI_STATUS submit(struct usb_session *usb, UINT8 endpoint, UINTN size) {
    if (!usb->connected || usb->pending_endpoint) return EFI_NOT_READY;
    void *buffer = endpoint == BULK_IN ? usb->tx : usb->rx;
    EFI_STATUS status = usb->device->Send(endpoint, size, buffer);
    if (status) return status;
    usb->pending_endpoint = endpoint;
    usb->requested = size;
    return EFI_SUCCESS;
}

static EFI_STATUS poll_usb(struct usb_session *usb, UINTN *received) {
    UINT32 event = USB_NO_EVENT;
    union usb_event_data data = {0};
    UINTN size = sizeof(data);
    *received = 0;
    EFI_STATUS status = usb->device->HandleEvent(&event, &size, &data);
    if (status == EFI_NOT_READY) event = USB_NO_EVENT;
    else if (status) return status;

    switch (event) {
    case USB_NO_EVENT:
        if (!usb->connected && !usb->aborting && usb->bs->Stall) usb->bs->Stall(100);
        return EFI_SUCCESS;
    case USB_OEM_EVENT:
        /* EFIUsbDevice.h assigns ownership of the OEM context to the client. */
        if (data.oem.context) {
            if (!usb->bs->FreePool) return EFI_UNSUPPORTED;
            return usb->bs->FreePool(data.oem.context);
        }
        return EFI_SUCCESS;
    case USB_STATE_CHANGE:
        if (data.state == USB_CONNECTED) {
            /* Q8B link retraining can repeat Connected with a command still
             * queued (qualcomm/fastboot.efi#24). Only a transfer event retires it. */
            usb->connected = TRUE;
            return EFI_SUCCESS;
        }
        if (data.state != USB_DISCONNECTED) return EFI_DEVICE_ERROR;
        usb->connected = FALSE;
        return EFI_CONNECTION_RESET;
    case USB_TRANSFER:
        break;
    default:
        return EFI_SUCCESS;
    }

    const struct usb_transfer *transfer = &data.transfer;
    if (!usb->pending_endpoint || transfer->endpoint != usb->pending_endpoint ||
        transfer->status == USB_ACTIVE) return EFI_SUCCESS;

    void *buffer = transfer->endpoint == BULK_IN ? usb->tx : usb->rx;
    if (transfer->buffer && transfer->buffer != buffer) return EFI_DEVICE_ERROR;
    usb->pending_endpoint = 0;
    if (usb->aborting) return EFI_SUCCESS;
    if (transfer->status == USB_CANCELLED || transfer->status == USB_FAILED) {
        /* macOS may clear a pipe while opening the next Fastboot process.
         * A cancelled OUT retires that request, not the physical connection.
         * Discard any partial download and re-arm if still connected. */
        return EFI_CONNECTION_RESET;
    }
    if (transfer->status != USB_COMPLETE || transfer->completed > usb->requested)
        return EFI_DEVICE_ERROR;
    if (transfer->endpoint == BULK_IN)
        return transfer->completed == usb->requested ? EFI_SUCCESS : EFI_DEVICE_ERROR;
    if (usb->connected) *received = transfer->completed;
    return EFI_SUCCESS;
}

static EFI_STATUS wait_for_completion(struct usb_session *usb, UINTN timeout_us) {
    for (UINTN elapsed = 0; usb->pending_endpoint; elapsed += POLL_US) {
        if (elapsed >= timeout_us) return EFI_TIMEOUT;
        UINTN ignored;
        EFI_STATUS status = poll_usb(usb, &ignored);
        if (usb->aborting && status == EFI_CONNECTION_RESET) continue;
        if (status) return status;
        if (usb->pending_endpoint && usb->bs->Stall) usb->bs->Stall(POLL_US);
    }
    return EFI_SUCCESS;
}

static void retire_transfer(struct usb_session *usb) {
    /* A bus reset can already have cancelled the transfer. In either case
     * wait for its notification before reusing or freeing the buffer. */
    usb->aborting = TRUE;
    if (usb->device->AbortXfer) (void)usb->device->AbortXfer(usb->pending_endpoint);
    (void)wait_for_completion(usb, ABORT_TIMEOUT_US);
    usb->aborting = FALSE;
}

static EFI_STATUS send_response(struct usb_session *usb, const UINT8 *data, size_t len) {
    if (!data || len < 4 || len > RESPONSE_BYTES) return EFI_INVALID_PARAMETER;
    if (usb->pending_endpoint) return EFI_NOT_READY;
    UINT8 *response = usb->tx;
    for (size_t i = 0; i < len; ++i) response[i] = data[i];
    EFI_STATUS status = submit(usb, BULK_IN, len);
    if (status) return status;

    /* Send only enqueues. Retire each INFO/OKAY before reusing the buffer. */
    status = wait_for_completion(usb, SEND_TIMEOUT_US);
    if (status) return status;
    usb->okay_sent = data[0] == 'O' && data[1] == 'K' && data[2] == 'A' && data[3] == 'Y';
    return EFI_SUCCESS;
}

static int usb_send(void *user, const void *data, size_t len) {
    struct usb_session *usb = active_session;
    if (!usb || user != usb->fb->user || usb->send_status) return -1;
    /* fb_proto may emit several INFO packets and ignores send's result. */
    usb->send_status = send_response(usb, data, len);
    return usb->send_status ? -1 : 0;
}

static EFI_STATUS queue_receive(struct usb_session *usb) {
    const fb_ctx_t *fb = usb->fb;
    UINTN size = COMMAND_BYTES;
    if (fb->expecting_data) {
        if (!fb->dl_buf || fb->dl_received >= fb->dl_expected || fb->dl_expected > fb->dl_cap)
            return EFI_DEVICE_ERROR;
        /* An exact multiple of the packet size need not end in a ZLP. */
        size = fb->dl_expected - fb->dl_received;
        if (size > RECEIVE_BYTES) size = RECEIVE_BYTES;
    }
    return submit(usb, BULK_OUT, size);
}

static EFI_STATUS discard_transfer(struct usb_session *usb) {
    fb_ctx_t *fb = usb->fb;
    fb->pending_action = FB_ACT_NONE;
    fb_proto_release_download(fb);
    usb->send_status = EFI_SUCCESS;
    if (usb->pending_endpoint) {
        retire_transfer(usb);
        if (usb->pending_endpoint) return EFI_CONNECTION_RESET;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS serve_packets(struct usb_session *usb) {
    fb_ctx_t *fb = usb->fb;
    UINTN polls = 0;
    for (;;) {
        /* A missing data cable must not trap the operator in this EFI
         * application. Poll the console only between host commands. */
        if (!fb->expecting_data && !(polls++ % 256) && usb->input && usb->input->ReadKeyStroke) {
            EFI_INPUT_KEY key;
            if (!usb->input->ReadKeyStroke(usb->input, &key) &&
                (key.ScanCode == SCAN_ESC || key.UnicodeChar == 'q' || key.UnicodeChar == 'Q'))
                return EFI_SUCCESS;
        }
        EFI_STATUS status = EFI_SUCCESS;
        if (usb->connected && !usb->pending_endpoint) status = queue_receive(usb);
        UINTN received = 0;
        if (!status) status = poll_usb(usb, &received);
        /* Ignore OUT ZLPs. The next read uses the same remaining count. */
        if (!status && received) {
            usb->okay_sent = FALSE;
            fb_proto_handle_packet(fb, usb->rx, received);
            status = usb->send_status;
        }
        /* Defer releasing the download until all backend callbacks return. */
        if (status == EFI_CONNECTION_RESET) status = discard_transfer(usb);
        if (status) return status;
        if (fb->pending_action != FB_ACT_NONE)
            return usb->okay_sent ? EFI_SUCCESS : EFI_DEVICE_ERROR;
    }
}

static EFI_STATUS run_device(struct usb_session *usb) {
    struct qcom_usb_device *device = usb->device;
    EFI_STATUS status = device->StartEx(&descriptors);
    if (status) return status;

    status = device->AllocateTransferBuffer(RECEIVE_BYTES, &usb->rx);
    if (status) {
        device->Stop();
        return status;
    }
    status = device->AllocateTransferBuffer(RESPONSE_BYTES, &usb->tx);
    if (!status) {
        fb_ctx_t *fb = usb->fb;
        int (*saved_send)(void *, const void *, size_t) = fb->ops.send;
        fb->ops.send = usb_send;
        status = serve_packets(usb);
        fb->ops.send = saved_send;
        if (usb->pending_endpoint && status != EFI_CONNECTION_RESET) retire_transfer(usb);
        /* Leave unretired DMA to Stop if the controller lost an abort event. */
        if (usb->pending_endpoint != BULK_IN) {
            EFI_STATUS released = device->FreeTransferBuffer(usb->tx);
            if (!status) status = released;
        }
    }
    if (usb->pending_endpoint != BULK_OUT) {
        EFI_STATUS released = device->FreeTransferBuffer(usb->rx);
        if (!status) status = released;
    }
    EFI_STATUS stopped = device->Stop();
    if (stopped) return stopped;
    return status;
}

static EFI_STATUS open_device(struct usb_session *usb) {
    EFI_BOOT_SERVICES *bs = usb->bs;
    EFI_STATUS status = initialize_controller(bs);
    if (status) return status;
    void *interface = NULL;
    status = bs->LocateProtocol((EFI_GUID *)&gQcomUsbDeviceProtocolGuid, NULL, &interface);
    if (status) return status;
    struct qcom_usb_device *device = interface;
    if (!device || !device->StartEx || !device->Send || !device->HandleEvent ||
        !device->AllocateTransferBuffer || !device->FreeTransferBuffer || !device->Stop)
        return EFI_UNSUPPORTED;

    usb->device = device;
    return EFI_SUCCESS;
}

EFI_STATUS fb_usb_serve(EFI_SYSTEM_TABLE *system, fb_ctx_t *fb) {
    if (!system || !system->BootServices || !fb || fb->pending_action != FB_ACT_NONE)
        return EFI_INVALID_PARAMETER;
    if (active_session) return EFI_NOT_READY;
    if (!system->BootServices->LocateProtocol) return EFI_UNSUPPORTED;

    struct usb_session usb = {.bs = system->BootServices, .fb = fb};
    EFI_STATUS status;
    active_session = &usb;
    for (;;) {
        usb.input = system->ConIn;
        status = open_device(&usb);
        if (status) break;
        status = run_device(&usb);
        if (status != EFI_CONNECTION_RESET || !usb.pending_endpoint) break;
        /* Reopen only if a disconnect left an unretired request.
         * Stop invalidates the old protocol. Keep the caller's installer. */
        usb = (struct usb_session){.bs = system->BootServices, .fb = fb};
    }
    active_session = NULL;
    if (status) {
        fb->pending_action = FB_ACT_NONE;
        fb_proto_release_download(fb);
    }
    return status;
}
