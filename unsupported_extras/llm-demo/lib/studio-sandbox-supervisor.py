"""Rampart Studio: the first program in a chat's sandbox (lib/studio-sandbox.js starts it, as
/run/sandbox/sv.py).  It runs the server's commands inside the sandbox, in the foreground (one
tool call) or the background (start_process), each in a process group of its own, and streams
their output back.  JSON lines both ways: requests on stdin, events on stdout.

  requests  {"op": "run", "id", "script", "files": {name: text}, "timeout": s}
            {"op": "kill", "id", "why"}      {"op": "extend", "id", "seconds"}
  events    {"t": "started", "id", "pid"}    {"t": "out", "id", "d": text}
            {"t": "exit", "id", "code", "sig", "why"}    {"t": "bye"}

A command's files (the script, its input, helpers) are in $RUN_DIR, a folder of $TMPDIR.  When no
command has run for SV_IDLE seconds and none is running, it exits, and the sandbox with it.  It
also exits when the server closes its input; either way it first stops everything it started.

macOS (SV_LAUNCH=macos): it starts outside the sandbox, binds SV_PORTS free ports on 127.0.0.1
and keeps them open as fds 3.. (LISTEN_FDS, LISTEN_PORTS: the sandbox itself may bind nothing),
sets its limits, then runs itself again inside, under sandbox-exec with SV_PROFILE and SV_PARAMS.
"""
import asyncio
import json
import os
import shutil
import signal
import sys
import time

def launch_macos():
    import resource
    import socket
    n = int(os.environ.pop("SV_PORTS", "4"))
    params = json.loads(os.environ.pop("SV_PARAMS"))
    profile = os.environ.pop("SV_PROFILE")
    fsize = int(os.environ.pop("SV_FSIZE", "0"))
    nproc = int(os.environ.pop("SV_NPROC", "512"))
    del os.environ["SV_LAUNCH"]
    held, ports = [], []
    for _ in range(n):
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind(("127.0.0.1", 0))
        s.listen(128)
        held.append(os.dup(s.fileno()))   # above the fds to come, then into place
        ports.append(s.getsockname()[1])
        s.close()
    high = [os.dup2(fd, 100 + i) or (100 + i) for i, fd in enumerate(held)]
    for fd in held:
        os.close(fd)
    for i, fd in enumerate(high):
        os.dup2(fd, 3 + i)
        os.set_inheritable(3 + i, True)
        os.close(fd)
    os.environ["LISTEN_FDS"] = str(n)
    os.environ["LISTEN_PORTS"] = " ".join(str(p) for p in ports)
    def lower(which, value):
        soft, hard = resource.getrlimit(which)
        if hard != resource.RLIM_INFINITY:
            value = min(value, hard)
        resource.setrlimit(which, (value, value))
    if fsize:
        lower(resource.RLIMIT_FSIZE, fsize)
    lower(resource.RLIMIT_NOFILE, 1024)
    lower(resource.RLIMIT_CORE, 0)
    try:  # processes: counted per user, so those of the user now, and nproc more
        import subprocess
        now = subprocess.run(["/bin/ps", "-U", str(os.getuid()), "-o", "pid="],
                             capture_output=True, text=True).stdout.count("\n")
        lower(resource.RLIMIT_NPROC, now + nproc)
    except Exception:
        pass
    argv = ["/usr/bin/sandbox-exec", "-f", profile]
    for k, v in params.items():
        argv += ["-D", "%s=%s" % (k, v)]
    for i, p in enumerate(ports):
        argv += ["-D", "PORT_%d=localhost:%d" % (i + 1, p)]
    os.execv(argv[0], argv + [sys.executable, os.path.abspath(__file__)])


def find_macos(path):
    """macOS, run by the server (outside): print "pid rss" of the processes of a session's sandbox,
    found by what their sandbox allows (no process can shed that, unlike an environment
    variable): sandboxed, may read the session's private TMP folder, and may not read the user's
    home or /private/tmp (which the session's profile denies: not some other, wider sandbox)."""
    import ctypes
    import platform
    import pwd
    import subprocess
    f = ctypes.CDLL("/usr/lib/libSystem.dylib").sandbox_check
    f.restype = ctypes.c_int
    NO_REPORT, FILTER_PATH = 0x40000000, 1
    arm = platform.machine() == "arm64"

    def sandboxed(pid):
        f.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_int]
        return f(pid, None, NO_REPORT) != 0

    def may_read(pid, p):
        if arm:  # Apple arm64 passes variadic arguments on the stack: fill x3..x7 so it lands there
            f.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_int] + [ctypes.c_void_p] * 5 + [ctypes.c_char_p]
            return f(pid, b"file-read-data", FILTER_PATH | NO_REPORT, None, None, None, None, None, p.encode()) == 0
        f.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p]
        return f(pid, b"file-read-data", FILTER_PATH | NO_REPORT, p.encode()) == 0

    home = pwd.getpwuid(os.getuid()).pw_dir
    ps = subprocess.run(["/bin/ps", "-U", str(os.getuid()), "-o", "pid=,rss="], capture_output=True, text=True).stdout
    for line in ps.splitlines():
        try:
            pid, rss = (int(x) for x in line.split())
        except ValueError:
            continue
        if pid == os.getpid() or not sandboxed(pid):
            continue
        if may_read(pid, path) and not may_read(pid, home) and not may_read(pid, "/private/tmp"):
            print(pid, rss)
    sys.exit(0)


