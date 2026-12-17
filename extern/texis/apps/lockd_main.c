/* For sockaddr_in */
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
/* For socket functions */
#include <sys/socket.h>
#ifndef _WIN32
#include <sys/un.h>
#endif
/* For fcntl */
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <limits.h>

/* for setrlimit */
#include <sys/time.h>
#include <sys/resource.h>

#include <event2/event.h>
#include <event2/buffer.h>
#include <event2/bufferevent.h>

#include <assert.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <signal.h>
#include <ctype.h>
#include <sys/types.h>
#include <sys/wait.h>

#include "jansson.h"
#include "lockd.h"

FILE *logfile;

#define MAX_LINE 16384

/* Idle-exit state: when idle_seconds > 0, the daemon exits cleanly after
   idle_seconds elapse with active_conns == 0.  Set via -i / --idle. */
/* Exit after this long with no connections, so the next client starts the
   current binary (an upgrade takes effect once nothing is using it).
   No connections means no locks held.  -i 0 = run until killed. */
static int idle_seconds = 60;
static int keepalive_idle = 60;           /* seconds; 0 = no keepalive */
static const char *bind_addr = "127.0.0.1";
static int listen_port = 0;               /* 0: the first free in the range */
static char listen_path[PATH_MAX] = "";   /* a unix socket, instead */
static int active_conns = 0;
static time_t last_activity = 0;
static struct event *idle_check_event = NULL;
static struct event_base *g_base = NULL;

void do_read(evutil_socket_t fd, short events, void *arg);
void do_write(evutil_socket_t fd, short events, void *arg);

static json_t *
error_json(const char *function, int line, char *message)
{
  json_t *ej = NULL;

  if (!ej) {
    json_t *jt;

    ej = json_object();
    jt = json_true();           json_object_set_new(ej, "error", jt);
    jt = json_string(function); json_object_set_new(ej, "function", jt);
    jt = json_integer(line);    json_object_set_new(ej, "line", jt);
    jt = json_string(message);  json_object_set_new(ej, "message", jt);
  }
  return ej;
}
static json_t *
success_json(void)
{
  json_t *ej = NULL;

  if (!ej) {
    json_t *jt = json_true();

    ej = json_object();
    json_object_set_new(ej, "success", jt);
  }
  return ej;
}

static void connection_drop(lockd_connection *c);

static json_t *
procconnect(json_t *j, lockd_connection *connection)
{
  json_t *jd = json_object_get(j, "database");
  json_t *r = NULL;
  lockd_connection *old;

  jd = json_object_get(j, "pid");
  if(json_is_integer(jd))
    connection->pid = (long)json_integer_value(jd);
  /* A client that lost its connection (e.g. its OS dropped it without a
   * close, so we never saw EOF) names it here so its locks are released
   * now.  Only a connection from the same pid may be replaced. */
  jd = json_object_get(j, "replaces");
  if(json_is_integer(jd) &&
     (old = connection_find((unsigned long)json_integer_value(jd))) != NULL &&
     old != connection && connection->pid > 0 && old->pid == connection->pid)
    connection_drop(old);
  jd = json_object_get(j, "database");
  if(jd){
    if(json_is_string(jd)){
      connection_set_database(connection, json_string_value(jd));
      r = success_json();
      json_object_set_new(r, "id", json_integer((json_int_t)connection->id));
    }
  }
  jd = json_object_get(j, "pretty");
  if(json_is_true(jd)) {
    connection->json_flags = JSON_INDENT(3);
  } else {
    connection->json_flags = JSON_COMPACT;
  }
  if(!r) r = error_json(__func__, __LINE__, "Connect Failed");
  return r;
}

static json_t *
proccleanup(json_t *j, lockd_connection *connection)
{
  json_t *r = NULL;

  (void)j;
  (void)connection;
  resource_cleanup(NULL, time(NULL));
  r = success_json();
  return r;
}

