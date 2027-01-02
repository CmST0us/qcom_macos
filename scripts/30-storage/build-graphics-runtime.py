#!/usr/bin/env python3
"""Stage one signed Metal implementation alongside the Q8B mount helper."""
import argparse
import hashlib
import plistlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile

TOP = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(TOP / "scripts/lib"))
from activation_diagnostics import IMAGE_UUID  # noqa: E402
from resident_package_policy import (ACCOUNT_JOB, ACCOUNT_PROGRAM, AUDIO_BUNDLE, AUDIO_FACTORY, AUDIO_INFO,  # noqa: E402
                           BOOTLOG_JOB, BOOTLOG_PROGRAM,
                           LOGINLOG_JOB, LOGINLOG_PROGRAM, METAL_TEST_JOB, METAL_TEST_PROGRAM,
                           MOTION_JOB, MOTION_PROGRAM, NATIVE_PUBLISH, NETWORK_JOB, NETWORK_PROGRAM,
                           NVME_LOAD_ID, NVME_LOAD_PROGRAM,
                           RADIO_JOB, RADIO_PROGRAM, VIDEO_ARGUMENTS, VIDEO_JOB, VIDEO_PROGRAM,
                           resident_runtime_name)

TOOLS = TOP / "third_party/UniXNU/scripts"
QCA_BT = TOP / "third_party/QcaBluetooth"
IPSW_OS_DMG = TOP / "third_party/UniXNU/out/ipsw/26C5035r/141-22233-021.dmg"
BT_CACHE = TOP / "build/radio/bluetoothd.26C5035r.arm64e"
BASE = TOP / "build/data-boot/runtime"
OUT = TOP / "build/cpu-metal/runtime"
TRANSPORT = TOP / "third_party/xnulinux/gpu"
BOARD = TOP / "board/runtime"
LAVAPIPE = TOP / "build/cpu-metal/mesa-q8b/src/gallium/targets/lavapipe/libvulkan_lvp.dylib"
TURNIP = TOP / "build/adreno/turnip/libvulkan_freedreno.dylib"
NATIVE = TOP / "build/adreno/nativemetal/NativeAdrenoMetal.bundle"
GPU_OUTPUT = {3: TOP / "build/adreno/turnip-runtime", 4: TOP / "build/adreno/native-runtime"}
CONTENTS = "/Library/GPUBundles/XnuCpuMetal.bundle/Contents"
VERSION = "v2026.12.7"
DIGEST = "01d3485de5753e6f8e5bf7eb90ad3a71b45fbe829a680bb51d59f985b99d3f39"
URL = f"https://github.com/AFK-surf/xnulinux/releases/download/{VERSION}/XnuCpuMetal.bundle.tar.gz"


def run(*args):
    subprocess.run(args, check=True)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def source():
    cache = Path(os.environ.get("QCOM_MACOS_DL_DIR") or TOP / "dl") / "q8b-cpu-metal"
    cache.mkdir(parents=True, exist_ok=True)
    archive = cache / f"XnuCpuMetal-{VERSION}.tar.gz"
    if not archive.exists():
        with tempfile.TemporaryDirectory(dir=cache) as stage:
            download = Path(stage) / "download"
            run("curl", "-fLsS", "--retry", "3", URL, "-o", download)
            if digest(download) != DIGEST:
                raise SystemExit("Downloaded Metal package digest mismatch")
            download.replace(archive)
    if digest(archive) != DIGEST:
        raise SystemExit(f"Unexpected XnuCpuMetal digest in {archive}")
    return archive


def cdhash(path):
    details = subprocess.check_output(["codesign", "-d", "--verbose=4", path],
                                      stderr=subprocess.STDOUT, text=True)
    match = re.search(r"^CDHash=([0-9a-f]{40})$", details, re.M)
    if not match or "Hash type=sha256" not in details:
        raise SystemExit(f"Invalid SHA-256 signature for {path}")
    return match[1]


def sign(path, *flags):
    run("codesign", "--force", "--sign", "-", "--pagesize", "16384", *flags, path)
    run("codesign", "--verify", "--strict", path)


