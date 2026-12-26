"""Run scripted HTTP servers inside an isolated integration workspace.
在独立的集成测试工作区中运行按预设脚本响应的 HTTP 服务。
"""

from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, HTTPServer as _HTTPServer
import json
from pathlib import Path
from socketserver import TCPServer, ThreadingMixIn
import sys
import tempfile
import threading

MAX_RESPONSE = 16 * 1024 * 1024


class HTTPServer(_HTTPServer):
    def server_bind(self):
        # Use the bound loopback address directly to skip HTTPServer's synchronous reverse lookup.
        # 直接使用绑定的回环地址，跳过 HTTPServer 的同步反向解析。
        TCPServer.server_bind(self)
        self.server_name, self.server_port = self.server_address[:2]


class ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
    daemon_threads = True


class Endpoint(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        self.server.calls.append((self.path, self.headers.get("Authorization"), json.loads(body)))
        status, reply = self.server.replies.pop(0) if self.server.replies else (400, {})
        self.send_response(status)
        if reply == "oversized":
            self.send_header("Content-Length", str(MAX_RESPONSE + 1))
            self.end_headers()
            return
        if reply == "oversized-no-length":
            self.end_headers()
            try:
                for _ in range(256):
                    self.wfile.write(b"x" * 65536)
                self.wfile.write(b"x")
            except ConnectionError:
                # The client may close the connection when the response exceeds the size limit.
                # 响应超出大小限制时，客户端可能会关闭连接。
                pass
            return
        data = reply if isinstance(reply, bytes) else json.dumps(reply).encode()
        if status == 307:
            self.send_header("Location", "/v1/redirected")
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        try:
            self.wfile.write(data)
        except ConnectionError:
            # A declared size over the limit lets the client stop after reading the headers.
            # 声明的长度超限时，客户端可以读完响应头就关闭连接。
            if len(data) <= MAX_RESPONSE:
                raise


class HeaderEndpoint(Endpoint):
    def do_POST(self):
        self.server.headers.append(self.headers)
        super().do_POST()


@contextmanager
def serving(server):
    thread = threading.Thread(target=server.serve_forever, args=(0.05,), daemon=True)
    thread.start()
    try:
        yield server
    finally:
        server.shutdown()
        thread.join()


def run_scripted(test, *handlers):
    # Keep the executable path absolute when Mint runs inside the temporary workspace.
    # Mint 在临时工作区运行时，使用可执行文件的绝对路径。
    mint = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory() as folder, ExitStack() as stack:
        servers = []
        for handler in handlers or (Endpoint,):
            server = stack.enter_context(HTTPServer(("127.0.0.1", 0), handler))
            servers.append(stack.enter_context(serving(server)))
        test(mint, Path(folder).resolve(), *servers)
