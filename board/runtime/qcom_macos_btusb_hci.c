// SPDX-License-Identifier: MIT
// MT7925 wire protocol per Linux drivers/bluetooth/{btusb,btmtk}.c.
// The WMT replies use EP0 even while the HCI event pipe is active.
#include "qcom_macos_btusb_internal.h"

enum {
    ControlMs = 1000, CommandMs = 2000,
    PatchHeader = 32, MapStart = PatchHeader + 64, MapSize = 64,
    MapPrefix = 12, BlockSize = 250, MaxSections = 64,
    WmtPatch = 1, WmtFunction = 6, WmtQuery = 4, WmtEventSize = 64,
    FunctionOn = 0x0404, FunctionStarting = 0x0420,
    ChipID = 0x70010200, EndpointOption = 0x74011890,
    ResetControl = 0x70028610, ResetStatus = 0x70002510,
};

static uint32_t get_le32(const uint8_t *p)
{
    return get_le16(p) | (uint32_t)get_le16(p + 2) << 16;
}

static int transfer(struct qcom_macos_btusb *bt, uint8_t type, uint8_t request, uint32_t reg,
                    uint8_t *data, uint16_t length)
{
    if (cancelled(bt)) return -ECANCELED;
    int n = bt->io.control(bt->io.context, type, request, reg >> 16, reg & 0xffff,
                           data, length, ControlMs);
    if (n < 0) return n;
    return n == length ? 0 : -EIO;
}

static int reg_read(struct qcom_macos_btusb *bt, bool uhw, uint32_t reg, uint32_t *value)
{
    uint8_t data[4];
    int rc = transfer(bt, uhw ? 0xde : 0xc0, uhw ? 1 : 0x63, reg, data, sizeof data);
    if (!rc) *value = get_le32(data);
    return rc;
}

static int uhw_write(struct qcom_macos_btusb *bt, uint32_t reg, uint32_t value)
{
    uint8_t data[4];
    put_le16(data, (uint16_t)value);
    put_le16(data + 2, value >> 16);
    return transfer(bt, 0x5e, 2, reg, data, sizeof data);
}

int qcom_macos_btusb_send(struct qcom_macos_btusb *bt, uint16_t opcode, const uint8_t *params, uint8_t length)
{
    uint8_t cmd[3 + 255];
    if (length && !params) return -EINVAL;
    put_le16(cmd, opcode);
    cmd[2] = length;
    if (length) memcpy(cmd + 3, params, length);
    return transfer(bt, 0x20, 0, 0, cmd, 3 + length);
}

int qcom_macos_btusb_until(struct qcom_macos_btusb *bt, uint8_t event[QCOM_MACOS_BTUSB_EVENT], uint64_t deadline)
{
    // A USB packet can split a header or contain the tail and the next event.
    for (;;) {
        if (cancelled(bt)) return -ECANCELED;
        uint64_t now = now_ms(bt);
        if (now >= deadline) return -ETIMEDOUT;
        if (bt->buffered >= 2) {
            size_t size = 2u + bt->pending[1];
            if (bt->buffered >= size) {
                memcpy(event, bt->pending, size);
                bt->buffered -= size;
                memmove(bt->pending, bt->pending + size, bt->buffered);
                return (int)size;
            }
        }
        unsigned wait = (unsigned)(deadline - now);
        if (bt->cancel && wait > 100) wait = 100;
        int n = bt->io.interrupt(bt->io.context, bt->pending + bt->buffered, wait);
        if (n == -ETIMEDOUT && wait < deadline - now) continue;
        if (n < 0) return n;
        if (n > QCOM_MACOS_BTUSB_PACKET) return -EOVERFLOW;
        bt->buffered += (unsigned)n;
    }
}

int qcom_macos_btusb_event(struct qcom_macos_btusb *bt, uint8_t event[QCOM_MACOS_BTUSB_EVENT], unsigned timeout_ms)
{
    return qcom_macos_btusb_until(bt, event, now_ms(bt) + timeout_ms);
}

static int wait_complete(struct qcom_macos_btusb *bt, uint16_t opcode, uint8_t *reply, uint8_t expected)
{
    uint64_t deadline = now_ms(bt) + CommandMs;
    uint8_t event[QCOM_MACOS_BTUSB_EVENT];
    for (;;) {
        int n = qcom_macos_btusb_until(bt, event, deadline);
        if (n < 0) return n;
        if (event[0] == 0x10) return -EIO; // Hardware Error
        if (event[0] == 0x0f && n == 6 && get_le16(event + 4) == opcode && event[2])
            return -EIO;
        if (event[0] != 0x0e || n < 6 || get_le16(event + 3) != opcode) continue;
        if (event[5]) return -EIO;
        if (n != 6 + expected) return -EPROTO;
        if (expected) memcpy(reply, event + 6, expected);
        return 0;
    }
}

