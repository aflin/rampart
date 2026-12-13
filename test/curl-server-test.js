/* make printf et. al. global */
rampart.globalize(rampart.utils);

/* load the http server module */
var server=require("rampart-server");

/* load curl module */
var curl=require("rampart-curl");

/* load crypto module */
var crypto=require("rampart-crypto")


/* sql module can be loaded here (better) or in callback functions (minor check overhead).
     If used to create database, the overhead is not minor, and should be done here rather
     than repeatedly in a callback
*/
var Sql=require("rampart-sql");

var iam = trim(exec('whoami').stdout);

var tmpdir = process.scriptPath + '/tmp-test';
if (!stat(tmpdir)) mkdir(tmpdir);

var sql= new Sql.init(tmpdir+"/testdb",true); /* true means create the database if it doesn't exist */

var pid=0;
/* ******************************************************
    Setup of tables for server callback function tests 
********************************************************* */

/* check if our quicktest table exists.  If not, make it */
var res=sql.exec("select * from SYSTABLES where NAME='quicktest'");
if(res.rows.length==0) {
    res=sql.exec("create table quicktest ( I int, Text varchar(16) );");
    sql.exec("insert into quicktest values(2,'just a test');");
    sql.exec("create index quicktest_I_x on quicktest(I);");
}

function kill_server(pid) {
    if(!pid) return;
    if (!kill(pid, 0)) return;
    kill(pid, 15);
    sleep(0.5);
    if (!kill(pid, 0)) return;
    kill(pid, 9);
    sleep(0.5);
    if (!kill(pid, 0)) return;
    fprintf(stderr, "WARNING: process %d could not be terminated\n", pid);
}

function cleanup() {
    kill_server(pid);
    /* remove generated files */
    if(stat(tmpdir + '/curl-server-test-alog')) rmFile(tmpdir + '/curl-server-test-alog');
    if(stat(tmpdir + '/curl-server-test-elog')) rmFile(tmpdir + '/curl-server-test-elog');
    if(stat(tmpdir + '/coutput')) rmFile(tmpdir + '/coutput');
    if(stat(tmpdir + '/sample-cert.pem')) rmFile(tmpdir + '/sample-cert.pem');
    if(stat(tmpdir + '/sample-key.pem')) rmFile(tmpdir + '/sample-key.pem');
    if(stat(smodPath)) shell("rm -rf '" + smodPath + "'");
    if(stat(tmpdir)) shell("rm -rf '" + tmpdir + "'");
}

var testFeature = new (require('./test-feature.js'))({
    prefix: "curl/serv",
    onFail: function() { cleanup(); process.exit(1); }
});

var cert = tmpdir+'/sample-cert.pem';
var key = tmpdir+'/sample-key.pem';

if(
    !(stat(cert) &&
      stat(key) )
)
{
    var r = crypto.gen_cert({
        country: "US",
        state: "Deleware",
        city: "Wilmington",
        organization: "Sample Co",
        organizationUnit: "Sample Department",
        email: "sample@sample.none",
        name: "sample.none",
        bits: 2048,
        days: 365,
        subjectAltName: ["localhost", "*.localhost"]
    });
    fprintf(key, '%s', r.key);
    fprintf(cert, '%s', r.cert);
}

var smodPath = tmpdir + '/smods';

if(!stat(smodPath))
{
    mkdir(smodPath);
    fprintf(smodPath + "/testmod.js", '%s',
        "module.exports=function(res){return {text:'test'} }\n");

    if(iam == 'root')
    {
        chown({user:"nobody", path: smodPath});
        chown({user:"nobody", path: smodPath + "/testmod.js"});
    }
}

var globalvar1={};
globalvar1.x=99;
globalvar1.myself = globalvar1;

function globalfunc(req) {
    if(globalvar1.x == 99 && globalvar1.myself.myself.x == 99)
        return {text:'ok'};

    return {text: 'fail'};
}
function sendchunk(req){
    var chunk = readFile(req.file, req.chunkIndex * req.chunkSize, req.chunkSize);

    if(req.stat.size > (req.chunkIndex+1) * req.chunkSize)
        req.chunkSend(chunk);
    else
        req.chunkEnd(chunk);
}

