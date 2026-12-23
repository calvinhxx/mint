"""Exercise planning, tool accounting and session recovery with a loopback model.
用本地回环模型验证任务规划、工具执行统计和会话恢复。
"""

import json

from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.responses import CALL, KEY, MESSAGE, call, check_cached_prefix, check_replay, check_request, completed


def update(identifier, steps, explanation=None):
    return call(identifier, "update_plan", steps=steps, explanation=explanation)


def check_schema(body):
    tool, = [item for item in body["tools"] if item["name"] == "update_plan"]
    schema = tool["parameters"]
    assert tool["strict"] is True and schema["additionalProperties"] is False
    assert set(schema["required"]) == set(schema["properties"]) == {"steps", "explanation"}
    assert set(schema["properties"]["explanation"]["type"]) == {"string", "null"}
    steps = schema["properties"]["steps"]
    assert steps["type"] == "array" and (steps["minItems"], steps["maxItems"]) == (1, 8)
    item = steps["items"]
    assert item["type"] == "object" and item["additionalProperties"] is False
    assert set(item["required"]) == set(item["properties"]) == {"step", "status"}
    assert item["properties"]["step"]["type"] == "string"
    assert set(item["properties"]["status"]["enum"]) == {"pending", "in_progress", "completed", "blocked"}


def test_plan(mint, root, server):
    store = root / "state"
    env = responses_env(root, server, MINT_HOME=str(store))

    def run(*replies, args=("inspect",), fail=False, **settings):
        result = run_cli(mint, root, server, *args, env=env, replies=replies, extra_env=settings)
        assert (result.returncode != 0) == fail, result.stderr
        assert result.stdout == ("" if fail else "found it\n"), result
        assert KEY not in result.stderr and "private-note" not in result.stderr
        for request in server.calls:
            check_request(*request)
        check_cached_prefix(server.calls)
        return result.stderr, [body["input"] for _, _, body in server.calls]

    end = completed(MESSAGE)
    log, (direct,) = run(end)
    check_schema(server.calls[0][2])
    assert direct == [{"role": "user", "content": "inspect"}] and "Plan " not in log

    inspect = {"step": "检查输入", "status": "in_progress"}
    verify = {"step": "Verify output", "status": "pending"}
    checked = dict(inspect, status="completed")
    active = dict(verify, status="in_progress")
    start = update("start", [inspect, verify])
    advance = update("advance", [checked, active])
    blocked = update("blocked", [checked, dict(verify, status="blocked")], "Need fixture")
    done = update("done", [checked, dict(verify, status="completed")])
    (root / "note.txt").write_text("private-note", encoding="utf-8")

    # A prewritten completion in the same batch cannot override an unseen failure.
    # 同批次内预先生成的完成状态不能盖过尚未看到的失败结果。
    batch = [start, call("missing", "read_file", path="absent.txt"), advance]
    log, (before, middle, after) = run(completed(*batch), completed(done), end)
    outputs = check_replay(before, middle, batch)
    assert outputs["advance"].startswith("Tool error:") and "failed" in outputs["advance"], outputs
    assert "2/2" in check_replay(middle, after, [done])["done"] and "failed=1" in log

    # Invalid calls cannot change the active step or interrupt the remaining batch.
    # 无效调用不能改变当前步骤，也不能中断同一批次的后续操作。
    bad = [[], [inspect, active], [inspect, dict(inspect, status="pending")],
           [dict(verify, status="blocked")], [dict(verify, status="unknown")],
           [dict(verify, ok=9)], [{"step": "missing status"}], [dict(verify, step=42)],
           [dict(verify, step=f"step {i}") for i in range(9)]]
    invalid = [update(f"bad{i}", items) for i, items in enumerate(bad)]
    first = [start, CALL, dict(start, call_id="unchanged"), *invalid,
             call("missing", "read_file", path="absent.txt")]
    second = [advance, dict(CALL, call_id="again"), blocked]
    log, (before, middle, after) = run(completed(*first), completed(*second), end,
                                       args=("--session", "work", "inspect " + "x" * 5000))
    outputs = check_replay(before, middle, first)
    assert "Plan" in outputs["start"] and "0/2" in outputs["start"]
    assert not outputs["unchanged"].startswith("Reused")
    assert all(outputs[item["call_id"]].startswith("Tool error:") for item in invalid)
    assert outputs["missing"].startswith("Tool error:") and "private-note" in outputs["call_1"]
    outputs = check_replay(middle, after, second)
    assert "1/2" in outputs["advance"] and "1/2" in outputs["blocked"]
    assert outputs["again"] == "Reused result from call_id=call_1."
    for text in ("Plan 1/2", inspect["step"], verify["step"], "Need fixture", "Requests 3/8"):
        assert text in log, log

    saved, = (store / "sessions").rglob("*.json")
    snapshot = saved.read_bytes()
    assert b"private-note" not in snapshot
    plan = json.loads(snapshot)["plan"]
    assert plan["explanation"] == "Need fixture"
    assert plan["steps"] == [dict(checked, ok=1, failed=1, reused=0),
                             dict(verify, status="blocked", ok=0, failed=0, reused=1)]

    # Resume a blocked plan even if history is shortened. Failed turns cannot overwrite it.
    # 历史压缩后仍能恢复阻塞计划。失败的提问不能覆盖已保存的计划。
    resume = ("--resume", "work", "continue")
    _, (initial, _) = run(completed(advance), (401, {}), args=resume, fail=True, MINT_CONTEXT_BYTES="4096")
    assert initial[-1] == {"role": "user", "content": "continue"}
    assert initial[-2]["role"] == "assistant" and "Need fixture" in initial[-2]["content"]
    assert verify["step"] in initial[-2]["content"] and "x" * 5000 not in str(initial)
    assert saved.read_bytes() == snapshot

    # Plan updates share the ordinary call limit. Completed plans stay out of future requests.
    # 计划更新同样计入工具调用上限。已完成的计划不再进入后续请求。
    log, (before, after) = run(completed(done), end, args=resume, MINT_MAX_CALLS="1")
    assert "2/2" in check_replay(before, after, [done])["done"] and "Plan 2/2" in log
    assert server.calls[-1][2]["tool_choice"] == "none"
    _, (later,) = run(end, args=resume)
    assert verify["step"] not in str(later) and "Need fixture" not in str(later)


if __name__ == "__main__":
    run_scripted(test_plan)
