/* SPDX-License-Identifier: GPL-2.0-only */
/* sources: src/IrisCore.c src/IrisSystem.c src/IrisHfi.c src/IrisVpu.c src/IrisSession.c src/IrisBuffers.c deps/linux/drivers/media/platform/qcom/iris/iris_vpu_buffer.c */
/* SC8280XP VPU2 + HFI Gen2, linked against a patched QcomIris build copy.
 * The register offsets and wire values below are independent of the driver. */
#include "QcomIrisCore.h"
#include "QcomIrisIova.h"
#include "QcomIrisSystem.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

_Static_assert(QCOM_IRIS_BASE == 0xaa00000 && QCOM_IRIS_SIZE == 0x100000, "Iris register aperture");
_Static_assert(QCOM_IRIS_SPI == 174 && QCOM_IRIS_PAS_ID == 9, "SC8280XP SPI and PAS");
_Static_assert(QCOM_IRIS_IOVA_BASE == 0x25800000 && QCOM_IRIS_IOVA_END == 0xe0000000, "non-secure DMA");
_Static_assert(QCOM_IRIS_QUEUE_BYTES == 0x301000 && QCOM_IRIS_SFR_SIZE == 4096, "Gen2 queues and SFR");

enum { UcBase = 0x25800000, SfrBase = 0x25b01000, QueueWords = 0x40000 };
static _Alignas(16384) uint32_t uc[0x400000 / 4];
static const struct qcom_iris_queues queues = {(uint8_t *)uc, UcBase};
static struct qcom_iris_core core;

static struct qcom_iris_queue_header *header(unsigned id)
{
    return &((struct qcom_iris_queue_table *)uc)->q_hdr[id];
}

static uint32_t *data(unsigned id)
{
    return uc + 456 / 4 + id * QueueWords;
}

/* Record platform operations in the same timeline as wrapper writes. */
enum operation {
    ControllerOn = 0x100000, HardwareOn, IrqOn, Load, HwMode,
    Remote, Unload, HardwareOff, ControllerOff, IrqOff, Recovery
};
struct event { uint32_t offset, value; };
enum init_reply { Ready, Refused, Silent, Watchdog };
static struct vpu_model {
    struct event events[96];
    unsigned used, checked, delay, signals;
    uint32_t ctrl, irq, stalled;
    uint64_t now;
    bool fail_hardware, fail_hwmode, pc_ack;
    enum init_reply reply;
    char log[256];
} model;

static void record(uint32_t offset, uint32_t value)
{
    assert(model.used < sizeof model.events / sizeof model.events[0]);
    model.events[model.used++] = (struct event){offset, value};
}

static void expect(uint32_t offset, uint32_t value)
{
    assert(model.checked < model.used);
    struct event got = model.events[model.checked++];
    assert(got.offset == offset && got.value == value);
}

static uint32_t read_reg(void *ctx, uint32_t offset)
{
    (void)ctx;
    switch (offset) {
    case 0xb0010: return 0xa5ff;
    case 0xb000c: return model.irq;
    case 0xa004c: return model.ctrl;
    case 0xc0010: return 1; /* WFI */
    case 0xe0004:
    case 0xb0060:
    case 0xb0058:
        assert(model.used && model.events[model.used - 1].offset == offset - 4);
        /* Debug LPI waits for zero. Both NoCs wait for bit 0 set. */
        if (offset == model.stalled) return offset == 0xb0058;
        return offset != 0xb0058;
    default:
        /* In particular, fail on VPU3 core power, pipe idle or NoC reset reads. */
        assert(false && "unexpected SC8280XP register read");
        return 0;
    }
}

static void write_reg(void *ctx, uint32_t offset, uint32_t value)
{
    (void)ctx;
    assert(!(offset & 3) && offset < QCOM_IRIS_SIZE);
    record(offset, value);
    if (offset == 0xa001c) model.irq = 0;
    if (offset == 0xa0150 && model.pc_ack) model.ctrl = 0x100;
}

static void delay_us(void *ctx, unsigned us)
{
    (void)ctx;
    model.delay += us;
}

static int controller_on(void *ctx) { (void)ctx; record(ControllerOn, 0); return 0; }
static int hardware_on(void *ctx) { (void)ctx; record(HardwareOn, 0); return model.fail_hardware ? -EIO : 0; }
static int hwmode(void *ctx) { (void)ctx; record(HwMode, 0); return model.fail_hwmode ? -EIO : 0; }
static int load(void *ctx) { (void)ctx; record(Load, 0); return 0; }
static int remote(void *ctx, bool resume) { (void)ctx; record(Remote, resume); return 0; }
static void unload(void *ctx) { (void)ctx; record(Unload, 0); }
static void hardware_off(void *ctx) { (void)ctx; record(HardwareOff, 0); }
static void controller_off(void *ctx) { (void)ctx; record(ControllerOff, 0); }
static void enable_irq(void *ctx) { (void)ctx; record(IrqOn, 0); }
static void disable_irq(void *ctx) { (void)ctx; record(IrqOff, 0); }
static void recovery(void *ctx, unsigned ms) { (void)ctx; record(Recovery, ms); }
static void schedule(void *ctx, unsigned ms) { (void)ctx; assert(ms == 1500); }
static uint64_t now_ms(void *ctx) { (void)ctx; return model.now; }
static void signal_init(void *ctx) { (void)ctx; ++model.signals; }

