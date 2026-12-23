"""Exercise reasoning selection and request parameters in an isolated terminal.
在隔离的伪终端中验证推理强度选择及请求参数。
"""

from contextlib import contextmanager
import fcntl
import json
import os
import struct
import termios

from support.cli import responses_env, run_cli
from support.loopback import Endpoint, run_scripted
from support.responses import answer
from support.terminal import read_until, send_line, terminal, terminal_process


class Catalog(Endpoint):
    def do_GET(self):
        self.server.discovery.append(self.path)
        payload = {"data": [
            {"id": "gpt-6-luna"}, {"id": "gpt-4.1"},
            {"id": "custom", "supported_reasoning_efforts": [{"effort": "low"}, "high"]},
            {"id": "hidden", "capabilities": {"reasoning": False}},
        ]}
        if self.path == "/v1beta/models":
            payload = {"models": [{"name": "models/gemini-3.1-flash-lite",
                                   "supportedGenerationMethods": ["generateContent"]}]}
        data = json.dumps(payload).encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def test_reasoning(mint, root, server):
    home = root / "preferences"
    home.mkdir()
    saved = home / "model-efforts.json"
    recent = home / "recent-models.json"
    server.discovery, server.calls, server.replies = [], [], []
    env = responses_env(root, server, OPENAI_MODEL="gpt-5.4-mini", MINT_HOME=str(home),
                        MINT_MODELS_DEV="off", TERM="xterm-256color")

    @contextmanager
    def chat(*options, **settings):
        with terminal() as (master, slave):
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 104, 0, 0))
            before = termios.tcgetattr(slave)
            with terminal_process([mint, *options], root, dict(env, **settings), slave) as process:
                def send(line, marker="mint> "):
                    if isinstance(line, bytes):
                        os.write(master, line)
                    else:
                        send_line(master, line)
                    return read_until(master, marker)

                yield send, read_until(master)
                send_line(master, "/exit")
                assert process.wait(timeout=5) == 0
            assert before == termios.tcgetattr(slave)

    with chat("--tui") as (send, banner):
        assert "gpt-5.4-mini · default (off)" in banner, banner
        picker = send("/model", "Esc Cancel")
        assert "Select model" in picker and "Enter Choose effort" in picker, picker
        levels = send(b"\r", "Esc Cancel")
        assert "Select reasoning effort" in levels and "xhigh" in levels and "max" in levels, levels
        assert "Model unchanged" in send(b"\x1b")
        assert "gpt-5.4-mini" in send("/models")
        assert not saved.exists() and not recent.exists() and not server.calls
        assert "reasoning off low medium high xhigh max" in send("/models list")

        # Selecting a model and effort commits both only once. Escape in the quick menu keeps xhigh.
        # 确认模型和推理强度后才一次性提交。快捷菜单中按 Esc 会保留 xhigh。
        send("/model", "Esc Cancel")
        send(b"\r", "Esc Cancel")
        chosen = send(b"xhigh\r")
        assert "gpt-6-luna · xhigh" in chosen, chosen
        assert "xhigh     Deeper analysis  *" in send("/reasoning", "Esc Cancel")
        assert "unchanged" in send(b"\x1b")
        assert "Reasoning effort: xhigh." in send("/reasoning show")
        assert "gpt-6-luna · xhigh" in send("/status")
        server.replies.append(answer("luna done"))
        send("/stream off")
        assert "luna done" in send("run")
        assert server.calls[-1][2]["reasoning"] == {"effort": "xhigh"}
        assert len(server.calls) == 1 and server.discovery == ["/v1/models"]
        assert json.loads(saved.read_text()) == {"openai:gpt-6-luna": "xhigh"}

        # A model with no effort options skips the second menu. Metadata can narrow a custom route.
        # 无可调档位的模型跳过第二步。自定义路由可通过元数据收窄可选范围。
        send("/model", "Esc Cancel")
        plain = send(b"4.1\r")
        assert "gpt-4.1" in plain and "no adjustable" in plain and "Select reasoning effort" not in plain
        assert "no adjustable" in send("/reasoning")
        assert "unavailable" in send("/reasoning high")
        send("/model", "Esc Cancel")
        send(b"custom\r", "Select reasoning effort")
        assert "Reasoning effort: low." in send(b"\x1b[B\r")
        assert "Choose default, low, high" in send("/reasoning max")
        assert "Reasoning effort: xhigh." in send("/model gpt-6-luna")
        assert "Reasoning effort: low." in send("/model custom")
        assert "Reasoning effort: default." in send("/model hidden")

    # Flags affect just this run. Disk preferences override the general fallback and isolate providers.
    # 命令行选项只影响本次启动。落盘偏好优先于全局回退值，且按服务商隔离。
    env.update(OPENAI_MODEL="gpt-6-luna", TERM="dumb")
    before = saved.read_bytes()
    previous = recent.read_bytes()
    google = f"http://127.0.0.1:{server.server_port}/v1beta"
    with chat(GEMINI_API_KEY="dummy", GEMINI_BASE_URL=google) as (send, _):
        # Neither cancelling nor failing the fresh-chat check may store a tentative Google choice.
        # 取消或未通过新会话检查时，都不能保存待选的 Google 偏好。
        server.replies.append(answer("retain this exchange"))
        send("/stream off")
        assert "retain this exchange" in send("before switch")
        for key in ("", "medium"):
            send("/model google:", "Model> ")
            levels = send("1", "gemini-3.1-flash-lite> ")
            assert "minimal" in levels and "xhigh" not in levels and "Disable reasoning" not in levels
            outcome = send(key)
            assert ("save" if key else "Model unchanged") in outcome, outcome
            assert "Reasoning effort: xhigh." in send("/reasoning show")
            assert "retain this exchange" in send("/history")
            assert saved.read_bytes() == before and recent.read_bytes() == previous
        send("/save before-switch")
        send("/model google:", "Model> ")
        send("1", "gemini-3.1-flash-lite> ")
        assert "Provider switched to google" in send("medium")
        assert "Reasoning effort: medium." in send("/reasoning show")
        send("/models recent", "Recent> ")
        levels = send("openai:gpt-6-luna", "gpt-6-luna> ")
        assert "xhigh     Deeper analysis  *" in levels
        assert "Provider switched to openai" in send("xhigh")
        assert server.discovery == ["/v1/models", "/v1beta/models"] and not server.replies
    before = saved.read_bytes()
    with chat("--reasoning-effort", "low") as (send, _):
        assert "Reasoning effort: low." in send("/reasoning show")
    with chat("--no-history") as (send, _):
        assert "Reasoning effort: default." in send("/reasoning show")
        send("/reasoning max")
        assert "Reasoning effort: default." in send("/model gpt-5.4-mini")
        assert "Reasoning effort: max." in send("/model gpt-6-luna")
    assert saved.read_bytes() == before
    with chat(MINT_REASONING_EFFORT="high", GEMINI_API_KEY="dummy", GEMINI_BASE_URL=google) as (send, _):
        assert "Reasoning effort: xhigh." in send("/reasoning show")
        assert "Reasoning effort: high." in send("/model google:gpt-6-luna")
        assert "unavailable" in send("/reasoning max")
        assert "Reasoning effort: low." in send("/reasoning low")
        assert "Reasoning effort: xhigh." in send("/model openai:gpt-6-luna")
        levels = send("/reasoning", "gpt-6-luna> ")
        assert "xhigh" in levels
        assert "Reasoning effort: default." in send("default")
    data = json.loads(saved.read_text())
    assert data["google:gpt-6-luna"] == "low" and data["openai:gpt-6-luna"] == "default", data
    result = run_cli(mint, root, server, "check", env=env, replies=[answer("ok")],
                     extra_env={"MINT_REASONING_EFFORT": "high"})
    assert result.returncode == 0 and "reasoning" not in server.calls[0][2], result.stderr
    result = run_cli(mint, root, server, "--model", "gpt-4.1", "--reasoning-effort", "high", "check", env=env)
    assert result.returncode != 0 and "unavailable for gpt-4.1" in result.stderr, result.stderr


if __name__ == "__main__":
    run_scripted(test_reasoning, Catalog)
