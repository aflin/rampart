/*
   rampart installer driver
   ========================

   When the rampart-install bundle is invoked with no positional script
   argument, the runtime auto-runs this file as the entry script.  It
   walks the user through installation rustup-style.

   Three install profiles:

     SYSTEM ("/usr/local/rampart")
       Selected when the running user owns /usr/local and /usr/local/bin
       (or is root).  Files land in <prefix>/{bin,modules,...} and a
       symlink farm under /usr/local/bin picks up `rampart` and the
       texis tools.  No shell-rc edits needed because /usr/local/bin is
       already on everyone's PATH.

     USER ("$HOME/.rampart")
       Selected otherwise (and as a fallback when the user picks
       "install to home" from the menu).  Files land in <prefix>/.
       Three sourceable env scripts (env / env.csh / env.fish) are
       written, and every shell rc file the user has gets a guarded
       block that sources the right one.  Modelled on rustup's
       rc-file-modification logic.

     SELF-CONTAINED (--prefix DIR)
       Skips the menu.  Files land in DIR/ and nothing outside it is
       touched: no /usr/local/bin links, no env scripts, no rc edits.
       For applications that bundle their own rampart.

   All profiles drop a rampart-uninstall.sh shim (and the matching
   rampart-uninstall.js smart driver) under <prefix>/bin/ that reverses
   the install on demand.
*/

rampart.globalize(rampart.utils);

/* ============== command-line flags ============== */
/* process.argv = ["<bundle>", "entry_script.js", ...user args] */
var AUTO = false;
var PREFIX = null;   /* --prefix DIR: self-contained install, no links or rc edits */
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
            printf("%s requires a directory\nTry %s --help\n", _arg, process.argv[0]);
            process.exit(1);
        }
        /* relative paths are taken from the current directory */
        if (PREFIX.charAt(0) !== "/")
            PREFIX = getcwd() + "/" + PREFIX.replace(/^(\.\/)+/, "");
        while (PREFIX.length > 1 && PREFIX.charAt(PREFIX.length-1) === "/")
            PREFIX = PREFIX.slice(0, -1);
    }
    else if (_arg === "-h" || _arg === "--help") {
        printf("Usage: %s [options]\n\n", process.argv[0]);
        printf("Options:\n");
        printf("  -a, --auto, --quiet, -q, -y\n");
        printf("        Non-interactive install.  Uses the default prefix\n");
        printf("        (/usr/local/rampart if you own /usr/local, else\n");
        printf("        $HOME/.rampart) and answers yes to every prompt.\n");
        printf("  -p DIR, --prefix DIR, --prefix=DIR\n");
        printf("        Install into DIR (relative paths are taken from the\n");
        printf("        current directory) without the install menu.  Nothing\n");
        printf("        outside DIR is changed: no /usr/local/bin links and no\n");
        printf("        shell rc edits; run DIR/bin/rampart or add DIR/bin to\n");
        printf("        your PATH yourself.  Combine with --auto to skip the\n");
        printf("        final confirmation.\n");
        printf("  -h, --help\n");
        printf("        Show this message.\n");
        process.exit(0);
    } else {
        printf("Unknown option: %s\nTry %s --help\n", _arg, process.argv[0]);
        process.exit(1);
    }
}

/* ============== small helpers ============== */

/* local string trim that tolerates non-strings -- the globalised rampart
   trim() throws on non-string input, which we hit when readLine returns
   `false` (Ctrl-C / EOF / empty enter). */
function _trim(s) {
    if (s == null || s === false) return "";
    return (""+s).replace(/^\s+|\s+$/g, "");
}

function shellOK(cmd) {
    var r;
    try { r = exec.apply(null, [].slice.call(arguments)); }
    catch (e) { return null; }
    if (!r || r.exitStatus !== 0) return null;
    return _trim(r.stdout);
}

function fileExists(path) {
    var st;
    try { st = stat(path); } catch (e) { return false; }
    return !!st;
}

/* Refuse to install into (and later, uninstall from) a path that's a
   system top-level directory.  Returns null on OK, or an error string.
   Defense in depth: even with the rampart-uninstall.sh marker check and
   uninstall.js's isSubpath guard, a hostile or fat-fingered custom
   prefix like "/usr" would propagate through both layers and lead to
   rm -rf on system files.  This block catches it at the source. */
var UNSAFE_PREFIXES = {
    "/": 1,
    "/usr": 1, "/usr/local": 1, "/usr/bin": 1, "/usr/sbin": 1, "/usr/lib": 1,
    "/usr/include": 1, "/usr/share": 1, "/usr/libexec": 1,
    "/etc": 1, "/var": 1, "/bin": 1, "/sbin": 1, "/lib": 1, "/opt": 1,
    "/tmp": 1, "/root": 1, "/dev": 1, "/proc": 1, "/sys": 1, "/boot": 1,
    "/Users": 1, "/home": 1, "/mnt": 1, "/media": 1,
    "/Applications": 1, "/System": 1, "/Library": 1,
    "/private": 1, "/Volumes": 1, "/Network": 1
};
function validatePrefix(prefix) {
    if (typeof prefix !== "string" || prefix === "")
        return "empty prefix";
    if (prefix.charAt(0) !== "/")
        return "prefix must be an absolute path (start with /): " + prefix;
    if (prefix.indexOf("/..") >= 0 || prefix.indexOf("/./") >= 0 ||
        /\/\.$/.test(prefix))
        return "prefix may not contain '.' or '..' segments: " + prefix;
    /* normalize trailing slash for the blacklist check */
    var norm = prefix;
    while (norm.length > 1 && norm.charAt(norm.length-1) === "/")
        norm = norm.slice(0, -1);
    if (UNSAFE_PREFIXES[norm])
        return norm + " is a system directory; refusing to use as a rampart install prefix";
    return null;
}

