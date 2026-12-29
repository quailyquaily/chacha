"""Exercise the four model tools without network access beyond loopback."""
import csv
import http.server
import json
import os
from pathlib import Path
import ssl
import subprocess
import sys
import tempfile
import threading

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root/"m0"))
from check import certificates


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        assert self.headers["Authorization"] == "Bearer local-key"
        body = self.rfile.read(int(self.headers["Content-Length"]))
        if self.path == "/v1/images/edits":
            assert body.count(b'name="image[]"') == 3
            data = dict(data=[dict(b64_json="AAH/AA==")])
        elif self.path == "/v1/images/generations":
            assert "prompt" in json.loads(body)
            data = dict(data=[dict(b64_json="AAH/AA==")])
        elif self.path == "/v1/systemone":
            req = json.loads(body)
            assert set(req) == {"state","questions","model"}
            data = dict(answers=dict(answer=dict(type="noul",noul=.9)),model=req["model"],
                        usage=dict(input_tokens=10,output_tokens=0))
        elif self.path == "/v1/chat/completions":
            req = json.loads(body)
            prompt = req["messages"][-1]["content"]
            tool = req.get("tools")
            if tool:
                name = tool[0]["function"]["name"]
                args = dict(city="Tokyo") if name=="get_weather" else dict(text=prompt)
                message = dict(tool_calls=[dict(index=0,type="function",id="call1",
                                                function=dict(name=name,arguments=json.dumps(args)))])
            elif "population_millions" in prompt:
                message = dict(content=json.dumps(dict(city="Tokyo",country="Japan",population_millions=14)))
            elif req.get("stream"):
                message = dict(content=prompt)
            else:
                message = dict(content="modelcheck-ok")
            choice = dict(index=0,finish_reason="tool_calls" if tool else "stop")
            choice["delta" if req.get("stream") else "message"] = message
            data = dict(model=req["model"],choices=[choice],
                        usage=dict(prompt_tokens=100,completion_tokens=10,total_tokens=110,
                                   prompt_tokens_details=dict(cached_tokens=20 if "cache-ok" in prompt else 0)))
            if req.get("stream"):
                self.send_response(200)
                self.send_header("Content-Type","text/event-stream")
                self.end_headers()
                self.wfile.write(b"data: "+json.dumps(data).encode()+b"\n\ndata: [DONE]\n\n")
                return
        else:
            raise AssertionError(self.path)
        data = json.dumps(data).encode()
        self.send_response(200)
        self.send_header("Content-Length",str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def run(tool,*args):
    p = subprocess.run([bins/tool,*args],capture_output=True,text=True,timeout=20)
    assert "local-key" not in p.stdout+p.stderr
    assert p.returncode==0,(tool,p.stdout,p.stderr)
    return p.stdout


bins=Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as tmp:
    os.chdir(tmp)
    certificates()
    server=http.server.ThreadingHTTPServer(("127.0.0.1",0),Handler)
    ctx=ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain("valid.pem","server.key")
    server.socket=ctx.wrap_socket(server.socket,server_side=True)
    threading.Thread(target=server.serve_forever,daemon=True).start()
    base="https://localhost:%d/v1"%server.server_port
    os.environ.update(SSL_CERT_FILE="ca.pem",OPENAI_BASE_URL=base,OPENAI_API_KEY="local-key",TYPESAFE_API_KEY="local-key")
    Path("models.yaml").write_text(f"""providers:
  - name: openai
    api_base: {base}
    models:
      - gpt-4o-mini
      - gpt-4o
""")
    out=run("modelcheck","--config","models.yaml","--parallel","2","--json","report.json")
    report=json.loads(Path("report.json").read_text())
    assert len(report)==2 and all(len(m["cases"])==5 for m in report)
    assert "Result: 10 passed, 0 failed, 0 skipped" in out and out.count("PASS 20.0%")==2,out
    assert "\033[" not in out and "report written to report.json" in out
    listing=run("modelcheck","--config","models.yaml","--list","--color","always")
    assert "\033[1mPRICE\033[0m" in listing and "\033[32mOPENAI_API_KEY\033[0m" in listing
    Path("speed.yaml").write_text(f"""attempts: 2
echo_text: expected
temperature: 0
tests:
  - name: demo
    provider: openai
    api_key_ref: OPENAI_API_KEY
    api_base: {base}
    model: gpt-4o-mini
""")
    for method in ("echo","toolcalling"):
        output=run("speedtest","--config","speed.yaml","--method",method,"run","demo")
        rows=list(csv.DictReader(output.splitlines()))
        assert len(rows)==2 and all(row["ok"]=="1" and int(row["first_ms"])>=0 for row in rows)
    cases=root.parent/"uniai/cmd/evalbench/cases/dataset.jsonl"
    assert "cases=614" in run("evalbench","--cases",cases,"--dry-run")
    assert subprocess.run([bins/"evalbench","--cases",cases,"--dryrun","--api-base",base]).returncode==2
    scores=json.loads(run("evalbench","--cases",cases,"--limit","1","--repeat","2","--warmup","1","--api-base",base))
    assert scores["accuracy"]==1 and scores["tokens"]==20 and abs(scores["brier"]-.01)<1e-8
    Path("p.png").write_bytes(b"\x89PNG\r\n\x1a\n\0")
    run("imagetest","--provider","openai","--sample1","p.png","--sample2","p.png","--sample3","p.png")
    for mode in ("edit","generate"):
        assert Path(f"out/openai-{mode}-1.png").read_bytes()==b"\0\1\xff\0"
    server.shutdown()
    print("modelcheck, speedtest, evalbench and imagetest OK")
