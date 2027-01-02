// SPDX-License-Identifier: MIT
// Host unit tests for Intel AX210 (8087:0032) btintel TLV bootloader & DDC loader.
#include "../runtime/qcom_macos_btusb_internal.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

struct mock_bt {
    uint64_t now;
    uint8_t img_type;
    uint8_t sbe_type;
    uint32_t expected_boot_addr;
    uint32_t seen_boot_addr;
    unsigned secure_cmds;
    unsigned ddc_cmds;
    unsigned resets;
    unsigned versions;
    bool inject_sec_error;
    uint8_t ddc_status;
    uint8_t intr_q[8192];
    size_t intr_len;
    uint8_t bulk_q[8192];
    size_t bulk_len;
};

static void push_q(uint8_t *q, size_t *qlen, size_t cap, const uint8_t *data, size_t len)
{
    assert(*qlen + len <= cap);
    memcpy(q + *qlen, data, len);
    *qlen += len;
}

static uint64_t mock_now(void *ctx)
{
    struct mock_bt *m = ctx;
    m->now += 1;
    return m->now;
}

static void mock_delay(void *ctx, unsigned ms)
{
    struct mock_bt *m = ctx;
    m->now += ms;
}

static void mock_begin_hci(void *ctx) { (void)ctx; }

static int mock_control(void *ctx, uint8_t type, uint8_t req, uint16_t val, uint16_t idx,
                        uint8_t *data, uint16_t len, unsigned ms)
{
    (void)val; (void)idx; (void)ms;
    struct mock_bt *m = ctx;
    assert(type == 0x20 && req == 0 && len >= 3);
    uint16_t op = get_le16(data);
    uint8_t plen = data[2];
    assert(len == 3 + plen);

    if (op == 0xfc05) {
        assert(plen == 1 && data[3] == 0xff);
        // TLV response: status=0, CNVI_BT(0x12,4)=0x00173700 (platform=0x37, variant=0x17 TyP),
        // IMAGE_TYPE(0x1c,1), SBE_TYPE(0x2f,1), BUILD_NUM(0x1f,4)
        uint8_t evt[] = {
            0x0e, 24, 1, 0x05, 0xfc, 0x00,
            0x12, 4, 0x00, 0x37, 0x17, 0x00,
            0x1c, 1, m->img_type,
            0x2f, 1, m->sbe_type,
            0x1f, 4, 0x4b, 0x00, 0x00, 0x00,
            0x10, 4, 0x41, 0x00, 0x00, 0x00,
        };
        evt[1] = (uint8_t)(sizeof(evt) - 2);
        push_q(m->intr_q, &m->intr_len, sizeof m->intr_q, evt, sizeof evt);
        return len;
    }
    if (op == 0xfc01) {
        assert(plen == 8 && data[3] == 0x00 && data[4] == 0x01 && data[5] == 0x00 && data[6] == 0x01);
        m->seen_boot_addr = (uint32_t)get_le16(data + 7) | (uint32_t)get_le16(data + 9) << 16;
        assert(m->seen_boot_addr == m->expected_boot_addr);
        m->img_type = 0x03;
        uint8_t evt[] = {0xff, 7, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        push_q(m->intr_q, &m->intr_len, sizeof m->intr_q, evt, sizeof evt);
        return len;
    }
    if (op == 0xfc8b) {
        ++m->ddc_cmds;
        uint8_t evt[] = {0x0e, 4, 1, 0x8b, 0xfc, m->ddc_status};
        push_q(m->intr_q, &m->intr_len, sizeof m->intr_q, evt, sizeof evt);
        return len;
    }
    if (op == 0x0c03) {
        ++m->resets;
        uint8_t evt[] = {0x0e, 4, 1, 0x03, 0x0c, 0x00};
        push_q(m->intr_q, &m->intr_len, sizeof m->intr_q, evt, sizeof evt);
        return len;
    }
    if (op == 0x1001) {
        ++m->versions;
        // HCI 12 (BT 5.3), Intel manufacturer 0x0002
        uint8_t evt[] = {0x0e, 12, 1, 0x01, 0x10, 0x00, 12, 0x34, 0x12, 12, 0x02, 0x00, 0x78, 0x56};
        push_q(m->intr_q, &m->intr_len, sizeof m->intr_q, evt, sizeof evt);
        return len;
    }
    assert(0 && "unexpected control opcode");
    return -EINVAL;
}

static int mock_bulk(void *ctx, bool input, uint8_t *data, uint16_t len, unsigned ms)
{
    (void)ms;
    struct mock_bt *m = ctx;
    if (input) {
        if (!m->bulk_len) return -ETIMEDOUT;
        size_t n = m->bulk_len < len ? m->bulk_len : len;
        memcpy(data, m->bulk_q, n);
        m->bulk_len -= n;
        memmove(m->bulk_q, m->bulk_q + n, m->bulk_len);
        return (int)n;
    }
    assert(len >= 4 && get_le16(data) == 0xfc09 && data[2] == len - 3);
    ++m->secure_cmds;
    uint8_t cc[] = {0x0e, 4, 1, 0x09, 0xfc, 0x00};
    push_q(m->bulk_q, &m->bulk_len, sizeof m->bulk_q, cc, sizeof cc);
    if (data[3] == 0x02 || (data[3] == 0x01 && m->inject_sec_error)) {
        uint8_t sec[] = {0xff, 5, 0x06, m->inject_sec_error ? 0x05 : 0x00, 0x09, 0xfc, 0x00};
        push_q(m->bulk_q, &m->bulk_len, sizeof m->bulk_q, sec, sizeof sec);
    }
    return len;
}

static int mock_intr(void *ctx, uint8_t packet[QCOM_MACOS_BTUSB_PACKET], unsigned ms)
{
    (void)ms;
    struct mock_bt *m = ctx;
    if (!m->intr_len) return -ETIMEDOUT;
    size_t n = m->intr_len < 64 ? m->intr_len : 64;
    memcpy(packet, m->intr_q, n);
    m->intr_len -= n;
    memmove(m->intr_q, m->intr_q + n, m->intr_len);
    return (int)n;
}

static uint8_t *read_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    assert(fseek(f, 0, SEEK_END) == 0);
    long sz = ftell(f);
    assert(sz > 0);
    rewind(f);
    uint8_t *buf = malloc((size_t)sz);
    assert(buf != NULL);
    assert(fread(buf, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    size_t sfi_len = 0, ddc_len = 0;
    uint8_t *sfi = read_file(argv[1], &sfi_len);
    uint8_t *ddc = read_file(argv[2], &ddc_len);

    uint32_t boot_addr = 0;
    assert(qcom_macos_btusb_intel_validate(sfi, sfi_len, ddc, ddc_len, &boot_addr) == 0);
    assert(boot_addr == 0x00100800u);
    // Reject truncated SFI and malformed DDC.
    assert(qcom_macos_btusb_intel_validate(sfi, 644, ddc, ddc_len, NULL) == -EINVAL);
    assert(qcom_macos_btusb_intel_validate(sfi, sfi_len - 1, ddc, ddc_len, NULL) == -EINVAL);
    uint8_t bad_ddc[] = {0x10, 0x01};
    assert(qcom_macos_btusb_intel_validate(sfi, sfi_len, bad_ddc, sizeof bad_ddc, NULL) == -EINVAL);

    // Cold firmware startup and resume, including optional DDC rejection.
    const struct { uint8_t sbe_type, ddc_status; } cold[] = {{0, 0}, {1, 0}, {1, 0x0c}};
    for (size_t i = 0; i < sizeof cold / sizeof cold[0]; ++i) {
        struct mock_bt m = {.img_type = 0x01, .sbe_type = cold[i].sbe_type,
                            .expected_boot_addr = boot_addr, .ddc_status = cold[i].ddc_status};
        struct qcom_macos_btusb bt = {
            .io = {
                .context = &m, .control = mock_control, .interrupt = mock_intr,
                .bulk = mock_bulk, .begin_hci = mock_begin_hci,
                .now_ms = mock_now, .delay_ms = mock_delay,
            },
            .chip = QCOM_MACOS_BT_AX210, .vendor_id = 0x8087, .product_id = 0x0032,
        };
        struct qcom_macos_btusb_setup setup = {0};
        assert(qcom_macos_btusb_intel_setup(&bt, sfi, sfi_len, ddc, ddc_len, &setup, true) == 0);
        assert(!setup.warm && setup.sections == 2 && m.secure_cmds > 2000 && m.ddc_cmds == 2);
        assert(setup.skipped == (m.ddc_status == 0x0c ? 2u : 0u));
        assert(m.seen_boot_addr == boot_addr && !setup.resets && !setup.versions);
        assert(qcom_macos_btusb_intel_resume(&bt, &setup) == 0);
        assert(setup.resets == 1 && setup.versions == 1 && setup.version.manufacturer == 2 && setup.version.hci == 12);
    }

    // Warm boot skips SFI download and tolerates only DDC Command Disallowed.
    {
        struct mock_bt m = {.img_type = 0x03, .sbe_type = 0x01, .ddc_status = 0x0c};
        struct qcom_macos_btusb bt = {
            .io = {
                .context = &m, .control = mock_control, .interrupt = mock_intr,
                .bulk = mock_bulk, .begin_hci = mock_begin_hci,
                .now_ms = mock_now, .delay_ms = mock_delay,
            },
            .chip = QCOM_MACOS_BT_AX210, .vendor_id = 0x8087, .product_id = 0x0032,
        };
        struct qcom_macos_btusb_setup setup = {0};
        assert(qcom_macos_btusb_intel_setup(&bt, sfi, sfi_len, ddc, ddc_len, &setup, false) == 0);
        assert(setup.warm == 1 && m.secure_cmds == 0 && m.ddc_cmds == 2 && setup.version.manufacturer == 2);
        assert(setup.skipped == 2);

        m.ddc_cmds = 0;
        m.ddc_status = 0x12;
        assert(qcom_macos_btusb_intel_setup(&bt, sfi, sfi_len, ddc, ddc_len, &setup, false) == -EIO);
        assert(setup.warm && !setup.skipped && m.ddc_cmds == 1 && !strcmp(setup.stage, "intel-ddc"));
    }

    // Secure Send Result error aborts immediately without issuing Intel Reset.
    {
        struct mock_bt m = {.img_type = 0x01, .sbe_type = 0x01, .inject_sec_error = true};
        struct qcom_macos_btusb bt = {
            .io = {
                .context = &m, .control = mock_control, .interrupt = mock_intr,
                .bulk = mock_bulk, .begin_hci = mock_begin_hci,
                .now_ms = mock_now, .delay_ms = mock_delay,
            },
            .chip = QCOM_MACOS_BT_AX210, .vendor_id = 0x8087, .product_id = 0x0032,
        };
        struct qcom_macos_btusb_setup setup = {0};
        assert(qcom_macos_btusb_intel_setup(&bt, sfi, sfi_len, ddc, ddc_len, &setup, true) == -EIO);
        assert(m.seen_boot_addr == 0);
    }

    free(sfi);
    free(ddc);
    puts("PASS Intel AX210 btintel TLV, RSA/ECDSA SFI, DDC, warm boot and failure paths");
    return 0;
}
