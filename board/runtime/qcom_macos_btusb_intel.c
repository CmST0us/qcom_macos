// SPDX-License-Identifier: MIT
// Intel AX210 (TyP / GfP, USB 8087:0032) btintel TLV bootloader and DDC loader,
// following Linux drivers/bluetooth/{btintel,btusb}.c.
#include "qcom_macos_btusb_internal.h"

enum {
    IntelControlMs = 1000,
    IntelCmdMs = 2000,
    IntelBootMs = 5000,
    IntelPollMs = 15,
    RsaHeaderLen = 644,
    EcdsaHeaderLen = 320,
    DualHeaderLen = RsaHeaderLen + EcdsaHeaderLen,
    CssHeaderLen = 128,
    RsaKeyLen = 256,
    RsaSigOffset = 388,
    EcdsaKeyLen = 96,
    EcdsaSigOffset = 224,
    CssVerOffset = 8,
    RsaHeaderVer = 0x00010000u,
    EcdsaHeaderVer = 0x00020000u,
    SecureChunkMax = 252,
    OpIntelReset = 0xfc01,
    OpReadVersion = 0xfc05,
    OpSecureSend = 0xfc09,
    OpWriteBootParams = 0xfc0e,
    OpWriteDdc = 0xfc8b,
    ImgBootloader = 0x01,
    ImgOperational = 0x03,
    TlvCnviTop = 0x10,
    TlvCnvrTop = 0x11,
    TlvCnviBt = 0x12,
    TlvImageType = 0x1c,
    TlvBuildNum = 0x1f,
    TlvSecureBoot = 0x28,
    TlvMinFw = 0x2d,
    TlvSbeType = 0x2f,
    TlvOtpBdAddr = 0x30,
};

struct intel_tlv_info {
    uint32_t cnvi_top, cnvr_top, cnvi_bt, build_num;
    uint8_t img_type, sbe_type, secure_boot;
    uint8_t min_nn, min_cw, min_yy;
    bool has_cnvi_bt, has_img_type;
};

static uint32_t intel_le32(const uint8_t *p)
{
    return (uint32_t)get_le16(p) | (uint32_t)get_le16(p + 2) << 16;
}

static void intel_put_le32(uint8_t *p, uint32_t v)
{
    put_le16(p, (uint16_t)v);
    put_le16(p + 2, (uint16_t)(v >> 16));
}

int qcom_macos_btusb_intel_validate(const uint8_t *sfi, size_t sfi_len,
                             const uint8_t *ddc, size_t ddc_len,
                             uint32_t *boot_addr_out)
{
    if (!sfi || sfi_len <= DualHeaderLen || sfi_len > QCOM_MACOS_BTUSB_MAX_FIRMWARE) return -EINVAL;
    if (intel_le32(sfi + CssVerOffset) != RsaHeaderVer) return -EINVAL;
    if (sfi[RsaHeaderLen] != 0x06 || intel_le32(sfi + RsaHeaderLen + CssVerOffset) != EcdsaHeaderVer)
        return -EINVAL;

    size_t off = DualHeaderLen;
    size_t frag = 0;
    uint32_t boot_addr = 0;
    bool found_boot = false;
    while (off < sfi_len) {
        if (sfi_len - off < 3) return -EINVAL;
        uint16_t op = get_le16(sfi + off);
        uint8_t plen = sfi[off + 2];
        size_t cmd_len = 3u + plen;
        if (cmd_len > sfi_len - off) return -EINVAL;
        if (op == OpWriteBootParams && plen >= 7) {
            boot_addr = intel_le32(sfi + off + 3);
            found_boot = true;
        }
        frag += cmd_len;
        if (frag > SecureChunkMax) {
            if ((frag - cmd_len) % 4 != 0) return -EINVAL;
            frag = cmd_len;
        }
        if ((frag % 4) == 0) frag = 0;
        off += cmd_len;
    }
    if (frag != 0 || !found_boot) return -EINVAL;

    if (ddc_len) {
        if (!ddc || ddc_len > 4096) return -EINVAL;
        size_t pos = 0;
        while (pos < ddc_len) {
            unsigned rec_len = (unsigned)ddc[pos] + 1u;
            if (rec_len < 3 || rec_len > 255 || rec_len > ddc_len - pos) return -EINVAL;
            pos += rec_len;
        }
    }
    if (boot_addr_out) *boot_addr_out = boot_addr;
    return 0;
}

