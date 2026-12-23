#!/usr/bin/env python3
"""End-to-end smoke test: the real login-server binary against a real MySQL.

    docker compose -f confs/docker-compose.yaml up -d      # mysql 8
    bazel build //...                                      # binaries
    python3 tools/smoke_test.py

Unlike the `bazel test` suite (which fakes the Dao and needs no database),
this one drives the shipped login-server / login-client / login-admin
binaries over gRPC against the real schema, the way the README walkthrough
does by hand: one client process holds the login stream open while
update/broadcast/logout come from separate processes (login-client is
single-threaded and stays parked in the stream read loop).

It also watches for the leaks the old bug reports were about: the hub must
be empty and no pooled connection may stay borrowed once everyone has left.

Exits non-zero on the first failing step.
"""
import hashlib
import hmac
import json
import os
import re
import secrets
import shutil
import socket
import subprocess
import sys
import threading
import time

BIN = "bazel-bin/apps"
ENDPOINT = "127.0.0.1:12345"
HOST, PORT = ENDPOINT.split(":")

# the repo ships no usable signing secret (the demo value that used to sit
# in confs/server.json is in git history - public, so the server now
# refuses to start on it too). This run is the trusted side, so it mints a
# fresh random secret into a scratch config; every re-sign here uses the
# same secret the server boots with. A client without it cannot forge a
# sign - that is docs/issues.md issue 1's fix.
AUTH_SECRET = secrets.token_hex(16)
SMOKE_CFG = "/tmp/wx-v2-smoke-server.json"
_cfg = json.load(open("confs/server.json"))
_cfg["auth"] = {"token_secret": AUTH_SECRET, "token_ttl_sec": 86400}
with open(SMOKE_CFG, "w") as _f:
    json.dump(_cfg, _f)
# this run drives everything off the scratch config; an inherited
# WX_AUTH_SECRET would silently switch the server's key and make the
# python-side re-signing disagree
os.environ.pop("WX_AUTH_SECRET", None)

# apps/login/defs.hpp MsgType
MT_LOGIN_SUCCEED, MT_USER_INFO, MT_LOGOUT, MT_KICKED_OUT, MT_BROADCAST = 1, 2, 3, 4, 5


def run(binary, lines, timeout=30, extra_args=None):
    inp = "\n".join(lines) + "\n"
    p = subprocess.run([f"{BIN}/{binary}", ENDPOINT] + (extra_args or []), input=inp,
                       capture_output=True, text=True, timeout=timeout)
    return p.stdout + p.stderr


class Session:
    """A long-lived login-client/admin process with a pumping reader thread."""

    def __init__(self, binary):
        self.p = subprocess.Popen([f"{BIN}/{binary}", ENDPOINT], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                  text=True, bufsize=1)
        self.lines = []
        self.lock = threading.Lock()
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self):
        for line in self.p.stdout:
            with self.lock:
                self.lines.append(line)

    def send(self, line):
        self.p.stdin.write(line + "\n")
        self.p.stdin.flush()

    def wait_for(self, pattern, timeout=10):
        """Wait until `pattern` (a regex) matches anything printed."""
        deadline = time.time() + timeout
        while time.time() < deadline:
            with self.lock:
                if re.search(pattern, "".join(self.lines)):
                    return True
            time.sleep(0.05)
        return False

    def dump(self):
        with self.lock:
            return "".join(self.lines)

    def close(self):
        try:
            self.p.stdin.close()
        except Exception:
            pass
        self.p.terminate()
        try:
            self.p.wait(timeout=5)
        except Exception:
            self.p.kill()


def admin_result(lines):
    """Run login-admin and return its parsed `[body]` payload (JSON)."""
    out = run("login-admin", lines, extra_args=[SMOKE_CFG])
    body = out.split("[body]", 1)
    if len(body) < 2:
        sys.exit(f"no [body] for `{' '.join(lines)}`:\n{out}")
    m = re.search(r"\{.*\}", body[1], re.S)
    if not m:
        return body[1].strip()  # e.g. "no such user"
    return json.loads(m.group(0))


def mock(kind, user):
    return admin_result([f"mock {kind} {user}"])


