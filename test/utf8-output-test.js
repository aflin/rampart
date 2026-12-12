/* A JS string leaves rampart as UTF-8.
 *
 * Duktape keeps a character above U+FFFF that was made in JS -- a \u escape
 * pair, JSON.parse, String.fromCharCode -- as two 3-byte surrogates (CESU-8:
 * ED A0 BD ED B8 80 for U+1F600), while the same character read from a file
 * or a socket is the 4-byte UTF-8 form (F0 9F 98 80).  The 6-byte form is not
 * UTF-8, and nothing outside the process reads it: it used to be written to
 * files, sockets, HTTP replies, child processes, databases and hash functions
 * by every path except the printf family and SQL parameters.  A hash of such
 * a string matched no other program's, a file named with one had a name no
 * other program could type, the SQL literal 'x' and the parameter ? stored
 * different bytes for one string, CBOR turned the string into a buffer, and
 * bufferToString(stringToBuffer(s)) came back as mojibake.
 *
 * Every check below compares against the UTF-8 bytes.  The same answers are
 * expected on every platform.
 */
rampart.globalize(rampart.utils);
var rcrypto = require("rampart-crypto");
var server  = require("rampart-server");
var curl    = require("rampart-curl");
var net     = require("rampart-net");

var testFeature = new (require('./test-feature.js'))({
    prefix: "utf8-output",
    onFail: function() { if (!process.env.SERVER_TEST_KEEPGOING) { cleanup(); process.exit(1); } }
});
var must = testFeature.must, mustEq = testFeature.mustEq;

var S   = "a😀b";                 /* held as CESU-8 */
var U8  = "61f09f988062";                   /* the bytes wanted */
var UB  = dehexify(U8);                     /* ... as a buffer */
var US  = bufferToString(UB);               /* ... as a string from outside */
var dir = process.scriptPath + "/tmp-utf8-output";
var port = 8749, base = "http://127.0.0.1:" + port, pid = 0;

function hx(s) { return hexify(typeof s == "string" ? stringToBuffer(s) : s); }
function kill_server(p) {
    if (!p || !kill(p, 0)) return;
    kill(p, 15); sleep(0.5);
    if (kill(p, 0)) { kill(p, 9); sleep(0.2); }
}
function cleanup() { kill_server(pid); rm(dir, {recursive: true, force: true}); }

rm(dir, {recursive: true, force: true});
mkdir(dir);

/* The server starts before anything else is opened: on Windows a daemon is the
   same script run again up to server.start(), so nothing above that line may
   hold files the first run still has open. */
pid = server.start({
    bind: "127.0.0.1:" + port, daemon: true, log: false, threads: 2,
    map: {
        "/ok":     function(req) { return {text: "ok"}; },
        "/text":   function(req) { return {text: S}; },
        "/html":   function(req) { return {html: S}; },
        "/json":   function(req) { return {json: {k: S}}; },
        "/hdr":    function(req) { return {text: "x", headers: {"X-U": S}}; },
        "/put":    function(req) { req.put(S); return {text: null}; },
        "/printf": function(req) { req.printf("%s", S); return {text: null}; },
        "/echo":   function(req) { return {text: hexify(req.body)}; },
        "/echoq":  function(req) { return {text: hexify(stringToBuffer(req.params.k || ""))}; },
        "/echoh":  function(req) { return {text: hexify(stringToBuffer(req.headers["X-U"] || ""))}; },
        "ws:/wsecho": function(req) { if (!req.count) return "welcome"; req.wsSend(hexify(req.body) + "|" + S); return; }
    }
});
testFeature.waitServer(base + "/ok");

testFeature("the test string is the 6-byte form inside JS", function() {
    mustEq(S.length, 4, "length");
    mustEq(US.length, 3, "length of the form read from outside");
});

