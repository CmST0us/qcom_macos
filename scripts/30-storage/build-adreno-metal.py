#!/usr/bin/env python3.12
# SPDX-License-Identifier: MIT
"""Build and host-test Q8B A690 Metal with Xcode 27, Python 3.12, rustup, LLVM and Ninja."""

import fcntl
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

TOP = Path(__file__).resolve().parents[2]
CACHE = Path(os.environ.get("Q8B_DL_DIR") or TOP / "dl").resolve() / "q8b-adreno/nativemetal"
BUILD = TOP / "build/adreno/nativemetal"
RUNTIME = TOP / "board/runtime"
DRIVERS = TOP / "third_party/UniXNU/drivers"
BUNDLE = "NativeAdrenoMetal.bundle"
GAOKUN = "2d7ca177a4ad913f3c732b3c84955aab419b8df6"
NATIVE = "6e484f522ef620d1fa93a58a32f3f27ea054b43e"
UNIXNU = "733ec93c4b6e41e9b08eef71c7062a9f4758418f"
MESA = "85fda3b36405bcaea8bffc64aa4f2651dc90770d"
RUST = "1.98.0"
GENERATOR_SEED = "1"
JOBS = "5"
EXPORTS = (
    "_OBJC_CLASS_$_NativeAdrenoMetalDevice",
    "_nm_air_compiler_create", "_nm_air_compiler_destroy", "_nm_air_compile", "_nm_air_shader_free",
    "_nm_v2_device_create", "_nm_v2_a690_ensure_event_scratch_va", "_nm_pm4_a690_set_event_scratch_va",
    "_nm_pm4_a740_emit_batch_inprocess", "_nm_pm4_a740_result_free",
)

# Only the A690 source transformations, host probe and IR3 patch are used.
GAOKUN_FILES = (
    "LICENSE", "tools/_lib/paths.py", "tools/_lib/nm_air_a690.py",
    "tools/_lib/build_pm4_a690.py", "tools/_lib/build_nm_a690_plugin.py",
    "gpu/pm4_a690/a690_compat.hpp", "gpu/nativemetal_a690_fill.inc",
    "gpu/native/nm-ubwc-store.patch", "patches/mesa-ir3-spill-oom.patch",
    "tests/nm_a690_e2e_host.cpp",
)
UNIXNU_FILES = (
    "LICENSE", "scripts/build-native-metal-plugin.py", "scripts/mesa_patch_identity.py",
    "scripts/rust-pac-rewrite.py", "scripts/requirements-adreno-compiler.txt",
    "scripts/data/adreno-compiler-inputs.json", "patches/mesa",
)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def run(*args, cwd=BUILD, log=None):
    if log is None:
        subprocess.run(args, check=True, cwd=cwd)
        return
    with (BUILD / log).open("w") as stream:
        result = subprocess.run(args, cwd=cwd, stdout=stream, stderr=subprocess.STDOUT)
    if result.returncode:
        lines = (BUILD / log).read_text(errors="replace").splitlines()
        raise SystemExit(f"{log} failed ({result.returncode})\n" + "\n".join(lines[-24:]))


def download(name, url, sha, *options):
    path = CACHE / name
    if not path.exists():
        print(f"Fetching {name}", flush=True)
        with tempfile.TemporaryDirectory(dir=CACHE) as temp:
            part = Path(temp) / "download"
            run("curl", "-q", "-fLsS", "--retry", "3", "--max-time", "600",
                *options, url, "-o", part)
            if digest(part) != sha:
                raise SystemExit(f"Invalid download digest for {name}")
            part.replace(path)
    if digest(path) != sha:
        raise SystemExit(f"Invalid cached digest for {name}")
    return path


def archive(repo, rev, sha):
    name = f"{repo.split('/')[-1]}-{rev}.tar.gz"
    return download(name, f"https://codeload.github.com/{repo}/tar.gz/{rev}", sha)


def unpack(path, dest, files=()):
    dest.mkdir(parents=True)
    root = path.name.removesuffix(".tar.gz")
    run("tar", "-xf", path, "--strip-components=1", "-C", dest,
        *(f"{root}/{name}" for name in files))


def apply(directory, patch):
    run("git", "apply", "--no-index", "--whitespace=nowarn", patch, cwd=directory)


