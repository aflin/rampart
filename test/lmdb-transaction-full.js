/* Full test of rampart-lmdb transactions: the one-transaction-per-thread
   rule, isolation, threads, forks, other processes and map growth.

     rampart lmdb-transaction-full.js            all scenarios (some minutes)
     rampart lmdb-transaction-full.js NAME...    only the named ones

   LMDB_FULL_SECONDS sets how long each timed stress runs (default 8).

   Every scenario runs in a process of its own, so a crash or a hang is
   reported as a failure and the rest still runs.  Expected values are exact
   totals and invariants. */
rampart.globalize(rampart.utils);

var SECONDS = +(process.env.LMDB_FULL_SECONDS || 8);
var SELF = process.argv[1];
var RAMPART = process.argv[0];

/* ====================================================================
   helpers used inside the scenarios (and by their threads)
==================================================================== */

/* one line per check, read back by the runner */
function check(name, ok, detail) {
    printf("CHECK %J\n", { name: name, ok: !!ok, detail: ok ? "" : String(detail === undefined ? "" : detail) });
    fflush(stdout);
}

function eq(name, got, want) {
    check(name, JSON.stringify(got) === JSON.stringify(want),
          "got " + JSON.stringify(got) + ", want " + JSON.stringify(want));
}

/* the message fn throws, or "" */
function thrown(fn) {
    try { fn(); } catch (e) { return String(e.message || e); }
    return "";
}

function throws(name, re, fn) {
    var m = thrown(fn);
    check(name, re.test(m), m ? "threw: " + m : "did not throw");
}

function lmdbOpen(path, opts) {
    var Lmdb = require("rampart-lmdb");
    var o = { conversion: "string" };
    for (var k in opts || {}) o[k] = opts[k];
    return new Lmdb.init(path, true, o);
}

/* txn.get() returns a Buffer whatever the conversion */
function tget(txn, key) {
    var v = txn.get(key);
    return v === undefined || v === null ? undefined : bufferToString(v);
}

/* read-modify-write in one write transaction */
function increment(db, dbi, key, by) {
    var t = new db.transaction(dbi, true);
    var n = +(tget(t, key) || 0);
    t.put(key, String(n + (by === undefined ? 1 : by)));
    t.commit();
}

function putShared(key, value) { rampart.thread.put(key, value); }

/* wait (polling) until some thread has put the key */
function waitKey(key, seconds) {
    var end = performance.now() + (seconds || 60) * 1000, v;
    while ((v = rampart.thread.get(key)) === undefined) {
        if (performance.now() > end) throw new Error("timed out waiting for " + key);
        sleep(0.002);
    }
    return v;
}

/* run [{fn, arg}] in threads; done(results) when all have returned.  A
   thread that throws gives {error: message}. */
function threads(list, done) {
    var left = list.length, results = [];
    list.forEach(function (w, i) {
        new rampart.thread().exec(w.fn, w.arg, function (r, err) {
            results[i] = err ? { error: String(err.message || err) } : r;
            if (!--left) done(results);
        });
    });
}

function errorsOf(results) {
    return results.map(function (r) { return r && r.error; }).filter(Boolean);
}

function times(n, make) {
    var out = [];
    for (var i = 0; i < n; i++) out.push(make(i));
    return out;
}

/* every operation that needs a transaction of its own */
function operations(db, dbi) {
    return [
        ["get",              function () { db.get("d", "k"); }],
        ["get by handle",    function () { db.get(dbi, "k"); }],
        ["get range",        function () { db.get("d", "", "*"); }],
        ["put",              function () { db.put("d", "refused", "x"); }],
        ["put many",         function () { db.put(dbi, { refused2: "x", refused3: "y" }); }],
        ["del",              function () { db.del("d", "k"); }],
        ["getCount",         function () { db.getCount("d"); }],
        ["listDbs",          function () { db.listDbs(); }],
        ["drop",             function () { db.drop("d"); }],
        ["close",            function () { db.close(); }],
        ["read transaction", function () { new db.transaction(dbi, false); }],
        ["write transaction",function () { new db.transaction(dbi, true); }],
        ["transaction by name", function () { new db.transaction("d", false); }],
        ["openDb new name",  function () { db.openDb("never-opened", true); }]
    ];
}

/* ====================================================================
   thread workers (no closures: everything comes in arg)
==================================================================== */

function incrementer(arg) {
    var db = lmdbOpen(arg.path, arg.opts);
    var dbi = db.openDb("counters", true);
    var refused = 0;
    for (var i = 0; i < arg.n; i++) {
        increment(db, dbi, "shared");
        increment(db, dbi, "own-" + arg.id);
        if (i % 50 === 0) {
            var t = new db.transaction(dbi, false);
            try { db.get(dbi, "shared"); } catch (e) { refused++; }
            t.abort();
        }
    }
    return { refused: refused };
}

/* move money between accounts: the total never changes */
function transferrer(arg) {
    var db = lmdbOpen(arg.path, arg.opts);
    var dbi = db.openDb("bank", true);
    var end = performance.now() + arg.ms, moved = 0, aborted = 0;
    while (performance.now() < end) {
        var a = Math.floor(Math.random() * arg.accounts), b = Math.floor(Math.random() * arg.accounts);
        if (a === b) continue;
        var amount = 1 + Math.floor(Math.random() * 100);
        var t = new db.transaction(dbi, true);
        t.put("a" + a, String(+tget(t, "a" + a) - amount));
        if (Math.random() < 0.2) {          /* give up half way */
            t.abort();
            aborted++;
            continue;
        }
        t.put("a" + b, String(+tget(t, "a" + b) + amount));
        t.commit();
        moved++;
    }
    return { moved: moved, aborted: aborted };
}