testFeature("buffers made from a string", function() {
    mustEq(hexify(stringToBuffer(S)), U8, "stringToBuffer");
    mustEq(hexify(S), U8, "hexify(string)");
    mustEq(hexify(new Buffer(S)), U8, "new Buffer(string)");
    mustEq(hexify(Buffer.from(S)), U8, "Buffer.from(string)");
    mustEq(hexify(Buffer.from(S, "utf8")), U8, "Buffer.from(string, 'utf8')");
    mustEq(Buffer.byteLength(S), 6, "Buffer.byteLength");
    var b = Buffer.alloc(6); b.write(S);
    mustEq(hexify(b), U8, "buf.write");
    mustEq(Buffer.from(S).indexOf("😀"), 1, "buf.indexOf(string)");
    mustEq(hexify(new TextEncoder().encode(S)), U8, "TextEncoder");
    mustEq(hexify(bprintf("%s", S)), U8, "bprintf");
    mustEq(sprintf("%s", bufferToString(stringToBuffer(S))), US, "bufferToString(stringToBuffer(s)) is the same text");
});

/* Bytes written by rampart before its output was UTF-8: a surrogate pair
   as two 3-byte sequences.  They are still text, not windows-1252. */
testFeature("bufferToString reads the old 6-byte form as the character", function() {
    var old = dehexify("61eda0bdedb88062");
    mustEq(hexify(stringToBuffer(bufferToString(old))), U8, "bufferToString");
    mustEq(bufferToString(old) === bufferToString(dehexify(U8)), true, "equal to the string from UTF-8 bytes");
    mustEq(hexify(stringToBuffer(toUtf8(old))), U8, "toUtf8");
    mustEq(detectCharset(old).charset, "UTF-8", "detectCharset");
    mustEq(hexify(stringToBuffer(bufferToString(dehexify("ed959c")))), "ed959c", "a 3-byte character starting with ED is untouched");
    mustEq(detectCharset(dehexify("61eda0bd62")).charset, "WINDOWS-1252", "a lone surrogate is not text");
    /* Latin-1 with an accented letter one byte from the end is not cut-off UTF-8 */
    mustEq(hexify(stringToBuffer(bufferToString(dehexify("636166e92e")))), "636166c3a92e", "Latin-1 near the end of the input");
});

testFeature("files: content and names", function() {
    var f = dir + "/a.txt", fh;
    fprintf(f, "%s", S);                       mustEq(hexify(readFile(f)), U8, "fprintf");
    fh = fopen(f, "w"); fwrite(fh, S); fclose(fh); mustEq(hexify(readFile(f)), U8, "fwrite(handle)");
    fwrite(f, S);                              mustEq(hexify(readFile(f)), U8, "fwrite(filename)");
    writeFile(f, S);                           mustEq(hexify(readFile(f)), U8, "writeFile");
    require("fs").writeFileSync(f, S);         mustEq(hexify(readFile(f)), U8, "fs.writeFileSync");
    rmFile(f);

    var fn = dir + "/n-😀.txt";
    fprintf(fn, "x");
    var names = readdir(dir).filter(function(n) { return /^n-/.test(n); });
    mustEq(names.length, 1, "one file made");
    mustEq(hx(names[0]), "6e2df09f98802e747874", "its name on disk");
    must(!!stat(fn), "stat by the JS-made name");
    must(!!stat(dir + "/n-" + bufferToString(dehexify("f09f9880")) + ".txt"), "stat by the UTF-8 name");
    mustEq(bufferToString(readFile(fn)), "x", "readFile by the JS-made name");
    rmFile(fn);
    mustEq(stat(fn), false, "removed");
});

testFeature("hashes and ciphers take the UTF-8 bytes", function() {
    /* printf 'a\xf0\x9f\x98\x80b' | md5sum  (and sha256sum) */
    mustEq(rcrypto.md5(S), "186ca4f1a2d2ac0d5381177c6719713b", "md5 is what md5sum gives");
    mustEq(rcrypto.sha256(S), "6fba5b2ea783ded096fc2444d540ffbdf49168df30993b155b7efb683313f110", "sha256 is what sha256sum gives");
    mustEq(rcrypto.sha1(S), rcrypto.sha1(UB), "sha1");
    mustEq(rcrypto.hash(S, "sha512"), rcrypto.hash(UB, "sha512"), "hash");
    mustEq(rcrypto.hmac("k", S), rcrypto.hmac("k", UB), "hmac data");
    mustEq(rcrypto.hmac(S, "d"), rcrypto.hmac(UB, "d"), "hmac key");
    mustEq(hash(S), hash(UB), "utils.hash");
    mustEq(sprintf("%B", S), sprintf("%B", UB), "base64");
    mustEq(rcrypto.passwd(S, "saltsalt", "sha256").line, rcrypto.passwd(US, "saltsalt", "sha256").line, "passwd");
    /* values taken from an options object, read and popped before use */
    var e = rcrypto.encrypt({pass: "p😀", data: S, cipher: "aes-256-cbc"});
    mustEq(hexify(rcrypto.decrypt({pass: "p" + bufferToString(dehexify("f09f9880")), data: e, cipher: "aes-256-cbc"})), U8, "encrypt/decrypt");
    mustEq(hexify(rcrypto.pbkdf2({pass: S, salt: S, iter: 10, length: 16})),
           hexify(rcrypto.pbkdf2({pass: UB, salt: UB, iter: 10, length: 16})), "pbkdf2");
});