int qcom_macos_btusb_complete(struct qcom_macos_btusb *bt, uint16_t opcode, const uint8_t *params,
                        uint8_t length, uint8_t *reply, uint8_t expected)
{
    int rc = qcom_macos_btusb_send(bt, opcode, params, length);
    if (rc) return rc;
    return wait_complete(bt, opcode, reply, expected);
}

// Bluetooth Core Vol 4 Part B 2.2.1-2: historical device request and
// interface 0. Compare to the version read with the standard device request.
int qcom_macos_btusb_check_version(struct qcom_macos_btusb *bt, const struct qcom_macos_btusb_version *version,
                             bool legacy, int *control_rc)
{
    uint8_t command[] = {0x01, 0x10, 0};
    uint8_t data[8];
    *control_rc = transfer(bt, legacy ? 0x20 : 0x21, legacy ? 0xe0 : 0, 0, command, sizeof command);
    if (*control_rc) return *control_rc;
    int rc = wait_complete(bt, 0x1001, data, sizeof data);
    if (rc) return rc;
    if (data[0] != version->hci || get_le16(data + 1) != version->revision ||
        data[3] != version->lmp || get_le16(data + 4) != version->manufacturer ||
        get_le16(data + 6) != version->subversion) return -EPROTO;
    return 0;
}

int qcom_macos_btusb_validate(const uint8_t *fw, size_t length)
{
    if (!fw || length < MapStart || length > QCOM_MACOS_BTUSB_MAX_FIRMWARE) return -EINVAL;
    uint32_t count = get_le32(fw + PatchHeader + 12);
    if (!count || count > MaxSections || count > (length - MapStart) / MapSize)
        return -EINVAL;

    // Preflight every section before writing any RAM. Empty sections can
    // describe metadata at the end of the image, with nonzero secsize.
    size_t first_byte = MapStart + count * MapSize;
    bool has_data = false;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *map = fw + MapStart + i * MapSize;
        size_t offset = get_le32(map + 4), size = get_le32(map + 8);
        size_t download = get_le32(map + 16);
        if (!size && !download) continue;
        if (offset < first_byte || offset > length || size > length - offset || download > size)
            return -EINVAL;
        if (download) has_data = true;
    }
    return has_data ? 0 : -EINVAL;
}

static int wmt(struct qcom_macos_btusb *bt, uint8_t op, uint8_t flag, const uint8_t *data,
               unsigned length, uint8_t event[WmtEventSize])
{
    if (length > BlockSize) return -EINVAL;
    uint8_t params[5 + BlockSize] = {1, op, (uint8_t)(length + 1), 0, flag};
    memcpy(params + 5, data, length);
    int rc = qcom_macos_btusb_send(bt, 0xfc6f, params, (uint8_t)(5 + length));
    if (rc) return rc;
    uint64_t deadline = now_ms(bt) + CommandMs;
    while (!cancelled(bt)) {
        uint64_t now = now_ms(bt);
        if (now >= deadline) return -ETIMEDOUT;
        unsigned wait = (unsigned)(deadline - now);
        int n = bt->io.control(bt->io.context, 0xc0, 1, 0x30, 0, event, WmtEventSize,
                               wait < ControlMs ? wait : ControlMs);
        if (cancelled(bt)) return -ECANCELED;
        if (n == 0 || n == -ETIMEDOUT) {
            bt->io.delay_ms(bt->io.context, 1);
            continue;
        }
        if (n < 0) return n;
        if (n < 7 || n > WmtEventSize || event[0] != 0xe4 || event[1] + 2 != n ||
            event[2] != 2 || event[3] != op || get_le16(event + 4) != n - 6)
            return -EPROTO;
        return n;
    }
    return -ECANCELED;
}

static int patch(struct qcom_macos_btusb *bt, uint8_t flag, const uint8_t *data, unsigned length)
{
    uint8_t event[WmtEventSize];
    int n = wmt(bt, WmtPatch, flag, data, length, event);
    if (n < 0) return n;
    return event[6] > 2 ? -EPROTO : event[6];
}

