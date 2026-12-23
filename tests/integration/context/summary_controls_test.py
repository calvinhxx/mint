"""Check automatic summaries and local history controls in a saved conversation.
在已保存会话中检查自动摘要及本地历史控制。
"""

import json

from support.cli import responses_env
from support.loopback import run_scripted
from support.responses import KEY, answer
from support.terminal import read_until, send_line, terminal, terminal_process


def test_summary_controls(mint, root, server):
    store = root / "store"
    env = responses_env(root, server, MINT_HOME=str(store), TERM="dumb", MINT_MODELS_DEV="off",
                        MINT_PRICE_PER_MTOK="1,0.1,2", MINT_CONTEXT_TOKENS="32768")
    server.calls, server.replies = [], []
    marker = "NORTH-73"

    with terminal() as (master, slave):
        def send(line, reply=None, note=None, *, pressure=False):
            count = len(server.calls)
            if reply is not None:
                code, response = answer(reply)
                if pressure:
                    response["usage"] = dict(response["usage"], input_tokens=26000, total_tokens=26100)
                server.replies.append((code, response))
            if note is not None:
                server.replies.append(answer(note))
            send_line(master, line)
            output = read_until(master)
            assert not server.replies and len(server.calls) == count + (reply is not None) + (note is not None), (line, output)
            assert KEY not in output
            if reply is None and line != "/context summary":
                assert marker not in output, line
            return output

        def ask(question):
            assert "done" in send(question, "done")
            return json.dumps(server.calls[-1][2]["input"], ensure_ascii=False)

        with terminal_process([mint, "--session", "team"], root, env, slave) as process:
            read_until(master)
            ask("Decision: The project code must remain " + marker + ".")
            for i in range(1, 12):
                ask(f"follow-up-{i}")
            assert "No stored summary" in send("/context summary")
            status = send("/context")
            assert "History 12 exchanges" in status and "Replay 12 (auto)" in status, status
            assert "Window 32768 tokens " in status and "(fallback)" not in status, status
            send("pressure-boundary", "done", pressure=True)
            status = send("/context")
            assert "Stored summary" in status and "older exchanges" in status and "bytes" in status, status
            assert marker in send("/context summary")
            assert "pressure-boundary" in send("/history")

            # An explicit limit suppresses stored notes, even when every retained pair fits.
            # 即使保留的问答都在回放上限内，显式设置上限仍不发送存档摘要。
            assert "Excluded by /context keep" in send("/context keep 4096")
            limited = ask("recent-only")
            assert marker not in limited and "pressure-boundary" in limited
            assert marker in send("/context summary")
            assert "Excluded by /context keep" in send("/context keep 0")
            isolated = ask("isolated")
            assert marker not in isolated and "recent-only" not in isolated
            assert "Eligible for replay" in send("/context reset")
            restored = ask("normal")
            assert marker in restored and "isolated" in restored
            send("/new")
            assert "No stored summary" in send("/context summary")
            assert "/context summary" in send("/resume team")
            assert marker in send("/context summary")

            # Simulate a concurrent writer and confirm the rejected clear preserves both copies.
            # 模拟并发写入，检查清除失败后内存摘要和已保存的摘要均保持原样。
            saved, = (store / "sessions").rglob("*.json")
            snapshot = json.loads(saved.read_bytes())
            snapshot["revision"] += 1
            saved.write_text(json.dumps(snapshot), encoding="utf-8")
            assert "changed in another process" in send("/context forget")
            assert marker in send("/context summary") and json.loads(saved.read_bytes()) == snapshot
            send("/resume team")
            assert "Stored summary cleared" in send("/context forget")
            cleared = json.loads(saved.read_bytes())
            assert "summary" not in cleared and cleared["exchanges"] == snapshot["exchanges"]
            assert cleared["revision"] == snapshot["revision"] + 1
            assert "No stored summary" in send("/context forget")
            assert json.loads(saved.read_bytes()) == cleared
            send("/resume team")
            assert "No stored summary" in send("/context summary")
            after = ask("after-forget")
            assert marker not in after and "normal" in after
            counted = json.loads(saved.read_bytes())
            counted["archived_exchanges"] = 7
            saved.write_text(json.dumps(counted), encoding="utf-8")
            send("/resume team")
            assert "Count only" in send("/context summary")
            assert "Older exchanges omitted" in ask("count-only")
            assert "Archived exchange count cleared" in send("/context forget")
            assert "archived_exchanges" not in json.loads(saved.read_bytes())

            # Only explicit semantic mode can dispatch a second request. Preview and mode changes are local.
            # 只有显式开启语义模式才会发起第二次请求。预览和模式切换均在本地完成。
            assert "Summary mode  semantic" in send("/context mode semantic")
            semantic = "semantic-note-69"
            for i in range(12):
                ask(f"short-{i}")
            assert "No stored summary" in send("/context summary")
            report = send("generate", "done", semantic, pressure=True)
            assert "Summary (included)" in report and semantic not in report
            assert semantic in send("/context summary")
            assert "Summaries (included)  Requests 1" in send("/budget")
            trace = send("/trace")
            assert "Semantic summary" in trace and semantic not in trace
            assert "Paused" in send("/context keep 12")
            assert semantic not in ask("paused")
            send("/context reset")
            for i in range(4):
                assert semantic in ask(f"after-summary-{i}")
            assert "Summaries (included)  Requests 1" in send("/budget")
            send("second-note", "done", "updated-note", pressure=True)
            assert semantic in str(server.calls[-2][2]["input"])
            assert "Summaries (included)  Requests 2" in send("/usage")
            assert "Summary mode  local" in send("/context mode local")
            assert "updated-note" not in ask("local")
            assert "updated-note" in send("/context summary")
            assert "Stored summary cleared" in send("/context forget")
            assert "summary" not in json.loads(saved.read_bytes())
            send_line(master, "/exit")
            assert process.wait(timeout=5) == 0


if __name__ == "__main__":
    run_scripted(test_summary_controls)
