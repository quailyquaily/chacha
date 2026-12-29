"""Local OAuth and subscription proxy integration. All tokens are synthetic."""
import base64
import concurrent.futures
import hashlib
import http.client
import http.server
import json
import os
from pathlib import Path
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
from urllib.parse import parse_qs, urlsplit

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "m0"))
from check import certificates


class Backend(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, obj, status=200):
        data = json.dumps(obj).encode()
        self.send_response(status)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        assert self.path == "/.well-known/openid-configuration"
        self.reply(dict(issuer=base, token_endpoint=base+"/token",
                        device_authorization_endpoint=base+"/device", revocation_endpoint=base+"/revoke"))

    def do_POST(self):
        data = self.rfile.read(int(self.headers["Content-Length"]))
        if self.headers["Content-Type"].startswith("application/json"):
            body = json.loads(data)
        else:
            body = dict((k, v[0]) for k, v in parse_qs(data.decode()).items())
        if self.path == "/api/accounts/deviceauth/usercode":
            self.reply(dict(device_auth_id="auth", user_code="AB-CD", interval="1"))
        elif self.path == "/api/accounts/deviceauth/token":
            assert body == dict(device_auth_id="auth", user_code="AB-CD")
            self.reply(dict(authorization_code="test", code_verifier="verifier"))
        elif self.path == "/device":
            self.reply(dict(device_code="device", user_code="EF-GH", interval=1, verification_uri=base+"/login"))
        elif self.path == "/revoke":
            assert body["token"] == "rotated-secret"
            self.reply({})
        elif self.path in ("/oauth/token", "/v1/oauth/token", "/token"):
            if body["grant_type"] == "refresh_token":
                assert body["refresh_token"] in ("private-refresh", "rotated-secret")
                self.server.refreshes += 1
                self.reply(dict(access_token="fresh-secret", refresh_token="rotated-secret", expires_in=3600))
            else:
                if self.path == "/v1/oauth/token":
                    digest = hashlib.sha256(body["code_verifier"].encode()).digest()
                    assert base64.urlsafe_b64encode(digest).decode().rstrip("=") == self.server.challenge
                    assert body["code"] == "code+test"
                elif self.path == "/oauth/token":
                    assert body["code_verifier"] == "verifier"
                else:
                    assert body["device_code"] == "device"
                claims = base64.urlsafe_b64encode(b'{"chatgpt_account_id":"account-id"}').decode().rstrip("=")
                self.reply(dict(access_token="old-secret", refresh_token="private-refresh", expires_in=3600,
                                id_token="test."+claims+".test", account={"uuid":"account-id"} if self.path.startswith("/v1/") else {}))
        else:
            inference(self, body)


