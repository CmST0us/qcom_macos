// SPDX-License-Identifier: MIT
#ifndef Q8B_BTUSB_H
#define Q8B_BTUSB_H

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    Q8B_BTUSB_MAX_FIRMWARE = 16 * 1024 * 1024,
    Q8B_BTUSB_PACKET = 1024,
    Q8B_BTUSB_EVENT = 2 + 255,
};

/* One owner serializes calls. Transfers return byte counts or negative errno.
 * Drain interrupt traffic during WMT, then deliver packets from begin_hci on.
 * resync restores endpoint toggles and starts draining again after a BT reset. */
struct q8b_btusb_transport {
    void *context;
    int (*control)(void *, uint8_t type, uint8_t request, uint16_t value,
                   uint16_t index, uint8_t *data, uint16_t length, unsigned timeout_ms);
    int (*interrupt)(void *, uint8_t packet[Q8B_BTUSB_PACKET], unsigned timeout_ms);
    int (*bulk)(void *, bool input, uint8_t *data, uint16_t length, unsigned timeout_ms);
    void (*begin_hci)(void *);
    int (*resync)(void *);
    uint64_t (*now_ms)(void *);
    void (*delay_ms)(void *, unsigned);
};

enum q8b_btusb_chip {
    Q8B_BT_NONE = 0,
    Q8B_BT_MT7925 = 1,
    Q8B_BT_AX210 = 2,
};

struct q8b_btusb {
    struct q8b_btusb_transport io;
    const volatile sig_atomic_t *cancel;
    uint8_t pending[Q8B_BTUSB_EVENT + Q8B_BTUSB_PACKET];
    size_t buffered;
    int open_cleanup_error;
    enum q8b_btusb_chip chip;
    uint16_t vendor_id, product_id;
};

struct q8b_btusb_version {
    uint8_t hci, lmp;
    uint16_t revision, manufacturer, subversion;
};

struct q8b_btusb_setup {
    const char *stage;
    uint32_t firmware_version;
    uint32_t intel_cnvi_top, intel_cnvr_top, intel_cnvi_bt;
    uint8_t intel_img_type, intel_sbe_type;
    struct q8b_btusb_version version;
    unsigned queries, sections, skipped, blocks, bytes, retries, warm, resets, versions;
};

struct q8b_btusb_scan_stats {
    const char *stage;
    unsigned events, reports, malformed, stopped;
};

struct q8b_btusb_result {
    struct q8b_btusb_setup setup;
    struct q8b_btusb_scan_stats scan;
    const char *stage;
    unsigned matches, connected, nonce_reads, write_acks, disconnected;
    uint64_t interface_id;
    bool bluetooth_only;
};

/* Synchronous probe. The caller owns the uncompressed image and supplies
 * q8b_radio_note(const char *fmt, ...). Only success and a clean no-peer
 * scan (-ENOENT) publish interface_id after USB close. */
int q8b_btusb_run(const uint8_t *firmware, size_t length, struct q8b_btusb_result *result);
int q8b_btusb_run_cancelable(const uint8_t *firmware, size_t length,
                            struct q8b_btusb_result *result, const volatile sig_atomic_t *cancel);

/* Load and release interface 0 for the system's first standard HCI command.
 * On success interface_id identifies the closed IOUSBHostInterface. */
int q8b_btusb_load(const uint8_t *fw, size_t length, struct q8b_btusb_result *result,
                   const volatile sig_atomic_t *cancel);

/* The macOS backend owns only interface 0. A failed open returns the first
 * error. A nonzero open_cleanup_error forbids retry even for -ENODEV/-EBUSY.
 * Close after the last service call. It consumes the session even on failure
 * and returns 0 or negative errno. Preserve any earlier service error. */
int q8b_btusb_open(struct q8b_btusb *bt);
/* Consume an open macOS session and reclaim the same registry entry once.
 * Success preserves cancel and starts a fresh interrupt reader in drain mode.
 * Failure leaves the session closed. A close error forbids another attempt. */
int q8b_btusb_reopen(struct q8b_btusb *bt);
int q8b_btusb_close(struct q8b_btusb *bt);
bool q8b_btusb_system_owner(void);

int q8b_btusb_validate(const uint8_t *firmware, size_t length);
int q8b_btusb_intel_validate(const uint8_t *sfi, size_t sfi_len,
                             const uint8_t *ddc, size_t ddc_len,
                             uint32_t *boot_addr_out);
int q8b_btusb_intel_setup(struct q8b_btusb *bt, const uint8_t *sfi, size_t sfi_len,
                          const uint8_t *ddc, size_t ddc_len,
                          struct q8b_btusb_setup *setup, bool handoff);
int q8b_btusb_intel_resume(struct q8b_btusb *bt, struct q8b_btusb_setup *setup);
/* Transport-level WMT only. The caller owns the open session. */
int q8b_btusb_load_wmt(struct q8b_btusb *bt, const uint8_t *firmware, size_t length,
                       struct q8b_btusb_setup *setup);
int q8b_btusb_init(struct q8b_btusb *bt, const uint8_t *firmware, size_t length,
                   struct q8b_btusb_setup *setup);
int q8b_btusb_probe(struct q8b_btusb *bt, const uint8_t *firmware, size_t length,
                    struct q8b_btusb_result *result);

/* A service may take over the initialized session before or after scanning.
 * USB HCI command/event frames omit the H4 packet-type byte. */
int q8b_btusb_send(struct q8b_btusb *bt, uint16_t opcode, const uint8_t *params, uint8_t length);
int q8b_btusb_event(struct q8b_btusb *bt, uint8_t event[Q8B_BTUSB_EVENT], unsigned timeout_ms);

#ifdef __cplusplus
}
#endif
#endif
