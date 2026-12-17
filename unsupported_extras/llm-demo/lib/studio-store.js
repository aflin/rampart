/* Server-side storage (LMDB): admin settings, MCP server definitions and,
   when the admin turns it on, users' conversations. */

var Lmdb = require("rampart-lmdb");
var db = null;

/* userMcp, userModels: whether ordinary users may add their own; imageModelSwitch: whether
   they may switch Rampart Studio's image model (which switches it for everyone) */
var DEFAULTS = { storage: "browser", webSearch: true, rampartDocs: true, defaultModel: null, userMcp: false, mcpServers: [],
                 userModels: false, models: [], imageModelSwitch: false,
                 /* the code sandbox (studio-sandbox.js): off until an administrator turns it on */
                 sandbox: false, sandboxUsers: "admins", sandboxApproval: "ask", sandboxTimeout: 120,
                 sandboxMemory: 2048, sandboxDisk: 2048, sandboxExpire: 30, sandboxBgMax: 1800, sandboxBgCount: 3,
                 sandboxRounds: 60 };

function open() {
    if (db) return db;
    db = new Lmdb.init(serverConf.dataRoot + "/chat", true,
                       { conversion: "json", mapSize: 4096, growOnPut: true });
    db.openDb("settings", true);
    db.openDb("users", true);       /* each user's MCP choice and servers */
    db.openDb("meta", true);        /* one small record per conversation */
    db.openDb("convs", true);       /* the conversations themselves */
    return db;
}

function settings() {
    var s = open().get("settings", "app") || {};
    for (var k in DEFAULTS)
        if (s[k] === undefined) s[k] = DEFAULTS[k];
    return s;
}

function saveSettings(s) {
    open().put("settings", "app", s);
}

/* what a user has chosen and added: {selected: [server ids], servers: [own
   MCP servers], model: chosen model id, models: [own models]} */
function userRec(user) {
    var r = open().get("users", encodeURIComponent(user)) || {};
    return { selected: r.selected || [], servers: r.servers || [],
             model: r.model || "", models: r.models || [] };
}

function saveUserRec(user, r) {
    open().put("users", encodeURIComponent(user), r);
}

/* keys are "<user>/<id>"; the user part is escaped so it cannot hold a "/" */
function key(user, id) {
    return encodeURIComponent(user) + "/" + id;
}

function validId(id) {
    return typeof id == "string" && /^[A-Za-z0-9_\-]{1,64}$/.test(id);
}

function list(user) {
    var all = open().get("meta", encodeURIComponent(user) + "/", "*") || {};
    return Object.keys(all).map(function (k) { return all[k]; })
        .sort(function (a, b) { return (b.updated || 0) - (a.updated || 0); });
}

function load(user, id) {
    return validId(id) ? open().get("convs", key(user, id)) || null : null;
}

function save(user, conv) {
    if (!conv || !validId(conv.id) || !Array.isArray(conv.messages)) return false;
    open().put("convs", key(user, conv.id), conv);
    open().put("meta", key(user, conv.id), {
        id: conv.id, title: String(conv.title || "New chat").slice(0, 200),
        pinned: !!conv.pinned, created: +conv.created || 0, updated: +conv.updated || 0
    });
    return true;
}

function remove(user, id) {
    if (!validId(id)) return false;
    open().del("convs", key(user, id));
    open().del("meta", key(user, id));
    return true;
}

/* conversations whose title or text contains q */
function search(user, q) {
    q = String(q || "").toLowerCase();
    return list(user).filter(function (m) {
        if (m.title.toLowerCase().indexOf(q) >= 0) return true;
        var c = load(user, m.id);
        return !!c && c.messages.some(function (msg) {
            if (String(msg.content || "").toLowerCase().indexOf(q) >= 0) return true;
            return (msg.parts || []).some(function (p) {
                return p.type == "text" && String(p.text).toLowerCase().indexOf(q) >= 0;
            });
        });
    });
}

module.exports = { settings: settings, saveSettings: saveSettings,
                   userRec: userRec, saveUserRec: saveUserRec, list: list,
                   load: load, save: save, remove: remove, search: search };
