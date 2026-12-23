"""Verify truncated command spill retrieval and interactive /jobs lifecycle.
验证截断命令输出归档读取以及交互式 /jobs 生命周期。
"""

import os
import time

from support.cli import responses_env
from support.approvals import approval_process, confirm
from support.loopback import run_scripted
from support.responses import MESSAGE, call, check_replay, completed
from support.terminal import read_until, send_line, terminal, terminal_process


def test_spill_and_jobs_cli(mint, root, server):
    env = responses_env(root, server, PATH=os.defpath, TERM="dumb")

    # Part 1: Truncated run_command output archives full text and read_spill retrieves the middle.
    # 第一部分：被截断的 run_command 输出会归档全文，read_spill 可分页取回中间内容。
    marker = "MIDDLE_SPILL_TOKEN_777"
    (root / "big.txt").write_bytes(b"A" * 6000 + marker.encode() + b"B" * 6000)
    cmd_call = call("run1", "run_command", command="cat big.txt", timeout_seconds=5)
    spill_call = call("spill1", "read_spill", id="spill-1", offset=4096, limit=4096)
    server.calls, server.replies = [], [completed(cmd_call), completed(spill_call), completed(MESSAGE)]
    with approval_process([mint, "--shell", "inspect"], root, env) as (master, proc):
        confirm(master, root, cmd_call)
        send_line(master, "run")
        stdout, _ = proc.communicate(timeout=10)
        assert proc.returncode == 0 and stdout == b"found it\n", stdout

    first_req, second_req, third_req = [body for _, _, body in server.calls]
    assert "read_spill" in {t["name"] for t in first_req["tools"]}
    run_outputs = check_replay(first_req["input"], second_req["input"], [cmd_call])
    assert "spill_id=spill-1" in run_outputs["run1"] and marker not in run_outputs["run1"]
    spill_outputs = check_replay(second_req["input"], third_req["input"], [spill_call])
    assert marker in spill_outputs["spill1"], spill_outputs

    # An interactive terminal alone must never grant command execution.
    # 仅使用交互式终端不能获得命令执行权限。
    server.calls, server.replies = [], []
    with terminal() as (master, slave), terminal_process([mint], root, env, slave) as proc:
        read_until(master)
        send_line(master, "/jobs run printf blocked")
        assert "Restart with --shell" in read_until(master)
        send_line(master, "/jobs")
        assert "No background jobs." in read_until(master)
        send_line(master, "/exit")
        assert proc.wait(timeout=5) == 0 and not server.calls

    # Interactive /jobs start, list, output, stop, and exit cleanup.
    # 交互式 /jobs 启动、列表、查看输出、停止及退出清理。
    with terminal() as (master, slave):
        with terminal_process([mint, "--shell"], root, env, slave) as proc:
            read_until(master)
            send_line(master, "/jobs")
            out = read_until(master)
            assert "No background jobs." in out, out

            send_line(master, "/jobs run printf job-ok; sleep 30")
            preview = read_until(master, "Run this command? [run/N] ")
            assert "Mode: background job" in preview and "Policy:" in preview, preview
            send_line(master, "run")
            started = read_until(master)
            assert "Started background job job-1." in started, started

            send_line(master, "/jobs")
            listed = read_until(master)
            assert "job-1" in listed and "running" in listed, listed

            # Poll briefly until the shell child flushes stdout into the job buffer.
            # 短暂轮询，等待子进程将标准输出写入任务缓冲区。
            job_out = ""
            for _ in range(40):
                send_line(master, "/jobs output job-1")
                job_out = read_until(master)
                if "job-ok" in job_out:
                    break
                time.sleep(0.025)
            assert "job-ok" in job_out, job_out

            send_line(master, "/jobs stop job-1")
            stopped = read_until(master)
            assert "Stopped job-1." in stopped, stopped

            send_line(master, "/exit")
            assert proc.wait(timeout=10) == 0
    assert not server.calls


if __name__ == "__main__":
    run_scripted(test_spill_and_jobs_cli)
