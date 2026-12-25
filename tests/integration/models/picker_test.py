"""Drive the model picker with terminal keys and verify the exact model sent on loopback.
在伪终端中用按键操作模型选择器，通过回环服务核验请求中的完整模型名。
"""

from contextlib import contextmanager
import fcntl
import json
import os
import re
import socket
import struct
import termios

from support.cli import isolated_env, responses_env
from support.loopback import Endpoint, run_scripted
from support.responses import KEY, answer
from support.terminal import read_until, send_line, terminal, terminal_process

DATE = "2026-03-05"
SNAPSHOT = "alpha-" + DATE
UP, DOWN, RIGHT, LEFT = b"\x1b[A", b"\x1b[B", b"\x1b[C", b"\x1b[D"


class Catalog(Endpoint):
    def do_GET(self):
        self.server.catalogs.append((self.command, self.path, self.headers.get("Authorization")))
        if self.path == "/v1beta/models":
            response = {"models": [{"name": "models/gemini-demo",
                                    "supportedGenerationMethods": ["generateContent"]}]}
        else:
            response = {"data": [{"id": name} for name in self.server.names]}
        data = json.dumps(response).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    do_HEAD = do_CONNECT = do_GET


def test_picker(mint, root, server):
    # A bound, non-listening local proxy fails deterministically without an external request.
    # 绑定但不监听的本地代理能稳定模拟连接失败，不产生外部请求。
    with socket.socket() as port, terminal() as (master, slave):
        port.bind(("127.0.0.1", 0))
        proxy = f"http://127.0.0.1:{port.getsockname()[1]}"
        offline = isolated_env(root, OPENAI_API_KEY=KEY, HTTPS_PROXY=proxy, ALL_PROXY=proxy,
                               MINT_MODELS_DEV="off", TERM="xterm-256color", WSL_DISTRO_NAME="test")
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 96, 0, 0))
        with terminal_process([mint, "--no-history"], root, offline, slave) as process:
            read_until(master)
            send_line(master, "/model")
            menu = read_until(master, "Esc Cancel")
            assert "Offline list (unverified)" in menu and "gpt-5.4-mini" in menu, menu
            assert "/doctor network" in menu and "HTTPS_PROXY" in menu and KEY not in menu, menu
            os.write(master, b"\x1b")
            assert "Model unchanged" in read_until(master)
            send_line(master, "/providers")
            assert "catalog=failed" in read_until(master)
            send_line(master, "/models list")
            retry = read_until(master)
            assert "Fetching provider models" in retry and "local suggestions" in retry, retry
            send_line(master, "/exit")
            assert process.wait(timeout=5) == 0

    base = f"http://127.0.0.1:{server.server_port}"
    env = responses_env(root, server, OPENAI_MODEL="alpha", MINT_PRICE_PER_MTOK="1,0.1,2",
                        MINT_MODELS_DEV="off", HTTPS_PROXY=base, ALL_PROXY=base)

    @contextmanager
    def chat(term, names=("alpha", SNAPSHOT, "beta")):
        server.names = names
        server.calls, server.replies, server.catalogs = [], [], []
        with terminal() as (master, slave):
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 96, 0, 0))
            saved = termios.tcgetattr(slave)

            def send(keys, marker="mint> ", *, resize=None):
                if resize:
                    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", *resize, 0, 0))
                os.write(master, keys)
                output = read_until(master, marker)
                assert KEY not in output
                if not marker.startswith("Esc"):
                    assert termios.tcgetattr(slave) == prompt_mode, output
                return output

            with terminal_process([mint], root, {**env, "TERM": term}, slave) as process:
                read_until(master)
                prompt_mode = termios.tcgetattr(slave)
                assert not server.catalogs and not server.calls
                yield send
                send_line(master, "/exit")
                assert process.wait(timeout=5) == 0
                assert termios.tcgetattr(slave) == saved
                assert server.catalogs == [("GET", "/v1/models", "Bearer " + KEY)]

    def main_model(output, expected):
        assert re.search(r"Main\s+" + re.escape(expected) + r"\s", output), output

    with chat("xterm-256color") as send:
        def frame(keys=b"/model\n"):
            output = send(keys, "Esc Cancel")
            assert "Search" in output and "\x1b[" in output, output
            return output

        # Each arrow moves across visible rows only. Reopening starts at the active model.
        # 方向键只在可见行之间移动。重新打开时从当前模型开始。
        first = frame()
        assert "alpha" in first and "beta" in first and DATE not in first, first
        assert DATE in frame(RIGHT)
        assert DATE not in frame(LEFT)
        frame(DOWN)
        main_model(send(b"\r"), "beta")
        frame()
        frame(UP)
        frame(RIGHT)
        frame(DOWN)
        main_model(send(b"\r"), SNAPSHOT)

        # An empty result must never submit a prompt. Backspace recovers the case-insensitive match.
        # 无结果时回车不得发送提问。退格后恢复不区分大小写的匹配项。
        frame()
        assert "beta" in frame(b"B")
        assert "No matching models" in frame(b"q")
        main_model(send(b"\r\x7f\r"), "beta")

        frame()
        assert "No matching models" in frame(b"q")
        assert "alpha" in frame(b"\x15")
        assert DATE in frame(b"2")
        main_model(send(b"026\r"), SNAPSHOT)
        # A bracketed paste stays inside search even if the clipboard ends in a newline.
        # 即使剪贴板内容以换行结尾，括号粘贴也只会编辑搜索框。
        frame()
        pasted = frame(b"\x1b[200~beta\n\x1b[201~")
        assert "beta" in pasted and "mint> " not in pasted
        assert "Search" in send(b"", "Esc Back", resize=(12, 55))
        assert "Model unchanged." in send(b"\x1b", resize=(24, 96))
        main_model(send(b"/models\n"), SNAPSHOT)
        for cancel in (b"\x1b", b"\x03"):
            frame()
            frame(b"B")
            assert "Model unchanged." in send(cancel)
            main_model(send(b"/models\n"), SNAPSHOT)
        assert not server.calls
        server.replies.append(answer("picker result"))
        assert "picker result" in send(b"check the model\n")
        assert len(server.calls) == 1 and server.calls[0][2]["model"] == SNAPSHOT

    # A group near the bottom of a long list must show its children as soon as it opens.
    # 长列表底部的分组展开后应立即显示快照。
    with chat("xterm-256color", [f"model-{i}" for i in range(25)] + ["alpha", SNAPSHOT]) as send:
        assert DATE not in send(b"/model\n", "Esc Cancel")
        assert DATE in send(RIGHT, "Esc")
        assert "model-0" in send(b"\x1b[H", "Esc")
        assert "model-10" in send(b"\x1b[6~", "Esc")
        assert "model-0" in send(b"\x1b[5~", "Esc")
        assert DATE in send(b"\x1b[F", "Esc")
        main_model(send(b"\r"), SNAPSHOT)
        assert not server.calls

    with chat("dumb") as send:
        output = send(b"/model\n", "Model> ")
        assert "\x1b" not in output and DATE not in output, output
        main_model(send(b"beta\n"), "beta")
        assert not server.calls

    # Opening or cancelling the provider chooser never queries another account.
    # 打开或取消服务商选择器不会查询其他账户。
    server.catalogs = []
    env.update(TERM="xterm-256color", GEMINI_BASE_URL=base + "/v1beta", GEMINI_API_KEY="google-key")
    with terminal() as (master, slave):
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 96, 0, 0))
        with terminal_process([mint], root, env, slave) as process:
            read_until(master)
            send_line(master, "/model")
            providers = read_until(master, "Esc Cancel")
            assert "openai" in providers and "google" in providers and "Gemini" in providers
            os.write(master, b"\x1b")
            assert "unchanged" in read_until(master) and not server.catalogs
            send_line(master, "/model")
            read_until(master, "Esc Cancel")
            os.write(master, b"gemini\r")
            result = read_until(master, "Select model")
            result += read_until(master, "Esc Cancel") if "Esc Cancel" not in result.split("Select model")[-1] else ""
            assert "gemini-demo" in result and "fresh chat" in result, result
            os.write(master, b"\r")
            main_model(read_until(master), "gemini-demo")
            assert server.catalogs == [("GET", "/v1beta/models", None)] and not server.calls
            send_line(master, "/exit")
            assert process.wait(timeout=5) == 0


if __name__ == "__main__":
    run_scripted(test_picker, Catalog)
