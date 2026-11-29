"""The torrent daemon's tests on the Mac (torrent-test.sh builds it).

    python3 -I torrent-test.py <parallax-torrent binary> <work folder> [stress]

"stress" runs the leak test instead (stress() below).

Two copies of the daemon, each with its own state folder: "seeder" seeds a
torrent made here (a folder of two files), "leech" downloads it with the
seeder as its only peer. DHT, LSD and UPnP are off in both, and the seeder
uploads at 1.5 MB/s so a download takes long enough to stop in the middle.
"""
import base64
import hashlib
import http.client
import json
import os
import signal
import socket
import subprocess
import sys
import threading
import time

BIN, WORK = sys.argv[1], sys.argv[2]
DEBUG = ["--debug"] if os.environ.get("DEBUG") else []
passes = 0
fails = 0


def check(name, ok, detail=""):
    global passes, fails
    if ok:
        passes += 1
        print(f"PASS {name}")
    else:
        fails += 1
        print(f"FAIL {name}{': ' + str(detail) if detail != '' else ''}")
    return ok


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


def make_torrent(folder, piece=256 * 1024):
    """A v1 multi-file .torrent of folder; (bytes, info hash in hex)."""
    files = []
    for d, _, names in os.walk(folder):
        for n in sorted(names):
            p = os.path.join(d, n)
            files.append((os.path.relpath(p, folder).split(os.sep), p))
    files.sort()
    blob = b"".join(open(p, "rb").read() for _, p in files)
    pieces = b"".join(hashlib.sha1(blob[i:i + piece]).digest() for i in range(0, len(blob), piece))
    info = {
        "name": os.path.basename(folder),
        "piece length": piece,
        "pieces": pieces,
        "files": [{"length": os.path.getsize(p), "path": parts} for parts, p in files],
    }
    meta = {"info": info, "created by": "torrent-test.py"}
    return bencode(meta), hashlib.sha1(bencode(info)).hexdigest()


def make_hybrid(name, data):
    """A one-file hybrid (v1 and v2) .torrent of data (16 KiB at most); (bytes, v1 hex, v2 hex)."""
    assert len(data) <= 16384
    info = {"file tree": {name: {"": {"length": len(data), "pieces root": hashlib.sha256(data).digest()}}},
            "length": len(data), "meta version": 2, "name": name, "piece length": 16384, "pieces": hashlib.sha1(data).digest()}
    b = bencode(info)
    return bencode({"info": info, "piece layers": {}}), hashlib.sha1(b).hexdigest(), hashlib.sha256(b).hexdigest()


def tree_hashes(folder):
    out = {}
    for d, _, names in os.walk(folder):
        for n in names:
            p = os.path.join(d, n)
            out[os.path.relpath(p, folder)] = hashlib.sha256(open(p, "rb").read()).hexdigest()
    return out


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def wait_for(what, fn, timeout):
    end = time.time() + timeout
    last = None
    while time.time() < end:
        try:
            last = fn()
            if last:
                return last
        except (OSError, http.client.HTTPException, KeyError, ValueError):
            pass
        time.sleep(0.2)
    print(f"  (timed out waiting for {what}; last: {last})")
    return None


class Daemon:
    def __init__(self, name, idle, args=(), **settings):
        self.name = name
        self.args = list(args)
        self.dir = os.path.join(WORK, name)
        self.idle = idle
        self.proc = None
        os.makedirs(self.dir, exist_ok=True)
        # TCP only: a killed copy's uTP connection lingers on the other side
        # (no reset over UDP), and the seeder is the only peer.
        base = {"dht": False, "lsd": False, "upnp": False, "utp": False, "peer_port": free_port()}
        base.update(settings)
        with open(os.path.join(self.dir, "settings.json"), "w") as f:
            json.dump(base, f)
        self.peer_port = base["peer_port"]

    def launch(self):
        self.stop(signal.SIGKILL)  # never two of them, whatever failed before
        try:
            os.unlink(os.path.join(self.dir, "port"))
        except FileNotFoundError:
            pass
        self.out = open(os.path.join(WORK, self.name + ".out"), "a")
        self.proc = subprocess.Popen([BIN, "--dir", self.dir, "--idle", str(self.idle)] + self.args + DEBUG,
                                     stdout=self.out, stderr=subprocess.STDOUT)
        return self

    def start(self):
        return self.launch().ready()

    def ready(self, timeout=10):
        port = wait_for(f"{self.name}'s port file", lambda: open(os.path.join(self.dir, "port")).read().strip(), timeout)
        if not port:
            raise SystemExit(f"{self.name} didn't start:\n{self.log()}")
        self.port = int(port)
        self.token = open(os.path.join(self.dir, "token")).read().strip()
        return self

    def alive(self):
        return self.proc is not None and self.proc.poll() is None

    def wait_exit(self, timeout):
        try:
            return self.proc.wait(timeout)
        except subprocess.TimeoutExpired:
            return None

    def stop(self, sig=signal.SIGTERM, timeout=30):
        if self.alive():
            self.proc.send_signal(sig)
            self.wait_exit(timeout)

    def log(self):
        try:
            return open(os.path.join(self.dir, "torrent.log"), errors="replace").read()
        except FileNotFoundError:
            return ""

    def request(self, method, path, body=None, token=True, headers=None, host=None, addr="127.0.0.1"):
        conn = http.client.HTTPConnection(addr, self.port, timeout=15)
        conn.putrequest(method, path, skip_host=True, skip_accept_encoding=True)
        conn.putheader("Host", host if host is not None else f"{addr}:{self.port}")
        if token:
            conn.putheader("X-PS5WK-Token", self.token if token is True else token)
        for k, v in (headers or {}).items():
            conn.putheader(k, v)
        data = b""
        if body is not None:
            data = body if isinstance(body, bytes) else json.dumps(body).encode()
            conn.putheader("Content-Type", "application/json")
        conn.putheader("Content-Length", str(len(data)))
        conn.endheaders(data)
        r = conn.getresponse()
        raw = r.read()
        conn.close()
        try:
            j = json.loads(raw)
        except ValueError:
            j = None
        return r.status, j, dict(r.getheaders())

    def get(self, path, **kw):
        return self.request("GET", path, **kw)

    def post(self, path, body=None, **kw):
        return self.request("POST", path, body if body is not None else {}, **kw)

    def row(self, tid):
        status, j, _ = self.get("/api/torrents")
        for t in j["torrents"]:
            if t["id"] == tid:
                return t
        return None

    def wait_state(self, tid, states, timeout):
        states = [states] if isinstance(states, str) else states
        return wait_for(f"{self.name}: {tid[:8]} {states}",
                        lambda: (lambda r: r if r and r["state"] in states else None)(self.row(tid)), timeout)


