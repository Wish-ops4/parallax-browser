#!/usr/bin/env python3
"""The browser's torrents on the console, end to end (TORRENT-PLAN.md phase 2):
a page on the Mac with a .torrent link and a magnet link, for the PS5.

    python3 -I port/webkit/test/torrent/serve-e2e.py --app <title folder> --daemon <Mac parallax-torrent> \\
        --work <dir> [--host <the Mac's LAN address>] [--rate 60]

It makes, in --work:
  www/app.zip            the title folder (--app) zipped, with a padding file
                         in it (--pad MB) so the download takes a while
  www/app.torrent        a single-file torrent of app.zip whose only source is
                         a web seed: serve.py's /real/app.zip at --rate KiB/s
                         (all requests together, --real-rate), slow enough to close the
                         browser in the middle
  www/index.html         the page: the .torrent link and a magnet link
  data/magnet-set/       a small folder, seeded by a Mac copy of the daemon
                         (--daemon, built by torrent-test.sh's line), whose
                         magnet link names that peer (x.pe=), as the PS5
                         daemon has no other way to find it
then runs serve.py (--port, default 8781) and the seeder until Ctrl-C. Open
http://<host>:<port>/real/index.html?type=text/html on the PS5.
"""
import argparse
import base64
import hashlib
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import time
import urllib.request
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
SERVE = os.path.join(HERE, "..", "downloads", "serve.py")


def bencode(x):
    if isinstance(x, int):
        return b"i%de" % x
    if isinstance(x, str):
        x = x.encode()
    if isinstance(x, bytes):
        return b"%d:%s" % (len(x), x)
    if isinstance(x, list):
        return b"l" + b"".join(bencode(v) for v in x) + b"e"
    if isinstance(x, dict):
        return b"d" + b"".join(bencode(k) + bencode(x[k]) for k in sorted(x)) + b"e"
    raise TypeError(x)


def pieces_of(blob, piece):
    return b"".join(hashlib.sha1(blob[i:i + piece]).digest() for i in range(0, len(blob), piece))


def single_torrent(path, web_seed, piece=256 * 1024):
    blob = open(path, "rb").read()
    info = {"name": os.path.basename(path), "piece length": piece, "pieces": pieces_of(blob, piece), "length": len(blob)}
    meta = {"info": info, "url-list": [web_seed], "created by": "serve-e2e.py"}
    return bencode(meta), hashlib.sha1(bencode(info)).hexdigest()


def folder_torrent(folder, piece=64 * 1024):
    files = []
    for d, _, names in os.walk(folder):
        for n in sorted(names):
            p = os.path.join(d, n)
            files.append((os.path.relpath(p, folder).split(os.sep), p))
    files.sort()
    blob = b"".join(open(p, "rb").read() for _, p in files)
    info = {"name": os.path.basename(folder), "piece length": piece, "pieces": pieces_of(blob, piece),
            "files": [{"length": os.path.getsize(p), "path": parts} for parts, p in files]}
    return bencode({"info": info, "created by": "serve-e2e.py"}), hashlib.sha1(bencode(info)).hexdigest()


def lan_address():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("192.0.2.1", 9))  # no packet is sent: only the route's source address
        return s.getsockname()[0]
    finally:
        s.close()