testFeature("child process: arguments, environment, stdin", function() {
    var child = dir + "/child.js";
    fprintf(child, "%s", 'rampart.globalize(rampart.utils);' +
        'printf("%s|%s|%s", hexify(stringToBuffer(process.argv[2]||"")), hexify(stringToBuffer(process.env.U8VAR||"")), hexify(stringToBuffer(fread(stdin, 100))));');
    var r = exec(process.argv[0], {stdin: S, env: {U8VAR: S}, appendEnv: true}, child, S);
    var p = r.stdout.split("|");
    mustEq(p[0], U8, "argument");
    mustEq(p[1], U8, "environment value");
    mustEq(p[2], U8, "stdin");
    /* many converted values alive at once inside one call */
    var args = [], i;
    for (i = 0; i < 1000; i++) args.push("😀" + i);
    fprintf(child, "%s", 'rampart.globalize(rampart.utils);printf("%d %s", process.argv.length - 2, hexify(stringToBuffer(process.argv[2] + process.argv[process.argv.length - 1])));');
    r = exec.apply(null, [process.argv[0], child].concat(args));
    mustEq(r.stdout, "1000 f09f988030f09f9880393939", "1000 arguments");
});

testFeature("JSON and CBOR", function() {
    mustEq(hx(JSON.stringify(S)), "22" + U8 + "22", "JSON.stringify to bytes");
    mustEq(hexify(bprintf("%J", {k: S})), "7b226b223a22" + U8 + "227d", "%J");
    var c = CBOR.encode({k: S});
    must(hexify(c).indexOf("66" + U8) >= 0, "CBOR writes a text string, not a byte string: " + hexify(c));
    mustEq(typeof CBOR.decode(c).k, "string", "and it decodes to a string");
    mustEq(hx(CBOR.decode(c).k), U8, "with the same text");
});

testFeature("query strings", function() {
    mustEq(objectToQuery({k: S}), "k=a%f0%9f%98%80b", "objectToQuery");
    mustEq(sprintf("%U", S), "a%f0%9f%98%80b", "%U");
    mustEq(encodeURIComponent(S), "a%F0%9F%98%80b", "encodeURIComponent");
});

testFeature("lmdb: keys and values", function() {
    var Lmdb = require("rampart-lmdb");
    var l = new Lmdb.init(dir + "/lmdb-json", true, {conversion: "JSON"});
    l.put(null, S, {v: S});
    var all = l.get(null, "", 10), k = Object.keys(all)[0];
    mustEq(hx(k), U8, "key bytes");
    mustEq(hx(all[k].v), U8, "JSON value bytes");
    must(!!l.get(null, S), "found by the JS-made key");
    must(!!l.get(null, US), "found by the UTF-8 key");
    var c = new Lmdb.init(dir + "/lmdb-cbor", true, {conversion: "CBOR"});
    c.put(null, "k", {v: S});
    mustEq(typeof c.get(null, "k").v, "string", "CBOR value comes back as a string");
    mustEq(hx(c.get(null, "k").v), U8, "CBOR value bytes");
    var s = new Lmdb.init(dir + "/lmdb-str", true, {conversion: "String"});
    s.put(null, "k", S);
    mustEq(hx(s.get(null, "k")), U8, "string value bytes");
    l.close(); c.close(); s.close();
});

testFeature("thread clipboard keys", function() {
    rampart.thread.put(S, 7);
    mustEq(rampart.thread.get(S), 7, "by the JS-made key");
    mustEq(rampart.thread.get(US), 7, "by the UTF-8 key");
    rampart.thread.del(S);
});

