"""Exercise file filters and conflict-aware undo across interactive sessions.
在多个交互会话中验证按文件筛选差异以及跳过冲突的撤销操作。
"""

from functools import partial
from contextlib import contextmanager

from .fixtures import checkpoint_env, diff_paths, edit_turn, local_command, state
from support.approvals import EDIT, NEW, OLD, approval_process
from support.loopback import run_scripted
from support.responses import call
from support.terminal import read_until, send_line

DOCUMENT = "docs/项目 草稿.md"
ORIGINAL = f"private-user-line\r\n{OLD}\r\nuser-tail".encode()


def test_selective_undo(mint, root, server):
    project = root / "project"
    project.mkdir()
    (project / "docs").mkdir()
    (project / "park").mkdir()
    note, document, blocked, safe, parked, last, number, dash = (
        project / name for name in ("note.txt", DOCUMENT, "blocked.txt", "safe.txt", "park/keep.txt",
                                    "last.txt", "7", "-dash"))
    note.write_bytes(ORIGINAL)
    note.chmod(0o751)
    document.write_bytes("用户原稿\n".encode())
    safe.write_bytes(b"original\n")
    outside = root / "outside"
    outside.write_bytes(b"outside the workspace")
    env = checkpoint_env(root, server)
    server.calls, server.replies = [], []

    def create(path):
        return call(path, "create_file", path=path, content="Mint created " + path + "\n")

    @contextmanager
    def chat(*args, start=False):
        with approval_process([mint, *args], project, env) as (master, process):
            read_until(master)
            if start:
                edits = (EDIT, create("blocked.txt"),
                         call("doc", "edit_file", path=DOCUMENT, old_text="用户原稿", new_text="改写"),
                         create("7"), call("safe", "edit_file", path="safe.txt", old_text="original", new_text="after"),
                         create("-dash"), create("park/keep.txt"), create("last.txt"))
                output = edit_turn(master, server, "edit files", edits)
                assert "Checkpoint #1" in output, output
            assert len(server.calls) == 2
            yield partial(local_command, master, server)
            send_line(master, "/exit")
            stdout, _ = process.communicate(timeout=5)
            assert process.returncode == 0 and len(server.calls) == 2 and b"private-user-line" not in stdout

    with chat("--edit", "--session", "work", start=True) as local:
        files = (note, document, blocked, safe, parked, last, number, dash, outside)
        baseline = {path: state(path) for path in files}
        listing = local("/checkpoints")
        assert f'"{DOCUMENT}"' in listing and "./7" in listing and "./-dash" in listing, listing
        assert diff_paths(local("/diff ./7 ./-dash")) == {"7", "-dash"}
        assert note.read_bytes() == ORIGINAL.replace(OLD.encode(), NEW.encode())
        diff = local(f'/diff "{DOCUMENT}"')
        assert diff_paths(diff) == {DOCUMENT} and "-用户原稿" in diff and "+改写" in diff, diff
        assert diff_paths(local(f'/diff 1 note.txt "{DOCUMENT}"')) == {"note.txt", DOCUMENT}
        assert diff_paths(local("/diff -- 7 -dash")) == {"7", "-dash"}

        # A bad selector must never broaden the selection or silently accept a partial match.
        # 错误的选择器不能扩大范围，也不能让部分匹配的请求被静默接受。
        for args in ("note.txt missing", "note.txt note.txt", "note.txt ../outside", "note.txt .git/config",
                     "note.txt *.txt", "--", '""', '"note.txt', "--unknown", "99 note.txt"):
            assert not diff_paths(local("/diff " + args)), args
            local("/undo " + args)
        local("/undo --skip-conflicts note.txt missing")
        assert all(state(path) == baseline[path] for path in files)

        # Identical bytes at a different inode still block the entire strict selection.
        # 内容相同但文件身份不同，严格模式下仍须阻止整个选择集的撤销。
        def replace(_):
            replacement = project / "replacement"
            replacement.write_bytes(blocked.read_bytes())
            replacement.chmod(blocked.stat().st_mode & 0o777)
            replacement.replace(blocked)

        local("/undo blocked.txt safe.txt", "undo", replace)
        assert "blocked.txt  [changed or unavailable]" in local("/checkpoints")
        protected = state(blocked)
        assert state(safe) == baseline[safe] and "blocked.txt" in local("/undo")
        selection = f'/undo 1 note.txt "{DOCUMENT}"'
        previewed = local(selection, "")
        assert "safe.txt" not in previewed and "blocked.txt" not in previewed
        assert state(note) == baseline[note] and state(document) == baseline[document]
        local(selection, "undo")
        assert note.read_bytes() == ORIGINAL and note.stat().st_mode & 0o777 == 0o751
        assert document.read_bytes() == "用户原稿\n".encode()
        note.write_bytes(b"user continued after undo")
        restored = state(note), state(document)

        # A previously skipped path that becomes eligible during approval cannot join the approved set.
        # 审批期间恢复可用的已跳过路径，不能被临时加入用户批准的集合。
        (project / "park").rename(project / "away")

        def race(shown):
            assert "skipped" in shown.lower() and "park/keep.txt" in shown and "blocked.txt" in shown, shown
            assert "last.txt" in shown and "safe.txt" in shown, shown
            (project / "away").rename(project / "park")
            safe.write_bytes(b"user changed during approval")

        skip = "/undo 1 --skip-conflicts blocked.txt safe.txt park/keep.txt last.txt"
        local(skip, "")
        assert state(last) == baseline[last] and state(safe) == baseline[safe]
        outcome = local(skip, "undo", race)
        assert "Restored 1/4" in outcome and "Skipped conflicts" in outcome, outcome
        assert not last.exists() and state(parked) == baseline[parked] and state(blocked) == protected
        assert safe.read_bytes() == b"user changed during approval"
        edited = state(safe)
        assert state(number) == baseline[number] and state(dash) == baseline[dash]

    remaining = {"blocked.txt", "safe.txt", "park/keep.txt", "7", "-dash"}
    with chat("--resume", "work") as local:
        assert diff_paths(local("/diff")) == remaining
        assert diff_paths(local("/diff safe.txt")) == {"safe.txt"}
        assert "--edit" in local("/undo --skip-conflicts")
    with chat("--edit") as local:
        assert "Resumed work" in local("/resume work")
        local("/undo -- 7 -dash", "undo")
        assert not number.exists() and not dash.exists()
        local("/undo --skip-conflicts", "undo")
        assert not parked.exists()
        assert diff_paths(local("/diff")) == {"blocked.txt", "safe.txt"}
        assert "No files to undo" in local("/undo --skip-conflicts")
    with chat("--edit", "--resume", "work") as local:
        listing = local("/checkpoints")
        assert "blocked.txt" in listing and "safe.txt" in listing and "note.txt" not in listing
        diff = local("/diff 1")
        assert diff_paths(diff) == {"blocked.txt", "safe.txt"} and "user changed during approval" not in diff
    assert state(blocked) == protected and state(safe) == edited and (state(note), state(document)) == restored
    assert state(outside) == baseline[outside] and "private-user-line" not in str(server.calls)


if __name__ == "__main__":
    run_scripted(test_selective_undo)