static int parse_tlv(const uint8_t *buf, size_t len, struct intel_tlv_info *info)
{
    memset(info, 0, sizeof *info);
    size_t pos = 0;
    while (pos < len) {
        if (len - pos < 2) return -EPROTO;
        uint8_t type = buf[pos], tlen = buf[pos + 1];
        pos += 2;
        if (tlen > len - pos) return -EPROTO;
        const uint8_t *v = buf + pos;
        switch (type) {
        case TlvCnviTop:
            if (tlen < 4) return -EPROTO;
            info->cnvi_top = intel_le32(v);
            break;
        case TlvCnvrTop:
            if (tlen < 4) return -EPROTO;
            info->cnvr_top = intel_le32(v);
            break;
        case TlvCnviBt:
            if (tlen < 4) return -EPROTO;
            info->cnvi_bt = intel_le32(v);
            info->has_cnvi_bt = true;
            break;
        case TlvImageType:
            if (tlen < 1) return -EPROTO;
            info->img_type = v[0];
            info->has_img_type = true;
            break;
        case TlvBuildNum:
            if (tlen < 4) return -EPROTO;
            info->build_num = intel_le32(v);
            break;
        case TlvSecureBoot:
            if (tlen < 1) return -EPROTO;
            info->secure_boot = v[0];
            break;
        case TlvMinFw:
            if (tlen < 3) return -EPROTO;
            info->min_nn = v[0];
            info->min_cw = v[1];
            info->min_yy = v[2];
            break;
        case TlvSbeType:
            if (tlen < 1) return -EPROTO;
            info->sbe_type = v[0];
            break;
        case TlvOtpBdAddr:
            break;
        default:
            break;
        }
        pos += tlen;
    }
    return (info->has_cnvi_bt && info->has_img_type) ? 0 : -EPROTO;
}

static int read_any_event(struct qcom_macos_btusb *bt, bool check_bulk,
                          uint8_t event[QCOM_MACOS_BTUSB_EVENT], uint64_t deadline)
{
    uint8_t bulk_buf[QCOM_MACOS_BTUSB_PACKET];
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

        unsigned remain = (unsigned)(deadline - now);
        unsigned slice = remain < IntelPollMs ? remain : IntelPollMs;
        if (check_bulk && bt->io.bulk) {
            int bn = bt->io.bulk(bt->io.context, true, bulk_buf, sizeof bulk_buf, slice);
            if (bn > 0) {
                if ((size_t)bn > QCOM_MACOS_BTUSB_PACKET || (size_t)bn > sizeof(bt->pending) - bt->buffered)
                    return -EOVERFLOW;
                memcpy(bt->pending + bt->buffered, bulk_buf, (size_t)bn);
                bt->buffered += (size_t)bn;
                continue;
            }
            if (bn < 0 && bn != -ETIMEDOUT) return bn;
        }

        now = now_ms(bt);
        if (now >= deadline) return -ETIMEDOUT;
        remain = (unsigned)(deadline - now);
        slice = remain < IntelPollMs ? remain : IntelPollMs;
        int n = bt->io.interrupt(bt->io.context, bt->pending + bt->buffered, slice);
        if (n == -ETIMEDOUT) continue;
        if (n < 0) return n;
        if (n > QCOM_MACOS_BTUSB_PACKET || (size_t)n > sizeof(bt->pending) - bt->buffered) return -EOVERFLOW;
        bt->buffered += (size_t)n;
    }
}