testFeature("sql: a literal and a parameter store the same bytes", function() {
    var Sql = require("rampart-sql");
    var sql = new Sql.init(dir + "/db", true);
    sql.exec("create table t (k varchar(8), v varchar(32));");
    sql.exec("insert into t values ('param', ?);", [S]);
    sql.exec("insert into t values ('literal', '" + S + "');");
    var m = {};
    sql.exec("select k, v from t;").rows.forEach(function(r) { m[r.k] = r.v; });
    mustEq(hx(m.param), U8, "parameter");
    mustEq(hx(m.literal), U8, "literal in the statement");
    mustEq(sql.exec("select count(*) c from t where v = ?;", [S]).rows[0].c, 2, "both found by parameter");
    mustEq(sql.exec("select count(*) c from t where v = '" + S + "';").rows[0].c, 2, "both found by literal");
    mustEq(hx(Sql.stringFormat("%s", S)), U8, "stringFormat");
    mustEq(hx(Sql.sandr("x", "😀", "axb")), U8, "sandr");
    mustEq(Sql.rex("😀", US).length, 1, "rex finds it in UTF-8 text");
    mustEq(Sql.re2("😀", US).length, 1, "re2 finds it in UTF-8 text");
    sql.close();
});

testFeature("html and markdown", function() {
    var html = require("rampart-html"), cmark = require("rampart-cmark");
    var doc = html.newDocument("<p>" + S + "</p>");
    mustEq(hx(doc.findTag("p").toText()[0]), U8, "parsed text");
    doc.findTag("p").attr("title", S);
    mustEq(hx(doc.findTag("p").getAttr("title")[0]), U8, "attribute value");
    mustEq(hx(cmark.toHtml(S)), "3c703e" + U8 + "3c2f703e0a", "cmark.toHtml");
});

function body(p) { return hexify(curl.fetch(base + p, {maxTime: 10, returnText: false}).body); }
function text(p, o) { o = o || {}; o.maxTime = 10; return curl.fetch(base + p, o).text; }

testFeature("server replies", function() {
    mustEq(body("/text"), U8, "{text:}");
    mustEq(body("/html"), U8, "{html:}");
    mustEq(body("/json"), "7b226b223a22" + U8 + "227d", "{json:}");
    mustEq(hx(curl.fetch(base + "/hdr", {maxTime: 10}).headers["X-U"] || ""), U8, "a header value");
    mustEq(body("/put"), U8, "req.put");
    mustEq(body("/printf"), U8, "req.printf");
});

testFeature("curl requests", function() {
    mustEq(text("/echo", {post: S}), U8, "post string");
    mustEq(text("/echoq", {post: {k: S}}), U8, "post object");
    mustEq(text("/echoq", {get: {k: S}}), U8, "get object");
    mustEq(text("/echoh", {headers: ["X-U: " + S]}), U8, "request header");
    mustEq(text("/echoq?k=" + S), U8, "in the url");
});

/* sockets need the event loop: a raw socket write, then a websocket round trip */
var sock = new net.Socket(), got = "", finished = false;
function finish() {
    if (finished) return;
    finished = true;
    cleanup();
}
sock.on("data", function(d) { got += bufferToString(d); });
sock.on("close", function() {
    testFeature("net socket.write", function() {
        mustEq(got.replace(/^[\s\S]*\r\n\r\n/, ""), U8, "body the server received");
    });
    var ws = net.wsConnect({
        url: "ws://127.0.0.1:" + port + "/wsecho", timeout: 5000, pingInterval: 0,
        callbacks: {
            "message": function(ev) {
                var msg = sprintf("%s", ev.message);
                if (msg == "welcome") { this.wsSend(S); return; }
                var p = msg.split("|");
                testFeature("websocket", function() {
                    mustEq(p[0], U8, "wsSend from the client");
                    mustEq(hx(p[1] || ""), U8, "req.wsSend from the server");
                });
                this.wsClose();
            },
            "close": function() { finish(); }
        }
    });
    ws.setTimeout(8000);
    ws.on("timeout", function() { testFeature("websocket (timeout)", false); finish(); });
});
sock.connect(port, "127.0.0.1", function() {
    sock.write("POST /echo HTTP/1.0\r\nContent-Length: 6\r\n\r\n" + S);
});
