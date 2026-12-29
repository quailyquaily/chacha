"""Compare public clients over one loopback TLS connection per SSE request."""
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import ssl
import statistics
import subprocess
import sys
import threading

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / "m0"))
from check import certificates

data = Path(os.environ["SSE_FILE"]).read_bytes()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def do_POST(self):
        req = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        assert self.path == "/v1/chat/completions"
        assert req["model"] == "demo" and req["stream"] and req["messages"][0]["content"] == "hello"
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(data)


certificates()
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain("valid.pem", "server.key")
server = HTTPServer(("127.0.0.1", 0), Handler)
server.socket = ctx.wrap_socket(server.socket, server_side=True)
threading.Thread(target=server.serve_forever, daemon=True).start()
url = "https://localhost:%d/v1" % server.server_port
env = dict(os.environ, SSL_CERT_FILE="ca.pem", SSL_CERT_DIR=".", GOMAXPROCS="1", NO_PROXY="localhost")
for name, app in [("C", root/"build/ftlc/https_bench"), ("Go", Path.cwd()/"go-client")]:
    output = subprocess.check_output(["/usr/bin/time","-o","peak","-f","%M",app,url], env=env, text=True, timeout=45)
    rows = [list(map(int, line.split())) for line in output.splitlines()]
    assert len(rows) == 50
    first, total, cpu = zip(*rows)
    print(name, "first_us", statistics.median(first), "total_us", statistics.median(total),
          "mean_cpu_us", statistics.mean(cpu), "peak_kib", Path("peak").read_text().strip())
server.shutdown()
