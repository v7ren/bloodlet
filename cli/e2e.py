"""Drives the real bloodlet.exe over stdio. Every path it hands to log/preview/clean is a fixture it
made in a fresh folder, or a string that is not a usable path."""
import json, os, subprocess, sys, tempfile, threading, queue, time
exe, base = sys.argv[1:3]
sys.stdout.reconfigure(encoding="utf-8")
root = os.path.realpath(tempfile.mkdtemp(prefix="e2e-", dir=base))
env = dict(os.environ, BLOODLET_HOME=os.path.join(root, "home"))
bad = 0
def check(what, ok, got=""):
    global bad; bad += not ok
    print("PASS" if ok else "FAIL", what, "" if ok else got)
def put(rel, size=1):
    p = os.path.join(root, rel); os.makedirs(os.path.dirname(p), exist_ok=True)
    open(p, "wb").write(b"x" * size); return p
def rust(name, size=100_000):
    put(name + "/Cargo.toml"); put(name + "/target/.rustc_info.json"); put(name + "/target/debug/a.rlib", size)
    return os.path.join(root, name, "target")
class Server:
    def __init__(s):
        s.p = subprocess.Popen([exe, "mcp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        s.q = queue.Queue(); s.n = 0
        threading.Thread(target=lambda: [s.q.put(l) for l in s.p.stdout], daemon=True).start()
    def raw(s, b): s.p.stdin.write(b + b"\n"); s.p.stdin.flush()
    def get(s):
        m = json.loads(s.q.get(timeout=60)); assert m["jsonrpc"] == "2.0"; return m   # any stray stdout dies here
    def rpc(s, method, params=None):
        s.n += 1; m = {"jsonrpc": "2.0", "id": s.n, "method": method}
        if params is not None: m["params"] = params
        s.raw(json.dumps(m).encode()); r = s.get(); assert r["id"] == s.n, r; return r
    def call(s, tool, **a):
        r = s.rpc("tools/call", {"name": tool, "arguments": a})["result"]; t = r["content"][0]["text"]; assert t
        if r.get("isError"): return t
        return r.get("structuredContent", t)
s = Server()
r = s.rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "t", "version": "1"}})["result"]
check("initialize", r["serverInfo"]["name"] == "bloodlet" and r["protocolVersion"] == "2025-06-18", r)
s.raw(b'{"jsonrpc":"2.0","method":"notifications/initialized"}')
tools = {t["name"]: t for t in s.rpc("tools/list")["result"]["tools"]}
check("tools/list", list(tools) == ["log_trash", "list_trash", "scan_folder", "find_trash", "preview_clean", "clean", "forget_trash"], tools.keys())
check("hints", all(t["annotations"]["destructiveHint"] == (n == "clean") and t["annotations"]["readOnlyHint"] == (n in ("list_trash", "scan_folder", "find_trash")) for n, t in tools.items()))
check("strict schemas", all(t["inputSchema"]["additionalProperties"] is False for t in tools.values()))

app, busy, stuck = rust("app \u00fcn\u00ef"), rust("busy"), rust("stuck")
keep = put("precious/keep.txt"); other = os.path.dirname(put("other/junk.bin", 5000)); put("repo/.git/HEAD")
subprocess.run(["cmd", "/c", "mklink", "/J", os.path.join(app, "link"), os.path.dirname(keep)], check=True, capture_output=True)
subprocess.run(["cmd", "/c", "mklink", "/J", os.path.join(root, "jump"), os.path.dirname(app)], check=True, capture_output=True)

