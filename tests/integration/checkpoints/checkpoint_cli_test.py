"""Exercise local change review and recovery with a real approval terminal.
通过真实审批终端检查本地变更预览与恢复。
"""

import signal

from .fixtures import UNDO_PROMPT, checkpoint_env, edit_turn
from support.approvals import EDIT, NEW, OLD, approval_process, preview
from support.loopback import run_scripted
from support.responses import MESSAGE, call, completed
from support.terminal import read_until, send_line

FINAL = "gamma-final"
FINISH = call("finish", "edit_file", path="note.txt", old_text=NEW, new_text=FINAL)
CREATE = call("create", "create_file", path="new.txt", content="created by Mint\n")


def test_checkpoints(mint, root, server):
    store = root / "store"
    env = checkpoint_env(root, server, store)
    note, created, other = root / "note.txt", root / "new.txt", root / "other.txt"
    original = f"private-user-line\r\n{OLD}\r\nuser-tail".encode()
    note.write_bytes(original)
    note.chmod(0o751)
    other.write_bytes(b"unrelated work")
    server.calls, server.replies = [], []

    with approval_process([mint, "--edit"], root, env) as (master, process):
        def local(line):
            count = len(server.calls)
            send_line(master, line)
            output = read_until(master)
            assert len(server.calls) == count, (line, output)
            return output

        def ask(*items, approve=True, fail=False):
            count = len(server.calls)
            server.replies = [completed(*items), (400, {}) if fail else completed(MESSAGE)]
            send_line(master, "change files")
            for _ in items:
                preview(master)
                send_line(master, "yes" if approve else "n")
            output = read_until(master)
            assert len(server.calls) == count + 2 and not server.replies, output
            return output

        def undo(command="/undo", reply="undo", *, race=False):
            count = len(server.calls)
            send_line(master, command)
            shown = read_until(master, UNDO_PROMPT)
            assert "note.txt" in shown, shown
            if race:
                created.write_bytes(b"user changed this during approval")
            send_line(master, reply)
            output = read_until(master)
            assert len(server.calls) == count, output
            return output

        read_until(master)
        assert "No checkpoints" in local("/checkpoints")
        changed = ask(EDIT, FINISH, CREATE)
        assert "Checkpoint #1" in changed, changed
        edited = original.replace(OLD.encode(), FINAL.encode())
        assert note.read_bytes() == edited and created.read_bytes() == b"created by Mint\n"
        assert "Checkpoint #1" in local("/checkpoints")
        assert "/changes pick" in local("/changes")
        assert "+++ b/note.txt" in local("/changes all")
        send_line(master, "/changes comment")
        read_until(master, "Changes> ")
        send_line(master, "1")
        read_until(master, "Comment> ")
        send_line(master, "2")
        read_until(master, "Feedback> ")
        send_line(master, "Keep the last sentence")
        read_until(master)
        notes = local("/changes notes")
        assert "Hunk 1" in notes and "Keep the last sentence" in notes, notes
        assert "Keep the last sentence" in local("/preview next")
        assert "No pending" in local("/changes clear")
        send_line(master, "/timeline")
        assert "Edit #1" in read_until(master, "Timeline> ")
        send_line(master, "1")
        assert "Undo this checkpoint and rewind" in read_until(master, "Action> ")
        send_line(master, "5")
        read_until(master, UNDO_PROMPT)
        send_line(master, "no")
        assert "Chat kept." in read_until(master)
        assert note.read_bytes() == edited
        for choice in ("1", "3"):
            send_line(master, "/changes pick")
            rows = read_until(master, "Changes> ")
            assert "M  note.txt" in rows and "A  new.txt" in rows, rows
            send_line(master, "1")
            review = read_until(master, "Review> ")
            assert "+++ b/note.txt" in review and "Preview undo for hunk 1" in review, review
            send_line(master, choice)
            if choice == "3":
                read_until(master, UNDO_PROMPT)
                send_line(master, "no")
            read_until(master)
            assert note.read_bytes() == edited and created.exists()
        diff = local("/diff 1")
        for marker in ("--- a/note.txt", "-" + OLD, "+" + FINAL, "--- /dev/null", "+++ b/new.txt"):
            assert marker in diff, diff
        assert NEW not in diff and "other.txt" not in diff
        assert "+++ b/" not in local("/diff bad")
        assert "+++ b/" not in local("/diff 999")
        local("/undo 0")
        undo(reply="yes")
        assert note.read_bytes() == edited and created.exists()

        # A failed final inference still leaves a reversible write above the earlier checkpoint.
        # 最后一次推理失败时，已写入的变更仍需保留在上一检查点之上，供用户撤销。
        next_edit = call("second", "edit_file", path="note.txt", old_text=FINAL, new_text="later")
        failed = ask(next_edit, fail=True)
        assert "400" in failed and "Checkpoint #2" in failed, failed
        assert "+later" in local("/diff") and "+" + FINAL in local("/diff 1")
        local("/undo 1")
        assert b"later" in note.read_bytes() and created.exists()
        assert "Undid checkpoint #2" in undo()
        assert note.read_bytes() == edited
        other.write_bytes(b"unrelated work in progress")
        assert "Undid checkpoint #1" in undo("/undo 1")
        assert note.read_bytes() == original and (note.stat().st_mode & 0o777) == 0o751
        assert not created.exists() and other.read_bytes() == b"unrelated work in progress"
        ask(EDIT, approve=False)
        assert "No checkpoints" in local("/checkpoints") and note.read_bytes() == original

        # Cancelling the second approval must preserve the first write and its recovery information.
        # 第二次审批时中断，第一次写入及其撤销信息都应保留。
        count = len(server.calls)
        server.replies = [completed(EDIT, CREATE)]
        send_line(master, "change files")
        preview(master)
        send_line(master, "y")
        preview(master)
        process.send_signal(signal.SIGINT)
        cancelled = read_until(master)
        assert "Cancelled" in cancelled and "Checkpoint #" in cancelled, cancelled
        assert len(server.calls) == count + 1 and not created.exists()
        diff = local("/diff")
        assert "+++ b/note.txt" in diff and NEW in diff and "new.txt" not in diff, diff

        # An interrupted undo prompt leaves both the file and its checkpoint available.
        # 中断撤销审批时，文件和对应的检查点都必须保留。
        send_line(master, "/undo")
        read_until(master, UNDO_PROMPT)
        process.send_signal(signal.SIGINT)
        assert "Cancelled" in read_until(master)
        assert note.read_bytes() == original.replace(OLD.encode(), NEW.encode())
        assert "Undid checkpoint" in undo() and note.read_bytes() == original
        assert len(server.calls) == count + 1

        # A change to the last file must block recovery of every file, even after approval starts.
        # 即使在审批过程中，最后一个文件发生冲突也必须阻止本次所有文件的恢复。
        ask(EDIT, CREATE)
        assert "Saved demo" in local("/save demo")
        for result in (undo(race=True), local("/undo")):
            assert "changed" in result and "new.txt" in result, result
        assert note.read_bytes() == original.replace(OLD.encode(), NEW.encode())
        assert created.read_bytes() == b"user changed this during approval"
        assert "not found" in local("/resume missing")
        assert "+++ b/note.txt" in local("/diff")
        assert "Resumed demo" in local("/resume demo")
        assert "Checkpoint #" in local("/checkpoints")
        assert "new.txt" in local("/undo")
        ask(FINISH)
        local("/new")
        assert "No checkpoints" in local("/checkpoints") and note.read_bytes() == edited

        # File snapshots stay in a separate local archive and out of the chat JSON.
        # 文件快照保存在独立的本地存档中，不进入聊天 JSON。
        saved, = (store / "sessions").rglob("*.json")
        assert b"private-user-line" not in saved.read_bytes()
        assert "private-user-line" not in str(server.calls)
        send_line(master, "/exit")
        stdout, _ = process.communicate(timeout=5)
        assert process.returncode == 0 and b"private-user-line" not in stdout


def test_timeline(mint, root, server):
    server.calls, server.replies = [], []
    env = checkpoint_env(root, server)
    note = root / "note.txt"
    note.write_text(OLD, encoding="utf-8")
    with approval_process([mint, "--edit", "--session", "linked"], root, env) as (master, process):
        read_until(master)
        edit_turn(master, server, "edit once", [EDIT])
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0
    with approval_process([mint, "--edit", "--resume", "linked"], root, env) as (master, process):
        read_until(master)
        send_line(master, "/timeline")
        assert "Edit #1" in read_until(master, "Timeline> ")
        send_line(master, "1")
        assert "Undo this checkpoint and rewind" in read_until(master, "Action> ")
        send_line(master, "5")
        read_until(master, UNDO_PROMPT)
        send_line(master, "undo")
        result = read_until(master)
        assert "0 retained" in result and note.read_text(encoding="utf-8") == OLD, result
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0
    with approval_process([mint, "--resume", "linked"], root, env) as (master, process):
        assert "0 turns" in read_until(master)
        send_line(master, "/timeline")
        assert "No completed exchanges" in read_until(master)
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0
    assert len(server.calls) == 2


if __name__ == "__main__":
    run_scripted(test_checkpoints)
    run_scripted(test_timeline)
