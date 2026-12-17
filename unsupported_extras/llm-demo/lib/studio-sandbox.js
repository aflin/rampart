/* Rampart Studio's code sandbox: runs a chat's commands with bubblewrap (Linux) or Seatbelt
   (macOS, below), so code the chat model writes can be run without reaching anything it should not.

   Each chat has its own sandbox, kept between runs: a home folder that starts empty, at
   data/sandbox/<user>/<chat>/home on the server and /home/<name> inside.  A run sees:
     - /usr (the system's programs, compilers and libraries), read-only, without /usr/local;
     - the rampart this server runs on (its install folder only), read-only, as /usr/local/rampart;
     - a few files of /etc (the library cache, alternatives, the timezone), read-only, and a
       generated passwd, group and hosts naming only the sandbox's user;
     - the paths an administrator lists in studio.conf (SANDBOX_PATHS: read-only, or rw:PATH);
     - its home (read-write), a private /tmp, its own /proc and a minimal /dev.
   Not /home, the rest of /usr/local, /opt, /var, /etc or the GPU; no network (its own empty
   network namespace); its own process, user, IPC and host-name namespaces; an empty environment.

   Limits: memory, processes and CPU through a systemd user scope (cgroups) when the account has
   a user manager (loginctl enable-linger keeps one running), else per-process limits only; file
   size, open files and no core dumps (prlimit); a time limit for each command; a duration for each
   background process; a disk limit per chat, checked as it runs.

   While a chat uses it, its sandbox keeps running (a session, below), so background processes and
   later commands share it.

   bubblewrap must be able to make sandboxes here (setup.sh --sandbox: on Ubuntu 24.04 and later
   that takes Ubuntu's AppArmor profile for it).  Every run is recorded in data/sandbox/audit.log.

   macOS: sandbox-exec with a profile made per session (macProfile), as the server's own user, no
   root and no system change.  There are no namespaces, so:
     - the home is its real folder (data/sandbox/<user>/<chat>/home), and paths are real ones;
     - reads: the system (/usr, /System, /Library, /Applications, Xcode), rampart's folder, the
       home, a private TMPDIR and SANDBOX_PATHS; not /Users, /Volumes, /usr/local, /opt, the
       shared temporary folders or /private/var/db; writes: the home and its TMPDIR only;
     - signals and process information: its own processes only; no setuid programs (no ps, sudo);
     - network: none, and nothing may bind a port: Seatbelt cannot keep a listening socket on
       loopback (it would also take connections from the LAN), so the launcher (the supervisor,
       before it enters the sandbox) binds a few free ports on 127.0.0.1 and passes them in as
       open sockets, fds 3 and up (LISTEN_FDS, LISTEN_PORTS); a server uses one of those, and
       commands may connect to those ports only;
     - no System V semaphores (so no LMDB inside), and no rampart-sql (its lock server is at a
       fixed localhost port);
     - limits: file size, open files and processes (setrlimit, the last counted from the user's
       processes now); memory is watched here and the session stopped over it; its processes are
       found (to measure and to stop) by asking macOS what their sandbox may read (macTagged). */

rampart.globalize(rampart.utils);

var lib = process.scriptPath + "/lib/";
var store = require(lib + "studio-store.js");

var BASE = serverConf.dataRoot + "/sandbox";
var PATH_INSIDE = "/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin";
var RAMPART_INSIDE = "/usr/local/rampart";     /* where the sandbox sees rampart, wherever it is installed */
var OUTPUT_MAX = 1024 * 1024;        /* bytes of output kept from one run */
var WALK_MAX = 20000;                /* files looked at when measuring a home */
var LISTED_MAX = 30;                 /* changed files reported after a run */
var DISK_CHECK_MS = 2000;
var CLEANUP_EVERY_MS = 3600 * 1000;
var PLATFORM = /darwin/i.test(shell("uname -s").stdout) ? "macos" : "linux";
var MAC_PORTS = 4;                   /* loopback ports a macOS session gets (as open sockets) */

/* ---- settings ---- */

function settings() {
    var s = store.settings();
    return {
        enabled: !!s.sandbox,
        users: s.sandboxUsers === "all" ? "all" : "admins",
        approval: s.sandboxApproval === "never" ? "never" : "ask",
        timeout: clampNum(s.sandboxTimeout, 5, 3600, 120),          /* seconds per run */
        memory: clampNum(s.sandboxMemory, 128, 262144, 2048),       /* MB */
        disk: clampNum(s.sandboxDisk, 16, 1048576, 2048),           /* MB per chat */
        expire: clampNum(s.sandboxExpire, 1, 3650, 30),             /* days unused */
        bgMax: clampNum(s.sandboxBgMax, 10, 86400, 1800),           /* seconds a background process may run */
        bgCount: clampNum(s.sandboxBgCount, 0, 20, 3),              /* background processes per chat */
        rounds: clampNum(s.sandboxRounds, 5, 500, 60)               /* tool calls per message with Code on */
    };
}

function clampNum(v, lo, hi, dflt) {
    v = Number(v);
    return isFinite(v) ? Math.min(hi, Math.max(lo, v)) : dflt;
}

function isAdmin(user) {
    return !!user && user.authLevel === 0;
}

/* may this user have the code tools (when the sandbox works here)? */
function mayUse(user) {
    var s = settings();
    return !!user && s.enabled && (isAdmin(user) || s.users === "all");
}

/* ---- can it run here? ---- */

function which(name) {
    var r = shell("command -v " + name);
    return r.exitStatus === 0 ? r.stdout.trim() : null;
}

