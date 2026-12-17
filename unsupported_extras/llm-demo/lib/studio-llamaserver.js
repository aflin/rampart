/* Rampart Studio's own chat model: rampart's llama-server (from rampart-langtools:
   <installPath>/modules/llamacpp/llama-server), started and stopped by Rampart Studio, one model
   at a time, on 127.0.0.1:LLM_PORT (studio.conf; default 8190).  Only administrators choose what
   it runs (the Models page, apps/models.js); everyone may chat with it (the chat lists it as a
   model while it is set to run).

   State, in data/llm/:
     config.json   the model and its settings ({name, model, mmproj, draft: {file, kind}, ctx,
                   parallel, extra}) and whether it should run ("running"): studio.sh starts it
                   again with Rampart Studio, and stops it with Rampart Studio (keeping that)
     llama.pid     the server's process
     llama.log     its output (the last start's)

   Outside servers (studio.conf CHAT_URL, and those administrators add in the chat's settings)
   are not managed here. */

rampart.globalize(rampart.utils);
var curl = require("rampart-curl");

var DIR = serverConf.dataRoot + "/llm";
var PORT = parseInt(process.env.RIS_LLM_PORT, 10) || 8190;
var CTX_DEFAULT = 32768;

function binary() {
    var b = process.installPath + "/modules/llamacpp/llama-server";
    return stat(b) ? b : null;
}

function available() {
    return !!binary();
}

function config() {
    try { return JSON.parse(readFile(DIR + "/config.json", true)); } catch (e) { return null; }
}

function saveConfig(c) {
    mkdir(DIR);
    writeFile(DIR + "/config.json.tmp", JSON.stringify(c, null, 2));
    rename(DIR + "/config.json.tmp", DIR + "/config.json");
}

