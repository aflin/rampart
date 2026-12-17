#include "txcoreconfig.h"
#ifdef LOCK_SERVER

/* Finding the lock server.  Used by the clients (lockclient.c) and by
 * texislockd itself, so it needs only sockets and jansson: calling the rest
 * of texis from here would link all of it into texislockd. */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#ifndef RP_TEXIS_POSIX_WIN
#  include <sys/un.h>
#endif
#include <netinet/in.h>
#include <arpa/inet.h>
#include <jansson.h>
#include "lockserver.h"

/* ------------------------------------------------------------------------
 * Which lock server.
 *
 * Every process using a database must use the same lock server, or their
 * locks do not see each other.  So nothing here guesses: a bad address is an
 * error, not the default; the whole port range is searched for a running
 * server before one is started; and a port that accepts but does not answer
 * (perhaps a lock server that is stopped or swapped out) is an error too,
 * not a reason to move on to the next port.
 */
#define TX_LOCK_ANSWER_MS	10000	/* a lock server answers at once */

int
TXlockServerParse(const char *addr, int *port, char *path, size_t pathSz)
/* Reads a lock server address: "" (the default: look for it in the port
 * range), a port number on 127.0.0.1, or "unix:/absolute/path".  Sets
 * `*port' (0 if not a port) and `path' ("" if not a socket).  Returns 0, or
 * -1 if `addr' is none of these. */
{
  char *e;
  long n;

  *port = 0;
  *path = '\0';
  if(!*addr) return 0;
  if(!strncmp(addr, "unix:", 5)) {
#ifdef RP_TEXIS_POSIX_WIN
    return -1;                          /* TCP only on native Windows */
#else
    struct sockaddr_un sun;

    addr += 5;
    if(*addr != '/' || strlen(addr) >= sizeof(sun.sun_path) || strlen(addr) >= pathSz)
      return -1;
    strcpy(path, addr);
    return 0;
#endif
  }
  if(*addr < '0' || *addr > '9') return -1;
  n = strtol(addr, &e, 10);
  if(*e || n < 1 || n > 65535) return -1;
  *port = (int)n;
  return 0;
}

static int
txLockHello(int skt, json_t *hello, json_t **reply)
/* Sends `hello' on a new connection and reads the answer, which shows
 * whether a lock server is there.  Sets `*reply' (caller frees) if so. */
{
  char *msg, buf[4096];
  size_t have = 0, len, off = 0;
  int ret = TXLS_NONE, n;
  struct pollfd pfd;
  json_error_t e;
  json_t *j;

  *reply = NULL;
  msg = json_dumps(hello, JSON_COMPACT);
  if(!msg) return ret;
  len = strlen(msg);
  msg[len++] = '\n';                    /* over the nul: sent by length */
  while(off < len) {
    n = send(skt, msg + off, len - off, 0);
    if(n <= 0) goto done;
    off += n;
  }
  while(have < sizeof(buf) - 1) {
    pfd.fd = skt;
    pfd.events = POLLIN;
    pfd.revents = 0;
    do n = poll(&pfd, 1, TX_LOCK_ANSWER_MS); while(n < 0 && errno == EINTR);
    if(n == 0) {
      if(!have) ret = TXLS_SILENT;      /* else it said something else */
      goto done;
    }
    if(n < 0) goto done;
    do n = recv(skt, buf + have, sizeof(buf) - 1 - have, 0); while(n < 0 && errno == EINTR);
    if(n <= 0) goto done;               /* closed, or not a lock server */
    have += n;
    buf[have] = '\0';
    if((j = json_loads(buf, 0, &e)) != NULL) {
      if(json_is_true(json_object_get(j, "success")) ||
         json_is_string(json_object_get(j, "counter"))) {
        *reply = j;
        ret = TXLS_OK;
      } else
        json_decref(j);
      goto done;
    }
    if(strchr(buf, '\n')) goto done;
  }
done:
  free(msg);
  return ret;
}

static int
txLockOpen(const char *path, int port)
/* Returns a connection to unix socket `path', or if "", `port'; or -1. */
{
  struct sockaddr_in sin;
  struct sockaddr *sa = (struct sockaddr *)&sin;
  socklen_t len = sizeof(sin);
  int skt, r;
#ifndef RP_TEXIS_POSIX_WIN
  struct sockaddr_un sun;

  if(*path) {
    memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    strcpy(sun.sun_path, path);         /* TXlockServerParse() checked it */
    sa = (struct sockaddr *)&sun;
    len = sizeof(sun);
  }
#endif
  memset(&sin, 0, sizeof(sin));
  sin.sin_family = AF_INET;
  sin.sin_port = htons((unsigned short)port);
  sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if((skt = socket(*path ? AF_UNIX : AF_INET, SOCK_STREAM, 0)) < 0) return -1;
  fcntl(skt, F_SETFD, FD_CLOEXEC);
  do r = connect(skt, sa, len); while(r != 0 && (errno == EINTR || errno == EALREADY));
  if(r != 0 && errno != EISCONN) {
    close(skt);
    return -1;
  }
  return skt;
}

