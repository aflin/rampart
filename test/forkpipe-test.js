/* Test for rampart.utils.forkpipe */
rampart.globalize(rampart.utils);

var testFeature = new (require('./test-feature.js'))({ prefix: "forkpipe" });
var must = testFeature.must, mustEq = testFeature.mustEq;

var linux = !!stat("/proc/self/fd");
/* native Windows: no catchable SIGTERM (kill() ends a program at once, so
   close() never needs to escalate), no /etc/passwd, and the shell is
   Git for Windows' sh, which sets HOME itself when it is missing */
var nativeWin = /^(?:[^;]*; *)?Windows/.test(rampart.buildPlatform);

/* every test here runs sh, cat or sleep */
if (testFeature.unixTools() === null) {
    testFeature.skip("all tests", "no sh, cat and sleep on PATH");
    process.exit(0);
}

function sh(script, opts) {
    return rampart.utils.forkpipe("/bin/sh", opts || {}, "-c", script);
}

/* a string of n bytes that is not just one repeated character */
function pattern(n) {
    var unit = "0123456789abcdefghijklmnopqrstuvwxyz,", s = unit;
    while (s.length < n) s += s;
    return s.substring(0, n);
}

/* the message thrown by fn, or "" */
function thrown(fn) {
    try { fn(); } catch (e) { return e.message; }
    return "";
}

testFeature("a line out and the same line back", function () {
    var p = rampart.utils.forkpipe("cat");
    must(p.pid > 0, "pid");
    mustEq(p.write("hello\n"), 6, "bytes accepted");
    mustEq(p.readLine(5000), "hello", "line");
    mustEq(p.readLine(), undefined, "no more lines");
    p.close();
});

testFeature("CR stripped, unterminated last line returned, then undefined", function () {
    var p = sh("printf 'a\\r\\nb'");
    mustEq(p.readLine(5000), "a", "first");
    mustEq(p.readLine(5000), "b", "last");
    mustEq(p.readLine(5000), undefined, "end");
});

testFeature("readLine with a timeout waits that long and no longer", function () {
    var p = sh("sleep 5");
    var t = performance.now();
    mustEq(p.readLine(300), undefined, "nothing");
    var ms = performance.now() - t;
    must(ms >= 290 && ms < 2000, "waited " + ms);
    p.close();
});

testFeature("a 5 MB line goes through whole", function () {
    var big = pattern(5000000);
    var p = rampart.utils.forkpipe("cat");
    p.write(big + "\n");
    var back = p.readLine(20000);
    mustEq(back && back.length, 5000000, "length");
    must(back === big, "content");
    p.close();
});

testFeature("write to a slow reader returns at once and loses nothing", function () {
    var p = sh("sleep 1; wc -c");
    var t = performance.now();
    p.write(pattern(3000000));
    must(performance.now() - t < 500, "write blocked");
    p.closeStdin();
    mustEq(parseInt(p.readLine(20000), 10), 3000000, "bytes received");
});

testFeature("more than maxPending unsent input throws", function () {
    var p = sh("sleep 5", { maxPending: 1000 });
    must(/maxPending/.test(thrown(function () { p.write(pattern(2000)); })), "no throw");
    p.close();
});

testFeature("stderr is separate from stdout", function () {
    var p = sh("echo out; echo err 1>&2");
    mustEq(p.readLine(5000), "out", "stdout");
    mustEq(p.readLine(5000), undefined, "stdout end");
    mustEq(bufferToString(p.readErr()), "err\n", "stderr");
});

testFeature("heavy stderr does not stall; the last 64 KB are kept", function () {
    var p = sh("head -c 3000000 /dev/zero | tr '\\0' x 1>&2; printf END 1>&2; echo done");
    mustEq(p.readLine(20000), "done", "stdout");
    while (p.readLine(5000) !== undefined);
    var err = bufferToString(p.readErr());
    mustEq(err.length, 65536, "kept");
    mustEq(err.substring(err.length - 4), "xEND", "the latest");
});

testFeature("arguments, args option, env, appendEnv and cd", function () {
    var p = rampart.utils.forkpipe("printf", { args: ["c d", 5] }, "%s|%s|%s|", "a b");
    mustEq(p.readLine(5000), "a b|c d|5|", "arguments");
    p = sh("echo \"$FP_A:$HOME\"; pwd", { env: { FP_A: "1" }, cd: "/" });
    if (nativeWin) must(/^1:/.test(p.readLine(5000)), "only the given environment");
    else mustEq(p.readLine(5000), "1:", "only the given environment");
    /* (the root of the current drive, "/c" to Git for Windows' sh) */
    if (nativeWin) must(/^\/[a-z]?$/i.test(p.readLine(5000)), "cd");
    else mustEq(p.readLine(5000), "/", "cd");
    p = sh("echo \"$FP_A:$HOME\"", { env: { FP_A: "2" }, appendEnv: true });
    if (nativeWin && process.env.HOME === undefined)  /* as above: sh sets it itself */
        must(/^2:/.test(p.readLine(5000)), "appended");
    else if (nativeWin)  /* Git for Windows' sh shows C:\x as /c/x */
        mustEq(p.readLine(5000), "2:" + String(process.env.HOME).replace(/\\/g, "/")
               .replace(/^([a-z]):/i, function (m, d) { return "/" + d.toLowerCase(); }), "appended");
    else
        mustEq(p.readLine(5000), "2:" + process.env.HOME, "appended");
});

