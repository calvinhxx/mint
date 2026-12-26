"""Verify native Gemini SSE replay and billing on loopback.
通过回环服务验证 Gemini 原生流式回放与计费。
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

THOUGHT = {"thought": True, "text": "private-thought"}
CALL = {"functionCall": {"name": "read_file", "args": {"path": "note.txt"}},
        "thoughtSignature": "private-signature"}
USAGE = {"promptTokenCount": 1000, "cachedContentTokenCount": 300,
         "candidatesTokenCount": 60, "thoughtsTokenCount": 40, "totalTokenCount": 1100}


class Endpoint(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def chunk(self, **payload):
        wire = ("data: " + json.dumps(payload, ensure_ascii=False) + "\r\n\r\n").encode()
        for marker in ("提前".encode(), b"private-signature"):
            if marker in wire:
                split = wire.index(marker) + 1
                self.wfile.write(wire[:split])
                wire = wire[split:]
        self.wfile.write(wire)

    def candidate(self, *parts, finish=None, **fields):
        candidate = {"content": {"role": "model", "parts": parts}}
        if finish:
            candidate["finishReason"] = finish
        self.chunk(candidates=[candidate], **fields)

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.requests.append((self.path, self.headers, body))
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        parts = body["contents"][-1]["parts"]
        prompt = parts[-1].get("text")
        if prompt is None and parts and "text" in parts[0] and parts[0]["text"] == "attach":
            self.candidate({"text": '{"ok":true}'}, finish="STOP", usageMetadata=USAGE)
            return
        if prompt == "inspect":
            self.candidate(THOUGHT, {"text": "提前"})
            if not self.server.visible.wait(12):
                return
            self.candidate({"text": "显示"}, CALL, finish="STOP")
            # STOP ends generation. The following event supplies the final bill.
            # STOP 表示生成结束，下一条事件才给出最终用量。
            self.chunk(usageMetadata=USAGE)
        elif prompt is None:
            self.candidate({"text": "检查完成"})
            self.candidate({"text": "", "thoughtSignature": "private-tail"}, finish="STOP", usageMetadata=USAGE)
        elif prompt == "unconfirmed":
            self.candidate({"text": "ok"}, finish="STOP")
        elif prompt == "truncated":
            self.candidate(CALL, usageMetadata=USAGE)
        elif prompt == "over-cap":
            self.candidate(CALL, finish="STOP")
            self.chunk(usageMetadata=dict(USAGE, thoughtsTokenCount=41, totalTokenCount=1101))
        elif prompt == "thinking-limit":
            self.candidate(finish="MAX_TOKENS", usageMetadata=dict(USAGE, candidatesTokenCount=0,
                                                                   thoughtsTokenCount=100))


def exercise(mint, root, server, master, slave):
    until = partial(read_until, master)
    env = {"HOME": root, "PATH": root, "MINT_PROVIDER": "google", "GEMINI_MODEL": "gemini-test",
           "GEMINI_BASE_URL": f"http://127.0.0.1:{server.server_port}/v1beta",
           "GEMINI_API_KEY": "private-key", "MINT_PRICE_PER_MTOK": "2,0.1,10",
           "MINT_MAX_OUTPUT_TOKENS": "100"}
    (Path(root) / "note.txt").write_text("evidence", encoding="utf-8")
    with terminal_process([mint], root, env, slave) as process:
        until()
        send_line(master, "inspect")
        early = until("提前")
        server.visible.set()
        output = early + until()
        assert output.count("提前显示") == output.count("检查完成") == 1, output
        assert output.count("read_file note.txt  ok") == 1 and "private-" not in output, output
        # Each call bills 700 ordinary inputs, 300 cache reads and 60 + 40 outputs.
        # 每次请求计入 700 个普通输入、300 个缓存读取和 60 + 40 个输出 token。
        for field in ("Requests 2/8", "Input 2000/100000", "Cached 600 (30.0%)", "Output 200/8192", "$0.004860"):
            assert field in output, output
        first, second = (body for _, _, body in server.requests)
        assert second["contents"][:-2] == first["contents"]
        assert second["contents"][-2] == {"role": "model", "parts": [THOUGHT, {"text": "提前"}, {"text": "显示"}, CALL]}
        result = second["contents"][-1]["parts"][0]["functionResponse"]
        assert result["name"] == "read_file" and "id" not in result and "1: evidence\n" in result["response"].values()

        for case, expected in (("unconfirmed", "usage unconfirmed"), ("truncated", "before completion"),
                               ("thinking-limit", "output limit"), ("over-cap", "exceeded")):
            send_line(master, case)
            output = until()
            assert expected in output and "Requests 1/8" in output, output
            assert "private-" not in output and "read_file" not in output, output
            if case in ("unconfirmed", "truncated"):
                assert "usage unconfirmed" in output and "Reserved Output 100" in output, output
            elif case == "thinking-limit":
                assert "Output 100/" in output and "$0.002430" in output and "unconfirmed" not in output, output
        assert len(server.requests) == 6
        for path, headers, body in server.requests:
            assert path == "/v1beta/models/gemini-test:streamGenerateContent?alt=sse"
            assert headers["x-goog-api-key"] == "private-key" and "Authorization" not in headers
            assert body["generationConfig"]["maxOutputTokens"] == 100 and "stream" not in body
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0

    # Verify --reasoning-effort and --show-thinking --json --stream emit thinking_delta without polluting answer.
    # 验证 --reasoning-effort 与 --show-thinking --json --stream 会输出 thinking_delta 且不污染最终答案。
    server.requests.clear()
    server.visible.set()
    thought_run = subprocess.run(
        [mint, "--provider", "google", "--json", "--stream", "--reasoning-effort", "high", "--show-thinking", "inspect"],
        cwd=root, env=env, input="", encoding="utf-8", capture_output=True, timeout=10)
    assert thought_run.returncode == 0, thought_run.stderr
    assert server.requests[0][2]["generationConfig"]["thinkingConfig"] == {
        "thinkingBudget": 8192, "includeThoughts": True}, server.requests[0][2]
    events = [json.loads(line) for line in thought_run.stdout.splitlines() if line.strip()]
    assert any(ev["type"] == "thinking_delta" and "private-thought" in ev["text"] for ev in events), events
    final = events[-1]
    assert final["type"] == "result" and final["answer"] == "检查完成" and "private-thought" not in final["answer"], final

    # Display alone leaves the effort unset, including after switching to a non-thinking model.
    # 仅开启思考摘要不会设置强度，切换到不支持推理的模型时也不发送思考配置。
    for model, expected in (("gemini-3.1-pro-preview", {"includeThoughts": True}), ("gemini-2.0-flash", None)):
        server.requests.clear()
        shown = subprocess.run(
            [mint, "--model", model, "--json", "--stream", "--show-thinking", "inspect"],
            cwd=root, env=env, input="", encoding="utf-8", capture_output=True, timeout=10)
        assert shown.returncode == 0, shown.stderr
        assert server.requests[0][2]["generationConfig"].get("thinkingConfig") == expected

    # Verify --attach and --output-schema wire format on Gemini.
    # 验证 Gemini 上的 --attach 与 --output-schema 线格式。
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
        [mint, "--provider", "google", "--json", "--stream",
         "--model", "gemini-3.1-pro-preview", "--reasoning-effort", "medium", "--show-thinking",
         "--attach", str(png_path), "--attach", str(pdf_path),
         "--output-schema", str(schema_path), "attach"],
        cwd=root, env=env, input="", encoding="utf-8", capture_output=True, timeout=10)
    assert mm_run.returncode == 0, mm_run
    mm_events = [json.loads(line) for line in mm_run.stdout.splitlines() if line.strip()]
    assert json.loads(mm_events[-1]["answer"]) == {"ok": True}, mm_events
    req = server.requests[0][2]
    assert req["generationConfig"]["responseMimeType"] == "application/json", req
    assert req["generationConfig"]["responseJsonSchema"] == schema, req
    assert req["generationConfig"]["thinkingConfig"] == {"thinkingLevel": "MEDIUM", "includeThoughts": True}, req
    parts = req["contents"][-1]["parts"]
    assert parts[1]["inlineData"]["mimeType"] == "image/png"
    assert parts[2]["inlineData"]["mimeType"] == "application/pdf"


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as root, ThreadingHTTPServer(("127.0.0.1", 0), Endpoint) as server:
        server.requests, server.visible = [], threading.Event()
        with serving(server), terminal() as (master, slave):
            try:
                exercise(Path(sys.argv[1]).resolve(), root, server, master, slave)
            finally:
                server.visible.set()