def render_service(work, contents, host, gpu=0):
    # Generate the regular Metal protocol methods from the same release as the runtime.
    upstream = TRANSPORT / "xnu-m2v-remote"
    header = TRANSPORT / "xnu-cpu-metal/src/xnu-m2v-bridge/include/xnu_m2v.h"
    src = work / "graphics"
    src.mkdir()
    for name in ("client.c", "server.c", "gen.py", "proto.h"):
        shutil.copy(upstream / name, src)
    run("patch", "-s", "-F", "0", "-d", src, "-p1", "-i", BOARD / "qcom-macos-render.patch")
    subprocess.run([sys.executable, src / "gen.py", header], check=True, stdout=subprocess.DEVNULL)
    (src / "server.c").rename(src / "render_worker.inc")

    frameworks = contents / "Frameworks"
    bridge = frameworks / "libxnu_m2v.dylib"
    backend = frameworks / "libxnu_renderer.dylib"
    bridge.rename(backend)
    run("xcrun", "install_name_tool", "-id", "@rpath/" + backend.name, backend)
    sign(backend)

    cc = ["xcrun", "--sdk", "macosx", "clang", "-std=gnu11", "-O2", "-Wall", "-Wextra",
          "-Wno-incompatible-pointer-types-discards-qualifiers", "-Wno-unused-function",
          "-Wno-unused-parameter", "-I", header.parent, "-I", src, "-I", BOARD,
          "-framework", "IOKit", "-framework", "CoreFoundation"]
    if host:
        cc += ["-arch", "arm64e", "-DQCOM_MACOS_RENDER_HOST_TEST=1", f'-DQCOM_MACOS_RENDER_CONTENTS="{contents}"']
        queue_test = work / "test_render_queue"
        run(*cc, TOP / "board/scripts/test_qcom_macos_render_queue.c", "-o", queue_test)
        run(queue_test)
    else:
        cc += ["-target", "arm64e-apple-macos27.0"]
    if gpu == 3:
        cc += ["-DQCOM_MACOS_TURNIP=1"]
    run(*cc, "-dynamiclib", src / "client.c", "-install_name", "@rpath/" + bridge.name, "-o", bridge)
    sign(bridge)
    worker = contents / "Helpers/QcomMacosRender"
    worker.parent.mkdir()
    run(*cc, BOARD / "qcom_macos_renderd.c", "-L", frameworks, "-lxnu_renderer",
        "-Wl,-headerpad_max_install_names", "-o", worker)
    # launchd workers with restricted path expansion require a fixed, signed library path.
    install_dir = str(contents) if host else CONTENTS
    installed = install_dir + "/Frameworks/" + backend.name
    run("xcrun", "install_name_tool", "-change", "@rpath/" + backend.name, installed, worker)
    links = subprocess.check_output(["xcrun", "otool", "-L", worker], text=True)
    if installed not in links or any(word in links for word in ("@rpath/", "@executable_path/", "@loader_path/")):
        raise SystemExit("Unexpected runtime library search path in QcomMacosRender")
    entitlements = {"com.apple.security.cs.allow-jit": True}
    policy = work / "renderer.plist"
    policy.write_bytes(plistlib.dumps(entitlements))
    sign(worker, "--identifier", "org.unixnu.QcomMacos.renderd", "--entitlements", policy)
    signed = subprocess.check_output(["codesign", "-d", "--entitlements", ":-", worker], stderr=subprocess.DEVNULL)
    if plistlib.loads(signed) != entitlements:
        raise SystemExit("Unexpected renderer entitlements")
    return [cdhash(path) for path in (backend, bridge, worker)]


def run_renderer_test(work, dest, test, *args, cache=None):
    # Each pair of processes starts with fresh ring cursors.
    memory = work / "channel"
    with memory.open("wb") as f:
        f.truncate(8 << 20)
    env = dict(os.environ, QCOM_MACOS_TEST_MEMORY=str(memory), LP_NUM_THREADS="3", MESA_SHADER_CACHE_DISABLE="true")
    env.pop("MESA_SHADER_CACHE_DIR", None)
    if cache:
        env.update(MESA_SHADER_CACHE_DISABLE="false", MESA_SHADER_CACHE_DIR=str(cache),
                   MESA_SHADER_CACHE_MAX_SIZE="64M", XNU_CPU_METAL_CACHE_MAX_MB="32")
    worker = subprocess.Popen([dest / "Contents/Helpers/QcomMacosRender"], env=env)
    try:
        subprocess.run([test, dest, *args], check=True, env=env, timeout=90)
        if worker.poll() is not None:
            raise SystemExit("Local renderer stopped before the end of the render test")
    finally:
        if worker.poll() is None:
            worker.terminate()
        try:
            worker.wait(timeout=5)
        except subprocess.TimeoutExpired:
            worker.kill()
            worker.wait()