/* who am I, really -- if running under sudo we want the invoking user
   so the rc-file edits land in the invoking user's home, not root's. */
function homeOf(user) {
    /* Portable: parse /etc/passwd via awk.  getent exists on Linux only;
       macOS's directory service stores accounts in dscl, but admin/local
       users still land in /etc/passwd, so this works for the install-time
       common case across Linux/FreeBSD/macOS. */
    var line = shellOK("awk", "-F:", "$1==\""+user+"\"{print $6;exit}",
                       "/etc/passwd");
    if (line) return line;
    /* Last-ditch fallback so we still return *something* sensible. */
    return "/home/" + user;
}
function effectiveUser() {
    if (process.env.SUDO_USER && process.env.SUDO_USER !== "root")
        return {
            name: process.env.SUDO_USER,
            uid:  parseInt(shellOK("id","-u",process.env.SUDO_USER) || "-1", 10),
            home: homeOf(process.env.SUDO_USER)
        };
    var name = shellOK("whoami") || "unknown";
    return {
        name: name,
        uid:  parseInt(shellOK("id","-u") || "-1", 10),
        home: process.env.HOME || homeOf(name)
    };
}

/* ============== input ============== */

/* Single-keystroke prompt with a one-char default.  Mirrors install-helper.js's
   getresp(): one getchar(); plain enter -> default; anything else -> that key,
   lowercased.  Use this for menu choices and y/n. */
function askKey(def) {
    var ret;
    try { ret = stdin.getchar(1); } catch (e) { ret = null; }
    if (ret === null || ret === undefined || ret === false || ret === "")
    { printf("\n"); process.exit(0); }   /* EOF / Ctrl-C */
    if (ret === "\n") { return def; }
    printf("\n");
    return (""+ret).toLowerCase();
}

/* Full-line prompt for free-text input (paths etc.).  readLine(stdin) returns
   an iterator; .next() returns the line.  Plain enter -> default. */
function askLine(def) {
    var line;
    try { line = readLine(stdin).next(); }
    catch (e) { printf("\n"); process.exit(0); }
    if (line === null || line === undefined || line === false)
    { printf("\n"); process.exit(0); }
    line = _trim(line);
    return line === "" ? (def != null ? def : "") : line;
}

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

/* ============== detect default prefix ============== */

var me = effectiveUser();

/* The actual process euid -- distinct from me.uid when we were invoked
   via `sudo` or from a sudo-spawned root shell.  In that case me is the
   SUDO_USER (whose home / rc files we still want to edit), but the
   *process* is root and can write anywhere. */
var EUID = parseInt(shellOK("id","-u") || "-1", 10);

function canSystemInstall() {
    if (EUID === 0) return true;
    if (me.uid === 0) return true;
    /* Non-root but /usr/local/rampart is writable (e.g. chown'd by a prior
       sudo install): re-install in place; makeSymlinks() skips the links
       if /usr/local/bin isn't writable. */
    if (fileExists(SYSTEM_PREFIX)) return isWritableDir(SYSTEM_PREFIX);
    return isWritableDir("/usr/local")
        && (isWritableDir("/usr/local/bin") || !fileExists("/usr/local/bin"));
}

var SYSTEM_PREFIX = "/usr/local/rampart";
var USER_PREFIX   = me.home + "/.rampart";

/* ============== banner ============== */

function banner(prefix, isSystem) {
    printf(
"\n"+
"Welcome to the rampart installer.\n"+
"\n"+
"Rampart and its modules are licensed under the MIT license, with the\n"+
"exception of rampart-sql and the texis command-line tools (addtable,\n"+
"backref, kdbfchk, metamorph, rex, texislockd, tsql), which are covered\n"+
"by a separate license -- see LICENSE-tsal.txt inside the resulting\n"+
"install.  Other components carry their own licenses; those texts are\n"+
"in the licenses/ directory.\n"+
"\n"+
"This installer will copy rampart, a curated set of modules and a\n"+
"starter web server with the Mini IDE and the documentation into the\n"+
"location below.  The whole install lives in a single directory and\n"+
"can be removed at any time by running rampart-uninstall.sh.\n"+
"\n"+
"  Install location:  %s\n", prefix);

    if (isSystem) {
        printf(
"  PATH:              already covered by /usr/local/bin\n"+
"  /usr/local/bin/    symlinks for: rampart, addtable, backref,\n"+
"                                   kdbfchk, metamorph, rex,\n"+
"                                   texislockd, tsql\n");
    } else if (PREFIX) {
        printf(
"  PATH:              not changed (no shell rc edits); run\n"+
"                     %s/bin/rampart or add %s/bin to PATH\n", prefix, prefix);
    } else {
        printf(
"  PATH:              modified via %s/env\n", prefix);
        printf(
"                     (rc files for every shell you have will be\n"+
"                     edited to source it on login)\n");
    }
    printf(
"\n"+
"Bundled modules: rampart-{crypto,curl,html,lmdb,net,server,sql,\n"+
"                          totext}.so, rampart-{sqlUpdate,url,\n"+
"                          webserver}.js, babel.js, babel-polyfill.js\n"+
"\n"+
"Uninstall any time with %s/bin/rampart-uninstall.sh\n"+
"\n", prefix);
}

