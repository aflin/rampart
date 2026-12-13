/* Test for lmdb.put with values that cannot be stored.  Such a put must
   throw, store nothing, and leave the database usable.

   Each case runs in its own rampart process, so that a hang or a crash is
   reported as a failure instead of ending the test. */
rampart.globalize(rampart.utils);

var testFeature = new (require('./test-feature.js'))({ prefix: "lmdb put" });
var mustEq = testFeature.mustEq, must = testFeature.must;

function values(name) {
    var circular = {};
    circular.self = circular;
    var getter = {};
    Object.defineProperty(getter, "x", { enumerable: true, get: function () { throw new Error("getter"); } });
    return { circular: circular, "function": function () {}, getter: getter }[name];
}

function run(conversion, kind, form, path) {
    var Lmdb = require("rampart-lmdb");
    var db = new Lmdb.init(path, true, { conversion: conversion });
    var threw = false;
    try {
        if (form === "single") db.put("d", "bad", values(kind));
        else if (kind === "getter") db.put("d", values(kind));
        else db.put("d", { good: "first", bad: values(kind) });
    } catch (e) { threw = true; }
    db.put("d", "after", "ok");             /* hangs if a write was left open */
    var stored = Object.keys(db.get("d", "", "*")).sort().join(",");
    printf("RESULT %J\n", { threw: threw, stored: stored });
}

if (process.argv[2] === "case") {
    run(process.argv[3], process.argv[4], process.argv[5], process.argv[6]);
} else {
    var base = "/tmp/rp-lmdb-put-test-" + process.getpid(), n = 0;
    [["JSON", "circular"], ["JSON", "function"], ["JSON", "getter"],
     ["CBOR", "circular"], ["CBOR", "getter"], ["string", "function"]].forEach(function (c) {
        ["single", "multi"].forEach(function (form) {
            /* a getter is only run when the keys of an object are read */
            if (c[1] === "getter" && form === "single") return;
            testFeature(c[0] + " conversion, " + c[1] + " value, " + form + "-key put", function () {
                var path = base + "-" + (++n);
                var r = exec(process.argv[0], process.argv[1], "case", c[0], c[1], form, path,
                             { timeout: 20000 });
                shell("rm -f '" + path + "/data.mdb' '" + path + "/lock.mdb'; rmdir '" + path + "'");
                var m = String(r.stdout).match(/RESULT (.*)/);
                must(!r.timedOut, "the next put hung");
                must(!!m, "the process died, exit status " + r.exitStatus);
                var res = JSON.parse(m[1]);
                mustEq(res.threw, true, "put threw");
                mustEq(res.stored, "after", "only the later put is stored");
            });
        });
    });
    testFeature("an empty key names no record", function () {
        var Lmdb = require("rampart-lmdb"), path = base + "-empty";
        var db = new Lmdb.init(path, true, { conversion: "string" });
        db.openDb("d", true);
        db.put("d", { a: "1", b: "2", c: "3" });
        mustEq(db.get("d", ""), undefined, "get");
        mustEq(db.get(null, ""), undefined, "get from an empty database");
        mustEq(db.del("d", "", true), undefined, "del with return");
        db.del("d", "");
        mustEq(db.getCount("d"), 3, "nothing was deleted");
        /* with a count or an end key, "" still means from the start */
        mustEq(JSON.stringify(db.get("d", "", 2)), '{"a":"1","b":"2"}', "count");
        mustEq(JSON.stringify(db.get("d", "", "b")), '{"a":"1","b":"2"}', "range");
        mustEq(Object.keys(db.get("d", "", "*")).length, 3, "all");
        var t = new db.transaction(db.openDb("d"), true);
        ["get", "del"].forEach(function (m) {
            var r;
            try { r = t[m](""); } catch (e) { r = undefined; }
            mustEq(r, undefined, "transaction " + m);
        });
        t.commit();
        mustEq(db.getCount("d"), 3, "after the transaction");
        db.close();
        shell("rm -f '" + path + "/data.mdb' '" + path + "/lock.mdb'; rmdir '" + path + "'");
    });

    testFeature.exit();
}