def host_test(work, dest):
    test = work / "test_carenderer"
    # The 1080p readback exceeds one 4 MiB stream and exercises wrap and backpressure.
    source = work / "render1080.mm"
    cases = (TRANSPORT / "xnu-cpu-metal/test/test_carenderer.mm").read_text()
    if cases.count("const int W = 128, H = 128;") != 1:
        raise SystemExit("Unexpected CARenderer fixture dimensions")
    source.write_text(cases.replace("const int W = 128, H = 128;", "const int W = 1920, H = 1080;"))
    cc = ["xcrun", "--sdk", "macosx", "clang++", "-arch", "arm64", "-std=c++17", "-O2", "-fobjc-arc",
          "-framework", "Metal", "-framework", "Foundation"]
    run(*cc, source, "-framework", "QuartzCore", "-framework", "CoreGraphics", "-o", test)
    run_renderer_test(work, dest, test)

    test = work / "test_mps"
    run(*cc, TOP / "board/scripts/test_qcom_macos_mps.mm", "-Wall", "-Wextra", "-Werror",
        "-framework", "MetalPerformanceShaders", "-o", test)
    cache = work / "shaders"
    cache.mkdir(mode=0o700)
    hashes = set()
    for mode in ("uncached", "cold", "warm"):
        frame = work / f"{mode}.rgba"
        print(f"[Q8B MPS] {mode}", flush=True)
        run_renderer_test(work, dest, test, frame, cache=None if mode == "uncached" else cache)
        if frame.stat().st_size != 2 * 1920 * 1080 * 4:
            raise SystemExit("Incomplete MPS blur frame pair")
        hashes.add(digest(frame))
        if mode == "cold" and not any(p.is_file() and p.stat().st_size for p in cache.rglob("*")):
            raise SystemExit("No shader cache files created by the render worker")
    if len(hashes) != 1:
        raise SystemExit("Shader cache changed MPS blur pixel output")
    print("[Q8B MPS] all frame pairs match", hashes.pop())


def diagnostic_program(work, identifier, program, source, flags=(), *, standard="gnu11"):
    tools = work / "helpers"
    tools.mkdir(exist_ok=True)
    probe = tools / Path(program).name
    run("xcrun", "--sdk", "macosx", "clang", "-target", "arm64e-apple-macos27.0",
        f"-std={standard}", "-O2", "-Wall", "-Wextra", "-Werror", *flags, BOARD / source, "-o", probe)
    sign(probe, "--identifier", identifier)
    return cdhash(probe)


def diagnostic_service(work, label, program, source, flags, *, user=None):
    digest = diagnostic_program(work, label, program, source, flags)
    jobs = work / ("agents" if label == MOTION_JOB else "jobs")
    jobs.mkdir(exist_ok=True)
    job = dict(Label=label, ProgramArguments=["/" + program], RunAtLoad=True,
               ProcessType="Background", LaunchOnlyOnce=True)
    if user:
        job["UserName"] = user
    if label == RADIO_JOB:
        # USB controller firmware must be ready before the system opens HCI.
        job["ProcessType"] = "Interactive"
    if label == MOTION_JOB:
        job["ProgramArguments"].append("--ram-motion")
        job.update(ProcessType="Interactive", LimitLoadToSessionType="Aqua")
    (jobs / f"{label}.plist").write_bytes(plistlib.dumps(job))
    return digest


def write_runtime(work, out, hashes, graphics, *, extra_dirs=()):
    if len(hashes) != len(set(hashes)):
        raise SystemExit("Duplicate runtime CDHash")
    directories = ["GPUBundles", graphics]
    if (work / "jobs").is_dir():
        directories.extend(["Library/LaunchDaemons", work / "jobs"])
    if (work / "agents").is_dir():
        directories.extend(["Library/LaunchAgents", work / "agents"])
    if (work / "helpers").is_dir():
        directories.extend(["Library/PrivilegedHelperTools", work / "helpers"])
    for prefix, folder in extra_dirs:
        directories.extend([prefix, folder])
    out.mkdir(parents=True, exist_ok=True)
    addon = work / "kernel.macho.gpuaddon"
    trust = work / "kernel.macho.trustcache"
    run(sys.executable, TOOLS / "addon-add-dir.py", BASE / addon.name, addon, *directories)
    if addon.stat().st_size > 64 * 1024**2:
        raise SystemExit("DarwinBoot addon exceeds 64 MiB")
    run(sys.executable, TOOLS / "trust-append-module.py", BASE / trust.name, trust, *hashes)
    shutil.copyfile(BASE / "original.trustcache", work / "original.trustcache")
    for path in (addon, trust, work / "original.trustcache"):
        print(f"{out.name}/{path.name} {path.stat().st_size} bytes {digest(path)}")
        path.replace(out / path.name)


