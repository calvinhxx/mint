"""Check that streaming terminal output is visible before another token arrives.
使用分段回环响应验证流式终端输出在下一片段到达前可见。
"""

import json
import re
import threading

from support.cli import responses_env
from support.loopback import Endpoint, run_scripted
from support.responses import answer_body
from support.terminal import read_until, send_line, terminal, terminal_process


class Stream(Endpoint):
    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        assert body.get("stream")
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()

        def emit(event):
            self.wfile.write(f"data: {json.dumps(event)}\n\n".encode())
            self.wfile.flush()

        text = ""
        for chunks, _, ready in self.server.steps:
            for chunk in chunks:
                text += chunk
                emit({"type": "response.output_text.delta", "delta": chunk})
            if not ready.wait(8):
                return
        emit({"type": "response.completed", "response": answer_body(text)})


def test_stream(mint, root, server):
    env = responses_env(root, server, TERM="xterm-256color", MINT_MODELS_DEV="off")
    # Each marker unblocks the server, so waiting for the full line would deadlock.
    # 每个标记都会解除服务端等待，若客户端只在整行结束后显示就会超时。
    server.steps = [
        (["#", "# ", "标题🌱"], "标题🌱", threading.Event()),
        (["\r", "\n   缩进"], "缩进", threading.Event()),
        (["\n>", " 引用"], "引用", threading.Event()),
        (["\n~~", "~cpp\r\n", "con", 'st char* name = "代码'], "代码", threading.Event()),
        (['片段"; /', "/ " + "x" * 9000 + "行尾"], "行尾", threading.Event()),
        (["\r\n~~~\r\n结束"], "结束", threading.Event()),
    ]
    with terminal() as (master, slave), terminal_process([mint, "--no-history"], root, env, slave) as process:
        read_until(master)
        send_line(master, "highlight")
        output = ""
        try:
            for _, marker, ready in server.steps:
                output += read_until(master, marker)
                ready.set()
            output += read_until(master)
        finally:
            for _, _, ready in server.steps:
                ready.set()
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0
    plain = re.sub(r"\x1b\[[0-9;]*m", "", output).replace("\r\n", "\n")
    expected = "".join(chunk for chunks, _, _ in server.steps for chunk in chunks).replace("\r\n", "\n")
    assert plain.count(expected) == 1, (plain[:300], plain[-300:])
    assert "\x1b[1;36mconst\x1b[0m" in output


if __name__ == "__main__":
    run_scripted(test_stream, Stream)
