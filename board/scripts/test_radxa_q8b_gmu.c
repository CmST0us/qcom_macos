// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only GMU peer. Pass the digest-checked a660_gmu.bin to exercise the
// real block stream. The default fixture contains only synthetic data.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../package/RadxaQ8BGmu.h"
#include "../package/RadxaQ8BGmuVotes.h"

static uint32_t gmu[0x34000 / 4], rscc[0x10000 / 4], pdc[0x10000 / 4], gpu[0x40000 / 4];
static _Alignas(4096) uint32_t cache[0xffc000 / 4], dummy[4096], debug[7168], logPage[4096], hfi[4096];
static uint8_t firmware[55252];
static RadxaQ8BGmu device;
static unsigned commands;
static enum {
    Success, NoSleep, NoWake, StaleWake, LostWakePower, SequenceBusy,
    WrongSeq, WrongCommand, WrongReplyId, FirmwareError, EmptyReply, CorruptQueue, NoReply,
    NoFirmware, NoHfi, NoOob, StaleOob, GxOff, NoGdsc, AoFault, Cm3Fault, Nmi,
    NoHalt, NoSlumber, NoRscc, LostGx, LostCx, StuckGx, GpuBitOnly, SubsystemBusy,
    SlumberNoIrq, SlumberEmpty, SlumberBadEcho, SlumberAndRsccError,
    ResetLostCx, RsccLostCx, ExistingRequest, BusyBeforeSleep, BusyAfterSleep,
    BusyWithGxOn, BadSleepRead, NoReset
} scenario;

// Replay Q8B trial 96 with both possible GX states. The original exit
// stopped at SEQ_BUSY before reading the actual GX GDSCR.
static int replay_sleep(void)
{
    return scenario == BusyAfterSleep || scenario == BusyWithGxOn;
}

static void load_firmware(const char *path)
{
    if (path) {
        FILE *file = fopen(path, "rb");
        assert(file);
        assert(fread(firmware, 1, sizeof(firmware), file) == sizeof(firmware));
        assert(fgetc(file) == EOF && !ferror(file));
        fclose(file);
        return;
    }
    const uint32_t blocks[][2] = {
        {0, 0x1dc}, {0x4000, 0xd4c8}, {0x10007f98, 40}, {0x10007fdc, 24}
    };
    size_t at = 11 * 16;
    for (unsigned i = 0; i < 4; ++i) {
        memcpy(firmware + at, blocks[i], 8);
        memset(firmware + at + 16, 0x51 + i, blocks[i][1]);
        at += 16 + blocks[i][1];
    }
    assert(at == sizeof(firmware));
    const uint32_t version[] = {0x3001000a, 0, 0, 0, 0x20010000};
    memcpy(firmware + at - sizeof(version), version, sizeof(version));
}

static void test_votes(void)
{
    const uint32_t gpuMHz[] = {0, 270, 410, 500, 547, 606, 640, 655, 690};
    const uint32_t votes[] = {
        0, 0x400201, 0x800202, 0xc00303, 0xe00404, 0x1000505, 0x1400606, 0x1800707, 0x1a00808
    };
    AdrenoHfiStartupConfig config;
    assert(radxa_q8b_gmu_votes(NULL) == AdrenoHfiStartupInvalid);
    assert(radxa_q8b_gmu_votes(&config) == AdrenoHfiStartupSuccess);
    assert(config.gpu_count == 9 && config.gmu_count == 3);
    for (unsigned i = 0; i < 9; ++i) {
        assert(config.gpu[i].hz == gpuMHz[i] * 1000000ULL);
        assert(config.gpu[i].vote == votes[i]);
    }
    assert(config.gmu[1].hz == 200000000 && config.gmu[1].vote == 0x400202);
    assert(config.gmu[2].hz == 500000000 && config.gmu[2].vote == 0x800203);
    assert(!config.enable_ifpc && !config.acd_enable_mask);
}