def api(port, token, method, path, body=None):
    req = urllib.request.Request(f"http://127.0.0.1:{port}{path}", method=method,
                                 data=json.dumps(body).encode() if body is not None else None,
                                 headers={"X-PS5WK-Token": token, "Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=10) as r:
        return json.load(r)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--app", required=True, help="a title folder (sce_sys/param.json, eboot.bin)")
    ap.add_argument("--daemon", required=True, help="parallax-torrent built for the Mac")
    ap.add_argument("--work", required=True)
    ap.add_argument("--host", default=None, help="the Mac's address the PS5 reaches (default: the LAN route's)")
    ap.add_argument("--port", type=int, default=8781)
    ap.add_argument("--rate", type=float, default=60, help="the web seed's KiB/s")
    ap.add_argument("--pad", type=int, default=8, help="MB of padding in the app")
    ap.add_argument("--peer-port", type=int, default=46881, help="the Mac seeder's peer port")
    a = ap.parse_args()
    host = a.host or lan_address()
    work = os.path.abspath(a.work)
    www, data, seeder = (os.path.join(work, x) for x in ("www", "data", "seeder"))
    for d in (www, data, seeder):
        os.makedirs(d, exist_ok=True)

    # The app archive: the title's folder at the top of the zip, with padding.
    app_id = os.path.basename(os.path.normpath(a.app))
    zpath = os.path.join(www, "app.zip")
    with zipfile.ZipFile(zpath, "w", zipfile.ZIP_STORED) as z:
        for d, _, names in os.walk(a.app):
            for n in sorted(names):
                p = os.path.join(d, n)
                z.write(p, os.path.join(app_id, os.path.relpath(p, a.app)))
        z.writestr(os.path.join(app_id, "torrent-test-padding.bin"), os.urandom(a.pad * 1024 * 1024))
    # No query string: libtorrent's SSRF mitigation refuses a web seed on a
    # LAN address with one. serve.py --real-rate paces it instead.
    seed = f"http://{host}:{a.port}/real/app.zip"
    torrent, app_hash = single_torrent(zpath, seed)
    open(os.path.join(www, "app.torrent"), "wb").write(torrent)

    # The magnet link's content, seeded from here.
    mset = os.path.join(data, "magnet-set")
    shutil.rmtree(mset, ignore_errors=True)
    os.makedirs(os.path.join(mset, "docs"))
    open(os.path.join(mset, "readme.txt"), "w").write("A torrent added from a magnet link (serve-e2e.py).\n" * 50)
    open(os.path.join(mset, "docs", "random.bin"), "wb").write(os.urandom(3 * 1024 * 1024))
    mtorrent, mhash = folder_torrent(mset)
    magnet = f"magnet:?xt=urn:btih:{mhash}&dn=magnet-set&x.pe={host}:{a.peer_port}"

    open(os.path.join(seeder, "settings.json"), "w").write(json.dumps({
        "peer_port": a.peer_port, "dht": False, "lsd": False, "upnp": False, "seed_ratio": 0, "seed_minutes": 0}) + "\n")
    for f in ("port",):
        try:
            os.unlink(os.path.join(seeder, f))
        except FileNotFoundError:
            pass
    log = open(os.path.join(work, "seeder.out"), "a")
    daemon = subprocess.Popen([a.daemon, "--dir", seeder, "--idle", "86400"], stdout=log, stderr=subprocess.STDOUT)
    for _ in range(100):
        if os.path.exists(os.path.join(seeder, "port")):
            break
        time.sleep(0.1)
    port = int(open(os.path.join(seeder, "port")).read())
    token = open(os.path.join(seeder, "token")).read().strip()
    j = api(port, token, "POST", "/api/add", {"torrent": base64.b64encode(mtorrent).decode(), "save_path": data})
    print("seeder: magnet-set", j)

    page = f"""<!doctype html><meta charset=utf-8><meta name=viewport content="width=device-width">
<title>Torrent test</title>
<style>body{{font:28px system-ui;margin:60px;background:#111;color:#eee}} a{{color:#8cf;display:block;margin:30px 0}}</style>
<h1>Torrent test (serve-e2e.py)</h1>
<a id=torrent href="/real/app.torrent?type=application/x-bittorrent">{app_id}: app.torrent (web seed at {a.rate:g} KiB/s)</a>
<a id=magnet href="{magnet}">magnet-set: a magnet link (peer {host}:{a.peer_port})</a>
<p>app.torrent {app_hash}<br>magnet-set {mhash}</p>
"""
    open(os.path.join(www, "index.html"), "w").write(page)
    print(f"page:    http://{host}:{a.port}/real/index.html?type=text/html")
    print(f"torrent: http://{host}:{a.port}/real/app.torrent?type=application/x-bittorrent  ({app_hash}, {os.path.getsize(zpath)} bytes)")
    print(f"magnet:  {magnet}")
    sys.stdout.flush()
    server = subprocess.Popen([sys.executable, "-I", SERVE, "--port", str(a.port), "--root", www, "--real-rate", f"{a.rate:g}"],
                              stdout=open(os.path.join(work, "serve.out"), "a"), stderr=subprocess.STDOUT)

    def stop(*_):
        server.terminate()
        daemon.terminate()
        sys.exit(0)

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    server.wait()
    daemon.terminate()


if __name__ == "__main__":
    main()
