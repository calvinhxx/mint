"""Exercise plan mode, stalled batches, and continuation across CLI processes.
验证规划模式、批次停滞和跨进程续跑。
"""

from functools import partial
import json

from support.chat import chat_call, chat_reply
from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.messages import reply, tool
from support.responses import answer, call, completed


def test_progress(mint, root, server):
    store = root / "state"
    run = partial(run_cli, mint, root, server, env=responses_env(root, server, MINT_HOME=str(store)))
    start = call("start", "update_plan", steps=[{"step": "Inspect source", "status": "in_progress"}],
                 explanation=None)
    (root / "sample.txt").write_text("private-file-body\n")
    read = call("r", "read_file", path="sample.txt")
    hidden = call("forbidden", "run_command", command="touch unexpected")
    draft = run("--plan", "--delegate", "--session", "proposal", "design",
                replies=[completed(start, hidden, read), answer("Change the parser")])
    assert draft.returncode == 0 and "Plan ready" in draft.stderr, draft
    for _, _, body in server.calls:
        assert {t["name"] for t in body["tools"]} == {"list_files", "find_files", "search", "read_file", "update_plan"}
    assert "Unknown tool" in str(server.calls[-1]) and not (root / "unexpected").exists()
    revised = run("--resume", "proposal", "refine", replies=[answer("Revised proposal")])
    assert revised.returncode == 0 and "Plan mode" in server.calls[0][2]["instructions"]
    assert run("--continue").returncode != 0
    assert run("--resume", "proposal", "--continue").returncode != 0
    assert run("--plan", "--hook", "pre_turn=echo bad", "design").returncode != 0

    # Repeated failures use new provider call IDs and still stop before the third dispatch.
    # 重复失败即使更换了模型调用编号，也必须在第三次调度前停止。
    miss = call("x", "read_file", path="missing")
    failures = [completed(dict(miss, call_id=str(i))) for i in range(3)]
    stuck = run("--session", "stuck", "look", replies=failures)
    assert stuck.returncode == 1 and "Task stalled" in stuck.stderr and "Task paused" in stuck.stderr, stuck
    assert "made no progress" in str(server.calls[-1][2]["input"])
    assert stuck.stderr.count("read_file missing") == 2, stuck
    assert "task paused" in run("--sessions").stdout
    assert run("--resume", "stuck", "unrelated", replies=[answer("other answer")]).returncode == 0
    fixed = run("--resume", "stuck", "--continue", replies=[completed(read), answer("done")])
    assert fixed.returncode == 0 and "Interrupted task" in str(server.calls[0][2]["input"]), fixed
    assert run("--resume", "stuck", "--continue").returncode != 0

    # Each protocol must preserve the failed tool result when adding the recovery hint.
    # 每个协议附加恢复提示时都必须保留原始失败结果。
    base = f"http://127.0.0.1:{server.server_port}"
    messages = {"MINT_PROVIDER": "anthropic", "ANTHROPIC_BASE_URL": base,
                "ANTHROPIC_MODEL": "claude-test", "ANTHROPIC_API_KEY": "mock-anthropic-key"}
    calls = [reply(tool(f"miss{n}", "read_file", path="missing"), stop="tool_use") for n in range(2)]
    changed = run("inspect", extra_env=messages,
                  replies=[*calls, reply({"type": "text", "text": "blocked"})])
    assert changed.returncode == 0, changed
    result, hint = server.calls[-1][2]["messages"][-1]["content"]
    assert result["tool_use_id"] == "miss1" and result["is_error"] and "made no progress" in hint["text"]
    chat = {"MINT_PROVIDER": "openai-chat", "MINT_CHAT_BASE_URL": base + "/v1",
            "MINT_CHAT_MODEL": "chat-test", "MINT_CHAT_API_KEY": "mock-chat-key"}
    calls = [chat_reply(tool_calls=[chat_call(f"miss{n}", "read_file", miss["arguments"])],
                        finish="tool_calls") for n in range(2)]
    assert run("inspect", extra_env=chat, replies=[*calls, chat_reply("blocked")]).returncode == 0
    result, hint = server.calls[-1][2]["messages"][-2:]
    assert result["tool_call_id"] == "miss1" and "made no progress" in hint["content"]

    # Fresh reads count as progress without silently changing plan status.
    # 不同的读取属于有效进展，不能隐式改变计划状态。
    calls = [completed(start)]
    for index in range(4):
        (root / f"page{index}").write_text("data")
        calls.append(completed(call(f"page{index}", "read_file", path=f"page{index}")))
    stale = run("study", replies=[*calls, answer("findings")])
    assert stale.returncode == 0 and stale.stderr.count("three batches") == 1, stale
    assert "three batches" in str(server.calls[-1][2]["input"])

    for code in (429, 503):
        name = "retry" + str(code)
        (root / "sample.txt").write_text("private-file-body")
        interrupted = run("--session", name, "inspect @sample.txt", replies=[completed(start, read), (code, {})])
        assert interrupted.returncode == 1 and "Task paused" in interrupted.stderr, interrupted
        saved = next(p for p in (store / "sessions").rglob("*.json") if json.loads(p.read_text())["name"] == name)
        data = json.loads(saved.read_text())
        assert data["exchanges"] == [] and "private-file-body" not in saved.read_text()
        assert data["paused_task"]["plan"]["steps"][0]["ok"] == 1
        (root / "sample.txt").write_text("changed-on-disk")
        again = run("--resume", name, "--continue", replies=[answer("inspected")])
        assert again.returncode == 0 and "changed-on-disk" in str(server.calls[0][2]["input"]), again
        assert "paused_task" not in json.loads(saved.read_text())
        data["paused_task"]["actions"] = ["run a command"]
        saved.write_text(json.dumps(data))
        assert run("--resume", name, "--continue").returncode != 0

    quota = run("--session", "budgeted", "inspect", replies=[completed(read)],
                extra_env={"MINT_TURN_OUTPUT_TOKENS": "100"})
    assert quota.returncode == 1 and "Task paused" in quota.stderr, quota
    assert run("--resume", "budgeted", "--continue", replies=[answer("recovered")]).returncode == 0
    planning = run("--plan", "--session", "research", "--json", "plan task",
                   replies=[completed(start), (429, {})])
    assert planning.returncode == 1 and json.loads(planning.stdout.splitlines()[-1])["task_paused"]
    again = run("--resume", "research", "--continue", replies=[answer("recovered proposal")])
    assert again.returncode == 0 and "Plan mode" in server.calls[0][2]["instructions"], again
    assert "plan pending" in run("--sessions").stdout


if __name__ == "__main__":
    run_scripted(test_progress)
