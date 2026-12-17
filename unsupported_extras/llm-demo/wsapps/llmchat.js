/*  llmchat.js — the chat websocket, at ws(s)://host/wsapps/llmchat.js

    The browser holds the conversation and sends it with each question; this
    script streams the reply back.  The tool loop is lib/studio-agent.js,
    the built-in web tools lib/studio-webtools.js, the MCP client
    lib/studio-mcp.js, and the models are listed in lib/studio-models.js.

    From the browser (JSON):
      {cmd:"model", model}                      -> {type:"model", ...}
      {cmd:"model_select", model}               the user's choice, saved
      admins, and users who may add models: {cmd:"model_mine"},
              {cmd:"model_add", model}, {cmd:"model_remove", model}
      {cmd:"chat", turn, model, messages, options}
      {cmd:"approve", id, answer:"allow"|"always"|"deny"}
      {cmd:"sandbox_procs", conv} -> {type:"sandbox_procs", conv, list}   (also sent as they change)
      {cmd:"sandbox_stop", conv, id}            stop a background process of the chat's sandbox
      {cmd:"cancel"}
      {cmd:"title", model, conv, text}          -> {type:"title", conv, title}
      {cmd:"settings"}                          -> {type:"settings", ...}
      {cmd:"mcp_select", server, on}            the user's choice, saved
      users who may add servers: {cmd:"mcp_mine"}, {cmd:"mcp_add", server},
              {cmd:"mcp_remove", server}, {cmd:"mcp_test", server}
      admins: {cmd:"admin_get"}, {cmd:"admin_save", settings},
              {cmd:"mcp_test", server}

    This path must stay in protectedPaths (auth-conf.js): req.userAuth is
    the only thing that says who is asking.
*/

rampart.globalize(rampart.utils);

var lib = process.scriptPath + "/lib/";
var agent = require(lib + "studio-agent.js");
var store = require(lib + "studio-store.js");
var mcp = require(lib + "studio-mcp.js");
var llms = require(lib + "studio-llm.js");
var images = require(lib + "studio-images.js");   /* Rampart Studio's images, if installed */
var sandbox = require(lib + "studio-sandbox.js"); /* Rampart Studio's code sandbox (Linux) */
var docs = require(lib + "studio-rampartdocs.js"); /* Rampart's documentation, for the model */

/* the rampart_docs tool, and what the model is told about it */
var DOCS_PROMPT = "Rampart: this chat runs on Rampart (rampart.dev), a server-side JavaScript runtime that is not " +
    "Node.js: different engine, module system, threading and built-ins, and no npm packages. Whenever a question " +
    "or a task involves Rampart (rampart scripts, its modules, its web server, its SQL and search, or code to run " +
    "with rampart), read its documentation with the rampart_docs tool before answering or writing code: first the " +
    "overview (rampart_docs with no arguments), then the sections it points to (where the overview shows a grep command, use rampart_docs: search " +
    "for a name, file and section for a heading). Do not guess Rampart's APIs or assume Node.js ones.";

function offerDocs() {
    return store.settings().rampartDocs !== false && docs.available();
}

/* may this user have the code tools now: allowed by the administrator, and bubblewrap works here */
function mayCode(req) {
    return sandbox.mayUse(req.userAuth) && sandbox.probe().ok;
}

function isAdmin(req) {
    return !!req.userAuth && req.userAuth.authLevel === 0;
}

/* may this user add MCP servers of their own? */
function mayAddMcp(req) {
    return isAdmin(req) || !!store.settings().userMcp;
}

/* the MCP servers open to this user: those the administrator shares with
   them, which may be anywhere or a program on this machine, and, if allowed,
   the user's own, which are `restricted' to public addresses. */
function userServers(req) {
    var list = store.settings().mcpServers.filter(function (s) {
        return s.enabled !== false && (s.users == "all" || isAdmin(req));
    });
    if (!mayAddMcp(req)) return list;
    return list.concat(store.userRec(req.userAuth.username).servers.map(function (s) {
        s.own = s.restricted = true;
        return s;
    }));
}

/* ---- which models ---- */