static char *
j_string_value(char *l, char *k)
{
  size_t qk_len, plen;
  char *qk, *poss, *poss_e, *v = NULL, *d;

  qk_len = strlen(k)+3;
  qk = malloc(qk_len);
  snprintf(qk, qk_len, "\"%s\"", k);
  qk_len--;
  for(poss = strstr(l, qk) + qk_len; poss; poss = strstr(poss, qk) + qk_len) {
    if(*poss == '\0') return NULL;
    while(isspace(*poss)) poss++;
    if(*poss != ':') return NULL;
    poss++;
    while(isspace(*poss)) poss++;
    if(*poss != '\"') return NULL;
    poss++;
    for(poss_e = poss, plen=0; *poss_e && *poss_e != '\"'; poss_e++, plen++) {
      if(*poss_e == '\\') poss_e++;
    }
    v = malloc(plen+1);
    for(poss_e = poss, d=v; *poss_e && *poss_e != '\"'; poss_e++, d++) {
      if(*poss_e == '\\') poss_e++;
      *d = *poss_e;
    }
    *d='\0';
    return v;
  }
  return v;
}

static int
proclock_s(char *l, lockd_connection *connection)
{
  json_t *r;
  char *name, *mode_s;
  lockd_resource *res = NULL;
  lockd_modes mode = EX;

  if(!connection) {
    r = error_json(__func__, __LINE__, "No connection");
    return connection_add_response(connection, TXlockRequest_CreateJson(r));
  }
  if(!connection->database) {
    r = error_json(__func__, __LINE__, "Not connected");
    return connection_add_response(connection, TXlockRequest_CreateJson(r));
  }
  name = j_string_value(l, "name");
  mode_s = j_string_value(l, "mode");

  resource_attach(name, connection->database, &res);
  mode = lockd_string_to_mode(mode_s);
  resource_lock(res, connection, mode, TABLE_INDEX_TIMES);
  if(name) free(name);
  if(mode_s) free(mode_s);
  return 0;
}

static int
proclock_st(char *l, lockd_connection *connection)
{
  int i;
  char *name, *mode_s;
  lockd_resource *res = NULL;
  lockd_modes mode = EX;
  lockd_write_times wt = NO_TIMES;

  if(!connection) {
    return connection_add_response(connection, TXlockRequest_CreateStaticString("E:Not Connected", 15));
  }
  if(!connection->database) {
    return connection_add_response(connection, TXlockRequest_CreateStaticString("E:Not Connected", 15));
  }
  if(l[0] != 'L' || l[1] != ':') {
    return connection_add_response(connection, TXlockRequest_CreateStaticString("E:Not Lock Cmd", 14));
  }
  mode_s = l+2;
  for(i=0; i < 5; i++) {
    if(mode_s[i] == '\0') {
      return connection_add_response(connection, TXlockRequest_CreateStaticString("E:Lock Syntax", 13));
    }
  }
  name = l + 7;
  switch(mode_s[3]) {
    case 'T': wt = TABLE_TIMES; break;
    case 'I': wt = INDEX_TIMES; break;
  }

  resource_attach(name, connection->database, &res);
  mode = lockd_string_to_mode(mode_s);
  if(resource_lock(res, connection, mode, wt) == -1)
    resource_detach(res);               /* refused (deadlock): not held */
  return 0;
}

static json_t *
proclock(json_t *j, lockd_connection *connection)
{
  json_t *r = NULL;

  if(!connection) {
    r = error_json(__func__, __LINE__, "No connection");
    goto lockdone;
  }
  if(!connection->database) {
    r = error_json(__func__, __LINE__, "Not connected");
  }
  if(!j) {
    r = error_json(__func__, __LINE__, "No command");
  }

  if(j) {
    json_t *jn = json_object_get(j, "name");
    lockd_resource *res = NULL;
    lockd_modes mode = EX;

    resource_attach(json_string_value(jn), connection->database, &res);
    jn = json_object_get(j, "mode");
    if(jn) {
      mode = lockd_string_to_mode(json_string_value(jn));
    }
    resource_lock(res, connection, mode, TABLE_INDEX_TIMES);
  }
  /* Get Reource Name */
  /* Attach to Resource */
  /* Get Lock Type */
  /* Lock Resource */
lockdone:
  return r;
}

