/* A small Model Context Protocol client: tools only, over streamable HTTP or
   stdio.  Nothing here blocks: every call takes a callback(error, result)
   that runs from the server thread's event loop.

     var c = mcp.connect(cfg);          cfg: {transport:"http", url, headers}
     c.listTools(cb);                    or  {transport:"stdio", command,
     c.callTool(name, args, cb);               args, env}
     c.close();
*/

var curl = require("rampart-curl");
var u = rampart.utils;

var PROTOCOL = "2025-06-18";
var REPLY_MAX = 8 * 1024 * 1024;     /* bytes of one reply */
var CLIENT = { name: "rampart-chat", version: "1.0" };

/* parse server-sent events; returns the JSON values of the data lines */
function sseMessages(text) {
    var out = [];
    text.split(/\r?\n\r?\n/).forEach(function (ev) {
        var data = ev.split(/\r?\n/).filter(function (l) { return /^data:/.test(l); })
                     .map(function (l) { return l.replace(/^data: ?/, ""); }).join("\n");
        if (data) { try { out.push(JSON.parse(data)); } catch (e) {} }
    });
    return out;
}

function header(headers, name) {
    name = name.toLowerCase();
    for (var k in headers || {})
        if (k.toLowerCase() == name) return String(headers[k]);
    return "";
}

/* ---- streamable HTTP ---- */
function httpTransport(cfg) {
    var session = "", version = "";

    /* request options; for a restricted server (one a user added) the
       address is checked each time and the connection pinned to it */
    function options(extra) {
        if (cfg.restricted) {
            var v = require(process.scriptPath + "/lib/studio-webtools.js").vetUrl(cfg.url);
            if (v.error) throw new Error(v.error);
            for (var k in v.opts) extra[k] = v.opts[k];
        }
        extra.location = false;
        return extra;
    }

    function post(msg, timeout, cb) {
        var headers = { "Accept": "application/json, text/event-stream" };
        for (var k in cfg.headers || {}) headers[k] = String(cfg.headers[k]);
        if (session) headers["Mcp-Session-Id"] = session;
        if (version) headers["MCP-Protocol-Version"] = version;

        var body = "", done = false, resp = null;
        function finish(err, res) {
            if (done) return;
            done = true;
            cb(err, res, resp);
        }
        /* the reply to our request, if it has arrived */
        function reply() {
            var list;
            if (/event-stream/i.test(header(resp && resp.headers, "content-type")))
                list = sseMessages(body);
            else {
                try { list = [].concat(JSON.parse(body)); } catch (e) { list = []; }
            }
            for (var i = 0; i < list.length; i++)
                if (list[i] && list[i].id === msg.id && (list[i].result !== undefined || list[i].error))
                    return list[i];
            return null;
        }

        try {
            curl.fetchAsync(cfg.url, options({
                postJSON: msg, headers: headers,
                "connect-timeout": 10, "max-time": timeout,
                chunkCallback: function (r) {
                    resp = r;
                    body += u.bufferToString(r.body);
                    if (body.length > REPLY_MAX) {
                        finish(new Error("the server's reply is too large"));
                        return curl.cancel;
                    }
                    /* an event stream may stay open after the reply */
                    if (msg.id !== undefined && reply()) {
                        session = header(r.headers, "mcp-session-id") || session;
                        finish(null, reply());
                        return curl.cancel;
                    }
                }
            }), function (r) {
                resp = r;
                if (!body && r.body) body = u.bufferToString(r.body);
                session = header(r.headers, "mcp-session-id") || session;
                if (!r.status)
                    return finish(new Error(r.errMsg || "could not connect to " + cfg.url));
                if (r.status >= 300) {
                    var e = new Error("HTTP " + r.status + (body ? ": " + body.slice(0, 200) : ""));
                    e.status = r.status;
                    return finish(e);
                }
                if (msg.id === undefined) return finish(null);
                var m = reply();
                finish(m ? null : new Error("no reply from the server"), m);
            });
        } catch (e) { finish(e); }
    }

    return {
        request: function (msg, timeout, cb) { post(msg, timeout, cb); },
        notify: function (msg, cb) { post(msg, 20, function () { cb(); }); },
        setVersion: function (v) { version = v; },
        reset: function () { session = ""; version = ""; },
        hasSession: function () { return !!session; },
        close: function () {
            if (!session) return;
            var headers = { "Mcp-Session-Id": session };
            for (var k in cfg.headers || {}) headers[k] = String(cfg.headers[k]);
            try { curl.fetchAsync(cfg.url, options({ method: "DELETE", headers: headers, "max-time": 5 }), function () {}); }
            catch (e) {}
            session = "";
        }
    };
}

