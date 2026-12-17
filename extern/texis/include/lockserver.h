#ifndef LOCKSERVER_H
#define LOCKSERVER_H

#include <stddef.h>

/* Which lock server: this environment variable, read by the clients and by
 * texislockd.  See TXlockServerParse() in lockclient.c for the values. */
#define TX_LOCK_SERVER_ENV	"TEXIS_LOCK_SERVER"
/* with none given: the first port in this range, from the top, that has one */
#define TX_LOCK_PORT_HI		40713
#define TX_LOCK_PORT_LO		40700

int	TXlockServerParse(const char *addr, int *port, char *path, size_t pathSz);
/* TXlockServerConnect() */
enum { TXLS_OK, TXLS_NONE, TXLS_SILENT };

struct json_t;
int	TXlockServerConnect(const char *path, int port, struct json_t *hello,
	                    int *at, int *skt, struct json_t **reply);
int	TXlockServerSet(const char *addr);
int	TXlockServerFind(int hi, int lo);

#endif /* LOCKSERVER_H */