e = s.call("log_trash", path=app, project="app", kind="rust_target", note="\u00fc", agent="t")
check("log says delete", e["action"] == "delete" and e["size"] >= 100_000 and e["agent"] == "t", e)
o = s.call("log_trash", path=other, project="x", kind="temp")
check("log says recycle", o["action"] == "recycle", o)
for what, p, why in [("git repo", os.path.join(root, "repo"), "git"), ("missing", os.path.join(root, "nope"), "does not exist"), ("through a junction", os.path.join(root, "jump", "target"), "link"),
                     ("relative", "target", "full path"), ("made-up UNC", "\\\\bloodlet.invalid\\s\\target", "full path"), ("a file", keep, "not a folder"), ("own home", os.path.join(root, "home"), "protected")]:
    t = s.call("log_trash", path=p, project="x", kind="temp"); check("log refuses " + what, isinstance(t, str) and why in t, t)
l = s.call("list_trash"); check("list has the two", {i["id"] for i in l["items"]} == {e["id"], o["id"]} and l["omitted"] == 0, l)
check("list filters", len(s.call("list_trash", project="app")["items"]) == 1 and s.call("list_trash", status="cleaned")["items"] == [])
f = s.call("find_trash", root=root); check("find_trash", f["count"] == 3 and {i["path"] for i in f["items"]} == {app, busy, stuck}, f)
c = s.call("scan_folder", path=root, limit=2); check("scan bounded", len(c["entries"]) == 2 and c["omitted"] > 0 and c["size"] >= 300_000, c)
c = s.call("scan_folder", path=os.path.join(root, "nope")); check("scan missing", "cannot read" in c, c)

p = s.call("preview_clean", ids=[e["id"], "zzz"], paths=[busy, app, os.path.join(root, "precious")])
acts = {i["path"]: i["action"] for i in p["items"]}
check("preview", acts == {app: "delete", busy: "delete", "zzz": "refused", os.path.join(root, "precious"): "refused"} and p["delete_size"] >= 200_000, p)
check("preview deletes nothing", os.path.exists(app) and os.path.exists(busy))
q = s.call("preview_clean", ids=[o["id"]]); check("recycle plan (never carried out)", q["items"][0]["action"] == "recycle" and q["recycle_size"] > 0, q)
check("clean needs a real plan", "not a plan id" in s.call("clean", plan_id="x") and "no such plan" in s.call("clean", plan_id="0" * 32))
with open(os.path.join(busy, "debug", "a.rlib")):
    d = s.call("clean", plan_id=p["plan_id"])
got = {i["path"]: i for i in d["results"]}
check("clean: one gone, one in use", d["cleaned"] == 1 and d["failed"] == 1 and got[busy]["detail"].startswith("in use") and not os.path.exists(app) and os.path.exists(os.path.join(busy, "debug", "a.rlib")), d)
check("junction not followed", os.path.exists(keep))
check("plan works once", "already used" in s.call("clean", plan_id=p["plan_id"]))
check("log shows cleaned", [i["path"] for i in s.call("list_trash", status="cleaned")["items"]] == [app])

# A deletion that stops half way is listed, and an otherwise empty plan finishes it.
dbg = os.path.join(stuck, "debug")
subprocess.run(["icacls", dbg, "/deny", "*S-1-1-0:(OI)(CI)(DE,DC)"], check=True, capture_output=True)
d = s.call("clean", plan_id=s.call("preview_clean", paths=[stuck])["plan_id"])
check("half deletion reported", d["failed"] == 1 and "partly deleted" in d["results"][0]["detail"], d)
check("half deletion listed", s.call("list_trash")["unfinished"] == [stuck])
left = [n for n in os.listdir(os.path.dirname(stuck)) if n.startswith(".bloodlet-")]
subprocess.run(["icacls", os.path.join(root, "stuck", left[0], "debug"), "/remove:d", "*S-1-1-0"], check=True, capture_output=True)
p = s.call("preview_clean", paths=[stuck]); check("plan to finish it", p["unfinished"] == [stuck] and p["plan_id"], p)
d = s.call("clean", plan_id=p["plan_id"])
check("finished", d["recovered"][0]["status"] == "cleaned" and os.listdir(os.path.join(root, "stuck")) == ["Cargo.toml"] and s.call("list_trash")["unfinished"] == [], d)

