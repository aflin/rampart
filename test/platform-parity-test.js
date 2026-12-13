/* Behaviour that must be the same on every platform.
 *
 * Each case here was found by running the same script on Linux and on
 * native Windows and comparing the output.  Some were Windows bugs, some
 * Linux bugs, some both; the comment on each says which.  The test asserts
 * the one correct answer, so it passes unchanged everywhere.
 *
 * (What legitimately differs on Windows -- case-insensitive and reserved
 * file names, no O_DIRECT, the 258-character limit on the current directory
 * -- is not tested here.)
 */
rampart.globalize(rampart.utils);

var testFeature = new (require('./test-feature.js'))({prefix: "parity"});

var must      = testFeature.must;
var mustEq    = testFeature.mustEq;
var mustThrow = testFeature.mustThrow;

var WIN = /^(?:[^;]*; *)?Windows/.test(rampart.buildPlatform);
var EXE = process.argv[0];
/* started by bare name from PATH: argv[0] is that name, not a file to copy */
if (!stat(EXE)) {
    var exeInBin = process.installPathBin + "/rampart" + (WIN ? ".exe" : "");
    if (stat(exeInBin)) EXE = exeInBin;
}
var W = realPath(tmpDir()).replace(/\\/g, "/") + "/parity-test-" + process.getpid();

/* a platform whose time_t is 32 bits (32-bit Linux before glibc 2.34) has no dates past January 2038 or before December 1901 */
var TIME32 = dateFmt("%Y", new Date(2208988800000)) !== "2040";

function rd(p) { return readFile(p, {returnString: true}); }
function throws(fn) { try { fn(); return false; } catch (e) { return true; } }

rm(W, {recursive: true, force: true});
mkdir(W);

/* ------------------------------------------------------------------ *
 * mkdir
 * ------------------------------------------------------------------ */

/* both: the path was copied into a PATH_MAX buffer unchecked (a crash for
   a path over 260 characters on Windows, over 4096 on Linux) */
testFeature("mkdir: a path longer than PATH_MAX is an error, not a crash", function () {
    var p = W + "/L", seg = new Array(201).join("z"), i;
    for (i = 0; i < 25; i++) p += "/" + seg;
    must(throws(function () { mkdir(p); }), "5000 character path must throw");
});

/* Windows: failed past 260 characters */
testFeature("mkdir, write, rename, copy and remove under a 500 character path", function () {
    var p = W + "/lp", seg = new Array(41).join("d"), i;
    for (i = 0; i < 12; i++) p += "/" + seg;
    mkdir(p);
    writeFile(p + "/file.txt", "deep");
    mustEq(rd(p + "/file.txt"), "deep", "read back");
    mustEq(stat(p + "/file.txt").size, 4, "stat");
    rename(p + "/file.txt", p + "/file2.txt");
    copyFile(p + "/file2.txt", p + "/file3.txt");
    mustEq(rd(p + "/file3.txt"), "deep", "copied");
    rmFile(p + "/file2.txt");
    must(!exists(p + "/file2.txt"), "removed");
    mustEq(readdir(p).length, 1, "listing");
});

/* both: reported success */
testFeature("mkdir over an existing regular file is an error", function () {
    writeFile(W + "/afile", "x");
    must(throws(function () { mkdir(W + "/afile"); }), "must throw");
    must(stat(W + "/afile").isFile, "still a file");
});

/* ------------------------------------------------------------------ *
 * rename
 * ------------------------------------------------------------------ */

/* Windows: "permission denied" in each of these */
testFeature("rename replaces a read-only file", function () {
    writeFile(W + "/ro-t", "old"); chmod(W + "/ro-t", 0444);
    writeFile(W + "/ro-s", "new");
    rename(W + "/ro-s", W + "/ro-t");
    mustEq(rd(W + "/ro-t"), "new");
});

testFeature("rename replaces a file that is open", function () {
    writeFile(W + "/op-t", "old");
    writeFile(W + "/op-s", "new");
    var h = fopen(W + "/op-t", "r");
    try { rename(W + "/op-s", W + "/op-t"); } finally { fclose(h); }
    mustEq(rd(W + "/op-t"), "new");
});

testFeature("rename moves a directory over an empty directory", function () {
    mkdir(W + "/d1"); writeFile(W + "/d1/f", "x"); mkdir(W + "/d2");
    rename(W + "/d1", W + "/d2");
    must(!exists(W + "/d1") && exists(W + "/d2/f"));
});