function auditor(arg) {
    var db = lmdbOpen(arg.path, arg.opts);
    var dbi = db.openDb("bank", true);
    var end = performance.now() + arg.ms, audits = 0, wrong = 0, unstable = 0;
    while (performance.now() < end) {
        var t = new db.transaction(dbi, false), sum = 0, first = [], i;
        for (i = 0; i < arg.accounts; i++) {
            first[i] = tget(t, "a" + i);
            sum += +first[i];
        }
        if (sum !== arg.total) wrong++;
        sleep(0.001);                       /* writers carry on meanwhile */
        for (i = 0; i < arg.accounts; i += 7)
            if (tget(t, "a" + i) !== first[i]) unstable++;
        t.commit();
        /* and the one-shot read sees one consistent state too */
        var all = db.get(dbi, "a", "*"), s = 0;
        for (var k in all) s += +all[k];
        if (s !== arg.total) wrong++;
        audits++;
    }
    return { audits: audits, wrong: wrong, unstable: unstable };
}

/* every kind of operation on its own keys, checked against a model */
function mixer(arg) {
    var db = lmdbOpen(arg.path, arg.opts);
    var dbi = db.openDb("mix", true);
    var end = performance.now() + arg.ms, model = {}, bad = [], ops = 0, p = "t" + arg.id + "-";
    function key() { return p + Math.floor(Math.random() * 60); }
    function value() { return new Array(2 + Math.floor(Math.random() * arg.size)).join(String.fromCharCode(97 + ops % 26)); }
    while (performance.now() < end && bad.length < 5) {
        var k = key(), v, t, choice = Math.floor(Math.random() * 8);
        ops++;
        try {
            if (choice === 0) { v = value(); db.put(dbi, k, v); model[k] = v; }
            else if (choice === 1) { db.del(dbi, k); delete model[k]; }
            else if (choice === 2) { if (db.get(dbi, k) !== model[k]) bad.push("get " + k); }
            else if (choice === 3) {
                var o = {};
                o[key()] = value();
                o[key()] = value();
                db.put(dbi, o);
                for (var n in o) model[n] = o[n];
            } else if (choice === 4 || choice === 5) {
                var commit = choice === 4;
                v = value().substring(0, 200);
                t = new db.transaction(dbi, true);
                var had = tget(t, k);
                if (had !== model[k]) bad.push("txn get " + k);
                try {
                    t.put(k, v);
                    if (tget(t, k) !== v) bad.push("own write not seen");
                    if (commit) { t.commit(); model[k] = v; }
                    else t.abort();
                } catch (e) {
                    /* a full map: the transaction cannot grow it */
                    if (!/MAP_FULL|mapsize|BAD_TXN/i.test(e.message)) throw e;
                    try { t.abort(); } catch (e2) {}
                }
            } else if (choice === 6) {
                t = new db.transaction(dbi, false);
                if (tget(t, k) !== model[k]) bad.push("read txn " + k);
                if (!/transaction open/.test(thrown(function () { db.put(dbi, k, "no"); })))
                    bad.push("put allowed under a transaction");
                t.commit();
            } else {
                var all = db.get(dbi, p, "*"), want = Object.keys(model).length;
                if (Object.keys(all).length !== want) bad.push("count " + Object.keys(all).length + " != " + want);
            }
        } catch (e) { bad.push(choice + ": " + e.message); }
    }
    var final_ = db.get(dbi, p, "*");
    for (var m in model) if (final_[m] !== model[m]) { bad.push("final " + m); break; }
    if (Object.keys(final_).length !== Object.keys(model).length) bad.push("final count");
    return { ops: ops, bad: bad };
}

/* ====================================================================
   scenarios
==================================================================== */

var scenarios = {};

scenarios["rule-read"] = function (path) { ruleWhileHolding(path, false); };
scenarios["rule-write"] = function (path) { ruleWhileHolding(path, true); };

function ruleWhileHolding(path, rw) {
    var db = lmdbOpen(path), dbi = db.openDb("d", true), kind = rw ? "write" : "read";
    db.put(dbi, "k", "v");
    var t = new db.transaction(dbi, rw);
    operations(db, dbi).forEach(function (op) {
        throws(op[0] + " is refused holding a " + kind + " transaction", /transaction open/, op[1]);
    });
    /* these need no transaction */
    eq("openDb of an opened database is allowed", thrown(function () { db.openDb("d", true); }), "");
    eq("sync is allowed", thrown(function () { db.sync(); }), "");
    eq("opening the same environment again is allowed", thrown(function () { lmdbOpen(path); }), "");
    eq("the held transaction still works", tget(t, "k"), "v");
    t.commit();
    eq("nothing refused had any effect", db.get("d", "", "*"), { k: "v" });
    eq("no database was created", db.listDbs().indexOf("never-opened"), -1);
    operations(db, dbi).forEach(function (op) {
        if (op[0] === "drop" || op[0] === "close") return;
        if (/transaction/.test(op[0])) return;
        eq(op[0] + " works after commit", thrown(op[1]), "");
    });
}

