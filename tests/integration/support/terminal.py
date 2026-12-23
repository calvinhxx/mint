"""Read prompts and manage pseudo-terminals for Unix integration tests.
为 Unix 集成测试读取提示并管理伪终端。
"""

from contextlib import contextmanager
import os
import pty
import select
import subprocess
import time


@contextmanager
def terminal():
    master, slave = pty.openpty()
    try:
        yield master, slave
    finally:
        os.close(master)
        os.close(slave)


@contextmanager
def terminal_process(args, root, env, slave, *, stdout=None):
    # The caller owns the PTY so it can still inspect the final output and restored terminal mode.
    # 伪终端由调用方管理，便于检查进程退出后的最终输出及终端模式恢复情况。
    with subprocess.Popen(args, cwd=root, env=env, stdin=slave, stderr=slave,
                          stdout=slave if stdout is None else stdout) as process:
        try:
            yield process
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)


def send_line(master, text):
    os.write(master, (text + "\n").encode())


def read_until(master, marker="mint> ", timeout=5):
    deadline = time.monotonic() + timeout
    output = b""
    while marker.encode() not in output:
        left = deadline - time.monotonic()
        if left <= 0 or not select.select([master], [], [], left)[0]:
            raise AssertionError(f"Timed out waiting for {marker!r}, received {output!r}")
        output += os.read(master, 4096)
    return output.decode()
