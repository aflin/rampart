/* The auth module under simultaneous requests: the login lockout must hold,
   and a one-time token must work exactly once.

   Each "request" is a thread calling the auth app's functions, all released
   at the same moment. */
rampart.globalize(rampart.utils);

var crypto = require("rampart-crypto");
var Lmdb = require("rampart-lmdb");

/* Native Windows: a daemon server.start() starts a new rampart that runs
   this script again up to that call -- here with a different pid, so a
   different workdir, and the tests before it run twice.  So there the
   daemons are started by a separate run of this script that only starts
   one (and its relaunch, the same): `--windows-daemon which workdir port'. */
var NATIVE_WIN = /^(?:[^;]*; *)?Windows/.test(rampart.buildPlatform);
if (NATIVE_WIN && process.argv[2] === "--windows-daemon") {
    var workdir = process.argv[4], port = parseInt(process.argv[5]);
    var HITS = workdir + "/token-hits";
    var serverConf = { dataRoot: workdir, serverRoot: workdir, authModConf: workdir + "/auth-conf.js" };
    printf("%d\n", require("rampart-server").start(serverOptions(process.argv[3])));
    process.exit(0);
}

/* the daemon servers' options, for the run that starts them */
function serverOptions(which) {
    if (which === "oauth")
        return { bind: "127.0.0.1:" + port, daemon: true, useThreads: true,
                 accessLog: workdir + "/access.log", errorLog: workdir + "/error.log",
                 map: { "/token": tokenEndpoint } };
    return { bind: "127.0.0.1:" + (port + 1), daemon: true, useThreads: true,
             accessLog: workdir + "/web-access.log", errorLog: workdir + "/web-error.log",
             map: { "/apps/": { modulePath: workdir + "/apps" } } };
}

/* start a daemon server; its pid */
function startDaemon(which) {
    if (!NATIVE_WIN)
        return require("rampart-server").start(serverOptions(which));
    var r = exec(process.argv[0], process.argv[1], "--windows-daemon", which, workdir, String(port));
    return parseInt(r.stdout);
}

var testFeature = new (require('./test-feature.js'))({ prefix: "auth atomic" });
var must = testFeature.must, mustEq = testFeature.mustEq;

var workdir = process.scriptPath + "/tmp-auth-atomic-" + process.getpid();
/* the source tree's web_server: beside test/, or two up when this is run from
   a build directory's src/.  Otherwise the installed one. */
var apps = process.scriptPath + "/../web_server/apps";
if (!stat(apps)) apps = process.scriptPath + "/../../web_server/apps";
if (!stat(apps)) apps = process.installPath + "/web_server/apps";

shell("rm -rf '" + workdir + "'");
mkdir(workdir);
fprintf(workdir + "/auth-conf.js", '%s',
    'module.exports = {\n' +
    '    lockoutAttempts: 5, lockoutWindow: 300, lockoutDuration: 900,\n' +
    '    minPasswordLength: 8,\n' +
    '    oauth: { test: { plugin: "generic", clientId: "id", clientSecret: "secret",\n' +
    '        authorizeUrl: "http://127.0.0.1:1/authorize", tokenUrl: "TOKENURL",\n' +
    '        userInfoUrl: "http://127.0.0.1:1/me", callbackUrl: "http://127.0.0.1/cb" } }\n' +
    '};\n');

var port = 21000 + process.getpid() % 20000;
var conf = readFile(workdir + "/auth-conf.js", { returnString: true });
fprintf(workdir + "/auth-conf.js", '%s', conf.replace("TOKENURL", "http://127.0.0.1:" + port + "/token"));

/* globals are copied into the threads */
var serverConf = { dataRoot: workdir, serverRoot: workdir, authModConf: workdir + "/auth-conf.js" };
var AUTH = apps + "/auth.js";
var PLUGIN = apps + "/auth-plugins/generic.js";
var HITS = workdir + "/token-hits";

var auth = require(AUTH);

