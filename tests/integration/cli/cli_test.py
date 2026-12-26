"""Test the CLI with a local server that returns scripted Responses API replies.
使用本地服务器按预设顺序返回 Responses API 响应，测试命令行程序。
"""

import json
from http.server import BaseHTTPRequestHandler
import subprocess

from support.cli import responses_env, run_cli
from support.loopback import MAX_RESPONSE, HTTPServer, run_scripted, serving
from support.responses import (CALL, KEY, MESSAGE, REASONING, call, check_cached_prefix,
                               check_replay, check_request, completed)


def test_cli(mint, root, server):
    (root / "bin").mkdir()
    (root / "note.txt").write_text("note-945")
    (root / "other.txt").write_text("other-276")

    base = f"http://127.0.0.1:{server.server_port}/v1"

    def run(*args, stdin="", key=KEY, replies=(), url=base):
        # Use an unreachable proxy to verify that loopback requests bypass it.
        # 设置一个无法连接的代理，验证回环请求会绕过代理。
        env = responses_env(root, server, PATH=str(root / "bin"), http_proxy="http://127.0.0.1:1",
                            OPENAI_BASE_URL=url, OPENAI_API_KEY=key)
        result = run_cli(mint, root, server, *args, env=env, stdin=stdin, replies=replies, timeout=15)
        assert KEY not in result.stdout + result.stderr
        for request in server.calls:
            check_request(*request)
        check_cached_prefix(server.calls)
        return result

    assert run("--help", key=None).returncode == 0 and not server.calls
    assert run("hello", key=None).returncode != 0 and not server.calls
    oversized = run(stdin="x" * (1024 * 1024 + 1))
    assert oversized.returncode != 0 and "Input exceeds 1 MiB" in oversized.stderr and not server.calls
    assert run("hello", key="test\r\nX-Header: bad").returncode != 0 and not server.calls
    for url in (base.replace("/v1", ":bad"), base.replace("://", "://user@"),
                base + "?debug=1", base + "#fragment"):
        assert run("hello", url=url).returncode != 0 and not server.calls
    redirected = run("hello", replies=[(307, {})])
    assert redirected.returncode != 0 and not redirected.stdout and len(server.calls) == 1
    for status in (400, 422):
        bad = run("gateway", replies=[(status, {})])
        assert bad.returncode and "openai-compatible" in bad.stderr and str(status) in bad.stderr
        assert len(server.calls) == 1
    for reply in [(200, "oversized"), (500, "oversized-no-length")]:
        result = run("hello", replies=[reply])
        assert result.returncode != 0 and not result.stdout and "exceeds 16 MiB" in result.stderr
    at_limit = json.dumps(completed(MESSAGE)[1]).encode().ljust(MAX_RESPONSE)
    result = run("hello", replies=[(200, at_limit)])
    assert result.returncode == 0 and result.stdout.strip() == "found it", result
    # Padding counts toward the HTTP limit. Only valid JSON whitespace may be removed.
    # 填充也计入 HTTP 上限，只允许移除合法的 JSON 空白字符。
    padded = json.dumps(completed(MESSAGE)[1]).encode() + b" \t\r\n"
    assert run("hello", replies=[(200, padded)]).returncode == 0
    assert run("hello", replies=[(200, padded + b"\x0c ")]).returncode != 0
    assert run("hello", replies=[(200, at_limit + b" ")]).returncode != 0

    lines = dict(MESSAGE, content=[{"type": "output_text", "text": "回答\r\n🌱\r!\x1b"}])
    result = run(stdin="解释代码\n下一行\n", replies=[completed(lines)])
    assert result.returncode == 0 and result.stdout == "回答\n🌱?!?\n", result
    for field in ("Requests 1/8", "Input 1000/100000", "Cached 400 (40.0%)",
                  "Output 100/8192", "$0.000930"):
        assert field in result.stderr, result.stderr
    assert server.calls[0][2]["input"][-1]["content"] == "解释代码\n下一行\n"
    controls = dict(MESSAGE, content=[{"type": "output_text", "text": "一\u009b二\u202e三\u2069"}])
    filtered = run("hello", replies=[completed(controls)])
    assert filtered.returncode == 0 and filtered.stdout == "一?二?三?\n", filtered

    for args, expected in [(["解释 这个", "函数"], "解释 这个 函数"), (["--", "-开头"], "-开头")]:
        result = run(*args, replies=[completed(MESSAGE)], url=base + "/")
        assert result.returncode == 0 and result.stdout.strip() == "found it", result
        assert server.calls[0][2]["input"][-1]["content"] == expected

    for args, stdin in [(["$(printf bad) ; $HOME"], ""), ([], "line-one\nline-two\n")]:
        result = run(*args, stdin=stdin, replies=[completed(REASONING, CALL), completed(MESSAGE)])
        assert result.returncode == 0, result.stderr
        assert result.stdout.strip() == "found it", result.stdout
        assert "Requests 2/8" in result.stderr and "$0.001860" in result.stderr, result.stderr
        first, second = [body["input"] for _, _, body in server.calls]
        assert all(part in json.dumps(first) for part in args or stdin.splitlines())
        assert "note-945" in check_replay(first, second, [REASONING, CALL])["call_1"]

    progress = dict(MESSAGE, content=[{"type": "output_text", "text": "looking up files"}])
    batch = [REASONING, progress, CALL,
             call("other", "read_file", path="other.txt", offset=None, limit=None),
             call("matches", "search", path=".", pattern="note-945", limit=None)]
    followup = [dict(REASONING, id="rs_2", encrypted_content="opaque2"),
                call("negative", "read_file", path="note.txt", offset=-1, limit=None),
                call("listing", "list_files", path="."),
                call("unknown", "read_file", path="other.txt", extra=True)]
    result = run("find notes", replies=[completed(*batch), completed(*followup), completed(MESSAGE)])
    assert result.returncode == 0 and result.stdout.strip() == "found it", result
    assert "looking up files" in result.stderr and "[1] search" in result.stderr
    assert "[2] list_files" in result.stderr
    first, second, third = [body["input"] for _, _, body in server.calls]
    outputs = check_replay(first, second, batch)
    assert "note-945" in outputs["call_1"] and "other-276" in outputs["other"]
    assert "note.txt" in outputs["matches"] and "note-945" in outputs["matches"]
    outputs = check_replay(second, third, followup)
    assert "note.txt" in outputs["listing"] and "other.txt" in outputs["listing"]
    assert all(outputs[k].startswith("Tool error") for k in ("negative", "unknown"))

    (root / "long.txt").write_text("padding line for test\n" * 900 + "MARKER\n答案\n", encoding="utf-8")
    locate = call("locate", "search", path=".", pattern="MARKER", limit=5)
    read = call("page", "read_file", path="long.txt", offset=901, limit=2)
    result = run("locate the answer", replies=[completed(locate), completed(read), completed(MESSAGE)])
    assert result.returncode == 0, result.stderr
    first, second, third = [body["input"] for _, _, body in server.calls]
    assert "long.txt:901: MARKER" in check_replay(first, second, [locate])["locate"]
    assert check_replay(second, third, [read])["page"] == "901: MARKER\n902: 答案\n"

    bad = [call(str(i), "read_file", path="note.txt", limit=value)
           for i, value in enumerate([0, 201, 1.5, True, "2", 10**20, [], {}, 2**63 - 1, 2**63])]
    result = run("bad limits", replies=[completed(*bad), completed(MESSAGE)])
    assert result.returncode == 0
    first, second = [body["input"] for _, _, body in server.calls]
    errors = check_replay(first, second, bad)
    assert all(v.startswith("Tool error") for v in errors.values())
    assert "between" in errors["8"] and "must be an integer" in errors["9"]

    def finish_after(*rounds):
        result = run("finish", replies=[*rounds, completed(MESSAGE)])
        assert result.returncode == 0 and result.stdout.strip() == "found it", result
        assert len(server.calls) == len(rounds) + 1
        assert all(req["parallel_tool_calls"] for _, _, req in server.calls[:-1])
        final = server.calls[-1][2]
        assert final["tool_choice"] == "none" and not final["parallel_tool_calls"]
        assert final["input"][-1]["type"] == "function_call_output"
        return [req["input"] for _, _, req in server.calls]

    # Read different pages to reach the request limit without triggering early reuse.
    # 读取不同的页面，确保触发的是请求次数上限，避免因复用结果而提前结束。
    pages = [call(str(i), "read_file", path="long.txt", offset=i, limit=1) for i in range(1, 8)]
    inputs = finish_after(*(completed(page) for page in pages))
    assert inputs[-1][-1]["output"].startswith("7: padding line for test")

    # Omitted, null and explicit default arguments identify the same read.
    # 省略参数、传入 null 或显式传入默认值都对应同一次读取。
    repeated = [call("again", "read_file", path="note.txt", limit=None, offset=None),
                call("defaults", "read_file", path="note.txt", offset=1, limit=100)]
    first, second, third = finish_after(completed(CALL), completed(*repeated))
    assert check_replay(first, second, [CALL]) == {"call_1": "1: note-945\n"}
    outputs = check_replay(second, third, repeated)
    assert all(text == "Reused result from call_id=call_1." for text in outputs.values())

    # Repeated calls still consume the entire batch budget but return the file only once.
    # 批内重复调用仍计入调用总数，但只返回一次文件内容。
    calls = [call(str(i), "read_file", path="note.txt") for i in range(16)]
    first, second = finish_after(completed(*calls))
    outputs = check_replay(first, second, calls)
    assert outputs["0"] == "1: note-945\n"
    assert all(outputs[str(i)] == "Reused result from call_id=0." for i in range(1, 16))

    result = run("ignore restriction", replies=[completed(*calls), completed(CALL)])
    assert result.returncode != 0 and "[2]" not in result.stderr and len(server.calls) == 2

    duplicate = call("call_1", "list_files", path=".")
    missing_id = {k: v for k, v in duplicate.items() if k != "call_id"}
    for invalid in (duplicate, missing_id, dict(duplicate, call_id="bad", arguments="{")):
        result = run("reject batch", replies=[completed(CALL, invalid)])
        assert result.returncode != 0 and not result.stdout and len(server.calls) == 1
        # Reject the batch before logging or executing the valid first call.
        # 在记录或执行第一个有效调用之前，拒绝整批请求。
        assert "note.txt" not in result.stderr

    for reply in [(401, {"error": {"message": f"private-error-text {KEY}"}}),
                  (200, b"not json"), (200, {"status": "incomplete", "output": [MESSAGE]})]:
        result = run("hello", replies=[reply])
        assert result.returncode != 0 and not result.stdout
        assert "private-error-text" not in result.stderr
    result = run("hello", replies=[(200, {"status": None, "output": [MESSAGE]})])
    assert result.returncode != 0 and "incomplete model response" in result.stderr

    # Verify transient HTTP failures retry with Retry-After and charge one request budget.
    # 验证瞬态 HTTP 失败按 Retry-After 重试且只扣减一次请求预算。
    attempts = []

    class RetryHandler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            raw = self.rfile.read(int(self.headers["Content-Length"]))
            attempts.append(raw)
            if len(attempts) == 1:
                self.send_response(429)
                self.send_header("Retry-After", "0")
                self.end_headers()
            elif len(attempts) == 2:
                self.send_response(503)
                self.end_headers()
            else:
                body = json.dumps(completed(MESSAGE)[1]).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

    with HTTPServer(("127.0.0.1", 0), RetryHandler) as retry_server, serving(retry_server):
        env = responses_env(root, retry_server, MINT_MAX_RETRIES="2")
        retried = subprocess.run([mint, "hello"], cwd=root, env=env, input="",
                                 encoding="utf-8", capture_output=True, timeout=15)
        assert retried.returncode == 0 and retried.stdout.strip() == "found it", retried
        assert len(attempts) == 3 and attempts[0] == attempts[1] == attempts[2], len(attempts)
        assert "Requests 1/8" in retried.stderr, retried.stderr
        assert "Retry 2  HTTP 429" in retried.stderr and "Retry 3  HTTP 503" in retried.stderr
        attempts.clear()
        events = subprocess.run([mint, "--json", "--trace", "hello"], cwd=root, env=env, input="",
                                encoding="utf-8", capture_output=True, timeout=15, check=True)
        retries = [event for event in map(json.loads, events.stdout.splitlines())
                   if event["type"] == "inference_retry"]
        assert len(retries) == 2, retries
        assert (retries[0]["http_status"], retries[0]["next_attempt"], retries[0]["delay_ms"]) == (429, 2, 0)
        assert retries[1]["http_status"] == 503 and retries[1]["next_attempt"] == 3
        assert 500 <= retries[1]["delay_ms"] <= 625, retries[1]
        assert "Retry  attempt=3" in events.stderr

    # Verify allowlisted error classifications and safe request_id reporting without leaking error.message.
    # 验证白名单错误分类与安全 request_id 输出，且不泄露原始 error.message。
    error_cases = [
        (429, {"error": {"code": "insufficient_quota", "message": "secret-quota-msg"}}, "insufficient_quota", "req_q1"),
        (403, {"error": {"message": "secret-403-msg"}}, "access denied (403)", "req_f1"),
        (400, {"error": {"code": "context_length_exceeded", "message": "secret-ctx-msg"}}, "context_length_exceeded", "req_c1"),
        (404, {"error": {"code": "model_not_found", "message": "secret-model-msg"}}, "model_not_found", "req_m1"),
    ]
    class ErrorHandler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            self.rfile.read(int(self.headers["Content-Length"]))
            status, payload, _, req_id = self.server.current
            self.server.hits += 1
            body = json.dumps(payload).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("x-request-id", req_id)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    with HTTPServer(("127.0.0.1", 0), ErrorHandler) as err_server, serving(err_server):
        err_env = responses_env(root, err_server, MINT_MAX_RETRIES="2")
        for case in error_cases:
            err_server.current = case
            err_server.hits = 0
            res = subprocess.run([mint, "hello"], cwd=root, env=err_env, input="",
                                 encoding="utf-8", capture_output=True, timeout=10)
            assert res.returncode != 0 and err_server.hits == 1, (case, res, err_server.hits)
            assert case[2] in res.stderr and f"[request_id={case[3]}]" in res.stderr, (case, res.stderr)
            if case[2] == "context_length_exceeded":
                assert "/context compact" in res.stderr
            assert "secret-" not in res.stderr, res.stderr

    # Verify OpenAI Responses sends reasoning effort and summary controls when requested.
    # 验证 OpenAI Responses 在指定参数时发送 reasoning effort 与 summary 配置。
    server.calls, server.replies = [], [completed(MESSAGE)]
    reasoned = subprocess.run([mint, "--reasoning-effort", "high", "--show-thinking", "--json", "--stream", "hello"],
                              cwd=root, env=responses_env(root, server), input="",
                              encoding="utf-8", capture_output=True, timeout=10)
    assert reasoned.returncode == 0, reasoned.stderr
    assert server.calls[0][2]["reasoning"] == {"effort": "high", "summary": "auto"}, server.calls[0][2]

    # Verify --attach sends input_image/input_file alongside AGENTS.md project guidance.
    # 验证 --attach 在存在 AGENTS.md 时能正确发送 input_image/input_file 并保留项目指引。
    png_path = root / "pixel.png"
    pdf_path = root / "doc.pdf"
    png_path.write_bytes(b"\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR")
    pdf_path.write_bytes(b"%PDF-1.7\n")
    (root / "AGENTS.md").write_text("Follow repo rules.\n", encoding="utf-8")
    server.calls, server.replies = [], [completed(MESSAGE)]
    attached = subprocess.run(
        [mint, "--attach", str(png_path), "--attach", str(pdf_path), "describe files"],
        cwd=root, env=responses_env(root, server), input="",
        encoding="utf-8", capture_output=True, timeout=10)
    assert attached.returncode == 0 and attached.stdout.strip() == "found it", attached
    content = server.calls[0][2]["input"][-1]["content"]
    assert isinstance(content, list) and len(content) == 4, content
    assert content[0]["type"] == "input_text" and "AGENTS.md" in content[0]["text"], content
    assert content[1] == {"type": "input_text", "text": "describe files"}, content
    assert content[2]["type"] == "input_image" and content[2]["image_url"].startswith("data:image/png;base64,")
    assert content[3]["type"] == "input_file" and content[3]["filename"] == "doc.pdf" and \
           content[3]["file_data"].startswith("data:application/pdf;base64,")
    server.calls, server.replies = [], []
    bad_attach = subprocess.run(
        [mint, "--attach", str(root / "missing.png"), "describe"],
        cwd=root, env=responses_env(root, server), input="",
        encoding="utf-8", capture_output=True, timeout=10)
    assert bad_attach.returncode != 0 and not server.calls, bad_attach

    # Verify piped stdin combines with positional prompt while empty stdin stays a no-op.
    # 验证非空管道 stdin 与位置提示词合并，而空 stdin 保持无操作。
    server.calls, server.replies = [], [completed(MESSAGE), completed(MESSAGE)]
    piped = subprocess.run([mint, "review this"], cwd=root, env=responses_env(root, server),
                           input="diff --git a/x b/x", encoding="utf-8", capture_output=True, timeout=10)
    assert piped.returncode == 0, piped
    piped_prompt = server.calls[0][2]["input"][-1]["content"]
    piped_text = piped_prompt[-1]["text"] if isinstance(piped_prompt, list) else piped_prompt
    assert "review this" in piped_text and "diff --git a/x b/x" in piped_text, piped_prompt
    plain_empty = subprocess.run([mint, "only prompt"], cwd=root, env=responses_env(root, server),
                                 input="", encoding="utf-8", capture_output=True, timeout=10)
    assert plain_empty.returncode == 0, plain_empty
    plain_prompt = server.calls[1][2]["input"][-1]["content"]
    plain_text = plain_prompt[-1]["text"] if isinstance(plain_prompt, list) else plain_prompt
    assert plain_text == "only prompt", plain_prompt

    # Verify bare `mint serve` subcommand emits JSON error on bad flags.
    # 验证裸子命令 `mint serve` 遇到非法选项时仍输出 JSON 错误。
    bad_serve = subprocess.run([mint, "serve", "--bad-flag"], cwd=root, env=responses_env(root, server),
                               input="", encoding="utf-8", capture_output=True, timeout=5)
    assert bad_serve.returncode != 0 and not bad_serve.stderr, bad_serve
    assert json.loads(bad_serve.stdout)["type"] == "error", bad_serve.stdout

    # Verify retry-after-ms, HTTP-date Retry-After, and zero-output transient SSE response.failed retries.
    # 验证 retry-after-ms、HTTP-date Retry-After 以及零输出瞬态 response.failed SSE 重试。
    from email.utils import formatdate
    import time

    class ExtraRetryHandler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            self.rfile.read(int(self.headers["Content-Length"]))
            idx = self.server.hits
            self.server.hits += 1
            if idx == 0:
                self.send_response(429)
                self.send_header("retry-after-ms", "25")
                self.end_headers()
            elif idx == 1:
                self.send_response(429)
                self.send_header("Retry-After", formatdate(time.time() - 5, usegmt=True))
                self.end_headers()
            elif idx == 2:
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.end_headers()
                evt = {"type": "response.failed", "response": {"status": "failed", "output": [],
                       "error": {"code": "server_error", "message": "transient"},
                       "usage": {"input_tokens": 10, "output_tokens": 0, "total_tokens": 10}}}
                self.wfile.write(f"data: {json.dumps(evt)}\n\n".encode())
            else:
                body = json.dumps(completed(MESSAGE)[1]).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

    with HTTPServer(("127.0.0.1", 0), ExtraRetryHandler) as extra_srv, serving(extra_srv):
        extra_srv.hits = 0
        extra_env = responses_env(root, extra_srv, MINT_MAX_RETRIES="3")
        extra_res = subprocess.run([mint, "--json", "--stream", "hello"], cwd=root, env=extra_env,
                                   input="", encoding="utf-8", capture_output=True, timeout=15)
        assert extra_res.returncode == 0 and extra_srv.hits == 4, (extra_res, extra_srv.hits)
        extra_retries = [ev for ev in map(json.loads, extra_res.stdout.splitlines())
                         if ev["type"] == "inference_retry"]
        assert len(extra_retries) == 3, extra_retries
        assert extra_retries[0]["delay_ms"] == 25, extra_retries[0]
        assert extra_retries[1]["delay_ms"] == 0, extra_retries[1]
        assert extra_retries[2]["http_status"] == 0, extra_retries[2]


if __name__ == "__main__":
    run_scripted(test_cli)
