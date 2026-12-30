"""Cross-build the Q8B Vulkan ICD from UniXNU's pinned Mesa and Darwin KMD."""
import fcntl
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

TOP = Path(__file__).resolve().parents[2]
UPSTREAM = TOP / "third_party/UniXNU"
ABI = UPSTREAM / "drivers/Adreno740/NativeAdrenoABI.h"
PINS = UPSTREAM / "scripts/data/adreno-compiler-inputs.json"
REQUIREMENTS = UPSTREAM / "scripts/requirements-adreno-compiler.txt"
BOARD_PATCH = TOP / "board/runtime/q8b-turnip-darwin.patch"
WORK = TOP / "build/adreno/turnip"
CACHE = Path(os.environ.get("Q8B_DL_DIR") or TOP / "dl") / "q8b-adreno/turnip"
LIBRARY = "libvulkan_freedreno.dylib"
TARGET = "arm64e-apple-macos27.0"
JOBS = int(os.environ.get("Q8B_BUILD_JOBS") or 4)

# The mirror's archive reproduces UniXNU's tree b72ff1eb after Git EOL normalization.
MESA_REV = "85fda3b36405bcaea8bffc64aa4f2651dc90770d"
MESA_SHA256 = "44457ab703f3141ca699095f2f4e0c6e4259f86b005d2ade0b41b14b8e751b0f"
PATCH_SERIES_SHA256 = "2b36d66f8e7cfae4be07eb264c26cfcd55f498846ff5feb8b8c42748a7807c0d"


def output(*args):
    return subprocess.check_output(args, text=True).strip()


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def fetch(filename, url, expected):
    archive = CACHE / filename
    if archive.is_file() and digest(archive) == expected:
        return archive
    with tempfile.TemporaryDirectory(dir=CACHE) as tmp:
        download = Path(tmp) / filename
        subprocess.run(["curl", "-q", "-fLsS", "--retry", "3", "--connect-timeout", "15",
                        "--max-time", "300", url, "-o", download], check=True)
        if digest(download) != expected:
            raise SystemExit(f"SHA-256 mismatch for {filename}")
        download.replace(archive)
    return archive


def logged(log, *args, cwd=TOP):
    with (WORK / log).open("a") as stream:
        result = subprocess.run(args, cwd=cwd, stdout=stream, stderr=subprocess.STDOUT)
    if result.returncode:
        tail = (WORK / log).read_text(errors="replace").splitlines()[-20:]
        raise SystemExit(f"Turnip build failed. See build/adreno/turnip/{log}\n" + "\n".join(tail))


def prepare_tools(stage, bison):
    # The Xcode yacc (Bison 2.3) cannot generate the IR3 parser.
    prefix = WORK / "host"
    marker = prefix / ".bison-sha256"
    if (not marker.is_file() or marker.read_text() != bison["sha256"]
            or not (prefix / "bin/bison").is_file()):
        print(f"[turnip] Building host Bison {bison['version']}", flush=True)
        archive = fetch(f'bison-{bison["version"]}.tar.xz', bison["url"], bison["sha256"])
        source = stage / "bison"
        source.mkdir()
        subprocess.run(["tar", "-xf", archive, "-C", source, "--strip-components=1"], check=True)
        logged("tools.log", "./configure", f"--prefix={prefix}", "--disable-nls",
               "--disable-dependency-tracking", cwd=source)
        logged("tools.log", "make", f"-j{JOBS}", cwd=source)
        logged("tools.log", "make", "install", cwd=source)
        marker.write_text(bison["sha256"])

    venv = WORK / "venv"
    if not (venv / "bin/python3").is_file():
        subprocess.run([sys.executable, "-m", "venv", venv], check=True)
    logged("tools.log", venv / "bin/python3", "-m", "pip", "install", "--disable-pip-version-check",
           "--only-binary=:all:", "--cache-dir", CACHE / "pip", "-r", REQUIREMENTS)
    os.environ["PATH"] = os.pathsep.join((str(prefix / "bin"), str(venv / "bin"), os.environ["PATH"]))


