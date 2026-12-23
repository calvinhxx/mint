"""Serve local HTML for web input tests.
为联网输入测试提供本地 HTML 页面。
"""

from support.loopback import Endpoint

EVIDENCE = "orchid-page-evidence"


class Page(Endpoint):
    def do_CONNECT(self):
        # Catch any unexpected outbound HTTPS access locally, including the denied GitHub link.
        # 在本地拦截意外的 HTTPS 外部访问，包括被拒绝的 GitHub 链接。
        self.server.tunnels.append(self.path)
        self.send_error(403)

    def do_GET(self):
        self.server.pages.append((self.path, self.headers.get("Authorization")))
        if self.path == "/redir":
            self.send_response(302)
            self.send_header("Location", "/read")
            self.end_headers()
            return
        if self.path == "/redir-private":
            self.send_response(302)
            self.send_header("Location", "http://169.254.169.254/latest/meta-data")
            self.end_headers()
            return
        if self.path == "/redir-loop":
            self.send_response(302)
            self.send_header("Location", "/redir-loop")
            self.end_headers()
            return
        data = f"<p>{EVIDENCE}</p>".encode()
        self.send_response(404 if self.path == "/missing" else 200)
        self.send_header("Content-Type", "text/html")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)
