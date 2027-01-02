// SPDX-License-Identifier: MIT
#ifndef QCOM_MACOS_BTUSB_H
#define QCOM_MACOS_BTUSB_H

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    QCOM_MACOS_BTUSB_MAX_FIRMWARE = 16 * 1024 * 1024,
    QCOM_MACOS_BTUSB_PACKET = 1024,
    QCOM_MACOS_BTUSB_EVENT = 2 + 255,
};

/* One owner serializes calls. Transfers return byte counts or negative errno.
 * Drain interrupt traffic during WMT, then deliver packets from begin_hci on.
 * resync restores endpoint toggles and starts draining again after a BT reset. */
struct qcom_macos_btusb_transport {
    void *context;
    int (*control)(void *, uint8_t type, uint8_t request, uint16_t value,
                   uint16_t index, uint8_t *data, uint16_t length, unsigned timeout_ms);
    int (*interrupt)(void *, uint8_t packet[QCOM_MACOS_BTUSB_PACKET], unsigned timeout_ms);
    int (*bulk)(void *, bool input, uint8_t *data, uint16_t length, unsigned timeout_ms);
    void (*begin_hci)(void *);
    int (*resync)(void *);
    uint64_t (*now_ms)(void *);
    void (*delay_ms)(void *, unsigned);
};

enum qcom_macos_btusb_chip {
    QCOM_MACOS_BT_NONE = 0,
    QCOM_MACOS_BT_MT7925 = 1,
    QCOM_MACOS_BT_AX210 = 2,
};

struct qcom_macos_btusb {
    struct qcom_macos_btusb_transport io;
    const volatile sig_atomic_t *cancel;
    uint8_t pending[QCOM_MACOS_BTUSB_EVENT + QCOM_MACOS_BTUSB_PACKET];
    size_t buffered;
    int open_cleanup_error;
    enum qcom_macos_btusb_chip chip;
    uint16_t vendor_id, product_id;
};

struct qcom_macos_btusb_version {
    uint8_t hci, lmp;
    uint16_t revision, manufacturer, subversion;
};

struct qcom_macos_btusb_setup {
    const char *stage;
    uint32_t firmware_version;
    uint32_t intel_cnvi_top, intel_cnvr_top, intel_cnvi_bt;
    uint8_t intel_img_type, intel_sbe_type;
    struct qcom_macos_btusb_version version;
    unsigned queries, sections, skipped, blocks, bytes, retries, warm, resets, versions;
};

struct qcom_macos_btusb_scan_stats {
    const char *stage;
    unsigned events, reports, malformed, stopped;
};

struct qcom_macos_btusb_result {
    struct qcom_macos_btusb_setup setup;
    struct qcom_macos_btusb_scan_stats scan;
    const char *stage;
    unsigned matches, connected, nonce_reads, write_acks, disconnected;
    uint64_t interface_id;
    bool bluetooth_only;
};

/* Synchronous probe. The caller owns the uncompressed image and supplies
 * qcom_macos_radio_note(const char *fmt, ...). Only success and a clean no-peer
 * scan (-ENOENT) publish interface_id after USB close. */
int qcom_macos_btusb_run(const uint8_t *firmware, size_t length, struct qcom_macos_btusb_result *result);
int qcom_macos_btusb_run_cancelable(const uint8_t *firmware, size_t length,
                            struct qcom_macos_btusb_result *result, const volatile sig_atomic_t *cancel);

/* Load and release interface 0 for the system's first standard HCI command.
 * On success interface_id identifies the closed IOUSBHostInterface. */
int qcom_macos_btusb_load(const uint8_t *fw, size_t length, struct qcom_macos_btusb_result *result,
                   const volatile sig_atomic_t *cancel);

/* The macOS backend owns only interface 0. A failed open returns the first
 * error. A nonzero open_cleanup_error forbids retry even for -ENODEV/-EBUSY.
 * Close after the last service call. It consumes the session even on failure
 * and returns 0 or negative errno. Preserve any earlier service error. */
int qcom_macos_btusb_open(struct qcom_macos_btusb *bt);
/* Consume an open macOS session and reclaim the same registry entry once.
 * Success preserves cancel and starts a fresh interrupt reader in drain mode.
 * Failure leaves the session closed. A close error forbids another attempt. */
int qcom_macos_btusb_reopen(struct qcom_macos_btusb *bt);
int qcom_macos_btusb_close(struct qcom_macos_btusb *bt);
bool qcom_macos_btusb_system_owner(void);

int qcom_macos_btusb_validate(const uint8_t *firmware, size_t length);
int qcom_macos_btusb_intel_validate(const uint8_t *sfi, size_t sfi_len,
                             const uint8_t *ddc, size_t ddc_len,
                             uint32_t *boot_addr_out);
int qcom_macos_btusb_intel_setup(struct qcom_macos_btusb *bt, const uint8_t *sfi, size_t sfi_len,
                          const uint8_t *ddc, size_t ddc_len,
                          struct qcom_macos_btusb_setup *setup, bool handoff);
int qcom_macos_btusb_intel_resume(struct qcom_macos_btusb *bt, struct qcom_macos_btusb_setup *setup);
/* Transport-level WMT only. The caller owns the open session. */
int qcom_macos_btusb_load_wmt(struct qcom_macos_btusb *bt, const uint8_t *firmware, size_t length,
                       struct qcom_macos_btusb_setup *setup);
int qcom_macos_btusb_init(struct qcom_macos_btusb *bt, const uint8_t *firmware, size_t length,
                   struct qcom_macos_btusb_setup *setup);
int qcom_macos_btusb_probe(struct qcom_macos_btusb *bt, const uint8_t *firmware, size_t length,
                    struct qcom_macos_btusb_result *result);

/* A service may take over the initialized session before or after scanning.
 * USB HCI command/event frames omit the H4 packet-type byte. */
int qcom_macos_btusb_send(struct qcom_macos_btusb *bt, uint16_t opcode, const uint8_t *params, uint8_t length);
int qcom_macos_btusb_event(struct qcom_macos_btusb *bt, uint8_t event[QCOM_MACOS_BTUSB_EVENT], unsigned timeout_ms);

#ifdef __cplusplus
}
#endif
#endif