def main():
    data = os.path.join(WORK, "data")
    src = os.path.join(data, "set")
    os.makedirs(os.path.join(src, "sub"))
    with open(os.path.join(src, "big.bin"), "wb") as f:
        f.write(os.urandom(12 * 1024 * 1024 + 12345))
    with open(os.path.join(src, "sub", "small.txt"), "w") as f:
        f.write("a small file in a folder\n" * 100)
    torrent, ih = make_torrent(src)
    tpath = os.path.join(WORK, "set.torrent")
    open(tpath, "wb").write(torrent)
    want = tree_hashes(src)

    tight = None
    seeder = Daemon("seeder", idle=60, seed_ratio=0, seed_minutes=0, upload_limit=1500000).start()
    leech = Daemon("leech", idle=4)
    try:
        api_basics(seeder)
        seeding(seeder, torrent, ih, data)
        downloading(seeder, leech, tpath, ih, want)
        ending(leech, ih)
        magnet(seeder, leech, ih, want)
        seeder_checks(seeder, ih)
        client(seeder, ih)
        lan(seeder, ih)
        oddities(seeder)
        hybrid(seeder)
        # future_setting: a newer version's key in settings.json
        tight = Daemon("tight", idle=30, args=["--free-mb", "100"], future_setting=1, upload_limit=777000)
        hardening(tight, tpath, ih)
    finally:
        for d in (leech, seeder, tight):
            if d:
                d.stop(signal.SIGKILL)
    print(f"{passes} passed, {fails} failed")
    if fails:
        for d in (seeder, leech):
            print(f"--- {d.name}/torrent.log (end)")
            print("\n".join(d.log().splitlines()[-40:]))
    sys.exit(1 if fails else 0)


def api_basics(d):
    status, j, _ = d.get("/api/status", token=False)
    check("status without the token says only what it is (and how the LAN page is let in)",
          status == 200 and set(j) == {"app", "version", "lan"} and j["app"] == "parallax-torrent" and set(j["lan"]) == {"listening", "off", "pin"}, j)
    status, j, _ = d.get("/api/status")
    check("status with the token", status == 200 and j.get("api_port") == d.port and j.get("only_copy") is True, j)
    check("the token file is 32 hex digits, 0644", len(d.token) == 32 and oct(os.stat(os.path.join(d.dir, "token")).st_mode & 0o777) == "0o644")
    check("no token: refused", d.get("/api/torrents", token=False)[0] == 403)
    check("a wrong token: refused", d.get("/api/torrents", token="0" * 32)[0] == 403)
    check("another site's Origin: refused", d.get("/api/torrents", headers={"Origin": "http://evil.example"})[0] == 403)
    check("a rebinding Host: refused", d.get("/api/torrents", host=f"evil.example:{d.port}")[0] == 403)
    check("a Host of localhost works", d.get("/api/torrents", host=f"localhost:{d.port}")[0] == 200)
    check("a same-origin Origin works",
          d.get("/api/torrents", headers={"Origin": f"http://127.0.0.1:{d.port}"})[0] == 200)
    status, _, hdrs = d.request("OPTIONS", "/api/add", headers={"Origin": f"http://127.0.0.1:{d.port}",
                                                                 "Access-Control-Request-Method": "POST"})
    check("a preflight gets 405 and no CORS headers",
          status == 405 and not any(k.lower().startswith("access-control") for k in hdrs), (status, hdrs))
    check("an unknown API: 404", d.get("/api/nope")[0] == 404)
    check("the wrong method: 405", d.post("/api/torrents")[0] == 405)
    check("a body that isn't JSON: 400", d.post("/api/add", b"{not json")[0] == 400)
    check("add with nothing: 400", d.post("/api/add", {})[0] == 400)
    status, j, _ = d.post("/api/add", {"torrent": base64.b64encode(b"d4:infoi3ee junk").decode()})
    check("a broken .torrent: 400 and why", status == 400 and "torrent" in j.get("error", ""), (status, j))
    check("a broken magnet link: 400", d.post("/api/add", {"magnet": "magnet:?xt=urn:btih:zz"})[0] == 400)
    check("a .torrent path that isn't there: 400", d.post("/api/add", {"path": "/nonexistent/x.torrent"})[0] == 400)
    check("a relative save_path: 400",
          d.post("/api/add", {"magnet": "magnet:?xt=urn:btih:" + "a" * 40, "save_path": "x/../y"})[0] == 400)
    check("a save_path with ..: 400",
          d.post("/api/add", {"magnet": "magnet:?xt=urn:btih:" + "a" * 40, "save_path": "/data/../etc"})[0] == 400)
    check("neither added", d.get("/api/torrents")[1] == {"torrents": []})
    before = d.get("/api/settings")[1]
    check("an unknown setting: 400", d.post("/api/settings", {"bogus": 1})[0] == 400)
    check("a bad setting: 400", d.post("/api/settings", {"seed_ratio": -1, "dht": False})[0] == 400)
    check("nothing changes after a bad setting", d.get("/api/settings")[1] == before)
    # the peer port: one set by hand, then 0 (a new one at random, as the browser's "back to a random one")
    status, j, _ = d.post("/api/settings", {"peer_port": 45999})
    check("a peer port set by hand", status == 200 and j.get("peer_port") == 45999, j)
    status, j, _ = d.post("/api/settings", {"peer_port": 0})
    port = j.get("peer_port", 0) if status == 200 else 0
    check("peer port 0: a new one at random", 20000 <= port <= 60000 and port != 45999 and not 52370 <= port <= 52373, j)
    check("a peer port below 1025: 400", d.post("/api/settings", {"peer_port": 80})[0] == 400)
    d.post("/api/settings", {"peer_port": before["peer_port"]})
    check("an id that isn't one: 404", d.get("/api/torrent/xyz")[0] == 404)
    check("a torrent that isn't there: 404", d.post("/api/torrent/" + "a" * 40 + "/pause")[0] == 404)