scenarios["rule-environments"] = function (path) {
    var a = lmdbOpen(path + "/a"), b = lmdbOpen(path + "/b");
    var da = a.openDb("d", true), db_ = b.openDb("d", true);
    var ta = new a.transaction(da, true);
    eq("another environment can be used", thrown(function () { b.put(db_, "x", "1"); }), "");
    var tb;
    eq("and can have its own transaction", thrown(function () { tb = new b.transaction(db_, true); }), "");
    ta.put("in", "a");
    tb.put("in", "b");
    tb.commit();
    throws("ending b does not free a", /transaction open/, function () { a.get(da, "in"); });
    ta.commit();
    eq("both committed", [a.get(da, "in"), b.get(db_, "in")], ["a", "b"]);

    /* one database, several spellings of its path */
    /* rampart's symlink(): `ln -s` on Windows (MSYS) copies by default */
    rampart.utils.symlink(path + "/a", path + "/link");
    var t = new a.transaction(da, false);
    [path + "/./a", path + "/b/../a", path + "/link", path + "//a/"].forEach(function (p) {
        var other = lmdbOpen(p);
        throws("rule applies through " + p.replace(path, "..."), /transaction open/,
               function () { other.put("d", "y", "1"); });
    });
    t.abort();
    eq("and a write through the link is seen",
       (lmdbOpen(path + "/link").put("d", "z", "9"), a.get("d", "z")), "9");
};

scenarios["lifecycle"] = function (path) {
    var db = lmdbOpen(path), dbi = db.openDb("d", true);
    var t = new db.transaction(dbi, true);
    t.put("a", "1");
    t.commit();
    ["commit", "abort"].forEach(function (m) {
        throws(m + " after commit throws", /closed/, function () { t[m](); });
    });
    throws("get after commit throws", /closed/, function () { t.get("a"); });
    throws("put after commit throws", /closed/, function () { t.put("a", "2"); });
    throws("cursorGet after commit throws", /closed/, function () { t.cursorGet(db.op_first || 0, ""); });

    t = new db.transaction(dbi, true);
    t.put("a", "aborted");
    t.abort();
    eq("abort discards", db.get(dbi, "a"), "1");

    (function () { var x = new db.transaction(dbi, true); x.put("scope", "dropped"); })();
    eq("a transaction leaving scope is aborted", db.get(dbi, "scope"), undefined);
    (function () { var x = new db.transaction(dbi, true, true); x.put("scope", "kept"); })();
    eq("or committed, if asked", db.get(dbi, "scope"), "kept");

    thrown(function () {
        var x = new db.transaction(dbi, true);
        x.put("err", "1");
        throw new Error("mid-transaction");
    });
    eq("an exception past a transaction ends it", thrown(function () { db.put(dbi, "after", "ok"); }), "");

    /* failures must not leave the thread "holding" one */
    thrown(function () { new db.transaction(dbi); });
    thrown(function () { new db.transaction(dbi, "yes"); });
    thrown(function () { new db.transaction(5, true); });
    thrown(function () { db.get("no-such-db", "a"); });
    thrown(function () { db.getCount("no-such-db"); });
    thrown(function () { db.put(dbi, "x", {}); });
    var c = {}; c.c = c;
    thrown(function () { db.put(dbi, { ok: "1", bad: c }); });
    thrown(function () { db.put(dbi, "", "empty key"); });
    thrown(function () { db.put(dbi, new Array(1000).join("k"), "long key"); });
    eq("after failed calls a write transaction can begin",
       thrown(function () { new db.transaction(dbi, true).commit(); }), "");

    /* several hundred in a row: nothing accumulates */
    for (var i = 0; i < 2000; i++) {
        t = new db.transaction(dbi, i % 3 === 0);
        if (i % 2) t.commit(); else t.abort();
    }
    for (i = 0; i < 500; i++) (function () { new db.transaction(dbi, i % 2 === 0); })();
    eq("after thousands of transactions all is well",
       thrown(function () { db.put(dbi, "end", "1"); }), "");

    /* the same inside objects that refer to each other (collected later) */
    var o = { t: new db.transaction(dbi, false) };
    o.self = o;
    o = null;
    Duktape.gc();
    Duktape.gc();
    eq("a collected cycle ends its transaction", thrown(function () { db.get(dbi, "end"); }), "");

    /* close, reopen */
    db.close();
    throws("use after close", /closed/, function () { db.get("d", "a"); });
    throws("transaction after close", /closed/, function () { new db.transaction(dbi, false); });
    db = lmdbOpen(path);
    eq("data after reopening", db.get("d", "a"), "1");
    eq("an old handle object works after reopening", db.get(dbi, "a"), "1");
};

scenarios["isolation"] = function (path) {
    var db = lmdbOpen(path), dbi = db.openDb("d", true);
    db.put(dbi, "v", "old");
    function observer(arg) {
        var db = lmdbOpen(arg.path), dbi = db.openDb("d", true), r = {};
        waitKey("written");
        r.uncommitted = db.get(dbi, "v");
        var t = new db.transaction(dbi, false);
        r.snapshotBefore = tget(t, "v");
        putShared("observed", 1);
        waitKey("committed");
        r.snapshotAfter = tget(t, "v");
        t.commit();
        r.fresh = db.get(dbi, "v");
        return r;
    }
    threads([{ fn: observer, arg: { path: path } }], function (res) {
        eq("another thread sees nothing uncommitted", res[0].uncommitted, "old");
        eq("its snapshot starts at the committed state", res[0].snapshotBefore, "old");
        eq("its snapshot does not move on commit", res[0].snapshotAfter, "old");
        eq("a new read sees the commit", res[0].fresh, "new");
    });
    var t = new db.transaction(dbi, true);
    t.put("v", "new");
    putShared("written", 1);
    waitKey("observed");
    t.commit();
    putShared("committed", 1);
};

