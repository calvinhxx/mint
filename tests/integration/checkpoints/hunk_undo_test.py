"""Undo selected changes in a file that the user also edited.
在用户也修改过的文件内撤销选中的变更块。
"""

from functools import partial
from contextlib import contextmanager
import re

from .fixtures import checkpoint_env, edit_turn, local_command, state
from support.approvals import approval_process
from support.loopback import run_scripted
from support.responses import call
from support.terminal import read_until, send_line


def test_hunk_undo(mint, root, server):
    project = root / "project"
    project.mkdir()
    note = project / "用户 草稿.txt"
    path = f'"{note.name}"'
    original = b"header\r\nold-1\r\ngap-a\r\nold-2\r\ngap-b\r\nold-3\r\ngap-c\r\nold-4\r\ntail"
    note.write_bytes(original)
    note.chmod(0o751)
    env = checkpoint_env(root, server)
    edits = [call(f"edit{i}", "edit_file", path=note.name, old_text=f"old-{i}", new_text=f"mint-{i}")
             for i in range(1, 5)]
    server.calls, server.replies = [], []

    @contextmanager
    def chat(*args, start=False):
        with approval_process([mint, *args], project, env) as (master, process):
            read_until(master)
            if start:
                edit_turn(master, server, "edit four lines", edits)
                assert note.read_bytes() == original.replace(b"old-", b"mint-")
            assert len(server.calls) == 2
            yield partial(local_command, master, server)
            send_line(master, "/exit")
            process.communicate(timeout=5)
            assert process.returncode == 0 and len(server.calls) == 2

    def remaining(local, *numbers):
        diff = local(f"/diff 1 {path}")
        assert "private-" not in diff and "gap-" not in diff, diff
        assert [int(n) for n in re.findall(r"Hunk #(\d+)", diff)] == list(numbers), diff
        for n in range(1, 5):
            assert (f"+mint-{n}" in diff) == (n in numbers), diff
            assert (f"-old-{n}" in diff) == (n in numbers), diff

    selected = f"/undo 1 --hunk 1,3 {path}"
    with chat("--edit", "--session", "work", start=True) as local:
        shifted = b"private-prefix\r\n" + note.read_bytes().replace(b"mint-2", b"private-overlap")
        note.write_bytes(shifted)
        unchanged = state(note)
        remaining(local, 1, 2, 3, 4)
        local(f"/undo {path}")
        local(f"/undo --hunk 1,9 {path}")
        local(selected, "")
        assert state(note) == unchanged

        # An edit made after preview requires a fresh approval even outside both selected ranges.
        # 预览后即使只改了两个选区之外的内容，也必须重新确认。
        raced = shifted + b"\r\nprivate-during-approval"
        local(selected, "undo", lambda _: note.write_bytes(raced))
        assert note.read_bytes() == raced
        remaining(local, 1, 2, 3, 4)
        local(selected, "undo")
        partially_restored = raced.replace(b"mint-1", b"old-1").replace(b"mint-3", b"old-3")
        assert note.read_bytes() == partially_restored and note.stat().st_mode & 0o777 == 0o751
        remaining(local, 2, 4)

    # A user can independently reintroduce the same text after undo. Its retired ID stays retired.
    # 撤销后用户可以自行写回相同文本，已撤销的编号不能重新生效。
    continued = partially_restored.replace(b"old-1", b"mint-1")
    note.write_bytes(continued)
    unchanged = state(note)
    with chat("--resume", "work") as local:
        remaining(local, 2, 4)
        local(f"/undo --hunks {path}")
    with chat("--edit") as local:
        local("/resume work")
        local(f"/undo 1 --hunk 1 {path}")
        assert state(note) == unchanged
        local(f"/undo --hunks {path}", "undo")
        assert note.read_bytes() == continued.replace(b"mint-4", b"old-4")
        remaining(local, 2)
        protected = state(note)
        local(f"/undo --hunks {path}")
        local(f"/undo {path}")
    with chat("--edit", "--resume", "work") as local:
        remaining(local, 2)
        local(f"/undo --hunk 2 {path}")
    assert state(note) == protected and "private-" not in str(server.calls)


if __name__ == "__main__":
    run_scripted(test_hunk_undo)
