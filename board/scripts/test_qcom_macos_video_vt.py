# SPDX-License-Identifier: GPL-2.0-only
"""Replay the Q8B VT protocol through IrisMedia and the simulated HFI Gen2 device, offline."""
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile


from radxa_q8b_iris import DEFINES, IRIS, LINUX, MEDIA_CXX_FLAGS, ROOT, prepare


def stage_replay(work):
    # Keep the pinned guest, firmware, VP9/AVC/HEVC, encoder and concurrent replay cases.
    # Replace the SM8550 capability and AV1 cases in the temporary test translation unit.
    source = (IRIS / "tests/vthost_host.cpp").read_text()
    start = source.index("    /* Verify decs advertises all 4 codecs")
    end = source.index("    /* 2b. VP9 Decode", start)
    source = source[:start] + "    checkQcomMacosCapabilities(g);\n" + source[end:]
    source = source.replace("ALL 4 DECODE", "Q8B 3 DECODE")
    # The upstream success line assumes compiler-rt on every test host.
    if sys.platform != "darwin":
        source = source.replace(" ASAN+UBSAN PASS", " PASS")
    source = source.replace("gNextIova = 0x20000000u", "gNextIova = 0x25800000u")
    # The upstream NV12 case relied on silently clamping Main10 to Main.
    # Keep its Main assertions and exercise actual x420 separately below.
    source = source.replace('"HEVC_Main10_AutoLevel"', '"HEVC_Main_AutoLevel"')
    source = source.replace("uint32_t sawStrideScanline = 0;", "uint32_t sawStrideScanline = 0, colorFormat = 0;")
    source = source.replace("case HFI_PROP_LINEAR_STRIDE_SCANLINE:", """case HFI_PROP_COLOR_FORMAT:
            fw.colorFormat = p->payload[0];
            break;
        case HFI_PROP_LINEAR_STRIDE_SCANLINE:""")
    original = "appendStart(bs, kHevcSpsEpb, sizeof kHevcSpsEpb);"
    assert source.count(original) == 1
    source = source.replace(original, """if (fw.colorFormat == HFI_COLOR_FMT_P010)
                        appendStart(bs, kMain10Sps, sizeof kMain10Sps);
                    else """ + original)
    # epfr commits the static encoder properties before the firmware checks.
    marker = "    /* Check firmware got aligned stride/scanline"
    assert source.count(marker) == 1
    source = source.replace(marker, '''    {
        GuestMsg rep = g.waitReply(cc("epfr"), g.sendSimple(cc("epfr"), uuid));
        int32_t err = -1;
        CHECK(paramS32(rep.raw.data(), uint32_t(rep.raw.size()), cc(",err"), err) && !err);
    }
''' + marker)
    # The Q8B XPC encoder holds the frame on its original IOSurface client.
    # Its second client can see BadArgument instead of NotPermitted by ID.
    source = source.replace("if (it->second.requirePort) return kIOReturnNotPermitted;",
                            "if (it->second.requirePort) return directModeTest ? kIOReturnBadArgument : kIOReturnNotPermitted;")
    # Each lookup belongs to the client that made it. Closing that connection
    # returns its cached references, including those held for idle RAW slots.
    source = source.replace("bool isHolder = false;", """bool isHolder = false;
    std::map<uint32_t, unsigned> held;
    IOReturn clientClose() override {
        std::lock_guard<std::mutex> lk(gSurfMu);
        for (const auto &entry : held) gSurfaces.at(entry.first).refCount -= int(entry.second);
        held.clear();
        return kIOReturnSuccess;
    }""")
    source = source.replace("it->second.refCount++;", "++held[id]; ++it->second.refCount;")
    source = source.replace("it->second.refCount--;", "CHECK(held[id]); --held[id]; --it->second.refCount;")
    source = source.replace("for (auto &kv : gSurfaces) free(kv.second.mem);",
                            "for (auto &kv : gSurfaces) { CHECK(!kv.second.refCount); free(kv.second.mem); }")
    source = source.replace("const uint32_t stride = ((w * bpp) + 255u) & ~255u;", """
    const uint32_t mask = directModeTest && bpp == 1 ? 127u : 255u;
    const uint32_t stride = (w * bpp + mask) & ~mask;""")
    # Model the platform's extra descriptor reference until unmap. Let the replay
    # refuse one surface mapping and deliver the coded result ahead of RAW done.
    raw_done = "fwDeliverBufferDone(s, HFI_BUFFER_RAW, HFI_PORT_RAW, ib.index, ib.addr, 0, 0, ib.timestamp, 0);"
    assert source.count(raw_done) == 1
    source = source.replace(raw_done, "encoderRawDone(s, ib);")
    # Admit four compressed frames, then return only one. The synchronous
    # guest callback acknowledges Demt before the worker retires that frame.
    # The next input must be able to arrive without a drain.
    marker = "        while (fw.outputStarted && !fw.pendingInputs.empty() && !fw.freeOutputs.empty()) {"
    assert source.count(marker) == 1
    source = source.replace(marker, marker + """
            if (holdDecodeWindow && fw.pendingInputs.size() < 4) return;
            if (holdDecodeWindow && fw.pendingInputs.front().timestamp != 1) holdDecodeWindow = false;""")
    source = source.replace("case HFI_CMD_DRAIN: {", "case HFI_CMD_DRAIN: { CHECK(!holdDecodeWindow);")
    source = source.replace("b->memory = memory;", """
    if (!memory->ownsBacking && rejectSurfaceMap) {
        rejectSurfaceMap = false;
        return -1;
    }
    memory->retain();
    b->memory = memory;""")
    source = source.replace("gIovaMap.erase(b->iova);", """
    CHECK(gIovaMap.erase(b->iova) == 1);
    b->memory->release();""")
    # This firmware accepts decode order as a property but rejects it in PSC subscriptions.
    case = "        case HFI_PROP_CODEC:"
    assert source.count(case) == 1
    source = source.replace(case, """        case HFI_CMD_SUBSCRIBE_MODE:
            CHECK(p->size >= sizeof(*p) + 4);
            if (p->payload[0] == HFI_MODE_PORT_SETTINGS_CHANGE) {
                const size_t words = (p->size - sizeof(*p)) / 4;
                CHECK(words > 1);
                for (size_t i = 1; i < words; ++i)
                    CHECK(p->payload[i] && p->payload[i] != 0x0300015b);
            }
            break;
""" + case)
    # The SC8280XP device starts at 128. Exercise HFI's payload offset and V4L2's inclusive bytesused.
    source = source.replace("sz[3] == 96 && sz[4] == 8192", "sz[3] == 128 && sz[4] == 8192")
    source = source.replace("b.data_size = dataSize;", """
    if (s->encoder && hfiType == HFI_BUFFER_BITSTREAM && dataSize) b.data_offset = 64;
    b.data_size = dataSize;""")
    source = source.replace("memcpy(dst, bs.data(), bs.size());", """
            CHECK(bs.size() + 64 <= ob.size);
            memset(dst, 0, 64);
            memcpy(dst + 64, bs.data(), bs.size());""")
    # Exercise fragments across more than a complete 256 KiB transport queue.
    source = source.replace("slice.resize(24000,", "slice.resize(327680,")
    source = source.replace(">= 2 && g.lastEemtSbuf.size() > 24000", ">= 21 && g.lastEemtSbuf.size() > 327680")
    source = source.replace("self->eemtChunks++;", "CHECK(size <= 16384); self->eemtChunks++;")
    (work / "vt_fixture.inc").write_text(source)