def seeding(d, torrent, ih, data):
    status, j, _ = d.post("/api/add", {"torrent": base64.b64encode(torrent).decode(), "save_path": data})
    check("the seeder adds the .torrent (base64)", status == 200 and j.get("id") == ih and j.get("name") == "set", j)
    check("the seeder checks the files and seeds", d.wait_state(ih, "seeding", 20) is not None, d.row(ih))
    check("its resume file", os.path.exists(os.path.join(d.dir, "resume", ih + ".resume")))


def downloading(seeder, leech, tpath, ih, want):
    leech.start()
    check("the second copy took the next API port", leech.port != seeder.port, (leech.port, seeder.port))
    dl = os.path.join(leech.dir, "dl")
    add = {"path": tpath, "save_path": dl, "peers": [f"127.0.0.1:{seeder.peer_port}"]}
    status, j, _ = leech.post("/api/add", add)
    check("the leech adds the .torrent (a path)", status == 200 and j.get("id") == ih and j.get("existing") is False, j)
    status, j, _ = leech.post("/api/add", add)
    check("adding it again gives the same one", status == 200 and j.get("id") == ih and j.get("existing") is True, j)

    r = wait_for("a quarter downloaded", lambda: (lambda r: r if r["progress"] >= 0.25 else None)(leech.row(ih)), 30)
    check("it downloads from the seeder", r is not None and r["state"] == "downloading" and r["progress"] < 0.9, r)

    # Killed in the middle: it starts again from its last resume data (the
    # queue's start, nothing yet) and downloads again what came after it.
    # A download limit of 1 KB/s (kept in settings.json) holds it still.
    leech.post("/api/settings", {"download_limit": 1000})
    time.sleep(2)
    before = leech.row(ih)
    leech.stop(signal.SIGKILL)
    leech.start()
    r = wait_for("the restart after a kill", lambda: (lambda r: r if r["state"] == "downloading" else None)(leech.row(ih)), 20)
    print(f"  killed at {before['done']} bytes; after the restart {r and r['done']}")
    check("killed in the middle: starts again from its resume data", r is not None and r["done"] <= before["done"], r)
    leech.post("/api/settings", {"download_limit": 0})
    leech.post("/api/add", add)
    r = wait_for("half downloaded", lambda: (lambda r: r if r["progress"] >= 0.5 else None)(leech.row(ih)), 30)
    check("and downloads again", r is not None and r["progress"] < 1, r)

    # Pause and resume.
    status, _, _ = leech.post(f"/api/torrent/{ih}/pause")
    p = leech.wait_state(ih, "paused", 5)
    check("pause", status == 200 and p is not None, p)
    time.sleep(2)
    a = leech.row(ih)
    time.sleep(1.5)
    b = leech.row(ih)
    check("paused: nothing more comes in", a["done"] == b["done"] and b["down_rate"] == 0, (a, b))
    status, j, _ = leech.get("/api/status")
    check("paused by hand counts as nothing to do", j["has_work"] is False and j["ends_in"] is not None, j)
    # Checked while paused: it runs for the check, then is paused again with
    # what it has (libtorrent leaves a paused torrent at 0% unchecked).
    status, _, _ = leech.post(f"/api/torrent/{ih}/recheck")
    done = wait_for("checked while paused", lambda: "checked: paused again" in leech.log(), 20)
    c = leech.wait_state(ih, "paused", 5)
    check("recheck while paused: checked, paused again, with what it had",
          status == 200 and done and c is not None and b["done"] * 0.9 <= c["done"] > 0, (b, c))
    leech.post(f"/api/torrent/{ih}/resume")
    # Only the state: a peer it was just connected to isn't tried again for
    # a minute (libtorrent's min_reconnect_time), and the seeder is the only
    # one. The restarts below download again.
    r = leech.wait_state(ih, "downloading", 5)
    check("resume", r is not None, leech.row(ih))
    status, j, _ = leech.get("/api/status")
    check("resumed: work again, no ending", j["has_work"] is True and j["ends_in"] is None, j)

    # Ended in the middle (SIGTERM): resume data saved, and it carries on
    # from there.
    before = leech.row(ih)
    leech.stop(signal.SIGTERM)
    check("SIGTERM: ends cleanly", leech.proc.returncode == 0 and "bye" in leech.log().splitlines()[-1], leech.log().splitlines()[-1])
    check("SIGTERM: the port file goes", not os.path.exists(os.path.join(leech.dir, "port")))
    snap = json.load(open(os.path.join(leech.dir, "torrents.json")))
    check("torrents.json says it isn't running", snap["running"] is False and snap["torrents"][0]["id"] == ih, snap)
    leech.start()
    leech.post("/api/add", add)
    r = wait_for("the restart", lambda: (lambda r: r if r["state"] == "downloading" else None)(leech.row(ih)), 20)
    print(f"  ended at {before['done']} bytes; after the restart {r and r['done']}")
    check("restarted: carries on from its resume data", r is not None and r["done"] >= before["done"], r)
    leech.post("/api/add", add)
    r = leech.wait_state(ih, "seeding", 40)
    check("finished, and seeding", r is not None and r["progress"] == 1, r)
    got = tree_hashes(os.path.join(leech.dir, "dl", "set"))
    check("the files are the same as the seeder's", got == want, (sorted(got), sorted(want)))
    check("a notification: it finished, the browser not in front",
          notifications(leech) == ["set has finished downloading (13 MB)"], notifications(leech))
    n = leech.log().count("checking its files again")
    leech.post(f"/api/torrent/{ih}/recheck")
    wait_for("the recheck", lambda: leech.log().count("checking its files again") > n, 5)
    time.sleep(1)
    check("rechecked after it finished: seeding, no second notification",
          leech.wait_state(ih, "seeding", 20) is not None and len(notifications(leech)) == 1, notifications(leech))
    status, j, _ = leech.get(f"/api/torrent/{ih}")
    check("details: the files and their progress",
          status == 200 and sorted(f["path"] for f in j["files"]) == ["set/big.bin", "set/sub/small.txt"]
          and all(f["done"] == f["size"] for f in j["files"]) and j["magnet"].startswith("magnet:?") and j["info_hash_v1"] == ih,
          j)


