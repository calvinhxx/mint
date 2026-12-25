"""Drive the chat editor in a pseudo-terminal and check each submitted prompt on loopback.
在伪终端中操作对话编辑器，通过回环服务核对每次提交的提示词。
"""

import fcntl
import os
import re
import select
import struct
import subprocess
import termios

from support.cli import responses_env
from support.loopback import Endpoint, run_scripted
from support.responses import KEY, answer
from support.terminal import read_until, send_line, terminal, terminal_process

UP, DOWN, RIGHT, LEFT = b"\x1b[A", b"\x1b[B", b"\x1b[C", b"\x1b[D"
END, DELETE = b"\x1b[F", b"\x1b[3~"


class EditorEndpoint(Endpoint):
    def do_GET(self):
        self.server.unexpected.append((self.command, self.path))
        self.send_response(400)
        self.end_headers()

    do_HEAD = do_CONNECT = do_GET


def test_editor(mint, root, server):
    base = f"http://127.0.0.1:{server.server_port}"
    # Explicit ask mode exercises the editor's paste barrier without contacting GitHub.
    # 显式使用 ask 模式测试编辑器的粘贴保护，避免访问 GitHub。
    home = root / ".mint"
    home.mkdir()
    (home / "config.json").write_text('{"web":{"mode":"ask"}}', encoding="utf-8")
    env = responses_env(root, server, TERM="xterm-256color", MINT_MODELS_DEV="off",
                        MINT_HOME=str(home), OPENAI_MODEL="alpha", MINT_PRICE_PER_MTOK="1,0.1,2", HTTPS_PROXY=base,
                        ALL_PROXY=base)
    server.calls, server.replies, server.unexpected = [], [], []

    # Type before the first prompt exists. No wait or timing race should be needed for completion.
    # 在首次提示符出现前输入，确保补全不依赖等待时间和调度顺序。
    for flags in ([], ["--tui"]):
        with terminal() as (master, slave):
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 96, 0, 0))
            saved = termios.tcgetattr(slave)
            os.write(master, b"/ex\t\r")
            with terminal_process([mint, "--no-history", *flags], root, env, slave) as process:
                read_until(master, "mint> ")
                assert process.wait(timeout=5) == 0
                assert termios.tcgetattr(slave) == saved
                assert not server.calls and not server.unexpected

    with terminal() as (master, slave):
        saved = termios.tcgetattr(slave)

        # A diagnostic may inspect the terminal but must not enable raw mode or emit control sequences.
        # 诊断可检查终端，但不得启用原始输入模式或写出控制序列。
        for rows, columns, expected in (
            (9, 41, "line input (41x9, need 42x9)"),
            (8, 42, "line input (42x8, need 42x9)"),
            (9, 42, "interactive (42x9, POSIX"),
            (24, 96, "interactive (96x24, POSIX"),
        ):
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", rows, columns, 0, 0))
            result = subprocess.run([mint, "--doctor"], cwd=root, env=env, stdin=slave, stderr=slave,
                                    stdout=subprocess.PIPE, encoding="utf-8", timeout=5)
            assert result.returncode == 0 and "Terminal  " + expected in result.stdout, result.stdout
            assert termios.tcgetattr(slave) == saved
            # macOS may print an allocator notice before main in sanitizer builds.
            # 启用检测器时，macOS 可能在进入 main 前输出内存分配器提示。
            terminal_output = b""
            while select.select([master], [], [], 0)[0]:
                terminal_output += os.read(master, 4096)
            assert b"\x1b" not in terminal_output and KEY.encode() not in terminal_output, terminal_output
        version = result.stdout.splitlines()[0]

        def send(keys, expected=None):
            before = len(server.calls)
            if expected is not None:
                server.replies.append(answer(f"editor-answer-{before}"))
            os.write(master, keys)
            output = read_until(master)
            assert KEY not in output and not server.unexpected, output
            assert len(server.calls) == before + (expected is not None) and not server.replies, output
            if expected is not None:
                path, auth, body = server.calls[-1]
                assert path == "/v1/responses" and auth == "Bearer " + KEY
                assert body["input"][-1] == {"role": "user", "content": expected}, body["input"]
                assert f"editor-answer-{before}" in output, output
            return output

        with terminal_process([mint], root, env, slave) as process:
            banner = read_until(master)
            assert "Tab complete" in banner and "web=ask" in banner
            # A pasted answer must never grant the network permission requested by the previous line.
            # 粘贴在问题后的回答不能自动批准上一行触发的联网请求。
            os.write(master, "https://github.com/calvinhxx/Fluent-Qt这是一个什么项目\ry\r".encode())
            preview = read_until(master, "Fetch these links? [y/a/N] ")
            assert "raw.githubusercontent.com/calvinhxx/Fluent-Qt/HEAD/README.md" in preview
            send_line(master, "n")
            status = read_until(master)
            assert "Web access declined" in status and "web=ask" in status, status
            assert not server.calls and not server.unexpected
            assert version in send(b"/ver\t\r")
            report = send(b"/doctor\r")
            assert version in report and "Terminal  interactive (96x24, POSIX" in report, report

            # Completing a command can fill the draft but must never execute it on its own.
            # 补全命令只能填入草稿，不能自行执行命令。
            send(b"/doctor net\t\x03")
            assert "No questions yet." in send(b"/us\t\r")
            assert "No questions yet." in send(UP + b"\r")
            assert re.search(r"Main\s+alpha\s", send(b"/mo" + DOWN + b"\t\r"))
            assert "Streaming off." in send(b"/stream\t" + DOWN + b"\t\r")
            assert "Streaming off." in send(b"/stream of\t\r")
            assert "Use one slash command" in send(b"/new\x0f/exit\r")
            assert "Tab complete" in send(b"/" + DOWN * 7 + b"\x03")

            # Recall edits are private copies. Down past the last entry restores the unsent draft.
            # 编辑历史副本不会改动原记录。越过最新记录向下移动时恢复未发送的草稿。
            send(b"first\r", "first")
            send(UP + b" revised\r", "first revised")
            send(UP + UP + b"\r", "first")
            send(b"draft" + UP + DOWN + b" restored\r", "draft restored")
            # Search fills a draft. Sending still needs an explicit second Enter.
            # 搜索只填入草稿，发送仍需再次按下回车。
            before_search = len(server.calls)
            os.write(master, b"/recall revised\r")
            chooser = read_until(master, "Esc Cancel")
            assert "Input history" in chooser and "first revised" in chooser
            os.write(master, b"\r")
            read_until(master, "first revised")
            assert len(server.calls) == before_search
            send(b" again\r", "first revised again")
            os.write(master, b"skip\x12")
            read_until(master, "Esc Cancel")
            os.write(master, b"\x1b")
            read_until(master, "skip")
            send(b" done\r", "skip done")
            send(b"\x12restored\r!\r", "draft restored!")
            send(b"temp\x0fline\x10\x0e\r", "temp\nline")
            send(b"discard this\x03")
            send(UP + b"\r", "temp\nline")

            # Deletion and movement must stay on UTF-8 boundaries, including beside an emoji.
            # 删除和移动不能拆开 UTF-8 字符，包括表情符号两侧的编辑。
            send("A你🙂Z".encode() + LEFT + LEFT + DELETE + b"\x7f" + "中".encode() + RIGHT + b"!\r",
                 "A中Z!")

            # A vertical move inside the draft must take precedence over history navigation.
            # 草稿内的跨行移动应优先于历史记录导航。
            send(b"ab\x0fcd" + UP + END + b"X" + DOWN + END + b"Y\r", "abX\ncdY")
            send(UP + END + b"!\r", "abX\ncdY!")
            send(b"one\x0ftwo\x1b\rthree\x1b[13;2ufour\\\rfive\r", "one\ntwo\nthree\nfour\nfive")

            # Pasted newlines and embedded slash commands are text until the final Enter.
            # 粘贴内容中的换行和斜杠命令在最后按下回车前均为普通文本。
            text = "检查代码\r\n\treturn 0;\n/new\r\nlast"
            paste = b"\x1b[200~" + text.encode() + b"\x1b[201~"
            send(paste + b" line\r", text.replace("\r\n", "\n") + " line")
            send(paste + b"\x03")
            wrapped = "中文🙂" * 40 + "\ncode" * 24
            send(b"\x1b[200~" + wrapped.encode() + b"\x1b[201~" + UP + END + b"!\r",
                 wrapped[:-5] + "!\ncode")
            assert "History cleared." in send(b"/new\r")
            send(UP + b"clean\r", "clean")
            assert len(server.calls[-1][2]["input"]) == 1
            assert "Saved demo." in send(b"/sa\tdemo\r")
            assert "History cleared." in send(b"/clear\r")
            send(UP + b"other\r", "other")
            assert "Save or clear" in send(b"/res\tdemo\r")
            send(UP + UP + b" again\r", "other again")
            assert "Saved other." in send(b"/sa\tother\r")
            resumed = send(b"/res\tdemo\r")
            assert "Resumed demo" in resumed, resumed
            send(UP + b"after resume\r", "after resume")
            assert server.calls[-1][2]["input"][0]["content"] == "clean"

            os.write(master, b"\x04")
            assert process.wait(timeout=5) == 0
            read_until(master, "\x1b[?2004l")
            assert termios.tcgetattr(slave) == saved

        # Plain terminals still support explicit continuation and never receive ANSI frames.
        # 普通终端仍可显式续行，并且不会收到 ANSI 画面。
        with terminal_process([mint], root, {**env, "TERM": "dumb"}, slave) as process:
            greeting = read_until(master)
            assert "Tab complete" not in greeting and "\x1b[" not in greeting
            assert "Terminal  line input (TERM=dumb)" in send(b"/doctor\n")
            send_line(master, "line one\\")
            assert "\x1b[" not in read_until(master, " ...> ")
            assert "\x1b[" not in send(b"line two\n", "line one\nline two")
            assert "line two" in send(b"/recall one\n")
            send(b"/connect google\n")
            assert "No matching input." in send(b"/recall /connect\n")
            send_line(master, "/exit")
            assert process.wait(timeout=5) == 0
            assert termios.tcgetattr(slave) == saved

        # Verify @file fuzzy completion and cross-session history persistence in a fresh interactive run.
        # 验证新交互会话中的 @file 模糊补全以及跨会话历史记录持久化。
        (root / "src").mkdir(exist_ok=True)
        (root / "src" / "alpha_demo.cpp").write_text("int ok = 1;\n", encoding="utf-8")
        (root / "LICENSE").write_text("license marker\n", encoding="utf-8")
        with terminal_process([mint], root, env, slave) as process:
            read_until(master)
            server.replies.append(answer("license-ok"))
            os.write(master, b"inspect @licen\t\r")
            assert "license-ok" in read_until(master)
            expanded = server.calls[-1][2]["input"][-1]["content"]
            assert "@./LICENSE" in expanded and "license marker" in expanded, expanded
            server.replies.append(answer("recalled-ok"))
            os.write(master, b"inspect @alp\t\r")
            recalled = read_until(master)
            assert "recalled-ok" in recalled, recalled
            last_prompt = server.calls[-1][2]["input"][-1]["content"]
            assert "alpha_demo.cpp" in last_prompt and "int ok = 1;" in last_prompt, last_prompt
            send_line(master, "/exit")
            assert process.wait(timeout=5) == 0
        with terminal_process([mint], root, env, slave) as process:
            read_until(master)
            server.replies.append(answer("second-session-ok"))
            os.write(master, UP + b"\r")
            second_out = read_until(master)
            assert "second-session-ok" in second_out, second_out
            last_prompt = server.calls[-1][2]["input"][-1]["content"]
            assert "alpha_demo.cpp" in last_prompt and "int ok = 1;" in last_prompt, last_prompt
            send_line(master, "/exit")
            assert process.wait(timeout=5) == 0