/* Windows: the directory silently replaced the file */
testFeature("rename refuses a directory over a file, and a file over a directory", function () {
    mkdir(W + "/rd8"); writeFile(W + "/rn8", "x");
    must(throws(function () { rename(W + "/rd8", W + "/rn8"); }), "directory over file");
    mustEq(rd(W + "/rn8"), "x", "file untouched");
    writeFile(W + "/rn7", "x"); mkdir(W + "/rd7");
    must(throws(function () { rename(W + "/rn7", W + "/rd7"); }), "file over directory");
});

/* ------------------------------------------------------------------ *
 * attributes and times
 * ------------------------------------------------------------------ */

/* Windows: could not be removed */
testFeature("rmdir removes a read-only directory", function () {
    mkdir(W + "/rod"); chmod(W + "/rod", 0555);
    rmdir(W + "/rod");
    must(!exists(W + "/rod"));
});

/* Windows: false for a relative path */
testFeature("lstat readable/writable for a relative path", function () {
    writeFile(W + "/acc", "x");
    var cwd = getcwd();
    chdir(W);
    var s;
    try { s = lstat("acc"); } finally { chdir(cwd); }
    must(s.readable && s.writable);
});

/* Windows: failed on a handle opened for reading */
testFeature("fUtimes, fchmod and fsync on a file opened read-only", function () {
    writeFile(W + "/fu", "x");
    var h = fopen(W + "/fu", "r");
    try { h.fUtimes(1500000000, 1500000000); h.fchmod(0600); h.fsync(); } finally { fclose(h); }
    mustEq(stat(W + "/fu").mtime.getTime(), 1500000000000);
});

/* Windows: 2040 came back as 1903 (32-bit seconds).  both: a number of
   seconds was read as a 32-bit int */
testFeature("file times after 2038", function () {
    if (TIME32) { printf("    (32-bit time_t: not checked)\n"); return; }
    var d = new Date(2208988800000);            /* 2040-01-01 */
    touch({path: W + "/t40", setmodify: d, setaccess: d});
    mustEq(stat(W + "/t40").mtime.getTime(), 2208988800000, "touch with a Date");
    touch({path: W + "/t41", setmodify: 2208988800, setaccess: 2208988800});
    mustEq(stat(W + "/t41").mtime.getTime(), 2208988800000, "touch with seconds");
    var h = fopen(W + "/t42", "w");
    try { h.fUtimes(2208988800, 2208988800); } finally { fclose(h); }
    mustEq(stat(W + "/t42").mtime.getTime(), 2208988800000, "fUtimes");
});

/* ------------------------------------------------------------------ *
 * special files, errors
 * ------------------------------------------------------------------ */

/* Windows: stat failed, readFile failed */
testFeature("/dev/null: stat, read and write", function () {
    must(stat("/dev/null").isCharacterDevice, "a character device");
    writeFile("/dev/null", "gone");
    mustEq(rd("/dev/null").length, 0, "reads empty");
});

/* Windows: fopen + fread returned nothing */
testFeature("/dev/urandom through fopen and through open", function () {
    var h = fopen("/dev/urandom", "r"), b;
    try { b = fread(h, 16); } finally { fclose(h); }
    mustEq(b.length, 16, "fread");
    var fd = open("/dev/urandom", rampart.utils.O.RDONLY);
    try { b = read(fd, 16); } finally { close(fd); }
    mustEq(b.length, 16, "read");
});

/* Windows: succeeded for "file/", gave the wrong error for the rest */
testFeature("a path through a regular file is refused", function () {
    writeFile(W + "/plain", "x");
    mustEq(stat(W + "/plain/"), false, "stat of file/");
    must(throws(function () { chdir(W + "/plain"); }), "chdir to a file");
    must(throws(function () { mkdir(W + "/plain/sub"); }), "mkdir under a file");
    must(throws(function () { readFile(W); }), "reading a directory");
});

/* both: one descriptor leaked per call */
testFeature("hashFile does not leak file descriptors", function () {
    var O = rampart.utils.O, i, f0, f1;
    writeFile(W + "/hf", "abc");
    f0 = open(W + "/hf", O.RDONLY); close(f0);
    for (i = 0; i < 200; i++) hashFile(W + "/hf");
    f1 = open(W + "/hf", O.RDONLY); close(f1);
    mustEq(f1, f0, "same descriptor number before and after");
    writeFile(W + "/hf-empty", "");
    mustEq(hashFile(W + "/hf-empty"), hash(""), "an empty file");
    must(throws(function () { hashFile(W); }), "a directory");
});