def check_lists(work):
    def load(name):
        return plistlib.loads((work / name).read_bytes())

    for mode, dec, enc in (("ready", ["avc1", "hvc1", "vp09"], ["avc1", "hvc1"]),
                           ("limited", ["avc1"], ["avc1"]), ("offline", [], [])):
        decoders = load(f"{mode}.dec")
        encoders = load(f"{mode}.enc")
        assert [d["VTCodecType"] for d in decoders] == [[key] for key in dec]
        assert [e["VTCodecType"] for e in encoders] == [int.from_bytes(key.encode(), "big") for key in enc]
        for rows, role in ((decoders, "decoder"), (encoders, "encoder")):
            ids = [row["CMClassImplementationID"] for row in rows]
            assert len(set(ids)) == len(rows)
            assert all(key.startswith(f"com.unixnu.video{role}.iris.") for key in ids)
            assert all(row["VTRating"] == 400 for row in rows)
    assert load("encoder.hw") is True and load("decoder.hw") is True
    hdr = load("hdr10.ext")
    atoms = hdr["SampleDescriptionExtensionAtoms"]
    assert hdr["CVImageBufferColorPrimaries"] == hdr["CVImageBufferYCbCrMatrix"] == "ITU_R_2020"
    assert hdr["CVImageBufferTransferFunction"] == "SMPTE_ST_2084_PQ"
    assert atoms["colr"] == b"nclc\x00\x09\x00\x10\x00\x09"
    assert atoms["mdcv"] == hdr["MasteringDisplayColorVolume"] == bytes.fromhex(
        "21349baa199608fc8a4839083d1340420098968000000032")
    assert atoms["clli"] == hdr["ContentLightLevelInfo"] == bytes.fromhex("03e80190")
    assert atoms["hvcC"][1] & 31 == 2 and atoms["hvcC"][16:19] == b"\xfd\xfa\xfa"
    for codec in ("avc1", "hvc1"):
        props = load(f"{codec}.sup")
        assert props["UsingHardwareAcceleratedVideoEncoder"]["ReadWriteStatus"] == "ReadOnly"
        for key in ("AverageBitRate", "ExpectedFrameRate", "MaxKeyFrameInterval"):
            assert props[key] == {"PropertyType": "Number", "ReadWriteStatus": "ReadWrite"}
        assert props["AllowFrameReordering"]["PropertyType"] == "Boolean"
        profiles = props["ProfileLevel"]["SupportedValueList"]
        assert profiles == (["HEVC_Main_AutoLevel", "HEVC_Main10_AutoLevel"] if codec == "hvc1" else
                            ["H264_Baseline_AutoLevel", "H264_Main_AutoLevel", "H264_High_AutoLevel"])
        if codec == "hvc1":
            assert props["TransferFunction"]["SupportedValueList"] == ["SMPTE_ST_2084_PQ"]
            for key in ("ColorPrimaries", "YCbCrMatrix", "MasteringDisplayColorVolume", "ContentLightLevelInfo"):
                assert props[key]["ReadWriteStatus"] == "ReadWrite"
    print("PASS: Q8B numeric encs, string-array decs, availability, boot options and codec properties")


