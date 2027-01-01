/* chromeview-exit-test.js
 *
 * The browser that rampart-chromeview launches must not outlive rampart, and
 * its temporary profile must not be left behind, however rampart ends.
 *
 * Each case runs this script again as a separate rampart, which launches a
 * browser, records its pid and profile, and then ends in one particular way.
 *
 * Set CHROME_PATH to use a browser that is not in one of the usual places.
 */
rampart.globalize(rampart.utils);

var isWindows = /^(?:[^;]*; *)?Windows/i.test(rampart.buildPlatform);
var chromeview = require("rampart-chromeview");

/* ---- the separate rampart ---- */

function child() {
    var how = process.argv[3], infoFile = process.argv[4], own = process.argv[5];
    var opts = {headless: true, executablePath: process.env.CHROME_PATH};

    /* a caught failure must not keep this process running */
    if (how === "refused") {
        try { chromeview.connect({browserWSEndpoint: "ws://127.0.0.1:1/x"}); }
        catch (e) { printf("caught"); }
        return;
    }
    /* infoFile is a profile here */
    if (how === "reuse") {
        opts.userDataDir = infoFile;
        chromeview.launch(opts).close();
        var b1 = chromeview.launch(opts);
        b1.newPage().goto("data:text/html,x");
        /* still open: the second launch gets the same browser */
        var b2 = chromeview.launch(opts);
        printf("%s", b1.wsEndpoint() === b2.wsEndpoint() ? "same" : "different");
        b2.disconnect();
        b1.close();
        process.exit(0);
    }
    if (own) opts.userDataDir = own;
    /* a program that is not a browser: it exits without opening a port */
    if (how === "badexe") opts.executablePath = process.installPathExec;

    var b;
    try { b = chromeview.launch(opts); }
    catch (e) {
        fprintf(infoFile + ".tmp", "%J", {error: String(e.message || e)});
        rename(infoFile + ".tmp", infoFile);
        process.exit(1);
    }
    b.newPage().goto("data:text/html,<title>x</title>");
    fprintf(infoFile + ".tmp", "%J", {pid: b.process().pid, dir: b._proc.userDataDir});
    rename(infoFile + ".tmp", infoFile);

    /* time for the parent to see the browser running */
    while (!stat(infoFile + ".go")) sleep(0.05);

    if (how === "close") { b.close(); process.exit(0); }
    if (how === "exit")  process.exit(0);
    if (how === "throw") throw new Error("uncaught on purpose");
    /* otherwise the parent ends this process */
    while (true) sleep(1);
}

/* ---- the tests ---- */

var tmp  = realPath("/tmp");
var work = tmp + "/chromeview-exit-test-" + process.getpid();
var ncase = 0, nfail = 0;
var testFeature = new (require("./test-feature.js"))({
    prefix: "chromeview exit",
    onFail: function() { nfail++; }
});

/* fn returns what is wrong, or nothing */
function check(name, fn) {
    testFeature(name, function() {
        var err = fn();
        if (err) throw new Error(err);
    });
}

function waitFor(secs, fn) {
    for (var end = Date.now() + secs * 1000; Date.now() < end; sleep(0.05))
        if (fn()) return true;
    return !!fn();
}

function readInfo(file) {
    return stat(file) ? JSON.parse(readFile(file, true)) : null;
}

/* start a separate rampart; returns {pid, info, infoFile} */
function start(how, own) {
    var infoFile = work + "/info" + (++ncase);
    var args = [process.script, "--child", how, infoFile];
    if (own) args.push(own);
    var r = exec(process.installPathExec, {background: true, args: args});
    waitFor(40, function() { return stat(infoFile); });
    return {pid: r.pid, info: readInfo(infoFile), infoFile: infoFile};
}

/* how many processes name this profile: chrome and its helpers */
function users(dir) {
    var r;
    if (isWindows)
        r = exec("powershell.exe", "-NoProfile", "-Command",
                 "Get-CimInstance Win32_Process | ForEach-Object { $_.CommandLine }");
    else
        r = exec("ps", "-axww", "-o", "args=");
    return r.stdout.split("\n").filter(function(l) {
        return l.replace(/\\/g, "/").indexOf(dir) >= 0;
    }).length;
}

