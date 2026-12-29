"""Exercise streaming uploads, task cancellation and Realtime on loopback."""
import base64
import hashlib
import json
import os
from pathlib import Path
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "m0"))
from check import certificates


def client_frame(reader, op=1):
    first, size = reader.read(2)
    assert first == 128 + op and size & 128
    size &= 127
    if size >= 126:
        size = int.from_bytes(reader.read(2 if size == 126 else 8), "big")
    mask = reader.read(4)
    body = bytes(x ^ mask[i % 4] for i, x in enumerate(reader.read(size)))
    return json.loads(body) if op == 1 else body


def frame(body, first=129):
    if len(body) < 126:
        return bytes([first, len(body)]) + body
    return bytes([first, 126]) + struct.pack(">H", len(body)) + body


def websocket(conn, reader, headers):
    key = headers[b"sec-websocket-key"] + b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
    accept = base64.b64encode(hashlib.sha1(key).digest())
    conn.sendall(b"HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n"
                 b"Sec-WebSocket-Accept: " + accept + b"\r\n\r\n" + frame(b'{"type":"session.created"}'))
    update = client_frame(reader)
    assert update["session"]["audio"]["output"]["format"] == {"rate": 24000, "type": "audio/pcm"}
    conn.sendall(frame(b'{"type":"session.updated"}'))
    assert client_frame(reader)["item"]["content"][0]["text"] == "test"
    assert client_frame(reader)["type"] == "response.create"
    conn.sendall(frame(b'{"type":"response.output_', 1) + frame(b"ping", 137) +
                 frame(b'audio.delta","delta":"AAH/AA=="}', 128))
    assert client_frame(reader, 10) == b"ping"
    conn.sendall(frame(b'{"type":"response.done","response":{"status":"completed","usage":'
                       b'{"input_tokens":10,"input_token_details":{"text_tokens":10},"output_tokens":2,"output_token_details":{"audio_tokens":2}}}}'))
    assert client_frame(reader, 8) == b"\x03\xe8"


def exercise(app, scenario, ctx):
    with socket.socket() as server:
        server.bind(("127.0.0.1", 0))
        server.listen()
        server.settimeout(5)
        base = "https://localhost:%d" % server.getsockname()[1]
        task = scenario in ("timeout", "cancel")
        with subprocess.Popen([app, scenario, base if task else base+"/v1"], stdin=subprocess.PIPE) as proc:
            try:
                for step in range(2 if task else 1):
                    sock, _ = server.accept()
                    sock.settimeout(4)
                    with ctx.wrap_socket(sock, server_side=True) as conn, conn.makefile("rb") as reader:
                        path = reader.readline().split()[1]
                        headers = {}
                        for line in iter(reader.readline, b"\r\n"):
                            k, v = line.split(b":", 1)
                            headers[k.lower()] = v.strip()
                        if scenario == "ws":
                            assert path == b"/v1/realtime?model=gpt-realtime-2.1-mini"
                            websocket(conn, reader, headers)
                            continue
                        body = reader.read(int(headers[b"content-length"]))
                        if task:
                            assert path.endswith(b"/query" if step else b"/submit")
                            if step:
                                assert request_id == headers[b"x-api-request-id"] and body == b"{}"
                            request_id = headers[b"x-api-request-id"]
                            status = b"20000002" if step else b"20000000"
                            response = b"X-Api-Status-Code: " + status + b"\r\n"
                            data = b"{}"
                        else:
                            assert path == b"/v1/audio/transcriptions"
                            boundary = headers[b"content-type"].split(b"boundary=")[1]
                            part = body.split(b"--"+boundary)[-2]
                            assert part.split(b"\r\n\r\n", 1)[1] == bytes(i % 251 for i in range(70001))+b"\r\n"
                            response = b""
                            data = b'{"text":"ok"}'
                        conn.sendall(b"HTTP/1.1 200 OK\r\n"+response+b"Content-Length: %d\r\n\r\n" % len(data)+data)
                if scenario == "cancel":
                    time.sleep(.05)
                    proc.stdin.write(b"x")
                    proc.stdin.flush()
                assert proc.wait(timeout=1.5) == 0
            finally:
                if proc.poll() is None:
                    proc.kill()
    print(app.name, scenario, "passed")


apps = [Path(p).resolve() for p in sys.argv[1:]]
with tempfile.TemporaryDirectory() as tmp:
    os.chdir(tmp)
    certificates()
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain("valid.pem", "server.key")
    for app in apps:
        for scenario in ("upload", "ws", "timeout", "cancel"):
            exercise(app, scenario, ctx)