def cross_file(stage):
    cross = stage / "macos.cross"
    flags = ["-target", TARGET, "-isysroot", os.environ["SDKROOT"], "-fstack-protector-strong"]
    tools = {"c": "clang", "cpp": "clang++", "objc": "clang", "objcpp": "clang++", "ar": "ar", "strip": "strip"}
    with cross.open("w") as file:
        print("[binaries]", file=file)
        for name, tool in tools.items():
            program = output("xcrun", "--sdk", "macosx", "--find", tool)
            print(f"{name} = {program!r}", file=file)
        # Host pkg-config packages are arm64 and cannot be linked into an arm64e ICD.
        print("""pkg-config = 'false'
[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'arm64e'
endian = 'little'
[properties]
needs_exe_wrapper = true
[built-in options]""", file=file)
        for lang in ("c", "cpp", "objc", "objcpp"):
            print(f"{lang}_args = {flags!r}", file=file)
            print(f"{lang}_link_args = {flags!r}", file=file)
    return cross


def build(stage, patches, source_id):
    source = stage / "mesa"
    source.mkdir()
    archive = fetch(f"mesa-{MESA_REV}.tar.gz",
                    f"https://codeload.github.com/chaotic-cx/mesa-mirror/tar.gz/{MESA_REV}", MESA_SHA256)
    subprocess.run(["tar", "-xf", archive, "-C", source, "--strip-components=1"], check=True)
    print(f"[turnip] Applying {len(patches)} patches", flush=True)
    for patch in patches:
        subprocess.run(["git", "--no-optional-locks", "apply", "--whitespace=nowarn",
                        f"--directory={source.relative_to(TOP)}", patch], check=True)

    # The render worker owns offscreen Vulkan images. Keep presentation in the Metal client.
    obj = stage / "obj"
    logged("configure.log", "meson", "setup", obj, source, "--cross-file", cross_file(stage),
           "--wrap-mode=nofallback", "-Dbuildtype=release", "-Db_ndebug=true",
           "-Dplatforms=", "-Dgallium-drivers=", "-Dvulkan-drivers=freedreno",
           "-Dfreedreno-kmds=darwin", f"-Dtu-darwin-abi-dir={ABI.parent}",
           f"-Dtu-builtin-source-id={source_id}", f"-Dtu-build-id={source_id[:40]}",
           "-Dllvm=disabled", "-Dglx=disabled", "-Degl=disabled", "-Dgbm=disabled",
           "-Dopengl=false", "-Dgles1=disabled", "-Dgles2=disabled", "-Dshared-glapi=disabled",
           "-Dxmlconfig=disabled", "-Dshader-cache=enabled", "-Dspirv-tools=disabled",
           "-Dtools=", "-Dbuild-tests=false", "-Dvideo-codecs=", "-Dvulkan-layers=",
           "-Dlibunwind=disabled", "-Dlmsensors=disabled", "-Dvalgrind=disabled",
           "-Dexpat=disabled", "-Dzstd=disabled")
    target = Path("src/freedreno/vulkan") / LIBRARY
    print(f"[turnip] Building {target} (build/adreno/turnip/compile.log)", flush=True)
    logged("compile.log", "ninja", "-C", obj, f"-j{JOBS}", target)
    return obj / target


def verify(library):
    if output("xcrun", "lipo", "-archs", library) != "arm64e":
        raise SystemExit("Expected a thin arm64e ICD")
    version = {line.strip() for line in output("xcrun", "vtool", "-show-build", library).splitlines()}
    if not {"platform MACOS", "minos 27.0"}.issubset(version):
        raise SystemExit(f"Expected a {TARGET} ICD")
    symbols = set(output("xcrun", "nm", "-gUj", library).splitlines())
    missing = {"_vk_icdGetInstanceProcAddr", "_vk_icdGetPhysicalDeviceProcAddr",
               "_vk_icdNegotiateLoaderICDInterfaceVersion"} - symbols
    if missing:
        raise SystemExit(f"Missing ICD entry points: {sorted(missing)}")
    # Mesa uses dynamic_lookup for weak optional Vulkan dispatch entries.
    imports = output("xcrun", "nm", "-mu", library).splitlines()
    for line in imports:
        if "dynamically looked up" in line and "weak external" not in line:
            raise SystemExit(f"Unresolved Turnip dependency: {line}")
    required = {"_IOServiceOpen", "_IOConnectCallStructMethod", "_IOConnectMapMemory64"}
    if not required.issubset(output("xcrun", "nm", "-uj", library).splitlines()):
        raise SystemExit("Missing NativeAdreno IOKit transport")
    links = output("xcrun", "otool", "-L", library).splitlines()[1:]
    names = [line.strip().split(" (compatibility version")[0] for line in links]
    if not names or names[0] != "@rpath/" + LIBRARY:
        raise SystemExit("Unexpected Turnip install name")
    for name in names[1:]:
        path = Path(name)
        system_library = path.parts[1:3] == ("usr", "lib")
        framework = path.parts[1:4] == ("System", "Library", "Frameworks")
        if not path.is_absolute() or not (system_library or framework):
            raise SystemExit(f"Unexpected Turnip dependency: {name}")
    if not any(name.endswith("/IOKit") for name in names) or b"FD690\0" not in library.read_bytes():
        raise SystemExit("Missing Darwin IOKit dependency or FD690 device data")