scenarios["not-yours"] = function (path) {
    var db = lmdbOpen(path), dbi = db.openDb("d", true);
    var t = new db.transaction(dbi, true);
    t.put("k", "mine");
    function thief(arg) {
        var r = [];
        ["get", "put", "commit", "abort"].forEach(function (m) {
            try { arg.txn[m]("k", "stolen"); r.push(m + ": allowed"); }
            catch (e) { r.push(/another thread|not a function|undefined|closed/.test(e.message) ? "refused" : m + ": " + e.message); }
        });
        return r;
    }
    threads([{ fn: thief, arg: { txn: t } }], function (res) {
        eq("another thread cannot use or end it", res[0].error || res[0],
           ["refused", "refused", "refused", "refused"]);
        eq("the owner still can", tget(t, "k"), "mine");
        t.commit();
        eq("and commits it", db.get(dbi, "k"), "mine");
    });
};

scenarios["counter-threads"] = function (path) {
    var db = lmdbOpen(path), dbi = db.openDb("counters", true);
    var N = 12, n = 600;
    threads(times(N, function (i) { return { fn: incrementer, arg: { path: path, id: i, n: n } }; }), function (res) {
        eq("no thread failed", errorsOf(res), []);
        eq("no increment was lost", +db.get(dbi, "shared"), N * n);
        eq("each thread's own count", times(N, function (i) { return +db.get(dbi, "own-" + i); }),
           times(N, function () { return n; }));
        eq("nested reads were refused every time", res.map(function (r) { return r.refused; }),
           times(N, function () { return Math.ceil(n / 50); }));
    });
};

function bank(path, opts, writers, readers) {
    var db = lmdbOpen(path, opts), dbi = db.openDb("bank", true);
    var arg = { path: path, opts: opts, accounts: 40, total: 40000, ms: SECONDS * 1000 };
    for (var i = 0; i < arg.accounts; i++) db.put(dbi, "a" + i, "1000");
    var list = times(writers, function () { return { fn: transferrer, arg: arg }; })
        .concat(times(readers, function () { return { fn: auditor, arg: arg }; }));
    threads(list, function (res) {
        eq("no thread failed", errorsOf(res), []);
        var moved = 0, audits = 0, wrong = 0, unstable = 0;
        res.forEach(function (r) {
            moved += r.moved || 0;
            audits += r.audits || 0;
            wrong += r.wrong || 0;
            unstable += r.unstable || 0;
        });
        check("transfers and audits happened", moved > 100 && audits > 100, moved + " " + audits);
        eq("no audit saw a wrong total", wrong, 0);
        eq("no snapshot changed while held", unstable, 0);
        var s = 0, all = db.get(dbi, "a", "*");
        for (var k in all) s += +all[k];
        eq("the money is all there", s, arg.total);
    });
}

scenarios["bank"] = function (path) { bank(path, {}, 4, 8); };

scenarios["mixed"] = function (path) {
    var db = lmdbOpen(path);
    db.openDb("mix", true);
    var opts = { mapSize: 256 };
    threads(times(10, function (i) { return { fn: mixer, arg: { path: path, opts: opts, id: i, ms: SECONDS * 1000, size: 400 } }; }),
        function (res) {
            eq("no thread failed", errorsOf(res), []);
            var bad = [], ops = 0;
            res.forEach(function (r) { bad = bad.concat(r.bad || []); ops += r.ops || 0; });
            check("many operations ran", ops > 2000, ops);
            eq("every thread's data matched its model", bad.slice(0, 5), []);
        });
};

scenarios["mixed-growing"] = function (path) {
    var opts = { mapSize: 1, growOnPut: true };
    var db = lmdbOpen(path, opts);
    db.openDb("mix", true);
    threads(times(8, function (i) { return { fn: mixer, arg: { path: path, opts: opts, id: i, ms: SECONDS * 1000, size: 30000 } }; }),
        function (res) {
            eq("no thread failed", errorsOf(res), []);
            var bad = [];
            res.forEach(function (r) { bad = bad.concat(r.bad || []); });
            eq("data matched while the map grew", bad.slice(0, 5), []);
            check("the map did grow", stat(path + "/data.mdb").size > 3 * 1024 * 1024, stat(path + "/data.mdb").size);
        });
};

scenarios["drop-close"] = function (path) {
    var db = lmdbOpen(path);
    db.openDb("keep", true);
    db.put("keep", "k", "still here");
    var ms = SECONDS * 1000;
    function reader(arg) {
        var end = performance.now() + arg.ms, bad = [], n = 0;
        while (performance.now() < end && bad.length < 5) {
            var t = null;
            try {
                var db = lmdbOpen(arg.path);
                if (n % 2) {
                    t = new db.transaction("keep", false);
                    if (tget(t, "k") !== "still here") bad.push("txn value");
                    t.commit();
                } else if (db.get("keep", "k") !== "still here") bad.push("value");
            } catch (e) { if (!/closed/.test(e.message)) bad.push(e.message); }
            if (t) try { t.abort(); } catch (e) {}
            n++;
        }
        return { bad: bad };
    }
    function dropper(arg) {
        var end = performance.now() + arg.ms, bad = [];
        while (performance.now() < end && bad.length < 5) {
            var t = null;
            try {
                var db = lmdbOpen(arg.path);
                db.put("scratch", "k", "v");
                t = new db.transaction("scratch", true);
                t.put("j", "w");
                t.commit();
                db.drop("scratch");
            } catch (e) { if (!/closed|does not exist/.test(e.message)) bad.push(e.message); }
            if (t) try { t.abort(); } catch (e) {}
        }
        return { bad: bad };
    }
    function closer(arg) {
        var end = performance.now() + arg.ms, bad = [], n = 0;
        while (performance.now() < end && bad.length < 5) {
            try { lmdbOpen(arg.path).close(); n++; }
            catch (e) { if (!/closed/.test(e.message)) bad.push(e.message); }
            sleep(0.003);
        }
        return { bad: bad, n: n };
    }
    var arg = { path: path, ms: ms };
    threads(times(5, function () { return { fn: reader, arg: arg }; })
            .concat([{ fn: dropper, arg: arg }, { fn: closer, arg: arg }]), function (res) {
        eq("no thread failed", errorsOf(res), []);
        var bad = [];
        res.forEach(function (r) { bad = bad.concat(r.bad || []); });
        eq("only 'closed' was ever reported, and no wrong value", bad.slice(0, 5), []);
        check("it was closed many times", res[6].n > 20, res[6].n);
        eq("data survived", lmdbOpen(path).get("keep", "k"), "still here");
    });
};