/* Windows: matched relative to the current directory, so nothing */
testFeature("glob with an absolute pattern", function () {
    mkdir(W + "/gl"); writeFile(W + "/gl/a", ""); writeFile(W + "/gl/b", ""); writeFile(W + "/gl/c.txt", "");
    mustEq(glob(W + "/gl/[ab]").length, 2, "character class");
    mustEq(glob(W + "/gl/*.txt").length, 1, "star");
});

/* Windows: the variable was removed */
testFeature("setenv with an empty value keeps the variable", function () {
    setenv("PARITY_EMPTY", "");
    mustEq(getenv("PARITY_EMPTY"), "", "getenv");
    var r = exec(EXE, "-c", "console.log(typeof process.env.PARITY_EMPTY)");
    mustEq(String(r.stdout).replace(/\s/g, ""), "string", "inherited by a child");
    unsetenv("PARITY_EMPTY");
    mustEq(getenv("PARITY_EMPTY"), undefined, "unset");
});

/* ------------------------------------------------------------------ *
 * exec
 * ------------------------------------------------------------------ */

/* Windows: threw */
testFeature("exec of a missing program returns a result", function () {
    var r = exec("no_such_program_parity_test");
    mustEq(r.exitStatus, 1, "exit status");
    mustEq(r.stdout, "", "stdout");
    must(/could not execute no_such_program_parity_test/.test(r.stderr), "message on stderr");
    mustEq(r.timedOut, false, "timedOut");
    r = exec("no_such_program_parity_test", {background: true});
    mustEq(r.exitStatus, 0, "background: nothing reported");
});

/* Windows: looked for ./prog in the parent's directory */
testFeature("exec with cd runs a relative program from that directory", function () {
    var name = WIN ? "r2.exe" : "r2";
    mkdir(W + "/sub");
    copyFile(EXE, W + "/sub/" + name);
    if (!WIN) chmod(W + "/sub/" + name, 0755);
    var r = exec("./" + name, {cd: W + "/sub"}, "-c", "console.log('ran')");
    mustEq(String(r.stdout).replace(/\s/g, ""), "ran", r.stderr);
});

testFeature("exec passes arguments through unchanged", function () {
    var args = ["a b", "", 'q"uote', "back\\slash", "trail\\", "tab\there", "a*b", "100%", "x&y|z<>^",
                "single'q", "\u00e9\u65e5", "-", "--x=y z", "$HOME", "%PATH%", "new\nline", "!bang", "(paren)", "a;b"];
    var r = exec.apply(null, [EXE, "-c", "console.log(JSON.stringify(process.argv.slice(3)))"].concat(args));
    mustEq(String(r.stdout).replace(/\r?\n$/, ""), JSON.stringify(args));
});

/* ------------------------------------------------------------------ *
 * numbers and text
 * ------------------------------------------------------------------ */

/* Linux (optimized builds): NaN for all of these -- a strict-aliasing
   violation in the number lexer, miscompiled at -O3 */
testFeature("stringToNumber parses plain numbers", function () {
    mustEq(stringToNumber("42"), 42);
    mustEq(stringToNumber("+7"), 7);
    mustEq(stringToNumber("1,234.5"), 1234.5);
    mustEq(stringToNumber("0x1f"), 31);
    mustEq(stringToNumber("1/2"), 0.5);
    mustEq(stringToNumber("2 million"), 2000000);
    mustEq(stringToNumber("five dozen"), 60);
});

/* Linux: "%d" of -2147483648 and of NaN printed -18446744071562067968.
   both: undefined conversions gave different output per platform; "%ld"
   was 32 bits on Windows */