static void log_message(void *ctx, const char *text)
{
    (void)ctx;
    assert(strlen(text) < sizeof model.log);
    strcpy(model.log, text);
}

static bool wait_init(void *ctx, unsigned ms)
{
    (void)ctx;
    assert(ms == 1000 && header(QcomIrisMsgQ)->write_idx == 0);
    /* A second opener acquires the lock while the first one is asleep. */
    assert(core.state != QcomIrisCoreInit && qcom_iris_core_init(&core) == -EBUSY);
    if (model.reply == Silent) return false;
    unsigned before = model.signals;
    if (model.reply == Watchdog) {
        model.irq = 8;
        *core.sfr = UINT32_MAX;
        memset((void *)(core.sfr + 1), 'x', QCOM_IRIS_SFR_SIZE - 4);
        assert(!qcom_iris_core_thread(&core));
        return model.signals == before + 1;
    }
    const uint32_t reply[] = {64, 0, 0, 0, 0, 0, 0, 1, 32, 0x01000001, model.reply == Ready, 0, 0, 0, 0, 0};
    memcpy(data(QcomIrisMsgQ), reply, sizeof reply);
    header(QcomIrisMsgQ)->write_idx = sizeof reply / 4;
    model.irq = 4;
    assert(qcom_iris_core_thread(&core));
    return model.signals == before + 1;
}

static void setup(void)
{
    static const struct qcom_iris_core_ops ops = {
        .power_on_controller = controller_on, .power_on_hardware = hardware_on, .set_hwmode = hwmode,
        .power_off_hardware = hardware_off, .power_off_controller = controller_off,
        .load_firmware = load, .unload_firmware = unload, .set_remote_state = remote,
        .enable_irq = enable_irq, .disable_irq = disable_irq, .wait_init = wait_init, .signal_init = signal_init,
        .schedule_recovery = recovery, .schedule_suspend = schedule, .now_ms = now_ms, .log = log_message,
    };
    const struct qcom_iris_vpu_io io = {NULL, read_reg, write_reg, delay_us};
    model = (struct vpu_model){.ctrl = 1};
    qcom_iris_core_setup(&core, &ops, &io, &queues, uc + QCOM_IRIS_QUEUE_BYTES / 4, SfrBase, 4);
    core.debug_level = 0x08 | 0x10;  /* error and fatal */
}

static void expect_boot(bool resume)
{
    expect(ControllerOn, 0);
    expect(HardwareOn, 0);
    expect(0xb0088, 0);
    expect(0xb0010, 0xa5f3);
    expect(IrqOn, 0);
    if (resume) expect(Remote, 1);
    else expect(Load, 0);
    expect(0xa0064, UcBase);
    expect(0xa0068, sizeof uc);
    expect(0xa0054, UcBase);
    expect(0xa0050, 1);
    expect(0xa005c, SfrBase + 1);
    expect(0xa0048, 1);
    expect(0xa0058, 1);
}

static void expect_hwmode(void)
{
    expect(0xa0148, 1);
    expect(0xa0168, 0);
    expect(0xa0160, 3);
    expect(0xa0160, 2);
    expect(0xa0160, 0);
    expect(HwMode, 0);
}

static void expect_controller_off(void)
{
    expect(0xa0168, 3);
    expect(0xe0000, 1);
    expect(0xb005c, 1);
    expect(0xb0054, 0);
    expect(0xc0014, 3);
    expect(0xc0018, 1);
    expect(0xc0018, 0);
    expect(0xc0014, 0);
    expect(ControllerOff, 0);
}

static void expect_off(bool watchdog)
{
    expect(HardwareOff, 0);
    expect_controller_off();
    if (!watchdog) expect(IrqOff, 0);
    assert(model.checked == model.used && !core.powered && !core.usage);
}

