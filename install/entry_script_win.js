/*
   rampart installer driver, native Windows
   ========================================

   The counterpart of entry_script.js.  build-installer.sh puts this file in
   the bundle as entry_script.js when it runs on Windows, so starting
   rampart-install-<ver>-windows-x86_64.exe runs it.  (The bundle unpacks
   itself into a folder beside the .exe first, and this script copies from
   there; see src/rp_bundle_win.c.)

   Three install profiles:

     SYSTEM ("C:\Program Files\rampart")
       Offered when the installer can write there, which means it was started
       from an elevated ("Run as administrator") prompt.  <prefix>\bin is
       added to the machine's PATH.

     USER ("%LOCALAPPDATA%\Programs\rampart")
       Needs no elevation.  <prefix>\bin is added to the user's PATH.

     SELF-CONTAINED (--prefix DIR)
       Skips the menu.  Files land in DIR and nothing outside it is touched:
       PATH is left alone.

   The menu also takes a folder of your choice.  All profiles write
   <prefix>\bin\rampart-uninstall.cmd, which reverses the install.

   Paths are kept with forward slashes inside this script (rampart takes
   either) and shown with backslashes.
*/

rampart.globalize(rampart.utils);

/* ============== command-line flags ============== */
/* process.argv = ["<bundle>", "entry_script.js", ...user args] */
var AUTO = false;
var PREFIX = null;   /* --prefix DIR: self-contained install, PATH not changed */

