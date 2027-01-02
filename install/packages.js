/*
 * install/packages.js -- the single source of truth for what rampart
 * distributes.  Consumed by both:
 *
 *   - mkrp               : Internal tool, not distributed. Walks the list,
                           builds the right artifact
 *                         (single .so / .js / .tar.gz) for each entry,
 *                         sha1sum's it, and uploads to:
 *                         rampart.dev/downloads/rampart-<ver>/<plat>/packages/
 *
 *   - rampart --install  : reads the entry for the requested package and
 *                         either downloads a single file or downloads +
 *                         extracts a tarball under <prefix>/.
 *                         The runtime gets <plat> from
 *                         rampart.buildPlatform.split(";")[0].trim() --
 *                         which means `rampart --install` MUST refuse
 *                         to run unless buildPlatform carries an
 *                         official "NAME;..." prefix (i.e. the binary
 *                         came from a build that was registered for
 *                         distribution).  A vanilla self-build whose
 *                         buildPlatform is bare `uname -a` won't have
 *                         matching artifacts on the server.
 *
 *
 * SCHEMA (per entry, keyed by package name)
 * -----------------------------------------
 * {
 *     in_bundle : true                // (1)
 *
 *     kind      : "so" | "js" | "tar.gz"   // single-file or archive
 *     arch      : "dep" | "indep"          // does file content vary by
 *                                          // build platform?
 *     files     : [ <path>, ... ]          // (2)
 *     symlinks  : { <linkpath>: <target> } // optional, for tar.gz
 *     deps      : [ <pkgname>, ... ]       // optional; documentation
 *                                          // only -- no auto-resolve
 *                                          // until later
 *     notes     : "..."                    // optional free-text
 *     win       : { ... }                  // (3)
 *     version   : "0.8.1"                  // (4)
 * }
 *
 *  (4) The component's own version, for components that are not a module
 *      carrying RP_MODULE_VERSION in its main file (the first .so or .js
 *      in `files`).  The binary's comes from version.h.  Bump it, to the
 *      next release number, when the component changes: mkrp refuses to
 *      publish a changed component whose version did not go up.
 *
 *  (1) in_bundle entries are listed for completeness so the build script
 *      and the runtime both know "this is real, already present, don't
 *      try to fetch it".  No other fields are required.
 *
 *  (2) Paths are relative to <prefix>/ (which is /usr/local/rampart on
 *      official installs).  A trailing `/` means "the whole subtree".
 *      Symlinks present in the source tree are archived as symlinks
 *      (tar's default behavior).
 *
 *  (3) Native Windows (platform windows-*) differs in file names: programs
 *      end in .exe, the DLLs a module needs sit in bin/ beside
 *      rampart.exe (or beside the module), and there are no symbolic
 *      links.  The fields of `win` replace the entry's own there; `add`
 *      appends to `files` instead.  `symlinks` is honoured by copying:
 *      rampart --install copies the target over the link's name.
 *
 *
 * ARTIFACT NAMING ON THE SERVER
 * -----------------------------
 * With a manifest (build-packages.js --manifest, the normal mkrp flow):
 *   <plat>/manifest.json                               every component's file,
 *                                                      version and sha256
 *   <plat>/files/<pkg>-<ver>-<hash>[-<plat>].<ext>      never overwritten
 * In-bundle entries with `files` are published too, as tar.gz, so that
 * `rampart --upgrade` can replace them.
 *
 * Without a manifest (older installs, Windows):
 *   <plat>/packages/<pkg>-<ver>-<plat>.{so,tar.gz}    (arch: "dep")
 *   <plat>/packages/<pkg>-<ver>.js                    (arch: "indep")
 *   <plat>/packages/<pkg>-<ver>.tar.gz                (arch: "indep")
 *   <plat>/packages/<file>.sha1                       (one per artifact)
 *
 * The runtime tries .so, .js, .tar.gz in that order if the manifest
 * entry's `kind` is missing -- but the official channel always sets
 * `kind` so this fallback only matters for community-added packages.
 */