scenarios["many-readers"] = function (path) {
    /* LMDB allows 126 readers at once by default */
    var db = lmdbOpen(path);
    db.openDb("d", true);
    db.put("d", "k", "v");
    var N = 150;
    function holder(arg) {
        var db = lmdbOpen(arg.path), r = {};
        try {
            var t = new db.transaction("d", false);
            r.got = tget(t, "k");
        } catch (e) { r.refused = e.message; }
        var n;
        do {
            rampart.thread.waitfor("never", 0);
            n = rampart.thread.get("release");
            sleep(0.01);
        } while (n === undefined);
        if (t) t.commit();
        /* either way the thread can read afterwards.  A refused thread can
           get here before every holder has committed its read transaction,
           so while the slots are still full, wait for them to free up. */
        var end = Date.now() + 10000;
        while (true) {
            try { r.after = db.get("d", "k"); break; }
            catch (e) {
                if (!/MDB_READERS_FULL/.test(e.message) || Date.now() > end) throw e;
                sleep(0.01);
            }
        }
        return r;
    }
    putShared("n", 0);
    threads(times(N, function () { return { fn: holder, arg: { path: path } }; }), function (res) {
        var held = res.filter(function (r) { return r.got === "v"; }).length;
        var refused = res.filter(function (r) { return r.refused; });
        eq("each either read or was told why not", held + refused.length, N);
        check("at least 100 read at once", held >= 100, held);
        eq("any refusal is the reader limit",
           refused.filter(function (r) { return !/reader|MDB_READERS_FULL/i.test(r.refused); }).slice(0, 3), []);
        eq("all could read once released", res.filter(function (r) { return r.after !== "v"; }).length, 0);
        eq("the database is still usable", thrown(function () { db.put("d", "k2", "v"); }), "");
    });
    sleep(3);
    putShared("release", 1);
};

/* ---- forks (rampart.utils.fork must come before any thread) ---- */

/* run body(send) in a forked child; returns what it sent */
function inChild(body, parentFirst) {
    var pipe = rampart.utils.newPipe();
    var pid = rampart.utils.fork(pipe);
    if (pid === 0) {
        var out;
        try { out = body(); } catch (e) { out = { error: e.message }; }
        pipe.write(out === undefined ? {} : out);
        process.exit(0);
    }
    if (parentFirst) parentFirst();
    var r = pipe.read();
    pipe.close();
    return r.value;
}

scenarios["fork-basic"] = function (path) {
    var db = lmdbOpen(path), dbi = db.openDb("d", true);
    db.put(dbi, "from", "parent");
    var r = inChild(function () {
        var got = db.get(dbi, "from");
        db.put(dbi, "child", "wrote");
        var t = new db.transaction(dbi, true);
        t.put("child-txn", "wrote");
        t.commit();
        return { got: got, count: db.getCount(dbi) };
    });
    eq("the child reads and writes through the inherited object", r, { got: "parent", count: 3 });
    eq("the parent sees it", [db.get(dbi, "child"), db.get(dbi, "child-txn")], ["wrote", "wrote"]);
};

scenarios["fork-read-txn"] = function (path) {
    var db = lmdbOpen(path), dbi = db.openDb("d", true);
    db.put(dbi, "k", "v");
    var t = new db.transaction(dbi, false);
    var r = inChild(function () {
        var out = {};
        ["get", "commit", "abort"].forEach(function (m) {
            out[m] = /another process/.test(thrown(function () { t[m]("k"); }));
        });
        /* the parent's transaction is not the child's */
        out.get2 = db.get(dbi, "k");
        db.put(dbi, "from-child", "1");
        var mine = new db.transaction(dbi, false);
        out.own = tget(mine, "k");
        mine.commit();
        t = null;               /* collecting the parent's must do nothing */
        Duktape.gc();
        out.after = db.get(dbi, "k");
        return out;
    });
    eq("child: parent's transaction refused, its own work fine", r,
       { get: true, commit: true, abort: true, get2: "v", own: "v", after: "v" });
    eq("parent's transaction still reads its snapshot", [tget(t, "k"), tget(t, "from-child")], ["v", undefined]);
    t.commit();
    eq("and afterwards the child's write", db.get(dbi, "from-child"), "1");
};

scenarios["fork-write-txn"] = function (path) {
    var db = lmdbOpen(path), dbi = db.openDb("d", true);
    var t = new db.transaction(dbi, true);
    t.put("parent", "1");
    var r = inChild(function () {
        var out = {
            commit: /another process/.test(thrown(function () { t.commit(); })),
            abort: /another process/.test(thrown(function () { t.abort(); }))
        };
        t = null;
        Duktape.gc();
        db.put(dbi, "child", "2");      /* waits for the parent's commit */
        out.sees = db.get(dbi, "parent");
        return out;
    }, function () {
        sleep(0.5);
        t.put("parent2", "3");
        t.commit();
    });
    eq("child could not end the parent's write, and waited its turn", r,
       { commit: true, abort: true, sees: "1" });
    eq("all writes are there", db.get(dbi, "", "*"), { child: "2", parent: "1", parent2: "3" });
};