def resign_register(payload):
    """Re-sign a register payload after editing a signed field.

    Mirrors login::validRegisterReq: HMAC-MD5 under the server's auth secret
    over user_name+token+stamp + phone +
    system_type+device_type+channel_type+device_name+device_id.
    """
    h, d = payload["header"], payload["device_info"]
    src = (h["user_name"] + h["token"] + str(h["stamp"]) + payload["phone_number"] +
           str(d["system_type"]) + str(d["device_type"]) + str(d["channel_type"]) +
           d["device_name"] + d["device_id"])
    payload["sign"] = hmac.new(AUTH_SECRET.encode(), src.encode(), hashlib.md5).hexdigest()
    return payload


def compact(obj):
    return json.dumps(obj, separators=(",", ":"))


# the client prints protobuf-as-JSON ("code": 0), the admin prints text
# format (code:0) - accept either
def code_of(out):
    # the client prints a "grpc code:N" transport line before the response
    # body; the application code is the one inside the body
    body = "\n".join(l for l in out.splitlines() if not l.startswith("grpc code:"))
    m = re.search(r'"?code"?\s*:\s*(\d+)', body)
    return int(m.group(1)) if m else None


def msg_type_of(out):
    m = re.search(r'"?msg_type"?\s*:\s*(\d+)', out)
    return int(m.group(1)) if m else None


def check(label, ok, detail=""):
    print(f"{'PASS' if ok else 'FAIL'}  {label}{('  ' + detail) if detail else ''}", flush=True)
    if not ok:
        for i, sess in enumerate(sessions):
            print(f"--- session {i} output ---\n{sess.dump()[-1500:]}")
        sys.exit(1)


def port_open():
    with socket.socket() as s:
        s.settimeout(0.3)
        return s.connect_ex((HOST, int(PORT))) == 0


def kill_stray_servers():
    """A second server on the same port would silently steal half the
    connections (gRPC listens with SO_REUSEPORT), so start from none."""
    import os
    import signal
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            with open(f"/proc/{pid}/comm") as f:
                if f.read().strip() == "login-server":
                    os.kill(int(pid), signal.SIGTERM)
        except OSError:
            pass


kill_stray_servers()
time.sleep(0.5)
SERVER_LOG = "/tmp/wx-v2-smoke-server.log"
_srvlog = open(SERVER_LOG, "w")
server = subprocess.Popen([f"{BIN}/login-server", SMOKE_CFG],
                          stdout=_srvlog, stderr=subprocess.STDOUT)