module.exports = {

    /* =============================================================
     * Packages shipped inside the installer bundle.  No separate
     * artifact is produced; rampart --install treats these as
     * "already installed" and silently skips them.
     * ============================================================= */

    /* `files` on an in_bundle entry makes it a core component: published
       on its own (as a tar.gz) so that `rampart --upgrade` can replace it.
       `from` maps an installed path to a different source path. */
    "rampart":            { in_bundle: true, files: ["bin/rampart"],
                            win:   { files: ["bin/rampart.exe"] },
                            notes: "the rampart executable" },
    "texis-tools":        { in_bundle: true, version: "0.8.4",
                            files: ["bin/addtable", "bin/backref", "bin/kdbfchk",
                                    "bin/metamorph", "bin/rex", "bin/texislockd",
                                    "bin/tsql"],
                            win:   { files: ["bin/addtable.exe", "bin/backref.exe", "bin/kdbfchk.exe",
                                             "bin/metamorph.exe", "bin/rex.exe", "bin/texislockd.exe",
                                             "bin/tsql.exe"] },
                            notes: "texis command-line tools" },
    "installer-tools":    { in_bundle: true, version: "0.8.3",
                            files: ["bin/rampart-install.js", "bin/rampart-uninstall.js"],
                            from:  { "bin/rampart-install.js":   "install/rampart-install.js",
                                     "bin/rampart-uninstall.js": "install/uninstall.js" },
                            win:   { files: ["bin/rampart-install.js", "bin/rampart-uninstall.js",
                                             "bin/rampart-path.ps1"],
                                     from:  { "bin/rampart-install.js":   "install/rampart-install.js",
                                              "bin/rampart-uninstall.js": "install/uninstall_win.js",
                                              "bin/rampart-path.ps1":     "install/rampart-path.ps1" } },
                            notes: "rampart --install / --upgrade and the uninstaller" },
    /* what Windows cannot take from the system: the OpenMP runtime that
       rampart-sql and tsql use, the CA bundle and the time-zone data */
    "windows-runtime":    { in_bundle: true, version: "0.8.0", platforms: /^windows-/,
                            files: ["bin/libomp.dll", "etc/ca-bundle.crt", "share/zoneinfo/"],
                            notes: "Windows runtime files" },
    "licenses":           { in_bundle: true, version: "0.8.5",
                            files: ["licenses/", "LICENSE", "LICENSE-tsal.txt"],
                            exclude: ["licenses/rampart-license.txt",
                                      "licenses/rampart-sql-license.txt"] },
    "rampart-cmark":      { in_bundle: true, files: ["modules/rampart-cmark.so"] },
    "rampart-crypto":     { in_bundle: true, files: ["modules/rampart-crypto.so"] },
    "rampart-curl":       { in_bundle: true, files: ["modules/rampart-curl.so"] },
    "rampart-html":       { in_bundle: true, files: ["modules/rampart-html.so"] },
    "rampart-lmdb":       { in_bundle: true, files: ["modules/rampart-lmdb.so"] },
    "rampart-net":        { in_bundle: true, files: ["modules/rampart-net.so"],
                            notes: "internally loads rampart-crypto" },
    "rampart-server":     { in_bundle: true, files: ["modules/rampart-server.so"],
                            notes: "internally loads rampart-crypto" },
    "rampart-sql":        { in_bundle: true, files: ["modules/rampart-sql.so"],
                            notes: "soft-requires rampart-llamacpp only" +
                                   " for vector-embedding SQL paths;" +
                                   " throws when used without it" },
    "rampart-totext":     { in_bundle: true, files: ["modules/rampart-totext.so"],
                            notes: "embeds require('rampart-cmark')" +
                                   " and require('rampart-html');" +
                                   " both bundled" },
    "rampart-sqlUpdate":  { in_bundle: true, files: ["modules/rampart-sqlUpdate.js"] },
    "rampart-webserver":  { in_bundle: true, files: ["modules/rampart-webserver.js"] },
    "babel":              { in_bundle: true, version: "0.8.0", files: ["modules/babel.js"] },
    "babel-polyfill":     { in_bundle: true, version: "0.8.0", files: ["modules/babel-polyfill.js"] },
    /* web_server/ (starter site + Mini IDE + docs) ships in the bundle.
       Only the Mini IDE is a core component: upgrades never touch the
       site scaffolding, which may by then be the user's own site. */
    "web-server":         { in_bundle: true, version: "0.8.5",
                            files: ["web_server/ide/", "web_server/mini-ide-conf.js",
                                    "web_server/start-mini-ide.sh"],
                            exclude: ["web_server/ide/html/docs", "web_server/ide/data/docs",
                                      "web_server/ide/data/ide-settings.json",
                                      "web_server/ide/*.pid"],
                            notes: "starter site, Mini IDE and docs" },

    /* =============================================================
     * Single-file .so packages (arch-dependent)
     * ============================================================= */

    "rampart-redis": {
        kind:  "so",
        arch:  "dep",
        files: ["modules/rampart-redis.so"],
        notes: "Redis client"
    },

    "rampart-robots": {
        kind:  "so",
        arch:  "dep",
        files: ["modules/rampart-robots.so"],
        notes: "robots.txt parser"
    },

    "rampart-auth": {
        kind:  "so",
        arch:  "dep",
        files: ["modules/rampart-auth.so"],
        deps:  ["rampart-server"],
        notes: "HTTP auth helpers for rampart-server"
    },

    "rampart-whatwg": {
        kind:  "so",
        arch:  "dep",
        files: ["modules/rampart-whatwg.so"],
        notes: "WHATWG globals (Blob, File, URL, fetch, etc.)"
    },

    "rampart-intl": {
        kind:  "so",
        arch:  "dep",
        files: ["modules/rampart-intl.so"],
        notes: "Intl/ICU globals (Collator, DateTimeFormat, ...)"
    },

    "rampart-treesitter": {
        kind:  "so",
        arch:  "dep",
        files: ["modules/rampart-treesitter.so"],
        notes: "Tree-sitter language parsers (syntax, ASTs)"
    },

    /* =============================================================
     * Single-file .js packages (arch-independent)
     * ============================================================= */

    "rampart-email": {
        kind:  "js",
        arch:  "indep",
        files: ["modules/rampart-email.js"],
        deps:  ["rampart-curl", "rampart-net"],
        notes: "SMTP send helper, with built-in Gmail support"
    },

    "rampart-llm": {
        version: "0.8.0",
        kind:  "js",
        arch:  "indep",
        files: ["modules/rampart-llm.js"],
        deps:  ["rampart-curl"],
        notes: "LLM client (llamacpp, Ollama, OpenAI, Anthropic)"
    },

    "rampart-chromeview": {
        version: "0.8.5",
        kind:  "js",
        arch:  "indep",
        files: ["modules/rampart-chromeview.js"],
        deps:  ["rampart-curl", "rampart-net"],
        notes: "Puppeteer-compatible headless Chrome control"
    },

    /* =============================================================
     * Tarball packages (arch-dependent)
     * ============================================================= */

    "rampart-almanac": {
        kind:  "tar.gz",
        arch:  "dep",
        files: ["modules/rampart-almanac.so",
                "modules/rampart-date-holidays.js",
                "modules/rampart-open-meteo.js",
                /* Maintenance tool: rebuilds rampart-date-holidays.js
                   from the latest npm `date-holidays`.  A NODE script
                   (needs npm + esbuild), so it is NOT a rampart module
                   and never gets require()d -- it ships here so almanac
                   users can refresh holiday data themselves, and is
                   excluded from the core tarball. */
                "modules/node-update-date-holidays.js"],
        deps:  ["rampart-curl", "rampart-lmdb"],
        notes: "Sun/moon/planet, holidays, Open-Meteo weather"
    },

    "rampart-graphicsmagick": {
        kind:  "tar.gz",
        arch:  "dep",
        /* The module opens the system's GraphicsMagick if there is one,
           else lib/libGraphicsMagick-rampart.so: GraphicsMagick built with
           rampart (extern/graphicsmagick), with no GPL or LGPL code. */
        files: ["modules/rampart-graphicsmagick.so",
                "modules/rampart-gm.js",
                "lib/libGraphicsMagick-rampart.so",
                "lib/graphicsmagick-rampart/"],
        /* Windows: the official GraphicsMagick DLLs, installed separately */
        win:   { files: ["modules/rampart-graphicsmagick.so",
                         "modules/rampart-gm.js"] },
        notes: "Image processing (GraphicsMagick Wand API; its own GraphicsMagick included, the system's used if installed)"
    },

    "rampart-iroh": {
        version: "0.8.0",
        kind:  "tar.gz",
        arch:  "dep",
        files: ["modules/rampart-iroh.so",
                "bin/iroh-webproxy"],
        win:   { files: ["modules/rampart-iroh.so",
                         "bin/iroh-webproxy.exe"] },
        notes: "Iroh p2p: docs, blobs, gossip + iroh-webproxy"
    },

    /* Two shapes, depending on who built it.  The Linux docker ovens ship
       both WebKitGTK variants plus rampart-webview.js, which picks one at
       first require() -- the host's WebKit is not known at install time.
       macOS, FreeBSD and native Linux builds ship a plain .so and no .js.
       Listing every name is safe: files that are not staged are skipped,
       and the oven install removes the unsuffixed .so so the picker can
       never be shadowed. */
    "rampart-webview": {
        version: "0.8.0",
        kind:  "tar.gz",
        arch:  "dep",
        files: ["modules/rampart-webview.so",
                "modules/rampart-webview_wk40.so",
                "modules/rampart-webview_wk41.so",
                "modules/rampart-webview.js"],
        notes: "Native webview (webview/webview) + JavaScriptCore"
    },

    "rampart-nodeshim": {
        kind:  "tar.gz",
        arch:  "dep",
        files: ["modules/rampart-nodeshim.so",
                /* core node-shim modules (all relative to <prefix>/) */
                "modules/assert.js",
                "modules/async_hooks.js",
                "modules/buffer.js",
                "modules/child_process.js",
                "modules/console.js",
                "modules/constants.js",
                "modules/crypto.js",
                "modules/diagnostics_channel.js",
                "modules/dns.js",
                "modules/events.js",
                "modules/fs.js",
                "modules/http.js",
                "modules/http2.js",
                "modules/https.js",
                "modules/module.js",
                "modules/net.js",
                "modules/os.js",
                "modules/path.js",
                "modules/perf_hooks.js",
                "modules/process.js",
                "modules/punycode.js",
                "modules/puppeteer-extras.js",
                "modules/querystring.js",
                "modules/readline.js",
                "modules/repl.js",
                "modules/stream.js",
                "modules/string_decoder.js",
                "modules/timers.js",
                "modules/tls.js",
                "modules/tty.js",
                "modules/url.js",
                "modules/util.js",
                "modules/v8.js",
                "modules/vm.js",
                "modules/worker_threads.js",
                "modules/zlib.js",
                /* helper-subdir trees */
                "modules/assert/",
                "modules/dns/",
                "modules/fs/",
                "modules/path/",
                "modules/stream/",
                "modules/timers/",
                "modules/util/"],
        notes: "Node.js compatibility layer (fs/path/events/...)"
    },

    "rampart-python": {
        kind:  "tar.gz",
        arch:  "dep",
        files: ["modules/rampart-python.so",
                "modules/python/",        /* entire Python 3.11 runtime */
                "bin/pip3r",              /* self-locating wrapper script (src/pip3r) */
                "bin/python3r"],          /* self-locating wrapper script (src/python3r) */
        symlinks: {
            /* rampart-python.c hard-codes PYTHONHOME=<modules_dir>/python3-lib;
               on the build host that's a symlink into python/lib/python3.11.
               Recreate it on the install target. */
            "modules/python3-lib": "python/lib/python3.11"
        },
        /* the runtime DLLs sit beside rampart.exe; the wrappers are .cmd */
        win: {
            files: ["modules/rampart-python.so",
                    "modules/python/",
                    "bin/python311.dll",
                    "bin/python3.dll",
                    "bin/vcruntime140.dll",
                    "bin/vcruntime140_1.dll",
                    "bin/pip3r.cmd",
                    "bin/python3r.cmd"],
            symlinks: null
        },
        notes: "Embedded Python 3.11 runtime + pip"
    },

    "rampart-langtools": {
        version: "0.8.3",
        kind:  "tar.gz",
        arch:  "dep",
        /* CPU (universal) langtools.  Per-platform naming:
             tiered linux (x86_64/arm64): _cpu suffix
             linux-2_28-armv7l:           _arm6 -- the ARMv6 build is the
                                          default here because ONE armv7
                                          package serves every 32-bit Pi,
                                          and only armv6 runs on all of
                                          them (Pi Zero/1 = armv6, Pi 2 =
                                          armv7-a, Pi 3+ = armv8).  The
                                          faster armv8-a build ships as
                                          the separate
                                          `rampart-langtools-arm8a`
                                          variant, exactly like the cuNN
                                          variants: install it explicitly
                                          and it re-points the symlinks.
             mac/freebsd/raspi (legacy):  plain unsuffixed
           build-packages.js skips files that aren't present, and a
           symlink value may be an ARRAY of candidate targets (first one
           staged wins) -- so the union of every naming form is safe
           here and one entry serves all platforms. */
        files: ["modules/rampart-faiss_cpu.so",
                "modules/rampart-faiss_arm6.so",
                "modules/rampart-faiss.so",
                "modules/rampart-llamacpp_cpu.so",
                "modules/rampart-llamacpp_arm6.so",
                "modules/rampart-llamacpp.so",
                "modules/rampart-clip_cpu.so",
                "modules/rampart-clip_arm6.so",
                "modules/rampart-clip.so",
                /* linux x86_64/arm64: the shared llama.cpp core THE one
                   rampart-llamacpp.so / rampart-clip.so link (langtools
                   LT_SHARED_GGML): libllama/libggml/libmtmd, the dlopen'd
                   libggml-cpu-<isa>.so tiers and llama-server.  The cuNN
                   packages add only a modules/llamacpp-cuNN/ GPU backend,
                   picked at runtime.  Trailing / -> whole dir with its
                   soname symlinks.  macOS and FreeBSD (static ggml) ship only
                   a static llama-server here (langtools LT_STATIC_SERVER).
                   armv7 has none (by choice); skip-missing drops the dir
                   there. */
                "modules/llamacpp/",
                "modules/rampart-sentencepiece.so",
                /* rampart-onnx: ONE CPU-floor module (static ONNX
                   Runtime) + its JS model catalog.  Not variant-
                   specific -- ships in every langtools package.  GPU
                   acceleration comes from the sibling onnx-cuNN/ dirs
                   added to the cu12/cu13 packages, which rampart-onnx.so
                   auto-discovers by its own location.  Not built on the
                   2_17 tier or armv7; skip-missing drops it there. */
                "modules/rampart-onnx.so",
                "modules/rampart-models.js",
                /* rampart-ocr: one unsuffixed module like onnx, binding
                   rampart-onnx at require() time.  Not built on 2_17 or
                   armv7; skip-missing drops it there. */
                "modules/rampart-ocr.so",
                /* clip's and ocr's tests + their document corpora.
                   Shipped in EVERY langtools variant (same rule as
                   sentencepiece/onnx) so a lone --install of any one
                   variant is self-contained and the tests are runnable.
                   Skip-missing drops them where the module isn't built. */
                "test/llamacpp-test.js",
                "test/faiss-test.js",
                "test/onnx-test.js",
                "test/clip-test.js",
                "test/test_images/",
                "test/ocr-test.js",
                "test/test_docs/"],
        /* first candidate that got staged wins: _cpu on the tiered linux
           builds, _arm6 on armv7, and neither on mac/freebsd/legacy-raspi
           (where the plain unsuffixed file stays canonical). */
        symlinks: {
            "modules/rampart-faiss.so":    ["rampart-faiss_cpu.so",
                                            "rampart-faiss_arm6.so"],
            "modules/rampart-llamacpp.so": ["rampart-llamacpp_cpu.so",
                                            "rampart-llamacpp_arm6.so"],
            "modules/rampart-clip.so":     ["rampart-clip_cpu.so",
                                            "rampart-clip_arm6.so"]
        },
        /* Windows: the unsuffixed modules are the CPU build themselves.
           faiss imports OpenBLAS; onnx uses Microsoft's onnxruntime.dll,
           which sits beside the module. */
        win: {
            add: ["bin/libopenblas.dll",
                  "modules/onnxruntime.dll",
                  "modules/onnxruntime-license/"],
            symlinks: null
        },
        notes: "Local LLM + vector search + CLIP + ONNX embeddings (CPU build)"
    },

    /* armv8-a langtools for 32-bit ARM -- the opt-in speed upgrade over
       the armv6 build the default package installs.  Same shape as the
       cuNN variants: it ships its own suffixed .so files plus symlinks
       that re-point the unsuffixed names at them, and `--install all`
       skips it so the safe default is never silently replaced.
       ONLY for a Pi 3 or newer (Cortex-A53/A72/A76 -- `grep Features
       /proc/cpuinfo` shows `crc32`).  On a Pi Zero/1 (armv6) or a Pi 2
       (Cortex-A7, armv7-a) these modules will die with SIGILL/"Illegal
       instruction" the first time a kernel runs.  Built only on the
       armv7 platform, so `--install` on any other platform simply finds
       no such package. */
    "rampart-langtools-arm8a": {
        version: "0.8.3",
        kind:  "tar.gz",
        arch:  "dep",
        files: ["modules/rampart-faiss_arm8a.so",
                "modules/rampart-llamacpp_arm8a.so",
                "modules/rampart-clip_arm8a.so",
                "modules/rampart-sentencepiece.so",
                "modules/rampart-models.js",
                "test/llamacpp-test.js",
                "test/faiss-test.js",
                "test/onnx-test.js",
                "test/clip-test.js",
                "test/test_images/"],
        platforms: /^linux-[^-]+-armv7l$/,
        symlinks: {
            "modules/rampart-faiss.so":    "rampart-faiss_arm8a.so",
            "modules/rampart-llamacpp.so": "rampart-llamacpp_arm8a.so",
            "modules/rampart-clip.so":     "rampart-clip_arm8a.so"
        },
        notes: "Langtools built for armv8-a (Pi 3+ only; default package is armv6)"
    },

    /* CUDA-accelerated langtools.  Three per-runtime variants -- pick
       the one matching the libcudart.so.<N> already on the host.
       Built only for linux-*-x86_64 tiers; the `platforms` regex on each
       keeps them out of --list and refuses them on other platforms. */
    "rampart-langtools-cu11": {
        version: "0.8.3",
        kind:  "tar.gz",
        arch:  "dep",
        /* onnx has no cu11 GPU runtime -- cu11 carries the CPU-floor
           rampart-onnx.so (+ models.js) so a lone --install of this
           variant is self-contained; onnx just runs on CPU here. */
        files: ["modules/rampart-faiss_cu11.so",
                /* linux: THE one module + the shared core (see the CPU
                   entry), so this package is complete on its own */
                "modules/rampart-llamacpp.so",
                "modules/rampart-clip.so",
                "modules/llamacpp/",
                "modules/llamacpp-cu11/",   /* GPU backend, see cu12 */
                "modules/rampart-sentencepiece.so",
                "modules/rampart-onnx.so",
                "modules/rampart-models.js",
                "modules/rampart-ocr.so",
                "test/llamacpp-test.js",
                "test/faiss-test.js",
                "test/onnx-test.js",
                "test/clip-test.js",
                "test/test_images/",
                "test/ocr-test.js",
                "test/test_docs/"],
        /* x86_64 ONLY -- unlike cu12/cu13 there is no ARM cu11.  The ARM
           CUDA-11 build would bake SASS for sm_72/sm_87 (Xavier/Orin --
           Jetson iGPUs) while being compiled against CUDA 11.8, and no
           JetPack ever shipped 11.8 (JP4=10.2, JP5=11.4, JP6=12.6 ->
           cu12, JP7=13 -> cu13), so its driver floor can never be met on
           the only hardware it targets.  ARM GPU boxes use cu12/cu13. */
        /* 2_28 only: the 2_17 tier no longer gets CUDA builds (an old
           2_17 cu11 build may still be installed there; it is not
           packaged).  cu11 is being phased out altogether. */
        platforms: /^linux-2_28-x86_64$/,
        symlinks: {
            "modules/rampart-faiss.so":    "rampart-faiss_cu11.so",
            "modules/rampart-llamacpp.so": "rampart-llamacpp_cu11.so",
            "modules/rampart-clip.so":     "rampart-clip_cu11.so"
        },
        notes: "Langtools, CUDA 11 faiss/llamacpp/clip; onnx CPU (linux-*-x86_64 only)"
    },

    "rampart-langtools-cu12": {
        version: "0.8.3",
        kind:  "tar.gz",
        arch:  "dep",
        /* GPU onnx: the sibling modules/onnx-cu12/ runtime dir ships
           verbatim (ORT libs + sm.list + internal symlinks; trailing
           slash -> cp -a).  rampart-onnx.so auto-discovers it.  NO
           NVIDIA-authored CUDA libs are bundled -- GPU onnx requires a
           system CUDA 12 toolkit + cuDNN 9.  Skip-missing drops the dir
           on tiers that didn't build it. */
        files: ["modules/rampart-faiss_cu12.so",
                /* linux: THE one module + the shared core (see the CPU
                   entry), so this package is complete on its own */
                "modules/rampart-llamacpp.so",
                "modules/rampart-clip.so",
                "modules/llamacpp/",
                "modules/rampart-sentencepiece.so",
                "modules/rampart-onnx.so",
                "modules/rampart-models.js",
                "modules/onnx-cu12/",
                /* linux: this CUDA runtime's ggml backend --
                   libggml-cuda.so + sm.list -- which rampart-llamacpp.so,
                   rampart-clip.so and llama-server load at runtime when the
                   driver and GPU fit (like onnx-cuNN/) */
                "modules/llamacpp-cu12/",
                "modules/rampart-ocr.so",
                "test/llamacpp-test.js",
                "test/faiss-test.js",
                "test/onnx-test.js",
                "test/clip-test.js",
                "test/test_images/",
                "test/ocr-test.js",
                "test/test_docs/"],
        /* 2_28 ONLY.  `[^-]+` would also match the 2_17 tier, which
           never builds cu12/cu13 -- and because sentencepiece/models.js/
           the clip test fixtures DO exist there, build-packages.js's
           any-file-present check would happily emit a ~600 KB tarball
           with no CUDA modules in it at all.  Installing that would
           strip the unsuffixed langtools symlinks (preExtract removes
           them; the tarball has none to restore) and leave a working
           CPU install broken.  On arm64 every CUDA variant is 2_28-only. */
        platforms: /^linux-2_28-(x86_64|arm64)$/,
        symlinks: {
            "modules/rampart-faiss.so":    "rampart-faiss_cu12.so",
            /* the module itself is shipped where llama.cpp is shared (linux
               x86_64/arm64, Windows): no _cu12 is staged there, so these
               two are skipped */
            "modules/rampart-llamacpp.so": "rampart-llamacpp_cu12.so",
            "modules/rampart-clip.so":     "rampart-clip_cu12.so"
        },
        /* Windows: as on linux, THE one rampart-llamacpp.so /
           rampart-clip.so and the core, modules/llamacpp/ (llama.dll,
           ggml*.dll, the ggml-cpu-<isa>.dll tiers, llama-server.exe),
           plus this CUDA runtime's backend, modules/llamacpp-cuNN/
           (ggml-cuda.dll + sm.list).  faiss loads its CUDA code from
           langtools-faiss-cuNN.dll beside the modules; its unsuffixed
           name becomes a copy of the module at install time.  onnx
           stays the CPU one (no GPU runtime dir). */
        win: {
            platforms: /^windows-x86_64$/,
            files: ["modules/rampart-faiss_cu12.so",
                    "modules/rampart-llamacpp.so",
                    "modules/rampart-clip.so",
                    "modules/llamacpp/",
                    "modules/llamacpp-cu12/",
                    "modules/langtools-faiss-cu12.dll",
                    "modules/rampart-sentencepiece.so",
                    "modules/rampart-onnx.so",
                    "modules/onnxruntime.dll",
                    "modules/onnxruntime-license/",
                    "modules/rampart-models.js",
                    "modules/rampart-ocr.so",
                    "bin/libopenblas.dll",
                    "test/llamacpp-test.js",
                    "test/faiss-test.js",
                    "test/onnx-test.js",
                    "test/clip-test.js",
                    "test/test_images/",
                    "test/ocr-test.js",
                    "test/test_docs/"]
        },
        notes: "Langtools, CUDA 12 (faiss/llamacpp/clip + onnx GPU) (linux-*-x86_64 only)"
    },

    "rampart-langtools-cu13": {
        version: "0.8.3",
        kind:  "tar.gz",
        arch:  "dep",
        /* GPU onnx: sibling modules/onnx-cu13/ dir ships verbatim; no
           NVIDIA CUDA libs bundled (needs system CUDA 13 + cuDNN 9).
           See the cu12 entry. */
        files: ["modules/rampart-faiss_cu13.so",
                /* linux: THE one module + the shared core (see the CPU
                   entry), so this package is complete on its own */
                "modules/rampart-llamacpp.so",
                "modules/rampart-clip.so",
                "modules/llamacpp/",
                "modules/rampart-sentencepiece.so",
                "modules/rampart-onnx.so",
                "modules/rampart-models.js",
                "modules/onnx-cu13/",
                "modules/llamacpp-cu13/",   /* GPU backend, see cu12 */
                "modules/rampart-ocr.so",
                "test/llamacpp-test.js",
                "test/faiss-test.js",
                "test/onnx-test.js",
                "test/clip-test.js",
                "test/test_images/",
                "test/ocr-test.js",
                "test/test_docs/"],
        /* 2_28 ONLY -- see the cu12 entry for why `[^-]+` is wrong here. */
        platforms: /^linux-2_28-(x86_64|arm64)$/,
        symlinks: {
            "modules/rampart-faiss.so":    "rampart-faiss_cu13.so",
            "modules/rampart-llamacpp.so": "rampart-llamacpp_cu13.so",
            "modules/rampart-clip.so":     "rampart-clip_cu13.so"
        },
        /* Windows: as on linux, THE one rampart-llamacpp.so /
           rampart-clip.so and the core, modules/llamacpp/ (llama.dll,
           ggml*.dll, the ggml-cpu-<isa>.dll tiers, llama-server.exe),
           plus this CUDA runtime's backend, modules/llamacpp-cuNN/
           (ggml-cuda.dll + sm.list).  faiss loads its CUDA code from
           langtools-faiss-cuNN.dll beside the modules; its unsuffixed
           name becomes a copy of the module at install time.  onnx
           stays the CPU one (no GPU runtime dir). */
        win: {
            platforms: /^windows-x86_64$/,
            files: ["modules/rampart-faiss_cu13.so",
                    "modules/rampart-llamacpp.so",
                    "modules/rampart-clip.so",
                    "modules/llamacpp/",
                    "modules/llamacpp-cu13/",
                    "modules/langtools-faiss-cu13.dll",
                    "modules/rampart-sentencepiece.so",
                    "modules/rampart-onnx.so",
                    "modules/onnxruntime.dll",
                    "modules/onnxruntime-license/",
                    "modules/rampart-models.js",
                    "modules/rampart-ocr.so",
                    "bin/libopenblas.dll",
                    "test/llamacpp-test.js",
                    "test/faiss-test.js",
                    "test/onnx-test.js",
                    "test/clip-test.js",
                    "test/test_images/",
                    "test/ocr-test.js",
                    "test/test_docs/"]
        },
        notes: "Langtools, CUDA 13 (faiss/llamacpp/clip + onnx GPU) (linux-*-x86_64 only)"
    },

    /* =============================================================
     * Tarball packages (arch-independent)
     * ============================================================= */

    "rampart-cmodule": {
        kind:  "tar.gz",
        arch:  "indep",
        files: ["modules/rampart-cmodule.js",
                "include/"],                /* rampart.h, duktape.h, etc. */
        /* modules link against rampart.exe through this import library */
        win:   { add: ["lib/librampart.dll.a"] },
        notes: "Requires a host C toolchain to build user modules"
    },

    /* =============================================================
     * Resource-only packages (no module; just trees of files)
     * ============================================================= */

    "unsupported-extras": {
        version: "0.8.0",
        kind:  "tar.gz",
        arch:  "indep",
        files: ["unsupported_extras/"],
        notes: "Includes c_module_template_maker (needs rampart-cmodule)" +
               " and llm-demo (needs rampart-langtools)"
    },

    "test": {
        version: "0.8.4",
        kind:  "tar.gz",
        arch:  "indep",
        files: ["run_tests.sh", "test/"],
        win:   { files: ["run_tests.bat", "run_tests.ps1", "test/"] },
        /* The langtools tests and their corpora live in test/ but are
           installed BY rampart-langtools and ship with it.  Without
           these excludes they'd be duplicated here, ~860 KB of corpora
           included, and would fail for anyone who installed `test`
           without langtools.  This package is arch-indep -- one tarball
           for every platform -- so it must not carry files whose
           presence varies by tier (2_17 has no onnx/ocr). */
        exclude: ["test/llamacpp-test.js",
                  "test/faiss-test.js",
                  "test/clip-test.js",
                  "test/onnx-test.js",
                  "test/ocr-test.js",
                  "test/test_images/",
                  "test/test_docs/"],
        notes: "rampart self-test suite"
    },

    "derivations": {
        version: "0.8.0",
        kind:  "tar.gz",
        arch:  "indep",
        files: ["derivations/"],
        notes: "Language suffix-processing data for rampart-sql"
    }
};
