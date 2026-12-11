/* sql-update-child.js — helper subprocess for sql-update-test.js.
 *
 *   rampart sql-update-child.js connect  <db>             connect (may autostart updater), exit
 *   rampart sql-update-child.js hold     <db> <secs>      connect, then sleep so the launcher can be killed
 *   rampart sql-update-child.js insert   <db> <n> <tag>   insert n rows tagged with <tag> into t
 *   rampart sql-update-child.js sql      <db> <stmt>      run one statement, print errMsg
 */
rampart.globalize(rampart.utils);
var Sql = require('rampart-sql');
var mode = process.argv[2], db = process.argv[3];

if (mode === 'connect') {
    var s = Sql.connect(db);
    printf("connected pid=%d errMsg=%s\n", process.getpid(), s.errMsg || '');
} else if (mode === 'hold') {
    var s = Sql.connect(db);
    printf("held\n"); fflush(stdout);
    sleep(parseFloat(process.argv[4] || "30"));
} else if (mode === 'insert') {
    var s = Sql.connect({path: db, noUpdater: true});
    var n = parseInt(process.argv[4]), tag = process.argv[5];
    var DIM = 64;
    for (var i = 0; i < n; i++) {
        var a = new Array(DIM), sum = 0;
        for (var j = 0; j < DIM; j++) { var u = Math.cos(i * 13 + j * 7) + 0.002; a[j] = u; sum += u*u; }
        var inv = 1 / Math.sqrt(sum);
        for (var j = 0; j < DIM; j++) a[j] *= inv;
        s.exec("insert into t values (?,?,?)",
               [1000000 + i, tag + ' ' + tag + i + ' filler text', new rampart.vector('f32', a)]);
    }
    printf("inserted %d\n", n);
} else if (mode === 'sql') {
    var s = Sql.connect({path: db, noUpdater: true});
    var t0 = Date.now();
    try { s.exec(process.argv[4]); }
    catch (e) { printf("THREW %s\n", e.message); process.exit(1); }
    printf("ok %d ms errMsg=%s\n", Date.now() - t0, s.errMsg || '');
} else {
    fprintf(stderr, "unknown mode %s\n", mode);
    process.exit(2);
}