def notifications(d):
    try:
        return open(os.path.join(d.dir, "notifications")).read().splitlines()
    except FileNotFoundError:
        return []


def ending(leech, ih):
    time.sleep(leech.idle + 3)
    status, j, _ = leech.get("/api/status")
    check("still seeding: doesn't end itself", leech.alive() and j["has_work"] is True and j["ends_in"] is None, j)
    status, j, _ = leech.post("/api/settings", {"seed": False})
    check("seeding off", status == 200 and j["seed"] is False, j)
    r = leech.wait_state(ih, "finished", 5)
    check("the torrent stops seeding", r is not None, leech.row(ih))
    code = leech.wait_exit(leech.idle + 10)
    check("ends itself once there's nothing to do", code == 0 and "nothing left to do" in leech.log(), code)
    check("its port file goes", not os.path.exists(os.path.join(leech.dir, "port")))
    snap = json.load(open(os.path.join(leech.dir, "torrents.json")))
    check("torrents.json: not running, the torrent finished",
          snap["running"] is False and snap["torrents"][0]["state"] == "finished", snap)

    # Started again with only a finished torrent: nothing to do, it ends
    # by itself. Before that, remove the torrent and its files.
    leech.start()
    status, j, _ = leech.get("/api/status")
    check("started with nothing to do: ending soon", j["has_work"] is False and j["ends_in"] is not None, j)
    check("started with it finished: no second notification", len(notifications(leech)) == 1, notifications(leech))
    status, _, _ = leech.post(f"/api/torrent/{ih}/remove", {"delete_files": True})
    gone = wait_for("the files deleted", lambda: not os.path.exists(os.path.join(leech.dir, "dl", "set", "big.bin")), 5)
    check("remove with its files", status == 200 and gone and leech.row(ih) is None)
    check("remove: its resume file goes", not os.path.exists(os.path.join(leech.dir, "resume", ih + ".resume")))
    code = leech.wait_exit(leech.idle + 10)
    check("and it ends itself", code == 0, code)


def magnet(seeder, leech, ih, want):
    # The browser in front: no notification when this one finishes.
    open(os.path.join(leech.dir, "debug-app"), "w").write("PPSA99207\n")
    leech.start()
    # Seeding back on (ending() turned it off), so it stays up once the files
    # are in. It has nothing to do until the add: checked straight away.
    other = subprocess.run([BIN, "--dir", leech.dir], capture_output=True, timeout=10)
    check("a second copy on the same folder won't start",
          other.returncode == 1 and "another copy" in leech.log().splitlines()[-1], other.returncode)
    status, j, _ = leech.post("/api/settings", {"seed": True})
    check("seeding on again", status == 200 and j["seed"] is True, j)
    link = f"magnet:?xt=urn:btih:{ih}&dn=set&x.pe=127.0.0.1:{seeder.peer_port}"
    dl2 = os.path.join(leech.dir, "dl2")
    status, j, _ = leech.post("/api/add", {"magnet": link, "save_path": dl2})
    check("add a magnet link", status == 200 and j.get("id") == ih, j)
    check("its resume file is there before the metadata", os.path.exists(os.path.join(leech.dir, "resume", ih + ".resume")))
    r = leech.wait_state(ih, "seeding", 40)
    check("the magnet link: metadata from the peer, then the files", r is not None and r["name"] == "set", r)
    check("the same files", tree_hashes(os.path.join(dl2, "set")) == want)
    check("its row: the file count and the folder the jobs get",
          r is not None and r.get("files") == 2 and r.get("path") == os.path.join(dl2, "set"), r)
    check("the browser in front: no notification", len(notifications(leech)) == 1, notifications(leech))
    status, j, _ = leech.get("/api/status")
    check("the browser in front isn't a game", j.get("game") is None, j)
    os.unlink(os.path.join(leech.dir, "debug-app"))

    status, j, _ = leech.post("/api/quit")
    code = leech.wait_exit(15)
    check("/api/quit", status == 200 and code == 0 and "asked to" in leech.log(), code)

    # The browser starts a copy while the last one is still ending (its port
    # file gone, the lock still held): the new one waits for the lock.
    import fcntl
    with open(os.path.join(leech.dir, "torrent.lock"), "a") as held:
        fcntl.flock(held, fcntl.LOCK_EX)
        leech.launch()
        waited = wait_for("it waits for the lock", lambda: "waiting for the copy that is ending" in leech.log(), 5)
        time.sleep(1.5)
        check("a copy started while the last one ends: waits for the lock",
              waited and leech.alive() and not os.path.exists(os.path.join(leech.dir, "port")))
    leech.ready()
    check("... and starts once the lock is free", leech.alive())
    status, j, _ = leech.post("/api/quit")
    code = leech.wait_exit(15)
    check("/api/quit again", status == 200 and code == 0, code)


