/*  Chat HTTP API, at /apps/studio/...  The path is protected (auth-conf.js),
    so req.userAuth is always set; POSTs need the X-CSRF-Token header.

      me.json             who is signed in, and the CSRF token
      conversations.json  list (?q= searches) of the user's saved chats
      conversation.json   GET ?id= | POST {conv} | POST {remove: id}
      extract.json        POST {name, data:base64} -> {text}  (documents)

    The conversation calls work only while the admin has server storage on.
*/

rampart.globalize(rampart.utils);

var lib = process.scriptPath + "/lib/";
var store = require(lib + "studio-store.js");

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
                         csrf: req.userAuth.csrfToken, storage: store.settings().storage } };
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
        if (b.remove) return { json: { ok: store.remove(user, b.remove) } };
        return store.save(user, b.conv) ? { json: { ok: true } } : fail(400, "not a conversation");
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
