/* Test for rampart-lmdb with several threads sharing one environment.

   Each scenario runs in its own rampart process, so that a crash is
   reported as a failure instead of ending the test. */
rampart.globalize(rampart.utils);

var testFeature = new (require('./test-feature.js'))({ prefix: "lmdb threads" });
var mustEq = testFeature.mustEq, must = testFeature.must;

var dir = "/tmp/rp-lmdb-thread-test-" + process.getpid();

/* ---- the scenarios, run in a child process ---- */

function scenario(name, path) {
    var Lmdb = require("rampart-lmdb");

    function done(result) {
        printf("RESULT %J\n", result);
    }

    function run(workers) {
        var left = workers.length, total = { bad: 0, errors: 0, first: "" };
        workers.forEach(function (w) {
            new rampart.thread().exec(w.fn, w.arg, function (r, err) {
                if (err) { total.errors++; total.first = total.first || String(err.message || err); }
                else {
                    total.bad += r.bad;
                    total.errors += r.errors;
                    total.first = total.first || r.first;
                }
                if (!--left) done(total);
            });
        });
    }

    function reader(arg) {
        var Lmdb = require("rampart-lmdb");
        var db = new Lmdb.init(arg.path, true, arg.opts);
        var dbi = arg.handle ? db.openDb("data", true) : "data";
        var r = { bad: 0, errors: 0, first: "" };
        var end = performance.now() + arg.ms;
        while (performance.now() < end) {
            try {
                if (String(db.get(dbi, "fixed")) !== "still here") r.bad++;
            } catch (e) { r.errors++; r.first = r.first || e.message; }
        }
        return r;
    }

    /* fills a small map over and over, so it has to grow */
    function grower(arg) {
        var Lmdb = require("rampart-lmdb");
        var db = new Lmdb.init(arg.path, true, arg.opts);
        var r = { bad: 0, errors: 0, first: "" };
        var big = new Array(50000).join("x");
        for (var i = 0; i < arg.puts; i++) {
            try { db.put("data", arg.tag + i, big); }
            catch (e) { r.errors++; r.first = r.first || e.message; }
        }
        for (i = 0; i < arg.puts; i++)
            if (String(db.get("data", arg.tag + i) || "").length !== big.length) r.bad++;
        return r;
    }

    function dropper(arg) {
        var Lmdb = require("rampart-lmdb");
        var db = new Lmdb.init(arg.path, true, arg.opts);
        var r = { bad: 0, errors: 0, first: "" };
        for (var i = 0; i < arg.times; i++) {
            try {
                db.put("scratch", "k", "v");
                db.drop("scratch");
            } catch (e) { r.errors++; r.first = r.first || e.message; }
        }
        return r;
    }

    /* map sizes are in MB */
    var opts = { growOnPut: true, mapSize: 1, conversion: "string" };
    var db = new Lmdb.init(path, true, opts);
    db.put("data", "fixed", "still here");

    var rd = function (handle) { return { fn: reader, arg: { path: path, opts: opts, ms: 4000, handle: handle } }; };

    if (name === "grow")
        run([rd(false), rd(false), rd(true), rd(true),
             { fn: grower, arg: { path: path, opts: opts, puts: 200, tag: "a" } }]);
    else if (name === "grow-two")
        run([rd(false), rd(true),
             { fn: grower, arg: { path: path, opts: opts, puts: 150, tag: "a" } },
             { fn: grower, arg: { path: path, opts: opts, puts: 150, tag: "b" } }]);
    else if (name === "drop")
        run([rd(false), rd(false), rd(true), rd(true),
             { fn: dropper, arg: { path: path, opts: opts, times: 300 } }]);
    else if (name === "txn") {
        /* an explicit transaction stays usable while another thread grows */
        var dbi = db.openDb("data", true);
        var txn = new db.transaction(dbi, false);
        var thr = new rampart.thread();
        thr.exec(grower, { path: path, opts: opts, puts: 100, tag: "t" }, function (r, err) {
            done(err ? { bad: 0, errors: 1, first: String(err.message || err) } : r);
        });
        var end = performance.now() + 1500, bad = 0;
        while (performance.now() < end)
            /* txn.get returns a Buffer whatever the conversion */
            if (bufferToString(txn.get("fixed")) !== "still here") bad++;
        if (bad) printf("BAD %d\n", bad);
        txn.commit();
    }
    else if (name === "close") {
        /* readers may be told the database is closed, but nothing else */
        var closer = function (arg) {
            var Lmdb = require("rampart-lmdb");
            var r = { bad: 0, errors: 0, first: "" };
            for (var i = 0; i < 200; i++) {
                try {
                    var db = new Lmdb.init(arg.path, true, arg.opts);   /* reopens */
                    db.close();
                } catch (e) { if (!/closed/.test(e.message)) { r.errors++; r.first = r.first || e.message; } }
            }
            return r;
        };
        var tolerant = function (arg) {
            var Lmdb = require("rampart-lmdb");
            var r = { bad: 0, errors: 0, first: "" };
            var end = performance.now() + arg.ms;
            while (performance.now() < end) {
                try {
                    var db = new Lmdb.init(arg.path, true, arg.opts);
                    if (String(db.get("data", "fixed")) !== "still here") r.bad++;
                } catch (e) { if (!/closed/.test(e.message)) { r.errors++; r.first = r.first || e.message; } }
            }
            return r;
        };
        var t = { path: path, opts: opts, ms: 3000 };
        run([{ fn: tolerant, arg: t }, { fn: tolerant, arg: t }, { fn: closer, arg: t }]);
    }
    else if (name === "own-txn") {
        /* growing or closing under your own transaction is refused */
        var r = { bad: 0, errors: 0, first: "" };
        var big = new Array(2000000).join("x");
        var dbi = db.openDb("data", true);
        var txn = new db.transaction(dbi, false);
        var refused = function (fn) {
            try { fn(); r.errors++; r.first = "not refused"; }
            catch (e) { if (!/transaction open/.test(e.message)) { r.errors++; r.first = e.message; } }
        };
        refused(function () { db.put("data", "big", big); });
        refused(function () { db.close(); });
        if (bufferToString(txn.get("fixed")) !== "still here") r.bad++;
        txn.commit();
        db.put("data", "big", big);             /* and works afterwards */
        if (String(db.get("data", "big")).length !== big.length) r.bad++;
        done(r);
    }
}