static int read_intel_version(struct qcom_macos_btusb *bt, struct intel_tlv_info *info)
{
    const uint8_t param = 0xff;
    int rc = qcom_macos_btusb_send(bt, OpReadVersion, &param, 1);
    if (rc) return rc;
    uint64_t deadline = now_ms(bt) + IntelCmdMs;
    uint8_t event[QCOM_MACOS_BTUSB_EVENT];
    for (;;) {
        int n = read_any_event(bt, false, event, deadline);
        if (n < 0) return n;
        if (event[0] == 0x10) return -EIO;
        if (event[0] == 0x0f && n == 6 && get_le16(event + 4) == OpReadVersion && event[2])
            return -EIO;
        if (event[0] != 0x0e || n < 6 || get_le16(event + 3) != OpReadVersion) continue;
        if (event[5]) return -EIO;
        return parse_tlv(event + 6, (size_t)(n - 6), info);
    }
}

static int send_secure_chunk(struct qcom_macos_btusb *bt, uint8_t frag_type,
                             const uint8_t *data, size_t len, bool *sec_result_seen, int *sec_err)
{
    uint8_t cmd[3 + 1 + SecureChunkMax];
    if (len > SecureChunkMax) return -EINVAL;
    put_le16(cmd, OpSecureSend);
    cmd[2] = (uint8_t)(len + 1);
    cmd[3] = frag_type;
    if (len) memcpy(cmd + 4, data, len);

    int sent = bt->io.bulk
        ? bt->io.bulk(bt->io.context, false, cmd, (uint16_t)(4 + len), IntelCmdMs)
        : bt->io.control(bt->io.context, 0x20, 0, 0, 0, cmd, (uint16_t)(4 + len), IntelCmdMs);
    if (sent < 0) return sent;
    if ((size_t)sent != 4 + len) return -EIO;

    uint64_t deadline = now_ms(bt) + IntelCmdMs;
    uint8_t event[QCOM_MACOS_BTUSB_EVENT];
    for (;;) {
        int n = read_any_event(bt, true, event, deadline);
        if (n < 0) return n;
        if (event[0] == 0x10) return -EIO;
        if (event[0] == 0xff && n >= 4 && event[2] == 0x06) {
            *sec_result_seen = true;
            if (event[3] != 0) {
                *sec_err = -EIO;
                return -EIO;
            }
            continue;
        }
        if (event[0] == 0x0f && n == 6 && get_le16(event + 4) == OpSecureSend && event[2])
            return -EIO;
        if (event[0] != 0x0e || n < 6 || get_le16(event + 3) != OpSecureSend) continue;
        return event[5] ? -EIO : 0;
    }
}

static int secure_send(struct qcom_macos_btusb *bt, uint8_t frag_type, const uint8_t *data, size_t len,
                       struct qcom_macos_btusb_setup *out, bool *sec_result_seen, int *sec_err)
{
    size_t sent = 0;
    while (sent < len) {
        size_t chunk = len - sent;
        if (chunk > SecureChunkMax) chunk = SecureChunkMax;
        int rc = send_secure_chunk(bt, frag_type, data + sent, chunk, sec_result_seen, sec_err);
        if (rc) return rc;
        ++out->blocks;
        out->bytes += (unsigned)chunk;
        sent += chunk;
    }
    return 0;
}

static int load_ddc(struct qcom_macos_btusb *bt, const uint8_t *ddc, size_t ddc_len,
                    struct qcom_macos_btusb_setup *out)
{
    size_t pos = 0;
    while (pos < ddc_len) {
        uint8_t plen = (uint8_t)(ddc[pos] + 1u);
        int rc = qcom_macos_btusb_send(bt, OpWriteDdc, ddc + pos, plen);
        if (rc) return rc;
        uint64_t deadline = now_ms(bt) + IntelCmdMs;
        uint8_t event[QCOM_MACOS_BTUSB_EVENT];
        for (;;) {
            int n = read_any_event(bt, false, event, deadline);
            if (n < 0) return n;
            if (event[0] == 0x10) return -EIO;
            if (event[0] != 0x0e || n < 6 || get_le16(event + 3) != OpWriteDdc) continue;
            // DDC is optional. Count Command Disallowed separately from the
            // warm flag, which comes from the initial Intel image type.
            if (event[5] == 0x0c) ++out->skipped;
            else if (event[5]) return -EIO;
            break;
        }
        pos += plen;
    }
    return 0;
}

