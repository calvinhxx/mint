"""Check read-only delegation and shared usage against a loopback provider.
通过本地回环服务验证只读委派和共享用量统计。
"""

import json

from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.responses import CALL, KEY, MESSAGE, REASONING, answer, call, check_replay, completed


def test_delegation(mint, root, server):
    store = root / "state"
    env = responses_env(root, server, MINT_HOME=str(store))
    task = "private-task 检查文件"
    summary = "private-summary"
    private = (KEY, "private-task", summary, "private-progress", "private-evidence", "private-replay")

    def run(args, *replies):
        result = run_cli(mint, root, server, *args, env=env, replies=replies)
        assert result.returncode == 0 and result.stdout == "found it\n", result
        assert all(token not in result.stderr for token in private), result.stderr
        for path, auth, body in server.calls:
            assert path == "/v1/responses" and auth == f"Bearer {KEY}"
            assert body["model"] == "mint-test" and body["store"] is False
        return result.stderr, [body for _, _, body in server.calls]

    end = completed(MESSAGE)
    delegate = call("job", "delegate_task", task=task)

    def disabled(*args):
        log, (before, after) = run(args, completed(delegate), end)
        assert "delegate_task" not in {tool["name"] for tool in before["tools"]}
        assert check_replay(before["input"], after["input"], [delegate])["job"].startswith("Tool error:")
        assert "subagent 1" not in log and "Requests 2/8" in log

    disabled("inspect")
    plan = call("plan", "update_plan", steps=[{"step": "parent-plan", "status": "in_progress"}],
                explanation=None)
    run(("--session", "work", "parent-history"), completed(plan), end)
    (root / "note.txt").write_text("shared-file", encoding="utf-8")
    (root / "child.txt").write_text("private-evidence", encoding="utf-8")

    # Reuse IDs across contexts and read the same file before, during and after delegation.
    # 在不同上下文中复用调用标识，分别在委派前、子任务中和委派后读取同一文件。
    parent = [dict(REASONING, encrypted_content="parent-replay"), CALL]
    dispatch = [delegate, dict(CALL, call_id="repeat")]
    forged = call("plan", "update_plan", steps=[{"step": "forged", "status": "completed"}], explanation=None)
    forbidden = [forged, delegate,
                 call("edit", "edit_file", path="note.txt", old_text="shared-file", new_text="changed"),
                 call("run", "run_command", command="true")]
    child = [dict(REASONING, encrypted_content="private-replay"),
             dict(MESSAGE, content=[{"type": "output_text", "text": "private-progress"}]),
             CALL, *forbidden, call("extra", "read_file", path="child.txt")]
    log, (start, prior, first, second, final) = run(
        ("--delegate", "--resume", "work", "parent-question"),
        completed(*parent), completed(*dispatch), completed(*child), answer(summary), end)
    tool, = [t for t in start["tools"] if t["name"] == "delegate_task"]
    assert tool["strict"] and tool["parameters"]["required"] == ["task"]
    assert tool["parameters"]["properties"]["task"]["type"] == "string"
    assert "parent-history" in str(start["input"]) and "parent-plan" in str(start["input"])
    assert check_replay(start["input"], prior["input"], parent)["call_1"] == "1: shared-file\n"
    assert first["input"] == [{"role": "user", "content": task}]
    for body in (first, second):
        assert body["prompt_cache_key"] == "mint-subagent-v1" and not body.get("stream")
        assert {t["name"] for t in body["tools"]} == {"read_file", "find_files", "list_files", "search"}
        assert "parent-" not in str(body["input"])
    outputs = check_replay(first["input"], second["input"], child)
    assert outputs["call_1"] == "1: shared-file\n" and outputs["extra"] == "1: private-evidence\n"
    assert all(outputs[item["call_id"]] == "Tool error: Unknown tool" for item in forbidden)
    assert (root / "note.txt").read_text(encoding="utf-8") == "shared-file"
    assert check_replay(prior["input"], final["input"], dispatch) == {
        "job": summary, "repeat": "Reused result from call_id=call_1."}
    assert start["prompt_cache_key"] == final["prompt_cache_key"] != first["prompt_cache_key"]
    for field in ("subagent 1", "Requests 5/8", "Input 5000/100000", "Cached 2000 (40.0%)",
                  "Output 500/8192", "$0.004650"):
        assert field in log, log

    # Only the parent's completed exchanges and plan survive a process restart.
    # 跨进程恢复时仅保留主代理的完整问答和计划。
    saved, = (store / "sessions").rglob("*.json")
    state = json.loads(saved.read_bytes())
    assert all(token not in str(state) for token in private)
    assert len(state["exchanges"]) == 2 and state["plan"]["steps"][0]["step"] == "parent-plan"
    disabled("--resume", "work", "continue")

    # Bad arguments are local tool errors. A large report must remain valid UTF-8 after truncation.
    # 非法参数只返回本地工具错误。过长的报告截断后仍须保持有效的 UTF-8。
    invalid = [call(str(i), "delegate_task", task=value) for i, value in enumerate(
        [None, " ", "\n\t", "x" * 2049, "a\x00b", "x\u202e", 1])]
    invalid.append(call("extra", "delegate_task", task="work", tools=["run_command"]))
    log, (start, _, final) = run(("--delegate", "inspect"), completed(*invalid, delegate),
                                answer("📖" * 1100), end)
    results = check_replay(start["input"], final["input"], [*invalid, delegate])
    assert all(results[job["call_id"]].startswith("Tool error:") for job in invalid)
    assert results["job"].endswith("[subagent report truncated]") and len(results["job"].encode()) <= 4096
    assert "subagent 2" not in log

    # Reused call IDs, cached reads and replay data must remain isolated across two children.
    # 即使两个子代理使用相同调用标识，读取缓存和回放数据也必须彼此隔离。
    other = call("job2", "delegate_task", task="another task")
    log, (start, a, b, c, d, final) = run(("--delegate", "inspect"), completed(delegate, other),
                                         completed(CALL), answer("report-one"),
                                         completed(CALL), answer("report-two"), end)
    assert c["input"] == [{"role": "user", "content": "another task"}]
    assert check_replay(a["input"], b["input"], [CALL]) == check_replay(c["input"], d["input"], [CALL]) == {
        "call_1": "1: shared-file\n"}
    assert check_replay(start["input"], final["input"], [delegate, other]) == {
        "job": "report-one", "job2": "report-two"}
    assert "subagent 2" in log and "Requests 6/8" in log and "Includes 4 subagent" in log

    # Compaction inside a child must not replace the parent's cached output with the same call ID.
    # 子代理压缩上下文时，不得替换主代理中调用标识相同的缓存内容。
    (root / "large.txt").write_text("q" * 7000, encoding="utf-8")
    (root / "large2.txt").write_text("r" * 7000, encoding="utf-8")
    env["MINT_CONTEXT_BYTES"] = "11000"
    _, (p1, p2, c1, c2, c3, p3) = run(("--delegate", "inspect"), completed(CALL), completed(*dispatch),
                                       completed(call("call_1", "read_file", path="large.txt")),
                                       completed(call("next", "read_file", path="large2.txt")),
                                       answer(summary), end)
    assert "q" * 7000 in c2["input"][-1]["output"] and "context compacted" in str(c3["input"])
    assert c1["input"] == [{"role": "user", "content": task}]
    assert check_replay(p1["input"], p2["input"], [CALL])["call_1"] == "1: shared-file\n"
    assert check_replay(p2["input"], p3["input"], dispatch)["repeat"] == "Reused result from call_id=call_1."


if __name__ == "__main__":
    run_scripted(test_delegation)