if (process.argv[2] === "scenario") {
    scenario(process.argv[3], process.argv[4]);
} else {
    function child(name) {
        var r = exec(process.argv[0], process.argv[1], "scenario", name, dir + "-" + name,
                     { timeout: 90000 });
        shell("rm -f '" + dir + "-" + name + "/data.mdb' '" + dir + "-" + name + "/lock.mdb'; rmdir '" +
              dir + "-" + name + "'");
        var m = String(r.stdout).match(/RESULT (.*)/);
        must(!r.timedOut, "hung");
        must(!!m, "the process died, exit status " + r.exitStatus + " " + String(r.stderr).slice(-300));
        must(!/^BAD/m.test(r.stdout), "wrong data in a transaction");
        var res = JSON.parse(m[1]);
        mustEq(res.errors, 0, "errors (" + res.first + ")");
        mustEq(res.bad, 0, "wrong values");
    }

    testFeature("readers while another thread grows the map", function () { child("grow"); });
    testFeature("two threads growing the map at once", function () { child("grow-two"); });
    testFeature("readers while another thread drops a database", function () { child("drop"); });
    testFeature("an open transaction while another thread grows the map", function () { child("txn"); });
    testFeature("close() while other threads read", function () { child("close"); });
    testFeature("growing or closing under your own transaction is refused", function () { child("own-txn"); });
    testFeature.exit();
}
