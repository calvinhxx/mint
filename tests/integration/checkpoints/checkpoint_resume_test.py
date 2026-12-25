"""Verify checkpoint recovery and conflict detection across CLI processes.
验证重启命令行后检查点的恢复和冲突检测。
"""

from contextlib import contextmanager
import json
import os
from pathlib import Path
import tempfile

from .fixtures import UNDO_PROMPT, checkpoint_env, local_command
from support.approvals import EDIT, NEW, OLD, approval_process, preview
from support.cli import run_cli
from support.loopback import run_scripted
from support.responses import MESSAGE, call, completed
from support.terminal import read_until, send_line

CREATE = call("create", "create_file", path="new.txt", content="created by Mint\n")
SECOND = call("second", "edit_file", path="note.txt", old_text=NEW, new_text="later")


def test_workspace_filesystem(mint, root, server):
    # Keep private session data on the native filesystem when testing a mounted checkout.
    # 测试挂载盘上的工作区时，将私有会话数据保留在本机文件系统。
    env = checkpoint_env(root, server)
    parent = os.environ.get("MINT_TEST_WORKSPACE_PARENT") or root
    with tempfile.TemporaryDirectory(dir=parent) as folder:
        project = Path(folder).resolve()
        note = project / "中文 空格.txt"
        original = "alpha\r\n第二行\r\n".encode()
        changed = original.replace(b"alpha", b"beta")
        read = call("read", "read_file", path=note.name)
        edit = call("edit", "edit_file", path=note.name, old_text="alpha", new_text="beta")
        for session in ("restore", "replaced"):
            note.write_bytes(original)
            result = run_cli(mint, project, server, "--session", session, "--json", "--edit",
                             "--permission-mode", "auto-edit", "edit", env=env,
                             replies=[completed(read), completed(edit), completed(MESSAGE)])
            assert result.returncode == 0 and note.read_bytes() == changed, result
            saved = json.loads(result.stdout.splitlines()[-1])
            assert saved["checkpoint_id"] == 1 and saved["saved_revision"] > 0, saved
            if session == "replaced":
                # Equal content in a different file must never authorize undo.
                # 替换后的文件即便内容相同，也不能据此授权撤销。
                replacement = project / "replacement"
                replacement.write_bytes(changed)
                replacement.replace(note)
            with approval_process([mint, "--edit", "--resume", session], project, env) as (master, process):
                read_until(master)
                reply = "undo" if session == "restore" else None
                output = local_command(master, server, "/undo", reply)
                if session == "restore":
                    assert "Undid checkpoint #1" in output and note.read_bytes() == original, output
                else:
                    assert "Undo blocked" in output and note.read_bytes() == changed, output
                send_line(master, "/exit")
                process.communicate(timeout=5)
                assert process.returncode == 0