/* /drip: 20 small chunks 50ms apart (~1s), so libcurl's progress callback
   is driven by arriving data rather than its idle-wait timers */
function sendchunk_drip(req){
    if(req.chunkIndex < 19)
        req.chunkSend("drip ");
    else
        req.chunkEnd("drip");
}
function driptest(req) {
    return {"txt": sendchunk_drip, chunk: true, chunkDelay: 50};
}

var ctestfile = process.scriptPath + "/wiki_00";

function chunktest(req) {

    req.chunkSize = 32768; //this size is larger than curls write buffer, so it tests our ability to reassemble the chunk
    req.file=ctestfile;
    req.stat= stat(req.file);
    return {
        "txt": sendchunk,
        chunk:  true,
    };
}

pid=server.start(
{
    /* where this server listens is in `listen' below, not here */
    developerMode: true,
    /* only applies if starting as root */
    user: "nobody",

    connectTimeout:20.0, /* how long to wait before client sends a req or server can send a response */
    useThreads: true, /* make server multi-threaded. */
    daemon: true,
    log: true,
    accessLog: tmpdir + '/curl-server-test-alog',
    errorLog:  tmpdir + '/curl-server-test-elog',

    /* sslMinVersion (ssl3|tls1|tls1.1|tls1.2). "tls1.2" is default*/
    // sslMinVersion: "tls1.2",

    notFoundFunc: function(req){
        return {
            status:404,
            text: "notfound"
        }
    },    

    /* **********************************************************
       map urls to functions or paths on the filesystem 
       If it ends in a '/' then matches everything in that path
       except a more specific ('/something.html') path
       ********************************************************** */
    rateLimit: {
        "/limited":      {rate: 5, window: 10, key: "ip"},
        "/fp-limited":   {rate: 3, window: 10, key: "fingerprint"},
        "/ck-limited":   {rate: 3, window: 10, key: "cookie:rltest"},
        "/casc/":        {rate: 8, window: 10, key: "ip"},
        "/casc/tight/":  {rate: 3, window: 10, key: "ip"}
    },
    /* TWO LISTENERS, ONE PROCESS.
     *
     * 8287 is the https server everything below is written against; it
     * keeps the 1.0s scriptTimeout that "server script timeout" relies
     * on.  8288 is plain http with a longer one, and exists for a single
     * case: an async transfer that must be abortable while NOTHING is
     * arriving.  It has to be a separate listener because the two things
     * it needs -- no TLS, and a quiet window of seconds -- are both
     * per-listener, and neither is safe to impose on the tests above.
     *
     * Why no TLS: on an https localhost transfer libcurl arms its own
     * expiries and ticks every few hundred ms regardless, so an abort
     * there lands at about the same moment whether or not the event loop
     * drives an idle multi.  Over plain http nothing ticks in the quiet
     * window unless something makes it, which is what the test checks. */
    listen: [
    {
      bind: "127.0.0.1:8287",
      secure: true,
      sslKeyFile:  key,
      sslCertFile: cert,
      scriptTimeout: 1.0, /* max time to spend in JS */
      map:
      {
        /*
            filesystem mappings are always folders.
             "/tetris"    becomes  "/tetris/
             "./mPurpose" becomes  "./mPurpose/"
        */
        "/":                "./",
        '/global':          globalfunc,
        "/sample":          function(req){return "test";},
        "/modtest/":	    {modulePath:smodPath},
        "/timeout":         function(){
                                for (var i=0;i<1000000000;i++);
                                return("done");
                            },
        "/chunk.txt":       chunktest,
        "/drip":            driptest,
        "/limited":         function(req) { return {text: "ok"}; },
        "/fp-limited":      function(req) { return {text: "ok"}; },
        "/ck-limited":      function(req) { return {text: "ok"}; },
        "/unlimited":       function(req) { return {text: "ok"}; },
        "/casc/normal":     function(req) { return {text: "ok"}; },
        "/casc/tight/a":    function(req) { return {text: "ok"}; },
        /* Slow endpoint for xferCallback prefill-window tests: blocks
         * the server thread for ~500ms before responding. Stays under
         * scriptTimeout (1.0s) so the request completes normally. */
        "/slow":            function(req) { sleep(0.5); return {text: "slow"}; },
        /* Redirect endpoint for xferCallback originalUrl/url tests:
         * 302 → /slow (a 500ms endpoint). With location:true on the
         * curl side the client follows; originalUrl should stay
         * /redirect while url advances to /slow on post-redirect ticks.
         * Redirecting to a fast endpoint (e.g. /sample) leaves no
         * window for a tick on the followed leg. */
        "/redirect":        function(req) {
                                return {status: 302, headers: {Location: "/slow"}, text: ""};
                            }
      }
    },
    {
      /* plain http, and quiet for long enough to tell the two cases
         apart: the handler sleeps 2.5s, so nothing at all comes back
         until then */
      bind: "127.0.0.1:8288",
      scriptTimeout: 5.0,
      map:
      {
        "/quiet":  function(req) { sleep(2.5); return {text: "quiet"}; },
        "/ping":   function(req) { return {text: "ping"}; },
        "/echo":   function(req) {
                       return {text: req.headers["Content-Type"] + "|" +
                                     rampart.utils.bufferToString(req.body)};
                   }
      }
    }
    ]
});

