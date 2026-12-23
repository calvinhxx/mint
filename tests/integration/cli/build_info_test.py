"""Compare CLI output with configure-time metadata without a configured provider.
在未配置服务时对照命令行输出与构建元数据。
"""

import os
import subprocess
import sys
import tempfile


def check_build(mint, version, revision, edit, shell):
    # An invalid snapshot path would fail if the CLI initialized the registry before answering.
    # 若命令行在返回前初始化了模型注册表，无效的快照路径会导致命令失败。
    env = {"MINT_MODELS_DEV": "relative/private-snapshot", "MINT_PROVIDER": "invalid"}
    if os.name == "nt":
        env["SystemRoot"] = os.environ["SystemRoot"]

    with tempfile.TemporaryDirectory() as root:
        def run(flag, *, success=True):
            result = subprocess.run([mint, flag], cwd=root, env=env, input="", encoding="utf-8",
                                    capture_output=True, timeout=5)
            assert (result.returncode == 0) == success, result
            assert not (result.stderr if success else result.stdout), result
            return result.stdout if success else result.stderr

        commit = revision.split("=", 1)[1]
        prefix = "Mint " + version + (" +" + commit if commit else "")
        banner = run("--version")
        assert banner == run("-V") and banner.startswith(prefix + " ("), banner
        assert banner.endswith(")\n") and banner.count("\n") == 1, banner
        help_text = run("--help")
        assert "--version" in help_text and "/version" in help_text
        for option, supported in (("--edit", edit), ("--shell", shell)):
            assert (option in help_text) == (supported == "1"), help_text
            if supported == "0":
                assert "unavailable in this build" in run(option, success=False)

        for command in ("--review", "/review", "/jobs", "--sandbox", "--verify", "--mcp-server", "--lsp-server", "--hook"):
            assert (command in help_text) == (shell == "1"), (command, help_text)
        env.update(MINT_MODELS_DEV="off", MINT_PROVIDER="openai-compatible", MINT_COMPAT_MODEL="local",
                   MINT_COMPAT_BASE_URL="http://127.0.0.1:1/v1", MINT_PRICE_PER_MTOK="0,0,0")
        report = run("--doctor")
        flag = {"0": "no", "1": "yes"}
        assert report.startswith(banner), report
        assert f"Compiled tools  edit={flag[edit]}  shell={flag[shell]}" in report, report
        assert ("Shell sandbox  " in report) == (shell == "1"), report
        assert not os.listdir(root)


if __name__ == "__main__":
    check_build(*sys.argv[1:])
