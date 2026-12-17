/* The chat's code tools, run in this chat's sandbox (lib/studio-sandbox.js), in the manner of a
   coding agent's:

     run_command  a bash command in the sandbox's home; asks the user first (unless the
                  administrator turned that off, or the user chose "Always in this chat")
     read_file    a text file with line numbers, or a range of its lines
     write_file   a file, written whole
     edit_file    an exact piece of text in a file replaced (it must occur once, or replace_all)
     list_files   the files matching a glob pattern
     search       the lines matching a regular expression, with their files and line numbers

   Only run_command asks: the others run nothing of the model's.  Their paths, patterns and text
   never pass through a shell: read, edit and list are done by lib/studio-sandbox-fs.js, run by
   rampart inside the sandbox; search hands grep its pattern in a file.

   Offered when the administrator has turned the sandbox on for this user, bubblewrap works here,
   and the user has Code switched on.  Files a command creates or changes go back to the page as
   `files' ({path, size, url, image}): images are shown, the rest offered as downloads, all through
   /apps/chat/sandbox-file, for this user only.
*/

rampart.globalize(rampart.utils);

var lib = process.scriptPath + "/lib/";
var sandbox = require(lib + "studio-sandbox.js");

var MODEL_HEAD = 12000, MODEL_TAIL = 6000;     /* characters of output the model gets */
var SEARCH_MAX = 200;                          /* matching lines search returns */
var IMAGE = /\.(png|jpe?g|gif|webp)$/i;
var FS_HELPER = readFile(lib + "studio-sandbox-fs.js", true);

