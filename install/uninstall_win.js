/*
   rampart uninstall driver, native Windows
   ========================================

   The counterpart of uninstall.js; installed as
   <prefix>\bin\rampart-uninstall.js.  Reads <prefix>\installed.json and
   removes what the installer and `rampart --install' put there, and takes
   <prefix>\bin out of PATH if the installer added it.  Files it does not
   know are kept; it offers to remove those too at the end.

   Run it through the shim, which starts it from copies in %TEMP% -- a
   rampart.exe cannot delete itself while it runs:

       <prefix>\bin\rampart-uninstall.cmd [-y]

   The shim passes the install folder as the first argument.  -y answers
   yes to "Proceed?" (and no to removing files that are not ours).
*/

rampart.globalize(rampart.utils);

/* ---------- helpers ---------- */

function fwd(p) { return ("" + p).replace(/\\/g, "/"); }
function win(p) { return ("" + p).replace(/\//g, "\\"); }
function isAbs(p) { return /^[A-Za-z]:\//.test(p); }
function stripSlash(p) {
    while (p.length > 3 && p.charAt(p.length - 1) === "/") p = p.slice(0, -1);
    return p;
}
function _trim(s) {
    if (s == null || s === false) return "";
    return ("" + s).replace(/^\s+|\s+$/g, "");
}
function fileExists(p) { try { return !!stat(p); } catch (e) { return false; } }

function askKey(def) {
    var line;
    try { line = readLine(stdin).next(); } catch (e) { line = null; }
    if (line === null || line === undefined || line === false) { printf("\n"); process.exit(0); }
    line = _trim(line);
    return (line === "" ? def : line).charAt(0).toLowerCase();
}

/* file names compare without regard to case on Windows */
function isSubpath(p, parent) {
    p = stripSlash(fwd(p)).toLowerCase();
    parent = stripSlash(fwd(parent)).toLowerCase();
    if (p.indexOf("/..") >= 0) return false;
    return p.length > parent.length && p.indexOf(parent + "/") === 0;
}

/* The same test entry_script_win.js applies before it installs: never act
   on a prefix that is a drive's root or a system or profile folder, whatever
   a manifest says. */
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
    if (typeof prefix !== "string" || prefix === "") return "no folder recorded";
    if (!isAbs(prefix)) return "not a full path with a drive letter: " + win(prefix);
    if (prefix.indexOf("/..") >= 0 || prefix.indexOf("/./") >= 0 || /\/\.$/.test(prefix))
        return "the folder contains '.' or '..' parts: " + win(prefix);
    var norm = stripSlash(prefix);
    if (/^[A-Za-z]:\/?$/.test(norm)) return win(norm) + " is the root of a drive";
    if (unsafeDirs()[norm.toLowerCase()]) return win(norm) + " is a system or profile folder";
    return null;
}

/* ---------- arguments, manifest ---------- */

var YES = false, prefix = null;
for (var ai = 2; ai < process.argv.length; ai++) {
    var a = process.argv[ai];
    if (a === "-y" || a === "--yes") YES = true;
    else if (a.charAt(0) === "-") { printf("Unknown option: %s\n", a); process.exit(1); }
    else if (prefix === null) prefix = stripSlash(fwd(a));
}
/* run directly from <prefix>\bin: the folder above the script's */
if (prefix === null) prefix = fwd(process.scriptPath).replace(/\/bin\/?$/, "");

var manifestPath = prefix + "/installed.json";
if (!fileExists(manifestPath)) {
    printf("ERROR: %s not found.\n", win(manifestPath));
    printf("       %s does not look like a rampart install; nothing was removed.\n", win(prefix));
    process.exit(1);
}
var manifest;
try { manifest = JSON.parse(readFile(manifestPath, {returnString: true})); }
catch (e) { printf("ERROR: could not read %s: %s\n", win(manifestPath), e.message); process.exit(1); }

/* the manifest must describe the folder it is in */
if (manifest.prefix && stripSlash(fwd(manifest.prefix)).toLowerCase() !== prefix.toLowerCase()) {
    printf("ABORT: %s records the folder %s,\n       not the one it is in.  Nothing was removed.\n",
           win(manifestPath), win(manifest.prefix));
    process.exit(1);
}
var prefixErr = validatePrefix(prefix);
if (prefixErr) {
    printf("ABORT: %s.\n       Nothing was removed.\n", prefixErr);
    process.exit(1);
}

printf("\nThis will uninstall rampart from %s\n", win(prefix));
if (manifest.installed_at)
    printf("(installed %s, profile %s)\n", manifest.installed_at, manifest.profile || "unknown");
if (!YES) {
    printf("Proceed? [y/N] ");
    stdout.fflush();
    if (askKey("n") !== "y") { printf("Cancelled.\n"); process.exit(0); }
}
printf("\n");

/* ---------- 1) PATH ---------- */

if (manifest.path_scope === "machine" || manifest.path_scope === "user") {
    var ps1 = prefix + "/bin/rampart-path.ps1";
    var r = null, why = "";
    if (fileExists(ps1)) {
        try {
            r = exec("powershell", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
                     "-File", win(ps1), "-Dir", win(prefix + "/bin"),
                     "-Scope", manifest.path_scope === "machine" ? "Machine" : "User", "-Remove");
        } catch (e) { why = e.message; }
    } else why = "bin\\rampart-path.ps1 is missing";
    if (r && r.exitStatus === 0) printf("PATH: %s\n", _trim(r.stdout));
    else {
        printf("WARN: could not take %s\\bin out of %s PATH%s\n", win(prefix),
               manifest.path_scope === "machine" ? "this computer's" : "your",
               (r ? ": " + _trim((r.stderr || "") + " " + (r.stdout || "")) : why ? ": " + why : ""));
        if (manifest.path_scope === "machine")
            printf("      (that needs a prompt opened with \"Run as administrator\")\n");
        printf("      Remove the entry yourself: Settings, \"Edit the system environment variables\".\n");
    }
}

/* ---------- 2) the files the manifest lists ----------
 * Entries are full paths; a trailing "/" marks a folder removed as a whole
 * (the embedded Python tree, the Mini IDE).  Nothing outside the prefix is
 * touched, whatever the manifest says.
 */
/* What a second run needs goes last, and only when the rest went: the
   manifest, the shim and its script, the PATH script and rampart.exe. */
var SCAFFOLD = ["installed.json", "bin/rampart-uninstall.cmd", "bin/rampart-uninstall.js",
                "bin/rampart-path.ps1", "bin/rampart.exe"];
var scaffoldSet = {};
SCAFFOLD.forEach(function (s) { scaffoldSet[(prefix + "/" + s).toLowerCase()] = 1; });

var owned = {}, ownedDirs = {};
var packages = manifest.packages || {};
for (var pkg in packages) {
    (packages[pkg].files || []).forEach(function (entry) {
        /* rampart --install before 0.8 recorded tar listings with a CR on
           each line; one ending "/\r" was a folder entry, never meant to be
           recorded (a trailing "/" here means "remove the whole folder") */
        if (/\/\r$/.test(entry)) return;
        entry = fwd(entry.replace(/\r$/, ""));
        var abs = isAbs(entry) ? entry : prefix + "/" + entry;
        if (abs.charAt(abs.length - 1) === "/") ownedDirs[stripSlash(abs)] = true;
        else if (!scaffoldSet[abs.toLowerCase()]) owned[abs] = true;
    });
}

var removed = 0, missing = 0, refused = 0, failed = [];
function rmOne(p, isDir) {
    if (!isSubpath(p, prefix)) {
        printf("  WARN: not removing %s (outside %s)\n", win(p), win(prefix));
        refused++;
        return;
    }
    if (!fileExists(p)) { missing++; return; }
    try {
        if (isDir) rm(p, {recursive: true, force: true}); else rm(p);
        removed++;
    } catch (e) { failed.push({ path: p, why: e.message.replace(/^.*: /, "") }); }
}
for (var f in owned) rmOne(f, false);
for (var d in ownedDirs) rmOne(d, true);

/* what the installer leaves behind on a re-install: bin.<date>, modules.<date> */
var stale = [];
try {
    readdir(prefix).forEach(function (n) {
        if (/^(bin|modules)\.\d{4}-\d\d-\d\d_\d{6}$/.test(n)) stale.push(prefix + "/" + n);
    });
} catch (e) {}
stale.forEach(function (s) { rmOne(s, true); });

printf("Removed %d item(s)%s%s.\n", removed,
       missing ? " (" + missing + " already gone)" : "",
       refused ? ", " + refused + " refused (outside the install folder)" : "");

/* ---------- 3) empty folders, bottom up ---------- */

function pruneEmpty(dir) {
    var names;
    try { names = readdir(dir).filter(function (n) { return n !== "." && n !== ".."; }); }
    catch (e) { return false; }
    var left = 0;
    names.forEach(function (n) {
        var full = dir + "/" + n, st = null;
        try { st = lstat(full); } catch (e) {}
        if (st && st.isDirectory && !st.isSymbolicLink) { if (!pruneEmpty(full)) left++; }
        else left++;
    });
    if (left) return false;
    try { rmdir(dir); } catch (e) { return false; }
    return true;
}
pruneEmpty(prefix);

if (failed.length) {
    printf("\nCould NOT remove %d item(s):\n", failed.length);
    failed.slice(0, 15).forEach(function (x) { printf("    %s  (%s)\n", win(x.path), x.why); });
    if (failed.length > 15) printf("    ... and %d more\n", failed.length - 15);
    printf("A file in use cannot be removed: close any running rampart.exe, and\n");
    printf("texislockd.exe, which stays for a minute after its last use.  A folder\n");
    printf("under Program Files needs a prompt opened with \"Run as administrator\".\n");
    printf("Then run rampart-uninstall.cmd again.\n");
    process.exit(1);
}

SCAFFOLD.forEach(function (s) { rmOne(prefix + "/" + s, false); });
if (failed.length) {
    printf("\nCould not remove:\n");
    failed.forEach(function (x) { printf("    %s  (%s)\n", win(x.path), x.why); });
    process.exit(1);
}
/* (after the scaffold, so that bin can go) */
var gone = pruneEmpty(prefix);

/* ---------- 4) what is left is not ours ---------- */

if (gone || !fileExists(prefix)) {
    printf("\n%s is removed.\n", win(prefix));
    process.exit(0);
}

function walk(dir, out) {
    var names;
    try { names = readdir(dir).filter(function (n) { return n !== "." && n !== ".."; }); }
    catch (e) { return; }
    names.forEach(function (n) {
        var full = dir + "/" + n, st = null;
        try { st = lstat(full); } catch (e) {}
        if (st && st.isDirectory && !st.isSymbolicLink) walk(full, out);
        else out.push(full);
    });
}
var leftover = [];
walk(prefix, leftover);

printf("\n%d file(s) in %s were not installed by rampart and were kept:\n",
       leftover.length, win(prefix));
leftover.slice(0, 20).forEach(function (p) { printf("    %s\n", win(p)); });
if (leftover.length > 20) printf("    ... and %d more\n", leftover.length - 20);

if (YES) {
    printf("\nThey are still there, as -y does not remove what is not ours.\n");
    process.exit(0);
}
printf("\nRemove them too, and the whole folder %s? [y/N] ", win(prefix));
stdout.fflush();
if (askKey("n") !== "y") {
    printf("Kept.\n");
    process.exit(0);
}
try { rm(prefix, {recursive: true, force: true}); }
catch (e) {
    printf("Could not remove all of %s: %s\n", win(prefix), e.message);
    process.exit(1);
}
printf("%s is removed.\n", win(prefix));