testFeature("sprintf integer conversions at the edges", function () {
    mustEq(sprintf("%d", -2147483648), "-2147483648", "INT_MIN");
    mustEq(sprintf("%d", 2147483647), "2147483647", "INT_MAX");
    mustEq(sprintf("%d", 4294967296), "4294967296", "past 32 bits");
    mustEq(sprintf("%d", -9007199254740991), "-9007199254740991", "53 bits");
    mustEq(sprintf("%d", NaN), "0", "NaN");
    mustEq(sprintf("%d", Infinity), "9223372036854775807", "Infinity clamps");
    mustEq(sprintf("%d", -Infinity), "-9223372036854775808", "-Infinity clamps");
    mustEq(sprintf("%d", 1e21), "9223372036854775807", "too large clamps");
    mustEq(sprintf("%ld %lld", 4294967296, 4294967296), "4294967296 4294967296", "l and ll are 64 bit");
    mustEq(sprintf("%x %x", -1, 4294967296), "ffffffff 100000000", "hex");
    mustEq(sprintf("%lx", -1), "ffffffffffffffff", "64 bit hex");
    mustEq(sprintf("%u", -1), "4294967295", "unsigned wraps");
    mustEq(sprintf("%u %x %o", NaN, NaN, NaN), "0 0 0", "unsigned NaN");
    mustEq(sprintf("%x", 1e21), "ffffffffffffffff", "unsigned too large clamps");
    mustEq(sprintf("%05d|%-5d|%+d", -42, 42, 42), "-0042|42   |+42", "flags");
});

/* ------------------------------------------------------------------ *
 * dates
 * ------------------------------------------------------------------ */

/* both: garbage after the zone name (the rebuilt format was not
   terminated); Windows also threw "internal error" */
testFeature("dateFmt %z and %Z give clean output", function () {
    var d = new Date(1711846800000), i, s;
    for (i = 0; i < 20; i++) {
        s = dateFmt("%Y-%m-%d %H:%M:%S %z %Z", d);
        must(/^\d{4}-\d\d-\d\d \d\d:\d\d:\d\d [+-]\d{4} [A-Za-z0-9+-]{1,8}$/.test(s), "got '" + s + "'");
    }
    must(/^[+-]\d{4} \S+$/.test(dateFmt("%z %Z", d, true)), "local");
    mustEq(dateFmt("100%%z", d), "100%z", "%%z is not a conversion");
    mustEq(dateFmt("", d), "", "an empty format");
});

/* Linux: 8 hours off west of Greenwich -- the fields in GMT were read as
   local time */
testFeature("dateFmt %s is the instant in every mode", function () {
    var d = new Date(1711846800000);
    mustEq(dateFmt("%s", d), "1711846800", "GMT");
    mustEq(dateFmt("%s", d, true), "1711846800", "local");
    mustEq(dateFmt("%s", d, -5), "1711846800", "at an offset");
    mustEq(dateFmt("%s", new Date(0)), "0", "the epoch");
});

/* Windows: took these from the user's regional settings */
testFeature("dateFmt names and composite formats in GMT", function () {
    var d = new Date(Date.UTC(2000, 0, 1, 3, 1, 1));         /* a Saturday */
    mustEq(dateFmt("%a %A %b %B %p", d), "Sat Saturday Jan January AM");
    mustEq(dateFmt("%D %F %T %R", d), "01/01/00 2000-01-01 03:01:01 03:01");
    mustEq(dateFmt("%j %U %W %u %w %V %G %g", d), "001 00 00 6 6 52 1999 99");
    mustEq(dateFmt("%e|%k|%l|%I|%C|%y", d), " 1| 3| 3|03|20|00");
    if (!TIME32) {
        mustEq(dateFmt("%Y", new Date(253402300800000)), "10000", "a year past 9999");
        mustEq(dateFmt("%Y-%m-%d", new Date(-2208988800000)), "1900-01-01", "before 1970");
    } else
        mustEq(dateFmt("%Y-%m-%d", new Date(-1577923200000)), "1920-01-01", "before 1970");
});

/* Windows: month and day were not derived from the day of the year */
testFeature("scanDate with a day of the year", function () {
    mustEq(scanDate("2024 045", "%Y %j").getTime(), 1707868800000, "2024-02-14");
    mustEq(scanDate("2023 365", "%Y %j").getTime(), 1703980800000, "2023-12-31");
    mustEq(scanDate("2024-02-29", "%Y-%m-%d").getTime(), 1709164800000, "a leap day");
});