def client(seeder, ih):
    """The browser's client (apps/common/ps5torrent.c, client-test.c)."""
    tool = os.path.join(WORK, "client-test")

    def run(folder, *args):
        out = subprocess.run([tool, folder, *args], capture_output=True, text=True, timeout=20).stdout
        return out.splitlines()

    lines = run(seeder.dir, "connect")
    check("client: connects to the daemon", lines == [f"connect: ok {seeder.port}"], lines)
    lines = run(seeder.dir, "GET", "/api/torrents")
    rows = json.loads("\n".join(lines[2:]))["torrents"] if len(lines) > 2 and lines[1] == "status 200" else None
    check("client: the list, with the token", rows is not None and [r["id"] for r in rows] == [ih], lines[:2])
    check("client: JSON strings escaped", not any(l.startswith("json_string") for l in lines), lines[-1:])
    lines = run(seeder.dir, "POST", "/api/add", '{"magnet":"not one"}')
    check("client: a refused add says why", lines[1:2] == ["status 400"] and "error" in "".join(lines[2:]), lines)

    empty = os.path.join(WORK, "client-none")
    os.makedirs(empty, exist_ok=True)
    check("client: no port file: not running", run(empty, "connect") == ["connect: not running"])
    # A port file pointing at something else: never sent the token.
    other = os.path.join(WORK, "client-other")
    os.makedirs(other, exist_ok=True)
    open(os.path.join(other, "token"), "w").write("a" * 32 + "\n")
    srv = socket.socket()
    srv.bind(("127.0.0.1", 0))
    srv.listen(4)
    open(os.path.join(other, "port"), "w").write(f"{srv.getsockname()[1]}\n")
    got = []

    def answer():
        for _ in range(2):
            try:
                c, _ = srv.accept()
            except OSError:
                return
            got.append(c.recv(65536).decode("latin-1"))
            c.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 14\r\nConnection: close\r\n\r\n{\"app\":\"else\"}")
            c.close()

    t = threading.Thread(target=answer, daemon=True)
    t.start()
    lines = run(other, "connect")
    srv.close()
    check("client: another program on the port: refused", lines == ["connect: another program has its port"], lines)
    check("client: ... and it never got the token", len(got) == 1 and "x-ps5wk-token" not in got[0].lower(), got)
    open(os.path.join(other, "port"), "w").write(f"{free_port()}\n")
    check("client: a stale port file: nothing answers", run(other, "connect") == ["connect: nothing answers on its port"])


def lan_address():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("192.0.2.1", 9))  # no packet: the route's source address
        return s.getsockname()[0]
    finally:
        s.close()


