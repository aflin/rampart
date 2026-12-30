/*
 * install/rampart-install-pkg.js  --  prototype of `rampart --install`.
 *
 * Eventually this logic moves into the rampart binary itself (gated on
 * rampart.buildPlatform carrying an official NAME;... prefix).  For now
 * it runs as a standalone JS so we can simulate the install lifecycle
 * against locally-produced package artifacts.
 *
 * Usage:
 *   rampart rampart-install-pkg.js <pkg> [<pkg> ...] \
 *           [--prefix <prefix>] \
 *           [--from <local-pkg-dir-or-URL>] \
 *           [--force]
 *
 *   <pkg>     one or more package names (e.g. rampart-redis).
 *   --prefix  install destination; default $HOME/.rampart, or
 *             /usr/local/rampart if running as root.
 *   --from    local directory (file:// style) or http URL whose
 *             /packages/ subtree holds the artifacts.  Default:
 *             https://rampart.dev/downloads/rampart-<ver>/<plat>/
 *             (but if --from is omitted we'll print the URL we'd fetch
 *             and stop, since this prototype doesn't do HTTPS itself).
 *   --force   reinstall even if installed.json records a matching sha1.
 *
 * Lifecycle for one package:
 *   1. Look up the package in install/packages.js.
 *   2. Refuse if rampart.buildPlatform lacks the NAME;... prefix
 *      (unofficial build -- packages may be incompatible).
 *   3. Compute the URL/path for the artifact based on kind/arch.
 *   4. Fetch the .sha1; if installed.json[name].sha1 matches AND
 *      --force was not passed, skip the install.
 *   5. Fetch the artifact, sha1-verify against the fetched .sha1.
 *   6. Single-file kind -> drop at <prefix>/modules/<filename>.
 *      tar.gz kind     -> extract under <prefix>/.
 *   7. Update <prefix>/installed.json: append a package entry that
 *      now includes the artifact's sha1 for future skip checks.
 */

rampart.globalize(rampart.utils);

/* ---------- helpers ---------- */

function _trim(s) {
    if (s == null || s === false) return "";
    return (""+s).replace(/^\s+|\s+$/g, "");
}

function info(msg) { printf("%s\n", msg); }
function warn(msg) { fprintf(stderr, "WARN: %s\n", msg); }
function fail(msg) { fprintf(stderr, "ERROR: %s\n", msg); process.exit(1); }

function fileExists(p) {
    try { return !!stat(p); } catch (e) { return false; }
}

function run(cmd, args) {
    var r = exec.apply(null, [cmd].concat(args || []));
    if (!r || r.exitStatus !== 0) {
        fail(cmd + " " + (args || []).join(" ") + " -> exit " +
             (r ? r.exitStatus : "?") + "\n" + (r ? r.stderr : ""));
    }
    return r;
}

function basename(p) { var i = p.lastIndexOf("/"); return i < 0 ? p : p.substring(i+1); }

/* Native Windows has no rm, cp or mv to run, tar is the bsdtar that comes
   with Windows, and temporary files go under %TEMP%.  (The description
   that follows the platform name in rampart.buildPlatform starts with
   "Windows".) */
var WIN = /^Windows/.test(("" + rampart.buildPlatform).replace(/^[^;]*;\s*/, ""));
var TAR = WIN ? String(process.env.SystemRoot || "C:/Windows").replace(/\\/g, "/") + "/System32/tar.exe"
              : "tar";
var TMPBASE = WIN ? String(process.env.TEMP || process.env.TMP || "C:/Windows/Temp").replace(/\\/g, "/")
                  : "/tmp";
function rmrf(p) {
    if (!WIN) return run("rm", ["-rf", p]);
    try { rampart.utils.rm(p, {recursive: true, force: true}); } catch (e) {}
}
function cpFile(src, dst) {
    if (!WIN) return run("cp", ["-p", src, dst]);
    try { rampart.utils.copyFile(src, dst, true); }
    catch (e) { fail("could not write " + dst + ": " + e.message +
                     "\n(a module in use by a running rampart cannot be replaced)"); }
}
/* An entry's `win` fields replace its own on Windows; `add` appends to
   files (see packages.js). */
function forPlatform(entry) {
    if (!WIN || !entry || !entry.win) return entry;
    var out = {}, k;
    for (k in entry) if (k !== "win") out[k] = entry[k];
    for (k in entry.win) {
        if (k === "add") out.files = (out.files || []).concat(entry.win.add);
        else out[k] = entry.win[k];
    }
    return out;
}

/* ---------- arg parse ---------- */

var argv = process.argv;
var TARGETS = [];
var PREFIX  = null;
var FROM    = null;
var FORCE   = false;
var LIST    = false;
var UPGRADE = false;
var CHECK   = false;

for (var i = 2; i < argv.length; i++) {
    var a = argv[i];
    if (a === "--prefix")    PREFIX = argv[++i];
    else if (a === "--from") FROM   = argv[++i];
    else if (a === "--force") FORCE = true;
    else if (a === "--list" || a === "-l") LIST = true;
    else if (a === "--upgrade") UPGRADE = true;
    else if (a === "--check") CHECK = true;
    else if (a.charAt(0) === "-")
        fail("unknown flag: " + a);
    else TARGETS.push(a);
}
/* before the default below fills FROM in: only a --from may override the
   source an install's manifest names */
var FROM_GIVEN = (FROM != null);

if (!LIST && !UPGRADE && !TARGETS.length)
    fail("Usage: rampart --install <pkg> [<pkg> ...] [--prefix PATH] [--from DIR|URL] [--force]\n" +
         "       rampart --install all\n" +
         "       rampart --install --list\n" +
         "       rampart --upgrade [--check]");

/* default prefix: install into the same tree this rampart binary lives
   in.  process.installPath is the binary's directory minus the trailing
   /bin (set in src/duktape/globals/rampart-utils.c).  This means
   `rampart --install pkg` always lands packages alongside the rampart
   that's running it -- whether that's /usr/local/rampart (root or a
   user who owns the prefix), $HOME/.rampart (user install),
   /opt/rampart, or anywhere else.  Fall back to the old uid-based
   default if installPath isn't usable (e.g. running from a checkout
   build/src/ with no /bin in the path). */
