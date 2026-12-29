"""Exercise the public CLI against an ephemeral HTTPS server on loopback."""
import base64
import json
import struct
import zlib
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


def bedrock_frame(event):
    headers = b""
    for key, value in [(b":message-type", b"event"), (b":event-type", b"chunk"),
                       (b":content-type", b"application/json")]:
        headers += bytes([len(key)]) + key + struct.pack(">BH", 7, len(value)) + value
    payload = json.dumps({"bytes": base64.b64encode(json.dumps(event).encode()).decode()}).encode()
    prelude = struct.pack(">II", 16 + len(headers) + len(payload), len(headers))
    message = prelude + struct.pack(">I", zlib.crc32(prelude)) + headers + payload
    return message + struct.pack(">I", zlib.crc32(message))


def exchange(app, ctx, stream, provider, config=False, corrupt=False):
    with socket.socket() as server:
        server.bind(("127.0.0.1", 0))
        server.settimeout(5)
        server.listen()
        base = "https://localhost:%d/v1/" % server.getsockname()[1]
        env = dict(os.environ, CHACHA_PROVIDER=provider, OPENAI_API_KEY="local", SSL_CERT_FILE="ca.pem", OPENAI_BASE_URL=base)
        anthropic = provider in ("anthropic", "minimax")
        gemini = provider == "gemini"
        cloudflare = provider == "cloudflare"
        bedrock = provider == "bedrock"
        azure = provider == "azure"
        responses = provider in ("openai_resp", "sakana", "openai_codex")
        path = "/v1/responses" if responses else "/v1/chat/completions"
        if anthropic:
            env.update(ANTHROPIC_API_KEY="local", ANTHROPIC_BASE_URL=base)
            path = "/v1/messages"
        if provider == "minimax":
            env.update(MINIMAX_BASE_URL=base, MINIMAX_API_KEY="local")
        if gemini:
            env.update(GEMINI_BASE_URL=base, GEMINI_API_KEY="local")
            path = "/v1beta/models/demo:" + ("streamGenerateContent?alt=sse" if stream else "generateContent")
        if cloudflare:
            env.update(CLOUDFLARE_ACCOUNT_ID="acct", CLOUDFLARE_API_TOKEN="local", CLOUDFLARE_BASE_URL=base)
            path = "/v1/accounts/acct/ai/run/demo"
        if bedrock:
            env.update(AWS_ENDPOINT_URL_BEDROCK_RUNTIME=base.removesuffix("/v1/"), AWS_REGION="us-east-1",
                       AWS_ACCESS_KEY_ID="EXAMPLE", AWS_SECRET_ACCESS_KEY="local-secret",
                       AWS_SESSION_TOKEN="", AWS_BEDROCK_MODEL_ARN="demo")
            path = "/model/demo/" + ("invoke-with-response-stream" if stream else "invoke")
        if azure:
            env.update(AZURE_OPENAI_ENDPOINT=base.removesuffix("/v1/"), AZURE_OPENAI_API_KEY="local")
            env.pop("AZURE_OPENAI_API_VERSION", None)
            path = "/openai/deployments/demo/chat/completions?api-version=2024-08-01-preview"
        prompt = '你好 "API"\nline two'
        args = [app, "demo", prompt]
        if not stream:
            args.append("--no-stream")
        if config:
            Path("test.yaml").write_text(
                f"prompt: {json.dumps(prompt, ensure_ascii=False)}\nmax_tokens: 300\ntimeout_seconds: 5\ntests:\n"
                "  - name: local\n    provider: openai\n    api_key_ref: LOCAL_KEY\n"
                f"    api_base: {base}\n    model: demo\n    max_tokens: 128\n")
            env["LOCAL_KEY"] = "local"
            args = [app, "--config", "test.yaml", "run", "local"]
        with subprocess.Popen(args, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0) as proc:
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
                if anthropic:
                    assert fields[b"x-api-key"] == b"local" and b"Authorization" not in fields
                    assert fields[b"anthropic-version"] == b"2023-06-01"
                elif gemini:
                    assert fields[b"x-goog-api-key"] == b"local" and b"Authorization" not in fields
                elif bedrock:
                    assert fields[b"Authorization"].startswith(b"AWS4-HMAC-SHA256 Credential=EXAMPLE/")
                    assert b"X-Amz-Security-Token" not in fields
                elif azure:
                    assert fields[b"api-key"] == b"local" and b"Authorization" not in fields
                else:
                    assert fields[b"Authorization"] == b"Bearer local"
                assert fields[b"Host"] == base.split("/")[2].encode()
                while len(data) < int(fields[b"Content-Length"]):
                    piece = tls.recv(4096)
                    assert piece
                    data += piece
                expected = dict(model="demo", messages=[dict(role="user", content=prompt)])
                if anthropic:
                    expected.update(max_tokens=8192)
                    expected["messages"][0]["content"] = [dict(type="text", text=prompt)]
                    if stream:
                        expected["stream"] = True
                elif gemini:
                    expected = dict(contents=[dict(role="user", parts=[dict(text=prompt)])])
                elif cloudflare:
                    del expected["model"]
                elif bedrock:
                    expected = dict(anthropic_version="bedrock-2023-05-31", max_tokens=10000,
                                    messages=[dict(role="user", content=[dict(type="text", text=prompt)])])
                elif responses:
                    expected = dict(model="demo", input=[dict(role="user", content=[dict(type="input_text", text=prompt)])])
                    if stream:
                        expected["stream"] = True
                elif stream:
                    expected.update(stream=True, stream_options=dict(include_usage=True))
                if config:
                    expected["max_tokens"] = 128
                assert json.loads(data) == expected, data
                fixtures = root / "tests/fixtures"
                prefix = b""
                if stream:
                    mime = b"application/vnd.amazon.eventstream" if bedrock else b"text/event-stream"
                    tls.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: " + mime + b"\r\nTransfer-Encoding: chunked\r\n\r\n")
                    if responses:
                        # An empty terminal output must preserve text from previous events.
                        events = [dict(type="response.output_text.delta", delta=t) for t in ("你", "好!")]
                        events.append(dict(type="response.completed", response=dict(
                            status="completed", output=[], usage=dict(total_tokens=10))))
                        sse = "".join("data: " + json.dumps(ev, ensure_ascii=False) + "\r\n\r\n"
                                      for ev in events).encode()
                    else:
                        name = "gemini" if gemini else "anthropic" if anthropic else "chat"
                        sse = (fixtures / (name + ".sse")).read_bytes().replace(b"\n", b"\r\n")
                    if bedrock:
                        events = [
                            dict(type="message_start", message=dict(model="demo", usage=dict(input_tokens=5))),
                            dict(type="content_block_start", index=0, content_block=dict(type="text", text="")),
                            dict(type="content_block_delta", index=0, delta=dict(type="text_delta", text="你")),
                            dict(type="content_block_delta", index=0, delta=dict(type="text_delta", text="好!")),
                            dict(type="content_block_stop", index=0),
                            dict(type="message_delta", delta=dict(stop_reason="end_turn"), usage=dict(output_tokens=5)),
                            dict(type="message_stop"),
                        ]
                        frames = [bedrock_frame(e) for e in events]
                        if corrupt:
                            bad = frames[0][:-1] + bytes([frames[0][-1] ^ 1])
                            tls.sendall(b"%x\r\n" % len(bad) + bad + b"\r\n0\r\n\r\n")
                            out, err = proc.communicate(timeout=3)
                            assert proc.returncode == 1 and not out and b"invalid or incomplete" in err, err
                            print(app.name, provider, "CRC rejection OK")
                            return
                        prefix_frames = b"".join(frames[:3])
                        chunks = (prefix_frames[:7], prefix_frames[7:], b"".join(frames[3:]))
                    else:
                        cut = sse.index("你".encode())
                        next_event = sse.index(b"data: ", cut)
                        chunks = (sse[:cut+1], sse[cut+1:next_event], sse[next_event:])
                    for i, part in enumerate(chunks):
                        tls.sendall(b"%x\r\n" % len(part) + part + b"\r\n")
                        if i == 1:
                            if config:
                                assert proc.stdout.readline() == b"local (openai / demo)\n"
                            assert select.select([proc.stdout], [], [], 2)[0], "first callback delayed"
                            prefix = os.read(proc.stdout.fileno(), 16)
                            assert prefix == "你".encode()
                    # Gemini may send usage after finishReason. End its HTTP body.
                    if gemini:
                        tls.sendall(b"0\r\n\r\n")
                else:
                    payload = (fixtures / ("anthropic.json" if anthropic else "chat.json")).read_bytes()
                    if gemini or cloudflare or bedrock:
                        payload = (fixtures / (provider + ".json")).read_bytes()
                    if responses:
                        payload = (fixtures / "response.json").read_bytes()
                    tls.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n" % len(payload) + payload)
                out, err = proc.communicate(timeout=3)
                assert proc.returncode == 0, err
                assert prefix + out == "你好!\n".encode(), out
                reason = "tool_calls" if anthropic or gemini or (responses and not stream) else "stop"
                assert err == f"finish={reason} tokens=10\n".encode(), err
                print(app.name, "yaml" if config else provider, "SSE" if stream else "JSON", "OK")


apps = [Path(arg).resolve() for arg in sys.argv[1:]]
with tempfile.TemporaryDirectory() as tmp:
    os.chdir(tmp)
    certificates()
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain("valid.pem", "server.key")
    for app in apps:
        for provider in ("openai", "openai_resp", "azure", "anthropic", "minimax", "sakana", "openai_codex", "gemini", "cloudflare", "bedrock"):
            exchange(app, context, False, provider)
            if provider != "cloudflare":
                exchange(app, context, True, provider)
        exchange(app, context, True, "openai", config=True)
        exchange(app, context, True, "bedrock", corrupt=True)