def write_video_variants(work, out, hashes, graphics, *, extra_dirs=()):
    # All video modes share the signed helpers and trust records. Only the launchd job differs.
    path = work / "jobs" / f"{VIDEO_JOB}.plist"
    job = plistlib.loads(path.read_bytes())
    for suffix, arguments in VIDEO_ARGUMENTS.items():
        job["ProgramArguments"] = ["/" + VIDEO_PROGRAM, *arguments]
        path.write_bytes(plistlib.dumps(job))
        write_runtime(work, out.with_name(out.name + suffix), hashes, graphics, extra_dirs=extra_dirs)


def resident_services(work, graphics, hashes, *, network, bluetooth, display_audio):
    services = work / resident_runtime_name(network, bluetooth, display_audio)
    services.mkdir()
    signed = list(hashes)
    extra_dirs = []
    if network:
        flags = ["-DQCOM_MACOS_NETWORK_SETUP=1", "-framework", "IOKit", "-framework", "SystemConfiguration",
                 "-framework", "CoreFoundation"]
        signed.append(diagnostic_service(services, NETWORK_JOB, NETWORK_PROGRAM, "qcom_macos_radio_net.c", flags))
    if bluetooth:
        # The mount helper launches the relay before bluetoothd starts. Do not
        # schedule the trial radio job or the interactive network probes.
        signed.append(radio_service(services, relay_only=True))
        extra_dirs, userland = radio_h4_userland(services)
        signed.extend(userland)
    if display_audio:
        bundle, audio_hash = audio_hal(services, resident=True)
        extra_dirs = [*extra_dirs, (AUDIO_BUNDLE, bundle)]
        signed.append(audio_hash)
    write_runtime(services, GPU_OUTPUT[4] / services.name, signed, graphics, extra_dirs=extra_dirs)


def package(work, host, gpu=0, *, radio=False, video=False, network=False, bluetooth=False, display_audio=False):
    if gpu == 4:
        run("codesign", "--verify", "--strict", "--deep", NATIVE)
        dest = work / "GPUBundles" / NATIVE.name
        shutil.copytree(NATIVE, dest)
        plugin = dest / "Contents/MacOS/NativeAdrenoMetal"
        run("xcrun", "lipo", plugin, "-verify_arch", "arm64e")
        run("codesign", "--verify", "--strict", "--deep", dest)
        marker = work / NATIVE_PUBLISH.decode()
        marker.write_bytes(b"1\n")
        marker.chmod(0o644)
        hashes = [cdhash(plugin)]
        write_runtime(work, GPU_OUTPUT[gpu], hashes, dest.parent)
        if network or bluetooth or display_audio:
            resident_services(work, dest.parent, hashes, network=network, bluetooth=bluetooth,
                              display_audio=display_audio)
        write_variants(work, dest.parent, hashes, gpu, radio=radio, video=video)
        return
    with tarfile.open(source()) as release:
        if any(not (item.isdir() or item.isfile()) or item.name.split("/")[0] != "XnuCpuMetal.bundle"
               for item in release):
            raise SystemExit("Unexpected Metal archive layout")
        release.extractall(work, filter="data")
    bundle = work / "XnuCpuMetal.bundle"
    run("codesign", "--verify", "--strict", "--deep", bundle)
    dest = work / "GPUBundles" / bundle.name
    # The renderer calls the selected ICD directly. Ship exactly one.
    contents = dest / "Contents"
    hashes = []
    for f in sorted((bundle / "Contents").rglob("*")):
        if not f.is_file() or "_CodeSignature" in f.parts or "virtio" in f.name:
            continue
        if gpu == 3 and f.name == "lvp_icd.aarch64.json":
            continue
        target = dest / f.relative_to(bundle)
        target.parent.mkdir(parents=True, exist_ok=True)
        if f.parent.name in ("Frameworks", "MacOS"):
            if f.name == LAVAPIPE.name:
                thin = TURNIP if gpu == 3 else LAVAPIPE
                target = target.with_name(thin.name)
                run("xcrun", "lipo", thin, "-verify_arch", "arm64e")
            else:
                thin = work / f.name
                run("xcrun", "lipo", f, "-thin", "arm64e", "-output", thin)
            run("xcrun", "strip", "-x", "-o", target, thin)
            if f.parent.name == "Frameworks" and f.name != "libxnu_m2v.dylib":
                sign(target)
                hashes.append(cdhash(target))
        else:
            shutil.copyfile(f, target)
    hashes.extend(render_service(work, contents, host, gpu))
    sign(dest)
    run("codesign", "--verify", "--strict", "--deep", dest)
    hashes.append(cdhash(contents / "MacOS/XnuCpuMetal"))
    if len(set(hashes)) != 6:
        raise SystemExit("Incomplete Metal service or library set")
    if host:
        host_test(work, dest)
        return
    write_variants(work, dest.parent, hashes, gpu)
    if display_audio:
        bundle, audio_hash = audio_hal(work, resident=True)
        write_runtime(work, OUT / resident_runtime_name(False, False, True), [*hashes, audio_hash],
                      dest.parent, extra_dirs=[(AUDIO_BUNDLE, bundle)])