int qcom_macos_btusb_intel_setup(struct qcom_macos_btusb *bt, const uint8_t *sfi, size_t sfi_len,
                          const uint8_t *ddc, size_t ddc_len,
                          struct qcom_macos_btusb_setup *out, bool handoff)
{
    if (!bt || !out || !bt->io.context || !bt->io.control || !bt->io.interrupt ||
        !bt->io.begin_hci || !bt->io.now_ms) return -EINVAL;

    *out = (struct qcom_macos_btusb_setup){.stage = "intel-validate"};
    uint32_t boot_addr = 0;
    int rc = qcom_macos_btusb_intel_validate(sfi, sfi_len, ddc, ddc_len, &boot_addr);
    if (rc) return rc;

    bt->io.begin_hci(bt->io.context);
    out->stage = "intel-version";
    struct intel_tlv_info info;
    rc = read_intel_version(bt, &info);
    if (rc) return rc;
    ++out->queries;

    uint8_t hw_platform = (uint8_t)((info.cnvi_bt >> 8) & 0xff);
    uint8_t hw_variant = (uint8_t)((info.cnvi_bt >> 16) & 0x3f);
    out->intel_cnvi_top = info.cnvi_top;
    out->intel_cnvr_top = info.cnvr_top;
    out->intel_cnvi_bt = info.cnvi_bt;
    out->intel_img_type = info.img_type;
    out->intel_sbe_type = info.sbe_type;
    if (hw_platform != 0x37 || hw_variant < 0x17) return -ENODEV;
    out->firmware_version = info.build_num;

    if (info.img_type == ImgOperational) {
        out->warm = 1;
    } else if (info.img_type == ImgBootloader) {
        bool sec_seen = false;
        int sec_err = 0;
        out->stage = "intel-header";
        if (info.sbe_type == 0x00) {
            rc = secure_send(bt, 0x00, sfi, CssHeaderLen, out, &sec_seen, &sec_err);
            if (!rc) rc = secure_send(bt, 0x03, sfi + CssHeaderLen, RsaKeyLen, out, &sec_seen, &sec_err);
            if (!rc) rc = secure_send(bt, 0x02, sfi + RsaSigOffset, RsaKeyLen, out, &sec_seen, &sec_err);
        } else if (info.sbe_type == 0x01) {
            rc = secure_send(bt, 0x00, sfi + RsaHeaderLen, CssHeaderLen, out, &sec_seen, &sec_err);
            if (!rc) rc = secure_send(bt, 0x03, sfi + RsaHeaderLen + CssHeaderLen, EcdsaKeyLen,
                                      out, &sec_seen, &sec_err);
            if (!rc) rc = secure_send(bt, 0x02, sfi + RsaHeaderLen + EcdsaSigOffset, EcdsaKeyLen,
                                      out, &sec_seen, &sec_err);
        } else {
            return -ENOTSUP;
        }
        if (rc) return rc;
        ++out->sections;

        out->stage = "intel-payload";
        size_t off = DualHeaderLen;
        size_t frag = 0;
        const uint8_t *frag_start = sfi + off;
        while (off < sfi_len) {
            size_t cmd_len = 3u + sfi[off + 2];
            frag += cmd_len;
            off += cmd_len;
            if ((frag % 4) == 0) {
                rc = secure_send(bt, 0x01, frag_start, frag, out, &sec_seen, &sec_err);
                if (rc) return rc;
                frag_start = sfi + off;
                frag = 0;
            }
        }
        ++out->sections;

        // Wait briefly for trailing Secure Send Result (0xff/0x06) if not already seen.
        out->stage = "intel-verify";
        if (!sec_seen) {
            uint64_t deadline = now_ms(bt) + IntelCmdMs;
            uint8_t event[QCOM_MACOS_BTUSB_EVENT];
            while (!sec_seen) {
                int n = read_any_event(bt, true, event, deadline);
                if (n < 0) return n;
                if (event[0] == 0x10) return -EIO;
                if (event[0] == 0xff && n >= 4 && event[2] == 0x06) {
                    sec_seen = true;
                    if (event[3] != 0) return -EIO;
                }
            }
        }
        if (sec_err) return sec_err;

        out->stage = "intel-boot";
        uint8_t reset_params[8] = {0x00, 0x01, 0x00, 0x01, 0, 0, 0, 0};
        intel_put_le32(reset_params + 4, boot_addr);
        rc = qcom_macos_btusb_send(bt, OpIntelReset, reset_params, sizeof reset_params);
        if (rc) return rc;

        uint64_t boot_deadline = now_ms(bt) + IntelBootMs;
        uint8_t event[QCOM_MACOS_BTUSB_EVENT];
        bool booted = false;
        while (!booted) {
            int n = read_any_event(bt, true, event, boot_deadline);
            if (n < 0) return n;
            if (event[0] == 0x10) return -EIO;
            if (event[0] == 0x0e && n >= 6 && get_le16(event + 3) == OpIntelReset && event[5])
                return -EIO;
            if (event[0] == 0xff && n >= 3 && event[2] == 0x02) booted = true;
        }

        out->stage = "intel-post-version";
        rc = read_intel_version(bt, &info);
        if (rc) return rc;
        ++out->queries;
        out->intel_img_type = info.img_type;
        if (info.img_type != ImgOperational) return -EIO;
        out->firmware_version = info.build_num;
    } else {
        return -EPROTO;
    }

