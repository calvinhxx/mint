"""Verify built-in Git review and worktree isolation in temporary repositories.
在临时仓库中验证内置 Git 审查和工作树隔离。
"""

import json
import os
from pathlib import Path
import shutil
import shlex
import subprocess
import tempfile

from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.responses import answer
from support.terminal import read_until, send_line, terminal, terminal_process


def git(cwd, *args):
    env = {"PATH": os.environ.get("PATH", os.defpath), "HOME": str(cwd), "GIT_CONFIG_NOSYSTEM": "1"}
    return subprocess.run(["git", *args], cwd=cwd, env=env, check=True, capture_output=True,
                          encoding="utf-8", timeout=10)


def test_worktree(mint, root, server):
    # Keep both the source and its sibling checkouts inside the disposable directory.
    # 源仓库与同级工作树都位于临时目录中。
    project = root / "test repo"
    project.mkdir()
    git(project, "init", "-q")
    git(project, "config", "user.email", "test@example.com")
    git(project, "config", "user.name", "Tester")
    tracked = project / "app.txt"
    tracked.write_text("committed content\n", encoding="utf-8")
    git(project, "add", "app.txt")
    git(project, "commit", "-qm", "first")
    git(project, "branch", "mint/taken")
    git(project, "commit", "--allow-empty", "-qm", "new tip")
    head = git(project, "rev-parse", "HEAD").stdout
    occupied = git(project, "rev-parse", "mint/taken").stdout
    tracked.write_text("staged change\n", encoding="utf-8")
    git(project, "add", "app.txt")
    tracked.write_text("unstaged change\n", encoding="utf-8")
    (project / "extra.txt").write_text("untracked\n", encoding="utf-8")

    def snapshot():
        return (git(project, "status", "--porcelain=v1").stdout, git(project, "diff").stdout,
                git(project, "diff", "--cached").stdout, git(project, "rev-parse", "HEAD").stdout,
                git(project, "symbolic-ref", "HEAD").stdout)

    before = snapshot()
    env = responses_env(root, server, PATH=os.environ.get("PATH", os.defpath), MINT_PRICE_PER_MTOK="0,0,0")

    def invoke(name, *args, replies=()):
        return run_cli(mint, root, server, "--cwd", str(project), "--worktree", name, *args,
                       env=env, replies=replies)

    sibling = root / "test repo-mint-topic_1"
    result = invoke("topic_1", "Inspect @app.txt", replies=[answer("checked")])
    assert result.returncode == 0 and result.stdout == "checked\n", result
    assert str(sibling) in result.stderr and "mint/topic_1" in result.stderr
    assert git(sibling, "symbolic-ref", "HEAD").stdout == "refs/heads/mint/topic_1\n"
    assert git(sibling, "rev-parse", "HEAD").stdout == head
    assert not (sibling / "extra.txt").exists() and not git(sibling, "status", "--porcelain=v1").stdout
    prompt = server.calls[0][2]["input"][0]["content"]
    assert "committed content" in prompt and "staged change" not in prompt, prompt

    # Existing paths and branches must survive failed requests without contacting the provider.
    # 拒绝已存在的路径和分支时，应保留其原状且不能联系模型服务。
    (sibling / "app.txt").write_text("keep me\n", encoding="utf-8")
    repeated = invoke("topic_1", "again")
    assert repeated.returncode != 0 and "already exists" in repeated.stderr, repeated
    assert (sibling / "app.txt").read_text(encoding="utf-8") == "keep me\n"
    empty = root / "test repo-mint-empty"
    empty.mkdir()
    refused = invoke("empty", "check")
    assert refused.returncode != 0 and empty.is_dir() and not any(empty.iterdir()), refused
    assert not git(project, "branch", "--list", "mint/empty").stdout
    taken = invoke("taken", "again")
    assert taken.returncode != 0 and not (root / "test repo-mint-taken").exists(), taken
    assert git(project, "rev-parse", "mint/taken").stdout == occupied
    assert invoke("../invalid", "reject").returncode != 0
    assert invoke("blocked", "--trust-project", "reject").returncode != 0
    assert invoke("blocked", " \t ").returncode != 0
    assert invoke("blocked").returncode != 0 and not (root / "test repo-mint-blocked").exists()
    assert not git(project, "branch", "--list", "mint/blocked").stdout
    assert snapshot() == before