def bluetoothd_arm64e(work, expected_sha256):
    if BT_CACHE.is_file() and digest(BT_CACHE) == expected_sha256:
        return BT_CACHE
    if not IPSW_OS_DMG.is_file():
        raise SystemExit(f"Missing macOS 27.3 OS image for H4 Bluetooth runtime: {IPSW_OS_DMG}")
    # Reuse an existing read-only mount of the OS DMG if present; otherwise attach briefly.
    dmg_resolved = str(IPSW_OS_DMG.resolve())
    info = plistlib.loads(subprocess.check_output(["hdiutil", "info", "-plist"]))
    existing = None
    for image in info.get("images", []):
        if image.get("image-path") and str(Path(image["image-path"]).resolve()) == dmg_resolved:
            for entity in image.get("system-entities", []):
                if entity.get("mount-point"):
                    existing = Path(entity["mount-point"])
                    break
        if existing:
            break
    attached = None
    mount_point = existing
    if mount_point is None:
        mount_point = work / "os-dmg-mnt"
        mount_point.mkdir()
        run("hdiutil", "attach", "-readonly", "-nobrowse", "-noverify",
            "-mountpoint", str(mount_point), str(IPSW_OS_DMG))
        attached = mount_point
    try:
        fat = mount_point / "usr/sbin/bluetoothd"
        if not fat.is_file():
            raise SystemExit(f"Missing usr/sbin/bluetoothd in {IPSW_OS_DMG}")
        thin = work / "bluetoothd.arm64e"
        run("xcrun", "lipo", str(fat), "-thin", "arm64e", "-output", str(thin))
    finally:
        if attached is not None:
            run("hdiutil", "detach", str(attached))
    if digest(thin) != expected_sha256:
        raise SystemExit("Extracted 26C5035r bluetoothd arm64e SHA-256 mismatch")
    BT_CACHE.parent.mkdir(parents=True, exist_ok=True)
    tmp = BT_CACHE.with_suffix(".tmp")
    shutil.copyfile(thin, tmp)
    tmp.replace(BT_CACHE)
    return BT_CACHE


