/* Where conversations are kept: in this browser (IndexedDB, which has room
   for attached images) or on the server, as the administrator has chosen.
   Both stores offer list(), load(id), save(conv), remove(id), search(q). */

var StudioHistory = (function () {
    'use strict';

    function meta(c) {
        return { id: c.id, title: c.title, pinned: !!c.pinned, created: c.created, updated: c.updated };
    }

    function matches(c, q) {
        q = q.toLowerCase();
        return String(c.title).toLowerCase().indexOf(q) >= 0 || (c.messages || []).some(function (m) {
            if (String(m.content || '').toLowerCase().indexOf(q) >= 0) return true;
            return (m.parts || []).some(function (p) {
                return p.type === 'text' && p.text.toLowerCase().indexOf(q) >= 0;
            });
        });
    }

    /* ---- in the browser ---- */

    function local(user) {
        var memory = null;      /* used when the browser refuses storage */
        var opening = new Promise(function (resolve) {
            function give() { memory = {}; resolve(null); }
            try {
                var r = indexedDB.open('studio-chat-' + user, 1);
                r.onupgradeneeded = function () { r.result.createObjectStore('convs', { keyPath: 'id' }); };
                r.onsuccess = function () { resolve(r.result); };
                r.onerror = r.onblocked = give;
            } catch (e) { give(); }
        });

        function op(mode, fn) {
            return opening.then(function (db) {
                if (!db) return fn(null);
                return new Promise(function (resolve, reject) {
                    var tx = db.transaction('convs', mode);
                    var req = fn(tx.objectStore('convs'));
                    tx.oncomplete = function () { resolve(req && req.result); };
                    tx.onerror = tx.onabort = function () { reject(tx.error); };
                });
            });
        }

        function all() {
            return op('readonly', function (s) {
                return s ? s.getAll() : { result: Object.values(memory) };
            }).then(function (r) { return Array.isArray(r) ? r : (r && r.result) || []; });
        }

        function sorted(list) {
            return list.map(meta).sort(function (a, b) { return b.updated - a.updated; });
        }

        return {
            kind: 'browser',
            persistent: function () { return opening.then(function (db) { return !!db; }); },
            list: function () { return all().then(sorted); },
            search: function (q) {
                return all().then(function (l) { return sorted(l.filter(function (c) { return matches(c, q); })); });
            },
            load: function (id) {
                return op('readonly', function (s) { return s ? s.get(id) : { result: memory[id] }; })
                    .then(function (r) { return (r && r.messages) ? r : (r && r.result) || null; });
            },
            save: function (c) {
                return op('readwrite', function (s) {
                    if (s) return s.put(c);
                    memory[c.id] = JSON.parse(JSON.stringify(c));
                });
            },
            remove: function (id) {
                return op('readwrite', function (s) {
                    if (s) return s.delete(id);
                    delete memory[id];
                });
            }
        };
    }

    /* ---- on the server ---- */

    function remote(api) {
        return {
            kind: 'server',
            persistent: function () { return Promise.resolve(true); },
            list: function () { return api('conversations.json').then(function (r) { return r.list; }); },
            search: function (q) {
                return api('conversations.json?q=' + encodeURIComponent(q)).then(function (r) { return r.list; });
            },
            load: function (id) { return api('conversation.json?id=' + encodeURIComponent(id)); },
            save: function (c) { return api('conversation.json', { conv: c }); },
            remove: function (id) { return api('conversation.json', { remove: id }); }
        };
    }

    /* conversations the earlier version of this page left in localStorage */
    function importOld(store) {
        var done = Promise.resolve();
        try {
            Object.keys(localStorage).filter(function (k) { return /_conversations$/.test(k); })
            .forEach(function (key) {
                var old = JSON.parse(localStorage.getItem(key)) || [];
                old.forEach(function (c) {
                    if (!c.messages || !c.messages.length) return;
                    var created = Date.parse(c.createdAt) || Date.now();
                    var conv = {
                        id: String(c.id).replace(/[^A-Za-z0-9_\-]/g, '').slice(0, 64),
                        title: c.title || 'Imported chat', created: created,
                        updated: Date.parse(c.updatedAt) || created,
                        messages: c.messages.map(function (m) {
                            return m.role === 'user'
                                ? { role: 'user', content: String(m.content || '') }
                                : { role: 'assistant', sources: m.ragSources,
                                    parts: [{ type: 'text', r: 0, text: String(m.content || '') }] };
                        })
                    };
                    done = done.then(function () { return store.save(conv); });
                });
                done = done.then(function () { localStorage.removeItem(key); });
            });
        } catch (e) { console.warn('could not import old conversations', e); }
        return done;
    }

    return { local: local, remote: remote, importOld: importOld };
})();