/* ---- stdio ---- */
function stdioTransport(cfg) {
    var child = null, pending = {}, errTail = "";

    function failAll(why) {
        var p = pending;
        pending = {};
        for (var id in p) p[id](new Error(why + (errTail ? ": " + errTail.trim().slice(-400) : "")));
    }

    function write(msg) {
        /* a write fails only once the program has stopped listening; its
           "close" event then reports why, with what it said on stderr */
        try { child.write(JSON.stringify(msg) + "\n"); } catch (e) {}
    }

    function receive(line) {
        var m;
        try { m = JSON.parse(line); } catch (e) { return; }    /* stray output */
        if (m.method !== undefined) {                          /* from the server */
            if (m.id === undefined || !child) return;
            write(m.method == "ping" ? { jsonrpc: "2.0", id: m.id, result: {} }
                  : { jsonrpc: "2.0", id: m.id, error: { code: -32601, message: "not supported" } });
        } else if (pending[m.id]) {
            var cb = pending[m.id];
            delete pending[m.id];
            cb(null, m);
        }
    }

    /* throws if the program cannot be run */
    function start() {
        var me = u.forkpipe(cfg.command,
                            { args: cfg.args || [], env: cfg.env || {}, appendEnv: true });
        child = me;
        errTail = "";
        me.on("data", function () {
            var line;
            while ((line = this.readLine()) !== undefined)
                if (line.trim()) receive(line);
        });
        me.on("stderr", function () {
            errTail = (errTail + u.bufferToString(this.readErr())).slice(-2000);
        });
        me.on("close", function (status) {
            if (child !== me) return;
            child = null;
            failAll("MCP server exited (" + status + ")");
        });
    }

    return {
        request: function (msg, timeout, cb) {
            var timer = setTimeout(function () {
                delete pending[msg.id];
                cb(new Error("no reply within " + timeout + "s" +
                             (errTail ? ": " + errTail.trim().slice(-400) : "")));
            }, timeout * 1000);
            pending[msg.id] = function (err, res) { clearTimeout(timer); cb(err, res); };
            try {
                if (!child) start();
                write(msg);
            } catch (e) {
                delete pending[msg.id];
                clearTimeout(timer);
                cb(e);
            }
        },
        notify: function (msg, cb) { if (child) write(msg); cb(); },
        setVersion: function () {},
        reset: function () {},
        hasSession: function () { return !!child; },
        close: function () {
            if (!child) return;
            var c = child;
            child = null;
            failAll("connection closed");
            c.close();
        }
    };
}

function connect(cfg) {
    var t = cfg.transport == "stdio" ? stdioTransport(cfg) : httpTransport(cfg);
    var nextId = 1, ready = false, waiting = null;

    function raw(method, params, timeout, cb) {
        t.request({ jsonrpc: "2.0", id: nextId++, method: method, params: params || {} }, timeout,
            function (err, m) {
                if (!err && m && m.error) err = new Error(m.error.message || "MCP error " + m.error.code);
                cb(err, m && m.result);
            });
    }

    function init(cb) {
        if (ready && t.hasSession()) return cb();
        if (ready && cfg.transport != "stdio") return cb();    /* server without sessions */
        if (waiting) { waiting.push(cb); return; }
        waiting = [cb];
        function done(err) {
            var w = waiting;
            waiting = null;
            ready = !err;
            w.forEach(function (f) { f(err); });
        }
        t.reset();
        raw("initialize", { protocolVersion: PROTOCOL, capabilities: {}, clientInfo: CLIENT },
            cfg.transport == "stdio" ? 60 : 15,
            function (err, result) {
                if (err) return done(err);
                t.setVersion(result.protocolVersion || PROTOCOL);
                t.notify({ jsonrpc: "2.0", method: "notifications/initialized" }, function () { done(); });
            });
    }

    function call(method, params, timeout, cb, retried) {
        init(function (err) {
            if (err) return cb(err);
            raw(method, params, timeout, function (err, result) {
                if (err && err.status == 404 && !retried) {     /* session expired */
                    ready = false;
                    return call(method, params, timeout, cb, true);
                }
                cb(err, result);
            });
        });
    }

    return {
        listTools: function (cb) {
            var tools = [], pages = 0;
            (function page(cursor) {
                call("tools/list", cursor ? { cursor: cursor } : {}, 30, function (err, r) {
                    if (err) return cb(err);
                    tools = tools.concat(r.tools || []);
                    if (r.nextCursor && ++pages < 20) return page(r.nextCursor);
                    cb(null, tools);
                });
            })();
        },
        callTool: function (name, args, cb) {
            call("tools/call", { name: name, arguments: args }, 300, cb);
        },
        close: function () { ready = false; t.close(); }
    };
}

module.exports = { connect: connect };