// if daemon==true then we get the pid of the detached process
// otherwise server.start() never returns

/* wait until the forked server is actually accepting connections */
testFeature.waitServer("https://127.0.0.1:8287/sample");
/* the second listener binds separately; wait for it too */
testFeature.waitServer("http://127.0.0.1:8288/ping");

testFeature("server is running", rampart.utils.kill(pid,0) );

testFeature("curl postJSON sends an object or an array as JSON", function() {
    var o = curl.fetch("http://127.0.0.1:8288/echo", {postJSON: {a: 1}});
    var a = curl.fetch("http://127.0.0.1:8288/echo", {postJSON: [{a: 1}, 2]});
    if (o.text == 'application/json|{"a":1}' && a.text == 'application/json|[{"a":1},2]')
        return true;
    console.log(o.text, a.text);
    return false;
});

testFeature("curl secure request/redirect/follow", function() {
    var res=curl.fetch("https://yahoo.com/");
    var res2=curl.fetch({location:true},"https://yahoo.com/");
    if ((res.status == 301|| res.status == 302) && (res2.status == 200 || res2.status > 399) )
        return true;
    console.log(res.status,res2.status);
    return false;
});

testFeature("curl https request localhost --insecure", function() {
    var res=curl.fetch("https://localhost:8287/sample");
    var res2=curl.fetch({insecure:true},"https://localhost:8287/sample");
    if (res.errMsg.length && res2.text == "test")
        return true;
    console.log(res.errMsg,res2.errMsg);
    return false;
});

testFeature("server, global func and copy self ref object", function() {
    var res=curl.fetch({insecure:true},"https://localhost:8287/global");
    if (res.text == "ok")
        return true;
    console.log(res.text);
    return false;
});

testFeature("curl parallel fetch", function() {
    var a="https://localhost:8287/sample";
    var aa=[a,a,a,a,a,a,a,a,a,a];
    var n=0;
    curl.fetch({insecure:true},aa,function(res){
        if(res.text=='test') n++;
    });
    return n == 10;
});

/* connect-to is a curl_slist option: an unresolvable host pinned to
   127.0.0.1 only connects if the pin reached curl (a bare string crashed) */
testFeature("curl connect-to pins a host to an address", function() {
    var res=curl.fetch("http://pinned.invalid:8288/ping",
                       {"connect-to": "pinned.invalid:8288:127.0.0.1:8288", "max-time": 5});
    return res.status == 200 && res.text == "ping";
});

testFeature("curl connect-to accepts an array", function() {
    var res=curl.fetch("http://pinned.invalid:8288/ping",
                       {"connect-to": ["other.invalid:80:127.0.0.1:8288",
                                       "pinned.invalid:8288:127.0.0.1:8288"], "max-time": 5});
    return res.status == 200 && res.text == "ping";
});