/* ============== menu ============== */

function chooseProfile() {
    var sys = canSystemInstall();
    var prefix, isSystem;

    while (true) {
        printf("\nInstall options:\n\n");
        if (sys) {
            printf("  1) Install to %-30s (system, with /usr/local/bin links)\n", SYSTEM_PREFIX);
            printf("  2) Install to %-30s (user, modifies your shell PATH)\n",   USER_PREFIX);
            printf("  3) Install to a custom location\n");
            printf("  4) Cancel installation\n\n");
        } else {
            printf("  1) Install to %-30s (user, modifies your shell PATH)\n",   USER_PREFIX);
            printf("  2) Install to a custom location\n");
            printf("  3) Cancel installation\n\n");
        }
        printf("[1] > ");
        stdout.fflush();
        var choice = askKey("1");

        if (sys) {
            if (choice === "1") { prefix = SYSTEM_PREFIX; isSystem = true;  break; }
            if (choice === "2") { prefix = USER_PREFIX;   isSystem = false; break; }
            if (choice === "3") { return customize(true); }
            if (choice === "4") { printf("Cancelled.\n"); process.exit(0); }
        } else {
            if (choice === "1") { prefix = USER_PREFIX;   isSystem = false; break; }
            if (choice === "2") { return customize(false); }
            if (choice === "3") { printf("Cancelled.\n"); process.exit(0); }
        }
        printf("Please pick one of the listed options.\n");
    }

    return { prefix: prefix, isSystem: isSystem, modifyPath: !isSystem };
}

function customize(sysAvailable) {
    var defaultPrefix = sysAvailable ? SYSTEM_PREFIX : USER_PREFIX;
    var prefix;
    while (true) {
        printf("Install prefix [%s]: ", defaultPrefix);
        stdout.fflush();
        prefix = askLine(defaultPrefix);
        var err = validatePrefix(prefix);
        if (!err) break;
        printf("  %s\n", err);
        printf("  Pick a different path (or Ctrl-C to cancel).\n");
    }

    /* if their custom prefix is under /usr/local, treat as system-style
       install -- they own it and want links.  otherwise user-style. */
    var isSystem = sysAvailable && /^\/usr\/local(\/|$)/.test(prefix);
    if (sysAvailable && !isSystem)
        isSystem = askYN("Treat as a system install (links in /usr/local/bin)?", false);

    var modifyPath;
    if (isSystem) {
        modifyPath = false; /* /usr/local/bin already on PATH */
    } else {
        modifyPath = askYN("Modify your shell rc files to add " + prefix + "/bin to PATH?", true);
    }

    return { prefix: prefix, isSystem: isSystem, modifyPath: modifyPath };
}

/* ============== filesystem dance ============== */

function ensureDir(path) {
    try { mkdir(path, true); } catch (e) {
        printf("ERROR: could not create %s: %s\n", path, e.message);
        process.exit(1);
    }
}

function writeFile(path, content, mode) {
    try {
        fwrite(path, content);
        if (mode != null) chmod(path, mode);
    } catch (e) {
        printf("ERROR: could not write %s: %s\n", path, e.message);
        process.exit(1);
    }
}

/* Write a file with execute bits set atomically, so there's no
   window where bash can find a 0644 version on PATH and refuse it. */
function writeExec(path, content) {
    var tmp = path + ".tmp." + new Date().getTime();
    try {
        fwrite(tmp, content);
        chmod(tmp, "755");
        exec("mv", tmp, path);   /* rename is atomic on the same fs */
    } catch (e) {
        try { exec("rm","-f",tmp); } catch (_) {}
        printf("ERROR: could not write %s: %s\n", path, e.message);
        process.exit(1);
    }
}

/* slice rampart binary out of this bundle and drop at <prefix>/bin/rampart */
function installBareRampart(prefix) {
    var off = payloadOffset();
    var all = readFile(process.installPathExec);
    var bare = all.subarray(0, off);
    ensureDir(prefix + "/bin");
    writeExec(prefix + "/bin/rampart", bare);
    printf("  installed: %s/bin/rampart (%d bytes)\n", prefix, bare.length);
}

/* drop bin/, modules/, lib/ (bundled system libs), licenses/, and the two
   top-level license files */
function extractPayload(prefix) {
    payloadExtract(prefix, ["bin/", "modules/", "lib/", "licenses/",
                            "LICENSE", "LICENSE-tsal.txt"]);
    /* superseded by the top-level files; don't leave stale copies behind */
    ["rampart-license.txt", "rampart-sql-license.txt"].forEach(function (f) {
        try { rampart.utils.rm(prefix + "/licenses/" + f, {force: true}); }
        catch (e) {}
    });
    printf("  installed: %s/{bin,modules,lib,licenses}/*, LICENSE, LICENSE-tsal.txt\n", prefix);
}