function mayAddModel(req) {
    return isAdmin(req) || !!store.settings().userModels;
}

/* the models open to this user, in the menu's order: {id: {entry, kind}} */
function userModels(req) {
    var out = {}, file = llms.fileModels();
    for (var id in file)
        if (id != "defaultModel") out[id] = { entry: file[id], kind: "config" };
    store.settings().models.forEach(function (d) {
        if (d.users == "all" || isAdmin(req))
            out[d.id] = { entry: llms.entry(d, false), kind: "shared", users: d.users };
    });
    if (mayAddModel(req))
        store.userRec(req.userAuth.username).models.forEach(function (d) {
            out[d.id] = { entry: llms.entry(d, true), kind: "own" };
        });
    return out;
}

/* the id asked for if this user may use it, else their choice, else the administrators' default,
   else the model Rampart Studio runs, else studio-models.js's default, else the first */
function modelId(req, models, id) {
    var wanted = [id, store.userRec(req.userAuth.username).model, store.settings().defaultModel,
                  models.studio ? "studio" : null, llms.fileModels().defaultModel];
    for (var i = 0; i < wanted.length; i++)
        if (wanted[i] && models.hasOwnProperty(wanted[i])) return wanted[i];
    return Object.keys(models)[0];
}

/* what any user may know: nothing of the URLs, keys, headers or commands of
   what is shared with them */
function publicSettings(req) {
    var s = store.settings(), rec = store.userRec(req.userAuth.username);
    var servers = userServers(req), canAdd = mayAddMcp(req), models = userModels(req);
    return {
        type: "settings", storage: s.storage, webSearch: s.webSearch,
        mcp: canAdd || servers.length > 0,      /* whether to show the menu */
        canAdd: canAdd,
        servers: servers.map(function (m) {
            return { id: m.id, name: m.name, own: !!m.own, selected: rec.selected.indexOf(m.id) >= 0,
                     shared: !m.own && isAdmin(req) ? m.users : undefined,
                     tools: m.tools ? m.tools.length - (m.disabledTools || []).length : null };
        }),
        canAddModel: mayAddModel(req),
        code: mayCode(req),                     /* whether to show the Code switch */
        model: modelId(req, models),
        models: Object.keys(models).map(function (id) {
            var m = models[id], e = m.entry;
            return { id: id, label: e.label || id, kind: m.kind,
                     users: isAdmin(req) ? m.users : undefined,
                     efforts: e.efforts || [], thinking: !!e.thinking, params: e.params || {} };
        })
    };
}

function hello(req) {
    req.wsSend({ type: "hello", user: req.userAuth.username, admin: isAdmin(req) });
    req.wsSend(publicSettings(req));
}

/* ---- the model server ---- */

/* the connection's state for one model, made on first use and remade when
   its definition changes */
function model(req, id) {
    var models = userModels(req);
    id = modelId(req, models, id);
    var entry = models[id].entry, sig = JSON.stringify(entry);
    var m = req.models[id];
    if (!m || m.sig !== sig || !m.info.online) {
        var info = llms.probe(entry);
        var client = llms.makeClient(entry);
        if (info.name) client.model = info.name;
        m = req.models[id] = { id: id, sig: sig, info: info, client: client };
    }
    m.entry = entry;
    return m;
}

function modelMessage(m) {
    return { type: "model", id: m.id, name: m.info.name, vision: m.info.vision,
             maxTokens: m.info.maxTokens, online: m.info.online || !!m.info.unlisted, loading: !!m.info.loading,
             error: m.info.online ? undefined : m.info.error };
}

/* ---- a question ---- */

function number(v, min, max) {
    return typeof v == "number" && v >= min && v <= max;
}