testFeature("a program that cannot be started throws with the reason", function () {
    must(/could not run \/no\/such\/program: No such file/.test(
             thrown(function () { rampart.utils.forkpipe("/no/such/program"); })), "missing");
    must(/could not change directory.*No such file/.test(
             thrown(function () { sh("true", { cd: "/no/such/dir" }); })), "bad cd");
    must(/could not run \/etc\/hostname: Permission denied|could not run .*: Permission denied/.test(
             thrown(function () { rampart.utils.forkpipe(nativeWin ? process.scriptPath + "/forkpipe-test.js" : "/etc/passwd"); })), "not executable");
});

if (linux)
    testFeature("the program gets descriptors 0, 1 and 2 only", function () {
        var f = fopen("/etc/passwd", "r");
        var other = rampart.utils.forkpipe("cat");
        /* the 3 is ls reading the directory itself */
        var p = rampart.utils.forkpipe("ls", "/proc/self/fd"), got = [], line;
        while ((line = p.readLine(5000)) !== undefined) got.push(line);
        mustEq(got.join(" "), "0 1 2 3", "descriptors");
        other.close();
        fclose(f);
    });
else
    testFeature.skip("the program gets descriptors 0, 1 and 2 only", "needs /proc");

testFeature("write after the program has exited throws", function () {
    var p = sh("exit 0");
    mustEq(p.readLine(5000), undefined, "ended");
    must(/closed/.test(thrown(function () { p.write("x"); })), "no throw");
    mustEq(p.kill(), false, "nothing to kill");
    mustEq(p.read().length, 0, "read is still there");
});

testFeature("works in a thread; a handle from another thread is refused", function () {
    var mine = rampart.utils.forkpipe("cat");
    var thr = new rampart.thread();
    thr.exec(function (handle) {
        var out = {};
        var p = rampart.utils.forkpipe("echo", "from a thread");
        out.line = p.readLine(5000);
        try { handle.write("x\n"); out.refused = "no"; }
        catch (e) { out.refused = e.message; }
        rampart.thread.put("forkpipe_test", out);
    }, mine);
    var out = rampart.thread.waitfor("forkpipe_test", 10000);
    mustEq(out && out.line, "from a thread", "own handle");
    must(/can only be used by the thread/.test(out.refused), "refused: " + out.refused);
    mine.write("still mine\n");
    mustEq(mine.readLine(5000), "still mine", "owner unaffected");
    mine.close();
    thr.close();
});

/* ---- events, from the event loop ---- */

var seen = {};

var a = sh("echo one; echo two 1>&2; sleep 0.2; echo three; exit 7");
a.on("data", function () {
    var line;
    while ((line = this.readLine()) !== undefined) (seen.lines = seen.lines || []).push(line);
});
a.on("stderr", function () { seen.err = (seen.err || "") + bufferToString(this.readErr()); });
a.on("close", function (status, signal) {
    seen.closes = (seen.closes || 0) + 1;
    seen.status = status;
    seen.signal = signal;
});

var b = sh("trap '' TERM; echo ready; while :; do sleep 0.05; done", { killWait: 300 });
b.on("data", function () {
    if (this.readLine() === undefined) return;
    var t = performance.now();
    this.close();
    seen.closeCallMs = performance.now() - t;
    seen.closedAt = performance.now();
});
b.on("close", function (status, signal) {
    seen.bStatus = status;
    seen.bSignal = signal;
    seen.bMs = performance.now() - seen.closedAt;
});

/* rampart-sql has children reaped automatically; the status must survive */
var haveSql = false;
try { require("rampart-sql"); haveSql = true; } catch (e) {}
var c = sh("exit 3");
c.on("close", function (status) { seen.cStatus = status; });

/* A listener that throws: rampart reports it on stderr and carries on.  Run
   in a child, so that the report is checked and stays off the terminal. */
var d = exec(process.argv[0], "-c",
    'var d = rampart.utils.forkpipe("/bin/sh", {}, "-c", "echo x");' +
    'd.on("data", function () { this.read(); throw new Error("expected: thrown by the forkpipe test"); });' +
    'd.on("close", function () { rampart.utils.printf("closed\\n"); });',
    { timeout: 20000 });

setTimeout(function () {
    testFeature("data, stderr and close events", function () {
        mustEq((seen.lines || []).join(","), "one,three", "stdout lines");
        mustEq(seen.err, "two\n", "stderr");
        mustEq(seen.closes, 1, "close fired once");
        mustEq(seen.status, 7, "exit status");
        mustEq(seen.signal, 0, "no signal");
    });
    testFeature("close() returns at once and forces a program that ignores it", function () {
        must(seen.closeCallMs < 100, "close() took " + seen.closeCallMs);
        mustEq(seen.bStatus, -1, "no exit status");
        if (nativeWin) {
            /* ended by the SIGTERM itself, at once */
            mustEq(seen.bSignal, 15, "SIGTERM");
            must(seen.bMs < 1500, "after " + seen.bMs + " ms");
        } else {
            mustEq(seen.bSignal, 9, "SIGKILL");
            must(seen.bMs >= 280 && seen.bMs < 1500, "after " + seen.bMs + " ms");
        }
    });
    testFeature("exit status is kept with rampart-sql loaded" + (haveSql ? "" : " (no sql)"), function () {
        mustEq(seen.cStatus, 3, "status");
    });
    testFeature("a listener that throws does not stop the rest", function () {
        must(d.stderr.indexOf("Error in forkpipe 'data' callback: Error: expected: thrown by the forkpipe test") >= 0,
             "the error is reported: " + d.stderr);
        mustEq(d.stdout, "closed\n", "close still fired");
    });
    /* left running: rampart's exit must stop it */
    var left = sh("sleep 600");
    printf("forkpipe-test leaving pid %d\n", left.pid);
    testFeature.exit();
}, 2000);