static json_t *
procunlock(json_t *j, lockd_connection *connection)
{
  json_t *t, *r = json_object();
  int l_res;

  if(!connection) {
    r = error_json(__func__, __LINE__, "No connection");
    goto unlockdone;
  }
  if(!connection->database) {
    r = error_json(__func__, __LINE__, "Not connected");
    goto unlockdone;
  }
  if(!j) {
    r = error_json(__func__, __LINE__, "No command");
    goto unlockdone;
  }
  if(j) {
    json_t *jn = json_object_get(j, "name");
    lockd_resource *res = NULL;
    lockd_modes mode = EX;

    res = resource_find(json_string_value(jn), connection->database);
    jn = json_object_get(j, "mode");
    if(jn) {
      mode = lockd_string_to_mode(json_string_value(jn));
    }
    l_res = resource_unlock(res, connection, mode);
    t = json_integer(l_res);
    json_object_set_new(r, "result", t);
    if(connection->json_flags != JSON_COMPACT) {
      t = json_string(lockd_status_to_string(l_res));
      json_object_set_new(r, "result_string", t);
    }
    resource_detach(res);
  }

  /* Get Reource Name */
  /* Attach to Resource */
  /* Get Lock Type */
  /* Unlock Resource */
unlockdone:
  return r;
}

static int
procunlock_st(char *l, lockd_connection *connection)
{
  int i, l_res;
  char *name, *mode_s, response[64];
  lockd_resource *res = NULL;
  lockd_modes mode = EX;

  if(!connection) {
    return connection_add_response(connection, TXlockRequest_CreateStaticString("E:Not Connected", 15));
  }
  if(!connection->database) {
    return connection_add_response(connection, TXlockRequest_CreateStaticString("E:Not Connected", 15));
  }
  if(l[0] != 'U' || l[1] != ':') {
    return connection_add_response(connection, TXlockRequest_CreateStaticString("E:Not Unlock Cmd", 16));
  }
  mode_s = l+2;
  for(i=0; i < 3; i++) {
    if(mode_s[i] == '\0') {
      return connection_add_response(connection, TXlockRequest_CreateStaticString("E:Lock Syntax", 13));
    }
  }
  name = l + 5;

  res = resource_find(name, connection->database);
  if(res) {
    mode = lockd_string_to_mode(mode_s);
    l_res = resource_unlock(res, connection, mode);
    switch(l_res) {
      case -1: sprintf(response, "E:%2.2s", mode_s); break;
      case 0:
        /* A write unlock reports the counter it just set, so the writer
         * can tell its own write from someone else's.  Clients that only
         * test for the leading 'Y' ignore it. */
        sprintf(response, "Y:%2.2s", mode_s);
        if(LOCKD_INDEX_WRITE(mode) && !LOCKD_TABLE_WRITE(mode)) {
          strcat(response, ":");
          counter_tostring(&res->index_written, COUNTER_HEX32,
                           response + strlen(response), sizeof(response) - strlen(response));
        } else if(LOCKD_TABLE_WRITE(mode) && !LOCKD_INDEX_WRITE(mode)) {
          strcat(response, ":");
          counter_tostring(&res->table_written, COUNTER_HEX32,
                           response + strlen(response), sizeof(response) - strlen(response));
        }
        break;
      default: sprintf(response, "E:Error"); break;
    }
  } else {
    sprintf(response, "E:ErrorRes");
  }
  resource_detach(res);
  return connection_add_response(connection, TXlockRequest_CreateStaticString(response, -1));
}

static int
procquery_st(char *l, lockd_connection *connection)
{
  int i;
  char *name, *mode_s, response[256], *t;
  lockd_resource *res = NULL;

  if(!connection) {
    return connection_add_response(connection, TXlockRequest_CreateStaticString("E:Not Connected", 15));
  }
  if(!connection->database) {
    return connection_add_response(connection, TXlockRequest_CreateStaticString("E:Not Connected", 15));
  }
  if(l[0] != 'Q' || l[1] != ':') {
    return connection_add_response(connection, TXlockRequest_CreateStaticString("E:Not Query Cmd", 15));
  }
  mode_s = l+2;
  for(i=0; i < 5; i++) {
    if(mode_s[i] == '\0') {
      return connection_add_response(connection, TXlockRequest_CreateStaticString("E:Lock Syntax", 13));
    }
  }
  name = l + 7;

  res = resource_find(name, connection->database);
  if(res) {
    sprintf(response, "Y:%c%c:", mode_s[0], mode_s[1]);
    t = response+5;
    switch(mode_s[3]) {
      case 'T':
        t += counter_tostring(&res->table_written, COUNTER_HEX32, t, 255-(t-response));
        break;
      case 'I':
        t += counter_tostring(&res->index_written, COUNTER_HEX32, t, 255-(t-response));
        break;
    }
    *t = '\0';
  } else {
    sprintf(response, "E:ErrorRes");
  }
  return connection_add_response(connection, TXlockRequest_CreateStaticString(response, -1));
}

