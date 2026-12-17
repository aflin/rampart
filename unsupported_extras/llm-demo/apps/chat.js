/*  Chat HTTP API, at /apps/chat/...  The path is protected (auth-conf.js),
    so req.userAuth is always set; POSTs need the X-CSRF-Token header.

      me.json             who is signed in, the CSRF token, and whether Rampart Studio's
                          images are installed here (its image tools and Images page)
      conversations.json  list (?q= searches) of the user's saved chats
      conversation.json   GET ?id= | POST {conv} | POST {remove: id}
      extract.json        POST {name, data:base64} -> {text}  (documents)
      sandbox-file        ?conv=&path= a file from one of the user's chat sandboxes
      sandbox.json        GET the user's chat sandboxes; POST {remove: chat id}

    The conversation calls work only while the admin has server storage on.
*/

rampart.globalize(rampart.utils);

var lib = process.scriptPath + "/lib/";
var store = require(lib + "studio-store.js");
var images = require(lib + "studio-images.js");   /* Rampart Studio's images, if installed */
var sandbox = require(lib + "studio-sandbox.js"); /* Rampart Studio's code sandbox */

/* a sandbox file's reply: raster images shown, everything else only ever downloaded */
var INLINE = { png: "png", jpg: "jpg", jpeg: "jpg", gif: "gif", webp: "webp" };

var DOC_MAX = 20 * 1024 * 1024;     /* bytes */
var TEXT_MAX = 400000;              /* characters kept from a document */

function body(req) {
    var c = req.postData && req.postData.content;
    return c && typeof c == "object" ? c : {};
}

function fail(status, message) {
    return { json: { error: message }, status: status };
}

function serverStorage() {
    return store.settings().storage == "server";
}

module.exports = {
    "/me.json": function (req) {
        return { json: { user: req.userAuth.username, admin: req.userAuth.authLevel === 0,
                         csrf: req.userAuth.csrfToken, storage: store.settings().storage,
                         images: images.available(),
                         /* the Models page (Rampart Studio's; not in rampart's chat demo) */
                         models: req.userAuth.authLevel === 0 && !!stat(process.scriptPath + "/apps/models.js") } };
    },

    "/conversations.json": function (req) {
        if (!serverStorage()) return fail(409, "conversations are kept in the browser");
        var user = req.userAuth.username;
        return { json: { list: req.params.q ? store.search(user, req.params.q) : store.list(user) } };
    },

    "/conversation.json": function (req) {
        if (!serverStorage()) return fail(409, "conversations are kept in the browser");
        var user = req.userAuth.username;
        if (req.method != "POST") {
            var c = store.load(user, req.params.id);
            return c ? { json: c } : fail(404, "no such conversation");
        }
        var b = body(req);
        if (b.remove) {
            sandbox.remove(user, b.remove);         /* the chat's sandbox goes with it */
            return { json: { ok: store.remove(user, b.remove) } };
        }
        return store.save(user, b.conv) ? { json: { ok: true } } : fail(400, "not a conversation");
    },

    /* a folder of one of this user's chat sandboxes, as a .zip: ?conv=&path= ("" for the whole home) */
    "/sandbox-zip": function (req) {
        var a = sandbox.archive(req.userAuth.username, String(req.params.conv || ""), String(req.params.path || ""));
        if (a.error) return { txt: a.error, status: 404 };
        return { bin: a.data, headers: { "Content-Type": a.type, "X-Content-Type-Options": "nosniff",
                 "Cache-Control": "private, no-store", "Content-Security-Policy": "sandbox",
                 "Content-Disposition": "attachment; filename=\"" + a.name + "\"" } };
    },

    /* a file from one of this user's chat sandboxes: ?conv=&path= (relative to its home) */
    "/sandbox-file": function (req) {
        var f = sandbox.filePath(req.userAuth.username, String(req.params.conv || ""), String(req.params.path || ""));
        if (!f) return { txt: "Not found", status: 404 };
        var ext = (/\.([A-Za-z0-9]+)$/.exec(f) || [])[1], kind = ext && INLINE[ext.toLowerCase()];
        var name = f.replace(/^.*\//, "").replace(/["\\\r\n]/g, "_");
        var headers = { "X-Content-Type-Options": "nosniff", "Cache-Control": "private, no-store" };
        if (kind) {
            var r = { headers: headers };
            r[kind] = "@" + f;
            return r;
        }
        headers["Content-Disposition"] = "attachment; filename=\"" + name + "\"";
        headers["Content-Security-Policy"] = "sandbox";
        return { bin: "@" + f, headers: headers };
    },

    /* GET: this user's chat sandboxes [{conv, bytes, used}];  POST {remove: chat id}: delete one */
    "/sandbox.json": function (req) {
        var user = req.userAuth.username;
        if (req.method == "POST") {
            var b = body(req);
            return { json: { ok: sandbox.remove(user, String(b.remove || "")) } };
        }
        return { json: { list: sandbox.list(user) } };
    },

    "/extract.json": function (req) {
        if (req.method != "POST") return fail(405, "POST only");
        var b = body(req);
        if (!b.data) return fail(400, "no file");
        if (b.data.length > DOC_MAX * 4 / 3) return fail(413, "the file is larger than 20 MB");
        var web = require(lib + "studio-webtools.js");
        var d = web.docText(sprintf("%!B", b.data), "");
        if (d.error) return fail(422, d.error);
        var text = d.text.length > TEXT_MAX ?
            d.text.slice(0, TEXT_MAX) + "\n[truncated: " + d.text.length + " characters in all]" : d.text;
        return { json: { text: text } };
    }
};