def lan(d, ih):
    """Phase 5: the LAN page, under the link server's files (push-pin.txt, push-off) in the
    folder above the state folder (WORK here)."""
    addr = lan_address()
    pin_file, off_file = os.path.join(WORK, "push-pin.txt"), os.path.join(WORK, "push-off")
    for f in (pin_file, off_file):
        if os.path.exists(f):
            os.unlink(f)
    time.sleep(2.2)  # the daemon looks at them at most every 2 s

    def from_lan(method, path, body=None, pin=None, headers=None, host=None):
        h = dict(headers or {})
        if pin is not None:
            h["X-PS5-PIN"] = pin
        return d.request(method, path, body, token=False, headers=h, host=host, addr=addr)

    def raw_lan(data, shut=False, wait=3):
        s = socket.create_connection((addr, d.port), timeout=wait)
        s.sendall(data)
        if shut:
            s.shutdown(socket.SHUT_WR)
        got = b""
        try:
            while True:
                c = s.recv(65536)
                if not c:
                    break
                got += c
        except OSError:
            pass
        s.close()
        return got

    status, _, hdrs = from_lan("GET", "/")
    check("lan: the page", status == 200 and hdrs.get("Content-Type", "").startswith("text/html"), (status, hdrs))
    check("lan: not in another site's frame", hdrs.get("X-Frame-Options") == "DENY" and "frame-ancestors 'none'" in hdrs.get("Content-Security-Policy", ""), hdrs)
    got = raw_lan(f"GET /api/status HTTP/1.1\r\nHost: {addr}:{d.port}\r\n\r\n".encode(), shut=True)
    check("lan: a request sent with its FIN: answered", got.startswith(b"HTTP/1.1 200"), got[:60])
    status, j, _ = from_lan("GET", "/api/status")
    check("lan: /api/status says it listens, no PIN", status == 200 and j["lan"] == {"listening": True, "off": False, "pin": False} and "torrents" not in j, j)
    status, j, _ = from_lan("GET", "/api/torrents")
    check("lan: no PIN set: refused", status == 403 and "no PIN" in j["error"] and j["pin"] is False, (status, j))
    open(pin_file, "w").write("4821\n")
    time.sleep(2.2)
    status, j, _ = from_lan("GET", "/api/torrents")
    check("lan: a PIN set: asked for", status == 403 and j["error"] == "PIN needed" and j["pin"] is True, (status, j))
    status, j, _ = from_lan("GET", "/api/torrents", pin="4821")
    check("lan: the PIN in X-PS5-PIN", status == 200 and [t["id"] for t in j["torrents"]] == [ih], (status, j))
    status, j, _ = from_lan("GET", "/api/torrents?pin=4821")
    check("lan: the PIN in ?pin=", status == 200, (status, j))
    status, j, _ = from_lan("GET", "/api/status", pin="4821")
    check("lan: the full status with the PIN", status == 200 and "torrents" in j, j)
    status, j, _ = d.get("/api/torrents", token=False, headers={"X-PS5-PIN": "4821"})
    check("loopback: the PIN isn't enough (a web page in the browser)", status == 403, (status, j))
    check("lan: another site's Origin: refused", from_lan("GET", "/api/torrents", pin="4821", headers={"Origin": "http://evil.example"})[0] == 403)
    check("lan: a rebinding Host: refused", from_lan("GET", "/api/torrents", pin="4821", host="evil.example.com")[0] == 403)
    check("lan: its own Origin: fine", from_lan("GET", "/api/torrents", pin="4821", headers={"Origin": f"http://{addr}:{d.port}"})[0] == 200)
    check("lan: no CORS preflight", from_lan("OPTIONS", "/api/add", headers={"Origin": f"http://{addr}:{d.port}"})[0] == 405)
    status, j, _ = from_lan("POST", "/api/add", {"path": "/etc/passwd"}, pin="4821")
    check("lan: no adding by a path", status == 403, (status, j))
    status, j, _ = from_lan("POST", "/api/add", {"magnet": "magnet:?xt=urn:btih:" + "ab" * 20, "save_path": "/etc"}, pin="4821")
    check("lan: no save path off the drives", status == 403, (status, j))
    check("lan: no /api/quit", from_lan("POST", "/api/quit", {}, pin="4821")[0] == 403 and d.alive())
    status, j, _ = from_lan("POST", "/api/settings", {"peer_port": 45000}, pin="4821")
    check("lan: the peer port is the PS5's", status == 403, (status, j))
    status, j, _ = from_lan("POST", "/api/settings", {"upload_limit": 123456, "games": "pause"}, pin="4821")
    check("lan: speed and games settings", status == 200 and j["upload_limit"] == 123456 and j["games"] == "pause", (status, j))
    d.post("/api/settings", {"upload_limit": 0, "games": "slow"})

    # Writes from the LAN: the download folder (the save_path setting) only.
    folder = d.get("/api/settings")[1]["save_path"]
    other = "cd" * 20
    status, j, _ = from_lan("POST", "/api/add", {"magnet": "magnet:?xt=urn:btih:" + other, "save_path": os.path.join(WORK, "data")}, pin="4821")
    check("lan: no save path outside the download folder", status == 403 and "download folder" in j["error"], (status, j))
    status, j, _ = from_lan("POST", "/api/add", {"magnet": "magnet:?xt=urn:btih:" + other, "save_path": folder + "/../data"}, pin="4821")
    check("lan: nor out of it with ..", status == 403, (status, j))
    status, j, _ = from_lan("POST", "/api/add", {"magnet": "magnet:?xt=urn:btih:" + other, "save_path": os.path.join(folder, "phone"), "paused": True}, pin="4821")
    check("lan: a folder in the download folder", status == 200 and j["id"] == other, (status, j))
    d.post(f"/api/torrent/{other}/remove", {})

    # A body is only read with the PIN: a big one without is refused from its header.
    head = (f"POST /api/add HTTP/1.1\r\nHost: {addr}:{d.port}\r\nContent-Type: application/json\r\n"
            f"Content-Length: {16 * 1024 * 1024}\r\n\r\n").encode()
    start = time.time()
    got = raw_lan(head + b"[" * 512)
    check("lan: a 16 MB body without the PIN: refused at once, unread",
          got.startswith(b"HTTP/1.1 403") and b"PIN needed" in got and time.time() - start < 2, got[:80])
    # Four connections from one address; the browser (loopback) has its own.
    held = [socket.create_connection((addr, d.port)) for _ in range(6)]
    time.sleep(0.5)
    shut = 0
    for s in held:
        s.settimeout(0.3)
        try:
            shut += s.recv(1) == b""
        except socket.timeout:
            pass
        except OSError:
            shut += 1
    check("lan: four connections from one address at most", shut == 2, shut)
    check("loopback: answers meanwhile", d.get("/api/torrents")[0] == 200)
    time.sleep(5)
    late = 0
    for s in held:
        s.settimeout(2)
        try:
            late += s.recv(64).startswith(b"HTTP/1.1 408")
        except OSError:
            pass
        s.close()
    check("lan: 5 s for a request's header", late == 4, late)

    # A PIN changed to a shorter one, with a stamp (mtime + size) that adds
    # up to the old one's: the daemon reads the file again each time.
    t = int(time.time()) - 100
    os.utime(pin_file, (t, t))
    time.sleep(2.2)
    check("lan: the PIN before", from_lan("GET", "/api/torrents", pin="4821")[0] == 200)
    open(pin_file, "w").write("48\n")
    os.utime(pin_file, (t + 2, t + 2))
    time.sleep(2.2)
    check("lan: a shorter PIN, as soon as it's written", from_lan("GET", "/api/torrents", pin="48")[0] == 200)
    open(pin_file, "w").write("4821\n")
    time.sleep(2.2)
    for _ in range(5):
        from_lan("GET", "/api/torrents", pin="0000")
    status, j, _ = from_lan("GET", "/api/torrents", pin="4821")
    check("lan: five wrong PINs: a minute's wait", status == 403 and "too many" in j["error"] and "five wrong PINs" in d.log(), (status, j))
    check("loopback: the token still works meanwhile", d.get("/api/torrents")[0] == 200)
    open(off_file, "w").write("")
    time.sleep(2.2)
    status, j, _ = from_lan("GET", "/api/status")
    check("lan: push-off made later: says so", status == 200 and j["lan"]["off"] is True, j)
    for f in (pin_file, off_file):
        os.unlink(f)


def oddities(d):
    """Text that isn't UTF-8 (a magnet link's dn=%ff): the JSON is still valid."""
    odd = "ef" * 20
    status, j, _ = d.post("/api/add", {"magnet": f"magnet:?xt=urn:btih:{odd}&dn=%ff%feA%c3%a9", "paused": True})
    check("a name that isn't UTF-8: valid JSON, U+FFFD for the bad bytes",
          status == 200 and j is not None and j.get("name") == "\ufffd\ufffdA\u00e9", (status, j))
    status, j, _ = d.get("/api/torrents")
    check("... and the list parses", status == 200 and j is not None and odd in [t["id"] for t in j["torrents"]], status)
    d.post(f"/api/torrent/{odd}/remove", {"delete_files": True})
    check("removing a magnet link with no metadata and its files: no error in the log",
          wait_for("the remove", lambda: d.row(odd) is None, 5) and "Undefined error" not in d.log())