static json_t *
procstatus(json_t *j, lockd_connection *connection)
{
  json_t *r = json_object();
  json_t *ra = json_array();
  json_t *js;

  lockd_connection *c = connection_enumerate(NULL);

  (void)j; /* Options ? */
  while(c)
  {
    js = connection_to_json(c);
    if (c == connection) {
      json_object_set_new(js, "me", json_true());
      /* This is my connection */
    }
    json_array_append_new(ra, js);
    c = connection_enumerate(c);
  }
  json_object_set_new(r, "connections", ra);
  json_object_set_new(r, "resources", resource_dump_json(NULL));
  return r;
}

static json_t *
proccounter(json_t *j, lockd_connection *connection)
{
  json_t *t, *r = json_object();
  lockd_counter res;
  char tmpbuf[65];

  (void)connection;
  (void)j;
  counter_get(&res);
  counter_tostring(&res, COUNTER_HEX32, tmpbuf, sizeof(tmpbuf));
  t = json_string(tmpbuf);
  json_object_set_new(r, "counter", t);
  return r;
}

static int
proccmd(json_t *j, lockd_connection *connection)
{
  const char *key;
  json_t *r = NULL;
  json_t *value;

  json_object_foreach(j, key, value) {
    if(!strcmp(key, "lock")) {
      r = proclock(value, connection);
    }
    if(!strcmp(key, "unlock")) {
      r = procunlock(value, connection);
    }
    if(!strcmp(key, "connect"))
    {
      r = procconnect(value, connection);
    }
    if(!strcmp(key, "status"))
    {
      r = procstatus(value, connection);
    }
    if(!strcmp(key, "counter"))
    {
      r = proccounter(value, connection);
    }
    if(!strcmp(key, "cleanup"))
    {
      r = proccleanup(value, connection);
    }
  }
  if(!r) return 0;
  return connection_add_response(connection, TXlockRequest_CreateJson(r));
}

void
readcb(struct bufferevent *bev, void *ctx)
{
  struct evbuffer *input, *output;
  char *line, *cmd_s, *cmd_e;
  size_t cmd_len;
  size_t n;
  json_t *j, *t, *tl;
  json_error_t e;
  lockd_connection *connection = ctx;

  input = bufferevent_get_input(bev);
  output = bufferevent_get_output(bev);

  if(connection->response) {
    return;
  }

  if ((line = evbuffer_readln(input, &n, EVBUFFER_EOL_LF))) {
    connection->response_count = 0;
    /*
     * Line format JSON: {"command":....}
     * Get past the {" at
    **/
    if(logfile) {
      fprintf(logfile, "%p< %s\n", connection, line);
    }
    for (cmd_s = line; ((*cmd_s != '\0') && isspace(*cmd_s)); cmd_s++);
    connection->command_format = CMD_SHORT_TEXT;
    switch(*cmd_s) {
      case 'L':
        proclock_st(cmd_s, connection);
        free(line);
        return;
      case 'U':
        procunlock_st(cmd_s, connection);
        free(line);
        return;
      case 'Q':
        procquery_st(cmd_s, connection);
        free(line);
        return;
      case '{': connection->command_format = CMD_JSON; break;
      default:
        connection_add_response(connection, TXlockRequest_CreateStaticString("Unknown", 7));
        free(line);
        return;
    }
    for(cmd_s = line; ((*cmd_s != '\0') && (*cmd_s != '{')); cmd_s++);
    if(*cmd_s == '\0') goto error;
    for(cmd_e = cmd_s, cmd_len = 0; ((*cmd_e != '\0') && (*cmd_e != '\"')); cmd_e++, cmd_len++);
    switch(cmd_len) {
      case 4:
        if (!strncmp(cmd_s, "lock", 4)) {
          proclock_s(line, connection);
          free(line);
          return;
        }
    }
    j = json_loads(line, 0, &e);
    if(!j) {
      connection->command_count = 1;
      t = error_json(__func__, __LINE__, "Invalid JSON");
      tl = json_string(line);
      json_object_set_new(t, "input", tl);
      connection_add_response(connection, TXlockRequest_CreateJson(t));
    } else {
      switch(json_typeof(j)) {
        case JSON_OBJECT:
          connection->command_count = 1;
          proccmd(j, connection);
          break;
        default:
          connection_add_response(connection, TXlockRequest_CreateJson(error_json(__func__, __LINE__, "Not a JSON object")));
      }
      json_decref(j);
    }
    if(line) free(line);
    return;
  error:
    t = error_json(__func__, __LINE__, "Invalid Command");
    connection_add_response(connection, TXlockRequest_CreateJson(t));
    if(line) free(line);
    return;
  }

  if (evbuffer_get_length(input) >= MAX_LINE) {
      /* Too long; just process what there is and go on so that the buffer
       * doesn't grow infinitely long. */
      char buf[1024];
      while (evbuffer_get_length(input)) {
          evbuffer_remove(input, buf, sizeof(buf));
      }
      evbuffer_add(output, "{\"error\":true}", 14);
      evbuffer_add(output, "\n", 1);
  }
}