/* {ok, why, bwrap, limits: "cgroup"|"process"}; quick (a test sandbox takes a few ms) */
function probe() {
    if (PLATFORM === "macos") {
        if (!stat("/usr/bin/sandbox-exec")) return { ok: false, why: "sandbox-exec is missing" };
        var t = macTools();
        if (!t.python) return { ok: false, why: "no Python for the sandbox's supervisor: install Apple's command " +
                                            "line tools (xcode-select --install)" };
        var rr = shell("/usr/bin/sandbox-exec -p '(version 1) (allow default)' /usr/bin/true");
        if (rr.exitStatus !== 0) return { ok: false, why: "sandbox-exec does not work here (" + rr.stderr.trim().slice(0, 200) + ")" };
        return { ok: true, platform: "macos", limits: "watch" };
    }
    if (!/linux/i.test(rampart.buildPlatform || shell("uname -s").stdout))
        return { ok: false, why: "the code sandbox runs on Linux and macOS only" };
    var bwrap = which("bwrap");
    if (!bwrap) return { ok: false, why: "bubblewrap (bwrap) is not installed; ./setup.sh --sandbox yes" };
    var r = shell(bwrap + " --ro-bind /usr /usr --symlink usr/bin /bin --symlink usr/lib /lib --symlink usr/lib64 /lib64" +
                  " --proc /proc --dev /dev --tmpfs /tmp --unshare-all --die-with-parent /bin/sh -c 'exit 0'");
    if (r.exitStatus !== 0)
        return { ok: false, bwrap: bwrap, why: "bubblewrap cannot make a sandbox here (" + r.stderr.trim().slice(0, 200) +
                 "); ./setup.sh --sandbox yes" };
    return { ok: true, bwrap: bwrap, platform: "linux", limits: scopeEnv() ? "cgroup" : "process" };
}

/* macOS: the developer tools, once: {developer, sdk, python, path} */
var macToolsCache = null;
function macTools() {
    if (macToolsCache) return macToolsCache;
    var dev = shell("xcode-select -p 2>/dev/null").stdout.trim(), t = { developer: dev || null, sdk: null, python: null };
    if (dev) t.sdk = shell("xcrun --show-sdk-path 2>/dev/null").stdout.trim() || null;
    var rh = realPath(process.installPath);
    /* not /usr/bin's python3, clang, git...: those are xcrun's stand-ins, which write a cache in the
       user's shared temporary folder (outside the sandbox); the real tools come first in PATH */
    [dev && dev + "/usr/bin/python3", "/Library/Developer/CommandLineTools/usr/bin/python3", rh + "/bin/python3r"]
        .forEach(function (p) { if (!t.python && p && stat(p)) t.python = p; });
    t.path = [rh + "/bin", dev && dev + "/Toolchains/XcodeDefault.xctoolchain/usr/bin", dev && dev + "/usr/bin",
              "/usr/bin", "/bin", "/usr/sbin", "/sbin"].filter(function (p) { return p && stat(p); }).join(":");
    return (macToolsCache = t);
}

/* the profile of a macOS session; the paths and ports come as parameters (-D, from the launcher) */
function macProfile(nExtra, extraRw, nPorts) {
    var sb = [
        '(version 1)', '(deny default)', '(import "system.sb")',
        '(allow process-fork process-exec)',
        '(allow signal (target same-sandbox))', '(allow process-info* (target same-sandbox))',
        '(allow sysctl-read)', '(allow pseudo-tty)', '(allow ipc-posix-shm* ipc-posix-sem*)',
        '(allow file-read*)',
        '(deny file-read* (subpath "/Users") (subpath "/Volumes") (subpath "/usr/local") (subpath "/opt")',
        '                 (subpath "/private/var/folders") (subpath "/private/tmp") (subpath "/private/var/tmp")',
        '                 (subpath "/private/var/db") (subpath "/private/var/root") (subpath "/private/var/log")',
        '                 (subpath "/Library/Keychains") (subpath "/Library/Logs"))',
        '(allow file-read-metadata)',
        '(allow file-read* (subpath "/private/var/db/timezone") (subpath (param "RAMPART")) (subpath (param "RUNDIR"))',
        '                  (subpath (param "HOME")) (subpath (param "TMP")))'];
    for (var i = 1; i <= nExtra; i++) sb.push('(allow file-read* (subpath (param "EXTRA_' + i + '")))');
    sb.push('(allow file-write* (subpath (param "HOME")) (subpath (param "TMP"))',
            '                   (literal "/dev/null") (literal "/dev/zero") (literal "/dev/dtracehelper") (literal "/dev/ptmx")',
            '                   (regex #"^/dev/tty") (regex #"^/dev/fd/"))',
            '(allow file-ioctl (regex #"^/dev/tty") (literal "/dev/ptmx"))');
    extraRw.forEach(function (i) { sb.push('(allow file-write* (subpath (param "EXTRA_' + i + '")))'); });
    sb.push('(allow mach-lookup (global-name "com.apple.system.opendirectoryd.libinfo")',
            '                   (global-name "com.apple.system.notification_center") (global-name "com.apple.logd")',
            '                   (global-name "com.apple.diagnosticd"))',
            '; no binding of ports (denied by default); the open sockets passed in (127.0.0.1) may listen,',
            '; and be connected to',
            '(allow network-bind (local unix-socket (subpath (param "HOME"))) (local unix-socket (subpath (param "TMP"))))',
            '(allow network-outbound (remote unix-socket (subpath (param "HOME"))) (remote unix-socket (subpath (param "TMP"))))');
    for (i = 1; i <= nPorts; i++)
        sb.push('(allow network-inbound (local ip (param "PORT_' + i + '")))',
                '(allow network-outbound (remote ip (param "PORT_' + i + '")))');
    return sb.join("\n") + "\n";
}

/* macOS: [{pid, rss (kB)}] of a session's processes, by what their sandbox may read (its private
   TMP folder): the supervisor's --find (sandbox_check), which no process inside can shed */
function macTagged(tmp) {
    var out = [], t = macTools();
    if (!tmp || !t.python) return out;
    var r = shell(quote(t.python) + " " + quote(lib + "studio-sandbox-supervisor.py") + " --find " + quote(tmp));
    r.stdout.split("\n").forEach(function (l) {
        var m = /^(\d+) (\d+)$/.exec(l.trim());
        if (m) out.push({ pid: +m[1], rss: +m[2] });
    });
    return out;
}

