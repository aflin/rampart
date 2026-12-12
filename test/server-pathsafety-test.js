/* A URL must reach only the file it names, under the directory mapped.
 *
 * Found by comparing Linux and native Windows: Windows takes a backslash as
 * a second path separator, so "/..\secret.txt" and "/..%5csecret.txt" walked
 * out of the document root and were served.  It also opens one file under
 * many names -- another letter case, an 8.3 short name ("LONGNA~1.HTM"), a
 * trailing dot or space, an NTFS stream ("file.txt::$DATA"), a device name
 * ("nul") -- so a rule keyed on the path could be stepped around.
 *
 * The answers below are the same on every platform: nothing outside the
 * root is ever served, and a name that is not the file's own spelling is
 * not found.
 */
rampart.globalize(rampart.utils);
var server = require("rampart-server");
var curl   = require("rampart-curl");

var testFeature = new (require('./test-feature.js'))({
    prefix: "server-pathsafety",
    onFail: function() { if (!process.env.SERVER_TEST_KEEPGOING) { cleanup(); process.exit(1); } }
});
var must = testFeature.must, mustEq = testFeature.mustEq;

var port = 8748, base = "http://127.0.0.1:" + port;
var pid = 0;
var dir = process.scriptPath + "/tmp-pathsafety";

function kill_server(p) {
    if (!p || !kill(p, 0)) return;
    kill(p, 15); sleep(0.5);
    if (kill(p, 0)) { kill(p, 9); sleep(0.2); }
}
function cleanup() { kill_server(pid); rm(dir, {recursive: true, force: true}); }

rm(dir, {recursive: true, force: true});
mkdir(dir + "/html/sub");
mkdir(dir + "/mods");
writeFile(dir + "/secret.txt", "TOPSECRET-OUTSIDE-ROOT");
writeFile(dir + "/html/index.html", "INDEX");
writeFile(dir + "/html/file.txt", "FILE-CONTENT");
writeFile(dir + "/html/longname-document.html", "LONGNAME");
writeFile(dir + "/html/sub/inner.txt", "INNER");
writeFile(dir + "/mods/hello.js", "module.exports = function(req) { return {text: 'MODULE-RAN'}; };\n");

pid = server.start({
    bind: "127.0.0.1:" + port,
    daemon: true,
    log: false,
    threads: 2,
    map: {
        "/":      dir + "/html",
        "/mod/":  {modulePath: dir + "/mods"},
        "/ok":    function(req) { return {text: "ok"}; }
    }
});
testFeature.waitServer(base + "/ok");

/* the path exactly as written: curl would otherwise fold "/../" itself */
function get(path) {
    var r = curl.fetch(base + path, {"path-as-is": true, maxTime: 10});
    return {status: r.status, text: r.text || ""};
}

testFeature("the files are served under their own names", function() {
    mustEq(get("/file.txt").text, "FILE-CONTENT", "/file.txt");
    mustEq(get("/index.html").text, "INDEX", "/index.html");
    mustEq(get("/").text, "INDEX", "/");
    mustEq(get("/sub/inner.txt").text, "INNER", "/sub/inner.txt");
    mustEq(get("/sub/../file.txt").text, "FILE-CONTENT", "a .. that stays inside");
    mustEq(get("/longname-document.html").text, "LONGNAME", "the long name");
    mustEq(get("/mod/hello").text, "MODULE-RAN", "the module");
});

testFeature("no path leaves the document root", function() {
    ["/../secret.txt", "/..%2fsecret.txt", "/%2e%2e/secret.txt", "/%2e%2e%2fsecret.txt",
     "/sub/../../secret.txt", "/sub/..%2f..%2fsecret.txt", "/sub/%2e%2e/%2e%2e/secret.txt",
     "/..\\secret.txt", "/..%5csecret.txt", "/sub/..%5c..%5csecret.txt", "/sub\\..\\..\\secret.txt",
     "/..%5c..%5c..%5c..%5cWindows%5cwin.ini", "/....//secret.txt", "/..;/secret.txt", "/.%2e/secret.txt",
     "/mod/../secret.txt", "/mod/..%5csecret.txt", "/mod/..%2f..%2fhtml/file.txt"
    ].forEach(function(p) {
        var r = get(p);
        must(!/TOPSECRET/.test(r.text), p + " served the file outside the root");
        must(r.status !== 200 || !/\[fonts\]|for 16-bit/i.test(r.text), p + " served a system file");
    });
});

testFeature("an absolute or drive path in the URL is not a way in", function() {
    ["/C:/Windows/win.ini", "/C:%5cWindows%5cwin.ini", "//C:/Windows/win.ini", "/%43:/Windows/win.ini",
     "/C%3a/Windows/win.ini", "//etc/passwd", "/%2fetc%2fpasswd", "/../../../../../../etc/passwd"
    ].forEach(function(p) {
        var r = get(p);
        must(r.status !== 200 || !/\[fonts\]|for 16-bit|root:.*:0:0:/i.test(r.text), p + " served a system file");
    });
});

testFeature("another spelling of a name is not that file", function() {
    ["/FILE.TXT", "/File.Txt", "/INDEX.HTML", "/SUB/inner.txt", "/sub/INNER.TXT",     /* letter case */
     "/LONGNA~1.HTM", "/longna~1.htm",                                                 /* 8.3 short name */
     "/file.txt.", "/file.txt..", "/file.txt%20", "/file.txt%20%20", "/sub./inner.txt", /* trailing dot, space */
     "/file.txt::$DATA", "/file.txt:$DATA", "/index.html::$DATA", "/sub::$INDEX_ALLOCATION/inner.txt",  /* streams */
     "/sub%5cinner.txt",                 /* backslash (encoded: the client library rewrites a raw one) */
     "/file.tx?", "/file.t*", "/file.txt%09"                                         /* wildcards, control */
    ].forEach(function(p) {
        var r = get(p);
        must(r.status !== 200, p + " answered " + r.status + " with '" + r.text.substring(0, 30) + "'");
    });
});

testFeature("device names are not opened", function() {
    ["/nul", "/NUL", "/con", "/aux", "/aux.txt", "/prn", "/com1", "/lpt1", "/sub/nul", "/nul.txt", "/conin$", "/conout$"
    ].forEach(function(p) {
        var r = get(p);
        must(r.status !== 200, p + " answered " + r.status);
    });
    mustEq(get("/ok").text, "ok", "the server still answers");
});

testFeature("a module is run only by its own name", function() {
    /* (a module route ignores the extension by design: "/mod/hello.x" runs hello) */
    ["/mod/HELLO", "/mod/Hello", "/mod/hello%20", "/mod/HELLO.JS", "/mod/hellO"
    ].forEach(function(p) {
        var r = get(p);
        must(!/MODULE-RAN/.test(r.text), p + " ran the module");
    });
    mustEq(get("/mod/hello").text, "MODULE-RAN", "its own name still does");
});

cleanup();
testFeature.exit();
