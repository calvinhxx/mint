"""Exercise native PowerShell, verification and Git in an isolated Windows workspace.
在独立的 Windows 工作区内验证原生 PowerShell、验收命令与 Git。
"""

from functools import partial
import json
import os
import shutil
import subprocess

from support.cli import isolated_env, responses_env, run_cli
from support.loopback import run_scripted
from support.responses import answer, call, check_replay, completed


def test_shell(mint, root, server):
    home, project = root / "state", root / "项目 空格"
    home.mkdir()
    project.mkdir()
    note = project / "说明.txt"
    note.write_bytes(b"old\r\n")
    env = responses_env(root, server, PATH=os.environ["PATH"], MINT_HOME=str(home), TEMP=str(root), TMP=str(root))
    run = partial(run_cli, mint, project, server, env=env, timeout=20)
    flags = ["--json", "--shell", "--permission-mode", "rules"]
    # The isolated parent has PATH but no PATHEXT. Resolve an executable by its short command name.
    # 隔离的父进程有 PATH 但没有 PATHEXT，应能按不含扩展名的命令查找可执行文件。
    allowed = "if (!(Get-Command cmd -CommandType Application)) { exit 8 }; [Console]::Write('中文输出')"
    denied = "[IO.File]::WriteAllText('denied', 'bad')"
    extended = allowed + "; [IO.File]::WriteAllText('extra', 'bad')"
    verify = ("[IO.File]::AppendAllText('attempts', 'x'); "
              "if ([IO.File]::ReadAllText('说明.txt').Trim() -ne 'fixed') { "
              "[Console]::Write('check-diagnostic'); exit 7 }")
    (home / "settings.json").write_text(json.dumps({"permissions": {
        "allow_commands": [allowed, denied, verify],
        "deny_commands": [denied],
        "allow_edits": [note.name],
    }}), encoding="utf-8")

    # A pipe cannot approve an interactive command. Unsupported policies must fail before inference.
    # 管道不能批准交互命令，不受支持的沙箱策略必须在请求模型前失败。
    assert run("--shell", "test", stdin="run\n").returncode != 0
    for policy in ("read-only", "workspace-write"):
        blocked = run(*flags, "--sandbox", policy, "test")
        assert blocked.returncode != 0 and "sandbox" in blocked.stdout + blocked.stderr, blocked

    calls = [call("allowed", "run_command", command=allowed),
             call("denied", "run_command", command=denied),
             call("extended", "run_command", command=extended)]
    result = run(*flags, "inspect", replies=[completed(*calls), answer("done")])
    assert result.returncode == 0 and not result.stderr, result
    outputs = check_replay(server.calls[0][2]["input"], server.calls[1][2]["input"], calls)
    assert "Exit code: 0" in outputs["allowed"] and "中文输出" in outputs["allowed"], outputs
    assert "deny rule" in outputs["denied"] and "No exact allow rule" in outputs["extended"], outputs
    assert not (project / "denied").exists() and not (project / "extra").exists()

    # The host rejects the first draft, feeds back the diagnostic, then checks the edited bytes again.
    # 宿主拒绝首次草稿并反馈验收诊断，编辑完成后再次核验文件内容。
    edit = call("fix", "edit_file", path=note.name, old_text="old", new_text="fixed")
    result = run(*flags, "--edit", "--verify", verify, "--session", "fix", "fix the note",
                 replies=[answer("premature"), completed(edit), answer("verified")])
    assert result.returncode == 0 and not result.stderr, result
    final = json.loads(result.stdout.splitlines()[-1])
    assert final["status"] == "completed" and final["answer"] == "verified" and final["checkpoint_id"] == 1, final
    assert (project / "attempts").read_bytes() == b"xx" and note.read_bytes() == b"fixed\r\n"
    assert "check-diagnostic" in server.calls[1][2]["input"][-1]["content"]
    assert all(verify not in json.dumps(body, ensure_ascii=False) for _, _, body in server.calls)
    refused = run(*flags, "--verify", extended, "inspect", replies=[answer("draft")])
    failure = json.loads(refused.stdout.splitlines()[-1])
    assert refused.returncode != 0 and failure["status"] == "failed" and "No exact allow rule" in failure["error"]
    assert not (project / "extra").exists()

    # Hook stdin carries the event. Provider credentials must stay in the host.
    # 钩子从标准输入接收事件，服务商凭据应留在宿主进程中。
    hook = ("pre_turn=$payload = [Console]::In.ReadToEnd() | ConvertFrom-Json; "
            "if ($payload.event -eq 'pre_turn' -and !$env:OPENAI_API_KEY) { "
            "[Console]::Write('policy denied'); exit 2 }; exit 3")
    blocked = run("--hook", hook, "inspect")
    assert blocked.returncode != 0 and "policy denied" in blocked.stderr, blocked


def test_review(mint, root, server):
    repo = root / "审查 项目"
    repo.mkdir()
    git_exe = shutil.which("git.exe")
    assert git_exe, "Git for Windows is required for review tests"
    paths = dict(PATH=os.environ["PATH"], TEMP=str(root), TMP=str(root))
    git_env = isolated_env(root, **paths, GIT_CONFIG_NOSYSTEM="1")

    def git(*args):
        return subprocess.run([git_exe, *args], cwd=repo, env=git_env, check=True,
                              capture_output=True, timeout=10).stdout

    run = partial(run_cli, mint, repo, server, env=responses_env(root, server, **paths), timeout=15)
    git("init", "-q")
    tracked = repo / "app.txt"
    tracked.write_bytes(b"original\n")
    git("add", "app.txt")
    git("-c", "user.name=Tester", "-c", "user.email=test@example.com", "commit", "-qm", "base")
    clean = run("--review")
    assert clean.returncode == 0 and "No changes to review" in clean.stdout, clean

    tracked.write_bytes(b"modified @extra.txt\n")
    (repo / "extra.txt").write_bytes(b"untracked content\n")
    before = git("status", "--porcelain"), git("diff")
    preview = run("--review", "preview", "HEAD")
    assert preview.returncode == 0 and "+modified @extra.txt" in preview.stdout, preview
    assert "?? extra.txt" in preview.stdout and "untracked content" not in preview.stdout
    reviewed = run("--review", replies=[answer("reviewed")])
    assert reviewed.returncode == 0 and reviewed.stdout == "reviewed\n", reviewed
    prompt = server.calls[0][2]["input"][0]["content"]
    assert "+modified @extra.txt" in prompt and "untracked content" not in prompt
    assert before == (git("status", "--porcelain"), git("diff"))
    assert run("--review", "invalid-base").returncode != 0

    # The new worktree must come from HEAD without disturbing the original edits.
    # 新工作树必须基于 HEAD 创建，并保留原工作区中的未提交修改。
    isolated = run("--worktree", "fix", "inspect @app.txt", replies=[answer("isolated")])
    sibling = root / (repo.name + "-mint-fix")
    assert isolated.returncode == 0 and "mint/fix" in isolated.stderr, isolated
    assert (sibling / "app.txt").read_text(encoding="utf-8") == "original\n" and not (sibling / "extra.txt").exists()
    prompt = server.calls[0][2]["input"][0]["content"]
    assert "original" in prompt and "modified" not in prompt
    assert run("--worktree", "fix", "retry").returncode != 0
    assert before == (git("status", "--porcelain"), git("diff"))


if __name__ == "__main__":
    run_scripted(test_shell)
    run_scripted(test_review)