function db() {
    var l = new Lmdb.init(workdir + "/auth", true, { conversion: "json" });
    ["users", "lockouts", "resets", "verifications", "oauth_states"].forEach(function (n) { l.openDb(n, true); });
    return l;
}

/* what a thread does: wait for the others, then make one request */
function request(a) {
    var out;
    try {
        var auth = require(AUTH);
        auth.init();
        rampart.thread.put(a.ready, 1);
        while (rampart.thread.get(a.key) === undefined) sleep(0.001);
        out = global[a.fn](auth, a);
    } catch (e) { out = { error: "thrown: " + e.message }; }
    rampart.thread.put(a.result, out === undefined ? {} : out);
}

/* call the global function `fn' (auth, arg) in n threads at once; arg gets
   .i.  Returns their results. */
var round = 0;
function together(n, fn, arg) {
    var key = "go" + (++round), threads = [], i;
    for (i = 0; i < n; i++) {
        var a = { key: key, i: i, fn: fn, ready: key + "-ready-" + i, result: key + "-result-" + i };
        for (var k in arg) a[k] = arg[k];
        var t = new rampart.thread();
        threads.push(t);
        t.exec(request, a);
    }
    var end = performance.now() + 60000;
    function wait(name) {
        while (rampart.thread.get(name) === undefined) {
            if (performance.now() > end) throw new Error("timed out waiting for the threads");
            sleep(0.002);
        }
        return rampart.thread.get(name);
    }
    for (i = 0; i < n; i++) wait(key + "-ready-" + i);
    rampart.thread.put(key, 1);
    var results = [];
    for (i = 0; i < n; i++) results.push(wait(key + "-result-" + i));
    threads.forEach(function (t) { t.close(); });
    return results;
}

function count(results, test) { return results.filter(test).length; }
function checked(r) { return r.error === "invalid credentials"; }
function locked(r) { return r.error === "account temporarily locked"; }
function ok(r) { return !!r.ok; }

function reset(auth, a) {
    var r = auth.completePasswordReset(a.token, "new-password-" + a.i);
    return { ok: !!r.ok, error: r.error, i: a.i };
}

function verify(auth, a) {
    var r = auth.verifyEmail(a.token);
    return { ok: !!r.ok, error: r.error };
}

function callback(auth, a) {
    var plugin = require(PLUGIN);
    plugin.init(require(serverConf.authModConf), auth);
    /* The token endpoint here answers {}, which the plugin reports on stderr
       for the one callback that gets that far.  That is expected: send this
       thread's stderr to a file, to keep it off the terminal. */
    var keep = global.stderr, r;
    global.stderr = fopen(workdir + "/plugin-stderr", "a");
    try {
        r = plugin.endpoints["/oauth/test/callback"]({ query: { code: "c", state: a.state }, cookies: {} });
    } finally {
        fclose(global.stderr);
        global.stderr = keep;
    }
    return { status: r.status };
}

function guess(auth, a) {
    var r = auth.login(a.user, a.password);
    return { ok: !!r.ok, error: r.error };
}

function user(name) {
    var r = auth.createUser({ username: name, password: "right-password" });
    must(r.ok, "createUser: " + r.error);
}

testFeature("5 failures in turn lock the account", function () {
    user("serial");
    for (var i = 0; i < 5; i++) mustEq(auth.login("serial", "wrong-guess").error, "invalid credentials", "guess " + i);
    mustEq(auth.login("serial", "right-password").error, "account temporarily locked", "then");
});

testFeature("the right password as the 5th try is let in, and clears the count", function () {
    user("fifth");
    for (var j = 0; j < 3; j++) {
        for (var i = 0; i < 4; i++) auth.login("fifth", "wrong-guess");
        must(auth.login("fifth", "right-password").ok, "round " + j);
    }
});

