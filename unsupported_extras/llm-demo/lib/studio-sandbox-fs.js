/* Run INSIDE a chat's sandbox by rampart (lib/studio-sandboxtools.js passes it as
   $RUN_DIR/fs.js): the code tools' file operations, so a model's paths, patterns and text
   never pass through a shell.  The request is JSON in $RUN_DIR/input:

     {op: "read", path, offset: first line (1-based), limit: lines}
     {op: "edit", path, old, new, all}       exact text, which must occur once unless all
     {op: "list", path: folder, pattern: glob ("**" any folders, "*" and "?" within a name)}

   Prints the result; exits 1 with the reason on an error. */

rampart.globalize(rampart.utils);

var req = JSON.parse(readFile((process.env.RUN_DIR || "/run/sandbox") + "/input", true));
var LINE_MAX = 2000;            /* characters shown of one line */
var LIST_MAX = 500;

function fail(msg) {
    printf("%s\n", msg);
    process.exit(1);
}

function isBinary(path) {
    var buf = readFile(path), n = Math.min(buf.length, 65536);
    for (var i = 0; i < n; i++) if (buf[i] === 0) return true;
    return false;
}

function fileOf(path) {
    var s = stat(path);
    if (!s) fail("no such file: " + path);
    if (s.isDirectory) fail(path + " is a folder (list_files lists folders)");
    if (!s.isFile) fail(path + " is not a regular file");
    return s;
}

function numbered(lines, from) {
    return lines.map(function (l, i) {
        if (l.length > LINE_MAX) l = l.slice(0, LINE_MAX) + " [... line cut at " + LINE_MAX + " characters]";
        return sprintf("%6d\t%s", from + i, l);
    }).join("\n");
}

if (req.op === "read") {
    var s = fileOf(req.path);
    if (s.size && isBinary(req.path)) fail("(binary file, " + s.size + " bytes; the user can download it)");
    var text = readFile(req.path, true), lines = text.split("\n");
    if (lines.length > 1 && lines[lines.length - 1] === "") lines.pop();
    var from = Math.max(1, parseInt(req.offset, 10) || 1), count = Math.max(1, parseInt(req.limit, 10) || 2000);
    if (!lines.length) { printf("(empty file)\n"); process.exit(0); }
    if (from > lines.length) fail("the file has only " + lines.length + " lines");
    var part = lines.slice(from - 1, from - 1 + count);
    printf("%s\n", numbered(part, from));
    if (from > 1 || from - 1 + part.length < lines.length)
        printf("(lines %d-%d of %d)\n", from, from - 1 + part.length, lines.length);

} else if (req.op === "edit") {
    var old = String(req.old), rep = String(req["new"]);
    if (!old) fail("old_string is empty: to make a file, use write_file");
    if (old === rep) fail("old_string and new_string are the same");
    fileOf(req.path);
    if (isBinary(req.path)) fail("binary file: it cannot be edited as text");
    var t = readFile(req.path, true), n = t.split(old).length - 1;
    if (n === 0) {
        var squash = function (x) { return x.replace(/\s+/g, " ").trim(); };
        var hint = squash(t).indexOf(squash(old)) >= 0 ?
            " It does occur with different spacing or line breaks: copy the text exactly, as read_file shows it" +
            " (without the line numbers)." : " Read the file again (read_file) and copy the text exactly.";
        fail("old_string was not found in " + req.path + "." + hint);
    }
    if (n > 1 && !req.all)
        fail("old_string occurs " + n + " times in " + req.path + ": include more of the surrounding text to make it " +
             "unique, or set replace_all to change every one.");
    var at = t.indexOf(old), out;
    if (req.all) out = t.split(old).join(rep);
    else out = t.slice(0, at) + rep + t.slice(at + old.length);
    writeFile(req.path, out);
    /* the changed part, with a few lines around it */
    var line = t.slice(0, at).split("\n").length, newLines = out.split("\n");
    var first = Math.max(1, line - 3), last = Math.min(newLines.length, line + rep.split("\n").length + 2);
    printf("Replaced %d occurrence%s in %s. Now lines %d-%d:\n%s\n", req.all ? n : 1, (req.all ? n : 1) === 1 ? "" : "s",
           req.path, first, last, numbered(newLines.slice(first - 1, last), first));

} else if (req.op === "list") {
    var base = String(req.path || process.env.HOME).replace(/\/+$/, "") || "/";
    var bs = stat(base);
    if (!bs) fail("no such folder: " + base);
    if (!bs.isDirectory) fail(base + " is a file, not a folder");
    var pat = String(req.pattern || "**/*");
    /* glob -> regexp over paths relative to base: ** any folders, * and ? within one name */
    var rx = "^";
    for (var i = 0; i < pat.length; i++) {
        var c = pat.charAt(i);
        if (c === "*" && pat.charAt(i + 1) === "*") {
            if (pat.charAt(i + 2) === "/") { rx += "(?:.*/)?"; i += 2; } else { rx += ".*"; i++; }
        } else if (c === "*") rx += "[^/]*";
        else if (c === "?") rx += "[^/]";
        else rx += c.replace(/[.+^${}()|[\]\\]/g, "\\$&");
    }
    var re = new RegExp(rx + "$"), hidden = /(^|\/)\./.test(pat), found = [], more = false;
    (function walk(dir, rel) {
        var names;
        try { names = readDir(dir, true).sort(); } catch (e) { return; }
        for (var k = 0; k < names.length; k++) {
            var nm = names[k];
            if (nm === "." || nm === "..") continue;
            if (!hidden && nm.charAt(0) === ".") continue;
            var p = dir + "/" + nm, r = rel ? rel + "/" + nm : nm, st = lstat(p);
            if (!st) continue;
            var isDir = st.isDirectory && !st.isSymbolicLink;
            if (re.test(r) || (isDir && re.test(r + "/"))) {
                if (found.length >= LIST_MAX) { more = true; return; }
                found.push(sprintf("%10s  %s%s", isDir ? "-" : String(st.size), r, isDir ? "/" : st.isSymbolicLink ? " -> " + readLink(p) : ""));
            }
            if (isDir && nm !== ".git" && nm !== "node_modules") walk(p, r);
            if (more) return;
        }
    })(base, "");
    if (!found.length) printf("(nothing matches %s in %s)\n", pat, base);
    else printf("%s\n%s", found.join("\n"), more ? "(more than " + LIST_MAX + "; narrow the pattern)\n" : "");

} else fail("unknown operation");