function forkCounters(path, children, nthreads, n) {
    var db = lmdbOpen(path), dbi = db.openDb("counters", true);
    var pipes = [];
    for (var c = 0; c < children; c++) {
        var pipe = rampart.utils.newPipe();
        var pid = rampart.utils.fork(pipe);
        if (pid === 0) {
            (function (c) {
                threads(times(nthreads, function (i) {
                    return { fn: incrementer, arg: { path: path, id: c + "." + i, n: n } };
                }), function (res) {
                    pipe.write({ errors: errorsOf(res) });
                    setTimeout(function () { process.exit(0); }, 10);
                });
            })(c);
            return;
        }
        pipes.push(pipe);
    }
    /* the parent works too, then collects */
    threads(times(nthreads, function (i) {
        return { fn: incrementer, arg: { path: path, id: "p." + i, n: n } };
    }), function (res) {
        eq("no thread of the parent failed", errorsOf(res), []);
        eq("no child thread failed", pipes.map(function (p) { var v = p.read(); return v.value ? v.value.errors : v.error; }),
           times(children, function () { return []; }));
        eq("no increment lost across processes and threads", +db.get(dbi, "shared"), (children + 1) * nthreads * n);
    });
}

scenarios["fork-counters"] = function (path) { forkCounters(path, 4, 4, 300); };

scenarios["fork-in-fork"] = function (path) {
    var db = lmdbOpen(path), dbi = db.openDb("counters", true);
    increment(db, dbi, "depth");
    var r = inChild(function () {
        increment(db, dbi, "depth");
        var inner = inChild(function () {
            increment(db, dbi, "depth");
            return { n: +db.get(dbi, "depth") };
        });
        increment(db, dbi, "depth");
        return inner;
    });
    eq("grandchild saw three", r, { n: 3 });
    eq("four increments in all", +db.get(dbi, "depth"), 4);
};

/* ---- other processes, started fresh ---- */

function startSelf(args) {
    return rampart.utils.forkpipe(RAMPART, { args: [SELF].concat(args) });
}

function finish(p, seconds) {
    var line, last = "", end = performance.now() + seconds * 1000;
    while (performance.now() < end) {
        line = p.readLine(200);
        if (line === undefined) {
            if (!p.kill(0)) break;
            continue;
        }
        last = line;
    }
    while ((line = p.readLine()) !== undefined) last = line;
    return last;
}

scenarios["process-counters"] = function (path) {
    var db = lmdbOpen(path), dbi = db.openDb("counters", true);
    var P = 4, T = 4, n = 300;
    var kids = times(P, function (i) { return startSelf(["helper", "count", path, String(i), String(T), String(n)]); });
    var mine = 0;
    for (var i = 0; i < n; i++) { increment(db, dbi, "shared"); mine++; }
    eq("every process finished well", kids.map(function (p) { return finish(p, 90); }),
       times(P, function () { return "done 0"; }));
    eq("no increment lost between processes", +db.get(dbi, "shared"), P * T * n + mine);
};

scenarios["killed-writer"] = function (path) {
    var db = lmdbOpen(path), dbi = db.openDb("d", true);
    db.put(dbi, "k", "before");
    var p = startSelf(["helper", "hold", path]);
    eq("the other process holds a write transaction", p.readLine(20000), "holding");
    var t1 = performance.now();
    var r = startSelf(["helper", "read", path]);
    eq("others can open and read the committed data", finish(r, 20), "before");
    check("without waiting for the writer", performance.now() - t1 < 10000);
    p.kill(9);
    var t0 = performance.now();
    db.put(dbi, "k", "after");
    check("a writer killed mid-transaction does not block the next", performance.now() - t0 < 10000);
    eq("its uncommitted write is gone", db.get(dbi, "", "*"), { k: "after" });
};

function bigValue(i) { return new Array(100000).join(String.fromCharCode(65 + i % 26)); }

function grownElsewhere(path, opts, use) {
    var db = lmdbOpen(path, opts), dbi = db.openDb("d", true);
    db.put(dbi, "first", "1");
    var p = startSelf(["helper", "grow", path, "80"]);      /* about 8 MB */
    eq("the other process grew the database", finish(p, 60), "done 0");
    use(db, dbi);
}

scenarios["resized-get"] = function (path) {
    grownElsewhere(path, { mapSize: 1 }, function (db, dbi) {
        eq("get reads data beyond the old map", db.get(dbi, "big79"), bigValue(79));
        eq("and the old data", db.get(dbi, "first"), "1");
    });
};
scenarios["resized-count"] = function (path) {
    grownElsewhere(path, { mapSize: 1 }, function (db, dbi) {
        eq("getCount", db.getCount(dbi), 81);
        eq("listDbs", db.listDbs().indexOf("d") >= 0, true);
    });
};
scenarios["resized-txn"] = function (path) {
    grownElsewhere(path, { mapSize: 1 }, function (db, dbi) {
        var t = new db.transaction(dbi, false);
        eq("a read transaction begins", tget(t, "big50"), bigValue(50));
        t.commit();
        t = new db.transaction(dbi, true);
        t.put("written", "2");
        t.commit();
        eq("and a write transaction", db.get(dbi, "written"), "2");
    });
};
scenarios["resized-put"] = function (path) {
    grownElsewhere(path, { mapSize: 1, growOnPut: true }, function (db, dbi) {
        for (var i = 0; i < 40; i++) db.put(dbi, "mine" + i, bigValue(i));
        eq("puts with growOnPut", db.getCount(dbi), 121);
        eq("theirs and mine intact", [db.get(dbi, "big79"), db.get(dbi, "mine39")], [bigValue(79), bigValue(39)]);
    });
};
scenarios["resized-put-nogrow"] = function (path) {
    grownElsewhere(path, { mapSize: 1 }, function (db, dbi) {
        var m = thrown(function () { db.put(dbi, "small", "x"); });
        check("a put without growOnPut works or says the map is full",
              m === "" || /MAP_FULL|mapsize/i.test(m), m);
        eq("and reading still works", db.get(dbi, "big0"), bigValue(0));
    });
};