def login(app, kind):
    path = Path(kind+".json")
    opts = ["--backend", kind, "--issuer", base, "--token-file", str(path)]
    with subprocess.Popen([app,"login",*opts], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as proc:
        line = proc.stdout.readline()
        if kind == "claude" and line:
            params = parse_qs(urlsplit(line.split()[1]).query)
            server.challenge = params["code_challenge"][0]
            proc.stdin.write("https://example.org/?code=code%2Btest&state="+params["state"][0]+"\n")
            proc.stdin.flush()
        out, err = proc.communicate(timeout=6)
        assert proc.returncode == 0 and "secret" not in out+err+line, (kind, err)
    assert path.stat().st_mode & 0o777 == 0o600
    assert json.loads(path.read_text())["access_token"] == "old-secret"
    for action in ("status","refresh","status"):
        p = subprocess.run([app,action,*opts],capture_output=True,text=True,timeout=5)
        assert p.returncode == 0 and "secret" not in p.stdout+p.stderr, (kind,action,p.stderr)
        if action=="status":
            assert "expired=0" in p.stdout
    token = json.loads(path.read_text())
    assert token["access_token"]=="fresh-secret" and token["refresh_token"]=="rotated-secret"
    if kind=="codex":
        assert token["account_id"]=="account-id"
    print(kind, "login and rotation OK", flush=True)
    return opts


def inference(handler, body):
    model = body["model"]
    auth = handler.headers.get("Authorization")
    if auth == "Bearer old-secret" or model=="denied":
        handler.reply({"error":{"message":"old-secret fresh-secret private-refresh"}},401)
        return
    assert auth=="Bearer fresh-secret" and not handler.headers.get("X-Api-Key")
    if model.startswith("claude-"):
        assert handler.path=="/v1/messages?beta=true"
        assert "oauth-" in handler.headers["anthropic-beta"]
        identity=json.loads(body["metadata"]["user_id"])
        assert identity["session_id"]==handler.headers["x-claude-code-session-id"]
        assert identity["device_id"]==hashlib.sha256(b"uniai/claudecode/account-id").hexdigest()
        assert body["system"][0]["text"].startswith("You are Claude Code")
        handler.reply(dict(id="id",model=model,stop_reason="end_turn",content=[dict(type="text",text="claude")]))
        return
    assert handler.path=="/v1/responses"
    if model.startswith("grok-"):
        assert not handler.headers.get("ChatGPT-Account-ID")
    else:
        assert handler.headers["ChatGPT-Account-ID"]=="account-id"
        assert body["store"] is False and body["stream"] and body["instructions"]
    if body.get("prompt_cache_key"):
        assert handler.headers["session-id"]==handler.headers["x-client-request-id"]==body["prompt_cache_key"]
    value=body["input"]
    if isinstance(value,list):
        value=value[0]["content"][0]["text"]
    if value=="disconnected":
        server.entered.set()
        handler.connection.settimeout(2)
        try:
            if not handler.connection.recv(1):
                server.disconnected.set()
        except (ConnectionResetError,ssl.SSLEOFError):
            server.disconnected.set()
        return
    output=[dict(type="message",content=[dict(type="output_text",text=value)])]
    if value=="delta-only": output=[]
    if body.get("tools") and body["tools"][0]["type"]=="image_generation":
        output=[dict(type="image_generation_call",result="AAH/AA==")]
    result=dict(id="r",model=model,status="completed",output=output,
                usage=dict(input_tokens=3,output_tokens=1,total_tokens=4))
    if not body.get("stream"):
        handler.reply(result)
        return
    handler.send_response(200)
    handler.send_header("Content-Type","text/event-stream")
    handler.end_headers()
    for event in [dict(type="response.output_text.delta",delta=value),
                  dict(type="response.completed",response=result)]:
        handler.wfile.write(b"data: "+json.dumps(event).encode()+b"\n\n")
        handler.wfile.flush()
        if event.get("delta")=="stream-now":
            assert server.forwarded.wait(3)


def proxy(app):
    server.entered=threading.Event()
    server.disconnected=threading.Event()
    server.forwarded=threading.Event()
    token=Path("codex.json")
    saved=json.loads(token.read_text())
    saved["access_token"]="old-secret"
    token.write_text(json.dumps(saved))
    before=server.refreshes
    os.environ["CHACHA_PROXY_TOKEN"]="downstream-token"
    with subprocess.Popen([app,"serve","--listen","127.0.0.1:0","--codex-token-file","codex.json",
                           "--grok-token-file","grok.json","--claude-token-file","claude.json",
                           "--issuer",base,"--api-base",base+"/v1","--model","gpt-test","--refresh-interval","0"],
                          stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True) as proc:
        try:
            port=int(proc.stdout.readline().strip().split(":")[-1])
            def request(path,body=None):
                c=http.client.HTTPConnection("127.0.0.1",port,timeout=6)
                c.request("POST" if body else "GET",path,json.dumps(body) if body else None,
                          {"Authorization":"Bearer downstream-token"})
                return c,c.getresponse()

            def post(text,model="gpt-test",status=200):
                c,r=request("/v1/chat/completions",dict(messages=[dict(role="user",content=text)],model=model))
                data=r.read()
                c.close()
                assert r.status==status and b"secret" not in data and b"downstream-token" not in data,(r.status,data)
                if status==200:
                    return json.loads(data)["choices"][0]["message"]["content"]

            c,r=request("/healthz")
            assert json.loads(r.read())["status"]=="ok"
            c.close()
            c=http.client.HTTPConnection("127.0.0.1",port,timeout=4)
            c.request("POST","/v1/responses","{}")
            assert c.getresponse().status==401
            c.close()
            texts=["isolated-%d"%i for i in range(8)]
            with concurrent.futures.ThreadPoolExecutor(4) as pool:
                assert list(pool.map(post,texts))==texts
            assert server.refreshes==before+1
            assert post("ok","grok-test")=="ok"
            assert post("ok","claude-test")=="claude"
            post("ok","denied",502)
            c,r=request("/v1/responses",dict(input="hello",prompt_cache_key="cachekey"))
            assert json.loads(r.read())["output"][0]["content"][0]["text"]=="hello"
            c.close()
            c,r=request("/v1/responses",dict(input="delta-only"))
            assert json.loads(r.read())["output"][0]["content"][0]["text"]=="delta-only"
            c.close()
            c,r=request("/v1/images/generations",dict(model="gpt-image-1",prompt="cat"))
            assert json.loads(r.read())["data"][0]["b64_json"]=="AAH/AA=="
            c.close()
            c,r=request("/v1/chat/completions",dict(stream=True,messages=[dict(role="user",content="stream-now")]))
            first=r.readline()
            assert b"stream-now" in first,first
            server.forwarded.set()
            assert b"[DONE]" in r.read()
            c.close()
            c,r=request("/v1/responses",dict(input="hello",stream=True))
            data=r.read()
            assert b"response.output_text.delta" in data and b"response.completed" in data
            c.close()
            c=http.client.HTTPConnection("127.0.0.1",port,timeout=4)
            c.request("POST","/v1/responses",json.dumps(dict(input="disconnected")),{"Authorization":"Bearer downstream-token"})
            assert server.entered.wait(3)
            c.close()
            assert server.disconnected.wait(1.5)
            print("proxy routing, concurrency, refresh, redaction, SSE, cancellation OK")
        finally:
            proc.terminate()
            out,err=proc.communicate(timeout=5)
            assert "secret" not in out+err


def main(app):
    global server,base
    with tempfile.TemporaryDirectory() as tmp:
        os.chdir(tmp)
        certificates()
        ctx=ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain("valid.pem","server.key")
        server=http.server.ThreadingHTTPServer(("127.0.0.1",0),Backend)
        server.socket=ctx.wrap_socket(server.socket,server_side=True)
        server.refreshes=0
        base="https://localhost:%d"%server.server_port
        os.environ["SSL_CERT_FILE"]="ca.pem"
        threading.Thread(target=server.serve_forever,daemon=True).start()
        opts=[login(app,k) for k in ("codex","grok","claude")]
        proxy(app)
        for options in opts:
            subprocess.run([app,"logout",*options],check=True,timeout=5)
            assert not Path(options[-1]).exists()
        server.shutdown()


if __name__=="__main__":
    main(Path(sys.argv[1]).resolve())