function fwd(p) { return ("" + p).replace(/\\/g, "/"); }
function win(p) { return ("" + p).replace(/\//g, "\\"); }
function isAbs(p) { return /^[A-Za-z]:\//.test(p); }
function stripSlash(p) {
    while (p.length > 3 && p.charAt(p.length - 1) === "/") p = p.slice(0, -1);
    return p;
}

for (var _ai = 2; _ai < process.argv.length; _ai++) {
    var _arg = process.argv[_ai];
    if (_arg === "-q" || _arg === "--quiet"
     || _arg === "-a" || _arg === "--auto"
     || _arg === "-y" || _arg === "--yes")
        AUTO = true;
    else if (_arg === "-p" || _arg === "--prefix" || /^--prefix=/.test(_arg)) {
        PREFIX = (_arg.charAt(1) === "-" && _arg.indexOf("=") > 0)
                 ? _arg.slice(_arg.indexOf("=") + 1)
                 : process.argv[++_ai];
        if (!PREFIX) {
            printf("%s requires a folder\nTry %s --help\n", _arg, process.argv[0]);
            process.exit(1);
        }
        PREFIX = fwd(PREFIX);
        /* relative paths are taken from the current directory */
        if (!isAbs(PREFIX))
            PREFIX = fwd(getcwd()) + "/" + PREFIX.replace(/^(\.\/)+/, "");
        PREFIX = stripSlash(PREFIX);
    }
    else if (_arg === "-h" || _arg === "--help") {
        printf("Usage: %s [options]\n\n", process.argv[0]);
        printf("Options:\n");
        printf("  -a, --auto, --quiet, -q, -y\n");
        printf("        Install without questions, into the default folder:\n");
        printf("        C:\\Program Files\\rampart when started from an elevated\n");
        printf("        prompt, otherwise %%LOCALAPPDATA%%\\Programs\\rampart.\n");
        printf("  -p DIR, --prefix DIR, --prefix=DIR\n");
        printf("        Install into DIR (relative paths are taken from the\n");
        printf("        current directory) without the install menu.  Nothing\n");
        printf("        outside DIR is changed, PATH included; run\n");
        printf("        DIR\\bin\\rampart.exe or add DIR\\bin to PATH yourself.\n");
        printf("        Combine with --auto to skip the final confirmation.\n");
        printf("  -h, --help\n");
        printf("        Show this message.\n");
        process.exit(0);
    } else {
        printf("Unknown option: %s\nTry %s --help\n", _arg, process.argv[0]);
        process.exit(1);
    }
}

/* ============== small helpers ============== */

function _trim(s) {
    if (s == null || s === false) return "";
    return ("" + s).replace(/^\s+|\s+$/g, "");
}

function fileExists(path) {
    var st;
    try { st = stat(path); } catch (e) { return false; }
    return !!st;
}

function env(name) { return process.env[name] ? fwd(process.env[name]) : ""; }

/* Refuse to install into (and later, uninstall from) a folder that is not
   ours to fill or empty: a drive's root, the Windows folder, Program Files
   itself, a profile folder and the like.  Returns null on OK, or an error
   string.  uninstall_win.js applies the same test to the prefix a manifest
   records before it removes anything. */
function unsafeDirs() {
    var out = {}, add = function (p) { if (p) out[stripSlash(fwd(p)).toLowerCase()] = 1; };
    ["SystemRoot", "ProgramFiles", "ProgramFiles(x86)", "ProgramW6432", "ProgramData",
     "CommonProgramFiles", "USERPROFILE", "APPDATA", "LOCALAPPDATA", "PUBLIC",
     "TEMP", "TMP", "OneDrive"].forEach(function (n) { add(process.env[n]); });
    if (process.env.SystemRoot) add(process.env.SystemRoot + "/System32");
    if (process.env.LOCALAPPDATA) add(process.env.LOCALAPPDATA + "/Programs");
    if (process.env.USERPROFILE) {
        add(process.env.USERPROFILE + "/..");
        ["Desktop", "Documents", "Downloads"].forEach(function (d) {
            add(process.env.USERPROFILE + "/" + d);
        });
    }
    if (process.env.SystemDrive) add(process.env.SystemDrive + "/Users");
    return out;
}
function validatePrefix(prefix) {
    if (typeof prefix !== "string" || prefix === "")
        return "no folder given";
    if (!isAbs(prefix))
        return "the folder must be a full path with a drive letter (C:\\...): " + win(prefix);
    if (/[<>"|?*]/.test(prefix) || prefix.indexOf(":", 2) >= 0)
        return "not a valid folder name: " + win(prefix);
    if (prefix.indexOf("/..") >= 0 || prefix.indexOf("/./") >= 0 || /\/\.$/.test(prefix))
        return "the folder may not contain '.' or '..' parts: " + win(prefix);
    var norm = stripSlash(prefix);
    if (/^[A-Za-z]:\/?$/.test(norm))
        return win(norm) + " is the root of a drive; rampart needs a folder of its own";
    if (unsafeDirs()[norm.toLowerCase()])
        return win(norm) + " is a system or profile folder; rampart needs a folder of its own";
    return null;
}

/* ============== input ============== */

/* Every answer is a line: a console hands input over when Enter is pressed,
   so reading one character would leave the Enter for the next question. */
function askLine(def) {
    var line;
    try { line = readLine(stdin).next(); }
    catch (e) { printf("\n"); process.exit(0); }
    if (line === null || line === undefined || line === false)
    { printf("\n"); process.exit(0); }        /* end of input / Ctrl-C */
    line = _trim(line);
    return line === "" ? (def != null ? def : "") : line;
}

function askKey(def) { return askLine(def).charAt(0).toLowerCase(); }

function askYN(prompt, def) {
    var hint = def ? " [Y/n] " : " [y/N] ";
    while (true) {
        printf("%s%s", prompt, hint);
        stdout.fflush();
        var ans = askKey(def ? "y" : "n");
        if (ans === "y") return true;
        if (ans === "n") return false;
        printf("Please answer y or n.\n");
    }
}

/* ============== the two standard places ============== */

var SYSTEM_PREFIX = (env("ProgramW6432") || env("ProgramFiles") || "C:/Program Files") + "/rampart";
var USER_PREFIX   = (env("LOCALAPPDATA") || (env("USERPROFILE") + "/AppData/Local")) + "/Programs/rampart";

/* Can this process create files in `dir'?  Asked by doing it: Windows
   decides by ACL and by elevation, which no mode bit shows. */
function canWriteIn(dir) {
    var probe = dir + "/.rampart-write-test-" + process.getpid();
    try { fwrite(probe, ""); } catch (e) { return false; }
    try { rm(probe, {force: true}); } catch (e) {}
    return true;
}

function nearestExisting(dir) {
    while (dir.length > 3 && !fileExists(dir)) dir = dir.replace(/\/[^\/]*$/, "");
    return dir;
}

var _canSys;
function canSystemInstall() {
    if (_canSys === undefined) _canSys = canWriteIn(nearestExisting(SYSTEM_PREFIX));
    return _canSys;
}

/* ============== banner ============== */

function banner(prefix, pathScope) {
    printf(
"\n"+
"Welcome to the rampart installer.\n"+
"\n"+
"Rampart and its modules are licensed under the MIT license, with the\n"+
"exception of rampart-sql and the texis command-line tools (addtable,\n"+
"backref, kdbfchk, metamorph, rex, texislockd, tsql), which are covered\n"+
"by a separate license -- see LICENSE-tsal.txt inside the resulting\n"+
"install.  Other components carry their own licenses; those texts are\n"+
"in the licenses folder.\n"+
"\n"+
"This installer will copy rampart, a curated set of modules and a\n"+
"starter web server with the Mini IDE and the documentation into the\n"+
"location below.  The whole install lives in a single folder and can\n"+
"be removed at any time by running rampart-uninstall.cmd.\n"+
"\n"+
"  Install location:  %s\n", win(prefix));
    if (pathScope === "machine")
        printf("  PATH:              %s\\bin is added to the PATH of this computer\n", win(prefix));
    else if (pathScope === "user")
        printf("  PATH:              %s\\bin is added to your PATH\n", win(prefix));
    else
        printf("  PATH:              not changed; run %s\\bin\\rampart.exe\n", win(prefix));
    printf(
"\n"+
"Bundled modules: rampart-{cmark,crypto,curl,html,lmdb,net,server,sql,\n"+
"                          totext}.so, rampart-{sqlUpdate,webserver}.js,\n"+
"                          babel.js, babel-polyfill.js\n"+
"More with:       rampart --install --list\n"+
"\n");
}

/* ============== menu ============== */

function chooseProfile() {
    var sys = canSystemInstall();
    while (true) {
        printf("\nInstall options:\n\n");
        if (sys) {
            printf("  1) Install to %s\n     (for everyone on this computer; added to the computer's PATH)\n", win(SYSTEM_PREFIX));
            printf("  2) Install to %s\n     (for you; added to your PATH)\n", win(USER_PREFIX));
            printf("  3) Install to another folder\n");
            printf("  4) Cancel installation\n\n");
        } else {
            printf("  1) Install to %s\n     (for you; added to your PATH)\n", win(USER_PREFIX));
            printf("  2) Install to another folder\n");
            printf("  3) Cancel installation\n\n");
            printf("  (To install to %s, start this installer from a\n   prompt opened with \"Run as administrator\".)\n\n", win(SYSTEM_PREFIX));
        }
        printf("[1] > ");
        stdout.fflush();
        var choice = askKey("1");

        if (sys) {
            if (choice === "1") return { prefix: SYSTEM_PREFIX, pathScope: "machine" };
            if (choice === "2") return { prefix: USER_PREFIX,   pathScope: "user" };
            if (choice === "3") return customize(true);
            if (choice === "4") { printf("Cancelled.\n"); process.exit(0); }
        } else {
            if (choice === "1") return { prefix: USER_PREFIX,   pathScope: "user" };
            if (choice === "2") return customize(false);
            if (choice === "3") { printf("Cancelled.\n"); process.exit(0); }
        }
        printf("Please pick one of the listed options.\n");
    }
}

function customize(sysAvailable) {
    var defaultPrefix = sysAvailable ? SYSTEM_PREFIX : USER_PREFIX;
    var prefix;
    while (true) {
        printf("Install folder [%s]: ", win(defaultPrefix));
        stdout.fflush();
        prefix = stripSlash(fwd(askLine(defaultPrefix)).replace(/^"(.*)"$/, "$1"));
        var err = validatePrefix(prefix);
        if (!err) break;
        printf("  %s\n", err);
        printf("  Pick a different folder (or Ctrl-C to cancel).\n");
    }

    var pathScope = null;
    if (askYN("Add " + win(prefix) + "\\bin to PATH?", true)) {
        pathScope = "user";
        if (sysAvailable && askYN("For everyone on this computer (no = only for you)?", false))
            pathScope = "machine";
    }
    return { prefix: prefix, pathScope: pathScope };
}

/* ============== filesystem ============== */

function ensureDir(path) {
    try { mkdir(path, true); } catch (e) {
        printf("ERROR: could not create %s: %s\n", win(path), e.message);
        process.exit(1);
    }
}

function writeFile(path, content) {
    try { fwrite(path, content); } catch (e) {
        printf("ERROR: could not write %s: %s\n", win(path), e.message);
        process.exit(1);
    }
}

/* Where the bundle unpacked itself: the folder that holds the bare
   rampart.exe now running and the payload. */
var BUNDLE_DIR = fwd(process.installPathExec).replace(/\/[^\/]*$/, "");

function installBareRampart(prefix) {
    ensureDir(prefix + "/bin");
    try { copyFile(process.installPathExec, prefix + "/bin/rampart.exe", true); }
    catch (e) {
        printf("ERROR: could not write %s\\bin\\rampart.exe: %s\n", win(prefix), e.message);
        process.exit(1);
    }
    printf("  installed: %s\\bin\\rampart.exe (%d bytes)\n", win(prefix),
           stat(prefix + "/bin/rampart.exe").size);
}

/* bin\ (the texis tools and the DLLs), modules\, licenses\, etc\ (the CA
   bundle), share\ (time-zone data) and the two top-level license files */
function extractPayload(prefix) {
    payloadExtract(prefix, ["bin/", "modules/", "licenses/", "etc/", "share/",
                            "LICENSE", "LICENSE-tsal.txt"]);
    printf("  installed: %s\\{bin,modules,licenses,etc,share}\\*, LICENSE, LICENSE-tsal.txt\n", win(prefix));
}

/* ============== web_server ==============
 * As on the other platforms: the Mini IDE is a tool we ship, so it is
 * refreshed on every install; the rest is starter scaffolding for the
 * user's own site and is written once, never overwritten.
 */
var IDE_PATHS = ["web_server/ide",
                 "web_server/mini-ide-conf.js",
                 "web_server/start-mini-ide.sh"];

function installWebServer(prefix) {
    var pl = payloadList();
    if (!pl || !pl["web_server/web_server_conf.js"]) {
        printf("  WARN: this bundle carries no web_server -- skipping\n");
        return false;
    }

    if (!fileExists(prefix + "/web_server")) {
        payloadExtract(prefix, ["web_server/"]);
        printf("  installed: %s\\web_server\\* (site scaffolding + Mini IDE)\n", win(prefix));
        return true;
    }

    payloadExtract(prefix, IDE_PATHS);
    printf("  refreshed: %s\\web_server\\ide\\* (+ mini-ide-conf.js, start-mini-ide.sh)\n", win(prefix));
    printf("             kept your existing %s\\web_server site files\n", win(prefix));

    /* the docs the IDE builds from ide/docs/html on its next start */
    [prefix + "/web_server/ide/html/docs", prefix + "/web_server/ide/data/docs"].forEach(function (g) {
        if (!fileExists(g)) return;
        try { rm(g, {recursive: true, force: true}); }
        catch (e) { printf("  WARN: could not remove %s: %s\n", win(g), e.message); }
    });
    return true;
}

/* ============== PATH ============== */

/* rampart-path.ps1 (cmake/windows/install-path.ps1) edits the PATH kept in
   the registry and tells running programs that it changed. */
function runPathScript(prefix, scope, remove) {
    var args = ["powershell", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
                "-File", win(prefix + "/bin/rampart-path.ps1"),
                "-Dir", win(prefix + "/bin"),
                "-Scope", scope === "machine" ? "Machine" : "User"];
    if (remove) args.push("-Remove");
    var r;
    try { r = exec.apply(null, args); } catch (e) { return { ok: false, text: e.message }; }
    return { ok: r && r.exitStatus === 0,
             text: _trim((r && (r.stdout || "")) + " " + (r && (r.stderr || ""))) };
}

/* ============== installed.json manifest ============== */

/* The component manifest this bundle was built with (bin\manifest.json
   once installed), or null for a bundle made without one. */
var _bundleManifest;
function bundleManifest() {
    if (_bundleManifest !== undefined) return _bundleManifest;
    _bundleManifest = null;
    var pl = payloadList();
    if (pl && pl["manifest.json"]) {
        try { _bundleManifest = JSON.parse(bufferToString(payloadGet("manifest.json"))); }
        catch (e) { printf("  WARN: the bundle's manifest.json is unreadable: %s\n", e.message); }
    }
    return _bundleManifest;
}

/* What `rampart --upgrade` compares against: the core components exactly
   as this bundle installed them. */
function componentBaseline() {
    var m = bundleManifest(), out = {};
    if (!m || !m.components) return out;
    Object.keys(m.components).forEach(function (k) {
        var c = m.components[k];
        if (c.core) out[k] = { version: c.version, contentHash: c.contentHash };
    });
    return out;
}

function buildManifest(prefix, pathScope, haveWs) {
    /* Schema v2, as entry_script.js writes it: every file by its full path;
       a trailing slash means "a folder, removed as a whole".
       uninstall_win.js and rampart-install.js read it. */
    var err = validatePrefix(prefix);
    if (err) { printf("FATAL: %s\n", err); process.exit(1); }

    var coreFiles = [prefix + "/bin/rampart.exe"];
    var pl = payloadList();
    for (var name in pl) {
        if (name.charAt(name.length - 1) === "/") continue;    /* folders */
        if (name === "entry_script.js" || name === "uninstall.js" ||
            name === "rampart-path.ps1" || name === "release-notes.txt") continue;
        if (name === "rampart-install.js" || name === "packages.js" ||
            name === "manifest.json") continue;                                 /* land in bin\, below */
        if (name.indexOf("web_server/") === 0) continue;
        coreFiles.push(prefix + "/" + name);
    }

    /* The Mini IDE is ours; the site scaffolding beside it may be the
       user's web site by the time anyone uninstalls, so it is not listed. */
    if (haveWs) {
        coreFiles.push(prefix + "/web_server/ide/");
        coreFiles.push(prefix + "/web_server/mini-ide-conf.js");
        coreFiles.push(prefix + "/web_server/start-mini-ide.sh");
    }

    coreFiles.push(prefix + "/installed.json");
    coreFiles.push(prefix + "/bin/rampart-uninstall.cmd");
    coreFiles.push(prefix + "/bin/rampart-uninstall.js");
    coreFiles.push(prefix + "/bin/rampart-path.ps1");
    coreFiles.push(prefix + "/bin/rampart-install.js");
    coreFiles.push(prefix + "/bin/packages.js");
    if (bundleManifest()) coreFiles.push(prefix + "/bin/manifest.json");
    coreFiles.sort();

    var nowIso = new Date().toISOString();
    var bm = bundleManifest();
    return {
        schema:          2,
        rampart_version: rampart.version,
        release:         bm ? bm.release : rampart.version,
        channel:         bm ? bm.channel : undefined,
        components:      componentBaseline(),
        installed_at:    nowIso,
        prefix:          prefix,
        profile:         PREFIX ? "prefix" : pathScope === "machine" ? "system" : "user",
        path_scope:      pathScope,       /* "machine", "user" or null: whose PATH has <prefix>\bin */
        packages: {
            "core": {
                installed_by: "installer",
                installed_at: nowIso,
                version:      rampart.version,
                files:        coreFiles
            }
        },
        rc_files: [],
        symlinks: []
    };
}

/* ============== rampart-uninstall.{cmd,js}, rampart-install.js ============== */

function writeUninstallScripts(prefix) {
    fwrite(prefix + "/bin/rampart-uninstall.js", payloadGet("uninstall.js"));
    fwrite(prefix + "/bin/rampart-path.ps1",     payloadGet("rampart-path.ps1"));
    fwrite(prefix + "/bin/rampart-install.js",   payloadGet("rampart-install.js"));
    fwrite(prefix + "/bin/packages.js",          payloadGet("packages.js"));
    if (bundleManifest())
        fwrite(prefix + "/bin/manifest.json",    payloadGet("manifest.json"));

    /* A program cannot delete itself while it runs, and cmd reads a batch
       file as it goes.  So the shim copies rampart.exe and the uninstall
       script to %TEMP% and runs those copies from one parenthesized block,
       which cmd has read in full before the files under it disappear.
       "(goto) 2>nul" ends the batch file there, so that cmd does not look
       for its next line in a file that is gone; the exit code is 1 when
       the install is still there (cancelled, or files were in use).
       The prefix is written in at install time, not worked out from %~dp0. */
    var p = win(prefix).replace(/%/g, "%%");
    var cmd =
"@echo off\r\n"+
"rem rampart uninstall shim.  The install folder is written in below.\r\n"+
"setlocal\r\n"+
"set \"RP_PREFIX=" + p + "\"\r\n"+
"if not exist \"%RP_PREFIX%\\bin\\rampart.exe\" goto :damaged\r\n"+
"if not exist \"%RP_PREFIX%\\bin\\rampart-uninstall.js\" goto :damaged\r\n"+
"set \"RP_TMP=%TEMP%\\rampart-uninstall-%RANDOM%%RANDOM%\"\r\n"+
"mkdir \"%RP_TMP%\" || exit /b 1\r\n"+
"copy /y \"%RP_PREFIX%\\bin\\rampart.exe\" \"%RP_TMP%\\rampart.exe\" >nul || exit /b 1\r\n"+
"copy /y \"%RP_PREFIX%\\bin\\rampart-uninstall.js\" \"%RP_TMP%\\rampart-uninstall.js\" >nul || exit /b 1\r\n"+
"cd /d \"%RP_TMP%\"\r\n"+
"(\r\n"+
"    \"%RP_TMP%\\rampart.exe\" \"%RP_TMP%\\rampart-uninstall.js\" \"%RP_PREFIX%\" %*\r\n"+
"    cd /d \"%TEMP%\"\r\n"+
"    (goto) 2>nul & rmdir /s /q \"%RP_TMP%\" & if exist \"%RP_PREFIX%\\installed.json\" (cmd /d /c exit 1) else (cmd /d /c exit 0)\r\n"+
")\r\n"+
":damaged\r\n"+
"echo rampart at \"%RP_PREFIX%\" is missing bin\\rampart.exe or bin\\rampart-uninstall.js.\r\n"+
"echo Nothing was removed.  If you mean to remove it, delete the folder yourself.\r\n"+
"exit /b 1\r\n";
    writeFile(prefix + "/bin/rampart-uninstall.cmd", cmd);
    printf("  wrote: %s\\bin\\rampart-uninstall.{cmd,js}\n", win(prefix));
}

/* ============== back up an existing install ==============
 * As on the other platforms: only the folders the installer owns -- bin and
 * modules -- are moved aside with a date suffix; whatever else is in the
 * prefix (databases, a web site) stays.  A rampart or texislockd still
 * running from the old bin keeps its files open, and then Windows refuses
 * the rename.
 */
function dateStamp() {
    var d = new Date();
    function p(n) { return (n < 10 ? "0" : "") + n; }
    return d.getFullYear() + "-" + p(d.getMonth() + 1) + "-" + p(d.getDate()) +
           "_" + p(d.getHours()) + p(d.getMinutes()) + p(d.getSeconds());
}

function backupExistingInstall(prefix) {
    var moved = [];
    if (!fileExists(prefix)) return moved;
    var stamp = dateStamp();
    ["bin", "modules"].forEach(function (sub) {
        var src = prefix + "/" + sub;
        if (!fileExists(src)) return;
        var dst = prefix + "/" + sub + "." + stamp;
        try { rename(src, dst); }
        catch (e) {
            printf("ERROR: could not rename %s to %s: %s\n", win(src), win(dst), e.message);
            printf("A program from the existing install is probably still running\n");
            printf("(rampart.exe, or texislockd.exe, which stays for a minute after\n");
            printf("its last use).  Close it and run the installer again.\n");
            /* put back what was already moved, so the old install still works */
            moved.forEach(function (m) { try { rename(m.to, m.from); } catch (e2) {} });
            process.exit(1);
        }
        moved.push({ from: src, to: dst });
    });
    return moved;
}

function ensurePermsForPrefix(prefix) {
    var hint = "Start the installer from a prompt opened with \"Run as administrator\",\nor choose a different folder.";
    var st = stat(prefix);
    if (!st) {
        try { mkdir(prefix, true); } catch (e) {
            printf("ERROR: cannot create %s: %s\n%s\n", win(prefix),
                   e.message.replace(/^.*: /, ""), hint);
            process.exit(1);
        }
        return;
    }
    if (!st.isDirectory) {
        printf("ERROR: %s exists and is not a folder.\n", win(prefix));
        process.exit(1);
    }
    if (!canWriteIn(prefix)) {
        printf("ERROR: you cannot write in %s.\n%s\n", win(prefix), hint);
        process.exit(1);
    }
}

/* The folder the bundle unpacked into is of no use once the install is
   done.  This rampart.exe runs from it, so it cannot remove it; the
   launcher does, after we exit, when it finds this file there (see
   remove_if_asked() in src/rp_bundle_win.c). */
function removeBundleDirLater(prefix) {
    if (process.env.RAMPART_KEEP_BUNDLE_DIR) return;
    if (!fileExists(BUNDLE_DIR + "/.rampart-bundle")) return;
    if (stripSlash(BUNDLE_DIR).toLowerCase() === stripSlash(prefix).toLowerCase()) return;
    try { fwrite(BUNDLE_DIR + "/.rampart-bundle-remove", ""); } catch (e) {}
}

/* ============== main ============== */

(function main() {
    var choice;
    if (PREFIX) {
        var perr = validatePrefix(PREFIX);
        if (perr) { printf("ERROR: %s\n", perr); process.exit(1); }
        banner(PREFIX, null);
        choice = { prefix: PREFIX, pathScope: null };
        printf("\nInstall --> %s (self-contained, --prefix)\n", win(choice.prefix));
    } else if (AUTO) {
        var sysA = canSystemInstall();
        choice = { prefix: sysA ? SYSTEM_PREFIX : USER_PREFIX, pathScope: sysA ? "machine" : "user" };
        banner(choice.prefix, choice.pathScope);
        printf("\nAuto install --> %s\n", win(choice.prefix));
    } else {
        var sys = canSystemInstall();
        banner(sys ? SYSTEM_PREFIX : USER_PREFIX, sys ? "machine" : "user");
        choice = chooseProfile();
    }

    printf("\nReady to install with:\n");
    printf("  folder:        %s\n", win(choice.prefix));
    printf("  add to PATH:   %s\n", choice.pathScope === "machine" ? "yes (this computer's PATH)"
                                  : choice.pathScope === "user"  ? "yes (your PATH)" : "no");
    if (!AUTO && !askYN("\nProceed?", true)) {
        printf("Cancelled.\n");
        process.exit(0);
    }

    /* after "Proceed?", since a missing folder is checked by creating it */
    ensurePermsForPrefix(choice.prefix);
    var moved = backupExistingInstall(choice.prefix);
    ensureDir(choice.prefix);

    printf("\nInstalling...\n");
    installBareRampart(choice.prefix);
    extractPayload(choice.prefix);
    var haveWs = installWebServer(choice.prefix);
    writeUninstallScripts(choice.prefix);

    var pathNote = null;
    if (choice.pathScope) {
        var pr = runPathScript(choice.prefix, choice.pathScope, false);
        if (pr.ok) printf("  PATH: %s\n", pr.text);
        else {
            printf("  WARN: could not add %s\\bin to PATH: %s\n", win(choice.prefix), pr.text);
            pathNote = "PATH was not changed.";
            choice.pathScope = null;
        }
    }

    var manifest = buildManifest(choice.prefix, choice.pathScope, haveWs);
    writeFile(choice.prefix + "/installed.json", JSON.stringify(manifest, null, 2) + "\n");
    printf("  wrote: %s\\installed.json\n", win(choice.prefix));

    printf("\nDone.\n");
    if (moved.length) {
        printf("\nYour previous install was preserved:\n");
        for (var mi = 0; mi < moved.length; mi++)
            printf("    %s  ->  %s\n", win(moved[mi].from), win(moved[mi].to));
        printf("Remove them at your leisure once you confirm the new install works.\n");
    }
    printf("\nUninstall any time with:  %s\\bin\\rampart-uninstall.cmd\n", win(choice.prefix));

    var pl = payloadList();
    if (pl && pl["release-notes.txt"]) {
        var notes = payloadGet("release-notes.txt");
        var notesStr = (notes && notes.byteLength != null) ? bufferToString(notes) : ("" + notes);
        printf("\n[release notes]\n%s\n", notesStr.replace(/\s+$/, ""));
    }

    if (haveWs) {
        printf("\nA starter web server is at %s\\web_server:\n", win(choice.prefix));
        printf("    cd /d \"%s\\web_server\"\n", win(choice.prefix));
        printf("    rampart web_server_conf.js start\n");
    }

    if (choice.pathScope) {
        printf("\n%s\\bin is on %s PATH.  Open a new console, then try:\n    rampart --version\n",
               win(choice.prefix), choice.pathScope === "machine" ? "this computer's" : "your");
    } else {
        printf("\n%sRun rampart as:\n    \"%s\\bin\\rampart.exe\" --version\nor add %s\\bin to your PATH.\n",
               pathNote ? pathNote + "  " : "Your PATH was not changed.  ",
               win(choice.prefix), win(choice.prefix));
    }
    printf("\n");

    removeBundleDirLater(choice.prefix);
})();