if (PREFIX == null) {
    if (process.installPath && stat(process.installPath + "/bin/rampart" + (WIN ? ".exe" : ""))) {
        PREFIX = process.installPath;
    } else if (WIN) {
        fail("this rampart.exe is not in the bin folder of an install; say where with --prefix");
    } else {
        var uid = parseInt(_trim((exec("id","-u") || {stdout:"-1"}).stdout), 10);
        PREFIX = (uid === 0) ? "/usr/local/rampart"
                             : (process.env.HOME + "/.rampart");
    }
}

if (WIN) PREFIX = PREFIX.replace(/\\/g, "/").replace(/\/+$/, "");

/* ---------- official-build gate ---------- */

var platStr = (rampart.buildPlatform || "").split(";")[0];
platStr = _trim(platStr);
/* Match raw `uname -s` output (e.g. "FreeBSD 14.3-RELEASE ...") --
   the OS word followed by whitespace or end of string.  Official
   platform names like "FreeBSD-14" or "raspberry_pi_os-bullseye-..."
   share the leading word but have a dash or letter next, so they
   pass the gate. */
if (platStr === "" || /^(Linux|Darwin|FreeBSD|Windows)(\s|$)/.test(platStr)) {
    fail("rampart was not built for distribution (rampart.buildPlatform" +
         " is '" + rampart.buildPlatform + "').  rampart --install only" +
         " works on official builds whose platform string is hand-coded.");
}
var PLAT = platStr;

/* ---------- defaults ---------- */
/* FROM is a build-time placeholder that mkrp substitutes in the bundle's
 * copy only (the installer-tools package ships it unsubstituted).  An
 * install with bin/manifest.json uses the manifest's base instead (see
 * loadEntries); --from <url-or-dir> overrides either.
 */

if (FROM == null) {
    FROM = "@@FROM_URL@@";
}

/* ---------- load manifest ----------
 * An install made from a bundle with a component manifest has
 * bin/manifest.json: every package's exact file, version and sha256, as
 * released together with this rampart.  It is what --install uses, and
 * only --upgrade replaces it.  Older installs (and Windows, for now) have
 * only packages.js, and build file names from rampart.version. */

var DIST = null;
var DIST_PATH = process.scriptPath + "/manifest.json";
if (fileExists(DIST_PATH)) {
    try { DIST = JSON.parse(readFile(DIST_PATH, true)); }
    catch (e) { fail("could not parse " + DIST_PATH + ": " + e.message); }
}

var manifest;
function loadEntries() {
    manifest = {};
    Object.keys(DIST.components).forEach(function (k) {
        manifest[k] = DIST.components[k].entry || {};
    });
    if (!FROM_GIVEN && DIST.base) FROM = DIST.base;
}
if (DIST) {
    loadEntries();
} else {
    manifest = require(process.scriptPath + "/packages.js");
    Object.keys(manifest).forEach(function (k) { manifest[k] = forPlatform(manifest[k]); });
}

/* installed.json, read fresh each time (installOne rewrites it) */
function readInstalled() {
    var mp = PREFIX + "/installed.json";
    if (!fileExists(mp)) return null;
    try { return JSON.parse(readFile(mp, true)); }
    catch (e) { fail("could not parse " + mp + ": " + e.message); }
}
function writeInstalled(live) {
    var mp = PREFIX + "/installed.json";
    fwrite(mp + ".new", JSON.stringify(live, null, 2) + "\n");
    rename(mp + ".new", mp);
}

function sha256File(path) {
    var h = new (require("rampart-crypto").HashStream)("sha256");
    var fh = fopen(path, "r"), chunk;
    while ((chunk = fh.fread(1048576)) && chunk.byteLength) h.update(chunk);
    fh.fclose();
    return h.final();
}

/* Replace dst with src by rename, so a program or module that is running
   keeps its old file until it exits.  Both must be on one filesystem. */
function replaceFile(src, dst) {
    var slash = dst.lastIndexOf("/");
    if (slash > 0) mkdir(dst.substring(0, slash), true);
    if (!WIN) { run("mv", ["-f", src, dst]); return; }
    /* Windows will not replace a running rampart.exe or a loaded module,
       but it will rename one: move it aside, put the new file in its place,
       and delete the old one if nothing has it open (else oldFilesCleanup
       does, next time) */
    if (fileExists(dst)) {
        var aside = dst + ".old";
        try { rampart.utils.rm(aside, {force: true}); } catch (e) {}
        if (fileExists(aside)) aside = dst + ".old-" + process.getpid();
        try { rename(dst, aside); }
        catch (e) { fail("cannot replace " + dst + ": " + e.message); }
        try { rampart.utils.rm(aside, {force: true}); } catch (e) {}
    }
    try { rename(src, dst); }
    catch (e) { fail("cannot put " + dst + " in place: " + e.message); }
}

/* Windows: delete what replaceFile set aside on an earlier run */
function oldFilesCleanup() {
    if (!WIN) return;
    ["bin", "modules"].forEach(function (d) {
        var names;
        try { names = readdir(PREFIX + "/" + d) || []; } catch (e) { return; }
        names.forEach(function (n) {
            if (/\.old(-[0-9]+)?$/.test(n))
                try { rampart.utils.rm(PREFIX + "/" + d + "/" + n, {force: true}); } catch (e) {}
        });
    });
}

/* An entry may carry `platforms: /regex/` -- a test against PLAT naming
   the ONLY platforms it is built for (the cuNN variants are x86_64-only,
   arm8a is armv7-only).  Entries without the field are universal.  Used
   to keep --list honest and to refuse a wrong-platform install with a
   real message instead of a 404 from the download. */
function platformOK(entry) {
    return !entry || !entry.platforms || entry.platforms.test(PLAT);
}

/* Every langtools flavour: the default package plus the opt-in variants
   that re-point the unsuffixed module symlinks at their own builds
   (cuNN on linux x86_64/arm64, arm8a on armv7). */
var LANGTOOLS_VARIANT_RE = /^rampart-langtools(-cu[0-9]+|-arm8a)?$/;
var LANGTOOLS_OPTIN_RE   = /^rampart-langtools(-cu[0-9]+|-arm8a)$/;

/* The opt-in langtools variants BUILT FOR THIS PLATFORM, in manifest
   order.  Derived from the manifest rather than hard-coded, so adding a
   variant (or changing which platforms it is built for) needs no change
   here -- just its `platforms` regex in packages.js. */
function langtoolsOptins() {
    return Object.keys(manifest).sort().filter(function (k) {
        return LANGTOOLS_OPTIN_RE.test(k) && platformOK(manifest[k]);
    });
}