testFeature("server modpath", function (){
    var res=curl.fetch({insecure:true},"https://localhost:8287/modtest/testmod.txt");
    return res.status == 200 && res.text == "test";
});

testFeature("server custom not found", function (){
    var res=curl.fetch({insecure:true},"https://localhost:8287/nowhere");
    return res.status == 404 && res.text == "notfound";
});

testFeature("server script timeout", function (){
    var res=curl.fetch({insecure:true},"https://localhost:8287/timeout");
    return res.status == 500;
});

testFeature("server/curl chunking", function(){
    var lastprogsz, res1, res2;
    var coutput = tmpdir + '/coutput'
    var f = fopen(coutput, 'w+');
    var shortsizes=0;
    curl.fetch('https://localhost:8287/chunk.txt',
    {
        insecure:true,

        progressCallback: function(res) {
            lastprogsz=res.progress;
        },

    //    skipFinalRes: true,

        chunkCallback: function(res){
            res2=res.body;
            fprintf(f , '%s', res.body);
            // this should only happen on the last chunk
            if(res.body.length != 32768)
                shortsizes++;
        },

        callback: function(res) {
            res1=res.body
        }
    });

    f.fclose();

    var hash1 = crypto.sha256(readFile(ctestfile));
    var hash2 = crypto.sha256(res1);
    var hash3 = crypto.sha256(readFile(coutput));

    rmFile(coutput);

    return ( hash1 == hash2 && hash2==hash3 && lastprogsz == res1.length && shortsizes==1);
});

/* skipFinalRes must suppress the retained body -- and must do so whether
   or not the server chunk-frames the response.

   It was honoured only for `Transfer-Encoding: chunked'.  Every server
   that sends Content-Length instead (any large file download) accumulated
   the whole body anyway, so a process fetching many large files grew by
   one byte per byte transferred.  The test above cannot catch it: it has
   `skipFinalRes' commented out, so the option had no coverage at all.

   chunkCallback must keep delivering every byte in both cases; what
   skipFinalRes governs is only whether a second copy is kept. */
testFeature("curl skipFinalRes suppresses the body (chunked response)", function() {
    var got=0, body=-1;
    curl.fetch('https://localhost:8287/chunk.txt', {
        insecure:true,
        skipFinalRes: true,
        chunkCallback: function(res){ got += res.body.length; },
        callback: function(res){
            body = (res.body === undefined || res.body === null) ? 0 : res.body.length;
        }
    });
    return (got == stat(ctestfile).size && body === 0);
});

testFeature("curl skipFinalRes suppresses the body (Content-Length response)", function() {
    /* /sample is served with a Content-Length, so GOTCHUNKED stays clear --
       the case that used to accumulate regardless of the flag. */
    var got=0, body=-1;
    curl.fetch('https://localhost:8287/sample', {
        insecure:true,
        skipFinalRes: true,
        chunkCallback: function(res){ got += res.body.length; },
        callback: function(res){
            body = (res.body === undefined || res.body === null) ? 0 : res.body.length;
        }
    });
    return (got > 0 && body === 0);
});

testFeature("curl without skipFinalRes still returns the body", function() {
    var got=0, body=-1;
    curl.fetch('https://localhost:8287/sample', {
        insecure:true,
        chunkCallback: function(res){ got += res.body.length; },
        callback: function(res){ body = res.body ? res.body.length : 0; }
    });
    return (got > 0 && body === got);
});


/* On MSYS/Cygwin, SSL handshakes are slower and prior keepalive connections
   occupy server threads, so async transfers need longer timeouts. */
var isMsys = /Msys/i.test(rampart.buildPlatform);
var asyncTimeout1 = isMsys ? 10000 : 2000;
var asyncTimeout2 = isMsys ? 5000  : 500;

/* ---- rate limiter tests ---- */