static void cold_boot(void)
{
    setup();
    assert(!qcom_iris_core_get(&core));
    assert(!qcom_iris_core_init(&core));
    qcom_iris_core_put(&core);
    expect_boot(false);
    expect_hwmode();
    for (unsigned i = 0; i < 4; ++i) expect(0xa0150, 1);
    expect(0xa001c, 1);
    assert(model.checked == model.used && model.signals == 1 && core.intr_status == 4);
    assert(core.num_vpp_pipe == 4 && core.powered && !core.suspended);

    const struct qcom_iris_queue_table *table = (const void *)uc;
    assert(table->size == 456 && table->qhdr0_offset == 288 && table->qhdr_size == 56);
    assert(table->num_q == 3 && table->num_active_q == 3 && *core.sfr == 4096);
    for (unsigned i = 0; i < 3; ++i) {
        const struct qcom_iris_queue_header *q = header(i);
        assert(q->start_addr == UcBase + 456 + i * 0x100000 && q->q_size == QueueWords);
        assert(q->queue_type == i && q->header_type == 0x101 && q->rx_req == (i != 2));
    }
    const uint32_t *cmd = data(QcomIrisCmdQ);
    const uint32_t properties[][2] = {
        {0x01000001, 1}, {0x03000003, 8}, {0x03000004, 32}, {0x03000005, 16},
        {0x03000006, 0}, {0x03000007, 1}, {0x03000008, 1}, {0x03000009, 1},
    };
    assert(cmd[0] == 320 && cmd[1] == 0 && cmd[2] == 0 && cmd[7] == 8);
    for (unsigned i = 0; i < 8; ++i) {
        const uint32_t *pkt = cmd + 8 + 9 * i;
        assert(pkt[0] == 36 && pkt[1] == properties[i][0] && pkt[2] == (i ? 0u : 7u));
        assert(pkt[3] == 1 && pkt[4] == 0 && pkt[5] == i && pkt[8] == properties[i][1]);
    }
    cmd += 320 / 4;
    assert(cmd[0] == 64 && cmd[9] == 0x03000001 && cmd[10] == 11);
    cmd += 64 / 4;
    assert(cmd[0] == 104 && cmd[9] == 0x0300000a && cmd[16] == 0);
    assert(cmd[18] == 0x0300000b && cmd[25] == 0x18);
    cmd += 104 / 4;
    assert(cmd[0] == 68 && cmd[9] == 0x03000002 && cmd[16] == 1);
    assert(header(QcomIrisCmdQ)->write_idx == (320 + 64 + 104 + 68) / 4);
    header(QcomIrisCmdQ)->read_idx = header(QcomIrisCmdQ)->write_idx;
}

static void collapse(void)
{
    model.ctrl = 1u << 30;
    model.pc_ack = true;
    model.now += 1500;
    uint32_t at = header(QcomIrisCmdQ)->write_idx;
    qcom_iris_core_autosuspend(&core);
    assert(core.suspended && data(QcomIrisCmdQ)[at + 9] == 0x01000002);
    expect(0xa0150, 1);
    expect(Remote, 0);
    expect_off(false);
    model.pc_ack = false;
    model.ctrl = 1;
}

static void test_runtime_pm(void)
{
    cold_boot();
    collapse();
    assert(!core.resumes);
    uint32_t at = header(QcomIrisCmdQ)->write_idx;
    assert(!qcom_iris_core_get(&core));
    assert(core.resumes == 1 && !core.suspended);
    expect_boot(true);
    expect_hwmode();
    expect(0xa0150, 1);
    assert(data(QcomIrisCmdQ)[at + 9] == 0x03000002 && model.checked == model.used);
    qcom_iris_core_put(&core);
    model.irq = 8;
    *core.sfr = 8;
    memcpy((void *)(core.sfr + 1), "HALTtrailer", 11);
    assert(!qcom_iris_core_thread(&core));
    assert(!strcmp(model.log, "iris: SFR HALT"));
    expect(0xa001c, 1);
    expect(Recovery, 10);
    assert(core.state == QcomIrisCoreError && core.last_error == HFI_SYS_ERROR_WD_TIMEOUT);
    qcom_iris_core_deinit(&core);
    expect(Unload, 0);
    expect_off(true);
}