if len(sys.argv) > 2 and sys.argv[1] == "--find":
    find_macos(sys.argv[2])
if os.environ.get("SV_LAUNCH") == "macos":
    launch_macos()

IDLE = float(os.environ.pop("SV_IDLE", "60"))
TMP = (os.environ.get("TMPDIR") or "/tmp").rstrip("/") or "/tmp"
LISTEN = tuple(range(3, 3 + int(os.environ.get("LISTEN_FDS") or 0)))
CHUNK = 16384
procs = {}
last_active = time.monotonic()


def emit(ev):
    sys.stdout.write(json.dumps(ev) + "\n")
    sys.stdout.flush()


def killgroup(pid):
    try:
        os.killpg(pid, signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        pass


async def pump(rid, stream):
    while True:
        data = await stream.read(CHUNK)
        if not data:
            return
        emit({"t": "out", "id": rid, "d": data.decode("utf-8", "replace")})


async def run(req):
    global last_active
    rid = str(req["id"])
    d = TMP + "/.sv/" + "".join(c for c in rid if c.isalnum())
    try:
        os.makedirs(d, exist_ok=True)
        for name, text in (req.get("files") or {}).items():
            if "/" not in name and name not in ("", ".", ".."):
                with open(os.path.join(d, name), "w") as f:
                    f.write(text)
        with open(os.path.join(d, "cmd.sh"), "w") as f:
            f.write(req.get("script") or "")
        env = dict(os.environ, RUN_DIR=d)
        p = await asyncio.create_subprocess_exec(
            "/bin/bash", "-c", 'exec 2>&1 </dev/null; . "$RUN_DIR/cmd.sh"',
            stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.STDOUT,
            start_new_session=True, env=env, cwd=os.environ.get("HOME", "/"), pass_fds=LISTEN)
    except Exception as e:  # could not start it
        emit({"t": "exit", "id": rid, "code": 127, "sig": 0, "why": "could not start: %s" % e})
        return
    info = {"p": p, "deadline": time.monotonic() + float(req.get("timeout") or 60), "why": None}
    procs[rid] = info
    emit({"t": "started", "id": rid, "pid": p.pid})
    reader = asyncio.ensure_future(pump(rid, p.stdout))
    rc = await p.wait()
    killgroup(p.pid)  # what it left behind in its group
    try:
        await asyncio.wait_for(reader, 2)
    except Exception:
        pass
    shutil.rmtree(d, ignore_errors=True)
    procs.pop(rid, None)
    last_active = time.monotonic()
    emit({"t": "exit", "id": rid, "code": rc if rc >= 0 else -1, "sig": -rc if rc < 0 else 0, "why": info["why"]})


def quit_all():
    """stop everything it started (on macOS nothing else would), then exit"""
    for info in list(procs.values()):
        killgroup(info["p"].pid)
    os._exit(0)


async def watchdog():
    while True:
        await asyncio.sleep(0.5)
        now = time.monotonic()
        for rid, info in list(procs.items()):
            if info["why"] is None and now > info["deadline"]:
                info["why"] = "time"
                killgroup(info["p"].pid)
        if not procs and now - last_active > IDLE:
            emit({"t": "bye"})
            quit_all()


async def requests():
    global last_active
    loop = asyncio.get_event_loop()
    reader = asyncio.StreamReader(limit=128 * 1024 * 1024)
    await loop.connect_read_pipe(lambda: asyncio.StreamReaderProtocol(reader), sys.stdin)
    while True:
        line = await reader.readline()
        if not line:
            quit_all()  # the server is gone
        try:
            req = json.loads(line)
        except ValueError:
            continue
        last_active = time.monotonic()
        op, rid = req.get("op"), str(req.get("id"))
        if op == "run":
            asyncio.ensure_future(run(req))
        elif op == "kill" and rid in procs:
            procs[rid]["why"] = req.get("why") or "stopped"
            killgroup(procs[rid]["p"].pid)
        elif op == "extend" and rid in procs:
            procs[rid]["deadline"] = time.monotonic() + float(req.get("seconds") or 0)


def main():
    loop = asyncio.new_event_loop()
    asyncio.set_event_loop(loop)
    loop.create_task(watchdog())
    loop.run_until_complete(requests())


main()