testFeature("rate limit: requests within limit pass", function() {
    /* 5 parallel requests, limit is 5/10s — all should pass */
    var urls = [];
    for (var i = 0; i < 5; i++) urls.push("https://127.0.0.1:8287/limited");
    var ok = 0;
    curl.fetch({insecure:true}, urls, function(res) { if (res.status == 200) ok++; });
    return ok === 5;
});

testFeature("rate limit: excess requests get 429", function() {
    /* 5 more — should all be 429 since we just used up the tokens */
    var urls = [];
    for (var i = 0; i < 5; i++) urls.push("https://127.0.0.1:8287/limited");
    var blocked = 0;
    curl.fetch({insecure:true}, urls, function(res) { if (res.status == 429) blocked++; });
    return blocked === 5;
});

testFeature("rate limit: unrated path not affected", function() {
    var res = curl.fetch({insecure:true}, "https://127.0.0.1:8287/unlimited");
    return res.status === 200;
});

testFeature("rate limit: tokens refill over time", function() {
    sleep(3); /* at 0.5 tokens/sec, 3s = 1.5 tokens = 1 request */
    var res = curl.fetch({insecure:true}, "https://127.0.0.1:8287/limited");
    return res.status === 200;
});

testFeature("rate limit: fingerprint key works", function() {
    /* 4 requests with same headers, limit is 3 */
    var n200 = 0, n429 = 0;
    for (var i = 0; i < 4; i++) {
        var res = curl.fetch({insecure:true}, "https://127.0.0.1:8287/fp-limited");
        if (res.status === 200) n200++;
        else if (res.status === 429) n429++;
    }
    return n200 === 3 && n429 === 1;
});

testFeature("rate limit: cookie key, same cookie", function() {
    sleep(2); /* let fp tokens refill a bit */
    var n200 = 0, n429 = 0;
    for (var i = 0; i < 4; i++) {
        var res = curl.fetch({insecure:true, headers: ["Cookie: rltest=user1"]},
                             "https://127.0.0.1:8287/ck-limited");
        if (res.status === 200) n200++;
        else if (res.status === 429) n429++;
    }
    return n200 === 3 && n429 === 1;
});

testFeature("rate limit: different cookie not affected", function() {
    var res = curl.fetch({insecure:true, headers: ["Cookie: rltest=user2"]},
                         "https://127.0.0.1:8287/ck-limited");
    return res.status === 200;
});

testFeature("rate limit: cascading, tight path", function() {
    /* /casc/tight/ has limit 3, and also counts against /casc/ limit 8 */
    var n200 = 0, n429 = 0;
    for (var i = 0; i < 4; i++) {
        var res = curl.fetch({insecure:true}, "https://127.0.0.1:8287/casc/tight/a");
        if (res.status === 200) n200++;
        else if (res.status === 429) n429++;
    }
    /* 3 allowed by /casc/tight/, 4th blocked */
    return n200 === 3 && n429 === 1;
});

testFeature("rate limit: cascading, global exhausted", function() {
    /* /casc/ has 8 tokens. 3 /casc/tight/ requests consumed 3 from /casc/.
       Remaining: 8 - 1 (first entry creation) - 2 (requests 2-3) = 5.
       But time(NULL) granularity may consume an extra token.
       Expect 4-5 allowed, then blocked. */
    var n200 = 0, n429 = 0;
    for (var i = 0; i < 6; i++) {
        var res = curl.fetch({insecure:true}, "https://127.0.0.1:8287/casc/normal");
        if (res.status === 200) n200++;
        else if (res.status === 429) n429++;
    }
    /* at least 4 allowed, at least 1 blocked */
    return n200 >= 4 && n429 >= 1;
});
/* ---- end rate limiter tests ---- */

/* ---- xferCallback tests ---- */