def sources(work):
    gao = work / "gaokun"
    tools = work / "unixnu"
    unpack(archive("gaokun3/macos", GAOKUN,
                   "22c1d16304d341f6e9793c323536670edea99812d38a6b3a411c6ba3c5bd63db"),
           gao, GAOKUN_FILES)
    unpack(archive("UniXNU/NativeMetal", NATIVE,
                   "349b05583bbc0b559734a3cc6f1d7426ab89f7f95314bc380ada88fc818b6bb3"),
           work / "NativeMetal-latest")
    unpack(archive("UniXNU/UniXNU", UNIXNU,
                   "b25e7c4d4940841ffbecfaa391dde9acf02cc5f18dc7151d015765c474f797fd"),
           tools, UNIXNU_FILES)
    # One scalar SIMD lowering rule from the pinned Rust source. No Vulkan runtime.
    group = "crates/metal2vulkan/src/lower/simd/group.rs"
    source = download("group.rs", "https://raw.githubusercontent.com/UniXNU/metal2vulkan/"
                      f"0c9db4976504d3eba5898506098e7ec00b7418dc/{group}",
                      "e06d994d0390a9e1899ddcf121f5fd36086781e66138a70b40b8d3dd9fd06677")
    dest = work / "metal2vulkan-latest" / group
    dest.parent.mkdir(parents=True)
    shutil.copyfile(source, dest)
    # The validator reads only the A690 register protection table.
    catalog = download("a6xx_catalog.c", "https://api.github.com/repos/gaokun3/linux/contents/"
                       "drivers/gpu/drm/msm/adreno/a6xx_catalog.c?ref=fc0dc32e1664ed38a7dc94921d571edeb8f6db72",
                       "1365dfe690b1830fcaa98eea933b8a4408df1312594ac3d12b4673445a4de2dd",
                       "-H", "Accept: application/vnd.github.raw+json")
    for header, sha in (
        ("Adreno740/NativeAdrenoABI.h", "94c04889d1a1659311a8e0775e7a5ed8b2adfdcf590e7aff54f5da59c5df4584"),
        ("GopFramebuffer/NativeGOPWire.h", "6e28d74dbf9c4a3df7fcf497e308830b45a7e7fa5d316be13e8af35324d3d3ec"),
    ):
        if digest(DRIVERS / header) != sha:
            raise SystemExit(f"Unexpected local wire header: {header}")
        dest = tools / "drivers" / header
        dest.parent.mkdir(parents=True)
        shutil.copyfile(DRIVERS / header, dest)
    return gao, tools, catalog


def environment():
    for path in (CACHE, BUILD / "tmp"):
        path.mkdir(parents=True, exist_ok=True)
    for key in list(os.environ):
        if key.startswith(("NM_", "NATIVE_METAL_", "IR3_", "FD_MESA_", "NIR_", "MESA_", "TU_")):
            del os.environ[key]
    os.environ.update(
        RUSTUP_HOME=str(CACHE / "rustup"), RUSTUP_TOOLCHAIN=RUST, UNIXNU_RUST_TOOLCHAIN=RUST,
        CARGO_ENCODED_RUSTFLAGS=f"--remap-path-prefix={TOP}=.", RUSTC_WRAPPER="",
        CARGO_HOME=str(CACHE / "cargo"), CARGO_BUILD_JOBS=JOBS, CARGO_INCREMENTAL="0",
        TMPDIR=str(BUILD / "tmp"), PIP_CACHE_DIR=str(CACHE / "pip"),
        CLANG_MODULE_CACHE_PATH=str(BUILD / "modules"), XDG_CACHE_HOME=str(BUILD / "cache"),
        GIT_CEILING_DIRECTORIES=str(BUILD), PYTHONDONTWRITEBYTECODE="1", ZERO_AR_DATE="1",
        CC="clang", CXX="clang++", CFLAGS="", CXXFLAGS="", CPPFLAGS="", LDFLAGS="",
    )
    sys.dont_write_bytecode = True
    if not (CACHE / "rustup/toolchains" / f"{RUST}-aarch64-apple-darwin/lib/rustlib/src/rust/library").is_dir():
        run("rustup", "toolchain", "install", RUST, "--profile", "minimal",
            "--component", "rust-src", "--no-self-update")


