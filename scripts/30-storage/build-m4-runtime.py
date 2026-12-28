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
from m4_activation import IMAGE_UUID  # noqa: E402
from m4_standalone import (ACCOUNT_JOB, ACCOUNT_PROGRAM, BOOTLOG_JOB, BOOTLOG_PROGRAM,  # noqa: E402
                           LOGINLOG_JOB, LOGINLOG_PROGRAM, METAL_TEST_JOB, METAL_TEST_PROGRAM,
                           MOTION_JOB, MOTION_PROGRAM, NATIVE_PUBLISH)

TOOLS = TOP / "third_party/UniXNU/scripts"
BASE = TOP / "build/m3b/runtime"
OUT = TOP / "build/m4/runtime"
TRANSPORT = TOP / "third_party/xnulinux/gpu"
BOARD = TOP / "board/runtime"
LAVAPIPE = TOP / "build/m4/mesa-q8b/src/gallium/targets/lavapipe/libvulkan_lvp.dylib"
TURNIP = TOP / "build/m5/turnip/libvulkan_freedreno.dylib"
NATIVE = TOP / "build/m5/nativemetal/NativeAdrenoMetal.bundle"
GPU_OUTPUT = {3: TOP / "build/m5/turnip-runtime", 4: TOP / "build/m5/native-runtime"}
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
    cache = Path(os.environ.get("Q8B_DL_DIR") or TOP / "dl") / "q8b-m4"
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
    run("patch", "-s", "-F", "0", "-d", src, "-p1", "-i", BOARD / "q8b-render.patch")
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
        cc += ["-arch", "arm64e", "-DQ8B_RENDER_HOST_TEST=1", f'-DQ8B_RENDER_CONTENTS="{contents}"']
        queue_test = work / "test_render_queue"
        run(*cc, TOP / "board/scripts/test_q8b_render_queue.c", "-o", queue_test)
        run(queue_test)
    else:
        cc += ["-target", "arm64e-apple-macos27.0"]
    if gpu == 3:
        cc += ["-DQ8B_TURNIP=1"]
    run(*cc, "-dynamiclib", src / "client.c", "-install_name", "@rpath/" + bridge.name, "-o", bridge)
    sign(bridge)
    worker = contents / "Helpers/q8b-renderd"
    worker.parent.mkdir()
    run(*cc, BOARD / "q8b_renderd.c", "-L", frameworks, "-lxnu_renderer",
        "-Wl,-headerpad_max_install_names", "-o", worker)
    # launchd workers with restricted path expansion require a fixed, signed library path.
    install_dir = str(contents) if host else CONTENTS
    installed = install_dir + "/Frameworks/" + backend.name
    run("xcrun", "install_name_tool", "-change", "@rpath/" + backend.name, installed, worker)
    links = subprocess.check_output(["xcrun", "otool", "-L", worker], text=True)
    if installed not in links or any(word in links for word in ("@rpath/", "@executable_path/", "@loader_path/")):
        raise SystemExit("Unexpected runtime library search path in q8b-renderd")
    entitlements = {"com.apple.security.cs.allow-jit": True}
    policy = work / "renderer.plist"
    policy.write_bytes(plistlib.dumps(entitlements))
    sign(worker, "--identifier", "org.unixnu.q8b.renderd", "--entitlements", policy)
    signed = subprocess.check_output(["codesign", "-d", "--entitlements", ":-", worker], stderr=subprocess.DEVNULL)
    if plistlib.loads(signed) != entitlements:
        raise SystemExit("Unexpected renderer entitlements")
    return [cdhash(path) for path in (backend, bridge, worker)]