def test_checkpoint_resume(mint, root, server):
    project = root / "project"
    project.mkdir()
    env = checkpoint_env(root, server)
    note, created = project / "note.txt", project / "new.txt"
    original = f"private-user-line\r\n{OLD}\r\nuser-tail".encode()
    edited = original.replace(OLD.encode(), NEW.encode())
    note.write_bytes(original)
    note.chmod(0o751)
    server.calls, server.replies = [], []

    @contextmanager
    def chat(*args):
        count = len(server.calls)
        with approval_process([mint, *args], project, env) as (master, process):
            def submit(line, *tools, fail=False, confirm_undo=False, concurrent=None):
                expected = len(server.calls)
                if not line.startswith("/"):
                    final = (400, {}) if fail else completed(MESSAGE)
                    server.replies = ([completed(*tools)] if tools else []) + [final]
                    expected += len(server.replies)
                send_line(master, line)
                for _ in tools:
                    preview(master)
                    send_line(master, "y")
                if confirm_undo:
                    shown = read_until(master, UNDO_PROMPT)
                    assert "note.txt" in shown, shown
                    if concurrent:
                        with chat("--resume", concurrent) as writer:
                            writer("save a read-only answer")
                        expected += 1
                    send_line(master, "undo")
                output = read_until(master)
                assert len(server.calls) == expected and not server.replies, (line, output)
                return output

            read_until(master)
            assert len(server.calls) == count
            yield submit
            count = len(server.calls)
            send_line(master, "/exit")
            stdout, _ = process.communicate(timeout=5)
            assert process.returncode == 0 and b"private-user-line" not in stdout
            assert len(server.calls) == count

    # A mixed checkpoint preserves both explicitly requested dot paths through restart and undo.
    # 混合检查点应在重启和撤销时保留两个显式指定的点路径。
    ignore = project / ".gitignore"
    ignore.write_bytes(b"old-output/\r\n")
    workflow = project / ".github/workflows/ci.yml"
    workflow.parent.mkdir(parents=True)
    change_ignore = call("ignore", "edit_file", path=".gitignore", old_text="old-output/", new_text="new-output/")
    add_ci = call("ci", "create_file", path=".github/workflows/ci.yml", content="name: ci\n")
    with chat("--edit", "--session", "dotfiles") as submit:
        assert "Checkpoint #1" in submit("update project files", EDIT, change_ignore, add_ci)
    assert ignore.read_bytes() == b"new-output/\r\n" and workflow.read_bytes() == b"name: ci\n"
    with chat("--edit", "--resume", "dotfiles") as submit:
        diff = submit("/diff")
        assert "+++ b/.gitignore" in diff and "+++ b/.github/workflows/ci.yml" in diff, diff
        assert "Undid checkpoint #1" in submit("/undo", confirm_undo=True)
    assert note.read_bytes() == original and ignore.read_bytes() == b"old-output/\r\n" and not workflow.exists()

    # A failed first turn may leave approved edits without a single completed exchange.
    # 首轮推理失败时，即使没有已完成的问答，也要能在重启后撤销已批准的编辑。
    with chat("--edit", "--session", "failed") as submit:
        failed = submit("edit before failure", EDIT, fail=True)
        assert "400" in failed and "Checkpoint #1" in failed and note.read_bytes() == edited, failed
    with chat("--edit") as submit:
        assert "Resumed failed" in submit("/resume failed")
        assert "No completed exchanges" in submit("/history")
        assert "+" + NEW in submit("/diff")
        assert "Undid checkpoint #1" in submit("/undo", confirm_undo=True)
        assert note.read_bytes() == original
    with chat("--edit", "--resume", "failed") as submit:
        assert "No checkpoints" in submit("/checkpoints")
        assert "No completed exchanges" in submit("/history")

    # Reading a checkpoint never grants permission to undo. Saving a later answer keeps the stack.
    # 查看检查点不能授予撤销权限，保存后续问答也应保留检查点栈。
    with chat("--edit", "--session", "work") as submit:
        assert "Checkpoint #1" in submit("edit and create", EDIT, CREATE)
    with chat("--resume", "work") as submit:
        assert "Checkpoint #1" in submit("/checkpoints")
        assert "+++ b/new.txt" in submit("/diff")
        assert "--edit" in submit("/undo")
        assert note.read_bytes() == edited and created.read_bytes() == b"created by Mint\n"

    # A second process changes only the session revision while the first awaits confirmation.
    # 第一个进程等待用户确认期间，第二个进程仅更新会话版本，文件内容保持不变。
    with chat("--edit", "--resume", "work") as submit:
        refused = submit("/undo", confirm_undo=True, concurrent="work")
        assert "changed in another process" in refused, refused
        assert note.read_bytes() == edited and created.read_bytes() == b"created by Mint\n"
        assert "Checkpoint #1" in submit("/checkpoints")

    # Each undo must persist both the shorter stack and the new identity of the restored file.
    # 每次撤销都必须保存缩短后的检查点栈和还原文件的新身份。
    with chat("--edit", "--resume", "work") as stale:
        with chat("--edit") as submit:
            assert "Resumed work" in submit("/resume work")
            assert "+" + NEW in submit("/diff")
            assert "Checkpoint #2" in submit("second edit", SECOND)
        assert "Undid checkpoint" not in stale("/undo")
        assert note.read_bytes() == edited.replace(NEW.encode(), b"later") and created.exists()
    with chat("--edit", "--resume", "work") as submit:
        assert "+later" in submit("/diff") and "-" + OLD in submit("/diff 1")
        assert "Undid checkpoint #2" in submit("/undo", confirm_undo=True)
        assert note.read_bytes() == edited
    with chat("--edit") as submit:
        assert "Resumed work" in submit("/resume work")
        listing = submit("/checkpoints")
        assert "Checkpoint #1" in listing and "Checkpoint #2" not in listing, listing
        assert "Undid checkpoint #1" in submit("/undo 1", confirm_undo=True)
    with chat("--edit", "--resume", "work") as submit:
        assert "No checkpoints" in submit("/checkpoints")
    assert note.read_bytes() == original and note.stat().st_mode & 0o777 == 0o751 and not created.exists()

    # An offline user edit breaks the undo chain, even after a subsequent successful Mint edit.
    # 用户在退出后修改的文件会中断连续撤销，即使 Mint 后续编辑成功也不能越过这次修改。
    with chat("--edit") as submit:
        submit("anonymous edit", EDIT)
        assert "Saved draft" in submit("/save draft")
    external = edited + b"\r\nuser changed this after exit"
    note.write_bytes(external)
    with chat("--edit") as submit:
        assert "Resumed draft" in submit("/resume draft")
        assert "changed or unavailable" in submit("/checkpoints")
        diff = submit("/diff")
        assert "+" + NEW in diff and "user changed" not in diff, diff
        refused = submit("/undo")
        assert "changed" in refused and "note.txt" in refused and note.read_bytes() == external, refused
        assert "Checkpoint #2" in submit("edit the new baseline", SECOND)
    with chat("--edit", "--resume", "draft") as submit:
        assert "Undid checkpoint #2" in submit("/undo", confirm_undo=True)
    with chat("--edit", "--resume", "draft") as submit:
        refused = submit("/undo")
        assert "changed" in refused and "note.txt" in refused and note.read_bytes() == external, refused

    # Replace a created file with identical bytes and mode. No path in the group may be restored.
    # 用内容和权限相同的另一个文件替换新建文件，整组都不能撤销。
    with chat("--edit", "--session", "replace") as submit:
        submit("edit both files", SECOND, CREATE)
    replacement = project / "replacement"
    replacement.write_bytes(created.read_bytes())
    replacement.chmod(created.stat().st_mode & 0o777)
    replacement.replace(created)
    with chat("--edit", "--resume", "replace") as submit:
        assert "+++ b/new.txt" in submit("/diff")
        refused = submit("/undo")
        assert "changed" in refused and "new.txt" in refused, refused
    assert note.read_bytes() == external.replace(NEW.encode(), b"later")
    assert created.read_bytes() == b"created by Mint\n"
    assert "private-user-line" not in str(server.calls) and "user changed this" not in str(server.calls)

    # Failed switches must retain the current chat and never hand off another session's recovery data.
    # 会话切换失败时必须保留当前对话，不能套用其他会话的恢复数据。
    snapshots = {json.loads(path.read_bytes())["name"]: path for path in (root / "store").rglob("*.json")}

    def archive(name):
        path = snapshots[name]
        metadata = json.loads(path.read_bytes())
        assert "private-user-line" not in str(metadata)
        return path.with_suffix("." + metadata["checkpoint_id"] + ".checkpoints")

    files = archive("replace")
    assert files.stat().st_mode & 0o777 == 0o600
    original_data = files.read_bytes()
    original_note = note.read_bytes()
    with chat("--edit", "--resume", "draft") as submit:
        listing = submit("/checkpoints")
        assert "note.txt" in listing and "new.txt" not in listing
        for invalid in (original_data[:-3], archive("draft").read_bytes()):
            files.write_bytes(invalid)
            assert "checkpoint archive" in submit("/resume replace").lower()
            assert submit("/checkpoints") == listing
        files.unlink()
        assert "checkpoint archive" in submit("/resume replace").lower()
        files.symlink_to(archive("draft"))
        assert "checkpoint archive" in submit("/resume replace").lower()
        assert submit("/checkpoints") == listing
        assert note.read_bytes() == original_note and created.read_bytes() == b"created by Mint\n"


if __name__ == "__main__":
    run_scripted(test_workspace_filesystem)
    run_scripted(test_checkpoint_resume)
