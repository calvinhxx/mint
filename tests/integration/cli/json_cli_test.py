"""Verify --json structured JSONL event streaming, error handling, and privacy.
验证 --json 结构化 JSONL 事件流、错误处理以及隐私边界。
"""

from http.server import BaseHTTPRequestHandler
import json
import os
import subprocess

from support.cli import isolated_env, responses_env, run_cli
from support.loopback import HTTPServer, run_scripted, serving
from support.responses import CALL, KEY, MESSAGE, REASONING, answer, answer_body, call, completed


def parse_jsonl(stdout):
    assert stdout.endswith("\n"), stdout
    lines = stdout.splitlines()
    assert lines, "expected at least one JSONL line"
    return [json.loads(line) for line in lines]


def test_json_cli(mint, root, server):
    secret_prompt = "secret-json-prompt-842"
    secret_file = "secret-json-file-319"
    (root / "note.txt").write_text(secret_file, encoding="utf-8")
    def run(*args, stdin="", key=KEY, replies=(), extra_env=None):
        env = responses_env(root, server, OPENAI_API_KEY=key)
        result = run_cli(mint, root, server, *args, env=env, replies=replies, stdin=stdin,
                         extra_env=extra_env, timeout=15)
        assert KEY not in result.stdout + result.stderr
        return result

    # One-shot tool call flow emits ordered events and one terminal result record.
    # 单次工具调用流程按顺序输出事件流和一条最终 result 记录。
    res = run("--json", secret_prompt, replies=[completed(REASONING, CALL), completed(MESSAGE)],
              extra_env={"MINT_RUN_USD": "0.05"})
    assert res.returncode == 0 and res.stderr == "", res
    records = parse_jsonl(res.stdout)
    assert all(r["schema_version"] == 1 for r in records)
    types = [r["type"] for r in records]
    for expected in ("turn_started", "inference_started", "inference_finished",
                     "tool_started", "tool_finished", "budget_updated",
                     "turn_finished", "result"):
        assert expected in types, types
    assert types[-1] == "result"
    events = records[:-1]
    for event in events:
        raw = json.dumps(event, ensure_ascii=False)
        assert secret_prompt not in raw and secret_file not in raw, raw
    tool_start = next(r for r in events if r["type"] == "tool_started")
    tool_end = next(r for r in events if r["type"] == "tool_finished")
    assert tool_start["name"] == "read_file" and tool_end["status"] == "succeeded"
    final = records[-1]
    assert final["status"] == "completed" and final["answered"] is True
    assert final["answer"] == "found it" and final["model"] == "mint-test"
    assert final["budget"]["requests"] == 2 and final["budget"]["nano_usd"] == 1860000
    assert final["run"]["limit_nano_usd"] == 50000000
    assert final["run"]["remaining_nano_usd"] == 48140000

    # A client must be able to resume the original auto-session even after a newer one was created.
    # 即使已创建更新的自动会话，客户端也必须能恢复原来的会话。
    def saved(*args):
        result = run("--json", *args, replies=[answer("ok")])
        assert result.returncode == 0, result
        return parse_jsonl(result.stdout)[-1]

    first = saved("--auto-session", "first task")
    other = saved("--auto-session", "other task")
    assert first["session"].startswith("auto-") and first["session"] != other["session"]
    resumed = saved("--resume", first["session"], "continue")
    assert resumed["session"] == first["session"] and resumed["saved_revision"] > first["saved_revision"]
    history = json.dumps(server.calls[0][2]["input"])
    assert "first task" in history and "other task" not in history

    # A generated durable session can be inspected offline without opening a provider or publishing edits.
    # 自动命名的持久化会话可离线查看，无需配置模型服务或发布编辑。
    durable_home = root / "durable-home"
    durable_home.mkdir(mode=0o700)
    storage = {"MINT_HOME": str(durable_home)}
    interrupted = run("--durable", "--plan", "--json", secret_prompt, extra_env=storage,
                      replies=[completed(CALL), (503, {})])
    assert interrupted.returncode == 1 and not interrupted.stderr, interrupted
    paused = parse_jsonl(interrupted.stdout)[-1]
    name = paused["session"]
    assert paused["task_paused"] and name.startswith("auto-") and paused["saved_revision"] > 0, paused
    snapshot, = (durable_home / "sessions").rglob("*.json")
    before = snapshot.read_bytes()
    assert json.loads(before)["paused_task"]["question"] == secret_prompt and secret_file.encode() not in before

    def inspect(*flags):
        env = isolated_env(root, MINT_PROVIDER="invalid-provider", **storage)
        inspected = run_cli(mint, root, server, "--resume", name, "--task-status", *flags, env=env)
        assert inspected.returncode == 0 and not inspected.stderr and name in inspected.stdout, inspected
        for private in (KEY, secret_prompt, secret_file, "note.txt"):
            assert private not in inspected.stdout
        return inspected.stdout

    assert "Durable recovery point" in inspect()
    status, = parse_jsonl(inspect("--json"))
    assert status["task_paused"] and status["durable"] and status["workers"] == [], status
    assert status["revision"] == paused["saved_revision"] and snapshot.read_bytes() == before
    # Continue the saved plan without launching newly configured external servers or command hooks.
    # 续跑已保存的计划时，不应启动新配置的外部服务或命令钩子。
    (durable_home / "settings.json").write_text(json.dumps({
        "hooks": {"pre_turn": "exit 1"},
        "mcp_servers": {"unused": {"command": ["mint-nonexistent-test-server"], "allowed_tools": ["inspect"]}},
    }), encoding="utf-8")
    continued = run("--json", "--resume", name, "--continue", extra_env=storage, replies=[answer("recovered")])
    assert continued.returncode == 0 and parse_jsonl(continued.stdout)[-1]["answer"] == "recovered", continued
    assert "Plan mode" in server.calls[0][2]["instructions"]
    done, = parse_jsonl(inspect("--json"))
    assert not done["task_paused"] and done["workers"] == [] and done["revision"] > status["revision"], done

    # Piped stdin works with --json and preserves UTF-8 and escaped newlines.
    # 管道输入配合 --json 正常工作，并正确转义换行和 UTF-8 内容。
    piped = run("--json", stdin="检查代码\n", replies=[answer("第一行\n第二行 🌱")])
    assert piped.returncode == 0 and piped.stderr == "", piped
    piped_records = parse_jsonl(piped.stdout)
    assert piped_records[-1]["type"] == "result"
    assert piped_records[-1]["answer"] == "第一行\n第二行 🌱"

    # Runtime failures emit valid JSONL failure/error records.
    # 运行时失败仍输出合法的 JSONL 错误或失败结果记录。
    no_key = run("--json", "hi", key=None)
    assert no_key.returncode != 0
    no_key_records = parse_jsonl(no_key.stdout)
    assert no_key_records[-1]["type"] == "result" and no_key_records[-1]["status"] == "failed"
    assert "OPENAI_API_KEY" in no_key_records[-1]["error"]

    err_500 = run("--json", "hi", replies=[(500, {"error": {"message": f"boom {KEY}"}})])
    assert err_500.returncode != 0
    err_records = parse_jsonl(err_500.stdout)
    assert err_records[-1]["type"] == "result" and err_records[-1]["status"] == "failed"
    assert "500" in err_records[-1]["error"]

    empty = run("--json", stdin="   \n")
    assert empty.returncode != 0
    empty_records = parse_jsonl(empty.stdout)
    assert empty_records == [{"schema_version": 1, "type": "error",
                              "error": "Empty prompt. Run 'mint --help' for usage."}]

    # Incompatible flag combinations are rejected as JSONL error records.
    # 不兼容的参数组合以合法 JSONL 错误记录返回。
    for bad in (("--json", "--edit", "hi"), ("--json", "--models")):
        rejected = run(*bad)
        assert rejected.returncode != 0 and rejected.stderr == "", rejected
        rej_records = parse_jsonl(rejected.stdout)
        assert len(rej_records) == 1 and rej_records[0]["type"] == "error", rej_records
    assert run("--stream", "hi").returncode != 0

    # Verify --json --stream emits text_delta records before final result.
    # 验证 --json --stream 在最终 result 之前输出 text_delta 事件。
    class StreamHandler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            assert body.get("stream") is True
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            for part in ("hello ", "stream"):
                payload = json.dumps({"type": "response.output_text.delta", "delta": part,
                                      "output_index": 0, "content_index": 0})
                self.wfile.write(f"data: {payload}\n\n".encode())
            done = json.dumps({"type": "response.completed", "response": answer_body("hello stream")})
            self.wfile.write(f"data: {done}\n\n".encode())

    with HTTPServer(("127.0.0.1", 0), StreamHandler) as stream_server, serving(stream_server):
        env = responses_env(root, stream_server)
        streamed = subprocess.run([mint, "--json", "--stream", "say hi"], cwd=root, env=env,
                                  input="", encoding="utf-8", capture_output=True, timeout=10)
        assert streamed.returncode == 0 and streamed.stderr == "", streamed
        stream_records = parse_jsonl(streamed.stdout)
        deltas = [r["text"] for r in stream_records if r["type"] == "text_delta"]
        assert deltas == ["hello ", "stream"], stream_records
        assert stream_records[-1]["type"] == "result" and stream_records[-1]["answer"] == "hello stream"

        # Verify persistent multi-turn --serve protocol (ready, ask, status, rewind, reset, error recovery, shutdown).
        # 验证持久化多轮 --serve 协议（ready、ask、status、rewind、reset、错误恢复与 shutdown）。
        serve_requests = [
            json.dumps({"id": "r1", "method": "ask", "prompt": "first turn", "stream": True}),
            json.dumps({"id": "s1", "method": "status"}),
            json.dumps({"id": "r2", "method": "ask", "prompt": "drop this turn"}),
            json.dumps({"id": "rw1", "method": "rewind", "count": 1}),
            "{broken-json",
            json.dumps({"id": "r3", "method": "ask", "prompt": "after rewind"}),
            json.dumps({"id": "rs1", "method": "reset"}),
            json.dumps({"id": "bye", "method": "shutdown"}),
        ]
        served_requests = []

        class ServeHandler(BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                served_requests.append(body)
                if body.get("stream"):
                    self.send_response(200)
                    self.send_header("Content-Type", "text/event-stream")
                    self.end_headers()
                    delta = json.dumps({"type": "response.output_text.delta", "delta": "hi",
                                        "output_index": 0, "content_index": 0})
                    done = json.dumps({"type": "response.completed", "response": answer_body("hi")})
                    self.wfile.write(f"data: {delta}\n\ndata: {done}\n\n".encode())
                else:
                    payload = json.dumps(answer_body("ok")).encode()
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(payload)))
                    self.end_headers()
                    self.wfile.write(payload)

        with HTTPServer(("127.0.0.1", 0), ServeHandler) as serve_server, serving(serve_server):
            serve_res = subprocess.run(
                [mint, "--serve"], cwd=root, env=responses_env(root, serve_server),
                input="\n".join(serve_requests) + "\n", encoding="utf-8",
                capture_output=True, timeout=15)
        assert serve_res.returncode == 0 and serve_res.stderr == "", serve_res
        s_records = parse_jsonl(serve_res.stdout)
        assert s_records[0]["type"] == "ready" and s_records[0]["exchanges"] == 0, s_records[0]
        assert any(r.get("request_id") == "r1" and r["type"] == "text_delta" for r in s_records), s_records
        assert next(r for r in s_records if r.get("request_id") == "s1")["exchanges"] == 1, s_records
        rw = next(r for r in s_records if r.get("request_id") == "rw1")
        assert rw["type"] == "ok" and rw["method"] == "rewind" and rw["exchanges"] == 1 and rw["rewound"] == 1, rw
        assert any(r["type"] == "error" for r in s_records), s_records
        assert "drop this turn" not in json.dumps(served_requests[-1]["input"]), served_requests[-1]
        assert next(r for r in s_records if r.get("request_id") == "rs1")["exchanges"] == 0, s_records
        assert s_records[-1]["type"] == "ok" and s_records[-1]["request_id"] == "bye" and s_records[-1]["method"] == "shutdown"

    # Headless --edit --permission-mode auto-edit and --shell --yes enforce deny rules without a TTY.
    # 无终端模式下 --edit --permission-mode auto-edit 和 --shell --yes 仍受拒绝规则约束。
    home = root / "perm-home"
    home.mkdir()
    (home / "settings.json").write_text(json.dumps({
        "permissions": {"deny_edits": ["locked.txt"], "deny_commands": ["echo blocked"]}
    }), encoding="utf-8")
    (root / "target.txt").write_text("alpha\nbeta\n", encoding="utf-8")
    (root / "locked.txt").write_text("keep\n", encoding="utf-8")
    perm_env = {"MINT_HOME": str(home)}
    multi_call = call("e1", "apply_edits", path="target.txt", edits=[
        {"old_text": "alpha", "new_text": "ALPHA"},
        {"old_text": "beta", "new_text": "BETA"},
    ])
    deny_edit = call("e2", "edit_file", path="locked.txt", old_text="keep", new_text="bad")
    help_text = run("--help").stdout
    if "mint --edit " in help_text:
        auto_edit = run("--json", "--edit", "--session", "edits", "--permission-mode", "auto-edit", "edit files",
                        replies=[completed(multi_call, deny_edit), answer("edited")], extra_env=perm_env)
        assert auto_edit.returncode == 0, auto_edit
        saved_edit = parse_jsonl(auto_edit.stdout)[-1]
        assert saved_edit["checkpoint_id"] == 1 and saved_edit["saved_revision"] > 0
        assert (root / "target.txt").read_text(encoding="utf-8") == "ALPHA\nBETA\n"
        assert (root / "locked.txt").read_text(encoding="utf-8") == "keep\n"
        assert "deny rule" in json.dumps(server.calls[1][2]["input"])
    else:
        blocked = run("--json", "--edit", "--permission-mode", "auto-edit", "edit files")
        assert blocked.returncode != 0 and "unavailable" in json.loads(blocked.stdout)["error"], blocked
    if "mint --shell " not in help_text:
        blocked = run("--json", "--shell", "--yes", "run checks")
        assert blocked.returncode != 0 and "unavailable" in json.loads(blocked.stdout)["error"], blocked
        return

    # Exercise the shell without triggering cmdlet discovery in the isolated Windows environment.
    # 在隔离的 Windows 环境中执行真实 Shell 命令，避免触发 cmdlet 查找。
    command = "[Console]::WriteLine('headless-ok')" if os.name == "nt" else "echo headless-ok"
    ok_cmd = call("c1", "run_command", command=command)
    deny_cmd = call("c2", "run_command", command="echo blocked now")
    yolo_res = run("--json", "--shell", "--yes", "run checks",
                   replies=[completed(ok_cmd, deny_cmd), answer("checked")], extra_env=perm_env)
    assert yolo_res.returncode == 0, yolo_res
    outputs = {item["call_id"]: item["output"] for item in server.calls[1][2]["input"]
               if item.get("type") == "function_call_output"}
    assert "Exit code: 0" in outputs["c1"] and "headless-ok" in outputs["c1"], outputs
    assert "deny rule" in outputs["c2"], outputs


if __name__ == "__main__":
    run_scripted(test_json_cli)