/* ============== web_server/ ==============
 * The Mini IDE is a tool we ship, so it is refreshed on every install.
 * The rest is starter scaffolding for the user's own site, with conf files
 * meant to be edited, so it is written once and never overwritten --
 * backupExistingInstall() rotates only bin/ and modules/, so an existing
 * web_server/ is still in place when we get here.
 */
var IDE_PATHS = ["web_server/ide",
                 "web_server/mini-ide-conf.js",
                 "web_server/start-mini-ide.sh"];

function installWebServer(prefix) {
    var pl = payloadList();
    if (!pl || !pl["web_server/web_server_conf.js"]) {
        printf("  WARN: this bundle carries no web_server/ -- skipping\n");
        return false;
    }

    if (!fileExists(prefix + "/web_server")) {
        payloadExtract(prefix, ["web_server/"]);
        printf("  installed: %s/web_server/* (site scaffolding + Mini IDE)\n", prefix);
        return true;
    }

    payloadExtract(prefix, IDE_PATHS);
    printf("  refreshed: %s/web_server/ide/* (+ mini-ide-conf.js, start-mini-ide.sh)\n",
           prefix);
    printf("             kept your existing %s/web_server site files\n", prefix);

    /* We just replaced ide/docs/html with this release's docs, but
       build_docs() in start-mini-ide.sh skips its work while
       ide/html/docs/index.html exists -- so drop the two trees it
       generates and the next start rebuilds them from the new source. */
    var gen = [prefix + "/web_server/ide/html/docs",
               prefix + "/web_server/ide/data/docs"];
    var dropped = 0;
    for (var g = 0; g < gen.length; g++) {
        if (!fileExists(gen[g])) continue;
        try { rampart.utils.rm(gen[g], {recursive: true, force: true}); dropped++; }
        catch (e) {
            printf("  WARN: could not remove %s: %s\n", gen[g], e.message);
            printf("        The IDE will keep serving the previous docs until\n");
            printf("        you remove it and restart start-mini-ide.sh.\n");
        }
    }
    if (dropped)
        printf("             dropped the built docs; the next start-mini-ide.sh rebuilds them\n");
    return true;
}

/* ============== env files ============== */

function writeEnvFiles(prefix) {
    var posix =
"#!/bin/sh\n"+
"# rampart shell setup\n"+
"case \":${PATH}:\" in\n"+
"    *:\""+prefix+"/bin\":*)\n"+
"        ;;\n"+
"    *)\n"+
"        export PATH=\""+prefix+"/bin:$PATH\"\n"+
"        ;;\n"+
"esac\n";

    var csh =
"# rampart shell setup\n"+
"if (\"$path\" !~ *"+prefix+"/bin*) then\n"+
"    set path = ( "+prefix+"/bin $path )\n"+
"endif\n";

    var fish =
"# rampart shell setup\n"+
"if not contains "+prefix+"/bin $PATH\n"+
"    set -gx PATH "+prefix+"/bin $PATH\n"+
"end\n";

    writeFile(prefix + "/env",       posix, "644");
    writeFile(prefix + "/env.csh",   csh,   "644");
    writeFile(prefix + "/env.fish",  fish,  "644");
    printf("  wrote env: %s/env (+ .csh, .fish)\n", prefix);
}

/* ============== rc-file editing (rustup-style) ============== */

var RC_BEGIN = "# >>> rampart installer >>>";
var RC_END   = "# <<< rampart installer <<<";

function rcBlock(prefix, kind) {
    if (kind === "csh")  return RC_BEGIN + "\nsource \"" + prefix + "/env.csh\"\n"  + RC_END + "\n";
    if (kind === "fish") return RC_BEGIN + "\nsource \"" + prefix + "/env.fish\"\n" + RC_END + "\n";
    return                      RC_BEGIN + "\n. \""     + prefix + "/env\"\n"      + RC_END + "\n";
}

function rcFiles(homedir) {
    /* shells -> rc files; mirror rustup's discovery list */
    return [
        { kind: "posix", path: homedir + "/.profile" },
        { kind: "posix", path: homedir + "/.bashrc" },
        { kind: "posix", path: homedir + "/.bash_profile" },
        { kind: "posix", path: homedir + "/.bash_login" },
        { kind: "posix", path: homedir + "/.zshenv" },
        { kind: "posix", path: homedir + "/.zshrc" },     /* zsh interactive */
        { kind: "posix", path: homedir + "/.zprofile" },
        { kind: "csh",   path: homedir + "/.cshrc" },
        { kind: "csh",   path: homedir + "/.tcshrc" },
        { kind: "fish",  path: homedir + "/.config/fish/conf.d/rampart.fish" }
    ];
}