static void respond(void)
{
    static const unsigned ids[] = {4, 3, 14, 10, 30, 33};
    static const unsigned sizes[] = {59, 160, 2, 1, 4, 3};
    assert(commands < 6 && hfi[16] < hfi[17] && hfi[17] < 1024);
    const uint32_t *msg = hfi + 1024 + hfi[16];
    const unsigned id = ids[commands];
    const unsigned size = sizes[commands];
    assert(msg[0] == (((commands + 1) << 20) | (size << 8) | id));
    assert(hfi[17] == hfi[16] + ((size + 3) & ~3u));
    assert(gmu[0x5194] == 1 && device.command == id);
    if (id == 4) {
        assert(msg[1] == 9 && msg[2] == 3);
        assert(msg[6] == 0x400201 && msg[7] == UINT32_MAX && msg[8] == 270000);
        assert(msg[54] == 200000 && msg[56] == 500000);
    } else if (id == 3) {
        assert(msg[1] == 1 && msg[2] == 1 && msg[3] == 3 && msg[4] == 1 && msg[5] == 1);
        assert(msg[6] == 0x5003c && msg[12] == 0x40000000 && msg[18] == 0x60000001);
        assert(msg[24] == 0x50004 && msg[25] == 0x50000 && msg[26] == 0x500ac);
        for (unsigned i = 32; i < 35; ++i) assert(msg[i] == 0x40000000);
    } else if (id == 30) {
        assert(msg[1] == 1 && msg[2] == 1 && msg[3] == 0);
        assert(gmu[0x5193] == 0xff7fffff && device.hfiStages == 0xc6);
    } else if (id == 33) {
        assert(!msg[1] && !msg[2] && !gpu[0x3c45]);
    }
    ++commands;
    hfi[16] = hfi[17];
    if (scenario == NoReply || (id == 33 && scenario == SlumberNoIrq)) return;
    gmu[0x5192] = 1;
    if (scenario == EmptyReply || (id == 33 && scenario == SlumberEmpty)) return;
    if (scenario == StaleOob && id == 30) gmu[0x5192] |= 1u << 31;
    assert(hfi[28] == hfi[29]);
    uint32_t *reply = hfi + 2048 + hfi[29];
    // Check both the dedicated ACK ID and replies bearing the request ID.
    reply[0] = (3u << 8) | ((commands & 1) ? (1u << 16) | 126 : (2u << 16) | id);
    if (replay_sleep() && id == 33) reply[0] = 0x510321;
    if (scenario == WrongReplyId) reply[0] ^= 1;
    reply[1] = msg[0];
    if (scenario == WrongSeq || (id == 33 && scenario == SlumberBadEcho)) reply[1] ^= 1u << 20;
    if (scenario == WrongCommand) reply[1] ^= 1;
    reply[2] = ((scenario == FirmwareError && id == 30) ||
                ((scenario == NoSlumber || scenario == SlumberAndRsccError) && id == 33)) ? 7 : 0;
    hfi[29] += scenario == CorruptQueue ? 1 : 4;
}