static void test_failures(void)
{
    setup();
    core.queues.device_addr = UcBase - 4096;
    assert(qcom_iris_core_init(&core) == -EINVAL);
    core.queues.device_addr = 0xdff00000;
    assert(qcom_iris_core_init(&core) == -EINVAL);
    core.queues.device_addr = UcBase;
    core.sfr_device_addr = UcBase + 4096;
    assert(qcom_iris_core_init(&core) == -EINVAL);
    core.sfr_device_addr = SfrBase + 1;
    assert(qcom_iris_core_init(&core) == -EINVAL && !model.used);
    core.sfr_device_addr = SfrBase;
    model.fail_hardware = true;
    assert(qcom_iris_core_init(&core) == -EIO);
    expect(ControllerOn, 0);
    expect(HardwareOn, 0);
    expect_controller_off();
    assert(model.checked == model.used);

    for (unsigned timeout = 0; timeout <= 1; ++timeout) {
        setup();
        model.ctrl = timeout ? 0 : 0x104;
        assert(qcom_iris_core_init(&core) == (timeout ? -ETIMEDOUT : -EINVAL));
        assert(model.delay == (timeout ? 50000u : 0u) && core.state == QcomIrisCoreDeinit);
        expect_boot(false);
        expect(Unload, 0);
        expect_off(false);
    }

    cold_boot();
    collapse();
    model.fail_hwmode = true;
    qcom_iris_core_deinit(&core);
    expect_boot(true);
    expect_hwmode();
    expect(Remote, 0);
    expect(HardwareOff, 0);
    expect_controller_off();
    expect(IrqOff, 0);
    expect(Unload, 0);
    assert(model.checked == model.used && !core.usage && !core.suspended && !core.powered);

    cold_boot();
    model.stalled = 0xe0004;
    model.delay = 0;
    qcom_iris_core_deinit(&core);
    expect(Unload, 0);
    expect(HardwareOff, 0);
    expect(0xa0168, 3);
    expect(0xe0000, 1);
    expect(ControllerOff, 0);
    expect(IrqOff, 0);
    assert(model.checked == model.used && model.delay == 2000);
}

static void test_init_retry(enum init_reply reply)
{
    setup();
    model.reply = reply;
    assert(!qcom_iris_core_get(&core));
    assert(qcom_iris_core_init(&core) == (reply == Silent ? -ETIMEDOUT : -EIO));
    qcom_iris_core_put(&core);
    expect_boot(false);
    expect_hwmode();
    for (unsigned i = 0; i < 4; ++i) expect(0xa0150, 1);
    if (reply != Silent) expect(0xa001c, 1);
    if (reply == Watchdog) assert(strlen(model.log) == 255 && !strncmp(model.log, "iris: SFR ", 10));
    expect(Unload, 0);
    expect_off(reply == Watchdog);
    model.reply = Ready;
    assert(!qcom_iris_core_get(&core) && !qcom_iris_core_init(&core));
    qcom_iris_core_put(&core);
    assert(core.state == QcomIrisCoreInit && core.powered && !core.usage && core.sfr[1] == 0);
    qcom_iris_core_deinit(&core);
}

static void test_queues(void)
{
    qcom_iris_queues_init(&queues, NULL);
    uint32_t out[32] = {0};
    struct qcom_iris_queue_header *debug = header(QcomIrisDbgQ);
    debug->read_idx = QueueWords - 1;
    debug->write_idx = 5;
    data(QcomIrisDbgQ)[QueueWords - 1] = 21;
    assert(qcom_iris_queue_read(&queues, QcomIrisDbgQ, out, sizeof out) == 21);
    assert(debug->read_idx == 5 && !debug->rx_req);

    struct qcom_iris_queue_header *msg = header(QcomIrisMsgQ);
    msg->write_idx = 2;
    data(QcomIrisMsgQ)[0] = 64; /* The producer published only eight bytes. */
    assert(qcom_iris_queue_read(&queues, QcomIrisMsgQ, out, sizeof out) == -1);
    assert(msg->read_idx == 2 && msg->rx_req == 1);
    msg->write_idx = 0x40000002;
    assert(qcom_iris_queue_read(&queues, QcomIrisMsgQ, out, sizeof out) == -1);
    header(QcomIrisCmdQ)->read_idx = 0x40000000;
    assert(qcom_iris_queue_write(&queues, out, 64) == -1 && !header(QcomIrisCmdQ)->write_idx);

    uint32_t header_id = 1, packet_id = 9;
    assert(qcom_iris_system_pc_prep((uint8_t *)out, sizeof out, &header_id, &packet_id) == 64);
    struct qcom_iris_system_event event;
    out[10] = HFI_FW_FLAGS_SUCCESS;
    qcom_iris_system_handle(out, &event);
    assert(!event.init_done && !event.init_failed);
    out[0] = 96; /* Extra packet outside the declared count. */
    assert(!qcom_iris_hfi_valid(out, sizeof out));
    out[8] = 0xffffffe0;
    assert(!qcom_iris_hfi_valid(out, sizeof out));
    struct qcom_iris_hfi_writer writer;
    qcom_iris_hfi_begin(&writer, (uint8_t *)out, sizeof out, 0, 1);
    qcom_iris_hfi_add(&writer, HFI_CMD_INIT, 0, HFI_PAYLOAD_U32, 0, 1, out, 0xffffffe0);
    assert(!qcom_iris_hfi_size(&writer));
}

int main(void)
{
    test_runtime_pm();
    test_failures();
    test_init_retry(Refused);
    test_init_retry(Silent);
    test_init_retry(Watchdog);
    test_queues();
    puts("PASS Q8B VPU2 Gen2 boot, UBWC, IRQ, suspend/resume, rollback and queues");
    return 0;
}
