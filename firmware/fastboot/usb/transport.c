#define _GNU_SOURCE
#include "usb.h"

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usb/functionfs.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#define GADGET "/sys/kernel/config/usb_gadget/q8b"
#define FFS "/ffs"
#define IDLE_SECONDS 180

struct bulk_pair {
    struct usb_interface_descriptor interface;
    struct usb_endpoint_descriptor_no_audio out, in;
} __attribute__((packed));

struct descriptor_set {
    struct usb_functionfs_descs_head_v2 header;
    __le32 fs_count, hs_count, ss_count;
    struct bulk_pair fs, hs;
    struct usb_interface_descriptor ss_interface;
    struct usb_endpoint_descriptor_no_audio ss_out;
    struct usb_ss_ep_comp_descriptor out_companion;
    struct usb_endpoint_descriptor_no_audio ss_in;
    struct usb_ss_ep_comp_descriptor in_companion;
} __attribute__((packed));

struct transport {
    int in;
    int esp_ready;
    int send_failed;
    const fb_ctx_t *protocol;
};

static struct usb_endpoint_descriptor_no_audio endpoint(unsigned address, unsigned packet_size) {
    return (struct usb_endpoint_descriptor_no_audio) {
        .bLength = USB_DT_ENDPOINT_SIZE,
        .bDescriptorType = USB_DT_ENDPOINT,
        .bEndpointAddress = address,
        .bmAttributes = USB_ENDPOINT_XFER_BULK,
        .wMaxPacketSize = htole16(packet_size),
    };
}

static int descriptors(int ep0) {
    const struct usb_interface_descriptor interface = {
        .bLength = USB_DT_INTERFACE_SIZE,
        .bDescriptorType = USB_DT_INTERFACE,
        .bNumEndpoints = 2,
        .bInterfaceClass = USB_CLASS_VENDOR_SPEC,
        .bInterfaceSubClass = 0x42,
        .bInterfaceProtocol = 0x03,
        .iInterface = 1,
    };
    const struct usb_ss_ep_comp_descriptor companion = {
        .bLength = sizeof(companion),
        .bDescriptorType = USB_DT_SS_ENDPOINT_COMP,
    };
    const struct descriptor_set desc = {
        .header = {
            .magic = htole32(FUNCTIONFS_DESCRIPTORS_MAGIC_V2),
            .length = htole32(sizeof(desc)),
            .flags = htole32(FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC | FUNCTIONFS_HAS_SS_DESC),
        },
        .fs_count = htole32(3), .hs_count = htole32(3), .ss_count = htole32(5),
        .fs = { interface, endpoint(1, 64), endpoint(USB_DIR_IN | 2, 64) },
        .hs = { interface, endpoint(1, 512), endpoint(USB_DIR_IN | 2, 512) },
        .ss_interface = interface,
        .ss_out = endpoint(1, 1024), .out_companion = companion,
        .ss_in = endpoint(USB_DIR_IN | 2, 1024), .in_companion = companion,
    };
    const struct {
        struct usb_functionfs_strings_head header;
        __le16 language;
        char label[sizeof("Fastboot")];
    } __attribute__((packed)) strings = {
        .header = {
            .magic = htole32(FUNCTIONFS_STRINGS_MAGIC),
            .length = htole32(sizeof(strings)),
            .str_count = htole32(1), .lang_count = htole32(1),
        },
        .language = htole16(0x0409),
        .label = "Fastboot",
    };
    if (write(ep0, &desc, sizeof(desc)) != sizeof(desc)) return -1;
    if (write(ep0, &strings, sizeof(strings)) != sizeof(strings)) return -1;
    return 0;
}

static int attribute(const char *path, const char *value) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = write(fd, value, strlen(value));
    close(fd);
    if (n != (ssize_t)strlen(value)) {
        perror(path);
        return -1;
    }
    return 0;
}

static int setup_gadget(void) {
    if (mkdir(GADGET, 0755) || chdir(GADGET)) return -1;
    if (attribute("idVendor", "0x18d1") || attribute("idProduct", "0x4ee0") ||
        attribute("bcdUSB", "0x0200") || mkdir("strings/0x409", 0755) ||
        attribute("strings/0x409/serialnumber", "Q8B-MACOS-01") ||
        attribute("strings/0x409/manufacturer", "Q8B") ||
        attribute("strings/0x409/product", "Q8B USB Fastboot") ||
        mkdir("configs/c.1", 0755) || attribute("configs/c.1/MaxPower", "500") ||
        mkdir("functions/ffs.fastboot", 0755) || mkdir(FFS, 0755) ||
        mount("fastboot", FFS, "functionfs", 0, NULL))
        return -1;

    int ep0 = open(FFS "/ep0", O_RDWR | O_CLOEXEC);
    if (ep0 < 0) return -1;
    if (descriptors(ep0) || symlink(GADGET "/functions/ffs.fastboot", "configs/c.1/fastboot")) {
        close(ep0);
        return -1;
    }
    return ep0;
}

static volatile sig_atomic_t expired;
static void timeout(int signo) {
    (void)signo;
    expired = 1;
}

static int send_response(void *user, const void *data, size_t size) {
    struct transport *usb = user;
    if (usb->send_failed) return -1;
    alarm(10);
    ssize_t written = write(usb->in, data, size);
    alarm(0);
    if (written != (ssize_t)size) {
        usb->send_failed = 1;
        return -1;
    }
    return 0;
}

static void *allocate(void *user, size_t size) {
    (void)user;
    return malloc(size);
}

static void release(void *user, void *buffer, size_t size) {
    (void)user;
    (void)size;
    free(buffer);
}