enum function_request { EnableForHci, EnableForSystem, QueryStatus };

static int function_ctrl(struct qcom_macos_btusb *bt, enum function_request request)
{
    uint64_t deadline = now_ms(bt) + CommandMs;
    do {
        uint8_t event[WmtEventSize];
        bool query = request == QueryStatus;
        const uint8_t param = query ? 0 : 1;
        int n = wmt(bt, WmtFunction, query ? WmtQuery : 0, &param, 1, event);
        if (n < 0) return n;
        if (event[6]) return -EIO;
        // A plain enable can return just an ACK. The diagnostic path also
        // verifies liveness over HCI. For handoff check any supplied status,
        // and require an explicit ON_DONE for a warm controller.
        if (request == EnableForHci || (!query && n == 7)) return 0;
        if (n != 9) return -EPROTO;
        unsigned status = (unsigned)event[7] << 8 | event[8];
        if (status == FunctionOn) return 0;
        if (status != FunctionStarting) return -EIO;
        request = QueryStatus; // ON_PROGRESS: poll without repeating enable.
        bt->io.delay_ms(bt->io.context, 20);
    } while (now_ms(bt) < deadline);
    return cancelled(bt) ? -ECANCELED : -ETIMEDOUT;
}

static int download(struct qcom_macos_btusb *bt, const uint8_t *fw, struct qcom_macos_btusb_setup *out)
{
    unsigned count = get_le32(fw + PatchHeader + 12);
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *map = fw + MapStart + i * MapSize;
        unsigned size = get_le32(map + 16);
        if (!size) continue;
        const uint8_t *section = fw + get_le32(map + 4);
        uint8_t query[1 + MapSize - MapPrefix] = {0}; // legacy download mode
        memcpy(query + 1, map + MapPrefix, MapSize - MapPrefix);
        out->stage = "patch-query";
        int status = 0;
        for (unsigned attempt = 0; attempt < 20; ++attempt) {
            status = patch(bt, 0, query, sizeof query);
            if (status < 0) return status;
            ++out->queries;
            if (status != 1) break;
            bt->io.delay_ms(bt->io.context, 100);
        }
        if (status == 1) return -EBUSY;
        if (status == 2) {
            ++out->skipped;
            continue;
        }
        out->stage = "patch-block";
        for (unsigned sent = 0; sent < size;) {
            unsigned n = size - sent;
            if (n > BlockSize) n = BlockSize;
            uint8_t flag = sent == 0 ? 1 : (sent + n == size ? 3 : 2);
            status = patch(bt, flag, section + sent, n);
            if (status < 0) return status;
            if (status == 1) return -EIO;
            ++out->blocks;
            out->bytes += n;
            sent += n;
        }
        ++out->sections;
    }
    bt->io.delay_ms(bt->io.context, 110);
    out->stage = "endpoint-option";
    return uhw_write(bt, EndpointOption, 0x00010001);
}

static int identify(struct qcom_macos_btusb *bt)
{
    uint32_t id;
    int rc = reg_read(bt, false, ChipID, &id);
    if (rc) return rc;
    return (id & 0xffff) == 0x7925 ? 0 : -ENODEV;
}

// One CONNV3 Bluetooth subsystem recovery for stalled warm boots.
static int recover(struct qcom_macos_btusb *bt)
{
    uint32_t value;
    int rc = reg_read(bt, true, ResetControl, &value);
    if (!rc) rc = uhw_write(bt, ResetControl, value | (1u << 5));
    if (!rc) rc = reg_read(bt, true, ResetControl, &value);
    if (!rc) rc = uhw_write(bt, ResetControl, (value & 0xffff00ffu) | (1u << 13));
    if (!rc) rc = uhw_write(bt, EndpointOption, 0x00010001);
    if (!rc) rc = reg_read(bt, true, ResetControl, &value);
    if (!rc) rc = uhw_write(bt, ResetControl, value | 1u);
    const uint32_t interrupts[] = {0x74000024, 0x74000308};
    for (unsigned i = 0; !rc && i < 2; ++i) {
        rc = uhw_write(bt, interrupts[i], 0xff);
        if (!rc) rc = reg_read(bt, true, interrupts[i], &value);
    }
    if (rc) return rc;
    bt->io.delay_ms(bt->io.context, 100);
    uint64_t deadline = now_ms(bt) + 1000;
    while (now_ms(bt) < deadline) {
        rc = reg_read(bt, true, ResetStatus, &value);
        if (rc) return rc;
        if (value & 0x100) {
            rc = identify(bt);
            if (rc) return rc;
            bt->buffered = 0;
            return bt->io.resync(bt->io.context);
        }
        bt->io.delay_ms(bt->io.context, 20);
    }
    return -ETIMEDOUT;
}