def hybrid(seeder):
    """A v2-only magnet link (urn:btmh) whose torrent is hybrid: kept at a restart, one entry."""
    data = os.urandom(12000)
    src = os.path.join(WORK, "hybrid-src")
    os.makedirs(src, exist_ok=True)
    open(os.path.join(src, "h.bin"), "wb").write(data)
    tor, v1, v2 = make_hybrid("h.bin", data)
    status, j, _ = seeder.post("/api/add", {"torrent": base64.b64encode(tor).decode(), "save_path": src})
    check("hybrid: the seeder has it", status == 200 and j["id"] == v1 and seeder.wait_state(v1, "seeding", 10), j)
    d = Daemon("v2leech", idle=30).start()
    try:
        status, j, _ = d.post("/api/add", {"magnet": "magnet:?xt=urn:btmh:1220" + v2, "peers": [f"127.0.0.1:{seeder.peer_port}"]})
        check("hybrid: a v2 magnet link's id is the v2 hash", status == 200 and j["id"] == v2, j)
        r = d.wait_state(v2, "seeding", 30)
        check("hybrid: downloaded", r is not None and r["progress"] == 1, d.row(v2))
        d.stop()
        d.start()
        ids = [t["id"] for t in d.get("/api/torrents")[1]["torrents"]]
        broken = [n for n in os.listdir(os.path.join(d.dir, "resume")) if n.endswith(".broken")]
        check("hybrid: still there after a restart, as its v2 id", ids == [v2] and not broken, (ids, broken, d.log()[-400:]))
        status, j, _ = d.post("/api/add", {"torrent": base64.b64encode(tor).decode()})
        check("hybrid: its .torrent added again is the same one", status == 200 and j["existing"] is True and j["id"] == v2, j)
        ids = [t["id"] for t in d.get("/api/torrents")[1]["torrents"]]
        check("hybrid: one entry, one resume file", ids == [v2] and os.listdir(os.path.join(d.dir, "resume")) == [v2 + ".resume"],
              (ids, os.listdir(os.path.join(d.dir, "resume"))))
    finally:
        d.stop(signal.SIGKILL)
        seeder.post(f"/api/torrent/{v1}/remove", {})


def hardening(d, tpath, ih):
    """Phase 4: no space (--free-mb), and a game in front (the debug-app file)."""
    d.start()
    s = d.get("/api/settings")[1]
    check("settings.json with a key this version doesn't know: only that one left out",
          s["upload_limit"] == 777000 and s["dht"] is False and "future_setting" in d.log() and "left out" in d.log(), s)
    dl = os.path.join(WORK, "tight-dl")
    status, j, _ = d.post("/api/add", {"path": tpath, "save_path": dl})
    check("space: added", status == 200, j)
    r = wait_for("paused for space", lambda: (lambda r: r if r and r["state"] == "paused" and r["error"] else None)(d.row(ih)), 15)
    check("space: 100 MB free (128 MB kept free): paused, and why", r is not None and r["error"].startswith("Not enough space"), r)
    check("space: in the log", "paused: Not enough space" in d.log())
    status, _, _ = d.post(f"/api/torrent/{ih}/resume")
    time.sleep(2.5)
    r = d.row(ih)
    check("space: resumed with no more room: paused again", status == 200 and r and r["state"] == "paused" and r["error"].startswith("Not enough space"), r)
    # a game in front: slowed down, then at full speed again
    status, j, _ = d.get("/api/status")
    check("games: none at first", status == 200 and j.get("game") is None and j.get("games") == "slow", j)
    open(os.path.join(d.dir, "debug-app"), "w").write("PPSA01234\n")
    j = wait_for("the game seen", lambda: (lambda j: j if j.get("game") == "PPSA01234" else None)(d.get("/api/status")[1]), 15)
    check("games: a game in front is seen", j is not None, j)
    check("games: torrents slow down (log)", "PPSA01234 is running: torrents slow down" in d.log())
    status, j, _ = d.post("/api/settings", {"games": "pause"})
    check("games: the setting (pause)", status == 200 and j.get("games") == "pause", j)
    check("games: a bad value: 400", d.post("/api/settings", {"games": "fast"})[0] == 400)
    os.unlink(os.path.join(d.dir, "debug-app"))
    j = wait_for("the game gone", lambda: (lambda j: j if "game" in j and j["game"] is None else None)(d.get("/api/status")[1]), 15)
    check("games: the game ended", j is not None and "PPSA01234 has ended" in d.log(), j)
    d.post("/api/settings", {"games": "slow"})
    status, j, _ = d.post("/api/settings", {"notify": False})
    check("notify: the setting (off)", status == 200 and j.get("notify") is False, j)
    check("notify: a bad value: 400", d.post("/api/settings", {"notify": "yes"})[0] == 400)
    status, j, _ = d.post("/api/settings", {"notify": True})
    check("notify: on again", status == 200 and j.get("notify") is True, j)
    status, _, _ = d.post("/api/quit")
    check("tight: ends", d.wait_exit(30) == 0)


def seeder_checks(seeder, ih):
    status, _, _ = seeder.post(f"/api/torrent/{ih}/recheck")
    r = seeder.wait_state(ih, "seeding", 20)
    check("recheck", status == 200 and r is not None and "checking its files again" in seeder.log(), r)
    status, j, _ = seeder.post("/api/settings", {"upload_limit": 0, "active_downloads": 4})
    check("settings change while running", status == 200 and j["upload_limit"] == 0 and j["active_downloads"] == 4, j)
    saved = json.load(open(os.path.join(seeder.dir, "settings.json")))
    check("settings.json keeps them", saved["active_downloads"] == 4, saved)
    status, j, _ = seeder.get("/api/status")
    check("the seeder kept its peer port", j["peer_port"] == seeder.peer_port, j)


