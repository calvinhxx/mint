"""Launch Mint with an approval terminal and inspect edit and command previews.
通过审批终端启动 Mint，并检查编辑和命令预览。
"""

from contextlib import contextmanager
import json
import os
import subprocess

from support.responses import call
from support.terminal import read_until, terminal, terminal_process

OLD, NEW = "alpha-before", "beta-after"
EDIT = call("edit", "edit_file", path="note.txt", old_text=OLD, new_text=NEW)


@contextmanager
def approval_process(args, root, env, queued=b""):
    with terminal() as (master, slave):
        if queued:
            os.write(master, queued)
        with terminal_process(args, root, env, slave, stdout=subprocess.PIPE) as process:
            yield master, process


def preview(master):
    return read_until(master, "Apply this change? [y/N] ")


def confirm(master, root, item):
    if item["name"] == "edit_file":
        diff = preview(master)
        assert OLD in diff and NEW in diff and "note.txt" in diff, diff
        return
    args = json.loads(item["arguments"])
    shown = read_until(master, "Run this command? [run/N] ")
    assert str(root) in shown and args["command"] in shown, shown
    assert str(args["timeout_seconds"] or 30) in shown, shown
