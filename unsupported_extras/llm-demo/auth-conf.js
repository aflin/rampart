/* Accounts for the chat (see the rampart-auth documentation for all the
   settings).  Level 0 is an administrator, 50 an ordinary user. */

var login = "/apps/auth/login?returnTo=$origin";

module.exports = {
    cookieName: "rp_chat_session",

    csrf: true,
    allowRegistration: false,
    minPasswordLength: 8,

    sessionExpiry: 7 * 86400,
    sessionRefresh: 300,

    /* false lets the cookie travel over plain http, for use on this machine.
       Set to true (and serve https) before others can reach the server. */
    cookieFlags: { secure: false },

    /* the static page holds no data, so only the API and websocket are
       protected; the page sends you to the login form when they refuse */
    protectedPaths: {
        "/apps/auth/admin": { level: 0,  redirect: login },
        "/apps/studio/":    { level: 50 },
        "/wsapps/":         { level: 50 }
    }
};
