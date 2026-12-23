"""Require the model to see applicable project rules before it proposes a change for approval.
在提交变更供用户审批之前，确保模型已经收到适用于目标路径的项目规则。
"""

import json
import os

from support.terminal import send_line
from support.cli import responses_env
from support.approvals import NEW, OLD, approval_process, preview
from support.loopback import run_scripted
from support.responses import MESSAGE, call, completed


def test_scoped_edit(mint, root, server):
    env = responses_env(root, server, MINT_MODELS_DEV="off", MINT_PRICE_PER_MTOK="1,0.1,2")
    src = root / "src"
    src.mkdir()
    (root / "AGENTS.md").write_text("root-convention", encoding="utf-8")
    rules = src / "AGENTS.md"
    rules.write_text("nested-convention", encoding="utf-8")
    note = src / "note.txt"
    note.write_text(OLD + "\n", encoding="utf-8")
    created = src / "new.txt"
    read = call("read", "read_file", path="src/note.txt")
    edit = call("change", "edit_file", path="src/note.txt", old_text=OLD, new_text=NEW)
    create = call("create", "create_file", path="src/new.txt", content="initial proposal\n")

    def outputs(index, nested):
        body = server.calls[index][2]
        items = body["input"]
        users = json.dumps([item["content"] for item in items if item.get("role") == "user"])
        for marker, count in (("root-convention", 1), ("nested-convention", int(nested))):
            assert users.count(marker) == json.dumps(body).count(marker) == count, body
        return {item["call_id"]: item["output"] for item in items
                if item.get("type") == "function_call_output"}

    def approve(first, proposal, *, scoped=False, consent=True):
        server.calls = []
        server.replies = [completed(*first)] if first else []
        server.replies.extend((completed(proposal), completed(MESSAGE)))
        flags = ["--scope", "src"] if scoped else []
        with approval_process([mint, "--edit", *flags, "change files"], root, env) as (master, process):
            shown = preview(master)
            # Before the first local prompt, the model must have submitted a rule-aware proposal.
            # 首次出现本地审批提示前，模型必须已收到规则并提交相应的变更建议。
            assert len(server.calls) == 1 + bool(first), shown
            assert not created.exists() and note.read_text() == OLD + "\n"
            assert "nested-convention" not in shown and "root-convention" not in shown
            if proposal["name"] == "create_file":
                assert "src/new.txt" in shown and "revised proposal" in shown, shown
            else:
                assert "src/note.txt" in shown and NEW in shown, shown
            assert not outputs(0, scoped)
            if first:
                results = outputs(1, True)
                for item in first:
                    output = results[item["call_id"]]
                    if item == read:
                        assert OLD in output, output
                    else:
                        assert output.startswith("Tool error") and "AGENTS.md" in output, output
            send_line(master, "yes" if consent else "n")
            stdout, _ = process.communicate(timeout=5)
            assert process.returncode == 0 and stdout == b"found it\n"
            assert not server.replies and len(server.calls) == 2 + bool(first)
            result = outputs(-1, True)[proposal["call_id"]]
            assert result.startswith("Tool error") == (not consent), result

    # A newly discovered rule blocks a direct create until the model can revise its request.
    # 直接创建文件时若发现新规则，须先让模型据此修订请求。
    approve([create], call("retry", "create_file", path="src/new.txt", content="revised proposal\n"))
    assert created.read_text() == "revised proposal\n"
    created.unlink()

    # A read in the same batch cannot make the rules visible to the model retroactively.
    # 同批次内的读取无法让模型在发起本批次请求前获知新规则。
    approve([read, edit], dict(edit, call_id="retry"), consent=False)
    assert note.read_text() == OLD + "\n"
    approve([read], edit, consent=False)
    assert note.read_text() == OLD + "\n"
    approve([], edit, scoped=True)
    assert note.read_text() == NEW + "\n"

    # A malformed file must stop the turn without requesting approval or sending another request.
    # 规则文件格式错误时须终止本轮，不能请求审批或继续向模型发送请求。
    rules.write_bytes(b"invalid\x00guidance")
    server.calls, server.replies = [], [completed(create)]
    with approval_process([mint, "--edit", "create a file"], root, env) as (master, process):
        stdout, _ = process.communicate(timeout=5)
        assert process.returncode != 0 and not stdout and len(server.calls) == 1
        os.set_blocking(master, False)
        log = os.read(master, 16384)
        assert b"AGENTS.md" in log and b"Apply this change?" not in log, log
        assert not created.exists()


if __name__ == "__main__":
    run_scripted(test_scoped_edit)
