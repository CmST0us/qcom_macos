"""Run the same resolved recipe on the host or in a locally pinned builder."""
from contextlib import contextmanager
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys

from artifact_publish import media_writer, publication
from build_graph import identity
from mk_edl_bundle import retired_data_files
from release_names import PREVIOUS_DIRECTORY, previous_names


class Runner:
    def __init__(self, plan):
        self.plan = plan
        self.builder = None
        self.sdks = {}
        self.root = Path.cwd()

    def container(self):
        if not self.builder:
            self.builder = subprocess.check_output(
                ["docker", "image", "inspect", "--format", "{{.Id}}", self.plan.image], text=True
            ).strip()
        return self.builder

    def toolchain(self, task, digests):
        if task.backend == "docker":
            return {"docker": self.container()}
        env = self.plan.env
        uefi = "scripts/10-firmware/build-uefi-apps.sh" in task.command
        overrides = ["SOURCE_DATE_EPOCH"]
        if "xcrun" in task.tools or "cc" in task.tools:
            overrides.extend(("SDKROOT", "DEVELOPER_DIR", "MACOSX_DEPLOYMENT_TARGET",
                              "CC", "CXX", "CFLAGS", "CXXFLAGS", "LDFLAGS"))
        if uefi:
            overrides.extend(("LLVM_CLANG", "LLD_LINK"))
        if task.name == "usb-fastboot":
            overrides.append("USB_CC")
        result = {"host": [platform.system(), platform.release(), platform.machine()],
                  "environment": identity({k: env[k] for k in overrides if k in env})}
        tools = [self.plan.python, task.command[0], *task.tools]
        if "xcrun" in tools and sys.platform == "darwin":
            # XNU uses host tools and an iOS target SDK in the same recipe.
            platforms = ("macosx", "iphoneos") if task.name.endswith("-kernel") else ("macosx",)
            for sdk in platforms:
                if sdk not in self.sdks:
                    self.sdks[sdk] = subprocess.check_output(
                        ["xcrun", "--sdk", sdk, "--show-sdk-build-version"], text=True).strip()
                result[sdk] = self.sdks[sdk]
        if uefi:
            # All EFI recipes resolve LLVM the same way, including Recovery
            # and the slot manager built independently of the main loader.
            tools.extend(subprocess.check_output(
                ["bash", "-ec", "source scripts/lib/common.sh\ndetect_llvm_clang\ndetect_lld_link"],
                env={**os.environ, **env}, text=True).splitlines())
        for key in overrides:
            if key in ("CC", "CXX", "LLVM_CLANG", "LLD_LINK", "USB_CC"):
                tools.append(env.get(key))
        for name in tools:
            if name:
                path = shutil.which(name)
                result[Path(name).name] = digests.tree(Path(path)) if path else None
        return result

    @contextmanager
    def destination(self, task):
        if not task.publish:
            yield None
            return
        directory, _, receipts = task.publish
        kit = task.name == "os-package"
        # The inner tool also works standalone. Keep the live directory intact
        # until the engine has rechecked the inputs and the entire output set.
        native = task.name == "edl-bundle" and "--data-image" in task.command
        retired = retired_data_files(directory) if native else previous_names(path.name for path in task.outputs)
        with media_writer(directory), publication(directory, commit_last=receipts, keep_media=kit,
                                                  optional=retired) as staged:
            if kit:
                for path in task.outputs:
                    if not path.name.startswith("macos-system-"):
                        continue
                    if not path.exists():
                        path = directory / PREVIOUS_DIRECTORY / path.name
                    if path.is_file() and not path.is_symlink():
                        try:
                            os.link(path, staged / path.name)
                        except OSError:
                            # Media on a filesystem without hard links can be regenerated.
                            break
            yield staged

    def docker_command(self, argv, environment, preview):
        plan = self.plan
        args = ["docker", "run", "--rm", "--pull=never", "-v", f"{self.root}:/workspace", "-w", "/workspace"]
        mounts = [(self.root, Path("/workspace"))]
        folders = [(plan.dl, "dl"), (plan.out, "out"), (plan.release.parent, "release-parent"),
                   (plan.kit.parent, "kit-parent")]
        if plan.seed and "--data-ramdisk" in argv:
            folders.append((plan.seed.parent, "seed-input"))
        if "--baseline" in argv:
            folders.append((Path(argv[argv.index("--baseline") + 1]), "baseline"))
        for folder, alias in folders:
            if folder.is_absolute() and not any(folder.is_relative_to(base) for base, _ in mounts):
                target = Path("/workspace") / alias
                mounts.append((folder, target))
                access = ":ro" if alias in ("baseline", "seed-input") else ""
                args.extend(("-v", f"{folder}:{target}{access}"))

        def translate(value):
            path = Path(value)
            for base, target in mounts:
                if path.is_relative_to(base):
                    return str(target / path.relative_to(base))
            return value

        for key, value in environment.items():
            args.extend(("-e", key + "=" + translate(value)))
        args.append(plan.image if preview else self.container())
        args.extend(translate(value) for value in argv)
        return args

    def command(self, task, staging=None, *, preview=False):
        argv = list(task.command)
        if staging:
            argv[argv.index(task.publish[1]) + 1] = str(staging)
        env = dict(QCOM_MACOS_DL_DIR=str(self.plan.dl.absolute()), QCOM_MACOS_OUT_DIR=str(self.plan.out.absolute()),
                   QCOM_MACOS_CONFIG=self.plan.target.config.name, PYTHONDONTWRITEBYTECODE="1", **task.environment)
        if task.backend == "docker":
            env.update(QCOM_MACOS_BACKEND="host", QCOM_MACOS_PYTHON="python3")
            command = self.docker_command(argv, env, preview)
            if task.name == "docker-shell":
                command.insert(2, "-it")
            return command, {}
        env.update(QCOM_MACOS_BACKEND="host", QCOM_MACOS_PYTHON=self.plan.python)
        return argv, env

    def run(self, task, staging=None):
        argv, env = self.command(task, staging)
        child = self.plan.env.copy()
        # Do not leak caller Make flags into upstream make/ninja or select a
        # different kernel via variables inherited from a diagnostic session.
        for key in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL", "MAKEOVERRIDES", "QCOM_MACOS_DATA_RAMDISK",
                    "QCOM_MACOS_BUILD_VIDEO", "QCOM_MACOS_BUILD_RADIO", "QCOM_MACOS_BUILD_AUDIO", "QCOM_MACOS_BUILD_ADRENO",
                    "QCOM_MACOS_BOOT_BENCH", "QCOM_MACOS_NATIVE_APFS", "QCOM_MACOS_RECOVERY_BUILD"):
            child.pop(key, None)
        child.update(env)
        subprocess.run(argv, env=child, check=True)
        if task.name == "edl-bundle" and staging:
            link = staging / "userdata-root.img"
            if link.is_symlink():
                target = Path(task.command[task.command.index("--userdata-image") + 1]).resolve(strict=True)
                link.unlink()
                link.symlink_to(os.path.relpath(target, task.publish[0]))