// Indices here are relative to the physical window, independent of the
// driver's GPU-relative dword conversion. Model device-side changes only.
static void peer(unsigned stage)
{
    assert(stage >= 30 && stage <= 59 && device.stage == stage);
    if (stage == 33) {
        assert(gmu[0x9307] == 1 && gmu[0x9306] == 0xffffffd6 && gmu[0x5000] == 1);
        assert(rscc[0x184] == 0x0020edad && pdc[0x1140] == 0x80000001);
        assert(hfi[0] == 0xaaaaaaaa && !gmu[0xc00]);
        if (scenario != NoSleep) rscc[4] |= 1u << 16;
        if (replay_sleep()) rscc[0x101] = 1;
        if (scenario == StaleWake) gmu[0x9308] = 2;
    } else if (stage == 34) {
        assert((device.rscSleep & (1u << 16)) && gmu[0x9307] == 2);
        assert(gmu[0x50f0] == 1 && gmu[0x50f1] == 1 && gmu[0x51cc] == 1);
        assert(hfi[0] == 0xaaaaaaaa && !gmu[0xc00]);
        rscc[4] &= ~(1u << 16);
        if (scenario == LostWakePower) gmu[0x9d50] = 0;
        if (scenario != NoWake) gmu[0x9308] = 2;
        rscc[0x101] = scenario == SequenceBusy;
    } else if (stage == 35) {
        assert(!gmu[0x9307] && device.rscAck == 2 && !device.rscBusy && gmu[0x5000] == 1);
    } else if (stage == 38) {
        assert(!gmu[0x5000] && !gmu[0x501c] && gmu[0x5001] == 2);
        assert(gmu[0x5182] == 0x06090000 && gmu[0x5185] == 0x60008000);
        assert(gmu[0x5100] == 0x60004003 && gmu[0x9311] == 0x802800a0);
        assert(gmu[0x2bf8] == 0x3001000a && gmu[0x2bfc] == 0x20010000);
        assert((gmu[0x50e8] & 0xf11) == 0xf11 && gmu[0x50c0] == 0x09c40400);
        assert(pdc[0x1140] == 0x80000001 && rscc[0x180] == 0xeaaae5a0);
        assert(gpu[0x3c03] == 0x71620 && gpu[0x3c06] == 0x71620);
        assert(!memcmp(gmu + 0xc00, firmware + 192, 0x1dc));
        assert(!memcmp(cache, firmware + 192 + 0x1dc + 16, 0xd4c8));
        assert(!dummy[0] && !debug[7167] && !logPage[4095] && !cache[0xffc000 / 4 - 1]);
        if (scenario != NoFirmware) gmu[0x501c] = 0x100;
        if (scenario == Success || scenario == NoReply) gmu[0x5180] = 1;
        if (scenario == Nmi) gmu[0x501c] |= 0x200;
        if (scenario == AoFault) gmu[0x9305] = 0x20;
    } else if (stage == 39) {
        assert(gmu[0x5186] == 1 && hfi[1] == 168 && hfi[4] == 3);
        if (scenario != NoHfi) gmu[0x5180] = 1;
        if (scenario == Cm3Fault) gmu[0x5192] = 1u << 23;
    } else if ((stage >= 40 && stage <= 44) || stage == 51) {
        respond();
    } else if (stage == 45) {
        assert(commands == 5 && gmu[0x5194] == (1u << 30));
        gmu[0x5192] = scenario == NoOob ? 0 : (1u << 31);
    } else if (stage == 46) {
        assert(gmu[0x5191] == (1u << 31));
        gmu[0x5192] = 0;
        gmu[0x50d0] = scenario == GxOff ? 0x40 : 0x28;
        if (scenario != NoGdsc) gmu[0x9c03] = 1u << 31;
    } else if (stage == 48) {
        assert(gmu[0x5194] == (1u << 31) && !device.gx);
        if (scenario == LostGx) gmu[0x9c03] = 0;
    } else if (stage == 49 || stage == 50) {
        if (scenario != NoHalt) gpu[0x3c46] = gpu[0x3c45];
    } else if (stage == 52) {
        assert(device.slumberAck && !gmu[0x9310] && !gmu[0x5000]);
        assert(!device.transport.pending_header && device.ack == 5);
        // Exercise both directions of Linux 575c09d24b6b independently.
        if (scenario == GpuBitOnly) gmu[0x930c] = 1u << 23;
        if (scenario == SubsystemBusy) gmu[0x930c] = 1u << 30;
        gmu[0x930d] = 0x3456;
        if (replay_sleep()) {
            gmu[0x930c] = 0x30000000;
            gmu[0x930d] = 0x12;
        }
    } else if (stage == 53) {
        assert(gmu[0x5000] == 1);
        if (scenario == NoReset) gmu[0x5000] = 0;
        if (scenario == ResetLostCx) gmu[0x9d50] = 0;
        if (scenario == ExistingRequest) gmu[0x9307] = 2;
        if (scenario == BusyBeforeSleep) rscc[0x101] = 1;
    } else if (stage == 54) {
        assert(gmu[0x9307] == 1 && gmu[0x5000] == 1);
        assert(device.resetVerified && gmu[0x9d50] && !rscc[0x101]);
        if (scenario == RsccLostCx) gmu[0x9d50] = 0;
        if (replay_sleep()) {
            rscc[4] = 0x01010006;
            rscc[0x101] = 1;
            // A nonzero off sample proves the driver actually read GDSCR.
            gmu[0x9c03] = scenario == BusyAfterSleep ? 1u : 1u << 31;
            return;
        }
        if (scenario == BadSleepRead) rscc[0x101] = UINT32_MAX;
        if (scenario != NoRscc && scenario != SlumberAndRsccError) {
            rscc[4] |= 1u << 16;
            if (scenario != StuckGx) gmu[0x9c03] = 0;
        }
    }
}

static void setup(void)
{
    memset(gmu, 0, sizeof(gmu));
    memset(rscc, 0, sizeof(rscc));
    memset(pdc, 0, sizeof(pdc));
    memset(gpu, 0, sizeof(gpu));
    memset(hfi, 0xaa, sizeof(hfi));
    dummy[0] = debug[7167] = logPage[4095] = cache[0xffc000 / 4 - 1] = 9;
    gmu[0x9d50] = 1u << 31;
    gmu[0x5000] = 1;
    gmu[0x50d0] = 0xc0;
    commands = 0;
    device = (RadxaQ8BGmu){
        .gmu = gmu, .rscc = rscc, .pdc = pdc, .gpu = gpu,
        .firmware = firmware, .firmwareBytes = sizeof(firmware),
        .cpu = {cache, dummy, debug, logPage, hfi},
        .iova = {0x4000, 0x60000000, 0x60400000, 0x60004000, 0x60008000},
        .point = peer
    };
}

