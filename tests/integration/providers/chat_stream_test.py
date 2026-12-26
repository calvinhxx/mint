"""Exercise OpenAI Chat Completions streaming over loopback and a pseudo-terminal.
通过本地回环连接和伪终端验证 OpenAI Chat Completions 流式响应。
"""

from functools import partial
from http.server import BaseHTTPRequestHandler
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

from support.loopback import ThreadingHTTPServer, serving
from support.terminal import read_until, send_line, terminal, terminal_process


class Endpoint(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def chunk(self, payload):
        raw = payload if isinstance(payload, str) else json.dumps(payload, ensure_ascii=False)
        wire = f"data: {raw}\r\n\r\n".encode()
        # Split inside the first UTF-8 character and before the final LF.
        # 在首个多字节字符内部以及末尾换行之前拆分 SSE 帧。
        marker = "提前".encode()
        if marker in wire:
            split = wire.find(marker) + 1
            self.wfile.write(wire[:split])
            self.wfile.write(wire[split:-1])
            self.wfile.write(wire[-1:])
        else:
            self.wfile.write(wire)
        self.wfile.flush()

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.requests.append(body)
        try:
            self.stream(body)
        except ConnectionError:
            pass

    def stream(self, body):
        raw_content = body["messages"][-1]["content"]
        prompt = raw_content[0]["text"] if isinstance(raw_content, list) else raw_content
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        if prompt == "attach":
            self.chunk({"choices": [{"index": 0, "delta": {"role": "assistant", "content": '{"ok":true}'}}]})
            self.chunk({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
            self.chunk({"choices": [], "usage": {"prompt_tokens": 100, "completion_tokens": 10}})
            self.chunk("[DONE]")
            return
        if prompt == "inspect":
            self.chunk({"choices": [{"index": 0, "delta": {"role": "assistant", "reasoning_content": "private-thought"}}]})
            self.chunk({"choices": [{"index": 0, "delta": {"content": "提前"}}]})
            if not self.server.visible.wait(12):
                return
            self.chunk({"choices": [{"index": 0, "delta": {"content": "显示"}}]})
            self.chunk({"choices": [{"index": 0, "delta": {"tool_calls": [
                {"index": 0, "id": "call_read", "type": "function",
                 "function": {"name": "read_file", "arguments": '{"pa'}}]}}]})
            self.chunk({"choices": [{"index": 0, "delta": {"tool_calls": [
                {"index": 0, "function": {"arguments": 'th":"note.txt"}'}}]}}]})
            self.chunk({"choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}]})
            self.chunk({"choices": [], "usage": {
                "prompt_tokens": 1000, "prompt_tokens_details": {"cached_tokens": 300},
                "completion_tokens": 100, "total_tokens": 1100}})
            self.chunk("[DONE]")
            return
        if isinstance(prompt, str) and prompt == "1: file-evidence\n":
            self.chunk({"choices": [{"index": 0, "delta": {"role": "assistant", "content": "检查完成"}}]})
            self.chunk({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
            self.chunk({"choices": [], "usage": {
                "prompt_tokens": 1000, "prompt_tokens_details": {"cached_tokens": 300},
                "completion_tokens": 100, "total_tokens": 1100}})
            self.chunk("[DONE]")
            return
        if prompt == "truncated":
            self.chunk({"choices": [{"index": 0, "delta": {"content": "partial"}}]})
            self.chunk({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
            return
        if prompt == "no-finish":
            self.chunk({"choices": [{"index": 0, "delta": {"content": "partial"}}]})
            self.chunk("[DONE]")
            return
        if prompt == "error-event":
            self.chunk({"error": {"message": "private-error"}})
            return
        if prompt == "gap-index":
            self.chunk({"choices": [{"index": 0, "delta": {"tool_calls": [
                {"index": 1, "id": "c1", "type": "function", "function": {"name": "read_file", "arguments": "{}"}}]}}]})
            self.chunk({"choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}]})
            self.chunk("[DONE]")
            return
        if prompt in ("provisional", "decreasing", "rising"):
            # A provisional count cannot settle a request. A lower final count cannot hide an overrun.
            # 临时用量不能结算请求。末尾较低的计数不能掩盖此前的超限。
            first = 100001 if prompt == "decreasing" else 800
            self.chunk({"choices": [{"index": 0, "delta": {"content": "partial"}}],
                        "usage": {"prompt_tokens": first, "completion_tokens": 1}})
            self.chunk({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
            if prompt != "provisional":
                self.chunk({"choices": [], "usage": {"prompt_tokens": 1000, "completion_tokens": 20}})
            self.chunk("[DONE]")
            return
        if prompt == "over-cap":
            self.chunk({"choices": [{"index": 0, "delta": {"content": "x"}}]})
            self.chunk({"choices": [], "usage": {"prompt_tokens": 100, "completion_tokens": 101}})
            return
        self.chunk("{broken-json")


def exercise(mint, root, server, master, slave):
    until = partial(read_until, master)
    env = {"HOME": root, "PATH": root, "MINT_CHAT_API_KEY": "fake-chat-key",
           "MINT_CHAT_BASE_URL": f"http://127.0.0.1:{server.server_port}/v1",
           "MINT_CHAT_MODEL": "chat-test", "MINT_PRICE_PER_MTOK": "2,0.1,10",
           "MINT_MAX_OUTPUT_TOKENS": "100"}
    (Path(root) / "note.txt").write_text("file-evidence", encoding="utf-8")
    with terminal_process([mint, "--provider", "openai-chat"], root, env, slave) as process:
        until()
        send_line(master, "inspect")
        early = until("提前")
        server.visible.set()
        output = early + until()
        assert output.count("提前显示") == output.count("检查完成") == 1, output
        assert output.count("read_file note.txt  ok") == 1 and "private-" not in output, output
        for field in ("Requests 2/8", "Input 2000/100000", "Cached 600 (30.0%)",
                      "Output 200/8192", "$0.004860", "Measured input prefix"):
            assert field in output, output
        first, second = server.requests
        assert first["stream"] is True and first["stream_options"] == {"include_usage": True}
        assert second["stream"] is True and second["stream_options"] == {"include_usage": True}
        assert second["messages"][2]["reasoning_content"] == "private-thought"
        assert second["messages"][3] == {
            "role": "tool", "tool_call_id": "call_read", "content": "1: file-evidence\n"}

        send_line(master, "provisional")
        output = until()
        assert "usage unconfirmed" in output and "Reserved Output 100" in output, output
        send_line(master, "rising")
        output = until()
        assert "Input 1000/" in output and "Output 20/" in output and "unconfirmed" not in output, output
        failures = {
            "truncated": "before completion",
            "no-finish": "before completion",
            "error-event": "reported an error",
            "gap-index": "tool call index",
            "over-cap": "exceeded",
            "decreasing": "exceeded",
            "broken": "invalid json",
        }
        for prompt, expected in failures.items():
            send_line(master, prompt)
            output = until()
            error = next((line.lower() for line in output.splitlines() if line.startswith("mint: ")), "")
            assert expected in error, (prompt, output)
            assert "private-" not in output and "read_file" not in output, output
            if prompt == "over-cap":
                assert "usage unconfirmed" in output, output
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0

    # Verify --reasoning-effort and --show-thinking --json --stream emit thinking_delta without polluting answer.
    # 验证 --reasoning-effort 与 --show-thinking --json --stream 会输出 thinking_delta 且不污染最终答案。
    server.requests.clear()
    server.visible.set()
    thought_run = subprocess.run(
        [mint, "--provider", "openai-chat", "--json", "--stream", "--reasoning-effort", "high", "--show-thinking", "inspect"],
        cwd=root, env=env, input="", encoding="utf-8", capture_output=True, timeout=10)
    assert thought_run.returncode == 0, thought_run.stderr
    assert server.requests[0]["reasoning_effort"] == "high", server.requests[0]
    events = [json.loads(line) for line in thought_run.stdout.splitlines() if line.strip()]
    assert any(ev["type"] == "thinking_delta" and "private-thought" in ev["text"] for ev in events), events
    final = events[-1]
    assert final["type"] == "result" and final["answer"] == "检查完成" and "private-thought" not in final["answer"], final

    # Verify --attach and --output-schema wire format on OpenAI Chat Completions.
    # 验证 OpenAI Chat Completions 上的 --attach 与 --output-schema 线格式。
    png_path = Path(root) / "img.png"
    pdf_path = Path(root) / "spec.pdf"
    png_path.write_bytes(b"\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR")
    pdf_path.write_bytes(b"%PDF-1.7\n")
    schema_path = Path(root) / "schema.json"
    schema = {"type": "object", "properties": {"ok": {"type": "boolean"}},
              "required": ["ok"], "additionalProperties": False}
    schema_path.write_text(json.dumps(schema), encoding="utf-8")
    server.requests.clear()
    mm_run = subprocess.run(
        [mint, "--provider", "openai-chat", "--json", "--stream",
         "--attach", str(png_path), "--attach", str(pdf_path),
         "--output-schema", str(schema_path), "attach"],
        cwd=root, env=env, input="", encoding="utf-8", capture_output=True, timeout=10)
    assert mm_run.returncode == 0, mm_run
    mm_events = [json.loads(line) for line in mm_run.stdout.splitlines() if line.strip()]
    assert json.loads(mm_events[-1]["answer"]) == {"ok": True}, mm_events
    req = server.requests[0]
    assert req["response_format"] == {
        "type": "json_schema",
        "json_schema": {"name": "mint_output", "schema": schema, "strict": True},
    }, req
    blocks = req["messages"][-1]["content"]
    assert blocks[1]["type"] == "image_url" and blocks[1]["image_url"]["url"].startswith("data:image/png;base64,")
    assert blocks[2]["type"] == "file" and blocks[2]["file"]["filename"] == "spec.pdf"


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as root, ThreadingHTTPServer(("127.0.0.1", 0), Endpoint) as server:
        server.requests, server.visible = [], threading.Event()
        with serving(server), terminal() as (master, slave):
            try:
                exercise(Path(sys.argv[1]).resolve(), root, server, master, slave)
            finally:
                server.visible.set()
