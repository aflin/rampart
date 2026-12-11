/* connectTimeout is an inactivity timeout on the client: it applies while
   the server waits to read a request or to write a reply, never while a
   handler runs (scriptTimeout governs that). */
rampart.globalize(rampart.utils);
var server = require("rampart-server");
var curl   = require("rampart-curl");

var testFeature = new (require('./test-feature.js'))({
    prefix: "server-timeout",
    onFail: function() { if (!process.env.SERVER_TEST_KEEPGOING) { cleanup(); process.exit(1); } }
});

var port = 8743;
var base = "http://127.0.0.1:" + port;
var CT   = 2;      /* connectTimeout, seconds */
var pid  = 0;

function kill_server(p) {
    if (!p || !kill(p, 0)) return;
    kill(p, 15); sleep(0.5);
    if (kill(p, 0)) { kill(p, 9); sleep(0.2); }
}
function cleanup() { kill_server(pid); }

pid = server.start({
    bind: "127.0.0.1:" + port,
    daemon: true,
    log: false,
    threads: 2,
    connectTimeout: CT,
    scriptTimeout: 30,
    map: {
        "/ok":   function(req) { return {text: "ok"}; },
        "/slow": function(req) { sleep(2.5 * 2); return {text: "slow done"}; }
    }
});
testFeature.waitServer(base + "/ok");

/* Open a raw connection, write `send` (may be empty), then read until the
   server closes it.  Returns {secs, out}; secs is capped by `cap`. */
function raw(send, cap) {
    var t = Date.now();
    var cmd = "timeout " + cap + " bash -c 'exec 3<>/dev/tcp/127.0.0.1/" + port +
              "; printf \"" + send + "\" >&3; cat <&3'";
    /* native Windows: shell() is cmd.exe there, whose `timeout' is another
       program; run the line with (Git for Windows') bash instead */
    var r = /^Windows/.test(rampart.buildPlatform) ? exec("bash", "-c", cmd) : shell(cmd);
    return {secs: (Date.now() - t) / 1000, out: r.stdout};
}

testFeature("handler slower than connectTimeout still replies", function() {
    var r = curl.fetch(base + "/slow", {maxTime: 20});
    return r.status === 200 && r.text === "slow done";
});

testFeature("idle client with no request is dropped after connectTimeout", function() {
    var r = raw("", 10);
    return r.secs >= CT - 0.5 && r.secs < CT + 2;
});

testFeature("client that stops mid-request is dropped after connectTimeout", function() {
    var r = raw("GET /ok HTTP/1.1\\r\\nHost: x\\r\\n", 10);
    return r.out === "" && r.secs >= CT - 0.5 && r.secs < CT + 2;
});

testFeature("idle keep-alive connection is dropped after connectTimeout", function() {
    var r = raw("GET /ok HTTP/1.1\\r\\nHost: x\\r\\n\\r\\n", 10);
    return /ok$/.test(r.out) && r.secs >= CT - 0.5 && r.secs < CT + 2;
});

testFeature("idle keep-alive after a slow handler is dropped after connectTimeout", function() {
    var r = raw("GET /slow HTTP/1.1\\r\\nHost: x\\r\\n\\r\\n", 20);
    return /slow done$/.test(r.out) && r.secs >= 5 + CT - 0.5 && r.secs < 5 + CT + 2;
});

cleanup();