function modifyRcFiles(prefix, homedir) {
    var touched = [];
    var files = rcFiles(homedir);

    /* macOS convention: bash login shells read .bash_profile.  rustup
       creates one if it doesn't exist so the env source actually fires. */
    var isMac = /Darwin/i.test(shellOK("uname") || "");

    for (var i = 0; i < files.length; i++) {
        var f = files[i];
        var content = "";
        var existed = fileExists(f.path);

        if (!existed) {
            /* only auto-create the macOS .bash_profile or the fish
               conf.d/rampart.fish.  Everything else: skip silently. */
            if (f.kind === "fish") {
                ensureDir(homedir + "/.config/fish/conf.d");
            } else if (isMac && f.path === homedir + "/.bash_profile") {
                content = "# .bash_profile\n[ -f ~/.bashrc ] && . ~/.bashrc\n";
            } else {
                continue;
            }
        } else {
            try { content = readFile(f.path, true); }
            catch (e) { printf("  WARN: could not read %s: %s\n", f.path, e.message); continue; }
        }

        var blockRe = /# >>> rampart installer >>>[\s\S]*?# <<< rampart installer <<<\n?/;
        var newBlock = rcBlock(prefix, f.kind);
        var newContent;

        if (blockRe.test(content)) {
            newContent = content.replace(blockRe, newBlock);
        } else {
            if (content.length && content.charAt(content.length-1) !== "\n") content += "\n";
            newContent = content + "\n" + newBlock;
        }

        try { fwrite(f.path, newContent); touched.push(f.path); }
        catch (e) { printf("  WARN: could not update %s: %s\n", f.path, e.message); }
    }

    /* chown back to invoking user if we ran via sudo.  `chown user:` (trailing
       colon, no group name) tells BSD/GNU chown to use the user's primary
       group from /etc/passwd -- portable across Linux (where the personal
       per-user group convention makes "name:name" work too) and macOS/BSD
       (where regular accounts use the shared `staff` group and no per-user
       group exists). */
    if (me.name && process.env.SUDO_USER) {
        try { for (var j = 0; j < touched.length; j++) exec("chown", me.name+":", touched[j]); } catch(e) {}
    }

    return touched;
}

/* ============== symlinks (system install) ============== */

var BIN_NAMES = ["rampart","addtable","backref","kdbfchk","metamorph",
                 "rex","texislockd","tsql","rampart-uninstall.sh"];

function makeSymlinks(prefix) {
    /* mkdir directly: ensureDir() exits rather than throws.  A writable
       prefix doesn't imply a writable /usr/local, so skip cleanly. */
    if (!fileExists("/usr/local/bin")) {
        try { mkdir("/usr/local/bin", true); }
        catch (e) {
            printf("  cannot create /usr/local/bin (%s); skipping symlink step.\n",
                   e.message);
            return [];
        }
    }
    if (!isWritableDir("/usr/local/bin")) {
        printf("  /usr/local/bin is not writable; skipping symlink step.\n");
        printf("  (sudo re-install if you want /usr/local/bin/rampart shims.)\n");
        return [];
    }
    var made = [];
    for (var i = 0; i < BIN_NAMES.length; i++) {
        var name = BIN_NAMES[i];
        var src  = prefix + "/bin/" + name;
        var dst  = "/usr/local/bin/" + name;
        try { exec("rm","-f",dst); } catch(e) {}
        try { exec("ln","-s",src,dst); made.push(dst); }
        catch (e) { printf("  WARN: ln -s %s -> %s failed: %s\n", src, dst, e.message); }
    }
    printf("  linked %d binaries under /usr/local/bin/\n", made.length);
    return made;
}

/* ============== installed.json manifest ============== */

/* The component manifest this bundle was built with (bin/manifest.json
   once installed), or null for a bundle made without one. */