def radio_h4_userland(work):
    if not (QCA_BT / "tools/native_macos27.py").is_file():
        raise SystemExit(f"Missing pinned QcaBluetooth checkout: {QCA_BT}")
    bt_work = work / "bt-h4"
    bt_lib = bt_work / "lib"
    bt_sbin = bt_work / "sbin"
    bt_build = bt_work / "build"
    for d in (bt_lib, bt_sbin, bt_build):
        d.mkdir(parents=True)

    sys.path.insert(0, str(QCA_BT / "tools"))
    import native_macos27  # noqa: E402
    from native_ios27 import _inspect  # noqa: E402

    # 1. Build signed arm64e Type0 capability library (/usr/lib/QcaBTType0.dylib).
    run(sys.executable, QCA_BT / "tools/build-type0.py",
        "--output", bt_build, "--os", "macos27", "--pagesize", "16384")
    type0 = bt_lib / "QcaBTType0.dylib"
    shutil.copyfile(bt_build / "QcaBTType0.dylib", type0)
    type0.chmod(0o755)
    run("codesign", "--verify", "--strict", type0)

    # 2. Build signed arm64e Q8B BlueTool XPC bootstrap (/usr/sbin/BlueTool).
    bluetool = bt_sbin / "BlueTool"
    run("xcrun", "--sdk", "macosx", "clang", "-target", "arm64e-apple-macos27.0",
        "-O2", "-Wall", "-Wextra", "-Werror", "-fblocks", "-fstack-protector-strong",
        BOARD / "qcom_macos_bluetool.c", "-o", bluetool)
    bt_ent = bt_build / "BlueTool.entitlements.plist"
    bt_ent.write_bytes(plistlib.dumps({"com.apple.private.security.no-container": True}))
    sign(bluetool, "--identifier", "org.unixnu.QcomMacos.BlueTool", "--entitlements", bt_ent)

    # 3. Adapt local 26C5035r arm64e bluetoothd for standard H4 type-0 operation.
    source_daemon = bluetoothd_arm64e(bt_work, native_macos27.ORIGINAL_SHA256)
    orig_ent = plistlib.loads(subprocess.check_output(
        ["codesign", "--display", "--entitlements", ":-", str(source_daemon)], stderr=subprocess.DEVNULL))
    orig_sig = subprocess.check_output(
        ["codesign", "--display", "--verbose=4", str(source_daemon)], stderr=subprocess.STDOUT, text=True)
    orig_id = re.search(r"^Identifier=(.+)$", orig_sig, re.M)
    if not orig_id or orig_id[1] != "com.apple.bluetoothd":
        raise SystemExit("Unexpected original bluetoothd identifier")
    patched = native_macos27.NativeImage(source_daemon).vendor_routing().volatile_root_keys().h4_shutdown().capability_adapter()
    daemon = bt_sbin / "bluetoothd"
    daemon.write_bytes(patched.data)
    daemon.chmod(0o755)
    sign(daemon, "--preserve-metadata=identifier,entitlements,flags")
    new_ent = plistlib.loads(subprocess.check_output(
        ["codesign", "--display", "--entitlements", ":-", str(daemon)], stderr=subprocess.DEVNULL))
    new_sig = subprocess.check_output(
        ["codesign", "--display", "--verbose=4", str(daemon)], stderr=subprocess.STDOUT, text=True)
    new_id = re.search(r"^Identifier=(.+)$", new_sig, re.M)
    if new_ent != orig_ent or not new_id or new_id[1] != orig_id[1]:
        raise SystemExit("Adapted bluetoothd entitlements or identifier changed")
    final = _inspect.Image(daemon)
    if final.uuid != native_macos27.ORIGINAL_UUID or final.subtype != 0x80000002:
        raise SystemExit("Adapted bluetoothd UUID or arm64e ABI changed")
    if final.data.count(native_macos27.NATIVE_DYLIB + b"\0") != 1:
        raise SystemExit("Adapted bluetoothd capability library load command differs")

    return [("lib", bt_lib), ("sbin", bt_sbin)], [cdhash(type0), cdhash(bluetool), cdhash(daemon)]


def radio_service(work, *, relay_only=False):
    sys.path.insert(0, str(TOP / "board/scripts"))
    from qcom_macos_radio import check_source, firmware_assembly
    from qcom_macos_ax210_fw import ax210_firmware_assembly
    check_source()
    firmware = firmware_assembly(work, bluetooth=True)
    ax210_bt = ax210_firmware_assembly(work, bluetooth=True, allow_missing=not relay_only)
    flags = ["-fobjc-arc", "-framework", "Foundation", "-framework", "IOKit", "-framework", "IOUSBHost",
             "-framework", "CoreFoundation", BOARD / "qcom_macos_btusb_host.m", BOARD / "qcom_macos_btusb_hci.c",
             BOARD / "qcom_macos_btusb_intel.c", BOARD / "qcom_macos_bt_h4.c", firmware, ax210_bt]
    if relay_only:
        flags.extend(("-DQCOM_MACOS_H4_RELAY_ONLY=1", "-Wl,-dead_strip"))
        return diagnostic_program(work, RADIO_JOB, RADIO_PROGRAM, "qcom_macos_radio.m", flags)
    flags.extend(("-framework", "SystemConfiguration", "-framework", "OSLog", "-framework", "CoreWLAN",
                  "-framework", "IOBluetooth", "-lresolv"))
    flags.extend(BOARD / name for name in ("qcom_macos_btusb_peer.c", "qcom_macos_bt_system.m", "qcom_macos_bt_crash.m",
                                          "qcom_macos_radio_net.c", "qcom_macos_radio_cw.m", "qcom_macos_cw_log.m", "qcom_macos_bt_compat.c"))
    return diagnostic_service(work, RADIO_JOB, RADIO_PROGRAM, "qcom_macos_radio.m", flags)