testFeature("of 24 guesses at once, at most 5 have the password checked", function () {
    for (var n = 0; n < 3; n++) {
        user("burst" + n);
        var res = together(24, "guess", { user: "burst" + n, password: "wrong-guess" });
        mustEq(count(res, function (r) { return !checked(r) && !locked(r); }), 0, "unexpected replies");
        must(count(res, checked) <= 5, count(res, checked) + " passwords were checked");
        mustEq(auth.login("burst" + n, "right-password").error, "account temporarily locked", "locked after");
    }
});

testFeature("the same for a user that does not exist", function () {
    var res = together(24, "guess", { user: "nobody-here", password: "wrong-guess" });
    must(count(res, checked) <= 5, count(res, checked) + " were checked");
    mustEq(count(res, checked) + count(res, locked), 24, "replies");
});

testFeature("a password reset token works once", function () {
    var l = db();
    for (var n = 0; n < 6; n++) {
        user("reset" + n);
        l.put("resets", "token" + n, { username: "reset" + n, expires: Math.floor(Date.now() / 1000) + 600 });
        var res = together(12, "reset", { token: "token" + n });
        mustEq(count(res, ok), 1, "successful resets");
        var winner = res.filter(ok)[0].i;
        must(auth.login("reset" + n, "new-password-" + winner).ok, "the winner's password works");
    }
});

testFeature("an email verification token works once", function () {
    var l = db();
    for (var n = 0; n < 10; n++) {
        user("verify" + n);
        l.put("verifications", "vtoken" + n, { username: "verify" + n, expires: Math.floor(Date.now() / 1000) + 600 });
        var res = together(12, "verify", { token: "vtoken" + n });
        mustEq(count(res, ok), 1, "successful verifications");
    }
});

/* the OAuth provider's token endpoint: counts how often it is asked */
function tokenEndpoint() {
    fprintf(HITS, true, "hit\n");
    return { json: {} };
}

testFeature("an OAuth state is accepted once", function () {
    var pid = startDaemon("oauth");
    try {
        testFeature.waitServer("http://127.0.0.1:" + port + "/token");
        fprintf(HITS, '%s', "");
        var l = db(), rounds = 10;
        for (var n = 0; n < rounds; n++) {
            l.put("oauth_states", "state" + n, { provider: "test", returnTo: "/", expires: Math.floor(Date.now() / 1000) + 600 });
            var res = together(12, "callback", { state: "state" + n });
            mustEq(count(res, function (r) { return r.status !== 302; }), 0, "replies");
        }
        var hits = readFile(HITS, { returnString: true }).split("\n").filter(Boolean).length;
        mustEq(hits, rounds, "codes exchanged for " + rounds + " states");
        var said = readFile(workdir + "/plugin-stderr", { returnString: true }).split("\n").filter(Boolean);
        mustEq(said.length, rounds, "one report per state: " + said.join(" | "));
        must(said.every(function (s) { return /no access_token or id_token in response/.test(s); }), "reports: " + said.join(" | "));
    } finally {
        kill(pid, 15);
    }
});

/* ---- creating users, and expired records ---- */

function create(auth, a) {
    var r = auth.createUser({ username: a.user, password: "password-of-" + a.i });
    return { ok: !!r.ok, error: r.error, i: a.i };
}

function oauth(auth, a) {
    var r = auth.createOAuthSession({ username: a.user, name: "N", authMethod: "google" });
    return { ok: !!r.ok, error: r.error };
}

testFeature("one of many simultaneous requests creates a user", function () {
    for (var n = 0; n < 4; n++) {
        var res = together(12, "create", { user: "newuser" + n });
        mustEq(count(res, ok), 1, "created");
        mustEq(count(res, function (r) { return r.error === "user already exists"; }), 11, "refused");
        var winner = res.filter(ok)[0].i;
        must(auth.login("newuser" + n, "password-of-" + winner).ok, "the creator's password works");
    }
});

testFeature("simultaneous first logins through OAuth all succeed", function () {
    for (var n = 0; n < 4; n++) {
        var res = together(12, "oauth", { user: "oauthuser" + n });
        mustEq(count(res, ok), 12, "sessions: " + JSON.stringify(res.filter(function (r) { return !r.ok; })[0]));
    }
});

