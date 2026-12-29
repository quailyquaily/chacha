"""Local M0 integration checks. Certificates and keys live only in a temporary directory."""
import http.client
import io
import os
import select
import socket
import ssl
import subprocess
import sys
import tempfile
import time
from pathlib import Path

body = 'data: {"text":"你好"}\n\ndata: [DONE]\n\n'.encode()


def openssl(*args):
    result = subprocess.run(["openssl", *args], stderr=subprocess.PIPE)
    if result.returncode:
        raise RuntimeError(result.stderr.decode())


def certificates():
    for name in ("ca", "other"):
        openssl("req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                "-nodes", "-keyout", name+".key", "-out", name+".pem", "-days", "2",
                "-subj", "/CN="+name, "-addext", "basicConstraints=critical,CA:TRUE")
    openssl("req", "-newkey", "rsa:2048", "-nodes", "-keyout", "server.key",
            "-out", "server.csr", "-subj", "/CN=localhost")
    for name, host in [("valid", "localhost"), ("wrong", "wrong.invalid"), ("expired", "localhost")]:
        dates = ["-days", "1"]
        if name == "expired":
            dates = ["-not_before", "20000101000000Z", "-not_after", "20010101000000Z"]
        Path("ext").write_text(f"subjectAltName=DNS:{host},DNS:probe.invalid\nextendedKeyUsage=serverAuth\n")
        openssl("x509", "-req", "-in", "server.csr", "-CA", "ca.pem", "-CAkey", "ca.key",
                "-CAcreateserial", "-extfile", "ext", *dates, "-out", name+".pem")


class Response:
    def __init__(self, data):
        self.data = data

    def makefile(self, mode):
        return io.BytesIO(self.data)


def run(case, version=ssl.TLSVersion.TLSv1_3):
    stage = case.split("-")[0]
    dns = stage == "dns"
    cancel = case.endswith("cancel")
    waiting = cancel or case.endswith("timeout")
    with socket.socket(type=socket.SOCK_DGRAM if dns else socket.SOCK_STREAM) as server:
        server.bind(("127.0.0.1", 0))
        port = str(server.getsockname()[1])
        server.settimeout(3)
        if not dns:
            server.listen(0)
        with socket.socket() as filler, socket.socket(type=socket.SOCK_DGRAM) as resolver:
            if stage == "connect":
                filler.connect(server.getsockname())  # Leave the accept queue full.
            env = dict(os.environ, SSL_CERT_FILE="other.pem" if case == "unknown" else "ca.pem",
                       TIMEOUT_MS="350" if waiting else "2500")
            env.pop("DNS_PORT", None)
            if case == "valid":
                env["SHORT_IO"] = "1"
                resolver.bind(("127.0.0.1", 0))
                resolver.settimeout(3)
                env["DNS_PORT"] = str(resolver.getsockname()[1])
            if dns:
                env["DNS_PORT"] = port
            read_fd, write_fd = os.pipe()
            env["CANCEL_FD"] = str(read_fd)
            start = time.monotonic()
            host = "probe.invalid" if dns or case == "valid" else "localhost"
            with subprocess.Popen([probe, host, port],
                                  env=env, pass_fds=(read_fd,), stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE) as proc:
                os.close(read_fd)
                prefix = b""
                try:
                    if case == "valid":
                        query, source = resolver.recvfrom(512)
                        assert query[12:] == b"\x05probe\x07invalid\0\0\1\0\1"
                        reply = query[:2] + bytes.fromhex("8180 0001 0001 0000 0000") + query[12:]
                        resolver.sendto(reply + bytes.fromhex("c00c 0001 0001 00000001 0004 7f000001"), source)
                    if dns:
                        server.recvfrom(512)
                    elif stage != "connect":
                        conn, _ = server.accept()
                        with conn:
                            conn.settimeout(3)
                            if stage != "tls":
                                prefix = serve(conn, case, version, proc, write_fd)
                            elif cancel:
                                os.write(write_fd, b"x")
                            proc.wait(timeout=4)
                    if cancel and stage in ("connect", "dns"):
                        time.sleep(0.04)
                        os.write(write_fd, b"x")
                    out, err = proc.communicate(timeout=4)
                finally:
                    os.close(write_fd)
                elapsed = time.monotonic() - start
                if waiting:
                    expected = stage + (": cancelled" if cancel else ": timeout")
                    assert proc.returncode == 1 and expected.encode() in err, err
                    assert elapsed < (0.32 if cancel else 1.0), elapsed
                    assert cancel or elapsed >= 0.30, elapsed
                elif case == "valid":
                    assert proc.returncode == 0 and version.name.replace("_", ".").encode() in err, err
                    response = http.client.HTTPResponse(Response(prefix + out))
                    response.begin()
                    assert response.status == 200 and response.chunked and response.read() == body
                else:
                    flags = {"wrong": 4, "unknown": 8, "expired": 1}
                    assert proc.returncode == 1 and b"verify=" in err and not out, err
                    assert int(err.split(b"verify=")[1], 16) & flags[case], err
                print(case, version.name if not waiting else "", err.decode().strip(), flush=True)


def serve(conn, case, version, proc, write_fd):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ctx.maximum_version = version
    cert = case if case in ("expired", "wrong") else "valid"
    ctx.load_cert_chain(cert+".pem", "server.key")
    names = []
    ctx.set_servername_callback(lambda sock, name, context: names.append(name))
    try:
        tls = ctx.wrap_socket(conn, server_side=True)
    except ssl.SSLError:
        if case not in ("wrong", "expired", "unknown"):
            print(proc.stderr.read(), file=sys.stderr)
            raise
        return
    with tls:
        assert names == ["probe.invalid" if case == "valid" else "localhost"]
        data = b""
        while b"\r\n\r\n" not in data:
            part = tls.recv(17)
            if not part:
                raise RuntimeError(proc.stderr.read())
            data += part
        assert data.startswith(b"GET / HTTP/1.1\r\n")
        if case.startswith("read"):
            if case.endswith("cancel"):
                os.write(write_fd, b"x")
            proc.wait(timeout=2)
            return
        header = b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Type: text/event-stream\r\n\r\n"
        tls.sendall(header[:9])
        tls.sendall(header[9:])
        for part in (body[:17], body[17:]):
            tls.sendall(b"%x\r\n" % len(part) + part + b"\r\n")
        # Read through both data chunks before allowing the terminating chunk.
        prefix = b""
        while not prefix.endswith(body[17:] + b"\r\n"):
            assert select.select([proc.stdout], [], [], 1)[0], "no streamed output"
            block = os.read(proc.stdout.fileno(), 1024)
            assert block, "early EOF"
            prefix += block
        tls.sendall(b"0\r\n\r\n")
        return prefix


if __name__ == "__main__":
    probe = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory() as tmp:
        os.chdir(tmp)
        certificates()
        run("valid", ssl.TLSVersion.TLSv1_2)
        for case in ("valid", "wrong", "expired", "unknown"):
            run(case)
        for stage in ("dns", "connect", "tls", "read"):
            run(stage+"-timeout")
            run(stage+"-cancel")
