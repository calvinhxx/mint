"""Exercise a local CLI install, upgrade and CPack archive without credentials or networking.
不使用凭据或网络，验证本地命令行安装、升级和 CPack 归档。
"""

import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


def require(condition, message):
    if not condition:
        raise SystemExit(message)


def inspect_tree(prefix, home, require_notices):
    # In particular, no vcpkg bin directories may mask missing Windows DLLs.
    # 尤其不能让 vcpkg 的 bin 目录掩盖 Windows 安装包缺少 DLL 的问题。
    env = {"HOME": str(home), "MINT_HOME": str(home / ".mint")}
    if os.name == "nt":
        system = os.environ["SystemRoot"]
        env.update(SystemRoot=system, USERPROFILE=str(home), PATH=str(Path(system) / "System32"))
    binary = prefix / "bin" / ("mint.exe" if os.name == "nt" else "mint")
    docs = prefix / "share/doc/mint"
    licenses = prefix / "share/licenses/mint"
    required = [binary, docs / "README.md", docs / "docs/cli.md", licenses / "LICENSE"]
    if require_notices:
        ports = ["nlohmann-json", "spdlog", "fmt"]
        if os.name == "nt":
            ports.append("curl")
        required.extend(licenses / port / "copyright" for port in ports)
    for path in required:
        require(path.is_file() and path.stat().st_size, f"Missing or empty installed file: {path}")

    def run(flag):
        return subprocess.run([str(binary), flag], check=True, env=env, cwd=home,
                              stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, timeout=15).stdout.decode().strip()

    banner = run("--version")
    require(banner.startswith("Mint ") and "--version" in run("--help"), "Installed CLI failed startup checks")
    require(not (home / ".mint").exists(), "Local CLI checks created user state")
    return banner


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path, help="Configured standalone CLI build directory")
    parser.add_argument("--config", default="Release")
    parser.add_argument("--require-vcpkg-notices", action="store_true")
    args = parser.parse_args()
    build = args.build.resolve()
    config = build / "CPackConfig.cmake"
    require(config.is_file(), f"Configure a standalone CLI build first: {config}")
    with tempfile.TemporaryDirectory(prefix="mint package ") as tmp:
        tmp = Path(tmp)
        home, prefix = tmp / "home", tmp / "install"
        home.mkdir()
        install = ["cmake", "--install", str(build), "--prefix", str(prefix), "--config", args.config]
        subprocess.run(install, check=True)
        expected = inspect_tree(prefix, home, args.require_vcpkg_notices)
        sentinel = prefix / "unrelated.txt"
        sentinel.write_bytes(b"keep")
        # Simulate an old executable at the same prefix. Only this disposable install is modified.
        # 在同一前缀中模拟旧版本可执行文件。只修改临时安装目录。
        old = prefix / "bin" / ("mint.exe" if os.name == "nt" else "mint")
        old.write_bytes(b"previous version")
        os.utime(old, (1000000000, 1000000000))
        subprocess.run(install, check=True)
        require(sentinel.read_bytes() == b"keep", "Upgrade changed unrelated files")
        require(inspect_tree(prefix, home, args.require_vcpkg_notices) == expected, "Upgrade failed")

        output = tmp / "package"
        subprocess.run(["cpack", "--config", str(config), "-C", args.config, "-B", str(output)], cwd=build, check=True)
        suffix = ".zip" if sys.platform in {"win32", "darwin"} else ".tar.gz"
        artifacts = list(output.glob("mint-*" + suffix))
        require(len(artifacts) == 1, f"Expected exactly one {suffix} archive")
        archive = artifacts[0]
        checksum = archive.with_name(archive.name + ".sha256")
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        require(checksum.read_text(encoding="ascii").split() == [digest, archive.name], "SHA256 mismatch")
        name = archive.name[:-len(suffix)]
        identity = re.fullmatch(r"Mint ([0-9.]+)(?: \+[0-9a-fA-F]+)? \((\S+) (\S+)\)", expected)
        require(identity, f"Unexpected version banner: {expected}")
        version, system, arch = identity.groups()
        require(name == f"mint-{version}-{system.lower()}-{arch}" or
                (system == "macOS" and name == f"mint-{version}-macos-universal"),
                f"Archive {name} does not match {expected}")

        unpacked = tmp / "extracted"
        unpacked.mkdir()
        subprocess.run(["cmake", "-E", "tar", "xf", str(archive)], cwd=unpacked, check=True)
        require(inspect_tree(unpacked / name, home, args.require_vcpkg_notices) == expected, "Archive startup failed")
        destination = build / "packages"
        destination.mkdir(exist_ok=True)
        for item in (archive, checksum):
            shutil.copyfile(item, destination / item.name)
        print(f"Verified {expected}, installed twice and extracted {destination / archive.name}")


if __name__ == "__main__":
    main()