static void
connection_drop(lockd_connection *c)
/* Closes `c' and releases its locks. */
{
  bufferevent_free(c->bev);
  connection_delete(c);
  if (active_conns > 0) active_conns--;
  last_activity = time(NULL);
}

void
errorcb(struct bufferevent *bev, short error, void *ctx)
{
  /* EOF (closed), or an error -- including a keepalive probe answered
   * with a reset or never answered: the client is gone either way. */
  (void)bev;
  (void)error;
  connection_drop((lockd_connection *)ctx);
}

static void
set_keepalive(int fd)
/* A client whose end vanished without a close never sends EOF; without
 * probes its locks would be held forever.  Probes start after
 * keepalive_idle seconds, every idle/6 seconds, 3 tries. */
{
  int on = 1, idle = keepalive_idle, cnt = 3;
  int intvl = keepalive_idle >= 6 ? keepalive_idle / 6 : 1;

  if (keepalive_idle <= 0) return;
  setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
#if defined(TCP_KEEPIDLE)
  setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
#elif defined(TCP_KEEPALIVE)                    /* macOS */
  setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &idle, sizeof(idle));
#endif
#ifdef TCP_KEEPINTVL
  setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
#endif
#ifdef TCP_KEEPCNT
  setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
#endif
  (void)idle; (void)intvl; (void)cnt;
}

void
do_accept(evutil_socket_t listener, short event, void *arg)
{
    struct event_base *base = arg;
    struct sockaddr_storage ss;
    socklen_t slen = sizeof(ss);
    int fd = accept(listener, (struct sockaddr*)&ss, &slen);

    if (fd < 0) {
        perror("accept");
#ifdef WIN32
    } else if (fd > FD_SETSIZE) {
        close(fd);
#endif
    } else {
        lockd_connection *ctx = NULL;
        evutil_make_socket_nonblocking(fd);
        set_keepalive(fd);
        connection_create(&ctx);
        ctx->bev = bufferevent_socket_new(base, fd, BEV_OPT_CLOSE_ON_FREE);
        bufferevent_setcb(ctx->bev, readcb, NULL, errorcb, (void *)ctx);
        bufferevent_setwatermark(ctx->bev, EV_READ, 0, MAX_LINE);
        bufferevent_enable(ctx->bev, EV_READ|EV_WRITE);
        active_conns++;
        last_activity = time(NULL);
    }
    (void)event;
}

/* Periodic idle check: exits the loop cleanly when there have been no
   active connections for at least `idle_seconds`.  Re-arms itself. */
static void
idle_check_cb(evutil_socket_t fd, short events, void *arg)
{
    (void)fd; (void)events; (void)arg;
    if (active_conns == 0 && idle_seconds > 0 &&
        time(NULL) - last_activity >= (time_t)idle_seconds)
    {
        event_base_loopexit(g_base, NULL);
        return;
    }
    {
        struct timeval tv;
        tv.tv_sec  = (idle_seconds > 4) ? (idle_seconds / 4) : 1;
        tv.tv_usec = 0;
        event_add(idle_check_event, &tv);
    }
}