function chat(req, cmd) {
    var m = model(req, cmd.model), o = cmd.options || {};
    var settings = store.settings();
    /* never answer with a model other than the one asked for */
    if (cmd.model && m.id !== cmd.model) throw new Error("That model is no longer available.");
    if (!Array.isArray(cmd.messages) || !cmd.messages.length) return;

    var params = {}, k;
    for (k in m.entry.params || {}) params[k] = m.entry.params[k];
    var p = o.params || {};
    if (number(p.temperature, 0, 2)) params.temperature = p.temperature;
    if (number(p.top_p, 0, 1)) params.top_p = p.top_p;
    if (number(p.top_k, 0, 1000)) params.top_k = p.top_k;
    if (number(p.max_tokens, 1, 1000000)) params.max_tokens = p.max_tokens;

    var kwargs = {};
    var effort = (m.entry.efforts || []).indexOf(o.effort) >= 0 ? o.effort : null;
    if (m.entry.effortStyle == "openai") {          /* a request field */
        if (effort) params.reasoning_effort = effort;
    } else {                                        /* the chat template's */
        if (m.entry.thinking && o.thinking !== undefined) kwargs.enable_thinking = !!o.thinking;
        if (o.thinking !== false && effort) kwargs.reasoning_effort = effort;
        if (Object.keys(kwargs).length) params.chat_template_kwargs = kwargs;
    }

    var system = m.entry.sysPrompt || "You are a helpful assistant.";
    if (offerDocs()) system += "\n\n" + DOCS_PROMPT;
    if (o.system) system += "\n\n" + String(o.system);

    var wanted = store.userRec(req.userAuth.username).selected;
    agent.stop(req.conn);
    req.conn.llama = llms.turnClient(m.entry, m.client);
    req.conn.vision = m.info.vision;

    var code = !!o.code && mayCode(req), chatId = typeof cmd.conv == "string" && /^[A-Za-z0-9_-]{1,64}$/.test(cmd.conv) ?
        cmd.conv : null;
    var opts = {
        id: cmd.turn, messages: cmd.messages, system: system, params: params,
        /* a task with the code tools takes many more calls than a question */
        maxRounds: code ? Math.max(m.entry.maxRounds || 12, sandbox.settings().rounds) : m.entry.maxRounds || 12,
        search: settings.webSearch && !!o.search,
        servers: userServers(req).filter(function (s) { return wanted.indexOf(s.id) >= 0; }),
        allowed: o.allowed,
        /* Rampart Studio: its image tools, as this user */
        images: images.available(),
        user: { username: req.userAuth.username, authLevel: req.userAuth.authLevel },
        /* the code tools, when the user switched Code on and may have them, in this chat's sandbox */
        sandbox: code,
        sandboxApproval: sandbox.settings().approval,
        rampartDocs: offerDocs(),
        chat: chatId
    };

    /* the new message's attachments, as sent (the page sends a file's original only then, with Code on):
       also into the chat's sandbox, ~/uploads */
    var last = cmd.messages[cmd.messages.length - 1], ups = [];
    cmd.messages.forEach(function (msg) {
        (Array.isArray(msg.attachments) ? msg.attachments : []).forEach(function (a) {
            if (a && msg === last && msg.role == "user" && code && chatId && typeof a.raw == "string" && a.raw)
                ups.push({ a: a, name: a.name, data: a.raw });
            if (a) delete a.raw;
        });
    });
    if (!ups.length) return agent.start(req.conn, opts);
    req.conn.uploading = cmd.turn;
    sandbox.upload({ conn: req.conn, user: opts.user, conv: chatId }, ups, function (r) {
        if (req.conn.uploading !== cmd.turn) return;          /* stopped, or another question since */
        delete req.conn.uploading;
        var saved = [];
        ups.forEach(function (u, i) {
            var path = r.paths && r.paths[i];
            if (path) { u.a.saved = path; saved.push({ name: u.name, path: path }); }
        });
        if (saved.length) req.wsSend({ type: "sandbox_uploads", conv: chatId, turn: cmd.turn, saved: saved });
        else req.wsSend({ type: "sandbox_notice", conv: chatId, text: "The attachments could not be put in the sandbox" +
                                                (r.error || r.why ? ": " + (r.error || r.why) : ".") });
        agent.start(req.conn, opts);
    });
}

