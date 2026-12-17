/* The chat's rampart_docs tool: Rampart's own documentation, for the model, read on the server
   (with or without the code sandbox).  The documents are those of the rampart this server runs
   on, in <installPath>/web_server/ide/docs/source/: overview.md (written for coding assistants:
   what Rampart is, and where to look) and one reStructuredText file per module.  The model reads
   them the way the overview says to: the overview first, then a file's sections, one section by
   its name, a range of lines, or a search of every file.  Only those files can be read. */

rampart.globalize(rampart.utils);

var DOCS = process.installPath + "/web_server/ide/docs/source";
var LINES_MAX = 600;            /* lines returned at once */
var MATCHES_MAX = 120;
var UNDERLINE = /^([=~"^\-*+#`'.:_])\1{3,}\s*$/;

function available() {
    return !!stat(DOCS + "/overview.md");
}

function files() {
    try {
        return readDir(DOCS).filter(function (f) { return /^[A-Za-z0-9_.-]+\.(rst|md)$/.test(f); }).sort();
    } catch (e) { return []; }
}

function definitions() {
    return [{ type: "function", function: {
        name: "rampart_docs",
        description: "Rampart's documentation. Rampart is a server-side JavaScript runtime that is NOT Node.js " +
            "(different engine, modules, threading and built-ins; no npm packages): do not guess its APIs, read " +
            "them here. With no arguments: the overview, which tells you what to assume and where to look (read it " +
            "first). Then: `file` alone lists that file's sections with line numbers; `file` with `section` reads one " +
            "section by its heading (e.g. file 'rampart-utils.rst', section 'readFile'); `file` with `from` and " +
            "`to` reads those lines; `search` finds a word or regular expression in every file (or in `file`). " +
            "Files: " + files().join(", ") + ".",
        parameters: { type: "object", properties: {
            file: { type: "string", description: "A documentation file, e.g. rampart-sql.rst." },
            section: { type: "string", description: "A section's heading, as the file's section list shows it." },
            from: { type: "number", description: "First line to read." },
            to: { type: "number", description: "Last line to read (at most " + LINES_MAX + " at once)." },
            search: { type: "string", description: "A word or regular expression to find (case-insensitive)." }
        }, required: [] }
    } }];
}

function describe(args) {
    if (args.search) return "Searching Rampart's docs for: " + String(args.search).slice(0, 60);
    if (args.file) return "Reading Rampart's docs: " + args.file + (args.section ? " (" + String(args.section).slice(0, 50) + ")" : "");
    return "Reading Rampart's documentation overview";
}

function lines(file) {
    return readFile(DOCS + "/" + file, true).split("\n");
}

function numbered(ls, from) {
    return ls.map(function (l, i) { return sprintf("%5d  %s", from + i, l); }).join("\n");
}

/* a file's headings: [{line (1-based), title, level}] (rst: a title over an underline, levels in
   the order their underline characters first appear; md: # headings) */
function headings(file, ls) {
    var out = [], order = [];
    if (/\.md$/.test(file)) {
        ls.forEach(function (l, i) {
            var m = /^(#{1,6})\s+(.*)$/.exec(l);
            if (m) out.push({ line: i + 1, title: m[2].trim(), level: m[1].length });
        });
        return out;
    }
    for (var i = 1; i < ls.length; i++) {
        var m = UNDERLINE.exec(ls[i]), title = ls[i - 1].trim();
        if (!m || !title || UNDERLINE.test(ls[i - 1]) || ls[i].trim().length < title.length - 1) continue;
        var c = m[1];
        if (order.indexOf(c) < 0) order.push(c);
        out.push({ line: i, title: title, level: order.indexOf(c) + 1 });
    }
    return out;
}

/* run one call: done({content, summary, status}) */
function run(args, done) {
    function ok(text) { done({ content: text, summary: text.slice(0, 3000), status: "ok" }); }
    function fail(msg) { done({ content: "Error: " + msg, summary: "Error: " + msg, status: "error" }); }
    if (!available()) return fail("Rampart's documentation is not installed on this server");
    var all = files(), file = args.file ? String(args.file).trim() : "";
    if (file && all.indexOf(file) < 0) {
        if (all.indexOf(file + ".rst") >= 0) file += ".rst";
        else return fail("no documentation file " + file + "; the files are: " + all.join(", "));
    }

    if (args.search) {
        var re;
        try { re = new RegExp(String(args.search), "i"); }
        catch (e) { re = new RegExp(String(args.search).replace(/[.*+?^${}()|[\]\\]/g, "\\$&"), "i"); }
        var found = [], more = false;
        (file ? [file] : all).forEach(function (f) {
            if (more) return;
            lines(f).forEach(function (l, i) {
                if (more || !re.test(l)) return;
                if (found.length >= MATCHES_MAX) { more = true; return; }
                found.push(f + ":" + (i + 1) + ": " + (l.length > 300 ? l.slice(0, 300) + " ..." : l.trim()));
            });
        });
        return ok(found.length ? found.join("\n") + (more ? "\n(more than " + MATCHES_MAX + " matches; search " +
                  "one file, or a more specific pattern)" : "") + "\n\nRead around a match with file, from and to." :
                  "Nothing matches " + args.search + (file ? " in " + file : "") + ".");
    }

    if (!file) return ok(readFile(DOCS + "/overview.md", true));
    var ls = lines(file);

    if (args.section) {
        var want = String(args.section).trim().replace(/^\*|\*$/g, "").toLowerCase(), hs = headings(file, ls), at = -1;
        for (var k = 0; k < hs.length && at < 0; k++) if (hs[k].title.toLowerCase() === want) at = k;
        for (k = 0; k < hs.length && at < 0; k++) if (hs[k].title.toLowerCase().indexOf(want) === 0) at = k;
        for (k = 0; k < hs.length && at < 0; k++) if (hs[k].title.toLowerCase().indexOf(want) >= 0) at = k;
        if (at < 0) return fail("no section " + args.section + " in " + file + "; list its sections with file alone, or search");
        var h = hs[at], end = ls.length;
        for (k = at + 1; k < hs.length; k++) if (hs[k].level <= h.level) { end = hs[k].line - 1; break; }
        var stop = Math.min(end, h.line - 1 + LINES_MAX);
        return ok(file + ", section " + h.title + " (lines " + h.line + "-" + end + "):\n" +
                  numbered(ls.slice(h.line - 1, stop), h.line) +
                  (stop < end ? "\n(the section goes on to line " + end + "; read on with from " + (stop + 1) + ")" : ""));
    }

    if (args.from || args.to) {
        var from = Math.max(1, parseInt(args.from, 10) || 1);
        var to = Math.min(ls.length, parseInt(args.to, 10) || from + LINES_MAX - 1, from + LINES_MAX - 1);
        if (from > ls.length) return fail(file + " has " + ls.length + " lines");
        return ok(file + " lines " + from + "-" + to + " of " + ls.length + ":\n" + numbered(ls.slice(from - 1, to), from));
    }

    /* the file alone: its sections, or all of it when short */
    if (ls.length <= LINES_MAX) return ok(file + " (" + ls.length + " lines):\n" + numbered(ls, 1));
    var list = headings(file, ls).map(function (h) {
        return sprintf("%5d  %s%s", h.line, new Array(h.level).join("  "), h.title);
    });
    return ok(file + " has " + ls.length + " lines. Its sections (line, title), to read with section or from/to:\n" +
              list.join("\n"));
}

module.exports = { available: available, definitions: definitions, describe: describe, run: run };
