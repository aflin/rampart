/*
 * install/build-packages.js -- iterate install/packages.js and produce
 * one artifact per non-bundled entry under <outdir>/.
 *
 * Naming on output (matches what rampart --install will look up):
 *   <pkg>-<ver>-<os>.so          (kind:"so",  arch:"dep")
 *   <pkg>-<ver>.js               (kind:"js",  arch:"indep")
 *   <pkg>-<ver>-<os>.tar.gz      (kind:"tar.gz", arch:"dep")
 *   <pkg>-<ver>.tar.gz           (kind:"tar.gz", arch:"indep")
 * Plus a sibling .sha1 for each.
 *
 *
 * Usage:
 *   rampart install/build-packages.js <version> <os> <outdir> \
 *           [--source <prefix>] [--quiet]
 *
 *   <version>   e.g. 0.7.0 (auto-detected from rampart.version if "-")
 *   <os>        e.g. debian12-x86_64
 *   <outdir>    where to put artifacts; created if missing
 *   --source    where to read files from (default /usr/local/rampart)
 *   --quiet     suppress per-file chatter
 *
 * Manifest mode (what mkrp uses):
 *   --manifest <file>   write a manifest of every component, including the
 *                       in-bundle ones that list `files`
 *   --previous <file>   the currently published manifest.  A component whose
 *                       content is unchanged keeps its entry and produces no
 *                       file; changed ones are written to <outdir> as
 *                       <pkg>-<ver>-<hash>[-<os>].<ext>, with no .sha1
 *   --base <url>        recorded in the manifest: where files/ lives
 *   --channel <name>    recorded in the manifest
 *
 * Exit non-zero if any required file is missing from <source>.
 */

rampart.globalize(rampart.utils);

/* ---------- arg parse ---------- */

var argv = process.argv;
if (argv.length < 5) {
    fprintf(stderr,
        "Usage: rampart build-packages.js <version> <os> <outdir>" +
        " [--source DIR] [--quiet]\n");
    process.exit(1);
}

var VERSION = argv[2];
var OS      = argv[3];
var OUTDIR  = argv[4];
var SOURCE  = "/usr/local/rampart";
var QUIET   = false;
var MANIFEST_OUT = null, PREVIOUS = null, BASE_URL = "", CHANNEL = "";

for (var ai = 5; ai < argv.length; ai++) {
    if (argv[ai] === "--source") SOURCE = argv[++ai];
    else if (argv[ai] === "--quiet") QUIET = true;
    else if (argv[ai] === "--manifest") MANIFEST_OUT = argv[++ai];
    else if (argv[ai] === "--previous") PREVIOUS = argv[++ai];
    else if (argv[ai] === "--base") BASE_URL = argv[++ai];
    else if (argv[ai] === "--channel") CHANNEL = argv[++ai];
    else { fprintf(stderr, "unknown arg: %s\n", argv[ai]); process.exit(1); }
}
if (VERSION === "-") VERSION = rampart.version;

mkdir(OUTDIR, true);

var packages = require(process.scriptPath + "/packages.js");

/* Native Windows (run from Git for Windows' bash, which supplies cp, tar,
   sha1sum and sh): an entry's `win` fields replace its own (`add` appends
   to files), symbolic links are not staged -- rampart --install makes the
   copies -- and the stage directory is under %TEMP%, a name both rampart
   and the MSYS tools read the same way. */
