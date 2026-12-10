#!/usr/bin/env rampart

/*
  The chat web server.

    rampart web_server_conf.js adduser NAME [--admin]   create an account
    rampart web_server_conf.js start|stop|restart|status

  Then open http://localhost:8190/

  See README.md.  The models are listed in lib/studio-models.js, the account
  settings in auth-conf.js.
*/

var working_directory = process.scriptPath;

/* a global: the auth app reads it when run from the command line */
var serverConf = {
    serverRoot:  working_directory,
    dataRoot:    working_directory + "/data",

    /* this machine only; see README.md before opening it to others */
    ipAddr:      "127.0.0.1",
    ipv6Addr:    "[::1]",
    port:        8190,

    authMod:     true,
    authModConf: working_directory + "/auth-conf.js",

    maxBodySize: 64 * 1024 * 1024,      /* attachments travel with each question */

    /* browsers ask whether a page file changed before reusing their copy */
    cacheControl: "no-cache",

    rateLimit: {
        "/apps/auth/login": { rate: 20, window: 60, key: "ip" }
    }
};

function addUser(name, admin) {
    var u = rampart.utils;
    if (!name) {
        u.printf("usage: rampart web_server_conf.js adduser NAME [--admin]\n");
        process.exit(1);
    }
    var auth = require(process.installPath + "/web_server/apps/auth.js");
    u.printf("Password for %s (shown as you type, at least 8 characters): ", name);
    u.fflush(u.stdout);
    var password = String(u.readLine(u.stdin).next() || "").replace(/[\r\n]+$/, "");
    var r = auth.createUser({ username: name, password: password, authLevel: admin ? 0 : 50 });
    if (r.error) {
        u.printf("%s\n", r.error);
        process.exit(1);
    }
    u.printf("created %s%s\n", r.username, admin ? " (administrator)" : "");
}

if (module && module.exports) {

    module.exports = function () {
        serverConf.dumpObj = true;
        var ret = require("rampart-webserver").web_server_conf(serverConf);
        delete ret.dumpObj;
        return ret;
    };

} else if (process.argv[2] == "adduser") {

    addUser(process.argv[3], process.argv[4] == "--admin");

} else {

    var webserver = require("rampart-webserver");
    if (webserver.bundleSetup)          // not in rampart before 0.7.2
        webserver.bundleSetup(serverConf);
    webserver.web_server_conf(serverConf);

}