var _bundleManifest;
function bundleManifest() {
    if (_bundleManifest !== undefined) return _bundleManifest;
    _bundleManifest = null;
    var pl = payloadList();
    if (pl && pl["manifest.json"]) {
        try { _bundleManifest = JSON.parse(rampart.utils.bufferToString(payloadGet("manifest.json"))); }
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

function buildManifest(prefix, isSystem, rcFilesTouched, symlinksMade, haveWs) {
    /* Schema v2: every file is stored by its ABSOLUTE path -- the
       uninstaller iterates `files` and rm's each entry, with no
       prefix-derivation, no walking, no guessing.  A trailing slash on
       an entry signals "this is a directory; rm -rf it as a whole"
       (used for modules/python -- thousands of files we don't track
       individually).  See uninstall.js for the matching iteration. */

    /* Hard guard: refuse to build a manifest whose recorded prefix is a
       system directory.  Even though chooseProfile() and customize()
       already validate, a future caller path could miss the check;
       getting it wrong here is unsafe so we re-check unconditionally. */
    var err = validatePrefix(prefix);
    if (err) {
        printf("FATAL: %s\n", err);
        process.exit(1);
    }

    var coreFiles = [prefix + "/bin/rampart"];

    /* every bin extra + every module we extracted from the payload */
    var pl = payloadList();
    for (var name in pl) {
        if (name.charAt(name.length-1) === "/") continue;  /* dir markers */
        if (name === "entry_script.js" || name === "uninstall.js" ||
            name === "manifest.json") continue;
        /* web_server/ is handled below -- not file-by-file */
        if (name.indexOf("web_server/") === 0) continue;
        coreFiles.push(prefix + "/" + name);
    }

    /* We own the Mini IDE, since we refresh it on every install.  The
       scaffolding beside it is deliberately NOT recorded: by the time
       anyone uninstalls, html/ and apps/ may be their web site.  It lands
       in the "weren't installed by us" report, which asks before removing. */
    if (haveWs) {
        coreFiles.push(prefix + "/web_server/ide/");   /* trailing / = rm -rf */
        coreFiles.push(prefix + "/web_server/mini-ide-conf.js");
        coreFiles.push(prefix + "/web_server/start-mini-ide.sh");
    }

    /* generated metadata */
    coreFiles.push(prefix + "/installed.json");
    coreFiles.push(prefix + "/bin/rampart-uninstall.sh");
    coreFiles.push(prefix + "/bin/rampart-uninstall.js");
    coreFiles.push(prefix + "/bin/rampart-install.js");
    coreFiles.push(prefix + "/bin/packages.js");
    if (bundleManifest()) coreFiles.push(prefix + "/bin/manifest.json");

    /* env files only for user installs */
    if (!isSystem) {
        coreFiles.push(prefix + "/env");
        coreFiles.push(prefix + "/env.csh");
        coreFiles.push(prefix + "/env.fish");
    }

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
        profile:         PREFIX ? "prefix" : isSystem ? "system" : "user",
        packages: {
            "core": {
                installed_by: "installer",
                installed_at: nowIso,
                version:      rampart.version,
                files:        coreFiles
            }
        },
        rc_files: rcFilesTouched.slice(),
        symlinks: symlinksMade.slice()
    };
}

function writeManifest(prefix, manifest) {
    var json = JSON.stringify(manifest, null, 2) + "\n";
    writeFile(prefix + "/installed.json", json, "644");
    printf("  wrote: %s/installed.json\n", prefix);
}

/* ============== rampart-uninstall.{sh,js} =========
 * rampart-uninstall.js (smart cleanup driver) is shipped in the bundle
 * and just copied to <prefix>/bin/.  rampart-uninstall.sh is a tiny
 * shim that execs rampart on the driver, falling back to an interactive
 * rm -rf if rampart is missing.
 */

function writeUninstallScripts(prefix) {
    /* uninstall.{sh,js} and rampart-install.js all land under
       <prefix>/bin/ so the shim is on PATH (via the env-file edits for
       user installs, or via the /usr/local/bin symlink for system
       installs).  rampart-install.js is invoked by the rampart binary
       when its --install flag is used; shipping it as a separate JS
       file lets us update the install logic without rebuilding the
       binary.  packages.js is the manifest read by both. */
    fwrite(prefix + "/bin/rampart-uninstall.js", payloadGet("uninstall.js"));
    chmod(prefix + "/bin/rampart-uninstall.js", "644");
    fwrite(prefix + "/bin/rampart-install.js",   payloadGet("rampart-install.js"));
    chmod(prefix + "/bin/rampart-install.js",    "644");
    fwrite(prefix + "/bin/packages.js",          payloadGet("packages.js"));
    chmod(prefix + "/bin/packages.js",           "644");
    if (bundleManifest()) {
        fwrite(prefix + "/bin/manifest.json",    payloadGet("manifest.json"));
        chmod(prefix + "/bin/manifest.json",     "644");
    }

    /* Single-quote the prefix for embedding in /bin/sh.  Single-quoted
       strings can't contain a single quote, so split-and-rejoin any
       embedded ones with the '"'"' idiom. */
    var prefixSh = "'" + prefix.replace(/'/g, "'\"'\"'") + "'";

    var sh =
"#!/bin/sh\n"+
"# rampart uninstall shim.  The prefix is BAKED IN at install time --\n"+
"# do NOT try to derive it from $0 / readlink.  Earlier versions used\n"+
"# `readlink -f`, which doesn't exist on macOS BSD readlink; the\n"+
"# fallback to \"$0\" then resolved the wrong directory when this shim\n"+
"# was invoked through a /usr/local/bin symlink, and the fallback\n"+
"# branch would offer to rm -rf /usr/local.  Never again.\n"+
"PREFIX=" + prefixSh + "\n"+
"BIN=\"$PREFIX/bin\"\n"+
"\n"+
"if [ -x \"$BIN/rampart\" ] && [ -f \"$BIN/rampart-uninstall.js\" ]; then\n"+
"    exec \"$BIN/rampart\" \"$BIN/rampart-uninstall.js\"\n"+
"fi\n"+
"\n"+
"# Fallback: rampart binary or rampart-uninstall.js missing.  Even with\n"+
"# the prefix baked in correctly, refuse to delete anything that\n"+
"# doesn't look like a rampart install.  Belt and suspenders.\n"+
"if [ ! -d \"$PREFIX\" ]; then\n"+
"    echo \"$PREFIX no longer exists.\"\n"+
"    exit 0\n"+
"fi\n"+
"if [ ! -f \"$PREFIX/installed.json\" ] \\\n"+
"   && [ ! -f \"$PREFIX/bin/rampart-uninstall.sh\" ]; then\n"+
"    echo \"$PREFIX exists but does not look like a rampart install:\" >&2\n"+
"    echo \"    no installed.json, no bin/rampart-uninstall.sh.\" >&2\n"+
"    echo \"Refusing to rm.  Inspect the directory and delete manually\" >&2\n"+
"    echo \"if you really mean to.\" >&2\n"+
"    exit 1\n"+
"fi\n"+
"printf 'rampart appears damaged at %s.\\nRemove the entire directory? [y/N] ' \"$PREFIX\"\n"+
"read ans\n"+
"case \"$ans\" in\n"+
"    [yY]*) rm -rf \"$PREFIX\" && echo \"Removed $PREFIX.\" ;;\n"+
"    *)     echo \"Cancelled.\" ;;\n"+
"esac\n";

    writeExec(prefix + "/bin/rampart-uninstall.sh", sh);
    printf("  wrote: %s/bin/rampart-uninstall.{sh,js}\n", prefix);
}

/* ============== back up an existing install ==============
 * Don't rm -rf the prefix -- a user may keep their own data alongside
 * (databases, custom configs, scratch dirs).  Only the directories the
 * installer owns -- bin/ and modules/ -- get rotated out with a date
 * suffix.  Returns the list of {from,to} renames so the post-install
 * summary can report them.  Upgrade-in-place semantics come later.
 */
function dateStamp() {
    var d = new Date();
    function p(n) { return (n < 10 ? "0" : "") + n; }
    return d.getFullYear() + "-" + p(d.getMonth()+1) + "-" + p(d.getDate()) +
           "_" + p(d.getHours()) + p(d.getMinutes()) + p(d.getSeconds());
}

function backupExistingInstall(prefix) {
    var moved = [];
    if (!fileExists(prefix)) return moved;

    var subdirs = ["bin", "modules"];
    var stamp = dateStamp();
    for (var i = 0; i < subdirs.length; i++) {
        var src = prefix + "/" + subdirs[i];
        if (!fileExists(src)) continue;
        var dst = prefix + "/" + subdirs[i] + "." + stamp;
        try { exec("mv", src, dst); }
        catch (e) {
            printf("ERROR: could not rename %s -> %s: %s\n", src, dst, e.message);
            process.exit(1);
        }
        moved.push({ from: src, to: dst });
    }
    return moved;
}

/* ============== root check ============== */

/* stat().writable is access(W_OK), so group bits, ACLs and read-only
   mounts all count -- not just ownership. */
function isWritableDir(path) {
    var st = stat(path);
    return !!(st && st.isDirectory && st.writable);
}

/* Existing paths under prefix that this install would write and can't.
   bin/ and modules/ are renamed aside first, which needs only prefix. */
function installBlockers(prefix) {
    var pl = payloadList() || {};
    var want = {};
    function add(rel) {
        rel = rel.replace(/\/+$/, "");
        while (rel && !want[rel]) {
            want[rel] = 1;
            rel = rel.replace(/\/?[^\/]*$/, "");
        }
    }
    var ws = fileExists(prefix + "/web_server");
    for (var name in pl) {
        if (/^(lib|licenses)\//.test(name)) { add(name); continue; }
        if (!ws) continue;
        for (var i = 0; i < IDE_PATHS.length; i++)
            if (name === IDE_PATHS[i] || name.indexOf(IDE_PATHS[i] + "/") === 0)
                add(name);
    }
    ["env", "env.csh", "env.fish", "installed.json",
     "LICENSE", "LICENSE-tsal.txt"].forEach(add);

    var bad = [];
    for (var rel in want) {
        var st = stat(prefix + "/" + rel);
        if (st && !st.writable) bad.push(prefix + "/" + rel);
    }
    return bad.sort();
}

function ensurePermsForPrefix(prefix) {
    /* Root can write anywhere.  Test the process EUID, not me.uid, which
       is SUDO_USER under sudo. */
    if (EUID === 0) return;

    var st = stat(prefix), hint = "Run the installer with sudo, or choose a different location.";
    if (!st) {
        try { mkdir(prefix, true); } catch (e) {
            printf("ERROR: cannot create %s: %s\n%s\n", prefix,
                   e.message.replace(/^.*: /, ""), hint);
            process.exit(1);
        }
        return;
    }
    if (!st.isDirectory) {
        printf("ERROR: %s exists and is not a directory.\n", prefix);
        process.exit(1);
    }
    if (!st.writable) {
        printf("ERROR: %s is not writable by %s.\n%s\n", prefix, me.name, hint);
        process.exit(1);
    }
    var bad = installBlockers(prefix);
    if (bad.length) {
        printf("ERROR: %s is writable, but these files in it are not:\n", prefix);
        for (var i = 0; i < bad.length && i < 10; i++) printf("    %s\n", bad[i]);
        if (bad.length > 10) printf("    ... and %d more\n", bad.length - 10);
        printf("%s\nOr take ownership with:  sudo chown -R %s %s\n", hint, me.name, prefix);
        process.exit(1);
    }
}

/* ============== main ============== */

(function main() {
    var choice;
    if (PREFIX) {
        var perr = validatePrefix(PREFIX);
        if (perr) {
            printf("ERROR: %s\n", perr);
            process.exit(1);
        }
        banner(PREFIX, false);
        choice = { prefix: PREFIX, isSystem: false, modifyPath: false };
        printf("\nInstall --> %s (self-contained, --prefix)\n", choice.prefix);
    } else if (AUTO) {
        var isSystem = canSystemInstall();
        banner(isSystem ? SYSTEM_PREFIX : USER_PREFIX, isSystem);
        choice = {
            prefix:      isSystem ? SYSTEM_PREFIX : USER_PREFIX,
            isSystem:    isSystem,
            modifyPath:  !isSystem    /* system install gets /usr/local/bin links instead */
        };
        printf("\nAuto install --> %s (%s profile)\n",
               choice.prefix, choice.isSystem ? "system" : "user");
    } else {
        var sys = canSystemInstall();
        banner(sys ? SYSTEM_PREFIX : USER_PREFIX, sys);
        choice = chooseProfile();
    }

    printf("\nReady to install with:\n");
    printf("  prefix:        %s\n", choice.prefix);
    printf("  system links:  %s\n", choice.isSystem ? "yes (/usr/local/bin)" : "no");
    printf("  modify PATH:   %s\n", choice.modifyPath ? "yes (rc-file edits)" : "no");
    if (!AUTO && !askYN("\nProceed?", true)) {
        printf("Cancelled.\n");
        process.exit(0);
    }

    /* after "Proceed?", since a missing prefix is checked by creating it */
    ensurePermsForPrefix(choice.prefix);
    var moved = backupExistingInstall(choice.prefix);
    ensureDir(choice.prefix);

    printf("\nInstalling...\n");
    installBareRampart(choice.prefix);
    extractPayload(choice.prefix);
    var haveWs = installWebServer(choice.prefix);

    var rcTouched = [];
    var linksMade = [];

    if (choice.modifyPath) {
        writeEnvFiles(choice.prefix);
        rcTouched = modifyRcFiles(choice.prefix, me.home);
        printf("  touched rc files:\n");
        for (var i = 0; i < rcTouched.length; i++)
            printf("    %s\n", rcTouched[i]);
    }

    if (choice.isSystem)
        linksMade = makeSymlinks(choice.prefix);

    writeUninstallScripts(choice.prefix);
    writeManifest(choice.prefix, buildManifest(choice.prefix, choice.isSystem,
                                               rcTouched, linksMade, haveWs));

    /* If we ran under sudo, the install tree is currently owned by root.
       That makes routine maintenance (re-install over the top, edits
       under prefix/etc/, log rotation, etc.) require sudo forever after.
       Chown the whole install tree to the invoking user so they own
       what they just installed.  Trailing `:` keeps this portable
       across Linux (per-user group convention) and macOS/BSD (shared
       primary group). */
    if (EUID === 0 && me.name && process.env.SUDO_USER) {
        try {
            exec("chown", "-R", me.name + ":", choice.prefix);
            printf("  chown -R %s: %s\n", me.name, choice.prefix);
        } catch (e) {
            printf("  WARN: could not chown %s to %s: %s\n",
                   choice.prefix, me.name, e.message);
        }
    }

    printf("\nDone.\n");
    if (moved.length) {
        printf("\nYour previous install was preserved:\n");
        for (var mi = 0; mi < moved.length; mi++)
            printf("    %s  ->  %s\n", moved[mi].from, moved[mi].to);
        printf("Remove them at your leisure once you confirm the new install works.\n");
    }
    printf("\nUninstall any time with:  %s/bin/rampart-uninstall.sh\n", choice.prefix);

    /* The next two blocks (release notes + PATH hint) come AFTER the
       install.sh wrapper's "[install] Installer bundle is still at ..."
       line in the curl-pipe flow.  install.sh sets RAMPART_PIPE_INSTALL=1
       and reads /tmp/rampart-post-install.txt after the bundle exits.
       For direct-bundle invocations there is no install.sh; we print
       inline instead. */
    var postLines = [];

    /* release notes (optional) */
    var pl = payloadList();
    if (pl && pl["release-notes.txt"]) {
        var notes = payloadGet("release-notes.txt");
        var notesStr = (notes && notes.byteLength != null)
                       ? rampart.utils.bufferToString(notes)
                       : (""+notes);
        postLines.push("");
        postLines.push("[release notes]");
        postLines.push(notesStr.replace(/\n+$/, ""));
    }

    /* the web server and Mini IDE, now that they ship with every install */
    if (haveWs) {
        postLines.push("");
        postLines.push("A starter web server is at " + choice.prefix + "/web_server:");
        postLines.push("    cd " + choice.prefix + "/web_server");
        postLines.push("    ./start-mini-ide.sh          # editor, docs and terminal in a browser");
        postLines.push("    rampart web_server_conf.js start   # the plain site, no IDE");
        postLines.push("The first IDE start asks for a password and builds the searchable");
        postLines.push("documentation, which it then serves at /ide/docs/.");
    }

    /* PATH hint (user install), system-install hint, or --prefix hint */
    if (PREFIX) {
        postLines.push("");
        postLines.push("Your PATH was not changed.  Run rampart as:");
        postLines.push("    " + choice.prefix + "/bin/rampart --version");
        postLines.push("or add " + choice.prefix + "/bin to your PATH.");
    } else if (choice.modifyPath) {
        postLines.push("");
        postLines.push("To pick up the new PATH in this shell without logging out:");
        postLines.push("    . " + choice.prefix + "/env");
        postLines.push("Or just open a new shell.");
    } else if (choice.isSystem) {
        postLines.push("");
        postLines.push("rampart and its texis tools are linked from /usr/local/bin -- they");
        postLines.push("should be on your PATH already.  Try:  rampart --version");
    }

    if (postLines.length) {
        var postText = postLines.join("\n") + "\n";
        if (process.env.RAMPART_PIPE_INSTALL) {
            try { fwrite("/tmp/rampart-post-install.txt", postText); }
            catch (e) { /* fall back to inline print */
                printf("%s", postText);
            }
        } else {
            printf("%s", postText);
        }
    }
    printf("\n");
})();