print(f"server log: {SERVER_LOG}")
sessions = []
try:
    for _ in range(60):
        if port_open():
            break
        time.sleep(0.25)
    else:
        sys.exit("login-server never came up on " + ENDPOINT)

    user = "smoketester" + str(int(time.time()) % 100000)

    reg = mock("register", user)
    out = run("login-client", [f"register {compact(reg)}"])
    check("register ok", code_of(out) == 0, f"user={user}")

    out = run("login-client", [f"register {compact(reg)}"])
    check("duplicate user name rejected", code_of(out) == 2)

    dup_phone = mock("register", "other" + str(int(time.time()) % 100000))
    dup_phone["phone_number"] = reg["phone_number"]
    dup_phone = resign_register(dup_phone)
    out = run("login-client", [f"register {compact(dup_phone)}"])
    check("duplicate phone rejected", code_of(out) == 2)

    bad = mock("register", "tampered" + str(int(time.time()) % 100000))
    bad["sign"] = "0" * 32
    out = run("login-client", [f"register {compact(bad)}"])
    check("tampered register sign rejected", code_of(out) == 1)

    # hold a login stream open, then poke it from other processes
    session = Session("login-client")
    sessions.append(session)
    session.send(f"login {compact(mock('login', user))}")
    check("login stream sends MT_LoginSucceed", session.wait_for(rf"msg_type\D*{MT_LOGIN_SUCCEED}\b"))

    # UpdateBasicInfo/Logout now stamp the response header on success too
    # (docs/issues.md issue C: only the failure branches used to), so the
    # response code is a usable assertion here
    upd = mock("update", user)
    out = run("login-client", [f"update {compact(upd)}"])
    check("update basic info ok", code_of(out) == 0)
    check("update is pushed to the open stream", session.wait_for(rf"msg_type\D*{MT_USER_INFO}\b"))
    record = admin_result([f"getuser {user}"])
    check("update persisted to the db", record["avatar"] == upd["info"]["avatar"], str(record))

    out = run("login-admin", ["broadcast hello-from-smoke"], extra_args=[SMOKE_CFG])
    check("broadcast ok", code_of(out) == 0)
    check("broadcast is pushed to the open stream", session.wait_for("hello-from-smoke")
          and session.wait_for(rf"msg_type\D*{MT_BROADCAST}\b"))

    stats = admin_result(["inspect"])
    check("inspect reports one live stream", stats["hub"]["stream_count"] == 1, str(stats))
    check("inspect reports no leaked pooled connections",
          stats["db"]["pool"]["borrowed_size"] == 0, str(stats))

    record = admin_result([f"getuser {user}"])
    check("getuser returns the record", record["user_name"] == user, str(record))

    shown = admin_result(["config show"])
    check("config show hides db credentials",
          shown["db"]["conn"]["username"] == "***hidden***"
          and shown["db"]["conn"]["password"] == "***hidden***"
          and "passwd" not in json.dumps(shown))
    check("config show hides the auth secret",
          shown["auth"]["token_secret"] == "***hidden***"
          and AUTH_SECRET not in json.dumps(shown))

    out = run("login-admin", ['config set {"kick_mode":2}'], extra_args=[SMOKE_CFG])
    check("config set kick-new accepted", code_of(out) == 0)

    # user_login_tab no longer has a unique (user_name, login_time), so two
    # logins of the same user inside the same second are fine now; this short
    # pause only lets the previous stream settle before the next login
    time.sleep(0.2)

    # second login while the first is connected must be refused in kick-new
    intruder = Session("login-client")
    sessions.append(intruder)
    intruder.send(f"login {compact(mock('login', user))}")
    check("kick-new refuses the second login", intruder.wait_for(r"code\D*3\b"))

    out = run("login-admin", ['config set {"kick_mode":1}'], extra_args=[SMOKE_CFG])
    check("config set kick-old accepted", code_of(out) == 0)
    time.sleep(0.2)

    intruder2 = Session("login-client")
    sessions.append(intruder2)
    intruder2.send(f"login {compact(mock('login', user))}")
    check("kick-old kicks the first stream", session.wait_for(rf"msg_type\D*{MT_KICKED_OUT}\b"))
    check("kick-old lets the new session in", intruder2.wait_for(rf"msg_type\D*{MT_LOGIN_SUCCEED}\b"))

    # logout has to come from another process: login-client is single
    # threaded and stays parked in the login Read loop (that is why the
    # README walkthrough uses two terminals)
    out = run("login-client", [f"logout {compact(mock('logout', user))}"])
    check("logout rpc ok", code_of(out) == 0)
    check("logout ends the stream", intruder2.wait_for(rf"msg_type\D*{MT_LOGOUT}\b"))

    time.sleep(1.0)  # let the handler finish its cleanup
    stats = admin_result(["inspect"])
    check("hub drained after everyone left", stats["hub"]["stream_count"] == 0, str(stats))
    check("no pooled connection left borrowed", stats["db"]["pool"]["borrowed_size"] == 0, str(stats))

    out = run("login-client", [f"login {compact(mock('login', 'nosuchuser' + str(int(time.time()))))}"])
    check("unknown user reported", code_of(out) == 4)

    # --- password login (LT_Password) ---------------------------------------
    # the register payload's token field carried md5(password); replay it as
    # the credential, signing locally with the shared secret (the smoke run
    # is the trusted side - a stranger without it could not build this
    # request at all, which is docs/issues.md issue 1's point)
    def sign_login(p):
        h, d = p["header"], p["device_info"]
        src = (h["user_name"] + h["token"] + str(h["stamp"]) + "1" +  # "1" = LT_Password
               str(d["system_type"]) + str(d["device_type"]) + str(d["channel_type"]) +
               d["device_name"] + d["device_id"])
        return hmac.new(AUTH_SECRET.encode(), src.encode(), hashlib.md5).hexdigest()

    pwd_login = json.loads(json.dumps(reg))
    pwd_login["header"]["token"] = reg["header"]["token"][:32]
    pwd_login["header"]["stamp"] = int(time.time())
    pwd_login["login_type"] = 1
    del pwd_login["phone_number"]  # LoginReq has no phone field; reg copied it
    pwd_login["sign"] = sign_login(pwd_login)
    # a successful login enters the push loop, so it needs a live session
    # (run() would sit in Read until timeout)
    pwd_session = Session("login-client")
    sessions.append(pwd_session)
    pwd_session.send(f"login {compact(pwd_login)}")
    check("password login succeeds", pwd_session.wait_for(rf"msg_type\D*{MT_LOGIN_SUCCEED}\b"),
          pwd_session.dump()[-160:])

    wrong = json.loads(json.dumps(pwd_login))
    wrong["header"]["token"] = hashlib.md5(b"not-the-password").hexdigest()
    wrong["header"]["stamp"] = int(time.time())
    wrong["sign"] = sign_login(wrong)
    out = run("login-client", [f"login {compact(wrong)}"])
    check("password login rejects a wrong password", code_of(out) == 8,
          " " .join(out.split())[-160:])

    # --- DB restart: the pool must heal itself --------------------------------
    # docs/issues.md (ConnPool todo): before the liveness probe at hand-off,
    # a restarted MySQL left every pooled connection dead-but-handed-out -
    # every RPC came back INTERNAL until the process itself was restarted.
    # get() now pings at borrow and replaces corpses on the spot, so the very
    # next RPC after the database is back must succeed on the OLD process.
    if not shutil.which("docker"):
        print("SKIP  pool self-heal after a DB restart (docker not on PATH)")
    else:
        r = subprocess.run(["docker", "compose", "-f", "confs/docker-compose.yaml",
                            "restart", "db"], capture_output=True, text=True)
        if r.returncode != 0:
            check("docker compose restart db", False, (r.stderr or r.stdout).strip()[:200])
        else:
            healed = False
            last_out = ""
            deadline = time.time() + 60  # MySQL 8 takes a few seconds to come back
            while time.time() < deadline:
                out = run("login-admin", [f"getuser {user}"], timeout=15, extra_args=[SMOKE_CFG])
                if '"user_name"' in out and user in out:
                    healed = True
                    break
                last_out = out
                time.sleep(1.0)
            detail = ""
            if not healed:
                detail = (("last probe: " + " ".join(last_out.split())[:160]) if last_out else
                          "no successful RPC within 60s of restarting MySQL")
            check("pool self-heals after a DB restart", healed, detail)
            if not healed:
                with open(SERVER_LOG) as f:
                    tail = [ln for ln in f.read().splitlines() if "ERROR" in ln or "conn_pool" in ln][-10:]
                print("  server log tail:\n    " + "\n    ".join(tail))

    # --- fail closed: no usable secret must mean no server --------------------
    # docs/issues.md issue 1 review. Two shapes of "unusable": no auth block
    # at all, and the demo secret that shipped in confs/server.json - it is
    # in git history, so it is public like the placeholder, and a deployment
    # left on it is a signing oracle on the open network.
    base_cfg = json.load(open("confs/server.json"))
    refusals = []
    noauth = dict(base_cfg)
    refusals.append(("no auth block", dict(noauth)))
    demo = dict(base_cfg)
    demo["auth"] = {"token_secret": "wx-v2-poc-shared-secret", "token_ttl_sec": 86400}
    refusals.append(("the committed demo secret", demo))
    for label, cfg in refusals:
        bad_cfg = "/tmp/wx-v2-smoke-noauth.json"
        with open(bad_cfg, "w") as f:
            json.dump(cfg, f)
        p = subprocess.Popen([f"{BIN}/login-server", bad_cfg],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        try:
            refused_rc = p.wait(timeout=30)
        except subprocess.TimeoutExpired:
            p.kill()
            refused_rc = 0  # it stayed up: that is the failure
        check(f"server refuses to start with {label}", refused_rc != 0, f" exit={refused_rc}")

    print("\nsmoke test OK")
finally:
    for s in sessions:
        s.close()
    server.terminate()
    try:
        server.wait(timeout=10)
    except Exception:
        server.kill()