def test_screen(mint, root, server):
    server.calls, server.replies = [], []
    env = responses_env(root, server, TERM="xterm-256color", MINT_MODELS_DEV="off")
    with terminal() as (master, slave):
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 104, 0, 0))
        saved = termios.tcgetattr(slave)
        with terminal_process([mint, "--tui", "--no-history"], root, env, slave) as process:
            first = read_until(master)
            assert "\x1b[?1049h" in first and "/timeline" in first, first
            send_line(master, "/help")
            read_until(master, "PgUp/Dn  Esc close")
            os.write(master, b"\x1b[6~")
            page = read_until(master, "PgUp/Dn  Esc close")
            assert "27/" in page, page
            # The query stays local and the active match survives reflow.
            # 查找只在本地执行，终端尺寸变化后保留当前匹配。
            os.write(master, b"//models")
            assert "\x1b[7m/models\x1b[27m" in read_until(master, "Find  /models")
            os.write(master, b"\r")
            read_until(master, "n/N next  /models")
            for key in (b"n", b"N"):
                os.write(master, key)
                assert "\x1b[7m/models\x1b[27m" in read_until(master, "n/N next  /models")
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 17, 60, 0, 0))
            assert "\x1b[7m/models\x1b[27m" in read_until(master, "n/N next  /models")
            os.write(master, "/不存在".encode())
            read_until(master, "Find  不存在  No matches")
            os.write(master, b"\x1b")
            read_until(master, "PgUp/Dn  Esc close")
            os.write(master, b"q")
            read_until(master)
            send_line(master, "/exit")
            read_until(master, "\x1b[?1049l")
            assert process.wait(timeout=5) == 0 and not server.calls
        assert termios.tcgetattr(slave) == saved
        with terminal_process([mint, "--tui"], root, dict(env, NO_COLOR="1"), slave) as process:
            first = read_until(master)
            assert "Full screen unavailable" in first and "\x1b[?1049h" not in first, first
            send_line(master, "/exit")
            assert process.wait(timeout=5) == 0 and not server.calls
        with terminal_process([mint, "--tui"], root, dict(env, TERM="dumb"), slave) as process:
            first = read_until(master)
            assert "Full screen unavailable" in first and "\x1b[?1049h" not in first
            send_line(master, "/exit")
            assert process.wait(timeout=5) == 0 and not server.calls


if __name__ == "__main__":
    run_scripted(test_editor, EditorEndpoint)
    run_scripted(test_screen, EditorEndpoint)
