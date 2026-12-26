"""Reject an untrusted loopback certificate before sending the HTTP request.
若本地回环服务器的证书不受信任，应在发送 HTTP 请求前拒绝连接。
"""

from http.server import BaseHTTPRequestHandler
import os
from pathlib import Path
import ssl
import subprocess
import sys
import tempfile

from support.loopback import HTTPServer, serving


def test_untrusted_certificate(mint, openssl, root):
    # Match the host without adding the temporary issuer to the system trust store.
    # 让证书匹配主机地址，不将临时签发者加入系统信任列表。
    (root / "test.cnf").write_text(
        "[req]\nprompt=no\ndistinguished_name=dn\nx509_extensions=ext\n"
        "[dn]\nCN=localhost\n[ext]\nsubjectAltName=IP:127.0.0.1\n",
        encoding="ascii")
    subprocess.run([openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-days", "1", "-config", "test.cnf", "-keyout", "key.pem",
                    "-out", "cert.pem"], cwd=root, check=True, timeout=10)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(str(root / "cert.pem"), str(root / "key.pem"))
    with HTTPServer(("127.0.0.1", 0), BaseHTTPRequestHandler) as server:
        server.socket = context.wrap_socket(server.socket, server_side=True)
        env = {"OPENAI_BASE_URL": f"https://127.0.0.1:{server.server_port}/v1",
               "OPENAI_MODEL": "mint-test", "MINT_PRICE_PER_MTOK": "0.75,0.075,4.50",
               "OPENAI_API_KEY": "fake-tls-key"}
        if os.name == "nt":
            env["SystemRoot"] = os.environ["SystemRoot"]
        with serving(server):
            result = subprocess.run([mint, "hello"], cwd=root, env=env, timeout=10,
                                    capture_output=True, encoding="utf-8")
        assert result.returncode != 0 and not result.stdout, result
        assert "TLS certificate verification failed" in result.stderr, result
        assert env["OPENAI_API_KEY"] not in result.stderr


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        test_untrusted_certificate(Path(sys.argv[1]).resolve(), sys.argv[2], Path(folder))