static void test_preflight(void)
{
    assert(radxa_q8b_gmu_start(NULL) == -RadxaQ8BGmuInvalid && radxa_q8b_gmu_stop(NULL) == -RadxaQ8BGmuInvalid);
    setup();
    device.cpu[4] = device.cpu[2];
    assert(radxa_q8b_gmu_start(&device) == -RadxaQ8BGmuInvalid);
    setup();
    device.iova[3] = device.iova[4];
    assert(radxa_q8b_gmu_start(&device) == -RadxaQ8BGmuInvalid);
    setup();
    device.firmware = (const uint8_t *)gmu;
    assert(radxa_q8b_gmu_start(&device) == -RadxaQ8BGmuInvalid);
    setup();
    device.firmwareBytes--;
    assert(radxa_q8b_gmu_start(&device) == -RadxaQ8BGmuInvalid);
    setup();
    firmware[sizeof(firmware) - 20] ^= 1;
    assert(radxa_q8b_gmu_start(&device) == -RadxaQ8BGmuFirmware);
    firmware[sizeof(firmware) - 20] ^= 1;
    setup();
    gmu[0x9d50] = 0;
    assert(radxa_q8b_gmu_start(&device) == -RadxaQ8BGmuBusy && !gmu[0x9304]);
    setup();
    gmu[0x9c03] = 1u << 31;
    assert(radxa_q8b_gmu_start(&device) == -RadxaQ8BGmuBusy && !gmu[0x9304]);
    setup();
    gmu[0x5000] = 0;
    assert(radxa_q8b_gmu_start(&device) == -RadxaQ8BGmuBusy && device.retain);
    assert(radxa_q8b_gmu_stop(&device) == -RadxaQ8BGmuBusy && !gmu[0x5000]);
    setup();
    gmu[0x5180] = 1;
    assert(radxa_q8b_gmu_start(&device) == -RadxaQ8BGmuBusy);
    assert(hfi[0] == 0xaaaaaaaa && !pdc[0x1140] && !rscc[0x180]);
}

static void check_stop(int result)
{
    assert(device.ack == 5 && !device.gx && device.transport.poisoned);
    if (device.slumberAck) {
        assert(commands == 6 && device.slumberIrq == 1);
        assert(device.slumberEcho == 0x600321);
        if (replay_sleep()) {
            assert(device.slumberReply == 0x510321 && !device.stopPower);
            assert(device.stopBusy == 0x30000000 && device.stopBusy2 == 0x12);
            assert(device.rscStop == 0x01010006 && device.rscStopBusy == 1 && !device.rscStopReq);
            assert(device.gxStop == gmu[0x9c03]);
        } else {
            assert(device.slumberReply == 0x20321 && device.stopBusy2 == 0x3456);
        }
    }
    if (scenario == Success || scenario == GpuBitOnly || scenario == BusyAfterSleep) {
        assert(!result && !device.retain && device.resetVerified && device.stage == 55);
        assert(!device.slumberError && !device.coreError && device.slumberAck == 1);
        assert((device.rscStop & (1u << 16)) && !device.rscStopReq);
        assert(!gmu[0x9307] && !(device.gxStop & (1u << 31)));
        if (!replay_sleep()) {
            assert(device.stopBusy == (scenario == GpuBitOnly ? 1u << 23 : 0));
            assert(!device.rscStopBusy);
        }
        return;
    }
    assert(result < 0 && device.stopError == (uint32_t)-result && device.retain);
    assert(device.stage == device.errorStage && (device.slumberError || device.coreError));
    assert(device.resetVerified == (scenario != NoReset && scenario != LostCx && scenario != ResetLostCx));
    if (scenario == LostCx) assert(!gmu[0x5000] && gmu[0x5194] == 1u << 30);
    if (scenario == LostGx || scenario == LostCx) assert(commands == 5 && !gpu[0x3c45]);
    if (scenario == NoSlumber || scenario == SlumberAndRsccError) {
        assert(device.errorStage == 51 && device.error == RadxaQ8BGmuProtocol && !device.slumberAck);
        assert(device.slumberError == RadxaQ8BGmuProtocol && device.firmwareError == 7);
        assert(device.coreError == (scenario == NoSlumber ? 0u : RadxaQ8BGmuTimeout));
    }
    if (scenario == SlumberBadEcho) {
        assert(!device.slumberAck && device.slumberEcho == 0x700321 && device.slumberError == RadxaQ8BGmuProtocol);
    }
    if (scenario == SlumberEmpty || scenario == SlumberNoIrq) {
        assert(device.slumberError == RadxaQ8BGmuTimeout && device.errorStage == 51);
        assert(!device.slumberAck && !device.slumberReply && !device.coreError);
        assert(device.slumberIrq == (scenario == SlumberEmpty) && commands == 6);
    }
    if (scenario == SubsystemBusy) {
        assert(device.errorStage == 52 && device.slumberAck && device.slumberError == RadxaQ8BGmuTimeout);
        assert(device.stopBusy == (1u << 30) && !device.coreError);
    }
    if (scenario == ResetLostCx || scenario == RsccLostCx) {
        assert(device.coreError == RadxaQ8BGmuFault && !device.cxPower);
        assert(gmu[0x9307] == (scenario == RsccLostCx));
    }
    if (scenario == ExistingRequest) {
        assert(device.coreError == RadxaQ8BGmuBusy && device.rscStopReq == 2 && gmu[0x9307] == 2);
    }
    if (scenario == BusyBeforeSleep) {
        assert(device.coreError == RadxaQ8BGmuTimeout && device.rscStopBusy == 1 && !gmu[0x9307]);
        assert(device.errorStage == 53 && !device.rscStop);
    }
    if (scenario == BadSleepRead) {
        assert(device.coreError == RadxaQ8BGmuReadback && device.rscStopBusy == UINT32_MAX);
    }
    if (scenario == NoRscc || scenario == StuckGx || scenario == BusyWithGxOn) {
        assert(device.coreError == RadxaQ8BGmuTimeout && !device.slumberError && device.errorStage == 54);
        assert(!!(device.rscStop & (1u << 16)) == (scenario != NoRscc));
        if (scenario != NoRscc) assert(device.gxStop & (1u << 31));
    }
}