def main():
    if JOBS < 1:
        raise SystemExit("Q8B_BUILD_JOBS must be positive")
    pins = json.loads(PINS.read_bytes())
    patches = [UPSTREAM / path for path in pins["patches"]]
    series = hashlib.sha256(b"".join(bytes.fromhex(digest(p)) for p in patches)).hexdigest()
    if pins["mesa"]["commit"] != MESA_REV or series != PATCH_SERIES_SHA256:
        raise SystemExit("UniXNU Mesa revision or patch series differs from the Q8B pin")
    sdk = output("xcrun", "--sdk", "macosx", "--show-sdk-path")
    sdk_version = output("xcrun", "--sdk", "macosx", "--show-sdk-version")
    if tuple(map(int, sdk_version.split(".")[:2])) < (27, 3):
        raise SystemExit("Turnip needs the macOS 27.3 SDK or later")
    inputs = [MESA_SHA256, series, digest(PINS), digest(REQUIREMENTS), digest(ABI),
              digest(BOARD_PATCH), digest(Path(__file__)), output("xcrun", "clang", "--version").splitlines()[0],
              sdk_version, output("glslangValidator", "--version"),
              output("flex", "--version")]
    source_id = hashlib.sha256(json.dumps(inputs).encode()).hexdigest()
    library = WORK / LIBRARY
    receipt = WORK / "turnip.sha256"
    if (library.is_file() and receipt.is_file() and
            receipt.read_text().split() == [source_id, digest(library)]):
        verify(library)
        print(f"[turnip] verified cached {library.relative_to(TOP)} {digest(library)}")
        return

    for log in ("tools.log", "configure.log", "compile.log"):
        (WORK / log).write_text("")
    with tempfile.TemporaryDirectory(prefix="compile-", dir=WORK) as tmp:
        stage = Path(tmp)
        os.environ.update(TMPDIR=tmp, CLANG_MODULE_CACHE_PATH=str(stage / "clang"),
                          SDKROOT=sdk, MESA_GIT_SHA1_OVERRIDE=MESA_REV, PYTHONDONTWRITEBYTECODE="1",
                          PYTHONHASHSEED="0", CC=output("xcrun", "--sdk", "macosx", "--find", "clang"),
                          CXX=output("xcrun", "--sdk", "macosx", "--find", "clang++"),
                          CFLAGS="", CXXFLAGS="", CPPFLAGS="", LDFLAGS="")
        print(f"[turnip] Mesa {MESA_REV}, {TARGET}, {JOBS} jobs", flush=True)
        prepare_tools(stage, pins["bison"])
        built = build(stage, [*patches, BOARD_PATCH], source_id)
        verify(built)
        sha256 = digest(built)
        built.replace(library)
        stamp = stage / receipt.name
        stamp.write_text(f"{source_id} {sha256}\n")
        stamp.replace(receipt)
        print(f"[turnip] verified {library.relative_to(TOP)} {sha256}")


if __name__ == "__main__":
    os.chdir(TOP)
    WORK.mkdir(parents=True, exist_ok=True)
    CACHE.mkdir(parents=True, exist_ok=True)
    with (WORK / ".build.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        main()
