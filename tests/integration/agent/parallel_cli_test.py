"""Check ordered, budgeted read batches with a loopback model.
使用本地回环模型检查批量读取的结果顺序和预算限制。
"""


from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.responses import CALL, KEY, MESSAGE, REASONING, call, check_replay, check_request, completed


def test_parallel_reads(mint, root, server):
    (root / "note.txt").write_text("private-note", encoding="utf-8")
    (root / "other.txt").write_text("first\nneedle", encoding="utf-8")
    env = responses_env(root, server)

    def run(*replies, fail=False, **settings):
        result = run_cli(mint, root, server, "inspect", env=env, replies=replies, extra_env=settings)
        assert (result.returncode != 0) == fail, result.stderr
        assert result.stdout == ("" if fail else "found it\n"), result
        assert KEY not in result.stderr and "private-note" not in result.stderr
        for request in server.calls:
            check_request(*request)
        return result.stderr, [body for _, _, body in server.calls]

    for bad in ("", "0", "-1", "9", "2.5"):
        log, _ = run(fail=True, MINT_MAX_PARALLEL_READS=bad)
        assert "MINT_MAX_PARALLEL_READS" in log

    duplicate = call("again", "read_file", path="note.txt", offset=None, limit=None)
    batch = [REASONING, CALL, call("find", "search", path=".", pattern="needle", limit=None),
             call("files", "list_files", path="."), duplicate]
    end = completed(MESSAGE)
    log, parallel = run(completed(*batch), end)
    assert "parallel reads" in log and "reused" in log, log
    assert check_replay(parallel[0]["input"], parallel[1]["input"], batch) == {
        "call_1": "1: private-note\n", "find": "other.txt:2: needle\n",
        "files": "note.txt\nother.txt\n", "again": "Reused result from call_id=call_1."}

    # The local worker limit cannot change a model request or its usage accounting.
    # 本地并发上限不应改变模型请求或用量统计。
    for limit in ("1", "2", "8"):
        trace, requests = run(completed(*batch), end, MINT_MAX_PARALLEL_READS=limit)
        assert requests == parallel
        assert ("parallel reads" in trace) == (limit != "1"), trace
        for field in ("Requests 2/8", "Input 2000/100000", "Cached 800 (40.0%)",
                      "Output 200/8192", "$0.001860"):
            assert field in log and field in trace

    # One distinct read needs no parallel group. Repeated calls still count against the limit.
    # 只有一次独立读取时无需并行调度。重复调用仍分别计入上限。
    repeats = [CALL, duplicate, call("defaults", "read_file", path="note.txt", offset=1, limit=100)]
    trace, (before, after) = run(completed(*repeats), end)
    assert "parallel reads" not in trace
    results = check_replay(before["input"], after["input"], repeats)
    assert results["again"] == results["defaults"] == "Reused result from call_id=call_1."

    trace, _ = run(completed(*batch), fail=True, MINT_MAX_CALLS="3")
    assert "Tool call limit" in trace and "Requests 1/8" in trace
    assert all(marker not in trace for marker in ("parallel reads", "[1]", "note.txt"))


if __name__ == "__main__":
    run_scripted(test_parallel_reads)