/* ---------- alias / variant resolution ----------
 * The langtools modules do not ship as individual packages: they come in
 * one tarball that exists in several flavours (cpu/cuNN on linux x86_64
 * and arm64; armv6/armv8-a on armv7).  Someone typing
 * 'rampart --install rampart-llamacpp' does not necessarily know which
 * one they want, so offer the choice wherever there IS one, and remap
 * silently where the platform has only the default build (mac, freebsd,
 * legacy raspi).
 */
function resolveLangtoolsAlias(name) {
    var langAliases = { "rampart-llamacpp": 1, "rampart-faiss": 1,
                        "rampart-sentencepiece": 1, "rampart-clip": 1,
                        "rampart-onnx": 1 };
    if (!langAliases[name]) return name;

    var optins = langtoolsOptins();
    if (!optins.length) return "rampart-langtools";   /* nothing to choose */

    printf("\n%s is part of the langtools bundle.  Which variant?\n", name);
    printf("  1) %-26s %s\n", "rampart-langtools",
           "the default build for this platform");
    /* single-keystroke menu, so never offer more than 1..9 */
    var shown = (optins.length > 8) ? 8 : optins.length;
    for (var i = 0; i < shown; i++)
        printf("  %d) %-26s %s\n", i + 2, optins[i],
               (manifest[optins[i]] || {}).notes || "");
    printf("[1] > ");
    stdout.fflush();
    var c;
    try { c = stdin.getchar(1); } catch (e) { c = null; }
    if (c === null || c === undefined || c === false || c === "") {
        printf("\nCancelled.\n"); process.exit(0);
    }
    printf("\n");
    var pick = parseInt(c, 10);
    if (pick >= 2 && pick <= shown + 1) return optins[pick - 2];
    return "rampart-langtools";   /* default / "1" / Enter / anything else */
}

/* ---------- pre-extract cleanup for langtools variants ----------
 * Every langtools tarball (cpu / cu11 / cu12 / cu13 / arm8a) ships the
 * unsuffixed symlinks modules/rampart-llamacpp.so,
 * modules/rampart-faiss.so and modules/rampart-clip.so pointing at its
 * own variant-specific .so.  Before extracting a new variant we need to
 * clear those unsuffixed names so the tarball's symlinks land cleanly:
 *
 *   - symlink present  -> rm it (it was ours from a prior install)
 *   - regular file     -> mv to <name>.so.bak (preserve in case the
 *                         user hand-installed something there; not
 *                         our place to delete it)
 *
 * We do NOT touch the suffixed .so files (rampart-faiss_cpu.so,
 * rampart-llamacpp_cu11.so, etc.) -- those belong to whichever
 * variant installed them and stay put so the user can switch back
 * without re-downloading.  Likewise rampart-sentencepiece.so is
 * shared and never removed here.
 *
 * Manifest hygiene: any *other* rampart-langtools{,-cuNN,-arm8a} entry
 * in installed.json may still list the unsuffixed paths as its own.
 * Strip those paths from its file list so uninstalling that entry
 * later doesn't rm the live symlinks out from under the variant
 * we're about to install.  Suffixed-file ownership is left intact.
 *
 * No-op for non-langtools packages. */
function langtoolsPreExtract(name, newEntries) {
    if (!LANGTOOLS_VARIANT_RE.test(name)) return;
    var ut = rampart.utils;

    /* The shared llama.cpp dirs this package ships -- modules/llamacpp/ (the
       core) and modules/llamacpp-<v>/ (a GPU backend; ggml-cuda + sm.list) --
       are REPLACED, not extracted over: ggml dlopens every
       libggml-cpu-*.so it finds in the core, so a CPU tier left by an older
       version would load against the new libggml-base.  Same rule as the
       langtools CMake install.  Only names of that exact form are removed. */
    var gdirs = {};
    (newEntries || []).forEach(function (e) {
        var m = /^modules\/(llamacpp(?:-[A-Za-z0-9_]+)?)\//.exec(e);
        if (m) gdirs[m[1]] = 1;
    });
    Object.keys(gdirs).forEach(function (d) {
        var p = PREFIX + "/modules/" + d;
        if (!fileExists(p)) return;
        rmrf(p);
        info("  replacing modules/" + d + "/");
    });

    /* A package that ships the core (linux x86_64/arm64, Windows: ONE rampart-llamacpp.so
       and rampart-clip.so over modules/llamacpp/) supersedes the older
       per-variant layout: its rampart-{llamacpp,clip}_<v>.so modules and the
       llamacpp-cpu/ dir they used are dead weight -- and the _cuNN ones would
       load a llamacpp-cuNN/ that now holds only a GPU backend.  Remove them,
       and on Windows the langtools-engine-<v>.dll of the first layout there.
       (armv7 packages don't ship modules/llamacpp/: untouched.) */
    if (gdirs["llamacpp"]) {
        if (!gdirs["llamacpp-cpu"] && fileExists(PREFIX + "/modules/llamacpp-cpu")) {
            rmrf(PREFIX + "/modules/llamacpp-cpu");
            info("  removed old modules/llamacpp-cpu/");
        }
        ["llamacpp", "clip"].forEach(function (m) {
            ["cpu", "cu11", "cu12", "cu13"].forEach(function (v) {
                var f = PREFIX + "/modules/rampart-" + m + "_" + v + ".so";
                if (fileExists(f)) {
                    rmrf(f);
                    info("  removed old modules/rampart-" + m + "_" + v + ".so");
                }
            });
        });
        if (WIN) ["cu12", "cu13"].forEach(function (v) {
            var f = PREFIX + "/modules/langtools-engine-" + v + ".dll";
            if (fileExists(f)) {
                rmrf(f);
                info("  removed old modules/langtools-engine-" + v + ".dll");
            }
        });
    }

    var unsuffixed = ["rampart-llamacpp.so", "rampart-faiss.so",
                      "rampart-clip.so"];

    /* clear or back up the unsuffixed names in the live tree */
    /* (Windows: the unsuffixed names are plain files that the package, or
       the copy made after it is unpacked, replaces) */
    if (!WIN) unsuffixed.forEach(function (fn) {
        var p = PREFIX + "/modules/" + fn;
        var st;
        try { st = ut.lstat(p); } catch (e) { st = null; }
        if (!st) return;
        if (st.isSymbolicLink) {
            run("rm", ["-f", p]);
            info("  cleared stale symlink: modules/" + fn);
            return;
        }
        /* the package ships this very file (the single shared-build module):
           it is ours from a prior install, not a hand-installed one */
        if ((newEntries || []).indexOf("modules/" + fn) >= 0) {
            run("rm", ["-f", p]);
            return;
        }
        var bak = p + ".bak";
        var n = 1;
        while (fileExists(bak)) { n++; bak = p + ".bak." + n; }
        run("mv", [p, bak]);
        info("  preserved existing file: modules/" + fn +
             " -> " + basename(bak));
    });

    /* Manifest hygiene: this install OWNS every path it ships.  Strip
       those paths from any OTHER langtools variant's file list so two
       entries never claim the same file.
       Several files are shipped by EVERY langtools variant --
       rampart-sentencepiece.so, rampart-onnx.so, rampart-models.js,
       plus the unsuffixed faiss/llamacpp symlinks.  Without this,
       `--install all` (cpu) followed by `--install rampart-langtools-cu12`
       leaves both entries claiming them, and a later uninstall of one
       would rm the files out from under the other.
       The old entry keeps its UNIQUE files (its own _cuNN.so binaries),
       so it still uninstalls cleanly and you can switch back to it
       without re-downloading. */
    var manifestPath = PREFIX + "/installed.json";
    if (!fileExists(manifestPath)) return;
    var live;
    try { live = JSON.parse(readFile(manifestPath, true)); }
    catch (e) { return; }
    if (!live || !live.packages) return;

    var rmPaths = {};
    function claim(rel) {
        rmPaths[PREFIX + "/" + rel] = 1;   /* v2 absolute */
        rmPaths[rel]                = 1;   /* v1 relative */
    }
    /* every file the incoming tarball ships */
    (newEntries || []).forEach(function (e) {
        if (e.charAt(e.length - 1) === "/") return;   /* skip dir entries */
        claim(e);
    });
    /* plus the unsuffixed symlinks (the tarball may or may not carry them) */
    unsuffixed.forEach(function (fn) { claim("modules/" + fn); });

    var dirty = false;
    Object.keys(live.packages).forEach(function (k) {
        if (k === name) return;
        if (!LANGTOOLS_VARIANT_RE.test(k)) return;
        var pkg = live.packages[k];
        if (!pkg || !pkg.files) return;
        var before = pkg.files.length;
        pkg.files = pkg.files.filter(function (f) { return !rmPaths[f]; });
        if (pkg.files.length !== before) {
            dirty = true;
            info("  released " + (before - pkg.files.length) +
                 " shared file(s) from prior variant: " + k);
        }
    });
    if (dirty) fwrite(manifestPath, JSON.stringify(live, null, 2) + "\n");
}

