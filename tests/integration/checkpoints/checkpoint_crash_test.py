"""Kill Mint mid-turn and inspect recovery from a fresh process.
在一轮执行中强制终止 Mint，并从新进程检查恢复结果。
"""

from contextlib import contextmanager
import json
import signal

from .fixtures import UNDO_PROMPT, checkpoint_env
from support.approvals import EDIT, NEW, OLD, approval_process, preview
from support.loopback import run_scripted
from support.responses import MESSAGE, call, completed
from support.terminal import read_until, send_line

FINAL = "last-approved-edit"
FINISH = call("finish", "edit_file", path="note.txt", old_text=NEW, new_text=FINAL)
CREATE = call("create", "create_file", path="new.txt", content="created by Mint\n")
PENDING = call("pending", "create_file", path="pending.txt", content="never approved\n")
ORIGINAL = f"private-user-draft\r\n{OLD}\r\n用户改动".encode()
EDITED = ORIGINAL.replace(OLD.encode(), FINAL.encode())
CREATED = b"created by Mint\n"


def test_checkpoint_crash(mint, root, server):
    store = root / "store" / "sessions"
    env = checkpoint_env(root, server, store.parent)
    server.calls, server.replies = [], []

    def snapshot(name):
        path, = (file for file in store.rglob("*.json") if json.loads(file.read_bytes())["name"] == name)
        data = path.read_bytes()
        assert b"private-user-draft" not in data and b"interrupt this turn" not in data
        assert path.parent.parent == store and path.parent.name.startswith(".")
        assert path.parent.stat().st_mode & 0o777 == 0o700 and path.stat().st_mode & 0o777 == 0o600
        return path

    def crash(name, *, stacked=False):
        project = root / name
        project.mkdir()
        note = project / "note.txt"
        note.write_bytes(ORIGINAL)
        note.chmod(0o751)
        with approval_process([mint, "--edit", "--session", name], project, env) as (master, process):
            read_until(master)
            if stacked:
                server.replies = [completed(EDIT), completed(MESSAGE)]
                send_line(master, "finish one turn")
                preview(master)
                send_line(master, "y")
                assert "Checkpoint #1" in read_until(master) and not server.replies
            writes = [CREATE, FINISH] if stacked else [EDIT, CREATE, FINISH]
            count = len(server.calls)
            server.replies = [completed(*writes, PENDING)]
            send_line(master, "interrupt this turn")
            for _ in writes:
                preview(master)
                send_line(master, "yes")

            # Waiting for the next approval proves prior writes finished while the turn is still active.
            # 等待下一次审批，确保此前的写入已经完成，同时本轮尚未结束。
            assert "pending.txt" in preview(master)
            assert note.read_bytes() == EDITED and (project / "new.txt").read_bytes() == CREATED
            if name == "first":
                # A second client must not consume an active writer's recovery records.
                # 另一个客户端不能接管正在写入的会话或消耗其恢复记录。
                saved = snapshot(name).read_bytes()
                with chat(project, "--edit") as local:
                    refused = local("/resume first")
                    assert "busy" in refused.lower() and "No checkpoints" in local("/checkpoints"), refused
                assert process.poll() is None and snapshot(name).read_bytes() == saved
                assert note.read_bytes() == EDITED and (project / "new.txt").read_bytes() == CREATED
            process.send_signal(signal.SIGKILL)
            assert process.wait(timeout=5) == -signal.SIGKILL
            assert len(server.calls) == count + 1 and not server.replies
        assert not (project / "pending.txt").exists()
        path = snapshot(name)
        records = list(root.rglob("*.edit"))
        assert len(records) == 2 and "journal" in json.loads(path.read_bytes()), records
        for record in records:
            assert record.parent == path.parent and not record.is_symlink()
            assert record.stat().st_mode & 0o777 == 0o600
        return project

    @contextmanager
    def chat(project, *args):
        count = len(server.calls)
        with approval_process([mint, *args], project, env) as (master, process):
            def local(command, *, confirm=False):
                send_line(master, command)
                if confirm:
                    shown = read_until(master, UNDO_PROMPT)
                    assert "note.txt" in shown and "pending.txt" not in shown, shown
                    send_line(master, "undo")
                output = read_until(master)
                assert len(server.calls) == count, (command, output)
                return output

            read_until(master)
            yield local
            send_line(master, "/exit")
            stdout, _ = process.communicate(timeout=5)
            assert process.returncode == 0 and b"interrupt this turn" not in stdout
            assert len(server.calls) == count and not (project / "pending.txt").exists()

    # A killed first turn has no completed exchange. Repeated resumes must not duplicate its edits.
    # 首轮被强制终止时还没有完整问答，多次恢复不能重复记录其变更。
    project = crash("first")
    note, created = project / "note.txt", project / "new.txt"
    with chat(project) as local:
        sessions = local("/sessions")
        assert "first " in sessions and "unfinished edits" in sessions, sessions
        assert "journal" in json.loads(snapshot("first").read_bytes())
    with chat(project, "--resume", "first") as local:
        assert not list(root.rglob("*.edit")) and "journal" not in json.loads(snapshot("first").read_bytes())
        assert "No completed exchanges" in local("/history")
        listing = local("/checkpoints")
        assert listing.count("Checkpoint #") == 1 and "Checkpoint #1" in listing, listing
        assert listing.count("note.txt") == 1 and "new.txt" in listing and "pending.txt" not in listing
        diff = local("/diff")
        assert "-" + OLD in diff and "+" + FINAL in diff and NEW not in diff, diff
        assert "+++ b/new.txt" in diff and "pending.txt" not in diff and "never approved" not in diff
        assert "--edit" in local("/undo")
    assert note.read_bytes() == EDITED and created.read_bytes() == CREATED
    with chat(project, "--edit") as local:
        assert "Resumed first" in local("/resume first")
        assert "Undid checkpoint #1" in local("/undo", confirm=True)
    with chat(project, "--edit", "--resume", "first") as local:
        assert "No checkpoints" in local("/checkpoints")
    assert note.read_bytes() == ORIGINAL and note.stat().st_mode & 0o777 == 0o751 and not created.exists()

    # Recovery groups the interrupted writes above the preceding completed turn.
    # 本轮被中断的写入应合并为单独的检查点，位于上一轮已完成的检查点之上。
    project = crash("stacked", stacked=True)
    note = project / "note.txt"
    with chat(project, "--edit", "--resume", "stacked") as local:
        listing = local("/checkpoints")
        assert listing.count("Checkpoint #") == 2 and "pending.txt" not in listing, listing
        assert "+" + NEW in local("/diff 1") and "-" + NEW in local("/diff 2")
        assert "Undid checkpoint #2" in local("/undo", confirm=True)
    assert note.read_bytes() == ORIGINAL.replace(OLD.encode(), NEW.encode()) and not (project / "new.txt").exists()
    with chat(project, "--edit", "--resume", "stacked") as local:
        assert "Undid checkpoint #1" in local("/undo", confirm=True)
    assert note.read_bytes() == ORIGINAL

    # External edits and same-byte file replacements must block the entire group before approval.
    # 外部修改和内容相同的文件替换都必须在审批前阻止整组撤销。
    for name in ("modified", "replaced"):
        project = crash(name)
        note, created = project / "note.txt", project / "new.txt"
        if name == "modified":
            note.write_bytes(EDITED + b"\r\nuser work after crash")
            changed = note
        else:
            replacement = project / "replacement"
            replacement.write_bytes(CREATED)
            replacement.chmod(created.stat().st_mode & 0o777)
            replacement.replace(created)
            changed = created
        before = note.read_bytes(), created.read_bytes(), changed.stat().st_ino
        with chat(project, "--edit") as local:
            assert "Resumed " + name in local("/resume " + name)
            diff = local("/diff")
            assert "+" + FINAL in diff and "user work after crash" not in diff, diff
            refused = local("/undo")
            assert "changed" in refused and changed.name in refused, refused
        assert (note.read_bytes(), created.read_bytes(), changed.stat().st_ino) == before

    # A corrupt record must abort recovery without adopting a partial group or deleting evidence.
    # 记录损坏时应停止恢复，不能只载入部分变更或删除已有记录。
    project = crash("corrupt")
    files = list(root.rglob("*.edit"))
    files[0].write_bytes(files[0].read_bytes()[:-1])
    tracked = [project / "note.txt", project / "new.txt", snapshot("corrupt"), *files]
    before = [(path.stat().st_ino, path.read_bytes()) for path in tracked]
    with chat(project, "--edit") as local:
        refused = local("/resume corrupt")
        assert "mint:" in refused and "Resumed corrupt" not in refused, refused
        assert "No checkpoints" in local("/checkpoints")
    assert [(path.stat().st_ino, path.read_bytes()) for path in tracked] == before


if __name__ == "__main__":
    run_scripted(test_checkpoint_crash)
