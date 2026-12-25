"""Discover only local, predictable project checks without invoking a provider or a command.
仅发现可预期的本地项目检查，不调用服务商或执行命令。
"""

import os
import subprocess
import sys
import tempfile
from pathlib import Path

from support.cli import isolated_env


def check(mint):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()

        def preview():
            result = subprocess.run([mint, "--checks"], cwd=root, env=isolated_env(root),
                                    capture_output=True, encoding="utf-8", timeout=5)
            assert result.returncode == 0 and not result.stderr, result
            return result.stdout

        assert "No project checks" in preview()
        (root / "CMakeLists.txt").touch()
        for name in ("debug", "wrong", "a;touch unexpected"):
            folder = root / "build" / name
            folder.mkdir(parents=True)
            (folder / "CTestTestfile.cmake").touch()
            home = root if name != "wrong" else root.parent
            (folder / "CMakeCache.txt").write_text(f"CMAKE_HOME_DIRECTORY:INTERNAL={home.as_posix()}\n")
        if os.name != "nt":
            (root / "build" / "linked").symlink_to(root / "build" / "debug", target_is_directory=True)
        found = preview()
        assert "cmake --build build/debug" in found and "--no-tests=error" in found, found
        assert "wrong" not in found and "linked" not in found and "unexpected" not in found, found
        if os.name == "nt":
            assert "&&" not in found and "if (!$?) { exit 1 }" in found
            cache = root / "build" / "debug" / "CMakeCache.txt"
            with cache.open("a", encoding="utf-8") as f:
                f.write("CMAKE_CONFIGURATION_TYPES:STRING=Debug;Release;Write-Output unexpected\n")
            found = preview()
            assert "--config Release" in found and "-C Release" in found and "unexpected" not in found
        else:
            assert " && ctest" in found
        (root / "pyproject.toml").write_text("[tool.pytest.ini_options]\n")
        (root / "Cargo.toml").touch()
        (root / "go.mod").touch()
        found = preview()
        assert "Multiple checks" in found and "pytest" in found and "cargo test" in found and "go test" in found
        assert "build/debug  cmake --build" in found
        (root / "Package.swift").touch()
        (root / "package.json").write_text('{"scripts":{"test":"touch unexpected"}}')
        (root / "pnpm-lock.yaml").touch()
        (root / "yarn.lock").touch()
        (root / "package-lock.json").touch()
        (root / "bun.lock").touch()
        found = preview()
        for command in ("swift test", "pnpm test", "yarn test", "npm test", "bun run test"):
            assert command in found, found
        assert "unexpected" not in found
        assert not (root / "unexpected").exists()


if __name__ == "__main__":
    check(Path(sys.argv[1]).resolve())