def run_replay(work):
    env = dict(os.environ, TMPDIR=str(work), CLANG_MODULE_CACHE_PATH=str(work / "modules"))

    def run(*args):
        subprocess.run(args, check=True, cwd=work, env=env, timeout=60)

    prepare(work)
    scripts = ROOT / "board/scripts"
    smmu = ROOT / "third_party/UniXNU/kits/ArmSmmu4K"
    flags = ["-O1", "-g", "-Wall", "-Werror", "-fno-sanitize-recover=all",
             *DEFINES, "-Iinclude", "-Isrc", "-Ishim", "-I", LINUX]
    sanitize = ["-fsanitize=address,undefined"] if sys.platform == "darwin" else []
    run("clang++", "-std=c++17", *sanitize, "-Wall", "-Wextra", "-Werror",
        scripts / "test_qcom_macos_video_power.cpp", "-o", "video-power")
    run(work / "video-power")
    run("clang", "-std=gnu11", *flags, *sanitize, scripts / "test_qcom_macos_video_vpu.c",
        "src/IrisCore.c", "src/IrisSystem.c", "src/IrisHfi.c", "src/IrisVpu.c",
        "src/IrisSession.c", "src/IrisBuffers.c", LINUX / "iris_vpu_buffer.c", "-o", "vpu")
    run(work / "vpu")

    shutil.copytree(smmu, work / "smmu", ignore=shutil.ignore_patterns(".git"))
    run("patch", "-s", "-f", "-F", "0", "-p1", "-d", "smmu", "-i",
        ROOT / "board/patches/gpu/radxa-q8b-a690-smmu.patch")
    mmu_objects = []
    for source in [Path("src/IrisMmu.c"), Path("src/IrisIova.c"), *sorted((work / "smmu").glob("ArmSmmu4K*.c"))]:
        obj = source.stem + ".o"
        run("clang", "-std=gnu11", *sanitize, "-O1", "-Iinclude", "-Ismmu", "-c", source, "-o", obj)
        mmu_objects.append(obj)
    run("clang++", "-std=c++17", *sanitize, "-Wall", "-Wextra", "-Werror", "-DRADXA_Q8B_VIDEO_DOMAIN_IRIS=1",
        "-Iinclude", "-Ismmu", scripts / "test_qcom_macos_video_domain.cpp", *mmu_objects, "-o", "video-domain")
    run(work / "video-domain")
    stage_replay(work)
    flags += [*sanitize, "-I.", "-Ikernel", "-I", IRIS / "tests/vt-stub"]
    sources = [LINUX / "iris_vpu_buffer.c", Path("src/IrisBuffers.c"), Path("src/IrisHfi.c"),
               Path("src/IrisSession.c"), Path("kernel/IrisMedia.cpp"), Path("kernel/VtHost.cpp"),
               Path(__file__).resolve().with_suffix(".cpp")]
    objects = []
    for source in sources:
        compiler = ["clang", "-std=gnu11"]
        if source.suffix == ".cpp":
            compiler = ["clang++", "-std=gnu++20", "-Wextra", "-Wno-unused-parameter", "-Wno-unused-function"]
        if source.name == "VtHost.cpp":
            compiler.append("-DPE_parse_boot_argn=qcomMacosBootArg")
        if source.name == "IrisMedia.cpp":
            compiler.extend(MEDIA_CXX_FLAGS)
            compiler.append("-DQcomIrisDeviceReady=qcomMacosDeviceReady")
        obj = source.stem + ".o"
        run(*compiler, *flags, "-c", source, "-o", obj)
        objects.append(obj)
    run("clang++", "-pthread", *sanitize, *objects, "-o", "vt-replay")
    run(work / "vt-replay")
    check_lists(work)
    run(work / "vt-replay", "direct")
    check_lists(work)


def test_qcom_macos_video_vt():
    with tempfile.TemporaryDirectory(prefix="qcom-macos-video-vt-") as directory:
        run_replay(Path(directory).resolve())


if __name__ == "__main__":
    test_qcom_macos_video_vt()
