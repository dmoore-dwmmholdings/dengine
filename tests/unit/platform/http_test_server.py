#!/usr/bin/env python3
"""Local test server for the HTTPS client tests (test_http_loopback.c, DENG-943, PFL-R89.AC1).

Listens on 127.0.0.1 only, on two ports the OS picks:
  - plain HTTP, for the happy path (the client allows http to loopback in the tests);
  - HTTPS with the self-signed certificate in http_fixture/ (TEST ONLY: it is in no trust store,
    so every client that checks certificates must refuse it).

Prints one line "PORTS <http> <https>" on stdout, then serves until GET /quit, until its parent
process goes away, or for at most --lifetime seconds.

Endpoints (both ports):
  /echo              the request body back; X-Method, X-UA and X-Test-Echo (the X-Test header)
  /status/N          status N; ?retry_after=S adds Retry-After: S
  /flaky?key=K&fail=N&status=S   the first N hits of key K answer S (default 503), then 200 "ok"
  /hits?key=K        how many times /flaky was hit for K
  /slow?ms=N         waits N ms, then 200 "slow"
  /big?n=N           N bytes of 'x'
  /stats             "tls_attempts=A tls_failures=F tls_requests=R"
  /quit              200, then the server stops
"""
import argparse
import http.server
import os
import socketserver
import ssl
import sys
import threading
import time
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
CERT = os.path.join(HERE, "http_fixture", "selfsigned_cert.pem")
KEY = os.path.join(HERE, "http_fixture", "selfsigned_key.pem")

lock = threading.Lock()
stats = {"tls_attempts": 0, "tls_failures": 0, "tls_requests": 0}
hits = {}
stop = threading.Event()


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):  # quiet
        pass

    def reply(self, status, body=b"", headers=None):
        self.send_response(status)
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD" and body:
            self.wfile.write(body)

    def handle_any(self):
        if isinstance(self.connection, ssl.SSLSocket):
            with lock:
                stats["tls_requests"] += 1
        n = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(n) if n > 0 else b""
        url = urllib.parse.urlsplit(self.path)
        q = dict(urllib.parse.parse_qsl(url.query))
        path = url.path
        try:
            if path == "/echo":
                self.reply(200, body, {
                    "X-Method": self.command,
                    "X-UA": self.headers.get("User-Agent", ""),
                    "X-Test-Echo": self.headers.get("X-Test", ""),
                })
            elif path.startswith("/status/"):
                h = {}
                if "retry_after" in q:
                    h["Retry-After"] = q["retry_after"]
                code = int(path[len("/status/"):])
                self.reply(code, ("status %d" % code).encode(), h)
            elif path == "/flaky":
                key = q.get("key", "")
                with lock:
                    hits[key] = hits.get(key, 0) + 1
                    count = hits[key]
                if count <= int(q.get("fail", "1")):
                    self.reply(int(q.get("status", "503")), b"try again")
                else:
                    self.reply(200, b"ok")
            elif path == "/hits":
                with lock:
                    count = hits.get(q.get("key", ""), 0)
                self.reply(200, str(count).encode())
            elif path == "/slow":
                stop.wait(int(q.get("ms", "1000")) / 1000.0)
                self.reply(200, b"slow")
            elif path == "/big":
                self.reply(200, b"x" * int(q.get("n", "0")))
            elif path == "/stats":
                with lock:
                    s = "tls_attempts=%d tls_failures=%d tls_requests=%d" % (
                        stats["tls_attempts"], stats["tls_failures"], stats["tls_requests"])
                self.reply(200, s.encode())
            elif path == "/quit":
                self.reply(200, b"bye")
                stop.set()
            else:
                self.reply(404, b"not found")
        except (BrokenPipeError, ConnectionResetError, ssl.SSLError, OSError):
            pass

    do_GET = do_HEAD = do_POST = do_PUT = do_PATCH = do_DELETE = handle_any


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = False

    def handle_error(self, request, client_address):  # quiet
        pass


class TlsServer(Server):
    """Does the TLS handshake on the connection's own thread and counts the outcomes."""

    def __init__(self, addr, handler, ctx):
        super().__init__(addr, handler)
        self.ctx = ctx

    def finish_request(self, request, client_address):
        with lock:
            stats["tls_attempts"] += 1
        try:
            request.settimeout(10)
            tls = self.ctx.wrap_socket(request, server_side=True)
        except (ssl.SSLError, OSError):
            with lock:
                stats["tls_failures"] += 1
            return
        try:
            self.RequestHandlerClass(tls, client_address, self)
        finally:
            try:
                tls.close()
            except OSError:
                pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lifetime", type=float, default=120.0)
    args = ap.parse_args()

    plain = Server(("127.0.0.1", 0), Handler)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.load_cert_chain(CERT, KEY)
    secure = TlsServer(("127.0.0.1", 0), Handler, ctx)
    for s in (plain, secure):
        threading.Thread(target=s.serve_forever, kwargs={"poll_interval": 0.05},
                         daemon=True).start()
    sys.stdout.write("PORTS %d %d\n" % (plain.server_address[1], secure.server_address[1]))
    sys.stdout.flush()

    parent = os.getppid()
    deadline = time.monotonic() + args.lifetime
    while not stop.wait(0.1):
        if time.monotonic() > deadline:
            break
        if os.name != "nt" and os.getppid() != parent:
            break  # the test process is gone
    plain.shutdown()
    secure.shutdown()


if __name__ == "__main__":
    main()