/* Windows: today's daylight-saving rule was applied to every year */
testFeature("local time uses the rules of the year in question", function () {
    var tz = dateFmt("%Z", new Date(1704067200000), true);      /* January 2024 */
    if (tz !== "PST" && tz !== "PDT") {
        printf("    (local zone is %s, not US Pacific: only consistency is checked)\n", tz);
        var d = new Date("2006-03-20T20:00:00Z");
        mustEq(dateFmt("%H", d, true), sprintf("%02d", d.getHours()), "dateFmt and Date agree");
        return;
    }
    /* the US moved the start of daylight time from April to March in 2007 */
    mustEq(dateFmt("%H:%M %z %Z", new Date("2006-03-20T20:00:00Z"), true), "12:00 -0800 PST", "March 2006");
    mustEq(dateFmt("%H:%M %z %Z", new Date("2008-03-20T20:00:00Z"), true), "13:00 -0700 PDT", "March 2008");
    mustEq(dateFmt("%H:%M %z", new Date("1969-07-20T20:00:00Z"), true), "13:00 -0700", "before 1970");
    mustEq(new Date("2006-03-20T20:00:00Z").getHours(), 12, "Date agrees");
    mustEq(new Date("2008-03-20T20:00:00Z").getHours(), 13, "Date agrees");
});

testFeature("readLine(path) closes its file", function () {
    /* each readLine(path) used to keep its descriptor for the life of the
       process; more of them than the open-file limit ended the script */
    var i, n = 0, it, l;
    writeFile(W + "/rl.txt", "one\ntwo\nthree\n");
    for (i = 0; i < 9000; i++) {
        it = readLine(W + "/rl.txt");
        while ((l = it.next()) !== null) n++;
    }
    mustEq(n, 27000, "lines read");
    for (i = 0; i < 9000; i++) { it = readLine(W + "/rl.txt"); it.next(); }   /* not read to the end */
    it = null;
    /* a handle the caller opened stays the caller's */
    var fh = fopen(W + "/rl.txt", "r");
    it = readLine(fh); mustEq(it.next(), "one\n", "first line from a handle"); it = null;
    mustEq(fgets(fh, 100), "two\n", "the handle is still open");
    fclose(fh);
});

testFeature("html: results of a destroyed document throw", function () {
    /* they used to walk the freed nodes */
    var html = require("rampart-html");
    var d = html.newDocument("<ul><li class=c>1</li><li>2</li></ul>"), li = d.findTag("li");
    mustEq(li.getAttr("class").join(","), "c,", "before destroy");
    d.destroy();
    ["getAttr", "getAllAttr", "getElementName", "next", "prev", "parent", "toText", "toHtml", "hasClass"].forEach(function (m) {
        var msg = ""; try { li[m]("c"); } catch (e) { msg = e.message; }
        must(/destroyed/.test(msg), m + " after destroy: '" + msg + "'");
    });
    mustEq(d.destroy(), d, "a second destroy is harmless");
    /* destroy() in a loop: no error, and (not measurable here) no growth */
    for (var i = 0; i < 2000; i++) html.newDocument("<p>" + i + "</p>").destroy();
});

testFeature("windows: /c/dir is read as C:/dir", function () {
    /* The form Git Bash, MSYS2 and Cygwin shells write.  It is read as a
       drive only when the current drive has no directory of that one
       letter, so skip where it has. */
    var full = realPath(W), m = /^([A-Za-z]):\/(.*)$/.exec(full);
    if (!m) return true;                                  /* not Windows */
    var letter = m[1].toLowerCase();
    if (stat(full.substring(0, 2) + "/" + letter) && getcwd().substring(0, 1).toLowerCase() == letter) return true;
    if (stat("\\" + letter)) return true;
    var P = "/" + letter + "/" + m[2];
    must(stat(P).isDirectory, "stat");
    fprintf(P + "/drv.txt", "drive form");
    mustEq(readFile(W + "/drv.txt", true), "drive form", "written through /c/, read through C:/");
    mustEq(readFile(P + "/drv.txt", true), "drive form", "read through /c/");
    mustEq(realPath(P + "/drv.txt"), full + "/drv.txt", "realPath answers in the drive form");
    must(stat("/" + letter.toUpperCase() + "/" + m[2]).isDirectory, "upper case letter");
    must(readDir("/" + letter + "/").length > 0, "the root of the drive");
    mustEq(!!stat("/" + letter + letter + "/" + m[2]), false, "two letters are not a drive");
    rmFile(P + "/drv.txt");
    mustEq(!!stat(W + "/drv.txt"), false, "removed through /c/");
});

rm(W, {recursive: true, force: true});
testFeature.exit();
