"""Optional local HTTPS integration test. Use a disposable CA and Git server."""
import base64
import os
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import ssl
import subprocess
import sys
import tempfile
import threading

with tempfile.TemporaryDirectory() as work:
    os.chdir(work)
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                    "-subj", "/CN=localhost", "-addext", "subjectAltName=IP:127.0.0.1",
                    "-keyout", "key", "-out", "cert"], check=True, stderr=subprocess.PIPE)
    subprocess.run(["git", "init", "-q", "-b", "main", "source"], check=True)
    subprocess.run(["git", "-C", "source", "-c", "user.name=Example", "-c", "user.email=test@example.invalid",
                    "-c", "commit.gpgsign=false", "commit", "-qm", "Initial", "--allow-empty"], check=True)
    seen = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def serve(self):
            path, _, query = self.path.partition("?")
            if self.headers.get("Authorization") != "Basic " + base64.b64encode(b"reader:test").decode():
                self.send_response(401)
                self.send_header("WWW-Authenticate", 'Basic realm="Git"')
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            seen.append(self.command)
            env = dict(os.environ, GIT_PROJECT_ROOT=work, GIT_HTTP_EXPORT_ALL="1", REQUEST_METHOD=self.command,
                       PATH_INFO=path, QUERY_STRING=query, CONTENT_TYPE=self.headers.get("Content-Type", ""))
            data = self.rfile.read(int(self.headers.get("Content-Length", 0)))
            result = subprocess.check_output(["git", "http-backend"], input=data, env=env)
            headers, body = result.split(b"\r\n\r\n", 1)
            self.send_response(200)
            for line in headers.decode().splitlines():
                self.send_header(*line.split(": ", 1))
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        do_GET = do_POST = serve

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain("cert", "key")
        server.socket = ctx.wrap_socket(server.socket, server_side=True)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        Path("test.tcl").write_text("""
package require tgit2 0.5.0
tgit2::repository bare cache
set url https://127.0.0.1:[lindex $argv 0]/source
set pair {reader wrong}
if {![catch {tgit2::probe_https cache $url pair}]} {error "expected rejection"}
set pair {reader test}
if {[tgit2::probe_https cache $url pair] ne "refs/heads/main"} {error "wrong branch"}
set result [tgit2::fetch_https cache $url HEAD 1 100000 10 pair]
tgit2::verify cache [dict get $result id]
""")
        subprocess.run([sys.argv[1], "test.tcl", str(server.server_port)], check=True,
                       env=dict(os.environ, SSL_CERT_FILE=str(Path("cert").resolve())), timeout=20)
        assert seen[:3] == ["GET", "GET", "POST"] and set(seen[2:]) == {"POST"}, seen
        server.shutdown()
        print("Authenticated probe and fetch passed")