# A plan the window made by hand is not for agents or the command line.
hand = "ab" * 16; st = os.stat(other)
with open(os.path.join(root, "home", "plans", hand + ".json"), "w") as f:
    json.dump({"id": hand, "time": 0, "by_hand": True, "items": [{"path": other, "action": "delete", "dev": st.st_dev, "low": st.st_ino & (2**64 - 1), "high": st.st_ino >> 64}]}, f)
check("clean refuses a plan made by hand", "made by hand" in s.call("clean", plan_id=hand) and os.path.exists(other))
h = subprocess.run([exe, "clean", "--yes", hand], env=env, capture_output=True); check("cli refuses it too", h.returncode == 1 and b"made by hand" in h.stderr and os.path.exists(other), h)

check("forget", "forgotten" in s.call("forget_trash", id=o["id"]) and os.path.exists(other) and "no logged" in s.call("forget_trash", id=o["id"]))
check("unknown tool", s.rpc("tools/call", {"name": "nope", "arguments": {}})["error"]["code"] == -32602)
check("unknown field", "bad arguments" in s.call("clean", plan_id="x", force=True))
check("arguments not an object", "error" in s.rpc("tools/call", {"name": "clean", "arguments": "x"}))
check("unknown method", s.rpc("no/such")["error"]["code"] == -32601)
s.raw(b'{"jsonrpc": oops'); m = s.get(); check("malformed JSON", m["error"]["code"] == -32700, m)
s.raw(b"x" * (5 << 20)); m = s.get(); check("5 MB line", m["error"]["code"] == -32600, m)
s.raw(b"\xff\xfe"); m = s.get(); check("not UTF-8", m["error"]["code"] == -32700, m)
check("still serving", s.rpc("ping")["result"] == {})
s.p.stdin.write(b'{"jsonrpc":"2.0","id":999,"method":"ping"}'); s.p.stdin.close()   # no newline before EOF
check("last line without newline", s.get()["id"] == 999)
check("EOF: exit 0, stderr empty, no stray output", s.p.wait(30) == 0 and s.p.stderr.read() == b"" and s.q.empty())
def run(*a):
    r = subprocess.run([exe, *a], env=env, capture_output=True, timeout=60, stdin=subprocess.DEVNULL); return r.returncode, r.stdout.decode(), r.stderr.decode()
check("EOF at once", run("mcp") == (0, "", ""))

c, out, err = run("scan", root); check("cli scan", c == 0 and "total" in out, (c, out, err)); print(out)
c, out, err = run("scan", root, "--json"); check("cli scan --json", c == 0 and json.loads(out)["size"] > 0, (c, out, err))
c, out, err = run("trash", root); check("cli trash", c == 0 and busy in out, (c, out, err)); print(out)
c, out, err = run("log", busy, "--project", "busy", "--note", "n"); check("cli log", c == 0 and "delete" in out, (c, out, err))
c, out, err = run("list"); check("cli list", c == 0 and busy in out, (c, out, err)); print(out)
c, out, err = run("clean"); check("cli clean only plans", c == 0 and "--yes" in out and os.path.exists(busy), (c, out, err)); print(out)
plan = out.split("--yes ")[1].strip()
c2 = run("clean", "--yes", plan, busy); check("cli --yes takes no paths", c2[0] == 1 and os.path.exists(busy), c2)
c, out, err = run("clean", "--yes", plan); check("cli clean --yes", c == 0 and not os.path.exists(busy), (c, out, err)); print(out)
c, out, err = run("clean", "--yes", plan); check("cli plan works once", c == 1 and out == "", (c, out, err))
for a, want in (((), 2), (("wat",), 2), (("scan",), 2), (("log", "target"), 1), (("clean", "--yes"), 2)):
    c, out, err = run(*a); check(f"cli {a}", c == want and out == "" and err, (c, out, err))
c, out, err = run("scan", "--help"); print(c, out, err)
print("failed:", bad); sys.exit(bad > 0)