scenarios["resized-threads"] = function (path) {
    grownElsewhere(path, { mapSize: 1 }, function () {
        function getter(arg) {
            var db = lmdbOpen(arg.path, { mapSize: 1 }), bad = 0;
            for (var i = 0; i < 200; i++) {
                var k = (arg.id * 7 + i) % 80;
                if (i % 2) {
                    var t = new db.transaction("d", false);
                    if ((tget(t, "big" + k) || "").length !== 99999) bad++;
                    t.commit();
                } else if ((db.get("d", "big" + k) || "").length !== 99999) bad++;
            }
            return { bad: bad };
        }
        threads(times(10, function (i) { return { fn: getter, arg: { path: path, id: i } }; }), function (res) {
            eq("many threads meet the grown database at once",
               res.map(function (r) { return r.error || r.bad; }), times(10, function () { return 0; }));
        });
    });
};

scenarios["resized-while-reading"] = function (path) {
    var db = lmdbOpen(path, { mapSize: 1 });
    db.openDb("d", true);
    db.put("d", "fixed", "still here");
    var p = startSelf(["helper", "grow-slowly", path, String(SECONDS)]);
    function reader(arg) {
        var db = lmdbOpen(arg.path, { mapSize: 1 }), end = performance.now() + arg.ms, bad = [], n = 0;
        while (performance.now() < end && bad.length < 5) {
            try {
                if (n % 3 === 0) {
                    var t = new db.transaction("d", false);
                    if (tget(t, "fixed") !== "still here") bad.push("txn");
                    var c = +tget(t, "count");
                    if (c && (tget(t, "big" + (c - 1)) || "").length !== 99999) bad.push("txn latest");
                    t.commit();
                } else if (db.get("d", "fixed") !== "still here") bad.push("get");
            } catch (e) { bad.push(e.message); }
            n++;
        }
        return { bad: bad, n: n };
    }
    threads(times(6, function () { return { fn: reader, arg: { path: path, ms: SECONDS * 1000 } }; }), function (res) {
        eq("no reader failed", errorsOf(res), []);
        var bad = [];
        res.forEach(function (r) { bad = bad.concat(r.bad || []); });
        eq("no error or wrong value while another process grew it", bad.slice(0, 5), []);
        eq("the writer finished well", finish(p, 60), "done 0");
        check("it grew well past the first map", stat(path + "/data.mdb").size > 4 * 1024 * 1024);
    });
};

/* ---- rampart-server: handlers run on one OS thread and their timers on
   another, both belonging to the same rampart thread ---- */

var SDB, SDBI;

function serverIncrement() {
    increment(SDB, SDBI, "hits");
    return { text: "ok" };
}

function serverNested() {
    var t = new SDB.transaction(SDBI, false);
    var m = thrown(function () { SDB.get(SDBI, "k"); });
    t.commit();
    return { text: /transaction open/.test(m) ? "refused" : "allowed " + m };
}

/* The documented zero-copy pattern: the transaction is committed from a
   timer, after the reply.  A timer set in a handler does not always run
   before the same server thread's next request (two connections that are
   ready in one pass of the event loop are both served first), and a thread
   can have one transaction open.  So the handler first ends the one its
   last request left.  SREF is a global: one per server thread. */
var SREF;

function serverRefEnd(t) {
    if (SREF !== t) return;
    SREF = undefined;
    try { t.commit(); rampart.thread.put("committed-" + Math.random(), 1); }
    catch (e) { rampart.thread.put("ref-error", e.message); }
}

function serverRef() {
    try {
        if (SREF) serverRefEnd(SREF);
        var t = SREF = new SDB.transaction(SDBI, false);
        var ref = t.getRef("blob");
        setTimeout(function () { serverRefEnd(t); }, 0);
        return { bin: ref };
    } catch (e) { return { status: 500, text: e.message }; }
}

function serverThrows() {
    var t = new SDB.transaction(SDBI, true);
    t.put("never", "stored");
    throw new Error("handler failed with a transaction open");
}

function serverStatus() {
    var r;
    try { r = SDB.get(SDBI, "k"); } catch (e) { r = e.message; }
    return { json: { get: r, refError: rampart.thread.get("ref-error") || "" } };
}