function quote(s) {
    return "'" + String(s).replace(/'/g, "'\\''") + "'";
}

/* the running server's pid, or 0 (a pid file left by a server that is gone, or whose pid now
   belongs to something else, does not count) */
function pid() {
    var p = 0;
    try { p = parseInt(readFile(DIR + "/llama.pid", true), 10); } catch (e) {}
    if (!(p > 1)) return 0;
    var r = shell("ps -o command= -p " + p + " 2>/dev/null");
    return r.exitStatus === 0 && /llama-server/.test(r.stdout) ? p : 0;
}

/* c: {model, ctx (per chat; 0 = the model's own), parallel, ngl ("all", "auto" or a number of
   layers on the GPU), cpuMoe ("none", "all" or the first N layers' expert weights in RAM), kv
   (the KV cache's type: f16, q8_0, q4_0), mmproj, draft, extra}.  -c is the KV pool of all the
   chats (llama-server divides it among them), so ctx x parallel: each gets the full context. */
function args(c) {
    var par = c.parallel || 1, ctx = c.ctx === 0 ? 0 : (c.ctx || CTX_DEFAULT);
    var ngl = c.ngl === "auto" ? "auto" : (c.ngl === undefined || c.ngl === null || c.ngl === "all") ? "999" : String(c.ngl);
    var a = ["-m", c.model, "--host", "127.0.0.1", "--port", String(PORT),
             "-c", String(ctx * par), "-np", String(par),
             "-ngl", ngl, "-fa", "on", "--jinja", "--alias", c.name || "local"];
    if (c.cpuMoe === "all") a.push("--cpu-moe");
    else if (c.cpuMoe && c.cpuMoe !== "none") a.push("--n-cpu-moe", String(c.cpuMoe));
    if (c.kv && c.kv !== "f16") a.push("-ctk", c.kv, "-ctv", c.kv);
    if (c.mmproj) a.push("--mmproj", c.mmproj);
    if (c.draft && c.draft.file)
        a.push("-md", c.draft.file, "--spec-type", "draft-" + c.draft.kind, "-ngld", "999");
    String(c.extra || "").split(/\s+/).forEach(function (x) { if (x) a.push(x); });
    return a;
}

/* run argv in the background, in dir, its output to dir/log: every other file the server has
   open (its listening sockets, its pipes) closed first, so it holds none of them, and the
   program in place of that shell, so the pid returned is its own; nothing is left holding
   shell()'s pipe, so this returns at once.  -> pid, or 0 */
function launch(dir, argv, log) {
    var inner = "exec 0</dev/null >" + quote(log) + " 2>&1; for f in /dev/fd/*; do n=${f##*/}; " +
                "case $n in 0|1|2) ;; *) eval \"exec $n>&-\" 2>/dev/null ;; esac; done; exec " +
                argv.map(quote).join(" ");
    var r = shell("cd " + quote(dir) + " && { ( " + inner + " ) & echo $!; }");
    var p = parseInt(r.stdout, 10);
    return p > 1 ? p : 0;
}

/* start it with config c (saved, as running), stopping what runs now.  -> {ok} or {error} */
function start(c) {
    var bin = binary();
    if (!bin) return { error: "rampart's llama-server is not installed (rampart-langtools)" };
    if (!c || !c.model || !stat(c.model)) return { error: "no such model file: " + (c && c.model) };
    if (c.mmproj && !stat(c.mmproj)) return { error: "no such projector file: " + c.mmproj };
    if (c.draft && c.draft.file && !stat(c.draft.file)) return { error: "no such draft file: " + c.draft.file };
    if (c.draft && !/^[a-z0-9]+$/.test(c.draft.kind || "")) return { error: "unknown draft kind" };
    stop({ keep: true });
    mkdir(DIR);
    c.running = true;
    c.started = Date.now();
    saveConfig(c);
    var p = launch(DIR, [bin].concat(args(c)), "llama.log");
    if (!p) return { error: "could not start llama-server" };
    writeFile(DIR + "/llama.pid", String(p));
    return { ok: true, pid: p };
}

/* stop it; opts.keep: leave config.running as it is (studio.sh stop: it starts again with Studio) */
function stop(opts) {
    var p = pid();
    if (p) {
        shell("kill " + p + " 2>/dev/null");
        for (var i = 0; i < 50 && pid(); i++) sleep(0.1);
        if (pid()) shell("kill -9 " + p + " 2>/dev/null");
    }
    if (stat(DIR + "/llama.pid")) rmFile(DIR + "/llama.pid");
    if (!(opts && opts.keep)) {
        var c = config();
        if (c && c.running) { c.running = false; saveConfig(c); }
    }
    return { ok: true };
}

/* studio.sh start: run it again if it was running when Rampart Studio stopped */
function autostart() {
    var c = config();
    if (!c || !c.running || pid()) return { ok: true, skipped: true };
    return start(c);
}

function logTail(n) {
    try {
        var l = readFile(DIR + "/llama.log", true).split("\n");
        return l.slice(-(n || 40)).join("\n");
    } catch (e) { return ""; }
}

function get(path, timeout) {
    try {
        var r = curl.fetch("http://127.0.0.1:" + PORT + path, { "max-time": timeout || 2, "connect-timeout": 1 });
        return r;
    } catch (e) { return null; }
}

/* {available, port, running (process), state: "stopped"|"loading"|"ready"|"failed", config,
    props (when ready: ctx, slots, vision...), log (when failed)} */
function status() {
    var c = config(), p = pid(), out = { available: available(), port: PORT, pid: p, config: c, running: !!p };
    if (!p) {
        out.state = c && c.running ? "failed" : "stopped";
        if (out.state === "failed") out.log = logTail(30);
        return out;
    }
    var h = get("/health");
    if (!h || h.status === 503 || !h.status) { out.state = "loading"; return out; }
    if (h.status !== 200) { out.state = "loading"; return out; }
    out.state = "ready";
    var pr = get("/props");
    try {
        var j = JSON.parse(pr.text);
        out.props = { ctx: j.default_generation_settings && j.default_generation_settings.n_ctx,
                      slots: j.total_slots, vision: !!(j.modalities && j.modalities.vision),
                      model: j.model_alias || j.model_path };
    } catch (e) {}
    return out;
}

/* the GPU/memory devices llama-server sees: [{id, name, total, free}] (MiB); cached a little */
var devCache = null, devAt = 0;
function devices() {
    if (devCache && Date.now() - devAt < 15000) return devCache;
    var bin = binary(), out = [];
    if (bin) {
        var r = shell(quote(bin) + " --list-devices 2>&1");
        r.stdout.split("\n").forEach(function (l) {
            var m = /^\s*(\S+):\s+(.*?)\s+\((\d+) MiB, (\d+) MiB free\)/.exec(l);
            if (m && +m[3] > 0) out.push({ id: m[1], name: m[2], total: +m[3], free: +m[4] });
        });
    }
    devCache = out; devAt = Date.now();
    return out;
}

/* the machine's memory, for the Models page's estimate (it computes what fits):
   {kind: "unified" (the GPU uses the system's memory: Apple silicon, NVIDIA GB10/Grace, Jetson) |
          "discrete" (a graphics card's own memory) | "cpu" (no GPU), gpu: [{id, name, total}],
    ram: {total, available}, reserve (left for the system: unified Linux), engine: {gpu, ram}
    (Studio's image engine, which stays loaded), llm: {gpu, ram} (the chat model running now,
    whose memory a new one takes over)}, all in bytes */
var MiB = 1048576;
function procMem(pid, gpuByPid) {
    if (!pid) return { gpu: 0, ram: 0 };
    var r = shell("ps -o rss= -p " + pid + " 2>/dev/null"), rss = (parseInt(r.stdout, 10) || 0) * 1024;
    return { gpu: gpuByPid[pid] || 0, ram: rss };
}
function memory() {
    var mac = /darwin/i.test(shell("uname -s").stdout), out = { kind: "cpu", gpu: [], ram: { total: 0, available: 0 }, reserve: 0 };
    var devs = devices(), gpuByPid = {};
    if (mac) {
        out.ram.total = parseInt(shell("sysctl -n hw.memsize").stdout, 10) || 0;
        var vm = shell("vm_stat").stdout, page = parseInt((/page size of (\d+)/.exec(vm) || [])[1], 10) || 16384;
        var free = 0;
        ["Pages free", "Pages inactive", "Pages speculative", "Pages purgeable"].forEach(function (k) {
            var m = new RegExp(k + ":\\s+(\\d+)").exec(vm); if (m) free += +m[1] * page; });
        out.ram.available = free;
        out.gpu = devs.filter(function (d) { return /^MTL/.test(d.id); }).map(function (d) { return { id: d.id, name: d.name, total: d.total * MiB }; });
        if (out.gpu.length) out.kind = "unified";
    } else {
        var mi = shell("cat /proc/meminfo").stdout;          /* (/proc files have no size: readFile reads none) */
        out.ram.total = (parseInt((/MemTotal:\s+(\d+)/.exec(mi) || [])[1], 10) || 0) * 1024;
        out.ram.available = (parseInt((/MemAvailable:\s+(\d+)/.exec(mi) || [])[1], 10) || 0) * 1024;
        out.gpu = devs.filter(function (d) { return /^(CUDA|ROCm|Vulkan|SYCL)/.test(d.id); })
                      .map(function (d) { return { id: d.id, name: d.name, total: d.total * MiB }; });
        if (out.gpu.length) {
            /* unified when the GPU reports no memory of its own (GB10), or as much as the system has */
            var smi = shell("nvidia-smi --query-gpu=memory.total --format=csv,noheader,nounits 2>/dev/null").stdout;
            var na = /N\/A/.test(smi);
            out.kind = na || out.gpu[0].total >= 0.9 * out.ram.total ? "unified" : "discrete";
            shell("nvidia-smi --query-compute-apps=pid,used_memory --format=csv,noheader,nounits 2>/dev/null").stdout
                .split("\n").forEach(function (l) {
                    var m = /^\s*(\d+),\s*(\d+)/.exec(l);
                    if (m) gpuByPid[m[1]] = (gpuByPid[m[1]] || 0) + +m[2] * MiB;
                });
        }
        if (out.kind !== "discrete") out.reserve = Math.max(8 * 1073741824, out.ram.total * 0.1);
    }
    var enginePid = 0;
    try { enginePid = parseInt(readFile(process.scriptPath + "/../engine/engine.pid", true), 10) || 0; } catch (e) {}
    out.engine = procMem(enginePid, gpuByPid);
    out.llm = procMem(pid(), gpuByPid);
    return out;
}

/* the chat's model entry for it while it is set to run, else null */
function chatEntry(sysPrompt) {
    var c = config();
    if (!c || !c.running || !available()) return null;
    return { label: c.name || "Local model", engine: "llamaCpp", server: "127.0.0.1", port: PORT,
             model: "", sysPrompt: sysPrompt, thinking: true, efforts: ["low", "medium", "xhigh"],
             params: { temperature: 0.6, max_tokens: 32768 }, studio: true };
}

module.exports = { memory: memory, launch: launch, available: available, binary: binary, config: config, start: start, stop: stop,
                   autostart: autostart, status: status, devices: devices, chatEntry: chatEntry,
                   logTail: logTail, PORT: PORT, CTX_DEFAULT: CTX_DEFAULT, DIR: DIR };
