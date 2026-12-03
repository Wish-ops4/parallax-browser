#!/usr/bin/env python3
"""Bodies for the network fetch test (apps/common/nettest.c,
spikes/16-network-in-title), served from the Mac on the LAN so that the
internet's noise is not in the numbers.

    port/webkit/test/net/net-serve.py [--port 8782] [--tls] [--bind 0.0.0.0]

GET /bulk/<MB>      that many MB of bytes that don't compress
GET /small/<bytes>  that many bytes (default 2048)

HTTP/1.1 with kept connections, a thread per connection. --tls: https with a
certificate made on the spot (openssl; the test needs insecure=1). No
HTTP/2: for that, test against a real site and run it several times.
"""
import argparse
import http.server
import os
import ssl
import subprocess
import tempfile

BLOCK = os.urandom(1 << 20)


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        parts = self.path.split("?")[0].strip("/").split("/")
        try:
            if parts[0] == "bulk":
                size = int(parts[1]) << 20
            elif parts[0] == "small":
                size = int(parts[1]) if len(parts) > 1 else 2048
            else:
                raise ValueError
            if size < 0 or size > 64 << 30:
                raise ValueError
        except (ValueError, IndexError):
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(size))
        self.end_headers()
        view = memoryview(BLOCK)
        try:
            while size > 0:
                n = min(size, len(BLOCK))
                self.wfile.write(view[:n])
                size -= n
        except (BrokenPipeError, ConnectionResetError, ssl.SSLError):
            self.close_connection = True

    def log_message(self, format, *args):
        pass


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    request_queue_size = 256


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=8782)
    parser.add_argument("--bind", default="0.0.0.0")
    parser.add_argument("--tls", action="store_true")
    args = parser.parse_args()
    server = Server((args.bind, args.port), Handler)
    if args.tls:
        with tempfile.TemporaryDirectory() as folder:
            key, cert = os.path.join(folder, "key.pem"), os.path.join(folder, "cert.pem")
            subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes",
                            "-keyout", key, "-out", cert, "-days", "30", "-subj", "/CN=ps5wk-nettest"],
                           check=True, capture_output=True)
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(cert, key)
        server.socket = context.wrap_socket(server.socket, server_side=True)
    print(f"serving {'https' if args.tls else 'http'} on {args.bind}:{args.port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