def test_review_cli(mint, root, server):
    git(root, "init", "-q")
    git(root, "config", "user.email", "test@example.com")
    git(root, "config", "user.name", "Tester")
    (root / "app.txt").write_text("line1\n", encoding="utf-8")
    git(root, "add", "app.txt")
    git(root, "commit", "-qm", "init")

    env = responses_env(root, server, PATH=os.environ.get("PATH", os.defpath),
                        MINT_PRICE_PER_MTOK="0,0,0")

    # Clean tree makes zero requests in both preview and review modes.
    # 干净工作区在预览和审查模式下都发出 0 次请求。
    server.calls, server.replies = [], []
    clean_preview = subprocess.run([mint, "--review", "preview"], cwd=root, env={"PATH": env["PATH"], "HOME": str(root)},
                                   input="", capture_output=True, encoding="utf-8", timeout=10)
    assert clean_preview.returncode == 0 and "No changes to review." in clean_preview.stdout
    clean_review = subprocess.run([mint, "--review"], cwd=root, env=env,
                                  input="", capture_output=True, encoding="utf-8", timeout=10)
    assert clean_review.returncode == 0 and "No changes to review." in clean_review.stdout and not server.calls

    # A warning on stderr, even one larger than a pipe, is never part of a status or a patch.
    # 即使警告内容大于管道容量，标准错误也不应出现在 Git 状态或补丁中。
    with tempfile.TemporaryDirectory() as temp:
        shim = Path(temp) / "git"
        binary = shlex.quote(shutil.which("git", path=env["PATH"]))
        shim.write_text("#!/bin/sh\nprintf 'unexpected warning %100000s\\n' ' ' >&2\n"
                        f"exec {binary} \"$@\"\n", encoding="utf-8")
        shim.chmod(0o700)
        noisy = {**env, "PATH": temp + os.pathsep + env["PATH"]}
        preview = run_cli(mint, root, server, "--review", "preview", env=noisy)
        assert preview.stdout == "No changes to review.\n", preview
        result = run_cli(mint, root, server, "--json", "--review", env=noisy)
        assert json.loads(result.stdout)["budget"]["requests"] == 0, result
        assert "unexpected warning" not in result.stdout

    # Invalid input and clean reviews must finish before either configured server starts.
    # 输入无效或没有 Git 变更时，应在启动任一已配置的外部服务前结束。
    marker = root / "server-started"
    command = "/bin/sh -c 'echo started > server-started'"
    for flags in (["--mcp-server", command, "--mcp-tool", "lookup"], ["--lsp-server", command]):
        for args in (["--review"], ["--review", "unknown-base"], ["  "], []):
            result = subprocess.run([mint, "--json", *flags, *args], cwd=root, env=env, input="\t\n",
                                    capture_output=True, encoding="utf-8", timeout=10)
            assert not marker.exists() and not server.calls, result
            record = json.loads(result.stdout)
            if args == ["--review"]:
                assert result.returncode == 0 and record["type"] == "result", result
                assert record["answer"] == "No changes to review." and record["budget"]["requests"] == 0
            else:
                assert result.returncode != 0 and record["type"] == "error", result
                expected = "Unknown Git base" if "unknown-base" in args else "Empty prompt"
                assert expected in record["error"], record

    # List individual untracked names, but do not send a names-only review for inference.
    # 列出未跟踪文件的具体名称。仅有文件名时不发起模型审查。
    untracked = root / "src"
    untracked.mkdir()
    (untracked / "unit.cpp").write_text("UNTRACKED_BODY\n", encoding="utf-8")
    preview = run_cli(mint, root, server, "--review", "preview", env=env)
    assert "?? src/unit.cpp" in preview.stdout and "names only" in preview.stdout, preview
    assert "UNTRACKED_BODY" not in preview.stdout and "--- Diff ---" not in preview.stdout
    result = run_cli(mint, root, server, "--json", "--review", env=env)
    record = json.loads(result.stdout)
    assert "Untracked files" in record["answer"] and record["budget"]["requests"] == 0, result

    # Modified file and untracked file are reported without altering index or working tree.
    # 变更与未跟踪文件被正确上报，且不修改暂存区或工作区。
    (root / "app.txt").write_text("line1\nline2 @extra.txt\n", encoding="utf-8")
    (root / "extra.txt").write_text("MENTION_MUST_STAY_LITERAL\n", encoding="utf-8")
    before_status = git(root, "status", "--porcelain=v1").stdout
    before_diff = git(root, "diff").stdout

    preview = subprocess.run([mint, "--review", "preview"], cwd=root, env={"PATH": env["PATH"], "HOME": str(root)},
                             input="", capture_output=True, encoding="utf-8", timeout=10)
    assert preview.returncode == 0 and "working tree vs HEAD" in preview.stdout
    assert "+line2" in preview.stdout and "extra.txt" in preview.stdout

    server.calls, server.replies = [], [answer("looks good")]
    reviewed = subprocess.run([mint, "--review"], cwd=root, env=env,
                              input="", capture_output=True, encoding="utf-8", timeout=10)
    assert reviewed.returncode == 0 and reviewed.stdout == "looks good\n", reviewed.stderr
    prompt = server.calls[0][2]["input"][0]["content"]
    assert "+line2 @extra.txt" in prompt and "MENTION_MUST_STAY_LITERAL" not in prompt

    # Interactive preview stays offline. Both review entry points submit identical unexpanded Git text.
    # 交互预览保持离线。两个审查入口提交相同的 Git 文本，都不展开文件引用。
    # Keep MINT_HOME outside the Git repository so persisted prompt history does not dirty git status.
    # 将 MINT_HOME 置于 Git 仓库之外，避免持久化的输入历史污染 git status。
    with tempfile.TemporaryDirectory() as state_home:
        env = responses_env(root, server, PATH=os.environ.get("PATH", os.defpath),
                            MINT_HOME=state_home, MINT_PRICE_PER_MTOK="0,0,0")
        with terminal() as (master, slave):
            with terminal_process([mint], root, {**env, "TERM": "dumb"}, slave) as proc:
                read_until(master)
                send_line(master, "/stream  off")
                assert "Streaming off." in read_until(master)
                send_line(master, "/review   preview")
                assert "+line2 @extra.txt" in read_until(master)
                send_line(master, "/review preview bad ref")
                assert "Use /review" in read_until(master)
                assert len(server.calls) == 1
                server.replies.append(answer("interactive-ok"))
                send_line(master, "/review")
                assert "interactive-ok" in read_until(master)
                assert len(server.calls) == 2 and server.calls[1][2]["input"][0]["content"] == prompt
                send_line(master, "/exit")
                assert proc.wait(timeout=5) == 0
    assert git(root, "status", "--porcelain=v1").stdout == before_status
    assert git(root, "diff").stdout == before_diff

    # Invalid ref is rejected without calling the provider.
    # 拒绝非法 ref 且不调用模型服务。
    server.calls, server.replies = [], []
    bad = subprocess.run([mint, "--review", "preview", "-bad"], cwd=root, env=env,
                         input="", capture_output=True, encoding="utf-8", timeout=10)
    assert bad.returncode != 0 and not server.calls


if __name__ == "__main__":
    run_scripted(test_review_cli)
    run_scripted(test_worktree)