def audio_hal(work, *, resident=False):
    bundle = work / Path(AUDIO_BUNDLE).name
    contents = bundle / "Contents"
    executable = contents / "MacOS" / AUDIO_INFO["CFBundleExecutable"]
    executable.parent.mkdir(parents=True)
    (contents / "Info.plist").write_bytes(plistlib.dumps(AUDIO_INFO))
    run("xcrun", "--sdk", "macosx", "clang", "-target", "arm64e-apple-macos27.0",
        "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-bundle", "-I", TOP / "board/package",
        "-framework", "CoreAudio", "-framework", "CoreFoundation", "-framework", "IOKit",
        *(["-DQCOM_MACOS_DISPLAY_AUDIO=1"] if resident else []),
        f"-Wl,-exported_symbol,_{AUDIO_FACTORY}", BOARD / "RadxaQ8BAudioPlugIn.c", "-o", executable)
    sign(bundle, "--identifier", AUDIO_INFO["CFBundleIdentifier"])
    return bundle, cdhash(executable)


def write_variants(work, graphics, hashes, gpu=0, *, radio=False, video=False):
    jobs = work / "jobs"
    jobs.mkdir()
    job = dict(Label="org.unixnu.QcomMacos.renderd", UserName="_windowserver", RunAtLoad=True,
               KeepAlive=True, ProcessType="Interactive", ThrottleInterval=5,
               ProgramArguments=[CONTENTS + "/Helpers/QcomMacosRender"])
    if gpu != 4:
        (jobs / "org.unixnu.QcomMacos.renderd.plist").write_bytes(plistlib.dumps(job))
    if not gpu:
        write_runtime(work, OUT, hashes, graphics)

    login = work / "login"
    shutil.copytree(jobs, login / "jobs")
    account_flags = ["-framework", "CoreFoundation", "-framework", "OpenDirectory"]
    account = diagnostic_service(login, ACCOUNT_JOB, ACCOUNT_PROGRAM,
                                 "qcom_macos_account_check.c", account_flags, user="nobody")
    if not gpu:
        write_runtime(login, OUT / "login", [*hashes, account], graphics)

    # Reuse the exact signed account helper and its unprivileged job. Each
    # addon receives a single directory per prefix, including the renderer.
    auth = work / "auth"
    shutil.copytree(login, auth)
    login_flags = ["-fobjc-arc", "-framework", "Foundation", "-framework", "OSLog",
                   "-framework", "OpenDirectory", "-I", TOP / "board/package"]
    loginlog = diagnostic_service(auth, LOGINLOG_JOB, LOGINLOG_PROGRAM, "qcom_macos_loginlog.m", login_flags)
    if gpu:
        metal_flags = ["-fobjc-arc", "-framework", "Foundation", "-framework", "CoreGraphics",
                       "-framework", "Metal", "-framework", "MetalPerformanceShaders"]
        if gpu == 4:
            metal_flags.extend(["-DQCOM_MACOS_NATIVE_SHADERS=1", "-DRADXA_Q8B_EXPECT_A690=1"])
        test = diagnostic_service(auth, METAL_TEST_JOB, METAL_TEST_PROGRAM, "qcom_macos_metal_test.m", metal_flags)
        base_hashes = [*hashes, account, loginlog, test]
        prefix = ""
        write_trial = write_runtime
        if video:
            flags = ["-framework", "CoreFoundation", "-framework", "CoreMedia",
                     "-framework", "CoreVideo", "-framework", "VideoToolbox", "-framework", "IOSurface"]
            base_hashes.append(diagnostic_service(auth, VIDEO_JOB, VIDEO_PROGRAM, "qcom_macos_video.c", flags))
            write_trial = write_video_variants
            write_trial(auth, GPU_OUTPUT[gpu] / "video", base_hashes, graphics)
            if not radio:
                return
            prefix = "video-"
        if radio:
            helper = radio_service(auth)
            base_hashes.append(helper)
            write_trial(auth, GPU_OUTPUT[gpu] / (prefix + "radio"), base_hashes, graphics)
            h4_dirs, h4_hashes = radio_h4_userland(auth)
            write_trial(auth, GPU_OUTPUT[gpu] / (prefix + "radio-h4"), [*base_hashes, *h4_hashes],
                        graphics, extra_dirs=h4_dirs)
            if not video:
                # Commissioning additionally starts the radio observation job.
                resident_radio = work / "resident-radio-h4"
                resident_radio.mkdir()
                res_helper = radio_service(resident_radio)
                write_runtime(resident_radio, GPU_OUTPUT[gpu] / "resident-radio-h4",
                              [*hashes, res_helper, *h4_hashes], graphics, extra_dirs=h4_dirs)
                for folder, name in (("jobs", LOGINLOG_JOB + ".plist"), ("helpers", Path(LOGINLOG_PROGRAM).name)):
                    shutil.copy2(auth / folder / name, resident_radio / folder / name)
                login_hashes = [*hashes, res_helper, *h4_hashes, loginlog]
                write_runtime(resident_radio, GPU_OUTPUT[gpu] / "commissioning-login",
                              login_hashes, graphics, extra_dirs=h4_dirs)
                bundle, audio_hash = audio_hal(work)
                # Manual only. Stage after the last non-audio variant has been written.
                load_hash = diagnostic_program(resident_radio, NVME_LOAD_ID, NVME_LOAD_PROGRAM,
                                               "qcom_macos_nvme_load.c", standard="c11")
                write_runtime(resident_radio, GPU_OUTPUT[gpu] / "commissioning-audio",
                              [*login_hashes, audio_hash, load_hash], graphics,
                              extra_dirs=[*h4_dirs, (AUDIO_BUNDLE, bundle)])
            return
        write_runtime(auth, GPU_OUTPUT[gpu] / "auth", base_hashes, graphics)
        if gpu == 4:
            flags = ["-fobjc-arc", "-framework", "AppKit", "-framework", "Foundation",
                     "-framework", "QuartzCore", "-framework", "CoreGraphics"]
            motion = diagnostic_service(auth, MOTION_JOB, MOTION_PROGRAM, "qcom_macos_motion.m", flags)
            write_runtime(auth, GPU_OUTPUT[gpu] / "motion", [*hashes, account, loginlog, test, motion], graphics)
        return
    write_runtime(auth, OUT / "auth", [*hashes, account, loginlog], graphics)

    activation = work / "activation"
    shutil.copytree(jobs, activation / "jobs")
    job["EnvironmentVariables"] = {"QCOM_MACOS_TRIAL_CACHE": "1"}
    (activation / "jobs/org.unixnu.QcomMacos.renderd.plist").write_bytes(plistlib.dumps(job))
    flags = ["-fobjc-arc", "-framework", "Foundation", "-I", TOP / "board/package",
             f'-DQCOM_MACOS_ACTIVATION_UUID="{IMAGE_UUID}"']
    probe = diagnostic_service(activation, BOOTLOG_JOB, BOOTLOG_PROGRAM, "qcom_macos_bootlog.m", flags)
    write_runtime(activation, OUT / "activation", [*hashes, probe], graphics)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--host-test", action="store_true")
    mode.add_argument("--gpu", type=int, choices=(3, 4), default=0)
    parser.add_argument("--radio", action="store_true", help="MT7925 on the native Q8B RAM profile")
    parser.add_argument("--network", action="store_true", help="Install the native network setup job")
    parser.add_argument("--bluetooth", action="store_true", help="Install the USB H4 relay and Bluetooth runtime")
    parser.add_argument("--display-audio", action="store_true", help="Install the HDMI and USB-C audio HAL")
    parser.add_argument("--video", action="store_true", help="Iris hardware codec trial on the native Q8B RAM profile")
    args = parser.parse_args()
    if args.display_audio and (args.host_test or args.radio or args.video or args.gpu == 3):
        parser.error("--display-audio requires a resident desktop runtime")
    if (args.network or args.bluetooth) and (args.gpu != 4 or args.radio or args.video):
        parser.error("The resident service bundle requires the native runtime")
    if args.radio and args.gpu != 4:
        parser.error("--radio requires --gpu 4")
    if args.video and args.gpu != 4:
        parser.error("--video requires --gpu 4")
    output = GPU_OUTPUT.get(args.gpu, OUT)
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as directory:
        package(Path(directory), args.host_test, args.gpu, radio=args.radio, video=args.video,
                network=args.network, bluetooth=args.bluetooth, display_audio=args.display_audio)