    if (ddc_len) {
        out->stage = "intel-ddc";
        rc = load_ddc(bt, ddc, ddc_len, out);
        if (rc) return rc;
    }

    if (handoff) return 0;

    out->stage = "hci-reset";
    rc = qcom_macos_btusb_complete(bt, 0x0c03, NULL, 0, NULL, 0);
    if (rc) return rc;
    ++out->resets;

    out->stage = "version";
    uint8_t vdata[8];
    rc = qcom_macos_btusb_complete(bt, 0x1001, NULL, 0, vdata, sizeof vdata);
    if (rc) return rc;
    out->version = (struct qcom_macos_btusb_version){
        .hci = vdata[0], .revision = get_le16(vdata + 1), .lmp = vdata[3],
        .manufacturer = get_le16(vdata + 4), .subversion = get_le16(vdata + 6),
    };
    ++out->versions;
    return out->version.manufacturer == 0x0002 ? 0 : -EPROTO;
}

int qcom_macos_btusb_intel_resume(struct qcom_macos_btusb *bt, struct qcom_macos_btusb_setup *out)
{
    if (!bt || !out || !bt->io.context || !bt->io.control || !bt->io.interrupt ||
        !bt->io.begin_hci || !bt->io.now_ms || out->resets || out->versions) return -EINVAL;
    bt->io.begin_hci(bt->io.context);
    out->stage = "intel-reopen-version";
    struct intel_tlv_info info;
    int rc = read_intel_version(bt, &info);
    if (rc) return rc;
    if (info.img_type != ImgOperational) return -EIO;
    out->stage = "hci-reset";
    rc = qcom_macos_btusb_complete(bt, 0x0c03, NULL, 0, NULL, 0);
    if (rc) return rc;
    ++out->resets;
    out->stage = "version";
    uint8_t vdata[8];
    rc = qcom_macos_btusb_complete(bt, 0x1001, NULL, 0, vdata, sizeof vdata);
    if (rc) return rc;
    out->version = (struct qcom_macos_btusb_version){
        .hci = vdata[0], .revision = get_le16(vdata + 1), .lmp = vdata[3],
        .manufacturer = get_le16(vdata + 4), .subversion = get_le16(vdata + 6),
    };
    ++out->versions;
    return out->version.manufacturer == 0x0002 ? 0 : -EPROTO;
}