static evutil_socket_t
listen_tcp(int port)
/* Returns the listening socket, or -1 (see errno). */
{
    struct sockaddr_in sin;
    evutil_socket_t skt;
    int e;

    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(port);
    if (inet_pton(AF_INET, bind_addr, &sin.sin_addr) != 1)  /* checked in main */
        return -1;
    if ((skt = socket(AF_INET, SOCK_STREAM, 0)) < 0)
        return -1;
    evutil_make_socket_nonblocking(skt);
#ifndef WIN32
    {
        int one = 1;
        setsockopt(skt, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    }
#endif
    if (bind(skt, (struct sockaddr*)&sin, sizeof(sin)) < 0 || listen(skt, 1024) < 0) {
        e = errno;
        close(skt);
        errno = e;
        return -1;
    }
    return skt;
}

static evutil_socket_t
listen_range(void)
/* Listens on the first usable port of the range.  There must be only one
 * lock server in it, so if another is there this one is not needed: exits. */
{
    evutil_socket_t skt = -1;
    int port, tries, found;

    for (port = TX_LOCK_PORT_HI; port >= TX_LOCK_PORT_LO && skt < 0; port--) {
        for (tries = 0; tries < 5 && (skt = listen_tcp(port)) < 0; tries++) {
            if (errno != EADDRINUSE)        /* e.g. a port Windows reserves */
                break;
            if ((found = TXlockServerFind(port, port)) > 0)
                exit(0);
            if (found < 0) {
                fprintf(stderr, "texislockd: no answer from port %d, which may be a stopped lock server\n", port);
                exit(1);
            }
            /* another program, or a lock server about to listen */
            usleep(50000);
        }
        if (skt >= 0)
            break;
    }
    if (skt < 0) {
        fprintf(stderr, "texislockd: no usable port from %d to %d: %s\n",
                TX_LOCK_PORT_HI, TX_LOCK_PORT_LO, strerror(errno));
        return -1;
    }
    /* One may be on a lower port, from when this one was taken */
    if (port > TX_LOCK_PORT_LO && TXlockServerFind(port - 1, TX_LOCK_PORT_LO) > 0)
        exit(0);
    return skt;
}

static evutil_socket_t
listen_unix(void)
/* Listens on listen_path.  A lock on <path>.lock, held while running, shows
 * whether a socket file that is already there is in use or left over. */
{
#ifdef _WIN32
    return -1;
#else
    struct sockaddr_un sun;
    struct stat st;
    char lockpath[PATH_MAX + 8];
    evutil_socket_t skt;
    int lfd;

    snprintf(lockpath, sizeof(lockpath), "%s.lock", listen_path);
    if ((lfd = open(lockpath, O_RDWR|O_CREAT, 0600)) < 0) {
        perror(lockpath);
        return -1;
    }
    if (flock(lfd, LOCK_EX|LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK)
            exit(0);                        /* one is running */
        perror(lockpath);
        return -1;
    }
    if (lstat(listen_path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            fprintf(stderr, "texislockd: %s exists and is not a socket\n", listen_path);
            return -1;
        }
        unlink(listen_path);
    }
    memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    strcpy(sun.sun_path, listen_path);      /* length checked in main */
    if ((skt = socket(AF_UNIX, SOCK_STREAM, 0)) < 0 ||
        bind(skt, (struct sockaddr*)&sun, sizeof(sun)) < 0 || listen(skt, 1024) < 0) {
        perror(listen_path);
        return -1;
    }
    evutil_make_socket_nonblocking(skt);
    return skt;                             /* lfd stays open */
#endif
}

int
run(void)
{
    evutil_socket_t listener;
    struct event_base *base;
    struct event *listener_event;

    if (*listen_path)
        listener = listen_unix();
    else if (listen_port) {
        if ((listener = listen_tcp(listen_port)) < 0)
            perror("bind");
    } else
        listener = listen_range();
    if (listener < 0)
        return -1;

    base = event_base_new();
    if (!base)
        return -1;

    listener_event = event_new(base, listener, EV_READ|EV_PERSIST, do_accept, (void*)base);
    /*XXX check it */
    event_add(listener_event, NULL);

    if (idle_seconds > 0) {
        struct timeval tv;
        g_base = base;
        last_activity = time(NULL);
        idle_check_event = event_new(base, -1, 0, idle_check_cb, NULL);
        tv.tv_sec  = (idle_seconds > 4) ? (idle_seconds / 4) : 1;
        tv.tv_usec = 0;
        event_add(idle_check_event, &tv);
    }

    event_base_dispatch(base);

    if (*listen_path)
        unlink(listen_path);                /* still holding its lock */
    return 0;
}


int
main(int c, char **v)
{
  int dologging = 0;
  int foreground = 0;
  int unlink_self = 0;
  int saw_recognized_opt = 0;
  const char *addr = getenv(TX_LOCK_SERVER_ENV);

  // increase ulimit -n to max
  struct rlimit rlp;

  /* set max files open limit to hard limit */
  getrlimit(RLIMIT_NOFILE, &rlp);
  rlp.rlim_cur = rlp.rlim_max;
  setrlimit(RLIMIT_NOFILE, &rlp);

  /* CLI options.  -i N / --idle N : self-exit after N idle seconds.
                   -f / --foreground : do not daemonize.
                   -d / --daemon     : explicit daemonize (default for these args).
                   -a A / --address A: where to listen: a port, or unix:/path.  Default:
                                       $TEXIS_LOCK_SERVER, else the port range.
     Backward compat: bare 'texislockd' (c==1) still daemonizes.
     Unrecognized args keep the historical "any arg = stay foreground" path. */
  for (int i = 1; i < c; i++) {
    if ((!strcmp(v[i], "-i") || !strcmp(v[i], "--idle")) && i + 1 < c) {
      idle_seconds = atoi(v[++i]);
      if (idle_seconds < 0) idle_seconds = 0;
      saw_recognized_opt = 1;
    } else if (!strcmp(v[i], "-f") || !strcmp(v[i], "--foreground")) {
      foreground = 1;
      saw_recognized_opt = 1;
    } else if (!strcmp(v[i], "-d") || !strcmp(v[i], "--daemon")) {
      saw_recognized_opt = 1;
    } else if (!strcmp(v[i], "-u") || !strcmp(v[i], "--unlink-self")) {
      unlink_self = 1;
      saw_recognized_opt = 1;
    } else if ((!strcmp(v[i], "-b") || !strcmp(v[i], "--bind")) && i + 1 < c) {
      bind_addr = v[++i];                       /* default 127.0.0.1 */
      saw_recognized_opt = 1;
    } else if ((!strcmp(v[i], "-a") || !strcmp(v[i], "--address")) && i + 1 < c) {
      addr = v[++i];
      saw_recognized_opt = 1;
    } else if ((!strcmp(v[i], "-k") || !strcmp(v[i], "--keepalive")) && i + 1 < c) {
      keepalive_idle = atoi(v[++i]);            /* 0 = off */
      if (keepalive_idle < 0) keepalive_idle = 0;
      saw_recognized_opt = 1;
    }
    /* Unknown args are ignored here (no help/usage to preserve old silent behavior). */
  }

  {
    struct in_addr a;
    if (inet_pton(AF_INET, bind_addr, &a) != 1) {
      fprintf(stderr, "texislockd: --bind needs an IPv4 address, not '%s'\n", bind_addr);
      return 1;
    }
  }

  if (TXlockServerParse(addr ? addr : "", &listen_port, listen_path, sizeof(listen_path)) != 0) {
    fprintf(stderr, "texislockd: invalid address '%s': need a port number or unix:/path\n", addr);
    return 1;
  }

  /* If we were extracted to a tempfile (bundled launch), remove the on-disk
     copy now -- the running process keeps the inode alive via its mapping. */
  if (unlink_self && v[0] && v[0][0] == '/') {
    (void)unlink(v[0]);
  }

  if ((c == 1) || (saw_recognized_opt && !foreground)) {
    daemon(0, 0);
  }
  signal(SIGPIPE, SIG_IGN);             /* a client may go away at any time */
  setvbuf(stdout, NULL, _IONBF, 0);
  logfile = NULL;
  if(dologging) {
    logfile = fopen("/tmp/lockserver.log", "w");
  }
  return run();
}