function macKillTagged(tmp, also) {
    var pids = macTagged(tmp).map(function (x) { return x.pid; });
    if (also > 1) pids.push(also);
    if (pids.length) shell("kill -9 " + pids.join(" ") + " 2>/dev/null");
}

/* where the sandbox's home is, as the sandbox sees it */
function homeInside(username, conv) {
    if (PLATFORM !== "macos") return "/home/" + insideName(username);
    mkdir(BASE);
    return realPath(BASE) + chatDir(username, conv).slice(BASE.length) + "/home";
}

/* the environment systemd-run --user needs, or null when this account has no user manager */
function scopeEnv() {
    var uid = myIds().uid, run = "/run/user/" + uid;
    if (!stat(run + "/bus") || !which("systemd-run")) return null;
    var env = { PATH: "/usr/bin:/bin", XDG_RUNTIME_DIR: run, DBUS_SESSION_BUS_ADDRESS: "unix:path=" + run + "/bus" };
    var r = shell("XDG_RUNTIME_DIR=" + run + " systemd-run --user --scope --quiet --collect -- /bin/true");
    return r.exitStatus === 0 ? env : null;
}

function myIds() {
    /* (not /proc/self/status: /proc files have no size, so readFile reads nothing of them) */
    var r = shell("id -u; id -g").stdout.split("\n");
    return { uid: +r[0] || 1000, gid: +r[1] || 1000 };
}

/* ---- where things are ---- */

function userDir(username) {
    return BASE + "/" + encodeURIComponent(username).replace(/[%!'()*~]/g, function (c) {
        return "=" + c.charCodeAt(0).toString(16);
    });
}

function validConv(conv) {
    return typeof conv === "string" && /^[A-Za-z0-9_-]{1,64}$/.test(conv);
}

function chatDir(username, conv) {
    return userDir(username) + "/" + conv;
}

/* the user's name inside the sandbox: a valid Unix name made from the account's */
function insideName(username) {
    var n = String(username).toLowerCase().replace(/[^a-z0-9_-]+/g, "_").replace(/^[^a-z_]+/, "");
    return (n || "user").slice(0, 32);
}

/* paths that must never be shared into a sandbox: Studio itself and its data */
function protectedPaths() {
    var out = [];
    [serverConf.serverRoot, serverConf.serverRoot + "/..", serverConf.dataRoot].forEach(function (p) {
        try { out.push(realPath(p)); } catch (e) {}
    });
    return out;
}

function within(path, dir) {
    return path === dir || path.indexOf(dir + "/") === 0;
}

/* SANDBOX_PATHS from studio.conf: [{path, rw}], refusing missing ones and any that would show
   Studio's own files; problems in `notes' */
function extraPaths(notes) {
    var out = [], prot = protectedPaths();
    String(process.env.RIS_SANDBOX_PATHS || "").split(/\s+/).forEach(function (item) {
        if (!item) return;
        var rw = /^rw:/.test(item), p = item.replace(/^(rw|ro):/, ""), real;
        if (p.charAt(0) !== "/") return notes.push(item + ": not a full path");
        try { real = realPath(p); } catch (e) { return notes.push(item + ": does not exist"); }
        if (prot.some(function (d) { return within(real, d) || within(d, real); }))
            return notes.push(item + ": would show Rampart Studio's own files; not shared");
        out.push({ path: real, rw: rw });
    });
    return out;
}

/* ---- one run ---- */

function sizeAndFiles(dir) {
    /* {bytes, files: {relative path: "size:mtime"}} of everything under dir, not following links */
    var out = { bytes: 0, files: {}, count: 0 };
    function walk(d, rel) {
        var names;
        try { names = readDir(d, true); } catch (e) { return; }
        for (var i = 0; i < names.length && out.count < WALK_MAX; i++) {
            var name = names[i];
            if (name === "." || name === "..") continue;
            var p = d + "/" + name, r = rel ? rel + "/" + name : name, s;
            try { s = lstat(p); } catch (e) { continue; }
            out.count++;
            if (s.isDirectory) walk(p, r);
            else {
                out.bytes += s.blocks ? s.blocks * 512 : s.size;
                if (s.isFile) out.files[r] = s.size + ":" + (s.mtime ? +new Date(s.mtime) : 0);
            }
        }
    }
    walk(dir, "");
    return out;
}

function audit(entry) {
    try {
        var fh = fopen(BASE + "/audit.log", "a");
        fprintf(fh, "%J\n", entry);
        fclose(fh);
    } catch (e) {}
}

