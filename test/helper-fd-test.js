/* A process started by rampart (the sql and python helpers, or a program run
   with exec) must not inherit the connections its parent has open.  If it
   does, a connection the parent closes stays open in the child, and the other
   end is never told: keep-alive requests then hang.

   Each test closes one end of a connection after such a process has started
   and checks that the other end sees the close. */
rampart.globalize(rampart.utils);
var server = require("rampart-server");
var net    = require("rampart-net");
var Sql    = require("rampart-sql");

var testFeature = new (require('./test-feature.js'))({
    prefix: "helper-fd",
    onFail: function() { cleanup(); process.exit(1); }
});

var port = 8751, nport = 8752, pid = 0;
var tmpdir = process.scriptPath + "/tmp-helper-fd";
var db = tmpdir + "/db";

/* first database use in a thread starts a sql_helper; python a py_helper */
function startHelpers(dbpath) {
    var n = new (require("rampart-sql")).connection(dbpath).one("select count(*) n from SYSTABLES").n;
    try { require("rampart-python").import("math").sqrt(4).toValue(); } catch (e) {}
    return n;
}

function rm_rf_dir(path) {
    if (stat('/bin/bash')) { shell("rm -rf '" + path + "'"); return; }
    if (!stat(path)) return;
    readdir(path).forEach(function(f) { try { rmFile(path + "/" + f); } catch (e) {} });
    try { rmdir(path); } catch (e) {}
}

function cleanup() {
    if (pid && kill(pid, 0)) { kill(pid, 15); sleep(0.3); }
    rm_rf_dir(tmpdir);
}

rm_rf_dir(tmpdir);
mkdir(tmpdir);
new Sql.connection(db, true);

pid = server.start({
    bind: "127.0.0.1:" + port, daemon: true, log: false, threads: 1,
    connectTimeout: 1,                  /* closes an idle keep-alive connection */
    map: {
        "/ok":      function(req) { return {text: "ok"}; },
        "/helpers": function(req) { return {text: "n=" + startHelpers(db)}; },
        /* a second rampart: outlives the test's 4 seconds, then exits by itself */
        "/spawn":   function(req) {
            return {text: "pid=" + exec(process.installPathExec, "-gc", "rampart.utils.sleep(6);", {background: true}).pid};
        }
    }
});
testFeature.waitServer("http://127.0.0.1:" + port + "/ok");

/* ---- rampart-server: send a request, then wait for the idle close ---- */
var res = {};
function probe(name, path) {
    var s = new net.Socket(), r = res[name] = {reply: "", closed: false};
    s.on("data", function(d) { r.reply += sprintf("%s", d); });
    s.on("close", function() { r.closed = true; });
    s.connect(port, "127.0.0.1", function() {
        s.write("GET " + path + " HTTP/1.1\r\nHost: x\r\n\r\n");
    });
}
probe("helpers", "/helpers");
probe("spawn", "/spawn");

/* ---- rampart-net: two connections with both ends in this process ---- */
var cli = [], acc = [], cliClosed = [false, false], accClosed = [false, false], helperRows = -1;
var thr = new rampart.thread();         /* kept: its helpers live as long as it does */

function closeAfterHelpers() {
    thr.exec({threadFunc: startHelpers, threadArg: db, callbackFunc: function(n) {
        helperRows = n;
        cli[0].destroy();               /* an outbound connection */
        acc[1].destroy();               /* an accepted connection */
    }});
}

var nsrv = new net.Server();
nsrv.on("connection", function(s) {
    s.on("data", function(d) {          /* the client says which one it is */
        var i = parseInt(sprintf("%s", d));
        acc[i] = s;
        s.on("close", function() { accClosed[i] = true; });
        if (acc[0] && acc[1]) closeAfterHelpers();
    });
});
nsrv.listen(nport, "127.0.0.1", function() {
    [0, 1].forEach(function(i) {
        cli[i] = new net.Socket();
        cli[i].on("close", function() { cliClosed[i] = true; });
        cli[i].connect(nport, "127.0.0.1", function() { cli[i].write("" + i); });
    });
});

setTimeout(function() {
    testFeature("server: idle close after helpers start", function() {
        return /n=\d+/.test(res.helpers.reply) && res.helpers.closed;
    });
    testFeature("server: idle close after a background exec", function() {
        return /pid=\d+/.test(res.spawn.reply) && res.spawn.closed;
    });
    testFeature("net: outbound close seen after helpers start", function() {
        return helperRows > 0 && accClosed[0];
    });
    testFeature("net: accepted close seen after helpers start", function() {
        return helperRows > 0 && cliClosed[1];
    });
    cleanup();
    testFeature.exit();
}, 4000);