def compiler_tools(tools):
    bison = download("bison-3.8.2.tar.xz", "https://ftp.gnu.org/gnu/bison/bison-3.8.2.tar.xz",
                     "9bba0214ccf7f1079c5d59210045227bcf619519840ebfa80cd3849cff5a5bf2")
    prefix = BUILD / "host"
    if not (prefix / "bison.ready").is_file():
        print("Building local Bison 3.8.2", flush=True)
        with tempfile.TemporaryDirectory(dir=BUILD) as temp:
            src = Path(temp) / "bison"
            unpack(bison, src)
            run("./configure", f"--prefix={prefix}", "--disable-nls", cwd=src, log="bison-configure.log")
            run("make", "-j", JOBS, cwd=src, log="bison.log")
            run("make", "install", cwd=src, log="bison-install.log")
        (prefix / "bison.ready").touch()
    venv = BUILD / "venv"
    requirements = tools / "scripts/requirements-adreno-compiler.txt"
    stamp = venv / "requirements.sha256"
    if not stamp.is_file() or stamp.read_text() != digest(requirements):
        run(sys.executable, "-m", "venv", venv)
        run(venv / "bin/python", "-m", "pip", "install", "--disable-pip-version-check",
            "-r", requirements, log="python-deps.log")
        stamp.write_text(digest(requirements))
    os.environ["PATH"] = os.pathsep.join([str(prefix / "bin"), str(venv / "bin"), os.environ["PATH"]])


def load_module(path):
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def build_mesa(gao, tools, plugin):
    # Build just the Mesa compiler libraries needed by AIR and PM4.
    tar = archive("chaotic-cx/mesa-mirror", MESA,
                  "44457ab703f3141ca699095f2f4e0c6e4259f86b005d2ade0b41b14b8e751b0f")
    pins = json.loads((tools / "scripts/data/adreno-compiler-inputs.json").read_text())
    if pins["mesa"]["commit"] != MESA or plugin.EXPECTED_MESA_COMMIT != MESA:
        raise SystemExit("Compiler source pin mismatch")
    patches = [tools / p for p in pins["patches"]] + [gao / "patches/mesa-ir3-spill-oom.patch"]
    sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    flags = ["-target", "arm64e-apple-macos27.0", "-isysroot", sdk, "-fstack-protector-strong",
             f"-ffile-prefix-map={TOP}=."]
    cross = BUILD / "mesa.cross"
    contents = (
        "[binaries]\nc = 'clang'\ncpp = 'clang++'\nobjc = 'clang'\nar = 'ar'\nstrip = 'strip'\n"
        "pkg-config = 'false'\n[host_machine]\nsystem = 'darwin'\ncpu_family = 'aarch64'\n"
        "cpu = 'arm64'\nendian = 'little'\n[properties]\nneeds_exe_wrapper = true\n"
        "[built-in options]\n" + "".join(f"{lang}_{kind} = {flags!r}\n"
                                         for lang in ("c", "cpp", "objc") for kind in ("args", "link_args")))
    if not cross.exists() or cross.read_text() != contents:
        cross.write_text(contents)
    options = [
        "-Dgallium-drivers=", "-Dvulkan-drivers=freedreno", "-Dfreedreno-kmds=darwin",
        f"-Dtu-darwin-abi-dir={DRIVERS / 'Adreno740'}", "-Dplatforms=macos", "-Dglx=disabled",
        "-Degl=disabled", "-Dgbm=disabled", "-Dopengl=false", "-Dgles1=disabled", "-Dgles2=disabled",
        "-Dllvm=disabled", "-Dshared-glapi=disabled", "-Dxmlconfig=disabled", "-Dshader-cache=enabled",
        "-Dtools=", "-Dbuild-tests=false", "-Dvideo-codecs=", "-Dvulkan-layers=", "-Dlibunwind=disabled",
        "-Dlmsensors=disabled", "-Dvalgrind=disabled", "-Dexpat=disabled", "-Dzstd=disabled",
        "-Dbuildtype=release", "-Db_ndebug=true",
    ]
    inputs = [MESA, GENERATOR_SEED, sys.version_info[:3], digest(cross), options, *map(digest, patches)]
    key = hashlib.sha256(json.dumps(inputs).encode()).hexdigest()
    root = BUILD / f"mesa-{key[:16]}"
    src, out = root / "src", root / "build"
    if not (root / "configured").exists():
        if root.exists():
            shutil.rmtree(root)
        print("Preparing arm64e Mesa compiler archives", flush=True)
        unpack(tar, src)
        for patch in patches:
            apply(src, patch)
        (src / ".q8b-revision").write_text(MESA)
        run("meson", "setup", out, src, "--wrap-mode=nodownload", "--cross-file", cross,
            *options, log="mesa-configure.log")
        (root / "configured").touch()
    run("ninja", "-C", out, "-j", JOBS, *plugin.MESA_COMPILER_ARCHIVES, log="mesa.log")
    return src, out