testFeature("xferCallback fires during slow response", function() {
    /* /slow blocks 500ms on the server. At rate=4 (250ms cadence) we
     * expect at least 1 callback fire during the wait. Also confirms
     * the info object has the documented fields. */
    var calls = 0;
    var sawInfo = null;
    var res = curl.fetch("https://localhost:8287/slow", {
        insecure: true,
        xferCallback: function(info) {
            calls++;
            sawInfo = info;
            /* no return — keep going */
        },
        xferCallbackRate: 4
    });
    if (res.text !== "slow") { console.log("body", res.text); return false; }
    if (calls < 1) { console.log("calls", calls); return false; }
    /* Field presence — every documented key should appear. */
    var keys = ["dlNow", "dlTotal", "ulNow", "ulTotal", "elapsed",
                "speedDl", "speedUl", "connectTime", "appConnectTime",
                "headerTime", "httpStatus", "originalUrl", "url"];
    for (var i = 0; i < keys.length; i++) {
        if (!(keys[i] in sawInfo)) {
            console.log("missing field:", keys[i], "info:", sawInfo);
            return false;
        }
    }
    return true;
});

testFeature("xferCallback abort on return-false ends transfer", function() {
    /* /slow normally takes ~500ms. Abort on first tick after 200ms;
     * the transfer should end with libcurl's CURLE_ABORTED_BY_CALLBACK. */
    var t0 = Date.now();
    var res = curl.fetch("https://localhost:8287/slow", {
        insecure: true,
        xferCallback: function(info) {
            if (info.elapsed >= 0.2) return false;   /* abort */
        },
        xferCallbackRate: 10
    });
    var dt = (Date.now() - t0) / 1000;
    if (dt > 1) { console.log("abort too late, elapsed", dt); return false; }
    /* errMsg may be a string (sync fetch) or an array (parallel fetch). */
    var msg;
    if (Array.isArray(res.errMsg)) msg = res.errMsg.join(' ');
    else                           msg = res.errMsg ? String(res.errMsg) : '';
    if (msg.indexOf('aborted by an application callback') < 0) {
        console.log("unexpected errMsg:", msg);
        return false;
    }
    return true;
});

testFeature("xferCallback rate=10 fires more than rate=2", function() {
    /* Same endpoint, two rates; higher rate must produce more calls.
     * /drip trickles data for ~1s: libcurl only promises about one
     * progress call per second while a transfer is idle, so a stalled
     * endpoint cannot tell the two rates apart. */
    var n2 = 0, n10 = 0;
    curl.fetch("https://localhost:8287/drip", {
        insecure: true,
        xferCallback:     function(){ n2++; },
        xferCallbackRate: 2
    });
    curl.fetch("https://localhost:8287/drip", {
        insecure: true,
        xferCallback:     function(){ n10++; },
        xferCallbackRate: 10
    });
    if (n10 <= n2) { console.log("rate not respected: n2=" + n2 + " n10=" + n10); return false; }
    return true;
});

testFeature("xferCallback originalUrl through redirect", function() {
    /* /redirect 302s to /sample. With location:true curl follows the
     * redirect; info.originalUrl stays at /redirect while info.url
     * advances to /sample on the post-redirect tick. */
    var origs = {}, finals = {};
    var res = curl.fetch("https://localhost:8287/redirect", {
        insecure: true,
        location: true,
        xferCallback: function(info) {
            origs[info.originalUrl]  = true;
            finals[info.url]         = true;
        },
        xferCallbackRate: 10
    });
    if (res.text !== "slow") { console.log("body after follow:", res.text); return false; }
    if (!origs["https://localhost:8287/redirect"]) {
        console.log("originalUrl set:", Object.keys(origs));
        return false;
    }
    if (!finals["https://localhost:8287/slow"]) {
        console.log("url set:", Object.keys(finals));
        return false;
    }
    return true;
});

testFeature("xferCallback omitted - no behavior change", function() {
    /* Sanity: fetch without xferCallback returns the same body and
     * status as one with a no-op xferCallback. Catches any silent
     * regression where adding the hook changed the transfer path. */
    var a = curl.fetch("https://localhost:8287/sample", {insecure: true});
    var b = curl.fetch("https://localhost:8287/sample", {
        insecure: true,
        xferCallback: function(){ /* no return, keep going */ }
    });
    return a.status === b.status && sprintf('%s', a.body) === sprintf('%s', b.body);
});

