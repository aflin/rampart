/* crypto.passwd and crypto.passwdCheck from many threads at once.  The
   expected lines are made beforehand, one at a time.  The threads run in a
   child process, so that a crash is reported as a failure. */
rampart.globalize(rampart.utils);

var crypto = require("rampart-crypto");
var testFeature = new (require('./test-feature.js'))({ prefix: "passwd threads" });
var must = testFeature.must, mustEq = testFeature.mustEq;

var N = 16, MS = 2000;
var MODES = ["sha512", "sha256", "md5", "apr1", "aixmd5"];

/* the same salt and password must always give the same line */
function hammer(a) {
    var crypto = require("rampart-crypto");
    var end = performance.now() + a.ms, r = { n: 0, wrongHash: 0, refused: 0, accepted: 0 };
    while (performance.now() < end) {
        var salt = a.expect.line.split("$").slice(-2)[0];
        if (crypto.passwd(a.password, salt, a.mode).line !== a.expect.line) r.wrongHash++;
        if (!crypto.passwdCheck(a.expect.line, a.password)) r.refused++;
        if (crypto.passwdCheck(a.expect.line, a.password + "x")) r.accepted++;
        r.n++;
    }
    rampart.thread.put("done" + a.i, r);
}

if (process.argv[2] === "child") {
    var work = [], i;
    for (i = 0; i < N; i++) {
        var mode = MODES[i % MODES.length], password = "password number " + i;
        work.push({ i: i, ms: MS, mode: mode, password: password,
                    expect: crypto.passwd(password, "salt" + i + "abcd", mode) });
    }
    var threads = work.map(function (a) { var t = new rampart.thread(); t.exec(hammer, a); return t; });
    var total = { n: 0, wrongHash: 0, refused: 0, accepted: 0 };
    work.forEach(function (a) {
        while (rampart.thread.get("done" + a.i) === undefined) sleep(0.02);
        var r = rampart.thread.get("done" + a.i);
        for (var k in total) total[k] += r[k];
    });
    printf("RESULT %J\n", total);
    threads.forEach(function (t) { t.close(); });
    process.exit(0);
}

testFeature("16 threads hashing at once: no crash, no wrong result", function () {
    for (var i = 0; i < 3; i++) {
        var r = exec(process.argv[0], process.argv[1], "child", { timeout: 60000 });
        var m = String(r.stdout).match(/RESULT (.*)/);
        must(!r.timedOut && m && r.exitStatus === 0, "the child died, exit status " + r.exitStatus);
        var res = JSON.parse(m[1]);
        must(res.n > 100, "work was done");
        mustEq(res.wrongHash, 0, "wrong hashes");
        mustEq(res.refused, 0, "right passwords refused");
        mustEq(res.accepted, 0, "wrong passwords accepted");
    }
});

testFeature.exit();
