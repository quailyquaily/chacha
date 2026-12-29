"""Exercise the public CLI against an ephemeral HTTPS server on loopback."""
import json
import os
from pathlib import Path
import select
import socket
import ssl
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / "m0"))
from check import certificates


def exchange(app, ctx, stream, provider):
    with socket.socket() as server:
        server.bind(("127.0.0.1", 0))
        server.settimeout(5)
        server.listen()
        base = "https://localhost:%d/v1/" % server.getsockname()[1]
        env = dict(os.environ, CHACHA_PROVIDER=provider, OPENAI_API_KEY="local", SSL_CERT_FILE="ca.pem", OPENAI_BASE_URL=base)
        azure = provider == "azure"
        responses = provider == "openai_resp"
        path = "/v1/responses" if responses else "/v1/chat/completions"
        if azure:
            env.update(AZURE_OPENAI_ENDPOINT=base.removesuffix("/v1/"), AZURE_OPENAI_API_KEY="local")
            env.pop("AZURE_OPENAI_API_VERSION", None)
            path = "/openai/deployments/demo/chat/completions?api-version=2024-08-01-preview"
        prompt = '你好 "API"\nline two'
        args = [app, "demo", prompt]
        if not stream:
            args.append("--no-stream")
        with subprocess.Popen(args, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
            conn, _ = server.accept()
            conn.settimeout(4)
            with ctx.wrap_socket(conn, server_side=True) as tls:
                data = b""
                while b"\r\n\r\n" not in data:
                    piece = tls.recv(4096)
                    assert piece, proc.stderr.read()
                    data += piece
                headers, data = data.split(b"\r\n\r\n", 1)
                assert headers.startswith(f"POST {path} HTTP/1.1\r\n".encode())
                fields = dict(row.split(b": ", 1) for row in headers.split(b"\r\n")[1:])
                if azure:
                    assert fields[b"api-key"] == b"local" and b"Authorization" not in fields
                else:
                    assert fields[b"Authorization"] == b"Bearer local"
                assert fields[b"Host"] == base.split("/")[2].encode()
                while len(data) < int(fields[b"Content-Length"]):
                    piece = tls.recv(4096)
                    assert piece
                    data += piece
                expected = dict(model="demo", messages=[dict(role="user", content=prompt)])
                if responses:
                    expected = dict(model="demo", input=[dict(role="user", content=[dict(type="input_text", text=prompt)])])
                    if stream:
                        expected["stream"] = True
                elif stream:
                    expected.update(stream=True, stream_options=dict(include_usage=True))
                assert json.loads(data) == expected, data
                fixtures = root / "tests/fixtures"
                prefix = b""
                if stream:
                    tls.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n")
                    if responses:
                        # An empty terminal output must preserve text from previous events.
                        events = [dict(type="response.output_text.delta", delta=t) for t in ("你", "好!")]
                        events.append(dict(type="response.completed", response=dict(
                            status="completed", output=[], usage=dict(total_tokens=10))))
                        sse = "".join("data: " + json.dumps(ev, ensure_ascii=False) + "\r\n\r\n"
                                      for ev in events).encode()
                    else:
                        sse = (fixtures / "chat.sse").read_bytes().replace(b"\n", b"\r\n")
                    cut = sse.index("你".encode())
                    next_event = sse.index(b"data: ", cut)
                    chunks = (sse[:cut+1], sse[cut+1:next_event], sse[next_event:])
                    for i, part in enumerate(chunks):
                        tls.sendall(b"%x\r\n" % len(part) + part + b"\r\n")
                        if i == 1:
                            assert select.select([proc.stdout], [], [], 2)[0], "first callback delayed"
                            prefix = os.read(proc.stdout.fileno(), 16)
                            assert prefix == "你".encode()
                    # Keep the connection open after the terminal event.
                else:
                    payload = (fixtures / "chat.json").read_bytes()
                    if responses:
                        payload = (fixtures / "response.json").read_bytes()
                    tls.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n" % len(payload) + payload)
                out, err = proc.communicate(timeout=3)
                assert proc.returncode == 0, err
                assert prefix + out == "你好!\n".encode(), out
                reason = "tool_calls" if responses and not stream else "stop"
                assert err == f"finish={reason} tokens=10\n".encode(), err
                print(app.name, provider, "SSE" if stream else "JSON", "OK")


apps = [Path(arg).resolve() for arg in sys.argv[1:]]
with tempfile.TemporaryDirectory() as tmp:
    os.chdir(tmp)
    certificates()
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain("valid.pem", "server.key")
    for app in apps:
        for provider in ("openai", "openai_resp", "azure"):
            exchange(app, context, False, provider)
            exchange(app, context, True, provider)