/* Run one case.  Returns what is wrong, or nothing. */
function run(how, signal, own) {
    var c = start(how, own), info = c.info;
    if (!info)      { kill(c.pid, 9); return "the browser did not start in 40 seconds"; }
    if (info.error) return "launch failed: " + info.error;
    if (!kill(info.pid, 0)) return "the browser was not running to begin with";
    if (!stat(info.dir))    return "the profile did not exist to begin with";
    if (!users(info.dir))   return "cannot find the browser in the process list";

    touch(c.infoFile + ".go");
    if (signal) kill(c.pid, signal);

    if (!waitFor(15, function() { return !kill(c.pid, 0); })) {
        kill(c.pid, 9);
        return "rampart did not end";
    }
    if (!waitFor(15, function() { return !kill(info.pid, 0); })) {
        kill(info.pid, 9);
        return "the browser was left running";
    }
    if (!waitFor(15, function() { return !users(info.dir); }))
        return users(info.dir) + " helper processes of the browser were left running";
    if (own) return stat(own + "/Default") ? null : "the caller's own profile was removed";

    /* Windows: a killed rampart's profile goes at the next launch */
    if (isWindows && signal === 9) {
        var e = run("close");
        if (e) return "next launch: " + e;
    }
    if (!waitFor(10, function() { return !stat(info.dir); }))
        return "the temporary profile was left: " + info.dir;
}

function profilesOf(pid) {
    return readDir(tmp).filter(function(n) { return n.indexOf("rampart-chromeview-" + pid + "-") === 0; });
}

function tests() {
    mkdir(work);

    /* skip where there is no browser */
    var probe = start("close");
    if (probe.info && probe.info.error && /no chrome/.test(probe.info.error)) {
        testFeature.skip("all", "no chrome/chromium found");
    } else {
        if (probe.info && !probe.info.error) touch(probe.infoFile + ".go");

        check("browser.close()", function() { return run("close"); });
        check("process.exit() without close()", function() { return run("exit"); });
        check("uncaught error", function() { return run("throw"); });
        check("SIGTERM", function() { return run("wait", 15); });
        check("SIGKILL", function() { return run("wait", 9); });

        mkdir(work + "/own");
        check("SIGKILL, caller's own profile is kept", function() { return run("wait", 9, work + "/own"); });

        check("failed launch removes its profile", function() {
            var bad = start("badexe"), left;
            waitFor(10, function() { return !(left = profilesOf(bad.pid)).length; });
            kill(bad.pid, 9);
            if (!bad.info || !bad.info.error) return "the launch did not fail";
            if (left.length) return "left: " + left.join(" ");
        });

        function sub(how, arg) {
            return exec(process.installPathExec, process.script, "--child", how, arg, {timeout: 30000});
        }

        check("caught connection failure lets the script end", function() {
            var start = Date.now(), r = sub("refused", "-");
            if (r.stdout !== "caught") return "no error was thrown: " + r.stdout + r.stderr;
            if (r.timedOut) return "the script kept running";
            if (Date.now() - start > 10000) return "a refused connection took over 10 seconds to report";
        });

        check("same userDataDir again, after close and while open", function() {
            mkdir(work + "/reuse");
            var r = sub("reuse", work + "/reuse");
            if (r.stdout !== "same") return "got: " + r.stdout + r.stderr;
        });
    }

    /* the last browsers may still be writing in `work' */
    waitFor(10, function() { return !users(work); });
    waitFor(10, function() {
        try {
            if (isWindows) exec("cmd.exe", "/d", "/c", "rmdir", "/s", "/q", work.replace(/\//g, "\\"));
            else exec("rm", "-rf", work);
        } catch (e) {}
        return !stat(work);
    });
    process.exit(nfail ? 1 : 0);
}

if (process.argv[2] === "--child") child();
else tests();