scenarios["server"] = function (path) {
    var server = require("rampart-server"), curl = require("rampart-curl");
    SDB = lmdbOpen(path);
    SDBI = SDB.openDb("d", true);
    SDB.put(SDBI, "k", "v");
    var blob = new Array(100001).join("z");
    SDB.put(SDBI, "blob", blob);
    var port = 20000 + process.getpid() % 20000, base = "http://127.0.0.1:" + port;
    var pid = server.start({
        bind: "127.0.0.1:" + port, daemon: true, useThreads: true, developerMode: true,
        scriptTimeout: 20, connectTimeout: 20,
        accessLog: path + "/access.log", errorLog: path + "/error.log",
        map: { "/inc": serverIncrement, "/nested": serverNested, "/ref": serverRef,
               "/throws": serverThrows, "/status": serverStatus }
    });
    try {
        testFeature.waitServer(base + "/status");
        function all(url, n) {
            var urls = times(n, function () { return base + url; }), texts = [];
            curl.fetch(urls, function (r) { texts.push(r.status === 200 ? r.text : "HTTP " + r.status + " " + r.text); });
            return texts;
        }
        function odd(texts, want) { return texts.filter(function (t) { return t !== want; }).slice(0, 3); }

        for (var i = 0; i < 5; i++) eq("parallel write transactions " + i, odd(all("/inc", 80), "ok"), []);
        eq("no increment lost between server threads", +SDB.get(SDBI, "hits"), 400);
        eq("a nested operation is refused in a handler", odd(all("/nested", 100), "refused"), []);

        for (i = 0; i < 5; i++) eq("getRef, committed by a timer " + i, odd(all("/ref", 40), blob).map(function (t) { return t.substring(0, 120); }), []);
        sleep(0.5);
        var st = all("/status", 100).map(function (t) { return JSON.parse(t); });
        eq("every timer could commit", st.filter(function (x) { return x.refError; }).slice(0, 1).map(function (x) { return x.refError; }), []);
        eq("no thread was left holding a transaction", st.filter(function (x) { return x.get !== "v"; }).slice(0, 1), []);

        all("/throws", 60);
        eq("a handler that throws releases its transaction",
           [odd(all("/inc", 80), "ok"), SDB.get(SDBI, "never")], [[], undefined]);
    } finally {
        kill(pid, 15);
        /* wait for the daemon to go: until it has, Windows cannot remove
           the database files it holds open and the clean-up fails */
        for (var w = 0; w < 200 && kill(pid, 0); w++) sleep(0.05);
    }
};

/* ====================================================================
   helper processes for the above
==================================================================== */

var helpers = {
    count: function (path, id, nthreads, n) {
        threads(times(+nthreads, function (i) {
            return { fn: incrementer, arg: { path: path, id: id + "-" + i, n: +n } };
        }), function (res) { printf("done %d\n", errorsOf(res).length); });
    },
    hold: function (path) {
        var db = lmdbOpen(path), dbi = db.openDb("d", true);
        var t = new db.transaction(dbi, true);
        t.put("k", "uncommitted");
        t.put("junk", "uncommitted");
        printf("holding\n");
        fflush(stdout);
        sleep(60);
        t.commit();
    },
    read: function (path) {
        printf("%s\n", lmdbOpen(path).get("d", "k"));
    },
    grow: function (path, n) {
        var db = lmdbOpen(path, { mapSize: 64 });
        db.openDb("d", true);
        for (var i = 0; i < +n; i++) db.put("d", "big" + i, bigValue(i));
        printf("done 0\n");
    },
    "grow-slowly": function (path, seconds) {
        var db = lmdbOpen(path, { mapSize: 512 });
        var dbi = db.openDb("d", true);
        var end = performance.now() + (+seconds) * 1000, i = 0;
        while (performance.now() < end && i < 1000) {
            var t = new db.transaction(dbi, true);
            t.put("big" + i, bigValue(i));
            t.put("count", String(++i));
            t.commit();
            sleep(0.01);
        }
        printf("done 0\n");
    }
};

/* ====================================================================
   runner
==================================================================== */

var testFeature;

if (process.argv[2] === "scenario") {
    testFeature = new (require('./test-feature.js'))({ prefix: "lmdb txn" });
    scenarios[process.argv[3]](process.argv[4]);
} else if (process.argv[2] === "helper") {
    helpers[process.argv[3]].apply(null, process.argv.slice(4));
} else {
    testFeature = new (require('./test-feature.js'))({ prefix: "lmdb txn" });
    var names = process.argv.length > 2 ? process.argv.slice(2) : Object.keys(scenarios);
    var root = "/tmp/rp-lmdb-full-" + process.getpid();
    var passed = 0, failed = 0;
    mkdir(root);

    names.forEach(function (name) {
        /* native Windows has no fork(): rampart.utils.fork() throws there */
        if (/^fork-/.test(name) && /^(?:[^;]*; *)?Windows/.test(rampart.buildPlatform)) {
            testFeature.skip(name, "no fork() on Windows");
            return;
        }
        var dir = root + "/" + name;
        mkdir(dir);
        var t0 = performance.now();
        var r = exec(RAMPART, SELF, "scenario", name, dir, { timeout: 180000 });
        var checks = [];
        String(r.stdout).split("\n").forEach(function (l) {
            if (l.indexOf("CHECK ") === 0) checks.push(JSON.parse(l.substring(6)));
        });
        checks.forEach(function (c) {
            if (testFeature(name + ": " + c.name, c.ok)) passed++;
            else { failed++; printf("    %s\n", c.detail); }
        });
        var died = r.timedOut ? "hung" : r.exitStatus !== 0 ? "exit status " + r.exitStatus :
                   !checks.length ? "made no checks" : "";
        if (died) {
            failed++;
            testFeature(name + ": ran to the end", false);
            printf("    %s\n%s\n", died, String(r.stderr).slice(-800));
        }
        printf("    (%s: %.1f s)\n", name, (performance.now() - t0) / 1000);
        shell("rm -rf '" + dir + "'");
    });
    rmdir(root);
    printf("\n%d passed, %d failed\n", passed, failed);
    process.exit(failed ? 1 : 0);
}