def q8b_inputs(src):
    """Drop other platforms' transport, GL broker and compositor hooks before applying Q8B code."""
    backend = src / "rust/backend-xnu-adreno/src"
    transport = backend / "transport.rs"
    frontend = src / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
    ffi = src / "rust/native-metal-v2-ffi/src/lib.rs"
    # Keep the Rust trait, common types and mock. The patch supplies the entire IOKit module.
    exclusions = {
        transport: [
            ("pub const NATIVE_ADRENO_PROBE_METHOD", "pub trait XnuAdrenoTransport"),
            ("pub mod iokit {", "// Deterministic In-Memory Mock Transport"),
        ],
        frontend: [
            ("// WindowServer CoreAnimation pacing hooks", "static std::atomic<bool> gNmWsFinishHooked"),
            ("__attribute__((constructor)) static void nm_v2_init_ca_pacing_from_bootargs",
             "#if TARGET_OS_OSX\nstatic inline uint64_t nm_v2_physical_memory_bytes"),
            ("// OpenGL-over-Metal (AppleMetalOpenGLRenderer)", "static inline NMV2DeviceState *nm_v2_state(id device) {"),
        ],
    }
    for path, blocks in exclusions.items():
        text = path.read_text()
        for start, end in blocks:
            if text.count(start) != 1 or text.count(end) != 1:
                raise SystemExit(f"Unexpected platform source in {path.name}: {start}")
            first = text.index(start)
            text = text[:first] + text[text.index(end, first):]
        path.write_text(text)
    # Retain the upstream locked and unlocked paths with a single io_connect_t.
    for path in (transport, backend / "lib.rs", ffi):
        text = path.read_text().replace("call_tunnel", "call_struct")
        text = text.replace("_tunnel_raw", "_raw").replace("macOS Tunnel mode", "macOS")
        text = text.replace("macOS tunnel", "macOS IOKit").replace("unlocked tunnel", "unlocked IOKit")
        text = text.replace("_free_tunnel", "_free_connection").replace("unlocked_tunnel", "unlocked_connection")
        text = text.replace("tunnel_handle", "connection")
        path.write_text(text)


def stage(work, gao, tools):
    os.environ["GK3_UPSTREAM_DIR"] = str(work)
    patches = {name: RUNTIME / f"q8b-nativemetal-{name}.patch"
               for name in ("abi", "sysmem", "build", "probe")}
    apply(tools, patches["build"])
    apply(gao, patches["probe"])
    upstream = load_module(gao / "tools/_lib/build_nm_a690_plugin.py")
    if upstream.PINS["NativeMetal-latest"] != NATIVE or upstream.PINS["UniXNU-latest"] != UNIXNU:
        raise SystemExit("Gaokun3 input pin mismatch")
    src, _ = upstream.stage_full_a690_tree(work)
    q8b_inputs(src)
    apply(src, patches["abi"])
    apply(src, patches["sysmem"])
    inputs = [Path(__file__), *patches.values()]
    rev = hashlib.sha256("".join(map(digest, inputs)).encode()).hexdigest()
    (src / ".driver-rev").write_text(f"{NATIVE}+{GAOKUN}+{UNIXNU}+q8b.{rev}\n")
    return upstream.pm4_a690, src