/* ---- end xferCallback tests ---- */

var thr = new rampart.thread();

thr.exec(function() {
    var a="https://localhost:8287/sample";
    var aa=[a,a,a,a,a,a,a,a,a,a];
    var ao = {url:a, insecure:true};
    var aao = [ao,ao,ao,ao,ao,ao,ao,ao,ao,ao];
    var n=0,n2=0;
    curl.fetchAsync({insecure:true},aa,function(res){
        if(res.text=='test') n++;
    }).finally(function(){
        rampart.thread.put("res",n);
    })

    curl.submitAsync(aao,function(res){
        if(res.text=='test') n2++;
    }).finally(function(){
        rampart.thread.put("res2",n2);
    });

});

/* ITS OWN THREAD, AND STARTED LATER.
 *
 * The transfer below runs for over a second and its endpoint holds a
 * server thread for 2.5s, while the test above reads its results with
 * timeouts as short as 500ms.  Run alongside, it made that test flap --
 * measured: 1 failure in 2 runs, against 0 in 3 without it.  So it is
 * kicked off only once those results are in; see the setTimeout below. */
var cancelthr = new rampart.thread();

function startCancelTransfer() {
cancelthr.exec(function() {
    /* ABORT AN ASYNC TRANSFER WHILE NOTHING IS ARRIVING.
     *
     * The blocking test above covers return-false; this is the same
     * thing on fetchAsync, where it used to be impossible.  An async
     * transfer is driven by the event loop, which wakes on socket
     * activity and on timeouts libcurl asks for -- and one waiting on a
     * slow server asks for none, so libcurl never reached its progress
     * tick and the callback was not called until the response arrived.
     *
     * The abort is asked for at 1.2s, and over PLAIN HTTP: libcurl ticks
     * on its own for the first few hundred ms (connect and its early
     * expiries), and on an https transfer it keeps ticking, so an abort
     * asked for early -- or asked for over TLS -- lands at the same
     * moment either way and proves nothing.  Past a second on http,
     * nothing ticks unless the idle multi is driven; /quiet answers at
     * 2.5s, so without that the earliest possible abort is 2.5s. */
    var ct0 = Date.now();
    curl.fetchAsync({
        xferCallback: function(info) {
            if (info.elapsed >= 1.2) return false;   /* abort */
        },
        xferCallbackRate: 10
    }, "http://127.0.0.1:8288/quiet", function(res) {
        rampart.thread.put("cancelms", Date.now() - ct0);
        rampart.thread.put("cancelstatus", res.status);
        rampart.thread.put("cancelmsg",
            Array.isArray(res.errMsg) ? res.errMsg.join(' ')
                                      : String(res.errMsg || ''));
    });
});
}

setTimeout( function(){
    testFeature("fetchAsync & submitAsync in thread w/ finally", function (){
        var res=rampart.thread.get("res", asyncTimeout1);
        var res2=rampart.thread.get("res2", asyncTimeout2);
        return res==10 && res2==10;
    });

    /* those results are in; now the long, quiet one has the box to itself */
    startCancelTransfer();

    testFeature("xferCallback aborts an async transfer during the quiet window", function (){
        /* longer than asyncTimeout1: a run that does NOT abort early
           only finishes at 2.5s, and it should report that rather than
           fail as a missing value */
        var ms  = rampart.thread.get("cancelms",     6000);
        var st  = rampart.thread.get("cancelstatus", 6000);
        var msg = rampart.thread.get("cancelmsg",    6000);
        /* /quiet answers at 2.5s; the abort was asked for at 1.2s, so a
           run that only aborts when the response arrives is unmistakable */
        if (!(ms < 1900)) {
            console.log("async abort too late:", ms, "ms status", st, msg);
            return false;
        }
        if (st) {
            console.log("expected no http status after an abort, got", st);
            return false;
        }
        if (String(msg).indexOf('aborted by an application callback') < 0) {
            console.log("unexpected errMsg:", msg);
            return false;
        }
        return true;
    });

    cleanup();
    testFeature.exit();
}, 2);