function definitions(user, conv) {
    var s = sandbox.settings(), home = sandbox.homeInside(user.username, conv || "x"), mac = sandbox.platform() === "macos";
    var where = (mac ?
        "This chat's sandbox runs on macOS (a Seatbelt sandbox on the server, not a machine of its own), home " + home +
        " (kept between commands, for this chat only), with bash 3.2 and macOS's (BSD) command-line tools (e.g. sed -i '' " +
        "...), Xcode's clang/clang++, make, git and python3, and rampart (rampart file.js, with its modules, and python3r). " +
        "Not available here: rampart-lmdb and rampart-sql, and ps. Programs may not open ports: a server must use one " +
        "of the listening sockets passed in on 127.0.0.1, open file descriptors 3 and up ($LISTEN_FDS of them; " +
        "their ports, in order, are in $LISTEN_PORTS), e.g. in Python socket.socket(fileno=3); commands can reach " +
        "those ports only. " :
        "This chat's sandbox is a Linux machine of its own, home " + home + " (kept between commands, " +
        "for this chat only), with bash and the usual command-line tools, gcc/g++, make, python3 and rampart " +
        "(rampart file.js, with its modules, and python3r), plus whatever else is installed on the server. ") +
        "It has no network: nothing can be downloaded or installed (no pip, npm or curl to the internet). " +
        "Each command may run " + s.timeout + " s and use " + s.memory + " MB of memory; the sandbox holds " +
        s.disk + " MB. Files saved there are shown to the user (images inline, others as downloads).";
    var path = { type: "string", description: "A path relative to " + home + ", or absolute within it." };
    function tool(name, description, properties, required) {
        return { type: "function", function: { name: name, description: description,
                 parameters: { type: "object", properties: properties, required: required } } };
    }
    return [
        tool("run_command", "Run a bash command in the sandbox and get its output (stdout and stderr together) and " +
             "exit code: build, run and test code, use git, inspect the system. The user is asked first, so prefer " +
             "read_file, list_files and search for looking at files, and write_file and edit_file for changing them. " +
             where,
             { command: { type: "string", description: "The bash command or script to run, in " + home + "." },
               timeout: { type: "number", description: "Seconds it may run (at most " + s.timeout + "; default all of it)." } },
             ["command"]),
        tool("read_file", "Read a text file, with line numbers (as 'number<TAB>line'), all of it or a range of lines. " +
             "Read a file before editing it. Long lines are cut at 2000 characters.",
             { path: path,
               offset: { type: "number", description: "The first line to show (1-based; default 1)." },
               limit: { type: "number", description: "How many lines to show (default 2000)." } },
             ["path"]),
        tool("write_file", "Write a file whole: make it, or replace all of it. Folders are made as needed. To change " +
             "part of an existing file, use edit_file.",
             { path: path, content: { type: "string", description: "The file's entire content." } },
             ["path", "content"]),
        tool("edit_file", "Change part of a text file: old_string, an exact piece of its current text (as read_file " +
             "shows it, without the line numbers, with the same spaces and indentation), is replaced by new_string. " +
             "old_string must occur exactly once (include a few lines around the change to make it unique), unless " +
             "replace_all is true. Returns the changed lines.",
             { path: path,
               old_string: { type: "string", description: "The exact text to replace." },
               new_string: { type: "string", description: "The text to put in its place." },
               replace_all: { type: "boolean", description: "Replace every occurrence (default false)." } },
             ["path", "old_string", "new_string"]),
        tool("list_files", "List the files (with sizes) whose paths match a glob pattern, relative to a folder: '**' " +
             "matches any folders, '*' and '?' within a name, e.g. '**/*.c' or 'src/*'. Hidden files only when the " +
             "pattern names them (e.g. '**/.*').",
             { pattern: { type: "string", description: "The glob pattern (default '**/*', everything)." },
               path: { type: "string", description: "The folder to look in (default " + home + ")." } },
             []),
        tool("show_files", "Show files or folders of the sandbox to the user, in the chat: images are shown, text and " +
             "code files in a viewer (an HTML file can also be previewed, statically), and each can be downloaded; a " +
             "folder is offered as a .zip download (made for you: do not zip it yourself). Use it when you finish a task, for what the user will want to see " +
             "or take away (the main files, or the project's folder), not for every file you touched.",
             { paths: { type: "array", items: { type: "string" }, description: "Files or folders, in " + home + "." } },
             ["paths"]),
        tool("start_process", "Start a command in the background, such as a server, a watcher or a long build, and " +
             "return at once; later commands in this chat run beside it in the same sandbox (they can reach a " +
             "server it starts on localhost). It runs for `seconds' (default 600, at most " + s.bgMax + "), then is " +
             "stopped; at most " + s.bgCount + " at once in this chat. The user is asked first. Read its output with " +
             "process_output. Background processes also stop when the user closes or reloads the chat's page.",
             { command: { type: "string", description: "The bash command to run in the background, in " + home + "." },
               seconds: { type: "number", description: "How long it may run (at most " + s.bgMax + ")." } },
             ["command"]),
        tool("process_output", "Get a background process's output since it was last read, and whether it is still " +
             "running. With `wait', wait up to that many seconds (at most 30) for some output, e.g. while a server starts.",
             { id: { type: "string", description: "The process's id, as start_process returned it (e.g. p2)." },
               wait: { type: "number", description: "Seconds to wait for new output (default 0)." } },
             ["id"]),
        tool("list_processes", "List this chat's background processes: id, command, running or how it ended, time left.",
             {}, []),
        tool("stop_process", "Stop a background process (and everything it started).",
             { id: { type: "string", description: "The process's id." } }, ["id"]),
        tool("extend_process", "Give a running background process more time: it now runs for `seconds' from now " +
             "(at most " + s.bgMax + ").",
             { id: { type: "string", description: "The process's id." },
               seconds: { type: "number", description: "Seconds from now." } }, ["id", "seconds"]),
        tool("search", "Search files for lines matching a regular expression (extended, as grep -E), and get each " +
             "match as 'file:line:text'. Binary files and .git are skipped.",
             { pattern: { type: "string", description: "The regular expression." },
               path: { type: "string", description: "A file or folder to search (default " + home + ")." },
               glob: { type: "string", description: "Only files whose names match this, e.g. '*.py'." },
               ignore_case: { type: "boolean", description: "Match regardless of case." },
               max_results: { type: "number", description: "Most matching lines to return (default and at most " + SEARCH_MAX + ")." } },
             ["pattern"])
    ];
}

var VERB = { run_command: "Running", read_file: "Reading", write_file: "Writing", edit_file: "Editing",
             list_files: "Listing", search: "Searching for", show_files: "Showing", start_process: "Starting in the background",
             process_output: "Reading the output of", list_processes: "Listing background processes",
             stop_process: "Stopping", extend_process: "Giving more time to" };

function describe(name, args) {
    var s = name === "run_command" || name === "start_process" ? args.command : name === "search" ? args.pattern :
            /_process|process_/.test(name) ? args.id :
            name === "list_files" ? (args.pattern || "**/*") : args.path;
    s = String(s || "").replace(/\s+/g, " ").trim();
    if (s.length > 80) s = s.slice(0, 77) + "...";
    return (VERB[name] || name) + (s ? ": " + s : "");
}

