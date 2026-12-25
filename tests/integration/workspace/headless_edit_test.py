"""Verify named edit checkpoints without a terminal or shell capability.
无需终端或命令执行能力，验证命名会话的编辑检查点。
"""

import json

from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.responses import answer, call, completed


def test_headless_edit(mint, root, server):
    home, project = root / "state", root / "项目 空格"
    home.mkdir(mode=0o700)
    project.mkdir()
    note = project / "说明 文档.txt"
    created = project / "新建.txt"
    original = "alpha\r\n第二行\r\n".encode()
    note.write_bytes(original)
    (home / "settings.json").write_text(json.dumps({"permissions": {
        "allow_edits": [note.name, created.name, "locked.txt"],
        "deny_edits": ["locked.txt"],
    }}), encoding="utf-8")
    env = responses_env(root, server, MINT_HOME=str(home))
    rules = ("--edit", "--permission-mode", "rules")

    # Text from a pipe cannot authorize an interactive edit.
    # 管道中的文本不能为交互式编辑授权。
    blocked = run_cli(mint, project, server, "--edit", "change", env=env, stdin="yes\n")
    assert blocked.returncode != 0 and note.read_bytes() == original, blocked

    def turn(*flags, actions):
        result = run_cli(mint, project, server, "--json", *flags, "update files", env=env,
                         replies=[completed(*actions), answer("done")])
        assert result.returncode == 0 and not result.stderr, result
        events = [json.loads(line) for line in result.stdout.splitlines()]
        assert not any(e["type"] == "approval_request" for e in events)
        final = events[-1]
        assert final["type"] == "result" and final["status"] == "completed", final
        assert final["session"] == "work" and final["saved_revision"] > 0, final
        outputs = {item["call_id"]: item["output"] for item in server.calls[-1][2]["input"]
                   if item.get("type") == "function_call_output"}
        assert set(outputs) == {action["call_id"] for action in actions}, outputs
        return final, outputs

    first, outputs = turn("--session", "work", *rules, actions=[
        call("replace", "edit_file", path=note.name, old_text="alpha", new_text="beta"),
        call("create", "create_file", path=created.name, content="保存\n"),
        call("denied", "create_file", path="locked.txt", content="forbidden"),
        call("unknown", "create_file", path="other.txt", content="unlisted"),
    ])
    assert first["checkpoint_id"] == 1
    assert "deny rule" in outputs["denied"] and "No exact allow rule" in outputs["unknown"], outputs
    assert not (project / "locked.txt").exists() and not (project / "other.txt").exists()
    assert note.read_bytes() == original.replace(b"alpha", b"beta") and created.read_bytes() == "保存\n".encode()

    # Opening a saved checkpoint does not re-enable editing or restore prior grants.
    # 加载已保存的检查点不会自动开启编辑或恢复先前的授权。
    followup = call("again", "edit_file", path=note.name, old_text="beta", new_text="gamma")
    readonly, outputs = turn("--resume", "work", actions=[followup])
    assert "checkpoint_id" not in readonly and "Unknown tool" in outputs["again"]
    assert note.read_bytes() == original.replace(b"alpha", b"beta")

    # A new process must continue the checkpoint sequence and preserve CRLF.
    # 新进程需延续检查点编号并保留 CRLF 行尾。
    second, _ = turn("--resume", "work", *rules, actions=[followup])
    assert first["saved_revision"] < readonly["saved_revision"] < second["saved_revision"]
    assert second["checkpoint_id"] == 2 and note.read_bytes() == original.replace(b"alpha", b"gamma")
    saved, = (home / "sessions").rglob("*.json")
    snapshot = json.loads(saved.read_bytes())
    assert snapshot["revision"] == second["saved_revision"]
    assert [exchange.get("checkpoint") for exchange in snapshot["exchanges"]] == [1, None, 2]


if __name__ == "__main__":
    run_scripted(test_headless_edit)