static int
txLockTry(const char *path, int port, json_t *hello, int *skt, json_t **reply)
/* One address.  On TXLS_OK sets `*skt', open, and `*reply'. */
{
  int r;

  if((*skt = txLockOpen(path, port)) < 0) return TXLS_NONE;
  r = txLockHello(*skt, hello, reply);
  if(r != TXLS_OK) {
    close(*skt);
    *skt = -1;
  }
  return r;
}

static unsigned
txLockListening(int hi, int lo)
/* Which of ports `hi' down to `lo' accept a connection: bit 0 is `hi'.
 * Asks all at once: Windows takes 2 seconds to report a refused one. */
{
  int skts[32], n = hi - lo + 1, i, left, msec = 3000, err;
  unsigned open = 0;
  struct pollfd pfds[32];
  struct sockaddr_in sin;
  socklen_t len;

  if(n > 32) n = 32;
  for(i = left = 0; i < n; i++) {
    pfds[i].fd = -1;
    pfds[i].events = POLLOUT;
    pfds[i].revents = 0;
    if((skts[i] = socket(AF_INET, SOCK_STREAM, 0)) < 0) continue;
    fcntl(skts[i], F_SETFD, FD_CLOEXEC);
    fcntl(skts[i], F_SETFL, fcntl(skts[i], F_GETFL, 0) | O_NONBLOCK);
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((unsigned short)(hi - i));
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if(connect(skts[i], (struct sockaddr *)&sin, sizeof(sin)) == 0)
      open |= 1u << i;
    else if(errno == EINPROGRESS || errno == EWOULDBLOCK) {
      pfds[i].fd = skts[i];
      left++;
    }
  }
  while(left > 0 && msec > 0) {
    if(poll(pfds, n, 100) < 0 && errno != EINTR) break;
    msec -= 100;                        /* at most: an answer wakes it early */
    for(i = 0; i < n; i++) {
      if(pfds[i].fd < 0 || !pfds[i].revents) continue;
      err = 0;
      len = sizeof(err);
      if(getsockopt(skts[i], SOL_SOCKET, SO_ERROR, (char *)&err, &len) == 0 && !err)
        open |= 1u << i;
      pfds[i].fd = -1;
      pfds[i].revents = 0;
      left--;
    }
  }
  for(i = 0; i < n; i++)
    if(skts[i] >= 0) close(skts[i]);
  return open;
}

static int
txLockSearch(int hi, int lo, json_t *hello, int *port, int *skt, json_t **reply)
/* The first lock server on ports `hi' down to `lo'.  Sets `*port' to its
 * port, or on TXLS_SILENT to the one that did not answer. */
{
  unsigned open;
  int r;

  /* nearly always the first: try it alone */
  *port = hi;
  r = txLockTry("", hi, hello, skt, reply);
  if(r != TXLS_NONE || hi <= lo) return r;
  open = txLockListening(hi - 1, lo);
  for(*port = hi - 1; open; open >>= 1, (*port)--) {
    if(!(open & 1)) continue;
    r = txLockTry("", *port, hello, skt, reply);
    if(r != TXLS_NONE) return r;
  }
  return TXLS_NONE;
}

int
TXlockServerConnect(const char *path, int port, json_t *hello, int *at, int *skt, json_t **reply)
/* Connects to the lock server on unix socket `path', else (if "") on `port',
 * else (if 0) on the first port of the range that has one, and sends `hello'.
 * Returns TXLS_OK and sets `*skt' and `*reply' (caller's to close and free);
 * or TXLS_NONE; or TXLS_SILENT if what is there does not answer.  Sets `*at'
 * to the port concerned. */
{
  *skt = -1;
  *reply = NULL;
  *at = port;
  if(*path || port) return txLockTry(path, port, hello, skt, reply);
  return txLockSearch(TX_LOCK_PORT_HI, TX_LOCK_PORT_LO, hello, at, skt, reply);
}

int
TXlockServerFind(int hi, int lo)
/* For texislockd: the port of the first lock server on ports `hi' down to
 * `lo', 0 if there is none, or -1 if one of them accepts but is silent. */
{
  json_t *hello = json_object(), *reply = NULL;
  int r, port, skt = -1;

  json_object_set_new(hello, "counter", json_object());
  r = txLockSearch(hi, lo, hello, &port, &skt, &reply);
  if(skt >= 0) close(skt);
  if(reply) json_decref(reply);
  json_decref(hello);
  return r == TXLS_OK ? port : r == TXLS_SILENT ? -1 : 0;
}

#endif /* LOCK_SERVER */