/* ---------- artifact-name helpers ---------- */

function artifactName(name, entry) {
    var archDep = (entry.arch === "dep");
    if (entry.kind === "so")
        return name + "-" + rampart.version + (archDep ? "-" + PLAT : "") + ".so";
    if (entry.kind === "js")
        return name + "-" + rampart.version + (archDep ? "-" + PLAT : "") + ".js";
    if (entry.kind === "tar.gz")
        return name + "-" + rampart.version + (archDep ? "-" + PLAT : "") + ".tar.gz";
    fail("unknown kind for " + name + ": " + entry.kind);
}

/* ---------- fetch helper (http or local) ---------- */

function isURL(s) { return /^https?:\/\//.test(s); }

/* Fetch src into dst on disk.  src can be a local path or an http(s) URL.
   Returns true on success.  With soft=true a missing/failed fetch returns
   false instead of exiting, so the caller can decide whether it is fatal.
   (fail() exits the process -- it does NOT throw -- so callers must use
   soft mode rather than try/catch.) */
function fetchTo(src, dst, soft) {
    if (!isURL(src)) {
        if (!fileExists(src)) {
            if (soft) return false;
            fail("artifact not found at " + src);
        }
        cpFile(src, dst);
        return true;
    }
    /* Stream to disk: a package can be hundreds of MB (the CUDA builds),
       too much to hold in memory, and too long to wait for in silence.
       With a callback, fetch() still returns only when the transfer is
       over.  Progress is plain text, one mark per 10%, so that it reads
       the same on a terminal and in a log. */
    var curl = require("rampart-curl");
    var PROGRESS_MIN = 8 * 1024 * 1024;
    var r = null, fh = null, werr = null, shown = -1;
    try {
        curl.fetch(src, {
            location: true,
            returnText: false,
            skipFinalRes: true,
            chunkCallback: function (res) {
                if (res.status !== 200) return;
                try {
                    if (!fh) fh = fopen(dst, "w+");
                    fwrite(fh, res.body);
                } catch (e) {
                    werr = e.message || String(e);
                    return curl.cancel;
                }
            },
            progressCallback: function (res) {
                var tot = res.expectedTotal;
                if (res.status !== 200 || !(tot >= PROGRESS_MIN)) return;
                if (shown < 0) {
                    printf("    %.1f MB:", tot / 1048576);
                    shown = 0;
                }
                var step = Math.floor(10 * res.progress / tot);
                while (shown < step && shown < 10) {
                    shown++;
                    printf(" %d%%", shown * 10);
                }
                fflush(stdout);
            },
            callback: function (res) { r = res; }
        });
    } catch (e) {
        r = { status: 0, errMsg: e.message };
    }
    if (shown >= 0) printf("\n");
    var ok = !werr && r && r.status === 200;
    if (ok && !fh) {
        /* an empty file: no chunk ever arrived */
        try { fh = fopen(dst, "w+"); } catch (e) { werr = e.message || String(e); ok = false; }
    }
    if (fh) fclose(fh);
    if (!ok) {
        if (fh) rmrf(dst);
        if (werr) fail("cannot write " + dst + " (" + werr + ")");
        if (soft) return false;
        var why = (r && r.status) ? "status " + r.status
                                  : ((r && r.errMsg) || "no response");
        fail("download failed: " + src + " (" + why + ")");
    }
    return true;
}

/* ---------- per-package install ---------- */

function installOne(name, optional) {
    name = resolveLangtoolsAlias(name);

    var entry = manifest[name];
    if (!entry) fail("unknown package: " + name);

    if (!platformOK(entry))
        fail(name + " is not built for this platform (" + PLAT + ").  " +
             "See `rampart --install --list` for what is available here.");

    if (entry.in_bundle) {
        info("[" + name + "] already installed via the rampart-install bundle, skipping");
        return null;
    }

    if (entry.deps && entry.deps.length) {
        info("[" + name + "] documented deps: " + entry.deps.join(", ") +
             " (no auto-resolution yet)");
    }

    /* Stage downloads in a process-local tmp dir; clean up before return. */
    var tmpdir = TMPBASE + "/rampart-install-" + process.getpid() + "-" + name;
    rmrf(tmpdir);
    mkdir(tmpdir, true);

    var comp = null, src, remoteSha = null, localArtifact;
    if (DIST) {
        /* the manifest names the exact file and its sha256 */
        comp = DIST.components[name];
        if (!comp) {
            rmrf(tmpdir);
            if (optional) { warn(name + " is not published for " + PLAT + ", skipping"); return null; }
            fail(name + " is not published for " + PLAT + ".  See `rampart --install --list`.");
        }
        var live1 = readInstalled();
        var have = live1 && live1.packages && live1.packages[name];
        if (!FORCE && have && have.contentHash === comp.contentHash) {
            info("  already at " + comp.version + " (use --force to reinstall)");
            rmrf(tmpdir);
            return null;
        }
        src = FROM + "/files/" + comp.file;
        localArtifact = tmpdir + "/" + comp.file;
        info("  fetching " + src);
        fetchTo(src, localArtifact, false);
        var got = sha256File(localArtifact);
        if (got !== comp.sha256)
            fail("sha256 mismatch for " + comp.file + ": expected " + comp.sha256 + ", got " + got);
        info("  sha256 OK (" + got.substring(0, 12) + "...)");
        return placeArtifact(name, entry, comp, src, null, localArtifact, tmpdir);
    }

    var aname  = artifactName(name, entry);
    src        = FROM + "/" + aname;
    var shaSrc = src + ".sha1";

    /* Fetch the (cheap) sha1 first.  If it matches what installed.json
       already records for this package, skip the artifact download
       entirely -- unless --force was passed. */
    var localSha = tmpdir + "/" + aname + ".sha1";
    /* Warn about a missing sha1 only once the artifact itself turns up --
       when the whole package is absent the skip message says it all. */
    var haveSha = fetchTo(shaSrc, localSha, true);

    if (haveSha) {
        remoteSha = _trim(readFile(localSha, true).split(/\s+/)[0]);
    }

    if (!FORCE && remoteSha) {
        var manifestPath0 = PREFIX + "/installed.json";
        if (fileExists(manifestPath0)) {
            var live0;
            try { live0 = JSON.parse(readFile(manifestPath0, true)); }
            catch (e) { live0 = null; }
            var prev = live0 && live0.packages && live0.packages[name];
            if (prev && prev.sha1 === remoteSha) {
                info("  already at sha1 " + remoteSha.substring(0,12) +
                     "... (use --force to reinstall)");
                rmrf(tmpdir);
                return null;
            }
        }
    }

    localArtifact = tmpdir + "/" + aname;
    info("  fetching " + src);
    if (!fetchTo(src, localArtifact, optional)) {
        /* Reached only via `all`: the package is in the manifest but was
           not published for this platform (a module whose build is not
           wired up here yet, say).  Naming it explicitly still fails
           loudly -- silence is only for the sweep. */
        warn(name + " is not published for " + PLAT + ", skipping");
        rmrf(tmpdir);
        return null;
    }
    if (!haveSha) warn("no sha1 file for " + aname);

    if (haveSha) {
        /* In-process SHA-1 via rampart-crypto -- avoids the
           Linux-only `sha1sum` shell-out (macOS only has `shasum`,
           FreeBSD has `sha1`; rampart-crypto works everywhere
           rampart does). */
        var actual = require("rampart-crypto").sha1(readFile(localArtifact, false));
        if (remoteSha !== actual)
            fail("sha1 mismatch for " + aname + ": expected " + remoteSha +
                 ", got " + actual);
        info("  sha1 OK (" + actual.substring(0,12) + "...)");
    }
    return placeArtifact(name, entry, null, src, remoteSha, localArtifact, tmpdir);
}

/* Put a downloaded, verified package in place and record it in
   installed.json.  comp is its manifest entry (null without a manifest). */
function placeArtifact(name, entry, comp, src, remoteSha, localArtifact, tmpdir) {
    mkdir(PREFIX, true);
    mkdir(PREFIX + "/modules", true);
    mkdir(PREFIX + "/bin", true);

    /* installedFiles holds ABSOLUTE paths (schema v2).  A trailing slash
       marks a directory entry that uninstall rm -rf's as a whole -- used
       for rampart-python, where the tree has ~10k files we don't need
       to enumerate individually.  Anything else is a regular file. */
    var installedFiles = [];

    if (entry.kind === "so" || entry.kind === "js") {
        /* drop the file under modules/, stripping the version+os suffix */
        var ext = (entry.kind === "so") ? ".so" : ".js";
        var basenameOut = name + ext;
        var dst = PREFIX + "/modules/" + basenameOut;
        /* copy beside it, then rename over it: a running server keeps the
           module it has loaded instead of crashing on a rewritten file */
        cpFile(localArtifact, dst + ".new");
        replaceFile(dst + ".new", dst);
        installedFiles.push(dst);
        info("  installed: " + dst);
    } else {
        /* tar.gz -> extract under PREFIX, list extracted entries */
        var listOut = run(TAR, ["-tzf", localArtifact]).stdout;
        var entries = listOut.split(/\r?\n/).filter(function (s) { return s.length; });
        /* clear stale langtools symlinks / preserve hand-installed
           files, and hand ownership of shared files to this install
           (no-op for non-langtools packages) */
        langtoolsPreExtract(name, entries);
        run(TAR, ["-xzf", localArtifact, "-C", PREFIX]);
        /* Windows: what is a symbolic link elsewhere is a copy here, made
           from the first of its targets that is installed */
        var winCopies = [];
        if (WIN && entry.symlinks) {
            Object.keys(entry.symlinks).forEach(function (lpath) {
                var cands = entry.symlinks[lpath];
                if (typeof cands === "string") cands = [cands];
                var dir = lpath.replace(/[^\/]*$/, "");
                for (var ci = 0; ci < cands.length; ci++) {
                    if (!fileExists(PREFIX + "/" + dir + cands[ci])) continue;
                    cpFile(PREFIX + "/" + dir + cands[ci], PREFIX + "/" + lpath);
                    info("  " + lpath + " is now a copy of " + cands[ci]);
                    if (entries.indexOf(lpath) < 0) winCopies.push(PREFIX + "/" + lpath);
                    break;
                }
            });
        }
        if (name === "rampart-python") {
            /* Special case: the embedded Python 3.11 tree under
               modules/python/ has thousands of files (stdlib,
               site-packages, headers, share/, etc.).  Tracking each
               bloats installed.json by ~250KB.  Record the directory
               itself as one bulk entry (uninstall rm -rf's it).
               BUT -- the rampart-python tarball also ships top-level
               shims like bin/python3r and bin/pip3r that live OUTSIDE
               modules/python/.  Those need to be tracked individually
               or uninstall leaves them stranded.  So we collapse only
               the modules/python/ subtree; everything else stays
               per-file. */
            var outside = entries
                .filter(function (e) {
                    if (e.charAt(e.length-1) === "/") return false;
                    return !/^modules\/python\//.test(e);
                })
                .map(function (rel) { return PREFIX + "/" + rel; });
            installedFiles = outside.concat([PREFIX + "/modules/python/"]);
            info("  extracted Python tree into " + PREFIX + "/modules/python/" +
                 " (" + outside.length + " extra files outside the tree)");
        } else {
            installedFiles = entries
                .filter(function (e) { return e.charAt(e.length-1) !== "/"; })
                .map(function (rel) { return PREFIX + "/" + rel; });
            /* rampart-graphicsmagick ships codec/filter modules at
               share/graphicsmagick/modules-Q16/{coders,filters}/<name>.so .
               GraphicsMagick's module loader uses libltdl, which loads
               <name>.la (NOT <name>.so directly).  libltdl's .la parser
               requires single-quoted values; without a .la file (or with
               one that has the wrong libdir baked in from the build host)
               it fails silently with "(null)" as the dlerror.  Generate a
               stub .la for each .so at install time, with libdir set to
               the actual directory the .so lives in -- works for both
               system installs (/usr/local/rampart) and user installs
               ($HOME/.rampart) without any placeholders to substitute. */
            if (name === "rampart-graphicsmagick") {
                var ut = rampart.utils;
                ["coders","filters"].forEach(function (sub) {
                    var dir = PREFIX + "/share/graphicsmagick/modules-Q16/" + sub;
                    var ents;
                    try { ents = ut.readdir(dir) || []; } catch (e) { return; }
                    var count = 0;
                    ents.forEach(function (f) {
                        if (!/\.so$/.test(f)) return;
                        var base = f.replace(/\.so$/, "");
                        var la =
                            "dlname='" + base + ".so'\n" +
                            "library_names='" + base + ".so'\n" +
                            "old_library=''\n" +
                            "libdir='" + dir + "'\n" +
                            "installed=yes\n" +
                            "shouldnotlink=no\n";
                        var laPath = dir + "/" + base + ".la";
                        ut.writeFile(laPath, la);
                        installedFiles.push(laPath);
                        count++;
                    });
                    if (count) info("  wrote " + count + " .la stubs in " +
                                    "share/graphicsmagick/modules-Q16/" + sub + "/");
                });
            }
            info("  extracted " + installedFiles.length + " files into " + PREFIX);
        }
        installedFiles = installedFiles.concat(winCopies);
    }

    /* update installed.json */
    var manifestPath = PREFIX + "/installed.json";
    var live;
    if (fileExists(manifestPath)) {
        try { live = JSON.parse(readFile(manifestPath, true)); }
        catch (e) { fail("could not parse " + manifestPath + ": " + e.message); }
    } else {
        live = {
            schema:          2,
            rampart_version: rampart.version,
            installed_at:    new Date().toISOString(),
            prefix:          PREFIX,
            profile:         (PREFIX.indexOf("/usr/local") === 0 ||
                              (WIN && /\/Program Files\//i.test(PREFIX))) ? "system" : "user",
            packages:        {},
            rc_files:        [],
            symlinks:        []
        };
    }
    /* Upgrade existing v1 manifest in place on next write -- future
       packages get tracked with absolute paths.  Old v1 entries stay
       relative until they're re-installed, which is fine: uninstall.js
       handles both forms. */
    if (live.schema !== 2) live.schema = 2;

    live.packages = live.packages || {};
    live.packages[name] = {
        installed_by: "rampart --install",
        installed_at: new Date().toISOString(),
        version:      comp ? comp.version : rampart.version,
        source:       src,
        files:        installedFiles
    };
    if (comp) live.packages[name].contentHash = comp.contentHash;
    else      live.packages[name].sha1 = remoteSha;
    writeInstalled(live);
    info("  manifest updated: " + manifestPath);

    /* clean staged downloads */
    rmrf(tmpdir);

    return installedFiles;
}

/* ---------- upgrade ----------
 * Fetch the current manifest for this install's channel and minor version,
 * replace every core component and installed package whose contents
 * changed, then install the new manifest.  Core components go in by
 * rename, so running programs keep the files they have open.  installed.json
 * is updated after each component and the manifest is written last, so an
 * interrupted upgrade is finished by running it again. */

function versionCmp(a, b) {
    var x = String(a).split("."), y = String(b).split(".");
    for (var i = 0; i < 3; i++) {
        var d = (parseInt(x[i], 10) || 0) - (parseInt(y[i], 10) || 0);
        if (d) return d;
    }
    return 0;
}

/* Replace one core component from its downloaded tarball. */
function applyCore(name, comp, artifact, work) {
    var ex = work + "/x-" + name;
    rmrf(ex);
    mkdir(ex, true);
    run(TAR, ["-xzf", artifact, "-C", ex]);
    var entries = run(TAR, ["-tzf", artifact]).stdout.split(/\r?\n/)
                  .filter(function (s) { return s.length && s.charAt(s.length - 1) !== "/"; });
    entries.forEach(function (rel) {
        replaceFile(ex + "/" + rel, PREFIX + "/" + rel);
    });
    rmrf(ex);
    /* new IDE docs: drop the copies start-mini-ide.sh built from the old ones */
    if (name === "web-server")
        ["web_server/ide/html/docs", "web_server/ide/data/docs"].forEach(function (d) {
            if (fileExists(PREFIX + "/" + d)) rmrf(PREFIX + "/" + d);
        });
    return entries.map(function (rel) { return PREFIX + "/" + rel; });
}

/* the command for a full (re)install from this install's channel */
function reinstallCommand() {
    var testing = DIST && DIST.channel === "testing";
    if (WIN) return "irm https://rampart.dev/install" + (testing ? "-testing" : "") + ".ps1 | iex";
    return "curl -fsSL https://" + (testing ? "rampart.dev/install-testing.sh" : "get.rampart.dev/") + " | sh";
}

function upgrade() {
    if (!DIST)
        fail("this install has no component manifest (bin/manifest.json); it was\n" +
             "installed before rampart --upgrade existed.  Reinstall with:\n" +
             "    " + reinstallCommand());

    var noWrite = PREFIX + " is not writable by this user.  " +
                  (WIN ? "Run the upgrade from a prompt opened with\n\"Run as administrator\"."
                       : "Run the upgrade as the\nuser that owns the install, or with sudo.");
    var pst = stat(PREFIX);
    if (!pst || !pst.writable) fail(noWrite);

    /* same filesystem as the install, so files go in by rename.  Creating it
       is also the real write test: on Windows `writable` does not see ACLs. */
    var work = PREFIX + "/.rampart-upgrade";
    rmrf(work);
    try { mkdir(work, true); } catch (e) { fail(noWrite); }
    oldFilesCleanup();

    var src = FROM + "/manifest.json";
    info("Checking " + src);
    fetchTo(src, work + "/manifest.json", false);
    var NEW;
    try { NEW = JSON.parse(readFile(work + "/manifest.json", true)); }
    catch (e) { fail("the published manifest is unreadable: " + e.message); }

    if (NEW.platform !== DIST.platform)
        fail("the published manifest is for " + NEW.platform + ", not " + DIST.platform);
    if (NEW.minor !== DIST.minor) {
        if (versionCmp(NEW.release, DIST.release) > 0) {
            info("rampart " + NEW.release + " is available.  It is a new minor version, which");
            info("needs a full install rather than an upgrade:");
            info("    " + reinstallCommand());
        } else {
            info("Nothing newer for " + DIST.minor + " (the channel now has " + NEW.release + ").");
        }
        rmrf(work);
        return;
    }

    var live = readInstalled() || {};
    var baseline = live.components || {}, pkgs = live.packages || {};
    var core = [], extra = [];
    Object.keys(NEW.components).sort().forEach(function (k) {
        var c = NEW.components[k];
        if (c.core) {
            if (!baseline[k] || baseline[k].contentHash !== c.contentHash) core.push(k);
        } else if (pkgs[k] && pkgs[k].contentHash !== c.contentHash) {
            extra.push(k);
        }
    });
    /* the binary first: newer modules may need it */
    core.sort(function (a, b) { return (a === "rampart" ? -1 : 0) - (b === "rampart" ? -1 : 0); });

    info("Installed: " + DIST.release + "    Available: " + NEW.release +
         (NEW.channel ? "  (" + NEW.channel + ")" : ""));
    var all = core.concat(extra);
    if (!all.length) {
        info("Everything installed is up to date.");
    } else {
        info("To be upgraded:");
        all.forEach(function (k) {
            var c = NEW.components[k];
            var was = baseline[k] || pkgs[k];
            printf("  %-26s %s -> %s  (%.1f MB)\n", k, was && was.version ? was.version : "?",
                   c.version, c.size / 1048576);
        });
    }
    if (CHECK) { rmrf(work); return; }

    /* Update the updater first: when the installer scripts changed, put them
       in place (after the binary, if that changed too) and let the new
       rampart-install.js do the rest in this process, so that a fix in it
       applies to this upgrade.  A new binary runs from the next command. */
    var handoff = core.indexOf("installer-tools") >= 0 &&
                  typeof __rpUpgradeHandoff === "undefined";
    if (handoff)
        core = core.filter(function (k) { return k === "rampart" || k === "installer-tools"; });

    /* fetch and verify every core file before changing anything */
    var got = {};
    core.forEach(function (k) {
        var c = NEW.components[k], dst = work + "/" + c.file;
        info("  fetching " + c.file);
        fetchTo(FROM + "/files/" + c.file, dst, false);
        var h = sha256File(dst);
        if (h !== c.sha256) fail("sha256 mismatch for " + c.file + ": expected " + c.sha256 + ", got " + h);
        got[k] = dst;
    });

    /* and that every file they replace can be replaced */
    var blocked = [];
    core.forEach(function (k) {
        run(TAR, ["-tzf", got[k]]).stdout.split(/\r?\n/).forEach(function (rel) {
            if (!rel || rel.charAt(rel.length - 1) === "/") return;
            var dir = (PREFIX + "/" + rel).replace(/\/[^\/]*$/, "");
            while (!fileExists(dir)) dir = dir.replace(/\/[^\/]*$/, "");
            var st = stat(dir);
            if (!st.writable && blocked.indexOf(dir) < 0) blocked.push(dir);
        });
    });
    if (blocked.length) {
        rmrf(work);
        fail("cannot replace files in:\n    " + blocked.join("\n    ") +
             "\nRun the upgrade as the user that owns the install, or with sudo.");
    }

    core.forEach(function (k) {
        var c = NEW.components[k];
        var files = applyCore(k, c, got[k], work);
        info("  upgraded " + k + " to " + c.version);
        /* record it at once, so an interrupted run resumes after it */
        live = readInstalled() || {};
        live.components = live.components || {};
        live.components[k] = { version: c.version, contentHash: c.contentHash };
        if (live.packages && live.packages.core && live.packages.core.files) {
            var cf = live.packages.core.files;
            files.forEach(function (f) { if (cf.indexOf(f) < 0) cf.push(f); });
        }
        writeInstalled(live);
    });

    if (handoff) {
        rmrf(work);
        info("Continuing with the new installer...");
        __rpUpgradeHandoff = true;         /* it must not hand off again */
        (0, eval)(readFile(PREFIX + "/bin/rampart-install.js", true));
        process.exit(0);
    }

    /* packages added with --install: reinstall from the new manifest */
    DIST = NEW;
    loadEntries();
    extra.forEach(function (k) {
        info("Upgrading " + k + "...");
        installOne(k, false);
    });

    /* the new manifest last: until it is in place, a rerun redoes the rest */
    fwrite(DIST_PATH + ".new", readFile(work + "/manifest.json", false));
    rename(DIST_PATH + ".new", DIST_PATH);
    live = readInstalled() || {};
    var oldRelease = live.release;
    live.release = NEW.release;
    writeInstalled(live);
    rmrf(work);

    if (all.length) {
        info("");
        info("Upgraded to " + NEW.release + ".  Running rampart servers keep the old code");
        info("until they are restarted.");
    } else if (NEW.release !== oldRelease) {
        info("Manifest updated to " + NEW.release + ".");
    }
}

/* ---------- list mode ---------- */

function showList() {
    /* Which packages are already installed locally? */
    var installed = {};
    var mp = PREFIX + "/installed.json";
    if (fileExists(mp)) {
        try {
            var live = JSON.parse(readFile(mp, true));
            if (live && live.packages) {
                Object.keys(live.packages).forEach(function (k) {
                    if (k !== "core") installed[k] = true;
                });
            }
        } catch (e) { /* missing/corrupt -> show nothing as installed */ }
    }

    /* Partition manifest into installable vs bundled, dropping anything
       not built for THIS platform (the cuNN langtools variants off
       x86_64, the arm8a one off armv7) -- listing a package whose
       download does not exist here is worse than not listing it. */
    var bundled = [], avail = [];
    Object.keys(manifest).sort().forEach(function (name) {
        var e = manifest[name];
        if (!platformOK(e)) return;
        (e.in_bundle ? bundled : avail).push({name: name, entry: e});
    });

    function kindTag(k) {
        if (k === "so")     return ".so";
        if (k === "js")     return ".js";
        if (k === "tar.gz") return "tar.gz";
        return k || "?";
    }

    /* shorten long notes for the table */
    function shortNote(n) {
        if (!n) return "";
        n = (""+n).replace(/\s+/g, " ").trim();
        if (n.length > 50) n = n.substring(0, 47) + "...";
        return n;
    }

    info("Installable via  rampart --install <name>:");
    info("");
    printf("  %-28s%-8s%s\n", "Name", "Kind", "Notes");
    printf("  %-28s%-8s%s\n", "----", "----", "-----");
    avail.forEach(function (p) {
        var tags = [];
        if (DIST && DIST.components[p.name]) tags.push(DIST.components[p.name].version);
        if (installed[p.name]) tags.push("* installed");
        var note = shortNote(p.entry.notes);
        if (note) tags.push(note);
        printf("  %-28s%-8s%s\n", p.name, kindTag(p.entry.kind), tags.join("; "));
    });

    info("");
    info("Already in the lean install (no --install needed):");
    info("");
    /* word-wrap at ~68 cols */
    var line = "";
    bundled.forEach(function (p) {
        var n = p.name;
        if (line.length + n.length + 2 > 68) { info("  " + line.replace(/, $/, "")); line = ""; }
        line += n + ", ";
    });
    if (line) info("  " + line.replace(/, $/, ""));

    info("");
    info("Aliases (auto-resolve to rampart-langtools):");
    info("  rampart-llamacpp, rampart-faiss, rampart-sentencepiece," +
         " rampart-clip, rampart-onnx");
    info("");
    info("Install:          rampart --install <name> [<name>...]");
    info("Install all:      rampart --install all   (everything except `test`)");
    info("Force reinstall:    add --force");
    info("Custom prefix:      add --prefix <path>");
    if (DIST) {
        info("Upgrade:          rampart --upgrade   (--check to only list what would change)");
        info("Release:          " + DIST.release + (DIST.channel ? " (" + DIST.channel + ")" : ""));
    }
}

/* ---------- run ---------- */

if (LIST) {
    showList();
    process.exit(0);
}

if (UPGRADE) {
    upgrade();
    process.exit(0);
}

/* A tarball install carries this file with its @@FROM_URL@@ placeholder
   intact -- only the SFX bundler substitutes it (mkrp seds the channel
   URL in at bundle time).  Without a download base there is nothing to
   install from, so say so plainly rather than failing later with a
   filesystem error naming the placeholder.
   NB: the literal is split so mkrp's `sed s|@@FROM_URL@@|...|g` cannot
   rewrite this comparison too. */
if (FROM === "@@" + "FROM_URL" + "@@") {
    fail(WIN ? "rampart was not installed by its installer.  To use the --install " +
               "feature, say where the packages are with --from <folder or URL>, " +
               "or re-install with rampart-install-<version>-" + PLAT + ".exe"
             : "rampart was installed from a tarball.  To use the --install " +
               "feature, please re-install via " +
               "'curl -fsSL https://get.rampart.dev/ | sh'");
}

/* "all" expands to every installable package (skips in_bundle entries
   and skips the opt-in langtools variants -- cuda, and arm8a on armv7 --
   since they'd overwrite the default rampart-langtools symlinks.  The
   default is the one that runs everywhere on the platform (cpu; armv6 on
   armv7), so `all` can never leave a machine with modules its CPU cannot
   execute; install the faster variant explicitly when you want it).
   Targets are de-duped so `--install all rampart-redis` still does the
   right thing. */
var FROM_ALL = {};   /* names supplied by the `all` sweep, not by the user */

if (TARGETS.indexOf("all") !== -1) {
    var _all = [];
    Object.keys(manifest).sort().forEach(function (n) {
        var e = manifest[n];
        if (e.in_bundle) return;
        if (LANGTOOLS_OPTIN_RE.test(n)) return;
        if (n === "test") return;             /* test ships rampart's
                                                 own test suite; not
                                                 part of `--install all` */
        _all.push(n);
    });
    var _seen = {};
    var _expanded = [];
    TARGETS.forEach(function (t) {
        if (t === "all") {
            _all.forEach(function (n) {
                if (!_seen[n]) {
                    _seen[n] = true; _expanded.push(n); FROM_ALL[n] = true;
                }
            });
        } else {
            /* Named explicitly: must be hard-failing even if the sweep
               already queued it (`--install all rampart-webview`). */
            delete FROM_ALL[t];
            if (!_seen[t]) { _seen[t] = true; _expanded.push(t); }
        }
    });
    TARGETS = _expanded;
    info("Expanding 'all' to " + _all.length + " packages:");
    info("  " + _all.join(", "));
    info("(skipping the opt-in langtools variants -- install " +
         "rampart-langtools-cuNN for CUDA, or rampart-langtools-arm8a " +
         "on a Pi 3+.)");
    info("");
}

info("Install destination: " + PREFIX);
info("Platform:            " + PLAT);
info("Source:              " + FROM);
info("");

for (var ti = 0; ti < TARGETS.length; ti++) {
    info("Installing " + TARGETS[ti] + "...");
    installOne(TARGETS[ti], !!FROM_ALL[TARGETS[ti]]);
    info("");
}

info("Done.");
