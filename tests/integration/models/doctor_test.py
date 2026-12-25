"""Check local diagnostics and credential-free HTTP probes against a loopback server.
使用本地回环服务检查离线诊断和不携带凭据的 HTTP 探测。
"""

from http.server import BaseHTTPRequestHandler
import os
import socket
import subprocess

from support.cli import isolated_env
from support.loopback import run_scripted
from support.responses import KEY


class Probe(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_HEAD(self):
        self.server.calls.append((self.command, self.path, self.headers))
        self.send_response(self.server.status)
        if self.server.status == 302:
            self.send_header("Location", "/private-redirect")
        self.end_headers()

    # Record unexpected methods too, including inference and redirects followed as GET.
    # 同样记录意外的请求方法，包括模型推理和重定向后的 GET 请求。
    do_GET = do_POST = do_CONNECT = do_HEAD


def test_doctor(mint, root, server):
    base = f"http://127.0.0.1:{server.server_port}"
    proxy = "http://private-proxy:private-password@127.0.0.1:1"
    env = isolated_env(root, OPENAI_API_KEY=KEY, OPENAI_BASE_URL=base + "/v1/",
                       MINT_PRICE_PER_MTOK="1,0.1,2", HTTPS_PROXY=proxy, ALL_PROXY=proxy,
                       http_proxy=proxy, NO_PROXY="private-bypass", ANTHROPIC_API_KEY="private-key",
                       ANTHROPIC_BASE_URL=base + "/gateway/messages")

    def invoke(*args, **settings):
        isolated = {name: value for name, value in {**env, **settings}.items() if value is not None}
        result = subprocess.run([mint, *args], cwd=root, env=isolated,
                                capture_output=True, encoding="utf-8", input="", timeout=22)
        output = result.stdout + result.stderr
        assert KEY not in output and "private-" not in output, output
        return result.returncode, output

    def run(*args, status=401, **settings):
        server.calls, server.status = [], status
        code, output = invoke("--doctor", *args, **settings)
        if settings.get("OPENAI_API_KEY", KEY) is None:
            assert code == 1 and "OPENAI_API_KEY" in output, output
        else:
            assert code == 0, output
        assert output.startswith("Mint ") and "Build  " in output, output
        assert "Terminal  non-interactive (stdin is not a terminal)" in output, output
        if "shell=yes" in output:
            expected_shell = "Windows PowerShell" if os.name == "nt" else "/bin/sh"
            assert f"Command shell  {expected_shell}" in output and "Shell sandbox  " in output, output
            if os.name == "nt":
                assert "Shell sandbox  unavailable" in output, output
        else:
            assert "Command shell  " not in output and "Shell sandbox  " not in output, output
        assert "HTTP runtime  libcurl " in output and "  TLS " in output, output
        assert "connect 15s, total 120s" in output, output
        if not args:
            assert not server.calls and "HEAD HTTP" not in output, output
            return
        assert f"HEAD HTTP {status}" in output and len(server.calls) == 1, (output, server.calls)
        method, path, headers = server.calls[0]
        expected = "/gateway/messages/" if settings.get("MINT_PROVIDER") == "anthropic" else "/v1/"
        assert (method, path) == ("HEAD", expected)
        assert not any(name in headers for name in ("Authorization", "Proxy-Authorization", "x-api-key"))
        assert headers.get("Content-Length", "0") == "0" and "Transfer-Encoding" not in headers
        assert KEY not in str(headers) and "private-" not in str(headers)

    run()
    if os.name == "nt":
        code, help_text = invoke("--help")
        assert code == 0
        if "mint --shell " in help_text:
            assert "Windows PowerShell" in help_text and "Only off is available" in help_text
            # Refuse unsupported isolation before starting commands, hooks or inference.
            # 遇到无法提供的隔离模式时，在启动命令、钩子或模型请求前拒绝执行。
            for mode in ("read-only", "workspace-write"):
                code, error = invoke("--shell", "--sandbox", mode, "--yes", "test")
                assert code != 0 and "sandbox policy is unavailable" in error and not server.calls, error
                code, error = invoke("--hook", "pre_turn=echo ok", "test", MINT_SHELL_SANDBOX=mode)
                assert code != 0 and "sandbox policy is unavailable" in error and not server.calls, error
    code, hint = invoke("--doctor", OPENAI_API_KEY=None, OPENAI_BASE_URL=None,
                        ANTHROPIC_API_KEY=None, ANTHROPIC_BASE_URL=None, MINT_PRICE_PER_MTOK=None,
                        GEMINI_API_KEY="private-gemini-key", MINT_MODELS_DEV="off")
    assert code == 1 and "Configured locally  google (Gemini)" in hint, hint
    assert "mint --provider google --doctor" in hint and "Model access  unverified" in hint, hint
    assert not server.calls
    for flag in ("--models", "--doctor"):
        code, output = invoke(flag, MINT_RUN_USD="0.5")
        assert code == 0 and "Remaining $0.500000 of $0.500000" in output and not server.calls, output
    code, output = invoke("--doctor", "network", MINT_RUN_USD="invalid")
    assert code != 0 and "MINT_RUN_USD" in output and not server.calls, output
    run("network")
    run("network", status=302)
    run("network", MINT_PROVIDER="anthropic")
    run(OPENAI_API_KEY=None)
    run("network", OPENAI_API_KEY=None)

    # The TCP handshake succeeds, but no server answers the TLS handshake.
    # TCP 握手成功，但服务端不响应 TLS 握手。
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as stalled:
        stalled.bind(("127.0.0.1", 0))
        stalled.listen(1)
        url = f"https://127.0.0.1:{stalled.getsockname()[1]}/v1"
        code, output = invoke("--doctor", "network", OPENAI_BASE_URL=url)
        assert code != 0 and "API connection timed out after " in output and "(limit 4s)" in output, output
        assert "proxy" in output.lower() or "TLS" in output, output

    # Plain HTTP can send HEAD immediately. A silent peer then exhausts the request deadline.
    # 明文 HTTP 能立即发出 HEAD 请求。对端一直不响应时应耗尽请求总时限。
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as silent:
        silent.bind(("127.0.0.1", 0))
        silent.listen(1)
        url = f"http://127.0.0.1:{silent.getsockname()[1]}/v1"
        code, output = invoke("--doctor", "network", OPENAI_BASE_URL=url)
        assert code != 0 and "API request timed out after " in output and "(limit 8s)" in output, output

    # Keep a port bound but not listening so another process cannot race the failed request.
    # 绑定端口但不监听，防止其他进程抢占端口并接收本应失败的请求。
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as refused:
        refused.bind(("127.0.0.1", 0))
        url = f"http://127.0.0.1:{refused.getsockname()[1]}/v1"
        code, output = invoke("test connection", OPENAI_BASE_URL=url)
        assert code != 0 and "connection" in output.lower() and "/doctor network" in output, output
        assert "autoProxy=true" not in output, output
        if "timed out" in output:
            assert "timed out after " in output and "(limit 15s)" in output, output
        for label in ("Requests 1/", "Reserved Output", "Reserved $", "usage unconfirmed"):
            assert label in output, output
        assert "est. $" not in output.lower(), output

        code, output = invoke("test connection", OPENAI_BASE_URL=url, WSL_DISTRO_NAME="Ubuntu-22.04")
        assert code != 0 and "HTTPS_PROXY" in output and "autoProxy=true" in output, output

        dead_proxy = f"http://127.0.0.1:{refused.getsockname()[1]}"
        code, output = invoke("--doctor", "network", OPENAI_BASE_URL="https://api.openai.com/v1",
                              HTTPS_PROXY=dead_proxy, ALL_PROXY=dead_proxy, WSL_DISTRO_NAME="Ubuntu-22.04")
        assert code != 0 and "HEAD failed." in output, output
        assert "wslinfo --networking-mode" in output and "autoProxy=true" in output, output


if __name__ == "__main__":
    run_scripted(test_doctor, Probe)