testFeature("cleanupExpired removes every expired record and no other", function () {
    var l = db(), ts = Math.floor(Date.now() / 1000), past = ts - 100000, future = ts + 100000;
    var dbs = [null, "resets", "verifications", "oauth_states"];
    dbs.forEach(function (n) {
        for (var i = 0; i < 20; i++) {
            l.put(n, "old" + i, { expires: past });
            l.put(n, "zlive" + i, { expires: future });
        }
    });
    for (var i = 0; i < 20; i++) {
        l.put("lockouts", "old" + i, { attempts: 5, firstAttempt: past, lockedUntil: past });
        l.put("lockouts", "zlive" + i, { attempts: 5, firstAttempt: ts, lockedUntil: future });
        l.put("lockouts", "email:old" + i, { lastSent: past });
        l.put("lockouts", "email:zlive" + i, { lastSent: ts });
    }
    auth.cleanupExpired();
    dbs.concat(["lockouts"]).forEach(function (n) {
        var keys = Object.keys(l.get(n, "", "*"));
        var old = keys.filter(function (k) { return /^(email:)?old/.test(k); }).length;
        var live = keys.filter(function (k) { return /^(email:)?zlive/.test(k); }).length;
        mustEq(old, 0, "expired left in " + n);
        mustEq(live, n === "lockouts" ? 40 : 20, "live kept in " + n);
    });
});

/* ---- an empty token is no token ---- */

/* rampart-lmdb's get() with an empty key returns the first record, so every
   lookup by something the client sent has to refuse it */
testFeature("empty or missing tokens and names match nothing", function () {
    var l = db(), later = Math.floor(Date.now() / 1000) + 600;
    user("victim");
    l.put("resets", "the-victims-secret-token", { username: "victim", expires: later });
    l.put("verifications", "another-secret", { username: "victim", expires: later });
    ["", undefined, null].forEach(function (t) {
        must(!auth.completePasswordReset(t, "attackers-password").ok, "reset with " + JSON.stringify(t));
        must(!auth.verifyEmail(t).ok, "verification with " + JSON.stringify(t));
    });
    must(!auth.login("victim", "attackers-password").ok, "the password was not changed");
    mustEq(auth.getUser(""), null, "getUser");
    mustEq(auth.login("", "right-password").error, "invalid credentials", "login with no name");
    auth.logout("", {});
    auth.deleteSession("");
    must(l.get("resets", "the-victims-secret-token"), "the real token is still there");
    must(auth.completePasswordReset("the-victims-secret-token", "victims-new-password").ok, "and works");
});

testFeature("an empty reset token over HTTP changes nothing", function () {
    var server = require("rampart-server"), curl = require("rampart-curl");
    var apps = workdir + "/apps", web = port + 1, base = "http://127.0.0.1:" + web;
    mkdir(apps);
    fprintf(apps + "/auth.js", '%s', 'module.exports = require(' + JSON.stringify(AUTH) + ');\n');
    var r = auth.createUser({ username: "webvictim", password: "right-password", email: "v@example.com" });
    must(r.ok, r.error);
    var pid = startDaemon("web");
    try {
        testFeature.waitServer(base + "/apps/auth/login");
        /* what anyone can do: ask for a reset of somebody else's password */
        curl.fetch(base + "/apps/auth/request-reset", { post: "username=webvictim" });
        var l = db(), pending = Object.keys(l.get("resets", "", "*")).length;
        must(pending >= 1, "a reset is pending");
        var res = curl.fetch(base + "/apps/auth/do-reset?token=",
                             { post: "token=&newPassword=attackers-password&confirmPassword=attackers-password" });
        mustEq(res.status, 200, "the page answers");
        must(!auth.login("webvictim", "attackers-password").ok, "the attacker's password does not work");
    } finally {
        kill(pid, 15);
    }
});

shell("rm -rf '" + workdir + "'");
testFeature.exit();
