"""Exercise native Messages streaming over a loopback connection and a pseudo-terminal.
通过本地回环连接和伪终端验证原生 Messages 流式响应。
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
from support.messages import replay, text, tool
from support.terminal import read_until, send_line, terminal, terminal_process

THINKING = {"type": "thinking", "thinking": "private-thought", "signature": "private-signature"}
REDACTED = {"type": "redacted_thinking", "data": "private-opaque"}
CALL = tool("toolu_read", "read_file", path="note.txt")


class Endpoint(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def event(self, kind, **fields):
        data = json.dumps({"type": kind, **fields}, ensure_ascii=False)
        wire = f"event: {kind}\r\ndata: {data}\r\n\r\n".encode()
        # Split inside the first UTF-8 character and between the terminating CR and LF.
        # 在首个多字节字符内部和结尾的回车换行之间拆分事件。
        split = wire.find("提前".encode()) + 1
        self.wfile.write(wire[:split])
        self.wfile.write(wire[split:-1])
        self.wfile.write(wire[-1:])

    def block(self, index, block, *deltas):
        self.event("content_block_start", index=index, content_block=block)
        for delta in deltas:
            self.event("content_block_delta", index=index, delta=delta)
            if delta.get("text") == "提前" and not self.server.visible.wait(12):
                return
        self.event("content_block_stop", index=index)

    def do_POST(self):
        size = int(self.headers["Content-Length"])
        self.server.sizes.append(size)
        body = json.loads(self.rfile.read(size))
        self.server.requests.append(body)
        try:
            self.stream(body)
        except ConnectionError:
            # Mint may close the socket as soon as it detects a malformed event.
            # Mint 检测到畸形事件后可能立即关闭连接。
            pass

    def stream(self, body):
        prompt = text(body["messages"][-1]["content"])
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        usage = {"input_tokens": 590 if prompt else 600, "cache_read_input_tokens": 300,
                 "cache_creation_input_tokens": 100, "output_tokens": 1}
        if prompt == "inspect":
            usage["cache_creation"] = {"ephemeral_5m_input_tokens": 100}
        if prompt == "late-cache":
            usage["cache_read_input_tokens"] = None
        if prompt == "missing-input":
            del usage["input_tokens"]
        self.event("message_start", message={"id": "msg_test", "type": "message", "role": "assistant",
                                            "model": body["model"], "content": [], "stop_reason": None,
                                            "stop_sequence": None, "usage": usage})
        self.event("ping")
        if prompt.startswith("null-") or prompt == "late-cache":
            self.block(0, {"type": "text", "text": "ok"})
            update = {"output_tokens": 17}
            if prompt == "late-cache":
                update["cache_read_input_tokens"] = 300
            else:
                update[prompt[5:]] = None
            self.event("message_delta", delta={"stop_reason": "end_turn"}, usage=update)
            self.event("message_stop")
            return
        if prompt == "missing-input":
            self.block(0, {"type": "text", "text": "ok"})
            self.event("message_delta", delta={"stop_reason": "end_turn"}, usage={"output_tokens": 17})
            self.event("message_stop")
            return
        if prompt == "inspect":
            self.event("response_metadata", trace="private-trace")
        if prompt == "attach":
            self.block(0, {"type": "text", "text": ""}, {"type": "text_delta", "text": '{"ok":true}'})
            self.event("message_delta", delta={"stop_reason": "end_turn"},
                       usage={"input_tokens": 600, "output_tokens": 10})
            self.event("message_stop")
            return
        if prompt == "retry-pre-output":
            if len(self.server.requests) == 1:
                self.event("error", error={"type": "overloaded_error", "message": "private-error"})
                return
            self.block(0, {"type": "text", "text": ""}, {"type": "text_delta", "text": "recovered"})
            self.event("message_delta", delta={"stop_reason": "end_turn"},
                       usage={"input_tokens": 600, "output_tokens": 10})
            self.event("message_stop")
            return
        if not prompt:
            self.block(0, {"type": "text", "text": ""}, {"type": "text_delta", "text": "检查完成"})
        else:
            self.block(0, {"type": "thinking", "thinking": ""},
                       {"type": "thinking_delta", "thinking": "private-thought"},
                       {"type": "signature_delta", "signature": "private-signature"})
            self.block(1, REDACTED)
            self.block(2, {"type": "text", "text": ""},
                       {"type": "text_delta", "text": "提前" if prompt == "inspect" else "准备"},
                       {"type": "text_delta", "text": "显示"})
            parts = [{"type": "input_json_delta", "partial_json": '{"pa'},
                     {"type": "input_json_delta", "partial_json": 'th":"note.txt"}'}]
            if prompt == "broken-json":
                parts[-1]["partial_json"] = 'th":"private-argument"'
            if prompt == "unknown-delta":
                parts.append({"type": "future_tool_delta", "data": "private-delta"})
            self.block(3, dict(CALL, input={}), *parts)
            if prompt == "overloaded":
                self.event("error", error={"type": "overloaded_error", "message": "private-error"})
                return
        # Deltas are cumulative. A smaller final number cannot hide an earlier overrun.
        # 增量事件上报累计用量，末次计数下降不能掩盖此前的超支。
        final = {"output_tokens": 100}
        if prompt == "inspect":
            final.update(cache_creation=None, cache_read_input_tokens=None, cache_creation_input_tokens=None)
        if prompt:
            interim = {"input_tokens": 595, "output_tokens": 101 if prompt == "over-cap" else 40}
            self.event("message_delta", delta={}, usage=interim)
            final["input_tokens"] = 590 if prompt == "less-input" else 600
            if prompt in ("over-cap", "less-output"):
                final["output_tokens"] = 10
            if prompt == "counter-conflict":
                final.update(input_tokens=590, output_tokens=101)
            if prompt == "cache-conflict":
                final.update(input_tokens=-1, cache_creation={"ephemeral_5m_input_tokens": 100001})
        self.event("message_delta", delta={"stop_reason": "tool_use" if prompt else "end_turn",
                                           "stop_sequence": None}, usage=final)
        if prompt != "truncated":
            self.event("message_stop")


def exercise(mint, root, server, master, slave):
    until = partial(read_until, master)

    env = {"HOME": root, "PATH": root, "ANTHROPIC_API_KEY": "fake-anthropic-key",
           "ANTHROPIC_BASE_URL": f"http://127.0.0.1:{server.server_port}",
           "ANTHROPIC_MODEL": "claude-test", "MINT_PRICE_PER_MTOK": "2,0.1,10,2.5",
           "MINT_MAX_OUTPUT_TOKENS": "100"}
    (Path(root) / "note.txt").write_text("file-evidence", encoding="utf-8")
    with terminal_process([mint, "--provider", "anthropic"], root, env, slave) as process:
        until()
        send_line(master, "inspect")
        early = until("提前")
        server.visible.set()
        output = early + until()
        assert output.count("提前显示") == output.count("检查完成") == 1, output
        assert output.count("read_file note.txt  ok") == 1 and "private-" not in output, output
        for field in ("Requests 2/8", "Input 2000/100000", "Cached 600 (30.0%)",
                      "Output 200/8192", "$0.004960"):
            assert field in output, output
        first, second = server.requests
        assert first["stream"] is True and second["stream"] is True
        # The final 600 replaces the provisional 590. Null deltas preserve 300 reads and 100 writes.
        # 最终的 600 覆盖初始的 590。空增量保留 300 个缓存读取和 100 个缓存写入 token。
        first_bytes, second_bytes = server.sizes
        estimate = 1000 + second_bytes - first_bytes + 256
        assert "Measured input prefix" in output and f"Last input reservation {estimate} tokens" in output, output
        blocks = [THINKING, REDACTED, {"type": "text", "text": "提前显示"}, CALL]
        result, = replay(second["messages"], blocks)
        assert text(result["content"]) == "1: file-evidence\n"

        send_line(master, "missing-input")
        output = until()
        assert "Output 17/" in output and "usage unconfirmed" in output and "Cached n/a" in output, output
        assert "Input 400/" not in output, output

        for case in ("null-input_tokens", "null-cache_read_input_tokens", "null-cache_creation_input_tokens",
                     "late-cache"):
            send_line(master, case)
            output = until()
            assert "Input 990/" in output and "Cached 300" in output and "Output 17/" in output, output
            assert "unconfirmed" not in output and "mint: " not in output, output

        # Even a complete tool block is provisional until message_stop.
        # 即使工具块已完整接收，也必须等到 message_stop 才能执行。
        failures = {"null-output_tokens": ("counter",), "truncated": ("before completion",), "overloaded": ("reported an error",),
                    "broken-json": ("malformed",), "unknown-delta": ("malformed",),
                    "counter-conflict": ("exceeded",), "cache-conflict": ("exceeded",),
                    "over-cap": ("exceeded",), "less-input": ("usage", "counter"),
                    "less-output": ("usage", "counter")}
        for prompt, expected in failures.items():
            count = len(server.requests)
            send_line(master, prompt)
            output = until()
            error = next((line.lower() for line in output.splitlines() if line.startswith("mint: ")), "")
            assert any(fragment in error for fragment in expected), output
            assert "private-" not in output and "read_file" not in output, output
            assert len(server.requests) == count + 1 and server.requests[-1]["max_tokens"] == 100, output
            assert "Requests 1/8" in output, output
            if prompt in ("truncated", "overloaded"):
                assert "usage unconfirmed" in output, output
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0

    # Verify --reasoning-effort and --show-thinking --json --stream emit thinking_delta without polluting answer.
    # 验证 --reasoning-effort 与 --show-thinking --json --stream 会输出 thinking_delta 且不污染最终答案。
    server.requests.clear()
    server.visible.set()
    thought_run = subprocess.run(
        [mint, "--provider", "anthropic", "--json", "--stream", "--reasoning-effort", "low", "--show-thinking", "inspect"],
        cwd=root, env={**env, "MINT_MAX_OUTPUT_TOKENS": "2048"}, input="", encoding="utf-8", capture_output=True, timeout=10)
    assert thought_run.returncode == 0, thought_run.stderr
    assert server.requests[0]["thinking"] == {"type": "enabled", "budget_tokens": 1024}, server.requests[0]
    events = [json.loads(line) for line in thought_run.stdout.splitlines() if line.strip()]
    assert any(ev["type"] == "thinking_delta" and "private-thought" in ev["text"] for ev in events), events
    final = events[-1]
    assert final["type"] == "result" and final["answer"] == "检查完成" and "private-thought" not in final["answer"], final

    # Verify medium and high reasoning efforts clamp below default max_output=4096 instead of disabling thinking.
    # 验证 medium/high 推理强度在默认 max_output=4096 下会被钳制为 3072 而非静默禁用。
    for effort in ("medium", "high"):
        server.requests.clear()
        clamped = subprocess.run(
            [mint, "--provider", "anthropic", "--json", "--stream", "--reasoning-effort", effort, "inspect"],
            cwd=root, env={**env, "MINT_MAX_OUTPUT_TOKENS": "4096"}, input="", encoding="utf-8", capture_output=True, timeout=10)
        assert clamped.returncode == 0, clamped.stderr
        assert server.requests[0]["thinking"] == {"type": "enabled", "budget_tokens": 3072}, server.requests[0]

    # Verify pre-output overloaded_error retries cleanly and succeeds.
    # 验证未输出任何正文前的 overloaded_error 会自动重试并成功恢复。
    server.requests.clear()
    recovered = subprocess.run(
        [mint, "--provider", "anthropic", "--json", "--stream", "retry-pre-output"],
        cwd=root, env={**env, "MINT_MAX_RETRIES": "1"}, input="", encoding="utf-8", capture_output=True, timeout=10)
    assert recovered.returncode == 0, recovered.stderr
    assert len(server.requests) == 2, len(server.requests)
    rec_events = [json.loads(line) for line in recovered.stdout.splitlines() if line.strip()]
    assert rec_events[-1]["type"] == "result" and rec_events[-1]["answer"] == "recovered", rec_events

    # Verify --attach and --output-schema wire format on Anthropic Messages.
    # 验证 Anthropic Messages 上的 --attach 与 --output-schema 线格式。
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
        [mint, "--provider", "anthropic", "--json", "--stream",
         "--model", "claude-opus-4-7", "--reasoning-effort", "xhigh",
         "--attach", str(png_path), "--attach", str(pdf_path),
         "--output-schema", str(schema_path), "attach"],
        cwd=root, env=env, input="", encoding="utf-8", capture_output=True, timeout=10)
    assert mm_run.returncode == 0, mm_run
    mm_events = [json.loads(line) for line in mm_run.stdout.splitlines() if line.strip()]
    assert json.loads(mm_events[-1]["answer"]) == {"ok": True}, mm_events
    req = server.requests[0]
    assert req["thinking"] == {"type": "adaptive"}, req
    assert req["output_config"] == {"effort": "xhigh", "format": {"type": "json_schema", "schema": schema}}, req
    blocks = req["messages"][-1]["content"]
    assert blocks[1]["type"] == "image" and blocks[1]["source"]["media_type"] == "image/png"
    assert blocks[2]["type"] == "document" and blocks[2]["source"]["media_type"] == "application/pdf"


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as root, ThreadingHTTPServer(("127.0.0.1", 0), Endpoint) as server:
        server.requests, server.sizes, server.visible = [], [], threading.Event()
        with serving(server), terminal() as (master, slave):
            try:
                exercise(Path(sys.argv[1]).resolve(), root, server, master, slave)
            finally:
                server.visible.set()