static int oem(void *user, const char *args, fb_info_fn info, void *ctx,
               char *error, size_t capacity) {
    struct transport *usb = user;
    if (!strcmp(args, "clear-bootfail")) {
        if (!usb->esp_ready || clear_bootfail()) {
            snprintf(error, capacity, "cannot clear standalone boot counter");
            return -1;
        }
        info(ctx, "BOOT_FAIL.CNT cleared");
        return 0;
    }
    if (strcmp(args, "status")) {
        snprintf(error, capacity, "unknown oem command");
        return -1;
    }
    info(ctx, "transport=usb udc=" USB_UDC " root=initramfs");
    info(ctx, usb->esp_ready ? "esp=ok" : "esp=unavailable");
    if (usb->esp_ready) info(ctx, boot_route());
    const fb_ctx_t *fb = usb->protocol;
    if (fb->dl_ready) {
        char status[64];
        unsigned long crc = crc32_z(0, fb->dl_buf, fb->dl_expected);
        snprintf(status, sizeof(status), "downloaded=%zu crc32=%08lx", fb->dl_expected, crc);
        info(ctx, status);
    }
    return 0;
}

/* Always process disable events before accepting another host's commands. */
static int control_event(int fd, fb_ctx_t *fb, int *enabled) {
    struct usb_functionfs_event event;
    if (read(fd, &event, sizeof(event)) != sizeof(event)) return -1;
    switch (event.type) {
    case FUNCTIONFS_ENABLE:
        *enabled = 1;
        fprintf(stderr, "USB enabled\n");
        break;
    case FUNCTIONFS_DISABLE:
    case FUNCTIONFS_UNBIND:
        *enabled = 0;
        fb_proto_release_download(fb);
        break;
    case FUNCTIONFS_SETUP: {
        /* This interface has no class-specific control requests. Stall ep0. */
        ssize_t rc = event.u.setup.bRequestType & USB_DIR_IN
            ? read(fd, NULL, 0) : write(fd, NULL, 0);
        if (rc < 0 && errno != EL2HLT && errno != EIDRM) perror("ep0 stall");
        break;
    }
    }
    return 0;
}

static int session(int control, int out, struct transport *usb) {
    const fb_ops_t ops = {
        .send = send_response,
        .alloc_download = allocate,
        .free_download = release,
        .target_info = usb->esp_ready ? cable_target : NULL,
        .getvar = cable_variable,
        .flash_target = usb->esp_ready ? flash_usb : NULL,
        .prepare_boot = usb->esp_ready ? prepare_boot : NULL,
        .oem_cmd = oem,
        .userspace = 1,
    };
    fb_ctx_t fb;
    fb_proto_init(&fb, &ops, usb);
    usb->protocol = &fb;
    uint8_t buffer[65536];
    int enabled = 0;
    struct pollfd pfd = { .fd = control, .events = POLLIN };
    usb->send_failed = 0;
    int result = 0;
    while (!expired && !usb->send_failed) {
        int ready = poll(&pfd, 1, enabled ? 0 : IDLE_SECONDS * 1000);
        if (ready < 0 || (pfd.revents & (POLLERR | POLLHUP))) {
            result = -1;
            break;
        }
        if (ready) {
            if (control_event(control, &fb, &enabled)) {
                result = -1;
                break;
            }
            continue;
        }
        if (!enabled) break;

        /* For a packet-aligned payload the last read must end at the declared
         * byte count. A host need not send a zero-length terminator. */
        size_t want = 1024;
        if (fb.expecting_data) {
            size_t left = fb.dl_expected - fb.dl_received;
            want = left < sizeof(buffer) ? left : sizeof(buffer);
        }
        alarm(IDLE_SECONDS);
        ssize_t n = read(out, buffer, want);
        alarm(0);
        if (n < 0) {
            if (errno == ESHUTDOWN || errno == ENODEV) {
                enabled = 0;
                fb_proto_release_download(&fb);
                continue;
            }
            if (!expired) result = -1;
            break;
        }
        if (!n) continue;
        int cable = !fb.expecting_data && n >= 10 && !memcmp(buffer, "flash:q8b-", 10);
        if (cable && (n != 14 || memchr(buffer, 0, 14)))
            send_response(usb, "FAILinvalid cable target", 24);
        else
            fb_proto_handle_packet(&fb, buffer, (size_t)n);
        if (cable) fb_proto_release_download(&fb);
        if (fb.pending_action != FB_ACT_NONE) {
            result = fb.pending_action;
            break;
        }
    }
    fb_proto_release_download(&fb);
    usb->protocol = NULL;
    return result;
}

int usb_serve(int esp_ready) {
    struct sigaction sa = { .sa_handler = timeout };
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGALRM, &sa, NULL)) return -1;
    int control = setup_gadget();
    if (control < 0) return -1;
    int out = open(FFS "/ep1", O_RDONLY | O_CLOEXEC);
    int in = open(FFS "/ep2", O_WRONLY | O_CLOEXEC);
    struct transport usb = { .in = in, .esp_ready = esp_ready };
    int result = -1;
    if (out >= 0 && in >= 0) {
        for (int tries = 0; tries < 150 && access("/sys/class/udc/" USB_UDC, F_OK); tries++)
            usleep(100000);
        do {
            if (attribute("UDC", USB_UDC)) {
                result = -1;
                break;
            }
            fprintf(stderr, "bound " USB_UDC "\n");
            result = session(control, out, &usb);
            usleep(250000);
            if (attribute("UDC", "\n")) break;
            usleep(400000);
        } while (result == FB_ACT_REBOOT_BOOTLOADER);
    }
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    close(control);
    return result;
}
