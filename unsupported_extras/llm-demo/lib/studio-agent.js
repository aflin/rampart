/* One turn of a conversation: ask the model, run the tools it calls (built-in
   web tools, Rampart Studio's image tools and MCP tools), feed the results back,
   until it answers in text.

   The browser holds the conversation and sends all of it with each request,
   so nothing here has to survive between turns.  An assistant message is
   stored as a list of parts:

     {type:"think", r, text}
     {type:"text",  r, text}
     {type:"tool",  r, id, name, args, result, images:[dataUrl], gallery:[{job, file, url}]}

   where `r' numbers the model's replies within the turn.
*/

rampart.globalize(rampart.utils);

var lib = process.scriptPath + "/lib/";
var web = require(lib + "studio-webtools.js");
var mcp = require(lib + "studio-mcp.js");

var REPLY_MAX = 8 * 1024 * 1024; /* characters of one reply from a model */
var APPROVAL_WAIT = 300;        /* seconds before an unanswered prompt is denied */
var MCP_TEXT_MAX = 20000;       /* characters of an MCP result given to the model */
var MCP_IMAGE_MAX = 4;          /* images per result */
var ATTACH_SHOWN = 20000;       /* characters of an attachment shown when it is also in the sandbox */

/* ---- conversation -> OpenAI messages ---- */