var WIN = /^windows-/.test(OS);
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
var TMPBASE = WIN ? String(process.env.TEMP || process.env.TMP).replace(/\\/g, "/") : "/tmp";
/* quoted for sh -c */
function q(s) { return "'" + String(s).replace(/'/g, "'\\''") + "'"; }

/* ---------- helpers ---------- */

function info(msg) { if (!QUIET) printf("%s\n", msg); }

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

function sha1OfFile(path) {
    var r = run("sha1sum", [path]);
    return r.stdout.split(/\s+/)[0];
}

/* ---------- manifest mode ---------- */

var MANIFEST = !!MANIFEST_OUT;
var MINOR = VERSION.split(".").slice(0, 2).join(".");   /* the compatibility line */
var PREV = {};          /* name -> previously published component */
if (MANIFEST && PREVIOUS && fileExists(PREVIOUS)) {
    var prevm;
    try { prevm = JSON.parse(readFile(PREVIOUS, true)); }
    catch (e) { fail("could not parse --previous " + PREVIOUS + ": " + e.message); }
    /* a new minor rebuilds and republishes everything */
    if (prevm.minor === MINOR) PREV = prevm.components || {};
    else printf("previous manifest is for %s, not %s: every component is built\n", prevm.minor, MINOR);
}
var VERSION_ERRORS = [];

function versionCmp(a, b) {
    var x = String(a).split("."), y = String(b).split(".");
    for (var i = 0; i < 3; i++) {
        var d = (parseInt(x[i], 10) || 0) - (parseInt(y[i], 10) || 0);
        if (d) return d;
    }
    return 0;
}

/* A component's version: `version` in its packages.js entry, the binary's
   own for "rampart", else the RP_MODULE_VERSION in its main file (the
   first .so or .js it lists, or `versionFrom`). */
function componentVersion(name, entry) {
    if (entry.version) return entry.version;
    if (name === "rampart") {
        var r = run(SOURCE + "/bin/rampart" + (WIN ? ".exe" : ""), ["-c", "console.log(rampart.version)"]);
        return r.stdout.replace(/\s+$/, "");
    }
    var files = entry.versionFrom ? [entry.versionFrom] : (entry.files || []);
    for (var i = 0; i < files.length; i++) {
        var f = sourceOf(entry, files[i]), m;
        if (!fileExists(f)) continue;
        if (/\.so$/.test(f)) {
            /* LC_ALL=C: older BSD grep (macOS 11) matches nothing in a binary
               under a UTF-8 locale */
            var g = exec("grep", {env: {LC_ALL: "C"}, appendEnv: true},
                         "-a", "-o", "@(#)rampart-module [0-9][0-9.]*", f);
            if (g && (m = /rampart-module ([0-9.]+)/.exec(g.stdout || ""))) return m[1];
            return null;
        }
        if (/\.js$/.test(f)) {
            m = /^var RP_MODULE_VERSION = "([0-9.]+)";/m.exec(readFile(f, true));
            return m ? m[1] : null;
        }
    }
    return null;
}
var COMPONENTS = {};    /* name -> component, written out as the manifest */
var crypto = MANIFEST ? require("rampart-crypto") : null;

function sha256File(path) {
    var h = new crypto.HashStream("sha256");
    var fh = fopen(path, "r"), chunk;
    while ((chunk = fh.fread(1048576)) && chunk.byteLength) h.update(chunk);
    fh.fclose();
    return h.final();
}

/* The package entry as the manifest carries it: platform choice made,
   nothing that does not survive JSON (the `platforms` regex). */
function cleanEntry(entry) {
    var out = {};
    for (var k in entry) if (k !== "platforms" && k !== "win") out[k] = entry[k];
    return out;
}

/* Identity of a component's contents: every path, its type and mode, and
   each file's sha256 or link's target -- not timestamps, so a rebuild or
   `make install` of unchanged files hashes the same.  The entry itself is
   included so that a changed file list also counts as a change. */
function treeHash(stage, entry) {
    var lines = [];
    function walk(rel) {
        var p = rel ? stage + "/" + rel : stage;
        var names = readdir(p).sort();
        for (var i = 0; i < names.length; i++) {
            var r = rel ? rel + "/" + names[i] : names[i];
            var st = lstat(stage + "/" + r);
            var perm = (st.mode & 4095).toString(8);
            if (st.isSymbolicLink)  lines.push("l " + r + " " + readlink(stage + "/" + r));
            else if (st.isDirectory) { lines.push("d " + r + " " + perm); walk(r); }
            else lines.push("f " + r + " " + perm + " " + sha256File(stage + "/" + r));
        }
    }
    walk("");
    return crypto.sha256(JSON.stringify(hashEntry(entry)) + "\n" + lines.join("\n"));
}

/* the entry as hashed: its version is a label, not content */
function hashEntry(entry) {
    var out = cleanEntry(entry);
    delete out.version;
    delete out._version;
    return out;
}

/* Named by the sha256 of the file itself, not of its contents: a rebuilt
   tarball can differ in bytes, and a name already on the server is never
   uploaded again, so the same name must always mean the same bytes. */
function hashedName(name, entry, ext, fileSha) {
    var arch = (entry.arch === "dep" || entry.in_bundle) ? "-" + OS : "";
    return name + "-" + entry._version + "-" + fileSha.substring(0, 10) + arch + "." + ext;
}

/* Record a changed or new component under its own version. */
function recordComponent(name, entry, hash, artifact, fileSha) {
    var e = cleanEntry(entry);
    delete e._version;
    COMPONENTS[name] = {
        core:        !!entry.in_bundle,
        version:     entry._version,
        file:        basename(artifact),
        sha256:      fileSha,
        size:        stat(artifact).size,
        contentHash: hash,
        entry:       e
    };
}

/* True (and the published entry kept) if the contents are unchanged since
   --previous.  A changed component must have a higher version. */
function unchanged(name, entry, hash) {
    var prev = PREV[name];
    if (prev && prev.contentHash === hash) {
        COMPONENTS[name] = prev;
        if (entry._version !== prev.version)
            printf("WARN: %s: version is %s but its contents are those of the published %s;" +
                   " keeping %s\n", name, entry._version, prev.version, prev.version);
        else
            info(sprintf("  unchanged since %s (%s)", prev.version, prev.file));
        return true;
    }
    if (prev && versionCmp(entry._version, prev.version) <= 0)
        VERSION_ERRORS.push(name + " changed but its version is still " + entry._version +
                            " (published: " + prev.version + ")");
    return false;
}

/* ---------- per-kind producers ---------- */

function suffixedName(name, kind, archDep, ext) {
    var arch = archDep ? "-" + OS : "";
    return name + "-" + VERSION + arch + "." + ext;
}

function copySingle(name, entry, ext) {
    var src = SOURCE + "/" + entry.files[0];
    if (!fileExists(src)) {
        info("  SKIP " + name + " (source missing: " + src + ")");
        return null;
    }
    if (MANIFEST) {
        var fsha = sha256File(src);
        var hash = crypto.sha256(JSON.stringify(hashEntry(entry)) + "\n" + fsha);
        if (unchanged(name, entry, hash)) return null;
        var hdst = OUTDIR + "/" + hashedName(name, entry, ext, fsha);
        run("cp", ["-p", src, hdst]);
        recordComponent(name, entry, hash, hdst, fsha);
        info(sprintf("  built  %-50s (%d bytes)", basename(hdst), stat(hdst).size));
        return hdst;
    }
    var dst = OUTDIR + "/" + suffixedName(name, entry.kind, entry.arch === "dep", ext);
    run("cp", ["-p", src, dst]);
    run("sh", ["-c", "cd " + q(OUTDIR) + " && sha1sum " +
               dst.substring(OUTDIR.length+1) + " > " +
               dst.substring(OUTDIR.length+1) + ".sha1"]);
    info(sprintf("  built  %-50s (%d bytes)", basename(dst), stat(dst).size));
    return dst;
}

function basename(p) { var i = p.lastIndexOf("/"); return i < 0 ? p : p.substring(i+1); }

/* SONAMES that ship in the OS base (Linux + FreeBSD) and never need
   bundling.  Match by SONAME (the first column of ldd output). */
var BASE_LIB_SONAMES = {
    /* Linux glibc base */
    "linux-vdso.so.1": 1, "libc.so.6": 1, "libm.so.6": 1,
    "libdl.so.2": 1, "libpthread.so.0": 1, "librt.so.1": 1,
    "libresolv.so.2": 1, "libgcc_s.so.1": 1, "libstdc++.so.6": 1,
    "libz.so.1": 1,
    "ld-linux-x86-64.so.2": 1, "ld-linux-aarch64.so.1": 1,
    /* FreeBSD base */
    "libc.so.7": 1, "libm.so.5": 1, "libthr.so.3": 1,
    "libutil.so.9": 1, "libelf.so.2": 1, "libdl.so.1": 1,
    "libc++.so.1": 1, "libcxxrt.so.1": 1, "libkvm.so.7": 1,
    "libz.so.6": 1,
    "[vdso]": 1,
};

/* SONAMES already shipped in the install bundle's <prefix>/lib/
   (via build-installer.sh's SYSTEM_LIBS list).  Packages can rely on
   these being present and skip duplicating them. */
var BUNDLE_SHIPPED_SONAMES = {
    "libopenblas.so.0": 1, "libgfortran.so.5": 1,
    "libgomp.so.1": 1,     "libquadmath.so.0": 1,
};

/* macOS detection: process.platform isn't always set in older rampart.
   Probe by checking for /System/Library which only exists on macOS. */
function isMacOS() { return fileExists("/System/Library/CoreServices"); }

/* macOS system paths whose libs we never bundle. */
var MAC_SYSTEM_PREFIXES = [
    "/usr/lib/", "/System/", "/Library/Apple/",
];

/* Collect transitive shared-lib deps for the .so files listed in `files`.
   Returns [{soname, path}] for every dep that needs to be bundled.
   On Linux/FreeBSD: uses ldd (gives the full transitive closure in one
     call) and filters by SONAME.
   On macOS: uses otool -L (direct deps only) + BFS to walk the closure
     ourselves, filtering by absolute install-name path. */
function collectSoDeps(stage, files) {
    var deps = {};

    if (isMacOS()) {
        /* macOS: BFS through transitive deps via otool */
        var visited = {};
        var queue = [];
        for (var i = 0; i < files.length; i++) {
            var rel = files[i];
            if (!/\.(so|dylib)(\.[0-9.]+)?$/.test(rel)) continue;
            var src = stage + "/" + rel;
            if (fileExists(src)) queue.push(src);
        }
        while (queue.length) {
            var f = queue.shift();
            if (visited[f]) continue;
            visited[f] = true;
            var o = exec("otool", "-L", f);
            if (!o || o.exitStatus !== 0) continue;
            /* otool output:
               /path/to/file:
                   /opt/homebrew/lib/libfoo.dylib (compatibility version ..., current version ...)
                   /usr/lib/libSystem.B.dylib (...)
            */
            var lines = (o.stdout || "").split("\n").slice(1);
            for (var li = 0; li < lines.length; li++) {
                var m = lines[li].match(/^\s+(\S.*?)\s+\(compatibility/);
                if (!m) continue;
                var fullPath = m[1];
                if (fullPath[0] === "@") continue;  /* already rpath'd */
                var skip = false;
                for (var pi = 0; pi < MAC_SYSTEM_PREFIXES.length; pi++) {
                    if (fullPath.indexOf(MAC_SYSTEM_PREFIXES[pi]) === 0) { skip = true; break; }
                }
                if (skip) continue;
                var soname = fullPath.substring(fullPath.lastIndexOf("/") + 1);
                if (BASE_LIB_SONAMES[soname]) continue;
                if (BUNDLE_SHIPPED_SONAMES[soname]) continue;
                if (!fileExists(fullPath)) continue;
                deps[soname] = fullPath;
                queue.push(fullPath);
            }
        }
    } else {
        /* Linux / FreeBSD: ldd gives the full closure in one shot. */
        for (var li2 = 0; li2 < files.length; li2++) {
            var rel2 = files[li2];
            if (!/\.so(\.[0-9.]+)?$/.test(rel2)) continue;
            var src2 = stage + "/" + rel2;
            if (!fileExists(src2)) continue;
            var ldd = exec("ldd", src2);
            if (!ldd || ldd.exitStatus !== 0) continue;
            (ldd.stdout || "").split("\n").forEach(function (line) {
                var m = line.match(/^\s*(\S+)\s*=>\s*(\S+)\s/);
                if (!m) return;
                var soname = m[1], path = m[2];
                if (BASE_LIB_SONAMES[soname]) return;
                if (BUNDLE_SHIPPED_SONAMES[soname]) return;
                if (path === "not" || path[0] !== "/") return;
                deps[soname] = path;
            });
        }
    }

    var result = [];
    for (var soname in deps) result.push({ soname: soname, path: deps[soname] });
    return result;
}

/* macOS: rewrite a Mach-O file's LC_LOAD_DYLIB entries so any reference
   to a sibling-bundled lib goes through @rpath, set the LC_ID, add
   @loader_path to the LC_RPATH, then ad-hoc resign.  Idempotent enough
   to call twice. */
function macRewriteForBundle(filePath, bundledSonames, isOwnLib) {
    /* brew copies are 555 -- make writable before install_name_tool */
    run("chmod", ["u+w", filePath]);

    if (isOwnLib) {
        var sn = basename(filePath);
        run("install_name_tool", ["-id", "@rpath/" + sn, filePath]);
    }

    var o = exec("otool", "-L", filePath);
    if (o && o.exitStatus === 0) {
        var lines = (o.stdout || "").split("\n").slice(1);
        for (var i = 0; i < lines.length; i++) {
            var m = lines[i].match(/^\s+(\S.*?)\s+\(compatibility/);
            if (!m) continue;
            var full = m[1];
            if (full[0] === "@") continue;
            var so = full.substring(full.lastIndexOf("/") + 1);
            if (!bundledSonames[so]) continue;
            run("install_name_tool", ["-change", full, "@rpath/" + so, filePath]);
        }
    }

    /* Ensure @loader_path is in LC_RPATH so @rpath resolves to siblings.
       Use exec (not run) -- add_rpath errors if already present. */
    var rpath = isOwnLib ? "@loader_path" : "@loader_path";
    exec("install_name_tool", "-add_rpath", rpath, filePath);

    /* Re-sign ad-hoc so Gatekeeper accepts the rewritten Mach-O. */
    run("codesign", ["--force", "--sign", "-", filePath]);
}

function _realpath(p) {
    return run("sh", ["-c", "cd " + q(p) + " && pwd -P"]).stdout.replace(/\s+$/, "");
}

/* where an entry's file comes from: its own path unless `from` maps it */
function sourceOf(entry, rel) {
    return SOURCE + "/" + ((entry.from && entry.from[rel]) || rel);
}

function buildTarball(name, entry) {
    var anyExists = false;
    for (var i = 0; i < entry.files.length; i++) {
        if (fileExists(sourceOf(entry, entry.files[i].replace(/\/+$/, "")))) { anyExists = true; break; }
    }
    if (!anyExists) {
        info("  SKIP " + name + " (no source files present)");
        return null;
    }

    /* stage everything under a temp dir, then tar from there.  This
       lets us materialize the symlinks deterministically rather than
       hoping the live tree already has them. */
    var stage = TMPBASE + "/rampart-pkg-" + name + "-" + process.getpid();
    run("rm", ["-rf", stage]);
    mkdir(stage, true);

    var staged = [];

    /* files
     *
     * For each entry, strip any trailing "/" -- both for the relative
     * path bookkeeping and for the cp arguments.  `cp -a SRC DST`
     * behaves correctly when DST does NOT pre-exist:
     *   - file -> file
     *   - dir  -> dir (creates DST as a new directory copy of SRC)
     * If DST already exists as a directory, cp instead copies SRC
     * INTO it, producing nested layouts like include/include/.  So we
     * mkdir only the PARENT of the destination, never the destination
     * itself.
     */
    for (var fi = 0; fi < entry.files.length; fi++) {
        var rel = entry.files[fi].replace(/\/+$/, "");   /* drop trailing / */
        var src = sourceOf(entry, rel);
        if (!fileExists(src)) {
            info("    skip missing: " + rel);
            continue;
        }
        var dst = stage + "/" + rel;
        var lastSlash = dst.lastIndexOf("/");
        var parent = (lastSlash > 0) ? dst.substring(0, lastSlash) : stage;
        run("mkdir", ["-p", parent]);
        run("cp", ["-a", src, dst]);
        staged.push(rel);
    }

    /* exclude: paths to prune after staging.  Needed because a `files`
       entry may be a whole directory -- the `test` package ships all of
       test/, which would otherwise swallow the langtools tests and their
       corpora (they live in the same dir but ship with langtools). */
    if (entry.exclude) {
        /* never delete through a symlink: a staged copy of a link points
           back into the source tree, and rm -rf would follow it there */
        var realStage = _realpath(stage);
        function insideStage(p) {
            var dir = p.replace(/\/[^\/]*$/, "");
            while (!fileExists(dir)) dir = dir.replace(/\/[^\/]*$/, "");
            var r = _realpath(dir);
            return r === realStage || r.indexOf(realStage + "/") === 0;
        }
        for (var xi = 0; xi < entry.exclude.length; xi++) {
            var xrel = entry.exclude[xi].replace(/\/+$/, "");
            var xdst = stage + "/" + xrel;
            if (!insideStage(xdst))
                fail(name + ": exclude " + xrel + " resolves outside the staging directory " +
                     "(a staged path is a symlink); refusing to delete there");
            if (/[*?]/.test(xrel)) {        /* a glob, e.g. web_server/ide/*.pid */
                run("sh", ["-c", "rm -rf " + q(stage) + "/" + xrel]);
                continue;
            }
            if (!fileExists(xdst)) continue;
            run("rm", ["-rf", xdst]);
            info("    excluded: " + xrel);
            staged = staged.filter(function (s) { return s !== xrel; });
        }
    }

    /* shared llama.cpp: on linux x86_64/arm64 a rampart-llamacpp_<v>.so links
       libllama.so.1 from modules/llamacpp-<v>/ beside it (langtools
       LT_SHARED_GGML).  skip-missing would happily package the module
       without that directory -- and every install of it would fail at
       require().  Refuse instead.  Static builds (mac, freebsd, armv7,
       windows) don't reference libllama.so.1 and need no directory. */
    for (var li = 0; li < staged.length; li++) {
        /* the single module (rampart-llamacpp.so) needs modules/llamacpp/; an
           older per-variant rampart-llamacpp_<v>.so needed modules/llamacpp-<v>/ */
        var lm = /^modules\/rampart-llamacpp(_[A-Za-z0-9_]+)?\.so$/.exec(staged[li]);
        if (!lm) continue;
        var ldir = lm[1] ? "modules/llamacpp-" + lm[1].substring(1) : "modules/llamacpp";
        if (staged.indexOf(ldir) >= 0) continue;
        var g = exec("grep", "-q", "-a", "libllama.so.1", SOURCE + "/" + staged[li]);
        if (g && g.exitStatus === 0)
            fail(name + ": " + staged[li] + " needs " + ldir + "/ (shared llama.cpp), which " +
                 (fileExists(SOURCE + "/" + ldir) ? "the package entry does not list" : "is missing from " + SOURCE));
    }

    /* symlinks
     *
     * A value is either a target name or an ARRAY of candidate targets
     * tried in order -- the first one that was actually staged wins.
     * That is how ONE manifest entry serves platforms with different
     * variant naming: rampart-llamacpp.so -> _cpu.so on the tiered
     * linux builds, -> _arm6.so on armv7 (where no _cpu is built, and
     * armv6 is the safe default for every Pi).
     *
     * Skip the symlink entirely if NO candidate was staged.  That is
     * the case on platforms where only the plain unsuffixed module is
     * built (FreeBSD, macOS, legacy raspi) -- the symlink would dangle,
     * and skipping it leaves the plain file (staged above) as the
     * canonical target.  Note the symlink is created AFTER the files
     * loop with `ln -sfn`, so on a platform that has both a plain
     * unsuffixed file and a suffixed variant, the link replaces the
     * staged plain file -- deliberately, so the chosen variant wins. */
    if (entry.symlinks && !WIN) {
        for (var lpath in entry.symlinks) {
            var cands = entry.symlinks[lpath];
            if (typeof cands === "string") cands = [cands];
            var dst = stage + "/" + lpath;
            var lastSlash = dst.lastIndexOf("/");
            var parent = (lastSlash > 0) ? dst.substring(0, lastSlash) : stage;
            /* a candidate is relative to the symlink's directory; resolve
               it to a stage-absolute path for the existence check. */
            var target = null;
            for (var ci = 0; ci < cands.length; ci++) {
                if (fileExists(parent + "/" + cands[ci])) { target = cands[ci]; break; }
            }
            if (target === null) {
                info("    skip symlink (no candidate staged): " + lpath +
                     " -> " + cands.join(" | "));
                continue;
            }
            /* ...except over THE shared-build module: on linux x86_64/arm64
               rampart-llamacpp.so / rampart-clip.so are the one real module
               (they link libllama.so.1 from modules/llamacpp/), not a stand-in
               for a variant -- a leftover old _cpu/_cuNN file must not
               replace it. */
            if (staged.indexOf(lpath) >= 0) {
                var sg = exec("grep", "-q", "-a", "libllama.so.1", dst);
                if (sg && sg.exitStatus === 0) {
                    info("    skip symlink (" + lpath + " is the shared-build module): -> " + target);
                    continue;
                }
            }
            run("mkdir", ["-p", parent]);
            /* `ln -sfn target dst` -- -s symlink, -f force, -n don't
               deref existing target dir */
            run("ln", ["-sfn", target, dst]);
            staged.push(lpath);
        }
    }

    /* bundle_so_deps: ldd-scan each .so in `files`, drop a copy of
       every non-base, non-already-bundled-by-installer transitive dep
       into lib/<SONAME> inside the staging dir.  Combined with the
       package's RPATH "$ORIGIN/../lib" on its .so, this means a user
       can install on a vanilla machine without an apt/pkg install of
       the heavy native libraries. */
    if (entry.bundle_so_deps) {
        var deps = collectSoDeps(stage, entry.files);
        if (deps.length) {
            run("mkdir", ["-p", stage + "/lib"]);
            deps.forEach(function (d) {
                var dst = stage + "/lib/" + d.soname;
                run("cp", ["-L", d.path, dst]);
                staged.push("lib/" + d.soname);
            });

            if (isMacOS()) {
                /* Build a soname-set of bundled libs for the path-rewriter. */
                var bundledSet = {};
                deps.forEach(function (d) { bundledSet[d.soname] = true; });

                /* Rewrite each bundled .dylib: id -> @rpath/<name>, deps
                   pointing to other bundled libs -> @rpath/<name>, add
                   @loader_path to its LC_RPATH, ad-hoc re-sign. */
                deps.forEach(function (d) {
                    macRewriteForBundle(stage + "/lib/" + d.soname,
                                        bundledSet, true);
                });
                /* Rewrite the package's own .so files so their references
                   to bundled libs go through @rpath as well.  RPATH for
                   the .so is supplied by cmake (INSTALL_RPATH
                   "@loader_path/../lib" on Apple). */
                entry.files.forEach(function (rel) {
                    if (!/\.(so|dylib)(\.[0-9.]+)?$/.test(rel)) return;
                    var p = stage + "/" + rel;
                    if (!fileExists(p)) return;
                    macRewriteForBundle(p, bundledSet, false);
                });
            } else {
                /* Linux / FreeBSD: patchelf each bundled lib's RPATH to
                   "$ORIGIN" so it finds its SIBLING libs in the same
                   directory.  Without this, libs built with a path-
                   specific RPATH (e.g. FreeBSD gcc14 libgfortran ->
                   /usr/local/lib/gcc14) fail to resolve their
                   DT_NEEDED on vanilla install targets. */
                deps.forEach(function (d) {
                    var dst = stage + "/lib/" + d.soname;
                    try { run("patchelf", ["--set-rpath", "$ORIGIN", dst]); }
                    catch (e) {
                        fail("patchelf failed on " + d.soname + ": " + e.message +
                             "\n  install with: apt install patchelf  (Debian)" +
                             "  /  pkg install patchelf  (FreeBSD)");
                    }
                });
            }
            info(sprintf("  bundled %d transitive .so deps into lib/", deps.length));
        }
    }

    /* bundle_gm_config: copy GraphicsMagick's .mgk config files
       (delegates.mgk, type.mgk, etc.) into share/graphicsmagick so
       rampart-graphicsmagick.so's init step can point
       MAGICK_CONFIGURE_PATH at <prefix>/share/graphicsmagick and the
       Wand APIs work on a vanilla install that doesn't have system
       GraphicsMagick at the build-host-baked path.
       Also covers macOS Homebrew's modules-Q16/{coders,filters} plugin
       layout -- Debian's GM statically links codecs but brew uses
       --with-modules.  Without bundling the plugins, "No decode delegate
       for this image format" on the target. */
    if (entry.bundle_gm_config) {
        var mgkSrc = null;
        /* GraphicsMagickWand-config --exec-prefix reports the install
           prefix (e.g. /usr, /opt/homebrew/opt/graphicsmagick).
           The config files live at <prefix>/lib/GraphicsMagick-<ver>/config/.
           Glob to find the version-suffixed dir. */
        var gmconf = ["GraphicsMagickWand-config", "GraphicsMagick-config"];
        var prefix = "";
        for (var ci = 0; ci < gmconf.length && !prefix; ci++) {
            try {
                var r = exec(gmconf[ci], "--exec-prefix");
                if (r && r.exitStatus === 0)
                    prefix = (r.stdout || "").replace(/\s+$/, "");
            } catch (e) {}
        }
        /* Two layouts to cover:
             Linux/FreeBSD: <prefix>/lib/GraphicsMagick-<ver>/config/
             macOS brew:    <prefix>/lib/GraphicsMagick/config/
                            (the version suffix lives on Cellar/.../<ver>/,
                            not on the GraphicsMagick dir). */
        var candidates = [];
        if (prefix) {
            candidates.push(prefix + "/lib/GraphicsMagick-*");
            candidates.push(prefix + "/lib/GraphicsMagick");
        }
        candidates.push("/usr/lib/GraphicsMagick-*",
                        "/usr/local/lib/GraphicsMagick-*",
                        "/opt/homebrew/opt/graphicsmagick/lib/GraphicsMagick-*",
                        "/opt/homebrew/opt/graphicsmagick/lib/GraphicsMagick");
        for (var di = 0; di < candidates.length && !mgkSrc; di++) {
            try {
                var hit = exec("sh", "-c",
                               "ls -d " + candidates[di] + "/config 2>/dev/null | head -1");
                if (hit && hit.exitStatus === 0) {
                    var p = (hit.stdout || "").replace(/\s+$/, "");
                    if (p && fileExists(p + "/delegates.mgk")) mgkSrc = p;
                }
            } catch (e) {}
        }
        if (!mgkSrc) {
            fail("bundle_gm_config: could not locate GraphicsMagick config dir " +
                 "(no */lib/GraphicsMagick-*/config/delegates.mgk on disk).  " +
                 "Install GraphicsMagick on the build host first.");
        }
        run("mkdir", ["-p", stage + "/share/graphicsmagick"]);
        run("sh", ["-c", "cp " + mgkSrc + "/*.mgk " + stage + "/share/graphicsmagick/"]);

        /* GraphicsMagick splits .mgk config files across TWO dirs on
           Homebrew (and the upstream layout):
             <prefix>/lib/GraphicsMagick/config/   -> delegates.mgk, type.mgk
             <prefix>/share/GraphicsMagick/config/ -> colors.mgk, log.mgk, modules.mgk
           Without modules.mgk, GM doesn't know which coder module handles
           PNG/JPEG/etc, and dies with "No decode delegate for this image
           format" even though the .so plugins are present.  Sniff for the
           share/ sibling and merge it in.  mgkSrc came from the lib/
           location (we required delegates.mgk to be there); compute the
           share/ peer from the GM exec-prefix the same way. */
        var shareCandidates = [];
        if (prefix) {
            shareCandidates.push(prefix + "/share/GraphicsMagick-*/config");
            shareCandidates.push(prefix + "/share/GraphicsMagick/config");
        }
        shareCandidates.push(
            "/usr/share/GraphicsMagick-*/config",
            "/usr/local/share/GraphicsMagick-*/config",
            "/opt/homebrew/opt/graphicsmagick/share/GraphicsMagick/config",
            "/opt/homebrew/opt/graphicsmagick/share/GraphicsMagick-*/config"
        );
        var mgkShareSrc = null;
        for (var sci = 0; sci < shareCandidates.length && !mgkShareSrc; sci++) {
            try {
                var sh = exec("sh", "-c",
                              "ls -d " + shareCandidates[sci] + " 2>/dev/null | head -1");
                if (sh && sh.exitStatus === 0) {
                    var sp = (sh.stdout || "").replace(/\s+$/, "");
                    if (sp && fileExists(sp)) mgkShareSrc = sp;
                }
            } catch (e) {}
        }
        if (mgkShareSrc) {
            /* cp -n so we don't clobber any .mgk that also exists in
               mgkSrc (lib config wins if there's overlap -- unlikely
               but defensive). */
            run("sh", ["-c", "cp -n " + mgkShareSrc + "/*.mgk " +
                             stage + "/share/graphicsmagick/ 2>/dev/null || true"]);
            info("  merged GM share-config from " + mgkShareSrc);
        }

        /* If GM was built with dynamic codec/filter modules (brew's
           default on macOS; some Linux distros do too), the plugin .so
           files live in a sibling modules-Q16/ next to config/.  Bundle
           the whole subtree so GM can dlopen png.so, jpeg.so, etc. */
        var modulesSrc = mgkSrc.replace(/\/config$/, "/modules-Q16");
        var hasModules = false;
        try {
            var ms = stat(modulesSrc);
            hasModules = !!(ms && ms.isDirectory);
        } catch (e) {}
        if (hasModules) {
            run("cp", ["-R", modulesSrc, stage + "/share/graphicsmagick/"]);
            /* Strip libtool .la descriptor files.  Each .la has the
               build host's libdir hardcoded (e.g. /opt/homebrew/Cellar/
               graphicsmagick/1.3.46/lib/GraphicsMagick/modules-Q16/
               coders) which obviously doesn't exist on the target.
               libltdl tries to load <hardcoded-libdir>/<dlname>.so,
               fails, and reports "png.la: file not found" -- referring
               to the .la metadata path it was processing, not the .la
               file existence.  ltdl falls back to dlopen'ing the .so
               directly when no .la is present, which is what we want.
               Every major distro strips .la files for this reason. */
            run("sh", ["-c",
                "find " + stage + "/share/graphicsmagick/modules-Q16 " +
                "-name '*.la' -delete"]);
            info("  bundled GraphicsMagick modules-Q16/ (codec+filter plugins, .la stripped)");

            /* On macOS, each plugin .so links libGraphicsMagick-Q16.dylib
               + various format libs (libpng, libjpeg, libtiff, libwebp,
               etc.) by absolute /opt/homebrew/... path.  Two-step fix:
               (1) walk plugin deps so the format libs only used by
                   plugins (and not by the main libGraphicsMagick) get
                   bundled into lib/.  Without this, libjpeg lives nowhere
                   on the target and png.so fails to dlopen -> GM reports
                   "No decode delegate" for the format that plugin handles.
               (2) Rewrite each plugin .so to point at @rpath/<soname>
                   for the bundled libs, and add an LC_RPATH back to the
                   bundled lib/ dir so dlopen resolution finds them.
               Run errors NOT caught silently any more -- a swallowed
               install_name_tool failure cost us a full day's debugging. */
            if (isMacOS() && entry.bundle_so_deps) {
                /* Get the list of plugin .so paths (stage-relative for
                   collectSoDeps). */
                var pluginsList = exec("sh", "-c",
                    "cd " + stage + " && find share/graphicsmagick/modules-Q16 " +
                    "-type f -name '*.so'");
                var pluginPaths = [];
                if (pluginsList && pluginsList.exitStatus === 0) {
                    (pluginsList.stdout || "").split(/\n+/).forEach(function (p) {
                        if (p) pluginPaths.push(p);
                    });
                }

                /* Step 1: collect plugin transitive deps.  Same machinery
                   as main bundle_so_deps; new sonames get cp + rewritten +
                   re-signed.  Skip anything already in stage/lib. */
                var alreadyBundled = {};
                try {
                    var libs0 = readdir(stage + "/lib");
                    if (libs0) libs0.forEach(function (n) {
                        if (n !== "." && n !== "..") alreadyBundled[n] = true;
                    });
                } catch (e) {}
                var pluginDeps = collectSoDeps(stage, pluginPaths);
                var bundledSet = {};
                Object.keys(alreadyBundled).forEach(function (n) { bundledSet[n] = true; });
                pluginDeps.forEach(function (d) {
                    if (alreadyBundled[d.soname]) return;   /* main pass already got it */
                    var dst = stage + "/lib/" + d.soname;
                    run("cp", ["-L", d.path, dst]);
                    bundledSet[d.soname] = true;
                    staged.push("lib/" + d.soname);   /* tar command reads staged[] */
                    info("    extra plugin dep bundled: " + d.soname);
                });
                /* Rewrite each newly-bundled lib's own refs to match the
                   updated bundledSet. */
                pluginDeps.forEach(function (d) {
                    if (alreadyBundled[d.soname]) return;
                    macRewriteForBundle(stage + "/lib/" + d.soname, bundledSet, true);
                });
                /* Step 2: now rewrite every plugin against the full
                   bundledSet.  Errors NOT swallowed -- we want to see
                   install_name_tool / codesign failures. */
                pluginPaths.forEach(function (rel) {
                    var p = stage + "/" + rel;
                    macRewriteForBundle(p, bundledSet, false);
                    /* Each plugin is at share/graphicsmagick/modules-Q16/<sub>/<name>.so;
                       relative to the plugin's dir, the bundled lib/ is
                       ../../../../lib (share→graphicsmagick→modules-Q16→<sub>→up
                       four levels to <prefix>, then into lib). */
                    run("install_name_tool",
                        ["-add_rpath", "@loader_path/../../../../lib", p]);
                    run("codesign", ["--force", "-s", "-", p]);
                });
                info("  rewrote " + pluginPaths.length + " plugins, bundled " +
                     pluginDeps.filter(function (d) { return !alreadyBundled[d.soname]; }).length +
                     " plugin-only libs");
            }
        }

        /* List what got copied so the manifest knows.  Same dedupe path
           the rest of staged uses.  Includes both *.mgk and every file
           under modules-Q16/ if present. */
        try {
            var listed = exec("sh", "-c",
                              "cd " + stage + " && find share/graphicsmagick -type f");
            if (listed && listed.exitStatus === 0) {
                (listed.stdout || "").split(/\n+/).forEach(function (f) {
                    if (f) staged.push(f);
                });
            }
        } catch (e) {}
        info("  bundled GraphicsMagick config from " + mgkSrc);
    }

    var hash = null;
    if (MANIFEST) {
        hash = treeHash(stage, entry);
        if (unchanged(name, entry, hash)) {
            run("rm", ["-rf", stage]);
            return null;
        }
    }
    /* in manifest mode, named once its sha256 is known (below) */
    var tarball = OUTDIR + "/" + (MANIFEST ? name + ".building.tar.gz"
                                           : suffixedName(name, "tar.gz",
                                                          entry.arch === "dep", "tar.gz"));
    /* dedupe paths so tar doesn't warn about double-archive */
    var seen = {};
    var unique = [];
    for (var si = 0; si < staged.length; si++)
        if (!seen[staged[si]]) { seen[staged[si]] = 1; unique.push(staged[si]); }

    /* (GNU tar reads "C:/..." as a host name without --force-local) */
    run("sh", ["-c", "cd " + q(stage) + " && tar " + (WIN ? "--force-local " : "") +
               "-czf " + q(tarball) + " " + unique.join(" ")]);
    if (MANIFEST) {
        var tsha = sha256File(tarball);
        var named = OUTDIR + "/" + hashedName(name, entry, "tar.gz", tsha);
        rename(tarball, named);
        tarball = named;
        recordComponent(name, entry, hash, tarball, tsha);
    } else
        run("sh", ["-c", "cd " + q(OUTDIR) + " && sha1sum " +
                   basename(tarball) + " > " + basename(tarball) + ".sha1"]);

    run("rm", ["-rf", stage]);
    info(sprintf("  built  %-50s (%d bytes, %d entries)",
                 basename(tarball), stat(tarball).size, unique.length));
    return tarball;
}

/* ---------- iterate ---------- */

var counts = { bundle: 0, so: 0, js: 0, tar: 0, skip: 0 };
var produced = [];

info("Producing packages for " + VERSION + " on " + OS);
info("Source: " + SOURCE);
info("Output: " + OUTDIR);
info("");

for (var name in packages) {
    var entry = forPlatform(packages[name]);

    if (entry.in_bundle) {
        /* in manifest mode, an in-bundle entry with files is a core
           component, published as a tar.gz for `rampart --upgrade` */
        if (!MANIFEST || !entry.files) {
            counts.bundle++;
            continue;
        }
        if (entry.platforms && !entry.platforms.test(OS)) continue;   /* e.g. windows-runtime */
        entry = cleanEntry(entry);
        entry.kind = "tar.gz";
    }

    /* `platforms` names the ONLY platforms an entry is built for (the
       cuNN langtools variants, arm8a).  It must be honoured HERE, not
       just by rampart-install.js on the install side, because the
       any-file-present test in buildTarball() is far too weak to reject
       a wrong-platform variant on its own: every langtools variant also
       lists rampart-sentencepiece.so, rampart-models.js, clip-test.js
       and test_images/, and those exist on every platform.  So without
       this check an x86_64 run happily emits a ~600 KB
       rampart-langtools-arm8a package holding no arm8a binaries at all
       -- and a 2_17 run does the same for cu12/cu13.  Publishing one is
       worse than useless: installing it strips the unsuffixed langtools
       symlinks (preExtract removes them, and the tarball has none to
       restore) and breaks a working install. */
    if (entry.platforms && !entry.platforms.test(OS)) {
        info("[" + name + "]");
        info("  SKIP (not built for " + OS + ")");
        counts.skip++;
        continue;
    }

    info("[" + name + "]");
    var artifact = null;

    if (MANIFEST) {
        entry._version = componentVersion(name, entry);
        var have = (entry.files || []).some(function (f) {
            return fileExists(sourceOf(entry, f.replace(/\/+$/, "")));
        });
        if (!entry._version) {
            if (have) VERSION_ERRORS.push(name + " has no version: add RP_MODULE_VERSION to its " +
                                          "main file, or version: to its packages.js entry");
            entry._version = "0.0.0";
        } else if (entry._version.split(".").slice(0, 2).join(".") !== MINOR) {
            VERSION_ERRORS.push(name + " is version " + entry._version + ", not made for " + MINOR);
        }
    }

    if (entry.kind === "so") {
        artifact = copySingle(name, entry, "so");
        if (artifact) counts.so++;
        else counts.skip++;
    } else if (entry.kind === "js") {
        artifact = copySingle(name, entry, "js");
        if (artifact) counts.js++;
        else counts.skip++;
    } else if (entry.kind === "tar.gz") {
        artifact = buildTarball(name, entry);
        if (artifact) counts.tar++;
        else counts.skip++;
    } else {
        info("  WARN: unknown kind " + entry.kind);
        counts.skip++;
    }

    if (artifact) produced.push(artifact);

    if (MANIFEST && !artifact) {
        if (COMPONENTS[name]) {
            counts.unchanged = (counts.unchanged || 0) + 1;
            counts.skip--;
        } else if (PREV[name]) {
            /* sources absent on this build host: keep what is published */
            COMPONENTS[name] = PREV[name];
            info("  keeping the published " + PREV[name].file);
        }
    }
}

printf("\nSummary:\n");
printf("  in_bundle (no artifact):  %d\n", counts.bundle);
printf("  .so packages produced:     %d\n", counts.so);
printf("  .js packages produced:     %d\n", counts.js);
printf("  .tar.gz packages produced: %d\n", counts.tar);
if (MANIFEST)
    printf("  unchanged (not rebuilt):   %d\n", counts.unchanged || 0);
printf("  skipped (sources missing): %d\n", counts.skip);
printf("\n%d artifacts in %s\n", produced.length, OUTDIR);

if (MANIFEST && VERSION_ERRORS.length) {
    fprintf(stderr, "\nERROR: versions need fixing before this can be published:\n");
    VERSION_ERRORS.forEach(function (e) { fprintf(stderr, "  %s\n", e); });
    process.exit(1);
}

if (MANIFEST) {
    /* the release is the highest version of any component */
    var release = "0.0.0";
    for (var cn in COMPONENTS)
        if (versionCmp(COMPONENTS[cn].version, release) > 0) release = COMPONENTS[cn].version;
    var manifest = {
        schema:     1,
        release:    release,
        minor:      MINOR,
        platform:   OS,
        channel:    CHANNEL,
        base:       BASE_URL,
        generated:  new Date().toISOString(),
        components: COMPONENTS
    };
    fwrite(MANIFEST_OUT, JSON.stringify(manifest, null, 1) + "\n");
    printf("manifest: %s (release %s, %d components)\n", MANIFEST_OUT, release,
           Object.keys(COMPONENTS).length);
}