function quote(s) {
    return "'" + String(s).replace(/'/g, "'\\''") + "'";
}

/* ---- a chat's session: one sandbox, its supervisor and its processes ----

   A session is a running sandbox for one chat, whose first program is the supervisor
   (studio-sandbox-supervisor.py): every command of the chat runs inside it, so a background
   process (start_process) and the commands after it share its processes and its network
   (localhost).  It is held on the connection (the browser tab's websocket, `conn') that started
   it, since its pipes belong to that server thread: it stops when the connection closes, and a
   chat opened on another connection stops it and starts its own.  It also stops by itself a
   minute after its last command or process ends, and its limits (cgroup scope) cover all of it. */

var SV_IDLE = 60;                    /* seconds a session stays up with nothing running */
var BG_KEEP = 1024 * 1024;           /* bytes of a background process's latest output kept */

function sessionFile(dir) {
    return dir + "/session.json";
}

/* stop a chat's session wherever it runs (another connection, or one left from before) */
function stopElsewhere(dir) {
    var f = sessionFile(dir), info = null;
    try { info = JSON.parse(readFile(f, true)); } catch (e) {}
    if (info) {
        if (info.unit && info.runtime)
            shell("XDG_RUNTIME_DIR=" + quote(info.runtime) + " systemctl --user kill --signal=KILL " + quote(info.unit) + " 2>/dev/null");
        if (info.pid > 1) shell("kill -9 " + (info.pid | 0) + " 2>/dev/null");
        if (info.macTmp) macKillTagged(info.macTmp);
    }
    if (stat(f)) rmFile(f);
}

/* the session for (user, conv) on conn, started if needed: {session} or {error} */
function session(conn, user, conv) {
    conn.sandboxes = conn.sandboxes || {};
    var sess = conn.sandboxes[conv];
    if (sess && !sess.closed) return { session: sess };
    var s = settings(), pr = probe();
    if (!pr.ok) return { error: pr.why };
    cleanupSoon();
    var dir = chatDir(user.username, conv), home = dir + "/home", runDir = dir + "/session";
    stopElsewhere(dir);
    mkdir(home);
    mkdir(runDir);

    var name = insideName(user.username);
    writeFile(runDir + "/sv.py", readFile(lib + "studio-sandbox-supervisor.py", true));
    touchMeta(dir, user, conv);
    var limit = s.disk * 1024 * 1024, notes = [], argv, env, unit = null, token = null;
    if (pr.platform === "macos") {
        var t = macTools(), tmp = dir + "/tmp";
        shell("rm -rf " + quote(tmp));
        mkdir(tmp);
        var extras = extraPaths(notes), params = { HOME: realPath(home), TMP: realPath(tmp), RUNDIR: realPath(runDir),
                                                   RAMPART: realPath(process.installPath) }, rw = [];
        extras.forEach(function (x, i) { params["EXTRA_" + (i + 1)] = x.path; if (x.rw) rw.push(i + 1); });
        writeFile(runDir + "/profile.sb", macProfile(extras.length, rw, MAC_PORTS));
        token = Date.now().toString(36) + Math.random().toString(36).slice(2, 10);
        argv = [t.python, params.RUNDIR + "/sv.py"];
        env = { PATH: t.path, HOME: params.HOME, TMPDIR: params.TMP + "/", USER: name, LOGNAME: name, SHELL: "/bin/bash",
                LANG: "en_US.UTF-8", TERM: "dumb", MPLBACKEND: "Agg", PYTHONUNBUFFERED: "1", SV_IDLE: String(SV_IDLE),
                STUDIO_SANDBOX: token, SV_LAUNCH: "macos", SV_PROFILE: params.RUNDIR + "/profile.sb",
                SV_PARAMS: JSON.stringify(params), SV_PORTS: String(MAC_PORTS), SV_NPROC: "512",
                SV_FSIZE: String(Math.min(limit, 4096 * 1048576)) };
        if (t.developer) env.DEVELOPER_DIR = t.developer;
        if (t.sdk) env.SDKROOT = t.sdk;
    } else {
        /* Linux: bubblewrap */
        var ids = myIds();
        writeFile(runDir + "/passwd", "root:x:0:0:root:/root:/usr/sbin/nologin\n" +
                  name + ":x:" + ids.uid + ":" + ids.gid + ":" + name + ":/home/" + name + ":/bin/bash\n" +
                  "nobody:x:65534:65534:nobody:/nonexistent:/usr/sbin/nologin\n");
        writeFile(runDir + "/group", "root:x:0:\n" + name + ":x:" + ids.gid + ":\nnogroup:x:65534:\n");
        writeFile(runDir + "/hosts", "127.0.0.1 localhost sandbox\n::1 localhost ip6-localhost\n");

        var rampartHome = realPath(process.installPath);
        var python = stat("/usr/bin/python3") ? "/usr/bin/python3" : RAMPART_INSIDE + "/bin/python3r";
        var a = [pr.bwrap, "--die-with-parent", "--new-session", "--unshare-all", "--hostname", "sandbox", "--clearenv",
                 "--ro-bind", "/usr", "/usr", "--tmpfs", "/usr/local", "--dir", "/usr/local/bin",
                 "--symlink", "usr/bin", "/bin", "--symlink", "usr/sbin", "/sbin", "--symlink", "usr/lib", "/lib"];
        if (stat("/usr/lib64")) a.push("--symlink", "usr/lib64", "/lib64");
        if (stat("/usr/lib32")) a.push("--symlink", "usr/lib32", "/lib32");
        a.push("--dir", "/etc");
        ["/etc/ld.so.cache", "/etc/alternatives", "/etc/localtime", "/etc/mime.types", "/etc/protocols", "/etc/services"]
            .forEach(function (p) { if (stat(p)) a.push("--ro-bind", p, p); });
        a.push("--ro-bind", runDir + "/passwd", "/etc/passwd", "--ro-bind", runDir + "/group", "/etc/group",
               "--ro-bind", runDir + "/hosts", "/etc/hosts");
        /* the rampart this server runs on (system-wide, ~/.rampart or Rampart Studio's own rampart/): its
           own folder only, always at /usr/local/rampart, so its real location is not shown (rampart and
           python3r find their modules relative to themselves); and the usual links in /usr/local/bin */
        a.push("--ro-bind", rampartHome, RAMPART_INSIDE);
        ["rampart", "python3r", "pip3r", "tsql", "rex"].forEach(function (b) {
            if (stat(rampartHome + "/bin/" + b)) a.push("--symlink", RAMPART_INSIDE + "/bin/" + b, "/usr/local/bin/" + b);
        });
        a.push("--proc", "/proc", "--dev", "/dev",
               "--size", String(Math.min(512, s.memory / 2) * 1048576), "--tmpfs", "/tmp",
               "--ro-bind", runDir, "/run/sandbox",
               "--bind", home, "/home/" + name);
        /* studio.conf's SANDBOX_PATHS, last, so they show even under /tmp or /home */
        extraPaths(notes).forEach(function (x) { a.push(x.rw ? "--bind" : "--ro-bind", x.path, x.path); });
        a.push("--chdir", "/home/" + name,
               "--setenv", "PATH", RAMPART_INSIDE + "/bin:" + PATH_INSIDE, "--setenv", "HOME", "/home/" + name,
               "--setenv", "USER", name, "--setenv", "LOGNAME", name, "--setenv", "SHELL", "/bin/bash",
               "--setenv", "LANG", "C.UTF-8", "--setenv", "TERM", "dumb", "--setenv", "TMPDIR", "/tmp",
               "--setenv", "MPLBACKEND", "Agg", "--setenv", "PYTHONUNBUFFERED", "1",
               "--setenv", "SV_IDLE", String(SV_IDLE),
               "--remount-ro", "/",
               python, "/run/sandbox/sv.py");

        /* limits for the whole session: a systemd scope when there is one; per process always */
        var plim = ["prlimit", "--fsize=" + Math.min(limit, 4096 * 1048576), "--nofile=1024", "--core=0"];
        env = scopeEnv();
        if (env) {
            unit = "studio-sandbox-" + Date.now().toString(36) + Math.random().toString(36).slice(2, 8) + ".scope";
            argv = ["systemd-run", "--user", "--scope", "--quiet", "--collect", "--unit", unit,
                    "-p", "MemoryMax=" + s.memory + "M", "-p", "MemorySwapMax=0", "-p", "TasksMax=512",
                    "-p", "CPUQuota=400%", "--"].concat(plim, ["--"], a);
        } else {
            plim.push("--as=" + s.memory * 1048576);
            argv = plim.concat(["--"], a);
            env = { PATH: "/usr/bin:/bin" };
        }
    }
    var p;
    try {
        p = forkpipe(argv[0], { args: argv.slice(1), env: env, stderr: "pipe", killWait: 500 });
    } catch (e) {
        return { error: "could not start the sandbox: " + e.message };
    }
    sess = conn.sandboxes[conv] = {
        conv: conv, user: user, dir: dir, home: home, p: p, unit: unit, runtime: env.XDG_RUNTIME_DIR || null,
        limits: unit ? "cgroup" : token ? "watch" : "process", notes: notes, next: 1, pending: {}, procs: {}, closed: false,
        diskLimit: limit, started: Date.now(), conn: conn, token: token, macTmp: token ? env.TMPDIR.replace(/\/$/, "") : null
    };
    writeFile(sessionFile(dir), JSON.stringify({ unit: unit, runtime: sess.runtime, pid: p.pid, started: sess.started,
                                                 macTmp: sess.macTmp }));
    p.on("data", function () {
        var line;
        while ((line = this.readLine()) !== undefined) {
            var ev;
            try { ev = JSON.parse(line); } catch (e) { continue; }
            event(sess, ev);
        }
    });
    p.on("close", function () { closed(sess, "the sandbox stopped"); });
    /* the disk limit, and foreground commands whose chat was stopped */
    sess.watch = setInterval(function () {
        if (sess.closed) return;
        var used = sizeAndFiles(home).bytes;
        if (used > limit * 1.1 && used > (sess.diskAtCheck || 0) + 1048576) {
            sess.diskFull = true;
            return kill(sess, "it went over the sandbox's disk limit of " + s.disk + " MB and was stopped");
        }
        sess.diskAtCheck = Math.min(used, limit);
        if (sess.macTmp) {                      /* macOS: memory, summed over the session's processes */
            var kb = 0;
            macTagged(sess.macTmp).forEach(function (x) { kb += x.rss; });
            if (kb > s.memory * 1024) return kill(sess, "the sandbox used more than its memory limit of " + s.memory + " MB and was stopped");
        }
        Object.keys(sess.pending).forEach(function (id) {
            var r = sess.pending[id];
            if (r.alive && !r.alive() && !r.stopping) {
                r.stopping = true;
                send(sess, { op: "kill", id: id, why: "stopped" });
            }
        });
    }, DISK_CHECK_MS);
    return { session: sess };
}

function touchMeta(dir, user, conv) {
    writeFile(dir + "/meta.json", JSON.stringify({ user: user.username, conv: conv, used: Date.now() }));
}

function send(sess, req) {
    if (sess.closed) return false;
    try { sess.p.write(JSON.stringify(req) + "\n"); return true; } catch (e) { return false; }
}

/* stop the whole session (and everything in it) */
function kill(sess, why) {
    if (sess.closed) return;
    sess.killWhy = why;
    if (sess.unit) shell("XDG_RUNTIME_DIR=" + quote(sess.runtime) + " systemctl --user kill --signal=KILL " + quote(sess.unit) + " 2>/dev/null");
    if (sess.macTmp) macKillTagged(sess.macTmp);
    try { sess.p.kill("SIGKILL"); } catch (e) {}
}

function closed(sess, why) {
    if (sess.closed) return;
    sess.closed = true;
    clearInterval(sess.watch);
    if (sess.macTmp) macKillTagged(sess.macTmp);     /* macOS: anything of it still running */
    why = sess.killWhy || why;
    Object.keys(sess.pending).forEach(function (id) {
        finish(sess, id, { code: -1, sig: 9, why: "session", note: why });
    });
    Object.keys(sess.procs).forEach(function (id) {
        var pr = sess.procs[id];
        if (pr.exit === null) { pr.exit = -1; pr.why = why; pr.ended = Date.now(); }
    });
    try {
        var f = sessionFile(sess.dir), info = JSON.parse(readFile(f, true));
        if (info.started === sess.started) rmFile(f);
    } catch (e) {}
    if (sess.conn.sandboxes && sess.conn.sandboxes[sess.conv] === sess) delete sess.conn.sandboxes[sess.conv];
    announce(sess);
}

function event(sess, ev) {
    var id = String(ev.id), r = sess.pending[id], pr = sess.procs[id];
    if (ev.t === "out") {
        if (r) {
            if (r.outLen < OUTPUT_MAX) {
                var d = ev.d;
                if (r.outLen + d.length > OUTPUT_MAX) { d = d.slice(0, OUTPUT_MAX - r.outLen); r.truncated = true; }
                r.out.push(d);
                r.outLen += d.length;
            } else r.truncated = true;
        } else if (pr) {
            pr.out += ev.d;
            pr.total += ev.d.length;
            if (pr.out.length > BG_KEEP) { pr.dropped += pr.out.length - BG_KEEP; pr.out = pr.out.slice(-BG_KEEP); }
        }
    } else if (ev.t === "exit") {
        if (r) finish(sess, id, ev);
        else if (pr) {
            pr.exit = ev.code;
            pr.why = ev.why === "time" ? "its time ran out" : ev.why === "stopped" ? "it was stopped" : ev.why || null;
            pr.ended = Date.now();
            announce(sess);
        }
    } else if (ev.t === "bye") {
        sess.ending = true;
    }
}

function finish(sess, id, ev) {
    var r = sess.pending[id];
    if (!r) return;
    delete sess.pending[id];
    var s = settings(), after = sizeAndFiles(sess.home), files = [];
    Object.keys(after.files).forEach(function (f) {
        if (r.before.files[f] !== after.files[f] && files.length < LISTED_MAX)
            files.push({ path: f, size: +after.files[f].split(":")[0], changed: !!r.before.files[f] });
    });
    var timedOut = ev.why === "time", killed = ev.why === "stopped", diskFull = !!sess.diskFull;
    var memoryKill = !timedOut && !killed && !diskFull && (ev.why === "session" || (ev.sig && ev.sig !== 0));
    var res = { exit: ev.code, signal: ev.sig || null, stdout: r.out.join(""), stderr: "", truncated: !!r.truncated,
                timedOut: timedOut, killed: killed, diskFull: diskFull, memoryKill: memoryKill, files: files,
                ms: Date.now() - r.t0, notes: sess.notes, limits: sess.limits, bytes: after.bytes,
                diskLimit: sess.diskLimit, overAtStart: r.overAtStart };
    res.why = timedOut ? "it reached the time limit of " + r.timeout + " s and was stopped" :
              killed ? "the chat was stopped, and the command with it" :
              diskFull ? "it went over the sandbox's disk limit of " + s.disk + " MB and was stopped" :
              ev.why === "session" ? (ev.note && ev.note !== "the sandbox stopped" ? ev.note :
                  "the sandbox was stopped by the system, most likely for using more than the memory limit of " + s.memory + " MB") :
              memoryKill ? "it was stopped by a signal (" + ev.sig + "), most likely for using more than the memory limit of " +
                           s.memory + " MB" : "";
    audit({ t: new Date().toISOString(), user: sess.user.username, conv: sess.conv, ms: res.ms, exit: res.exit,
            signal: res.signal, timedOut: timedOut, command: String(r.command || "").slice(0, 2000) });
    r.done(res);
}

/* run `command' (bash) in the chat's sandbox, in the foreground.
   opts: {conn, user: {username, authLevel}, conv, command, input: string ($RUN_DIR/input),
          files: {name: content} (more files in $RUN_DIR), timeout: seconds (at most the setting),
          alive: function -> false once the chat stopped}
   done({exit, signal, stdout, truncated, timedOut, killed, diskFull, memoryKill, why, files: [{path,
         size, changed}], bytes, diskLimit, ms, error}) */
function run(opts, done) {
    var user = opts.user, conv = opts.conv, s = settings();
    if (!user || !validConv(conv)) return done({ error: "this chat has no sandbox (no chat id)" });
    var got = session(opts.conn || {}, user, conv);
    if (got.error) return done({ error: got.error });
    var sess = got.session, id = String(sess.next++);
    var timeout = Math.min(s.timeout, clampNum(opts.timeout, 1, s.timeout, s.timeout));
    var before = sizeAndFiles(sess.home);
    touchMeta(sess.dir, user, conv);
    var files = { input: opts.input === undefined ? "" : String(opts.input) };
    Object.keys(opts.files || {}).forEach(function (f) {
        if (/^[A-Za-z0-9_.-]{1,64}$/.test(f) && f !== "cmd.sh") files[f] = String(opts.files[f]);
    });
    sess.pending[id] = { done: done, out: [], outLen: 0, before: before, t0: Date.now(), timeout: timeout,
                         command: opts.command, alive: opts.alive, overAtStart: before.bytes > sess.diskLimit };
    if (!send(sess, { op: "run", id: id, script: String(opts.command || ""), files: files, timeout: timeout }))
        finish(sess, id, { code: -1, sig: 0, why: "session", note: "the sandbox could not be reached" });
}

/* the user's attachments, into ~/uploads of the chat's sandbox.  Written by a command inside the
   sandbox, not by the server into its folder: a command could have made ~/uploads a link, and from
   inside a link can only lead to the sandbox's own files.
   files: [{name, data: base64}] -> done({paths: [path inside, or null]} or {error}) */
function upload(opts, files, done) {
    var used = {}, script = ['mkdir -p "$HOME/uploads" || exit 1'], input = {}, names = [];
    files.forEach(function (f, i) {
        var n = String(f.name || "file").split("/").pop().replace(/[^A-Za-z0-9._ +()-]+/g, "_")
                .replace(/^[.\s]+/, "").slice(-100) || "file";
        var base = n, k = 2;
        while (used[n]) n = base.replace(/(\.[^.]*)?$/, "-" + (k++) + "$1");
        used[n] = true;
        names.push(n);
        input["f" + i] = String(f.data || "");
        script.push('rm -f "$HOME/uploads/"' + quote(n) + ' && base64 -d "$RUN_DIR/f' + i + '" > "$HOME/uploads/"' +
                    quote(n) + ' && echo ok' + i);
    });
    run({ conn: opts.conn, user: opts.user, conv: opts.conv, command: script.join("\n"), files: input, timeout: 60 },
        function (r) {
            if (r.error) return done({ error: r.error });
            var home = homeInside(opts.user.username, opts.conv) + "/uploads/";
            done({ paths: names.map(function (n, i) {
                return new RegExp("^ok" + i + "$", "m").test(r.stdout || "") ? home + n : null;
            }), why: r.why });
        });
}

/* ---- background processes ---- */

/* start `command' in the background, for `seconds' (capped).  -> {id, seconds} or {error} */
function startProcess(opts) {
    var user = opts.user, conv = opts.conv, s = settings();
    if (!user || !validConv(conv)) return { error: "this chat has no sandbox (no chat id)" };
    var got = session(opts.conn || {}, user, conv);
    if (got.error) return got;
    var sess = got.session;
    var running = Object.keys(sess.procs).filter(function (k) { return sess.procs[k].exit === null; });
    if (running.length >= s.bgCount)
        return { error: "this chat already has " + running.length + " background processes running (at most " +
                         s.bgCount + "); stop one first (stop_process)" };
    var seconds = Math.round(clampNum(opts.seconds, 5, s.bgMax, Math.min(600, s.bgMax)));
    var id = "p" + sess.next++;
    touchMeta(sess.dir, user, conv);
    sess.procs[id] = { id: id, command: String(opts.command || ""), started: Date.now(), deadline: Date.now() + seconds * 1000,
                       out: "", total: 0, read: 0, dropped: 0, exit: null, why: null, ended: null };
    if (!send(sess, { op: "run", id: id, script: String(opts.command || ""), files: {}, timeout: seconds })) {
        delete sess.procs[id];
        return { error: "the sandbox could not be reached" };
    }
    audit({ t: new Date().toISOString(), user: user.username, conv: conv, background: id, seconds: seconds,
            command: String(opts.command || "").slice(0, 2000) });
    announce(sess);
    return { id: id, seconds: seconds };
}

function findProc(conn, conv, id) {
    var sess = conn && conn.sandboxes && conn.sandboxes[conv];
    var pr = sess && sess.procs[String(id)];
    return pr ? { sess: sess, proc: pr } : null;
}

/* a process's output since it was last read (wait up to `wait' s for some), and its state */
function processOutput(conn, conv, id, wait, done) {
    var f = findProc(conn, conv, id);
    if (!f) return done({ error: "no background process " + id + " in this chat (list_processes lists them)" });
    var pr = f.proc, until = Date.now() + Math.min(30, Math.max(0, +wait || 0)) * 1000;
    (function check() {
        if (pr.total > pr.read || pr.exit !== null || Date.now() >= until) {
            var start = Math.max(0, pr.read - pr.dropped), text = pr.out.slice(start);
            var skipped = pr.read < pr.dropped ? pr.dropped - pr.read : 0;
            pr.read = pr.total;
            return done({ output: text, skipped: skipped, proc: describeProc(pr) });
        }
        setTimeout(check, 250);
    })();
}

function stopProcess(conn, conv, id) {
    var f = findProc(conn, conv, id);
    if (!f) return { error: "no background process " + id + " in this chat" };
    if (f.proc.exit !== null) return { proc: describeProc(f.proc) };
    send(f.sess, { op: "kill", id: f.proc.id, why: "stopped" });
    return { proc: describeProc(f.proc), stopping: true };
}

function extendProcess(conn, conv, id, seconds) {
    var f = findProc(conn, conv, id), s = settings();
    if (!f) return { error: "no background process " + id + " in this chat" };
    if (f.proc.exit !== null) return { error: "process " + id + " has already ended" };
    var left = Math.round(clampNum(seconds, 5, s.bgMax, 600));
    f.proc.deadline = Date.now() + left * 1000;
    send(f.sess, { op: "extend", id: f.proc.id, seconds: left });
    announce(f.sess);
    return { proc: describeProc(f.proc) };
}

function describeProc(pr) {
    return { id: pr.id, command: pr.command.slice(0, 200), running: pr.exit === null,
             left: pr.exit === null ? Math.max(0, Math.round((pr.deadline - Date.now()) / 1000)) : 0,
             exit: pr.exit, why: pr.why, ran: Math.round(((pr.ended || Date.now()) - pr.started) / 1000) };
}

/* the chat's background processes, newest first */
function processes(conn, conv) {
    var sess = conn && conn.sandboxes && conn.sandboxes[conv];
    if (!sess) return [];
    return Object.keys(sess.procs).map(function (k) { return describeProc(sess.procs[k]); })
        .sort(function (a, b) { return b.id.slice(1) - a.id.slice(1); });
}

/* tell the page what runs in the chat's sandbox */
function announce(sess) {
    try {
        if (sess.conn.send) sess.conn.send({ type: "sandbox_procs", conv: sess.conv,
            list: Object.keys(sess.procs).map(function (k) { return describeProc(sess.procs[k]); }) });
    } catch (e) {}
}

/* the connection is closing: stop its sessions */
function closeAll(conn) {
    Object.keys(conn.sandboxes || {}).forEach(function (conv) { kill(conn.sandboxes[conv], "the page was closed"); });
}

/* ---- files, for the page ---- */

/* the server path of file `rel' in the chat's home, if it is a regular file inside it */
function filePath(username, conv, rel) {
    if (!validConv(conv) || typeof rel !== "string" || !rel || rel.length > 1024) return null;
    var home = chatDir(username, conv) + "/home", real;
    try { real = realPath(home + "/" + rel); } catch (e) { return null; }
    var h;
    try { h = realPath(home); } catch (e) { return null; }
    if (!within(real, h) || real === h) return null;
    var s = lstat(real);
    return s && s.isFile ? real : null;
}

/* a file or folder of a chat's sandbox home, for showing it to the user (rel "" is the home):
   {path, folder, size, count (folder), kind (file: "image", "html", "text" or "other"), real} or null */
var VIEW_MAX = 2 * 1024 * 1024;      /* bytes of a text file the page may show */
var ZIP_MAX = 512 * 1024 * 1024;     /* bytes of a folder offered as a .zip */
function entry(username, conv, rel) {
    if (!validConv(conv) || typeof rel !== "string" || rel.length > 1024) return null;
    var home = chatDir(username, conv) + "/home", h, real;
    try { h = realPath(home); real = realPath(rel ? home + "/" + rel : home); } catch (e) { return null; }
    if (real !== h && !within(real, h)) return null;
    var s = stat(real), out = { path: real === h ? "" : real.slice(h.length + 1), real: real };
    if (!s) return null;
    if (s.isDirectory) {
        var sz = sizeAndFiles(real);
        out.folder = true; out.size = sz.bytes; out.count = Object.keys(sz.files).length;
        return out;
    }
    if (!s.isFile) return null;
    out.size = s.size;
    out.kind = /\.(png|jpe?g|gif|webp)$/i.test(real) ? "image" : "other";
    if (out.kind === "other" && s.size <= VIEW_MAX) {
        var head = s.size ? readFile(real, 0, Math.min(s.size, 8192)) : null, bin = false;
        for (var i = 0; head && i < head.length; i++) if (head[i] === 0) { bin = true; break; }
        if (!bin) out.kind = /\.html?$/i.test(real) ? "html" : "text";
    }
    return out;
}

/* a folder (rel "" for the whole home) as a .zip, or .tar.gz without zip: {data: Buffer, name, type} or
   {error}.  Links are stored as links (zip -y; tar's default), never followed out of the home. */
function archive(username, conv, rel) {
    var e = entry(username, conv, rel);
    if (!e || !e.folder) return { error: "no such folder" };
    if (e.size > ZIP_MAX) return { error: "the folder is over " + (ZIP_MAX >> 20) + " MB" };
    var cd = e.path ? e.real.replace(/\/[^\/]+$/, "") : e.real, leaf = e.real.replace(/^.*\//, ""), name = e.path ? "./" + leaf : ".";
    var base = (e.path ? leaf : "sandbox-" + conv).replace(/[^A-Za-z0-9._-]+/g, "_");
    /* into a file of its own, then read: zip cannot store a link when writing to a pipe */
    var opt = { cd: cd, timeout: 120000 }, tmp = BASE + "/.archive-" + Date.now().toString(36) +
              Math.random().toString(36).slice(2), r, out = null;
    try {
        if (which("zip")) {
            r = exec("zip", opt, "-r", "-y", "-q", tmp + ".zip", name);
            if (r.exitStatus === 0) out = { data: readFile(tmp + ".zip"), name: base + ".zip", type: "application/zip" };
        }
        if (!out) {
            r = exec("tar", opt, "-czf", tmp + ".tar.gz", name);
            if (r.exitStatus === 0) out = { data: readFile(tmp + ".tar.gz"), name: base + ".tar.gz", type: "application/gzip" };
        }
    } finally {
        [".zip", ".tar.gz"].forEach(function (x) { try { if (stat(tmp + x)) rmFile(tmp + x); } catch (e) {} });
    }
    return out || { error: "the archive could not be made" };
}

function zipUrl(conv, rel) {
    return "/apps/chat/sandbox-zip?conv=" + encodeURIComponent(conv) + "&path=" + encodeURIComponent(rel);
}

function fileUrl(conv, rel) {
    return "/apps/chat/sandbox-file?conv=" + encodeURIComponent(conv) + "&path=" + encodeURIComponent(rel);
}

/* the user's sandboxes: [{conv, bytes, used}] */
function list(username) {
    var d = userDir(username), out = [];
    if (!stat(d)) return out;
    readDir(d).forEach(function (conv) {
        if (!validConv(conv)) return;
        var meta = {};
        try { meta = JSON.parse(readFile(d + "/" + conv + "/meta.json", true)); } catch (e) {}
        out.push({ conv: conv, bytes: sizeAndFiles(d + "/" + conv + "/home").bytes, used: meta.used || 0 });
    });
    return out.sort(function (a, b) { return b.used - a.used; });
}

function remove(username, conv) {
    if (!validConv(conv)) return false;
    var d = chatDir(username, conv);
    stopElsewhere(d);
    if (stat(d)) shell("rm -rf " + quote(d));
    return true;
}

/* ---- housekeeping: sandboxes unused for `expire' days, and those of deleted accounts ---- */

function cleanupSoon() {
    var marker = BASE + "/.cleaned", s = stat(marker);
    if (s && Date.now() - +new Date(s.mtime) < CLEANUP_EVERY_MS) return;
    mkdir(BASE);
    touch(marker);
    cleanup();
}

function cleanup() {
    if (!stat(BASE)) return 0;
    var cutoff = Date.now() - settings().expire * 86400000, removed = 0, users = {};
    try {
        var list = require(process.installPath + "/web_server/apps/auth.js").listUsers() || {};
        Object.keys(list).forEach(function (n) { users[userDir(list[n].username || n)] = true; });
    } catch (e) { users = null; }
    readDir(BASE).forEach(function (u) {
        var ud = BASE + "/" + u, st = stat(ud);
        if (!st || !st.isDirectory) return;
        if (users && !users[ud]) { shell("rm -rf " + quote(ud)); removed++; return; }
        readDir(ud).forEach(function (conv) {
            if (!validConv(conv)) return;
            var meta = {};
            try { meta = JSON.parse(readFile(ud + "/" + conv + "/meta.json", true)); } catch (e) {}
            var used = meta.used || (stat(ud + "/" + conv) ? +new Date(stat(ud + "/" + conv).mtime) : 0);
            if (used < cutoff && !stat(sessionFile(ud + "/" + conv))) { shell("rm -rf " + quote(ud + "/" + conv)); removed++; }
        });
    });
    return removed;
}

/* what studio.conf's SANDBOX_PATHS shares, for the administrators' settings: {paths: [{path, rw}], notes} */
function shared() {
    var notes = [];
    return { paths: extraPaths(notes), notes: notes };
}

module.exports = { settings: settings, mayUse: mayUse, probe: probe, run: run, filePath: filePath, shared: shared,
                   startProcess: startProcess, processOutput: processOutput, stopProcess: stopProcess,
                   extendProcess: extendProcess, processes: processes, closeAll: closeAll, upload: upload,
                   fileUrl: fileUrl, zipUrl: zipUrl, entry: entry, archive: archive, list: list, remove: remove, cleanup: cleanup, insideName: insideName,
                   homeInside: homeInside, platform: function () { return PLATFORM; } };