def check_io(src):
    transport = (src / "rust/backend-xnu-adreno/src/transport.rs").read_text()
    frontend = (src / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm").read_text()
    if re.search(r"mailbox|tunnel|discover_selector|0xc0de|0x4148", transport, re.I):
        raise SystemExit("Non-ABI transport in Q8B sources")
    if re.search(r"IOServiceOpen|IOConnectCall|NATIVE_ADRENO_METAL_FORCE_PUBLISH", frontend):
        raise SystemExit("Unexpected alternate GPU path in Objective-C frontend")
    run("cargo", "test", "--locked", "--offline", "--manifest-path", src / "Cargo.toml",
        "--target-dir", BUILD / "host-tests", "-p", "backend-xnu-adreno", "-p", "metal-plan", "--lib",
        "--", "q8b_", "xnu_backend_owned_coherent_vs_iosurface_host_import_cache_contract",
        "mid_call_error_cleanup_leaks_zero_bos_tokens_or_iova", "xnu_backend_method19_submit_manifest",
        log="transport.log")


def check_bundle(candidate, src, gao, pm4):
    bundle = candidate / BUNDLE
    exe = bundle / "Contents/MacOS/NativeAdrenoMetal"
    receipt = json.loads((candidate / "bundle-receipt.json").read_text())
    if digest(exe) != receipt["signed_executable_sha256"]:
        raise SystemExit("Signature receipt mismatch")
    if str(TOP).encode() in exe.read_bytes():
        raise SystemExit("Build path embedded in executable")
    run("codesign", "--verify", "--strict", "--deep", bundle)
    if subprocess.check_output(["codesign", "-d", "--entitlements", "-", bundle]):
        raise SystemExit("Q8B Metal bundle must have no entitlements")
    run("xcrun", "lipo", exe, "-verify_arch", "arm64e")
    exports = subprocess.check_output(["xcrun", "nm", "-gU", exe], text=True).splitlines()
    if {line.split()[-1] for line in exports if line.strip()} != set(EXPORTS):
        raise SystemExit("Unexpected exports from Q8B Metal bundle")
    imports = subprocess.check_output(["xcrun", "nm", "-u", exe], text=True).split()
    gpu_io = {s for s in imports if s.startswith(("_IOService", "_IOConnect"))}
    if gpu_io != {"_IOServiceOpen", "_IOServiceClose", "_IOConnectCallStructMethod",
                  "_IOConnectMapMemory64", "_IOConnectUnmapMemory64"}:
        raise SystemExit(f"Unexpected IOKit imports: {sorted(gpu_io)}")
    air = src / "cpp/air-to-nir"
    probe = BUILD / "probe"
    run("xcrun", "clang++", "-std=c++20", "-arch", "arm64e", "-O2", "-Wall", "-Wextra",
        "-Werror", "-DNM_DLOPEN_PROBE=1", "-I", src / "schema/include", "-I", DRIVERS / "Adreno740",
        "-I", src / "cpp/pm4-a740/include", "-I", air / "include", "-I", air / "tests",
        "-I", src / "objc/NativeAdrenoMetalV2", gao / "tests/nm_a690_e2e_host.cpp",
        air / "src/mtlb_parser.cpp", "-framework", "Foundation", "-lobjc", "-o", probe,
        log="probe-build.log")
    ibs = candidate / "ibs"
    ibs.mkdir()
    run(probe, "--dlopen", exe, ibs)
    pm4.validate_ibs(ibs)
    return receipt


def publish(candidate):
    dest = BUILD / BUNDLE
    if dest.exists():
        dest.rename(candidate / "previous")
    try:
        (candidate / BUNDLE).rename(dest)
        (candidate / "bundle-receipt.json").replace(BUILD / "bundle-receipt.json")
    except BaseException:
        if dest.exists():
            dest.rename(candidate / BUNDLE)
        if (candidate / "previous").exists():
            (candidate / "previous").rename(dest)
        raise


def main():
    BUILD.mkdir(parents=True, exist_ok=True)
    with (BUILD / "build.lock").open("a") as lock, tempfile.TemporaryDirectory(dir=BUILD) as temp:
        fcntl.flock(lock, fcntl.LOCK_EX)
        os.chdir(BUILD)
        environment()
        work = BUILD / "stage"
        if work.exists():
            shutil.rmtree(work)
        gao, tools, catalog = sources(work)
        compiler_tools(tools)
        pm4, src = stage(work, gao, tools)
        check_io(src)
        plugin = load_module(tools / "scripts/build-native-metal-plugin.py")
        mesa, archives = build_mesa(gao, tools, plugin)
        pm4.MESA_XML_DIR = mesa / "src/freedreno/registers/adreno"
        pm4.LINUX_CATALOG = catalog
        link = BUILD / "link"
        link.mkdir(exist_ok=True)
        # ar updates existing archives in place and otherwise retains obsolete members.
        for name in ("libpm4_a740.a", "libcompiler_shim.a", "libair_to_nir.a"):
            (link / name).unlink(missing_ok=True)
        (link / "exports.txt").write_text("\n".join(EXPORTS) + "\n")
        candidate = Path(temp)
        plugin.build_bundle(src, candidate / BUNDLE, archives, mesa, "native-metal-v2-ffi",
                            link, False, no_seed_cache=True, pagesize=16384, target="macos27")
        receipt = check_bundle(candidate, src, gao, pm4)
        publish(candidate)
        print(f"PASS {BUNDLE} CDHash={receipt['cdhash']} SHA256={receipt['signed_executable_sha256']}")


if __name__ == "__main__":
    # Mesa's ISA and register generators iterate Python sets. Fix their order for
    # this process and its children before importing any of the pinned generators.
    if os.environ.get("PYTHONHASHSEED") != GENERATOR_SEED:
        os.execve(sys.executable, [sys.executable, "-B", *sys.argv],
                  dict(os.environ, PYTHONHASHSEED=GENERATOR_SEED))
    main()