def run_renderer_test(work, dest, test, *args, cache=None):
    # Each pair of processes starts with fresh ring cursors.
    memory = work / "channel"
    with memory.open("wb") as f:
        f.truncate(8 << 20)
    env = dict(os.environ, Q8B_TEST_MEMORY=str(memory), LP_NUM_THREADS="3", MESA_SHADER_CACHE_DISABLE="true")
    env.pop("MESA_SHADER_CACHE_DIR", None)
    if cache:
        env.update(MESA_SHADER_CACHE_DISABLE="false", MESA_SHADER_CACHE_DIR=str(cache),
                   MESA_SHADER_CACHE_MAX_SIZE="64M", XNU_CPU_METAL_CACHE_MAX_MB="32")
    worker = subprocess.Popen([dest / "Contents/Helpers/q8b-renderd"], env=env)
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
    run(*cc, TOP / "board/scripts/test_q8b_mps.mm", "-Wall", "-Wextra", "-Werror",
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


def diagnostic_service(work, label, program, source, flags, *, user=None):
    tools = work / "helpers"
    jobs = work / ("agents" if label == MOTION_JOB else "jobs")
    jobs.mkdir(exist_ok=True)
    tools.mkdir(exist_ok=True)
    probe = tools / Path(program).name
    run("xcrun", "--sdk", "macosx", "clang", "-target", "arm64e-apple-macos27.0",
        "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", *flags, BOARD / source, "-o", probe)
    sign(probe, "--identifier", label)
    job = dict(Label=label, ProgramArguments=["/" + program], RunAtLoad=True,
               ProcessType="Background", LaunchOnlyOnce=True)
    if user:
        job["UserName"] = user
    if label == MOTION_JOB:
        job["ProgramArguments"].append("--ram-motion")
        job.update(ProcessType="Interactive", LimitLoadToSessionType="Aqua")
    (jobs / f"{label}.plist").write_bytes(plistlib.dumps(job))
    return cdhash(probe)


def write_runtime(work, out, hashes, graphics):
    if len(hashes) != len(set(hashes)):
        raise SystemExit("Duplicate runtime CDHash")
    directories = ["GPUBundles", graphics]
    if (work / "jobs").is_dir():
        directories.extend(["Library/LaunchDaemons", work / "jobs"])
    if (work / "agents").is_dir():
        directories.extend(["Library/LaunchAgents", work / "agents"])
    if (work / "helpers").is_dir():
        directories.extend(["Library/PrivilegedHelperTools", work / "helpers"])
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


def package(work, host, gpu=0):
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
        # Publish a resident runtime containing only the mount utility and
        # signed native bundle. Trial observers are added to auth separately.
        write_runtime(work, GPU_OUTPUT[gpu], hashes, dest.parent)
        write_variants(work, dest.parent, hashes, gpu)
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


def write_variants(work, graphics, hashes, gpu=0):
    jobs = work / "jobs"
    jobs.mkdir()
    job = dict(Label="org.unixnu.q8b.renderd", UserName="_windowserver", RunAtLoad=True,
               KeepAlive=True, ProcessType="Interactive", ThrottleInterval=5,
               ProgramArguments=[CONTENTS + "/Helpers/q8b-renderd"])
    if gpu != 4:
        (jobs / "org.unixnu.q8b.renderd.plist").write_bytes(plistlib.dumps(job))
    if not gpu:
        write_runtime(work, OUT, hashes, graphics)

    login = work / "login"
    shutil.copytree(jobs, login / "jobs")
    account_flags = ["-framework", "CoreFoundation", "-framework", "OpenDirectory"]
    account = diagnostic_service(login, ACCOUNT_JOB, ACCOUNT_PROGRAM,
                                 "q8b_account_check.c", account_flags, user="nobody")
    if not gpu:
        write_runtime(login, OUT / "login", [*hashes, account], graphics)

    # Reuse the exact signed account helper and its unprivileged job. Each
    # addon receives a single directory per prefix, including the renderer.
    auth = work / "auth"
    shutil.copytree(login, auth)
    login_flags = ["-fobjc-arc", "-framework", "Foundation", "-framework", "OSLog", "-I", TOP / "board/package"]
    loginlog = diagnostic_service(auth, LOGINLOG_JOB, LOGINLOG_PROGRAM, "q8b_loginlog.m", login_flags)
    if gpu:
        metal_flags = ["-fobjc-arc", "-framework", "Foundation", "-framework", "CoreGraphics",
                       "-framework", "Metal", "-framework", "MetalPerformanceShaders"]
        if gpu == 4:
            metal_flags.extend(["-DQ8B_NATIVE_SHADERS=1", "-DQ8B_EXPECT_A690=1"])
        test = diagnostic_service(auth, METAL_TEST_JOB, METAL_TEST_PROGRAM, "q8b_metal_test.m", metal_flags)
        write_runtime(auth, GPU_OUTPUT[gpu] / "auth", [*hashes, account, loginlog, test], graphics)
        if gpu == 4:
            flags = ["-fobjc-arc", "-framework", "AppKit", "-framework", "Foundation",
                     "-framework", "QuartzCore", "-framework", "CoreGraphics"]
            motion = diagnostic_service(auth, MOTION_JOB, MOTION_PROGRAM, "q8b_motion.m", flags)
            write_runtime(auth, GPU_OUTPUT[gpu] / "motion", [*hashes, account, loginlog, test, motion], graphics)
        return
    write_runtime(auth, OUT / "auth", [*hashes, account, loginlog], graphics)

    activation = work / "activation"
    shutil.copytree(jobs, activation / "jobs")
    job["EnvironmentVariables"] = {"Q8B_TRIAL_CACHE": "1"}
    (activation / "jobs/org.unixnu.q8b.renderd.plist").write_bytes(plistlib.dumps(job))
    flags = ["-fobjc-arc", "-framework", "Foundation", "-I", TOP / "board/package",
             f'-DQ8B_ACTIVATION_UUID="{IMAGE_UUID}"']
    probe = diagnostic_service(activation, BOOTLOG_JOB, BOOTLOG_PROGRAM, "q8b_bootlog.m", flags)
    write_runtime(activation, OUT / "activation", [*hashes, probe], graphics)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--host-test", action="store_true")
    mode.add_argument("--gpu", type=int, choices=(3, 4), default=0)
    args = parser.parse_args()
    output = GPU_OUTPUT.get(args.gpu, OUT)
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as directory:
        package(Path(directory), args.host_test, args.gpu)