/* the path as the sandbox sees it, or null if it would leave the home */
function insidePath(home, p, dflt) {
    p = String(p === undefined || p === null || p === "" ? (dflt || "") : p).trim();
    if (!p || p.length > 1024 || /\0/.test(p)) return null;
    if (p.charAt(0) !== "/") p = home + "/" + p;
    var parts = [];
    p.split("/").forEach(function (seg) {
        if (!seg || seg === ".") return;
        if (seg === "..") parts.pop(); else parts.push(seg);
    });
    p = "/" + parts.join("/");
    return p === home || p.indexOf(home + "/") === 0 ? p : null;
}

function quote(s) {
    return "'" + String(s).replace(/'/g, "'\\''") + "'";
}

/* output for the model: its start and end when long */
function clip(text) {
    if (text.length <= MODEL_HEAD + MODEL_TAIL) return text;
    return text.slice(0, MODEL_HEAD) + "\n[... " + (text.length - MODEL_HEAD - MODEL_TAIL) + " characters left out ...]\n" +
           text.slice(-MODEL_TAIL);
}

/* run one call: done({content, summary, status, files}) */
function run(turn, name, args, alive, done) {
    var user = turn.user;
    function fail(msg) {
        done({ content: "Error: " + msg, summary: "Error: " + msg, status: "error" });
    }
    if (!user || !sandbox.mayUse(user)) return fail("the code tools are not available to this user");
    if (!turn.chatId) return fail("this chat has no sandbox");
    var home = sandbox.homeInside(user.username, turn.chatId), command, input, files, p;
    function fsOp(req) {
        input = JSON.stringify(req);
        files = { "fs.js": FS_HELPER };
        command = "rampart \"$RUN_DIR/fs.js\"";
    }

    var conn = turn.conn || {}, chat = turn.chatId;
    function procLine(pr) {
        return pr.id + "  " + (pr.running ? "running, " + pr.left + " s left" :
               "ended" + (pr.exit !== null && pr.exit >= 0 ? " (exit code " + pr.exit + ")" : "") + (pr.why ? ": " + pr.why : "")) +
               "  " + pr.command;
    }
    function ok(text) { done({ content: text, summary: text.slice(0, 4000), status: "ok" }); }
    if (name === "show_files") {
        var want = Array.isArray(args.paths) ? args.paths : args.paths ? [args.paths] : [];
        if (!want.length) return fail("no paths");
        var shown = [], missing = [];
        want.slice(0, 20).forEach(function (w) {
            var ip = insidePath(home, w);
            var e = ip && sandbox.entry(user.username, chat, ip === home ? "" : ip.slice(home.length + 1));
            if (!e) return missing.push(String(w));
            shown.push(e.folder ?
                { path: e.path || "(home)", size: e.size, count: e.count, folder: true, url: sandbox.zipUrl(chat, e.path) } :
                { path: e.path, size: e.size, kind: e.kind, image: e.kind === "image", url: sandbox.fileUrl(chat, e.path),
                  shown: true });
        });
        if (!shown.length) return fail("nothing to show: " + missing.join(", ") + " not found in " + home);
        return done({ content: "Shown to the user: " + shown.map(function (f) {
                          return f.path + (f.folder ? " (folder, as a .zip)" : ""); }).join(", ") +
                          (missing.length ? ". Not found: " + missing.join(", ") : ""),
                      summary: "Shown: " + shown.map(function (f) { return f.path; }).join(", "),
                      status: "ok", files: shown });
    }
    if (name === "start_process") {
        if (!String(args.command || "").trim()) return fail("no command");
        var st = sandbox.startProcess({ conn: conn, user: user, conv: chat, command: args.command, seconds: args.seconds });
        if (st.error) return fail(st.error);
        return ok("Started background process " + st.id + "; it will be stopped in " + st.seconds + " s (extend_process " +
                  "gives it more). Read its output with process_output (id " + st.id + ").");
    }
    if (name === "process_output")
        return sandbox.processOutput(conn, chat, args.id, args.wait, function (r) {
            if (r.error) return fail(r.error);
            ok("Process " + procLine(r.proc) + "\n" + (r.skipped ? "[... " + r.skipped + " characters of older output were " +
               "not kept ...]\n" : "") + (r.output ? clip(r.output) : "(no new output)"));
        });
    if (name === "list_processes") {
        var list = sandbox.processes(conn, chat);
        return ok(list.length ? list.map(procLine).join("\n") : "No background processes in this chat.");
    }
    if (name === "stop_process") {
        var sp = sandbox.stopProcess(conn, chat, args.id);
        return sp.error ? fail(sp.error) : ok(sp.stopping ? "Stopping " + sp.proc.id + "." : "Process " + procLine(sp.proc));
    }
    if (name === "extend_process") {
        var ex = sandbox.extendProcess(conn, chat, args.id, args.seconds);
        return ex.error ? fail(ex.error) : ok("Process " + procLine(ex.proc));
    }

    if (name === "run_command") {
        command = String(args.command || "");
        if (!command.trim()) return fail("no command");
    } else if (name === "write_file") {
        p = insidePath(home, args.path);
        if (!p || p === home) return fail("the path must be a file inside " + home);
        input = typeof args.content === "string" ? args.content : JSON.stringify(args.content);
        command = "p=" + quote(p) + "; mkdir -p \"$(dirname \"$p\")\" && cp \"$RUN_DIR/input\" \"$p\" && " +
                  "echo \"Wrote $(wc -c < \"$p\") bytes ($(wc -l < \"$p\") lines) to $p\"";
    } else if (name === "read_file") {
        p = insidePath(home, args.path);
        if (!p || p === home) return fail("the path must be a file inside " + home);
        fsOp({ op: "read", path: p, offset: args.offset, limit: args.limit });
    } else if (name === "edit_file") {
        p = insidePath(home, args.path);
        if (!p || p === home) return fail("the path must be a file inside " + home);
        if (typeof args.old_string !== "string" || typeof args.new_string !== "string")
            return fail("old_string and new_string must both be given, as text");
        fsOp({ op: "edit", path: p, old: args.old_string, "new": args.new_string, all: !!args.replace_all });
    } else if (name === "list_files") {
        p = insidePath(home, args.path, home);
        if (!p) return fail("the folder must be inside " + home);
        fsOp({ op: "list", path: p, pattern: args.pattern ? String(args.pattern) : "**/*" });
    } else if (name === "search") {
        p = insidePath(home, args.path, home);
        if (!p) return fail("the path must be inside " + home);
        if (!args.pattern) return fail("no pattern");
        var max = Math.min(SEARCH_MAX, Math.max(1, parseInt(args.max_results, 10) || SEARCH_MAX));
        input = String(args.pattern);
        /* the pattern in a file (grep -f), the path and glob quoted: nothing of the model's reaches the shell */
        command = "cd " + quote(home) + " && grep -rnIE " + (args.ignore_case ? "-i " : "") + "--exclude-dir=.git " +
                  (args.glob ? "--include=" + quote(String(args.glob)) + " " : "") + "-f \"$RUN_DIR/input\" -- " +
                  quote(p === home ? "." : p.slice(home.length + 1)) + " 2>&1 | cut -c1-500 | head -n " + (max + 1) +
                  " > \"$RUN_DIR/found\"; n=$(wc -l < \"$RUN_DIR/found\"); head -n " + max + " \"$RUN_DIR/found\" | sed 's#^\\./##';" +
                  " if [ \"$n\" -eq 0 ]; then echo '(no matches)'; elif [ \"$n\" -gt " + max + " ]; then" +
                  " echo '(more than " + max + " matching lines; narrow the search)'; fi";
    } else return fail("unknown tool " + name);

    sandbox.run({ conn: conn, user: user, conv: chat, command: command, input: input, files: files, timeout: args.timeout,
                  alive: alive },
        function (r) {
            if (r.error) return fail(r.error);
            var made = (r.files || []).map(function (f) {
                return { path: f.path, size: f.size, changed: f.changed, url: sandbox.fileUrl(turn.chatId, f.path),
                         image: IMAGE.test(f.path) };
            });
            var out = String(r.stdout || ""), stopped = r.timedOut || r.killed || r.diskFull || r.memoryKill;
            var ok = r.exit === 0 && !stopped;
            var text;
            if (name === "run_command") {
                text = (stopped ? "Stopped: " + r.why + "." : "Exit code " + r.exit + ".") +
                       (r.truncated ? " (The output was cut at 1 MB.)" : "") + "\n" + clip(out);
                if (made.length)
                    text += "\n\nFiles created or changed (shown to the user): " +
                            made.map(function (f) { return f.path + " (" + f.size + " bytes)"; }).join(", ");
            } else {
                text = stopped ? "Stopped: " + r.why + "." : ok ? clip(out) : "Error: " + clip(out.trim());
            }
            if (r.bytes > r.diskLimit)
                text += "\n\nThe sandbox is over its disk limit (" + Math.round(r.bytes / 1048576) + " of " +
                        Math.round(r.diskLimit / 1048576) + " MB): delete files before writing more.";
            done({ content: text, summary: text.slice(0, 4000), status: ok ? "ok" : "error", files: made });
        });
}

module.exports = { definitions: definitions, describe: describe, run: run };
