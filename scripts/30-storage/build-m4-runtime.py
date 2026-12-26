#!/usr/bin/env python3
"""Stage a verified arm64e CPU-only Metal bundle alongside the Q8B mount helper."""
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
TOOLS = TOP / "third_party/UniXNU/scripts"
BASE = TOP / "build/m3b/runtime"
OUT = TOP / "build/m4/runtime"
TRANSPORT = TOP / "third_party/xnulinux/gpu"
BOARD = TOP / "board/runtime"
LAVAPIPE = TOP / "build/m4/mesa-q8b/src/gallium/targets/lavapipe/libvulkan_lvp.dylib"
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


def render_service(work, contents, host):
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
    else:
        cc += ["-target", "arm64e-apple-macos27.0"]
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


def host_test(work, dest):
    test = work / "test_carenderer"
    # The real 1080p readback exceeds a single 4 MiB stream, exercising both wrap and backpressure.
    source = work / "render1080.mm"
    cases = (TRANSPORT / "xnu-cpu-metal/test/test_carenderer.mm").read_text()
    if cases.count("const int W = 128, H = 128;") != 1:
        raise SystemExit("Unexpected CARenderer fixture dimensions")
    source.write_text(cases.replace("const int W = 128, H = 128;", "const int W = 1920, H = 1080;"))
    run("xcrun", "--sdk", "macosx", "clang++", "-arch", "arm64", "-std=c++17", "-O2", "-fobjc-arc",
        source, "-framework", "Metal",
        "-framework", "QuartzCore", "-framework", "Foundation", "-framework", "CoreGraphics", "-o", test)
    memory = work / "channel"
    with memory.open("xb") as f:
        f.truncate(8 << 20)
    env = dict(os.environ, Q8B_TEST_MEMORY=str(memory), LP_NUM_THREADS="3", MESA_SHADER_CACHE_DISABLE="true")
    worker = subprocess.Popen([dest / "Contents/Helpers/q8b-renderd"], env=env)
    try:
        subprocess.run([test, dest], check=True, env=env, timeout=90)
        if worker.poll() is not None:
            raise SystemExit("Local renderer stopped before the end of the render test")
    finally:
        if worker.poll() is None:
            worker.terminate()
        worker.wait(timeout=5)


def package(work, host):
    with tarfile.open(source()) as release:
        if any(not (item.isdir() or item.isfile()) or item.name.split("/")[0] != "XnuCpuMetal.bundle"
               for item in release):
            raise SystemExit("Unexpected Metal archive layout")
        release.extractall(work, filter="data")
    bundle = work / "XnuCpuMetal.bundle"
    run("codesign", "--verify", "--strict", "--deep", bundle)
    dest = work / "GPUBundles" / bundle.name
    # A native Q8B has no host Venus service. Keep the lavapipe driver only.
    contents = dest / "Contents"
    hashes = []
    for f in sorted((bundle / "Contents").rglob("*")):
        if not f.is_file() or "_CodeSignature" in f.parts or "virtio" in f.name:
            continue
        target = dest / f.relative_to(bundle)
        target.parent.mkdir(parents=True, exist_ok=True)
        if f.parent.name in ("Frameworks", "MacOS"):
            if f.name == LAVAPIPE.name:
                thin = LAVAPIPE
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
    hashes.extend(render_service(work, contents, host))
    sign(dest)
    run("codesign", "--verify", "--strict", "--deep", dest)
    hashes.append(cdhash(contents / "MacOS/XnuCpuMetal"))
    if len(set(hashes)) != 6:
        raise SystemExit("Incomplete Metal service or library set")
    if host:
        host_test(work, dest)
        return
    jobs = work / "jobs"
    jobs.mkdir()
    job = dict(Label="org.unixnu.q8b.renderd", UserName="_windowserver", RunAtLoad=True,
               KeepAlive=True, ProcessType="Interactive", ThrottleInterval=5,
               ProgramArguments=[CONTENTS + "/Helpers/q8b-renderd"])
    (jobs / "org.unixnu.q8b.renderd.plist").write_bytes(plistlib.dumps(job))
    addon = work / "kernel.macho.gpuaddon"
    trust = work / "kernel.macho.trustcache"
    run(sys.executable, TOOLS / "addon-add-dir.py", BASE / addon.name, addon,
        "GPUBundles", dest.parent, "Library/LaunchDaemons", jobs)
    if addon.stat().st_size > 64 * 1024**2:
        raise SystemExit("DarwinBoot addon exceeds 64 MiB")
    run(sys.executable, TOOLS / "trust-append-module.py", BASE / trust.name, trust, *hashes)
    shutil.copyfile(BASE / "original.trustcache", work / "original.trustcache")
    for path in (addon, trust, work / "original.trustcache"):
        print(f"{path.name} {path.stat().st_size} bytes {digest(path)}")
        path.replace(OUT / path.name)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host-test", action="store_true")
    args = parser.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=OUT) as directory:
        package(Path(directory), args.host_test)