/* a short title for a conversation, from its opening */
function title(req, cmd) {
    var m = model(req, cmd.model), side = llms.turnClient(m.entry, m.client), out = "";
    if (!side.model) return;
    var params = { temperature: 0.2, max_tokens: 2048 };
    if (m.entry.thinking) params.chat_template_kwargs = { enable_thinking: false };
    side.params = params;
    side.query([
        { role: "system", content: "Write a title of 3 to 7 words for the conversation below. " +
                                   "Reply with the title only: no quotes, no final punctuation." },
        { role: "user", content: String(cmd.text || "").slice(0, 2000) }
    ], function () {}, function (res) {
        out = String(res.fullText || "").replace(/^[\s"'#*]+|[\s"'*.]+$/g, "").split("\n")[0]
              .replace(/^title\s*:\s*/i, "").replace(/^["'*]+|["'*]+$/g, "");
        if (!res.error && out) req.wsSend({ type: "title", conv: cmd.conv, title: out.slice(0, 100) });
    });
}

/* ---- administration ---- */

function str(v, max) {
    return String(v === undefined || v === null ? "" : v).slice(0, max || 2000);
}

function stringMap(o) {
    var out = {};
    for (var k in o || {}) out[str(k, 200).replace(/[\r\n\0]+/g, " ")] = str(o[k], 8000).replace(/[\r\n\0]+/g, " ");
    return out;
}

/* one MCP server definition from the admin form; null if unusable */
function cleanServer(s) {
    /* "u_" is kept for users' own servers */
    if (!s || !/^[a-z0-9_\-]{1,24}$/.test(s.id || "") || /^u_/.test(s.id)) return null;
    var out = {
        id: s.id, name: str(s.name || s.id, 100),
        transport: s.transport == "stdio" ? "stdio" : "http",
        enabled: s.enabled !== false,
        users: s.users == "all" ? "all" : "admin",
        approval: /^(ask|readonly|never)$/.test(s.approval) ? s.approval : "ask",
        disabledTools: (s.disabledTools || []).map(function (t) { return str(t, 200); })
    };
    if (out.transport == "http") {
        if (!/^https?:\/\//i.test(s.url || "")) return null;
        out.url = str(s.url);
        out.headers = stringMap(s.headers);
    } else {
        if (!s.command) return null;
        out.command = str(s.command);
        out.args = (s.args || []).map(function (a) { return str(a, 8000); });
        out.env = stringMap(s.env);
    }
    return out;
}

function connectionKey(s) {
    return JSON.stringify([s.transport, s.url, s.headers, s.command, s.args, s.env]);
}

function adminGet(req) {
    var s = store.settings();
    var sb = sandbox.settings();
    req.wsSend({ type: "admin", storage: s.storage, webSearch: s.webSearch, userMcp: s.userMcp,
                 userModels: s.userModels, servers: s.mcpServers,
                 rampartDocs: s.rampartDocs !== false, rampartDocsInstalled: docs.available(),
                 defaultModel: s.defaultModel || "",
                 sandbox: { enabled: sb.enabled, users: sb.users, approval: sb.approval, timeout: sb.timeout,
                            memory: sb.memory, disk: sb.disk, expire: sb.expire, bgMax: sb.bgMax, bgCount: sb.bgCount,
                            rounds: sb.rounds,
                            status: sandbox.probe(),
                            shared: sandbox.shared() } });
}

function adminSave(req, cmd) {
    var s = store.settings(), n = cmd.settings || {};
    if (n.storage == "browser" || n.storage == "server") s.storage = n.storage;
    if (n.webSearch !== undefined) s.webSearch = !!n.webSearch;
    if (n.userMcp !== undefined) s.userMcp = !!n.userMcp;
    if (n.userModels !== undefined) s.userModels = !!n.userModels;
    if (n.rampartDocs !== undefined) s.rampartDocs = !!n.rampartDocs;
    if (n.defaultModel !== undefined) s.defaultModel = /^[A-Za-z0-9_.:-]{1,100}$/.test(n.defaultModel) ? n.defaultModel : null;
    var sb = n.sandbox;
    if (sb && typeof sb == "object") {
        if (sb.enabled !== undefined) s.sandbox = !!sb.enabled;
        if (sb.users == "all" || sb.users == "admins") s.sandboxUsers = sb.users;
        if (sb.approval == "ask" || sb.approval == "never") s.sandboxApproval = sb.approval;
        ["timeout", "memory", "disk", "expire", "bgMax", "bgCount", "rounds"].forEach(function (k) {
            var v = Number(sb[k]);
            if (sb[k] !== undefined && isFinite(v) && (v > 0 || (k == "bgCount" && v == 0)))
                s["sandbox" + k.charAt(0).toUpperCase() + k.slice(1)] = v;
        });
    }
    if (Array.isArray(n.mcpServers)) {
        var old = {}, seen = {}, bad = [];
        s.mcpServers.forEach(function (m) { old[m.id] = m; });
        s.mcpServers = [];
        n.mcpServers.forEach(function (m) {
            var c = cleanServer(m);
            if (!c || seen[c.id]) { bad.push(str(m && (m.name || m.id), 100)); return; }
            seen[c.id] = true;
            /* keep the tool list while the connection is unchanged */
            if (old[c.id] && connectionKey(old[c.id]) == connectionKey(c)) c.tools = old[c.id].tools;
            s.mcpServers.push(c);
        });
        if (bad.length) req.wsSend({ type: "error", message: "Not saved (incomplete or duplicate): " + bad.join(", ") });
    }
    store.saveSettings(s);
    adminGet(req);
    req.wsSend(publicSettings(req));
}

/* connect to a server, list its tools and hand them to remember() */
function testServer(req, server, remember) {
    var client = mcp.connect(server);
    function done(msg) {
        msg.type = "mcp_test";
        msg.server = server.id;
        client.close();
        req.wsSend(msg);
        if (isAdmin(req)) adminGet(req);
        req.wsSend(publicSettings(req));
    }
    try {
        client.listTools(function (err, tools) {
            if (err) return done({ ok: false, error: err.message });
            remember(tools.slice(0, 500).map(function (t) {
                return { name: str(t.name, 200), description: str(t.description, 4000),
                         inputSchema: t.inputSchema,
                         readOnly: !!(t.annotations && t.annotations.readOnlyHint) };
            }));
            done({ ok: true, count: tools.length });
        });
    } catch (e) { done({ ok: false, error: e.message }); }
}

/* an administrator tests a shared server */
function mcpTest(req, cmd) {
    var server = store.settings().mcpServers.filter(function (m) { return m.id == cmd.server; })[0];
    if (!server) return;
    testServer(req, server, function (tools) {
        var s = store.settings();
        s.mcpServers.forEach(function (m) { if (m.id == server.id) m.tools = tools; });
        store.saveSettings(s);
    });
}

/* ---- each user's choice of servers, and their own ---- */

var OWN_MAX = 20;

function mcpSelect(req, cmd) {
    var user = req.userAuth.username, m = store.userRec(user);
    var known = userServers(req).map(function (s) { return s.id; });
    /* Forget only servers that have been removed: one that is disabled, or
       not offered to this user just now, keeps its place for when it is. */
    var exists = store.settings().mcpServers.concat(m.servers).map(function (s) { return s.id; });
    m.selected = m.selected.filter(function (id) { return exists.indexOf(id) >= 0 && id !== cmd.server; });
    if (cmd.on && known.indexOf(cmd.server) >= 0) m.selected.push(cmd.server);
    store.saveUserRec(user, m);
    req.wsSend(publicSettings(req));
}

function mcpMine(req) {
    req.wsSend({ type: "mcp_mine", servers: store.userRec(req.userAuth.username).servers });
}

function testOwn(req, id) {
    var user = req.userAuth.username;
    var server = store.userRec(user).servers.filter(function (s) { return s.id == id; })[0];
    if (!server) return;
    server.restricted = true;
    testServer(req, server, function (tools) {
        var m = store.userRec(user);
        m.servers.forEach(function (s) { if (s.id == id) s.tools = tools; });
        store.saveUserRec(user, m);
    });
}

/* add or change one of the user's own servers: HTTP only, public addresses */
function mcpAdd(req, cmd) {
    var user = req.userAuth.username, m = store.userRec(user), n = cmd.server || {};
    function refuse(why) { req.wsSend({ type: "mcp_error", message: why }); }

    var old = m.servers.filter(function (s) { return s.id === n.id; })[0];
    if (!old && m.servers.length >= OWN_MAX) return refuse("You already have " + OWN_MAX + " servers.");
    var name = str(n.name, 100).trim(), url = str(n.url, 2000).trim();
    if (!name) return refuse("The server needs a name.");
    if (!/^https?:\/\//i.test(url)) return refuse("Enter an http or https URL.");
    var vet = require(lib + "studio-webtools.js").vetUrl(url);
    if (vet.error) return refuse(vet.error + ". Your own servers must be at public addresses.");

    var server = {
        id: old ? old.id : "u_" + Date.now().toString(36) + Math.floor(Math.random() * 1296).toString(36),
        name: name, transport: "http", url: url, headers: stringMap(n.headers), enabled: true,
        approval: /^(ask|readonly|never)$/.test(n.approval) ? n.approval : "ask",
        disabledTools: (n.disabledTools || []).slice(0, 500).map(function (t) { return str(t, 200); })
    };
    if (old && connectionKey(old) == connectionKey(server)) server.tools = old.tools;
    m.servers = m.servers.filter(function (s) { return s.id !== server.id; }).concat([server]);
    if (!old) m.selected.push(server.id);
    store.saveUserRec(user, m);
    req.wsSend(publicSettings(req));
    mcpMine(req);
    testOwn(req, server.id);
}

function mcpRemove(req, cmd) {
    var user = req.userAuth.username, m = store.userRec(user);
    m.servers = m.servers.filter(function (s) { return s.id !== cmd.server; });
    m.selected = m.selected.filter(function (id) { return id !== cmd.server; });
    store.saveUserRec(user, m);
    if (req.conn.mcp[cmd.server]) {
        req.conn.mcp[cmd.server].client.close();
        delete req.conn.mcp[cmd.server];
    }
    mcpMine(req);
    req.wsSend(publicSettings(req));
}

/* ---- adding and choosing models ---- */

var MODELS_MAX = 30;

/* the definitions this person edits: shared ones for an administrator,
   otherwise their own */
function modelMine(req) {
    req.wsSend({ type: "model_mine", models: isAdmin(req) ? store.settings().models
                                           : store.userRec(req.userAuth.username).models });
}

function modelSelect(req, cmd) {
    var user = req.userAuth.username, rec = store.userRec(user);
    if (userModels(req).hasOwnProperty(cmd.model)) {
        rec.model = cmd.model;
        store.saveUserRec(user, rec);
    }
    req.wsSend(publicSettings(req));
}

function modelAdd(req, cmd) {
    var admin = isAdmin(req), user = req.userAuth.username, n = cmd.model || {};
    var s = store.settings(), rec = store.userRec(user), list = admin ? s.models : rec.models;
    function refuse(why) { req.wsSend({ type: "model_error", message: why }); }

    var old = list.filter(function (d) { return d.id === n.id; })[0];
    if (!old && list.length >= MODELS_MAX) return refuse("There are already " + MODELS_MAX + " models.");
    var c = llms.clean(n, !admin);
    if (c.error) return refuse(c.error);
    var def = c.model;
    def.id = old ? old.id : (admin ? "s_" : "u_") + Date.now().toString(36) +
                            Math.floor(Math.random() * 1296).toString(36);
    if (admin) def.users = n.users == "all" ? "all" : "admin";

    list = list.filter(function (d) { return d.id !== def.id; }).concat([def]);
    if (admin) { s.models = list; store.saveSettings(s); }
    else rec.models = list;
    if (!old) rec.model = def.id;               /* the one just added */
    store.saveUserRec(user, rec);
    req.wsSend(publicSettings(req));
    modelMine(req);

    /* then try it */
    var m = model(req, def.id);
    req.wsSend({ type: "model_test", model: def.id, ok: m.info.online || !!m.info.unlisted,
                 name: m.info.name, names: m.info.names,
                 error: m.info.online ? undefined : m.info.error });
    req.wsSend(modelMessage(m));
}

function modelRemove(req, cmd) {
    var user = req.userAuth.username;
    if (isAdmin(req)) {
        var s = store.settings();
        s.models = s.models.filter(function (d) { return d.id !== cmd.model; });
        store.saveSettings(s);
    } else {
        var rec = store.userRec(user);
        rec.models = rec.models.filter(function (d) { return d.id !== cmd.model; });
        store.saveUserRec(user, rec);
    }
    delete req.models[cmd.model];
    modelMine(req);
    req.wsSend(publicSettings(req));
}

/* ---- the connection ---- */

/* a page from another site must not open this socket with our cookie */
function sameOrigin(req) {
    var origin = req.headers.Origin || req.headers.origin;
    var host = req.headers.Host || req.headers.host;
    return !origin || String(origin).replace(/^https?:\/\//i, "") == host;
}

function disconnect(req) {
    delete req.conn.uploading;
    agent.stop(req.conn);
    sandbox.closeAll(req.conn);                     /* its chats' sandboxes, and their background processes */
    for (var id in req.conn.mcp) req.conn.mcp[id].client.close();
    req.conn.mcp = {};
}

module.exports = function (req) {
    if (req.count == 0) {
        if (!req.userAuth || !sameOrigin(req)) return req.wsEnd();
        req.models = {};
        req.conn = { send: function (msg) { req.wsSend(msg); }, mcp: {}, webCache: {}, turn: null };
        req.wsOnDisconnect(function () { disconnect(req); });
        hello(req);
        return;
    }
    if (!req.userAuth || !req.conn) return req.wsEnd();
    if (!req.body.length) return;

    var cmd;
    try { cmd = JSON.parse(bufferToString(req.body)); } catch (e) { return; }
    if (!cmd || typeof cmd != "object") return;

    try {
        switch (cmd.cmd) {
        case "model":    req.wsSend(modelMessage(model(req, cmd.model))); break;
        case "model_select": modelSelect(req, cmd); break;     /* only offered ones */
        case "model_mine":   if (mayAddModel(req)) modelMine(req); break;
        case "model_add":    if (mayAddModel(req)) modelAdd(req, cmd); break;
        case "model_remove": if (mayAddModel(req)) modelRemove(req, cmd); break;
        case "chat":     chat(req, cmd); break;
        case "approve":  agent.approve(req.conn, cmd.id, cmd.answer); break;
        case "sandbox_procs":                       /* what runs in a chat's sandbox, for the page */
            req.wsSend({ type: "sandbox_procs", conv: cmd.conv, list: sandbox.processes(req.conn, String(cmd.conv || "")) });
            break;
        case "sandbox_stop":
            sandbox.stopProcess(req.conn, String(cmd.conv || ""), String(cmd.id || ""));
            break;
        case "cancel":   delete req.conn.uploading; agent.stop(req.conn); break;
        case "title":    title(req, cmd); break;
        case "settings": req.wsSend(publicSettings(req)); break;
        case "admin_get":  if (isAdmin(req)) adminGet(req); break;
        case "admin_save": if (isAdmin(req)) adminSave(req, cmd); break;
        case "mcp_test":
            if (isAdmin(req) && !/^u_/.test(cmd.server)) mcpTest(req, cmd);
            else if (mayAddMcp(req)) testOwn(req, cmd.server);
            break;
        case "mcp_select": mcpSelect(req, cmd); break;     /* only offered ones */
        case "mcp_mine":   if (mayAddMcp(req)) mcpMine(req); break;
        case "mcp_add":    if (mayAddMcp(req) && !isAdmin(req)) mcpAdd(req, cmd); break;
        case "mcp_remove": if (mayAddMcp(req)) mcpRemove(req, cmd); break;
        }
    } catch (e) {
        fprintf(stderr, "llmchat: %s\n", e.stack || e.message);
        req.wsSend({ type: "error", turn: cmd.turn, message: e.message });
        if (cmd.cmd == "chat") {
            agent.stop(req.conn);
            req.wsSend({ type: "done", turn: cmd.turn });
        }
    }
};