static int read_version(struct qcom_macos_btusb *bt, struct qcom_macos_btusb_setup *out)
{
    uint8_t data[8];
    int rc = qcom_macos_btusb_complete(bt, 0x1001, NULL, 0, data, sizeof data);
    if (rc) return rc;
    out->version = (struct qcom_macos_btusb_version){
        .hci = data[0], .revision = get_le16(data + 1), .lmp = data[3],
        .manufacturer = get_le16(data + 4), .subversion = get_le16(data + 6)
    };
    ++out->versions;
    return 0;
}

static int start_hci(struct qcom_macos_btusb *bt, struct qcom_macos_btusb_setup *out, bool probe)
{
    bt->io.begin_hci(bt->io.context);
    if (probe) {
        out->stage = "warm-version";
        int rc = read_version(bt, out);
        if (rc) return rc;
        out->warm = 1;
    }
    out->stage = "hci-reset";
    int rc = qcom_macos_btusb_send(bt, 0x0c03, NULL, 0);
    if (rc) return rc;
    out->stage = "reset-event";
    return wait_complete(bt, 0x0c03, NULL, 0);
}

static int reset_and_identify(struct qcom_macos_btusb *bt, struct qcom_macos_btusb_setup *out, bool probe)
{
    int rc = start_hci(bt, out, probe);
    if (rc) return rc;
    ++out->resets;
    out->stage = "version";
    return read_version(bt, out);
}

// The firmware has already been activated. Recheck the actual device and
// start the event pipe on the new interface before sending any HCI command.
int qcom_macos_btusb_resume_hci(struct qcom_macos_btusb *bt, struct qcom_macos_btusb_setup *out)
{
    if (!bt || !out || !bt->io.context || !bt->io.control || !bt->io.interrupt ||
        !bt->io.begin_hci || !bt->io.now_ms || out->resets || out->versions) return -EINVAL;
    if (bt->chip == QCOM_MACOS_BT_AX210)
        return qcom_macos_btusb_intel_resume(bt, out);
    out->stage = "reopen-identify";
    int rc = identify(bt);
    if (rc) return rc;
    return reset_and_identify(bt, out, out->warm != 0);
}

static int setup_controller(struct qcom_macos_btusb *bt, const uint8_t *fw, size_t length,
                            struct qcom_macos_btusb_setup *out, bool handoff)
{
    *out = (struct qcom_macos_btusb_setup){.stage = "firmware"};
    int rc = qcom_macos_btusb_validate(fw, length);
    if (rc) return rc;
    out->stage = "identify";
    rc = identify(bt);
    if (rc) return rc;
    rc = reg_read(bt, false, 0x80021004, &out->firmware_version);
    if (rc) return rc;

    for (;;) {
        rc = download(bt, fw, out);
        // A warm controller can ignore the very first patch query. Keep
        // even this liveness check on EP0 when the system will own HCI.
        bool probe = rc == -ETIMEDOUT && !out->retries && !out->queries;
        if (!rc) {
            out->stage = "function-on";
            rc = function_ctrl(bt, handoff ? EnableForSystem : EnableForHci);
        } else if (probe && handoff) {
            out->stage = "warm-function";
            rc = function_ctrl(bt, QueryStatus);
            if (!rc) ++out->warm;
        }
        if (handoff && !rc) return 0;
        if (!handoff && (!rc || probe)) {
            rc = reset_and_identify(bt, out, probe);
            if (out->resets) return rc;
        }
        if (cancelled(bt)) return -ECANCELED;
        if (rc != -ETIMEDOUT || out->retries || !bt->io.resync) return rc;
        out->stage = "bt-recovery";
        ++out->retries;
        rc = recover(bt);
        if (rc) return rc;
    }
}

int qcom_macos_btusb_load_wmt(struct qcom_macos_btusb *bt, const uint8_t *fw, size_t length,
                       struct qcom_macos_btusb_setup *out)
{
    return setup_controller(bt, fw, length, out, true);
}

int qcom_macos_btusb_init(struct qcom_macos_btusb *bt, const uint8_t *fw, size_t length,
                   struct qcom_macos_btusb_setup *out)
{
    return setup_controller(bt, fw, length, out, false);
}