def stress():
    """Leaks in the daemon's own code (with macOS's heap and leaks tools,
    from Xcode): memory, fds and threads after 100,000
    API requests (4 at a time; good, refused and broken ones, big bodies
    among them), 100 rounds of adding 20 torrents and removing them with
    their files, settings changes, and connections that send half a
    request and wait, or nothing at all. The torrents have no peers: this
    is about the daemon, not about downloading (the console's 5-minute log
    lines show that over time)."""
    d = Daemon("stress", idle=3600).start()
    data = os.path.join(WORK, "stress-data")
    save = os.path.join(WORK, "stress-dl")
    torrents = []
    for i in range(20):
        folder = os.path.join(data, f"t{i:02}")
        os.makedirs(folder)
        with open(os.path.join(folder, "f.bin"), "wb") as f:
            f.write(os.urandom(300000))
        t, ih = make_torrent(folder)
        torrents.append((base64.b64encode(t).decode(), ih))
    big = base64.b64encode(os.urandom(1024 * 1024)).decode()
    port = d.port
    errors = []

    def one(i):
        k = i % 10
        if k == 0:
            return d.get("/api/status")[0] == 200
        if k == 1:
            return d.get("/api/torrents")[0] == 200
        if k == 2:
            return d.get("/api/status", token=False)[0] == 200
        if k == 3:
            return d.get("/api/torrents", token="0" * 32)[0] == 403
        if k == 4:
            return d.post("/api/add", b"{not json")[0] == 400
        if k == 5:
            return d.get("/api/nope")[0] == 404
        if k == 6:
            return d.request("OPTIONS", "/api/add")[0] == 405
        if k == 7:
            return d.get("/api/torrents", headers={"Origin": "http://evil.example"})[0] == 403
        if k == 8:
            if i % 1000 == 8:  # a 1.4 MB body
                return d.post("/api/add", {"torrent": big})[0] == 400
            return d.get("/api/torrent/" + "a" * 40)[0] == 404
        if i % 500 == 9:  # settings.json is written (and fsynced) each time
            return d.post("/api/settings", {"upload_limit": (i % 7) * 1000})[0] == 200
        return d.get("/api/settings")[0] == 200

    def cycle():
        for t, ih in torrents:
            if d.post("/api/add", {"torrent": t, "save_path": save})[0] != 200:
                return False
        for t, ih in torrents:
            if d.get(f"/api/torrent/{ih}")[0] != 200:
                return False
        for t, ih in torrents:
            if d.post(f"/api/torrent/{ih}/remove", {"delete_files": True})[0] != 200:
                return False
        return d.get("/api/torrents")[1] == {"torrents": []}

    def run(requests, cycles):
        def worker(w):
            for i in range(w, requests, 4):
                try:
                    if not one(i):
                        errors.append(f"request {i} (kind {i % 10}): wrong answer")
                except Exception as e:  # noqa: BLE001
                    errors.append(f"request {i}: {e!r}")
                if w == 0 and cycles and i % (requests // cycles) < 4:
                    try:
                        if not cycle():
                            errors.append(f"add/remove round at request {i} failed")
                    except Exception as e:  # noqa: BLE001
                        errors.append(f"add/remove round at {i}: {e!r}")
        threads = [threading.Thread(target=worker, args=(w,)) for w in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()

    def live_heap():
        """Bytes the daemon has allocated and not freed, from macOS's heap
        tool. Not the resident size, nor malloc's own "in use" (heap_mb in
        /api/status): both count what the allocator keeps after a burst
        and hands back up to a minute later (14 MB resident, 42 MB 20 s
        after 100,000 requests, 17 MB later; while heap counted 2 MB)."""
        out = subprocess.run(["heap", "-s", str(d.proc.pid)], capture_output=True, text=True).stdout
        for line in out.splitlines():
            if line.startswith("All zones:") and "bytes)" in line:
                return int(line.rsplit("(", 1)[1].split()[0])
        return None

    def measure():
        time.sleep(5)  # libtorrent closes what removed torrents had
        j = d.get("/api/status")[1]
        return live_heap(), j["memory_mb"], j["fds"], j["threads"]

    run(5000, 5)  # warm up: the allocator's pools, libtorrent's first torrents
    h0, m0, f0, t0 = measure()
    print(f"  after warming up: heap {h0} bytes ({m0} MB resident), {f0} fds, {t0} threads")
    start = time.time()
    run(100000, 100)
    took = time.time() - start
    h1, m1, f1, t1 = measure()
    print(f"  after 100,000 requests and 100 add/remove rounds ({took:.0f} s, {100000 / took:.0f} requests/s): "
          f"heap {h1} bytes ({m1} MB resident), {f1} fds, {t1} threads")
    check("every answer was right", not errors, errors[:5] + ([f"... {len(errors)} in all"] if len(errors) > 5 else []))
    check("fds level", abs(f1 - f0) <= 2, (f0, f1))
    check("threads level", t1 == t0, (t0, t1))
    check("the heap level (within 256 KB)", h0 and h1 and h1 - h0 <= 256 * 1024, (h0, h1))
    out = subprocess.run(["leaks", str(d.proc.pid)], capture_output=True, text=True).stdout
    check("leaks: nothing allocated that nothing points to", " 0 leaks for 0 total leaked bytes" in out,
          [line for line in out.splitlines() if "leak" in line][:3])

    # Connections that never finish a request: more than the 32 it takes,
    # some with half a request. They're dropped after 15 s, and it answers
    # again once the slots are free.
    socks = []
    for i in range(40):
        s = socket.create_connection(("127.0.0.1", port))
        if i % 2:
            s.sendall(b"GET /api/status HTTP/1.1\r\nHost: 127.0.0.1\r\n")
        socks.append(s)
    time.sleep(17)
    dropped = 0
    for s in socks:
        s.settimeout(2)
        try:
            dropped += s.recv(4096) is not None
        except OSError:
            dropped += 1
        s.close()
    check("unfinished requests are dropped after 15 s", dropped == len(socks), f"{dropped} of {len(socks)}")
    h2, m2, f2, t2 = measure()
    print(f"  after the unfinished connections: heap {h2} bytes ({m2} MB resident), {f2} fds")
    check("and their fds are freed, the heap level", abs(f2 - f0) <= 2 and h2 - h0 <= 256 * 1024, (f0, f2, h0, h2))
    d.stop()
    check("it ends cleanly after all that", d.proc.returncode == 0 and "bye" in d.log().splitlines()[-1])
    print(f"{passes} passed, {fails} failed")
    if fails:
        print("\n".join(d.log().splitlines()[-30:]))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    stress() if sys.argv[3:] == ["stress"] else main()