int main(int argc, char **argv)
{
    assert(argc <= 2);
    load_firmware(argc == 2 ? argv[1] : NULL);
    test_votes();
    test_preflight();
    for (scenario = Success; scenario <= NoReset; ++scenario) {
        setup();
        int result = radxa_q8b_gmu_start(&device);
        if (scenario >= NoSleep && scenario <= Nmi) {
            assert(result < 0 && device.error == (uint32_t)-result && !device.gx);
            assert(device.retain && device.stage == device.errorStage);
            if (scenario == LostWakePower) {
                assert(result == -RadxaQ8BGmuFault && !device.resetVerified && gmu[0x9307] == 2);
            } else {
                assert(device.resetVerified && !gmu[0x9307]);
            }
            if (scenario <= SequenceBusy) {
                assert(device.errorStage == ((scenario == NoSleep || scenario == StaleWake) ? 33u : 34u));
                assert(!commands && hfi[0] == 0xaaaaaaaa && !gmu[0xc00] && !gmu[0x5186]);
            } else {
                assert(device.errorStage >= 38);
            }
            if (scenario == FirmwareError) assert(device.ack == 4 && device.firmwareError == 7);
            if (scenario == NoOob || scenario == GxOff) assert(gmu[0x5194] == (1u << 31));
            if (scenario == AoFault || scenario == Cm3Fault || scenario == Nmi) assert(result == -RadxaQ8BGmuFault);
            if (scenario == NoReply) assert(result == -RadxaQ8BGmuTimeout && !device.ack);
            assert(radxa_q8b_gmu_stop(&device) < 0);
        } else {
            assert(!result && device.stage == 47 && device.ready == 0x100 && device.hfi == 1);
            assert(device.ack == 5 && device.gx && device.oobAck == (1u << 31));
            assert(device.gxPower == (1u << 31) && !(device.gxStatus & 0xc0));
            assert(radxa_q8b_gmu_start(&device) == -RadxaQ8BGmuBusy && commands == 5);
            if (scenario == LostCx) gmu[0x9d50] = 0;
            result = radxa_q8b_gmu_stop(&device);
            check_stop(result);
            assert(radxa_q8b_gmu_stop(&device) == result);
        }
        assert(radxa_q8b_gmu_start(&device) == -RadxaQ8BGmuBusy);
    }
    puts("PASS: A690 votes, GMU upload, HFI, DCVS, GX, stop and fault handling (software peer)");
    return 0;
}