function userMessage(m, vision, imageTools) {
    var text = String(m.content || ""), images = [];
    (m.attachments || []).forEach(function (a) {
        if (a.kind == "image") {
            if (vision && /^data:image\//.test(a.data)) images.push(a.data);
            else if (imageTools)
                text += "\n\n[Attached image " + a.name + ": this model cannot see it, but edit_image can change it.]";
            else text += "\n\n[Attached image " + a.name + " omitted: this model cannot see images.]";
        } else {
            /* saved in the code sandbox: a long one is shown in part, the model can read the rest there */
            var body = String(a.text || "");
            if (a.saved && body.length > ATTACH_SHOWN)
                body = body.slice(0, ATTACH_SHOWN) + "\n[... " + (body.length - ATTACH_SHOWN) + " more characters: " +
                       "read the file in the sandbox ...]";
            text += "\n\n<attachment name=\"" + String(a.name).replace(/"/g, "'") + "\">\n" +
                    body + "\n</attachment>";
        }
        if (a.saved) text += "\n[" + a.name + " is saved in the code sandbox as " + a.saved + "]";
    });
    if (!images.length) return { role: "user", content: text };
    return { role: "user", content: [{ type: "text", text: text }].concat(images.map(function (url) {
        return { type: "image_url", image_url: { url: url } };
    })) };
}

/* tool-result images go back to the model as a following user message */
function imageMessage(urls) {
    return { role: "user", content: [{ type: "text", text: "(Images returned by the tool calls above.)" }]
        .concat(urls.map(function (url) { return { type: "image_url", image_url: { url: url } }; })) };
}

function assistantMessages(m, vision, out) {
    var rounds = [], last = null;
    (m.parts || []).forEach(function (p) {
        if (!last || p.r !== last.r) rounds.push(last = { r: p.r, text: "", tools: [] });
        if (p.type == "text") last.text += p.text;
        else if (p.type == "tool") last.tools.push(p);
    });
    var said = false;
    rounds.forEach(function (round) {
        if (!round.tools.length) {
            if (round.text) { out.push({ role: "assistant", content: round.text }); said = true; }
            return;
        }
        said = false;
        out.push({ role: "assistant", content: round.text, tool_calls: round.tools.map(function (t) {
            return { id: t.id, type: "function", function: { name: t.name, arguments: t.args || "{}" } };
        }) });
        var images = [];
        round.tools.forEach(function (t) {
            out.push({ role: "tool", tool_call_id: t.id, content: t.result || "[The tool was not run.]" });
            if (vision) images = images.concat(t.images || []);
        });
        if (images.length) out.push(imageMessage(images));
    });
    if (m.stopped)
        out.push({ role: "assistant", content: "[Stopped by the user.]" });
    else if (!said)
        out.push({ role: "assistant", content: "[No answer.]" });
}

function toMessages(system, messages, vision, imageTools) {
    var out = [];
    var d = new Date().toISOString().slice(0, 10);
    out.push({ role: "system", content: system + "\n\nToday's date is " + d + "." });
    messages.forEach(function (m) {
        if (m.role == "user") out.push(userMessage(m, vision, imageTools));
        else if (m.role == "assistant") assistantMessages(m, vision, out);
    });
    return out;
}

/* drop the oldest turn; false when only the current one is left */
function trimOldestTurn(msgs) {
    var users = [];
    msgs.forEach(function (m, i) {
        if (m.role == "user" && !(Array.isArray(m.content) && /^\(Images returned/.test(m.content[0].text)))
            users.push(i);
    });
    if (users.length < 2) return false;
    msgs.splice(users[0], users[1] - users[0]);
    return true;
}

/* ---- tools ---- */

function toolName(server, tool) {
    return ("mcp__" + server + "__" + tool).replace(/[^A-Za-z0-9_\-]/g, "_").slice(0, 64);
}

/* the tool list for this turn and, per name, how to run it */
function collectTools(opts) {
    var defs = [], route = {};
    if (opts.rampartDocs)               /* Rampart's documentation */
        require(lib + "studio-rampartdocs.js").definitions().forEach(function (d) {
            defs.push(d);
            route[d.function.name] = { docs: true };
        });
    if (opts.sandbox && opts.user)      /* Rampart Studio's code tools, in this chat's sandbox */
        require(lib + "studio-sandboxtools.js").definitions(opts.user, opts.chat).forEach(function (d) {
            defs.push(d);
            route[d.function.name] = { sandbox: true };
        });
    if (opts.images)        /* Rampart Studio's image tools */
        require(lib + "studio-imagetools.js").definitions().forEach(function (d) {
            defs.push(d);
            route[d.function.name] = { images: true };
        });
    if (opts.search)
        web.definitions({ web: true }).forEach(function (d) {
            defs.push(d);
            route[d.function.name] = { web: true };
        });
    opts.servers.forEach(function (s) {
        var off = s.disabledTools || [];
        (s.tools || []).forEach(function (t) {
            if (off.indexOf(t.name) >= 0) return;
            var name = toolName(s.id, t.name);
            if (route[name]) return;
            route[name] = { server: s, tool: t };
            defs.push({ type: "function", function: {
                name: name,
                description: String(t.description || "").slice(0, 4000),
                parameters: t.inputSchema || { type: "object", properties: {} }
            } });
        });
    });
    return { defs: defs, route: route };
}

function mcpClient(conn, server) {
    var sig = JSON.stringify([!!server.restricted, server.transport, server.url, server.headers,
                              server.command, server.args, server.env]);
    var c = conn.mcp[server.id];
    if (c && c.sig !== sig) { c.client.close(); c = null; }
    if (!c) c = conn.mcp[server.id] = { sig: sig, client: mcp.connect(server) };
    return c.client;
}

/* search-like MCP results often hold {url, title} entries: offer them as
   sources, listed under the answer when it names them */
function mcpSources(text, out) {
    var data;
    try { data = JSON.parse(text); } catch (e) { return; }
    var list = Array.isArray(data) ? data : data && (data.results || data.documents || [data]);
    if (!Array.isArray(list)) return;
    list.slice(0, 50).forEach(function (x) {
        if (x && typeof x.url == "string" && /^https?:\/\//i.test(x.url) && x.title)
            out.push({ title: String(x.title), link: x.url, kind: "search" });
    });
}

/* an MCP tools/call result as text for the model, plus any images */
function mcpResult(res) {
    var text = [], images = [], sources = [];
    (res.content || []).forEach(function (c) {
        if (c.type == "text") { text.push(c.text); mcpSources(c.text, sources); }
        else if (c.type == "image" && /^image\/(png|jpeg|gif|webp)$/.test(c.mimeType)) {
            if (images.length < MCP_IMAGE_MAX) {
                images.push("data:" + c.mimeType + ";base64," + c.data);
                text.push("[image " + images.length + "]");
            }
        } else if (c.type == "resource" && c.resource)
            text.push(c.resource.text || "[resource " + c.resource.uri + "]");
        else if (c.type == "resource_link")
            text.push("[resource " + c.uri + "]");
        else
            text.push("[" + c.type + " content]");
    });
    var out = text.join("\n");
    if (!out && res.structuredContent) out = JSON.stringify(res.structuredContent);
    if (out.length > MCP_TEXT_MAX)
        out = out.slice(0, MCP_TEXT_MAX) + "\n[truncated: " + out.length + " characters in all]";
    return { content: out, images: images, sources: sources, error: !!res.isError };
}

/* run one call; done({content, summary, status, images, sources}) */
function execute(conn, turn, call, done) {
    var name = call.function.name, r = turn.route[name], args;
    function fail(msg, status) {
        done({ content: "Error: " + msg, summary: "Error: " + msg, status: status || "error" });
    }
    try { args = JSON.parse(call.function.arguments || "{}"); }
    catch (e) { return fail("arguments were not valid JSON"); }
    if (!r) return fail("unknown tool " + name);

    if (r.images)
        return require(lib + "studio-imagetools.js").run(turn, name, args,
            function () { return current(conn, turn); }, done);
    if (r.sandbox)
        return require(lib + "studio-sandboxtools.js").run(turn, name, args,
            function () { return current(conn, turn); }, done);
    if (r.docs)
        return require(lib + "studio-rampartdocs.js").run(args, done);
    if (r.web) {
        var res = web.run({ web: true }, call, conn.webCache);
        return done({ content: res.content, summary: res.summary, sources: res.sources,
                      status: /^Error:/.test(res.summary) ? "error" : "ok" });
    }
    try {
        mcpClient(conn, r.server).callTool(r.tool.name, args, function (err, result) {
            if (err) return fail(err.message);
            var out = mcpResult(result);
            done({ content: out.content, summary: out.content.slice(0, 2000), images: out.images,
                   sources: out.sources, status: out.error ? "error" : "ok" });
        });
    } catch (e) { fail(e.message); }
}

function label(turn, call) {
    var r = turn.route[call.function.name];
    if (r && r.images) {
        try { return require(lib + "studio-imagetools.js").describe(call.function.name, JSON.parse(call.function.arguments || "{}")); }
        catch (e) {}
    }
    if (r && r.sandbox) {
        try { return require(lib + "studio-sandboxtools.js").describe(call.function.name, JSON.parse(call.function.arguments || "{}")); }
        catch (e) {}
    }
    if (r && r.docs) {
        try { return require(lib + "studio-rampartdocs.js").describe(JSON.parse(call.function.arguments || "{}")); }
        catch (e) {}
    }
    if (r && r.web) {
        try { return web.describe(call.function.name, JSON.parse(call.function.arguments || "{}")); }
        catch (e) {}
    }
    return r && r.server ? r.server.name + ": " + r.tool.name : call.function.name;
}

function needsApproval(turn, call) {
    var r = turn.route[call.function.name];
    if (r && r.sandbox)     /* running code asks first, unless turned off; writing or reading a file does not */
        return (call.function.name === "run_command" || call.function.name === "start_process") &&
               turn.sandboxApproval !== "never" && !turn.allowed[call.function.name];
    if (!r || !r.server) return false;
    if (turn.allowed[call.function.name]) return false;
    var mode = r.server.approval || "ask";
    if (mode == "never") return false;
    if (mode == "readonly") return !r.tool.readOnly;
    return true;
}

/* ---- the loop ---- */

/* tool calls written as text, when the server did not parse them:
     <tool_call><function=NAME><parameter=KEY>value</parameter></function></tool_call>
     <tool_call>{"name": NAME, "arguments": {...}}</tool_call>                      */
var CALL_TEXT = /<tool_call>|<function=/;
var TAIL = 12;          /* kept back while streaming: a marker split across tokens */

function textToolCalls(text, round) {
    var calls = [], m, re = /<tool_call>([\s\S]*?)(?:<\/tool_call>|$)/g;
    while ((m = re.exec(text)) !== null) {
        var body = m[1], name = null, args = {};
        var fm = body.match(/<function=([^>\s]+)>([\s\S]*?)(?:<\/function>|$)/);
        if (fm) {
            name = fm[1];
            var pm, pre = /<parameter=([^>\s]+)>([\s\S]*?)<\/parameter>/g;
            while ((pm = pre.exec(fm[2])) !== null)
                if (pm[2].trim().length) args[pm[1]] = pm[2].trim();
        } else {
            try {
                var j = JSON.parse(body.trim());
                name = j.name;
                args = typeof j.arguments == "string" ? JSON.parse(j.arguments) : (j.arguments || {});
            } catch (e) { name = null; }
        }
        if (name)
            calls.push({ id: "call_" + round + "_t" + calls.length, type: "function",
                         function: { name: name, arguments: JSON.stringify(args) } });
        if (!m[0].length) break;
    }
    return calls;
}

function current(conn, turn) {
    return conn.turn === turn && !turn.cancelled;
}

function send(conn, turn, msg) {
    msg.turn = turn.id;
    conn.send(msg);
}

function finish(conn, turn, extra) {
    if (conn.turn !== turn) return;
    conn.turn = null;
    var sources = web.cited(turn.sources, turn.text);
    if (sources.length) send(conn, turn, { type: "sources", list: sources });
    var msg = { type: "done" };
    for (var k in extra || {}) msg[k] = extra[k];
    send(conn, turn, msg);
}

/* send the part of this reply's text that cannot be tool-call markup */
function pump(conn, turn, all) {
    var k = turn.roundText.search(CALL_TEXT);
    var vis = k < 0 ? turn.roundText : turn.roundText.slice(0, k);
    var upto = (all || k >= 0) ? vis.length : vis.length - TAIL;
    if (upto > turn.sent) {
        send(conn, turn, { type: "text", r: turn.round, text: vis.slice(turn.sent, upto) });
        turn.sent = upto;
    }
    return vis;
}

function runCalls(conn, turn, calls, i, images) {
    if (!current(conn, turn)) return;
    if (i >= calls.length) {
        if (images.length && conn.vision) turn.msgs.push(imageMessage(images));
        turn.round++;
        return ask(conn, turn);
    }
    var call = calls[i];
    send(conn, turn, { type: "tool", r: turn.round, id: call.id, name: call.function.name,
                       label: label(turn, call), args: call.function.arguments || "{}" });

    function result(res) {
        if (!current(conn, turn)) return;
        (res.sources || []).forEach(function (s) { web.addSource(turn.sources, s); });
        send(conn, turn, { type: "tool_result", id: call.id, status: res.status, result: res.content,
                           summary: res.summary, images: res.images || [], gallery: res.gallery || [],
                           files: res.files || [],
                           ms: Math.round(performance.now() - turn.t0) });
        turn.msgs.push({ role: "tool", tool_call_id: call.id, content: res.content });
        runCalls(conn, turn, calls, i + 1, images.concat(res.images || []));
    }

    function go() {
        send(conn, turn, { type: "tool_running", id: call.id });
        /* on a later turn of the event loop, so the browser hears of the
           call before a blocking tool runs and a stop can be seen first */
        setTimeout(function () {
            if (!current(conn, turn)) return;
            turn.t0 = performance.now();
            execute(conn, turn, call, result);
        }, 1);
    }

    if (!needsApproval(turn, call)) return go();

    var timer = setTimeout(function () { decide("deny"); }, APPROVAL_WAIT * 1000);
    function decide(answer) {
        clearTimeout(timer);
        turn.pending = null;
        if (!current(conn, turn)) return;
        if (answer == "always") turn.allowed[call.function.name] = true;
        if (answer == "allow" || answer == "always") return go();
        turn.t0 = performance.now();
        result({ content: "The user did not allow this tool call.", summary: "Not allowed", status: "denied" });
    }
    turn.pending = { id: call.id, decide: decide, timer: timer };
    send(conn, turn, { type: "approve", id: call.id });
}

function ask(conn, turn) {
    var llama = conn.llama;
    var useTools = turn.tools.length && turn.round < turn.maxRounds;
    var error = null;

    turn.roundText = "";
    turn.sent = 0;
    turn.firstToken = 0;

    var params = {};
    for (var k in turn.params) params[k] = turn.params[k];
    if (turn.tools.length) {
        params.tools = turn.tools;
        params.tool_choice = useTools ? "auto" : "none";
    }
    llama.params = params;

    var prompt = turn.msgs;
    if (turn.tools.length && !useTools)
        prompt = prompt.concat([{ role: "user", content: turn.sandbox ?
            "(The limit of " + turn.maxRounds + " tool calls for one message has been reached. Do not call any more " +
            "tools. Say briefly what is done, what is left to do and where things stand, so the user can tell you to " +
            "continue.)" :
            "(The tool-call limit for this question has been reached. Do not call any more " +
            "tools. Answer now from the information above, and say what you could not find.)" }]);

    send(conn, turn, { type: "status", text: turn.round ? "processing results" : "processing" });

    llama.query(prompt,
        function (res) {
            if (res.error) { error = res.error; return; }
            if (res.done || !res.token || !current(conn, turn)) return;
            if (!turn.firstToken) turn.firstToken = Date.now();     /* generation speed, without the prompt */
            turn.size = (turn.size || 0) + res.token.length;
            if (turn.size > REPLY_MAX) {
                send(conn, turn, { type: "error", message: "The reply is too long and was cut off." });
                conn.llama.cancel = true;
                return finish(conn, turn);
            }
            if (res.thinking)
                send(conn, turn, { type: "think", r: turn.round, text: res.token });
            else {
                turn.roundText += res.token;
                pump(conn, turn, false);
            }
        },
        function (res) {
            if (!current(conn, turn)) return;
            error = error || res.error;
            if (error) {
                var text = typeof error == "object" ? (error.message || JSON.stringify(error)) : String(error);
                if (/context/i.test(text + " " + (error.type || ""))) {
                    if (trimOldestTurn(turn.msgs)) {
                        send(conn, turn, { type: "status", text: "context full: dropping the oldest messages" });
                        return ask(conn, turn);
                    }
                    text = "This conversation no longer fits in the model's context. " + text;
                }
                send(conn, turn, { type: "error", message: text });
                return finish(conn, turn);
            }

            var calls = (res.toolCalls || []).filter(function (c) { return c && c.function && c.function.name; });
            if (!calls.length && useTools)
                calls = textToolCalls(turn.roundText, turn.round);
            var vis = pump(conn, turn, true);
            turn.text += vis;

            if (calls.length && useTools) {
                calls.forEach(function (c, i) { if (!c.id) c.id = "call_" + turn.round + "_" + i; });
                turn.msgs.push({ role: "assistant", content: vis, tool_calls: calls });
                return runCalls(conn, turn, calls, 0, []);
            }
            if (!vis.trim() && turn.roundText.length)
                send(conn, turn, { type: "text", r: turn.round,
                                   text: "I couldn't finish within the tool-call limit for one question." });
            var usage = llama.usage;
            if (usage && usage.completion && turn.firstToken) {
                var ms = Date.now() - turn.firstToken;
                if (ms > 0) { usage = JSON.parse(JSON.stringify(usage)); usage.perSecond = usage.completion * 1000 / ms; }
            }
            finish(conn, turn, { usage: usage });
        });
}

/* conn: {send, llama, vision, mcp:{}, webCache:{}, turn}
   opts: {id, messages, system, params, maxRounds, search, servers, allowed, images, user, sandbox,
          sandboxApproval, chat, rampartDocs}
   images, sandbox: offer Rampart Studio's image tools, code tools (in chat's sandbox), as user */
function start(conn, opts) {
    stop(conn);
    var t = collectTools(opts);
    var turn = conn.turn = {
        id: opts.id, round: 0, text: "", sources: [], cancelled: false,
        user: opts.user, conv: opts.messages, made: [], chatId: opts.chat || null, conn: conn,
        sandboxApproval: opts.sandboxApproval, sandbox: !!(opts.sandbox && opts.user),
        msgs: toMessages(opts.system, opts.messages, conn.vision, !!opts.images),
        params: opts.params, maxRounds: opts.maxRounds, tools: t.defs, route: t.route,
        allowed: {}
    };
    (opts.allowed || []).forEach(function (n) { turn.allowed[n] = true; });
    ask(conn, turn);
}

function stop(conn) {
    var turn = conn.turn;
    if (!turn) return;
    turn.cancelled = true;
    if (turn.pending) { clearTimeout(turn.pending.timer); turn.pending = null; }
    if (conn.llama) conn.llama.cancel = true;
    conn.turn = null;
}

function approve(conn, callId, answer) {
    var p = conn.turn && conn.turn.pending;
    if (p && p.id === callId) p.decide(answer);
}

module.exports = { start: start, stop: stop, approve: approve,
                   _test: { toMessages: toMessages, textToolCalls: textToolCalls,
                            trimOldestTurn: trimOldestTurn, mcpResult: mcpResult, toolName: toolName } };
