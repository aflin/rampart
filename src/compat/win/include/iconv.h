/* iconv.h -- Windows stand-in; see rp_compat.h.  MIT license.
 *
 * Built on the Windows code page converters (MultiByteToWideChar), so it
 * needs no library and stays permissively licensed (GNU libiconv is LGPL).
 * Converts TO "UTF-8" only, from:
 *   UTF-8, UTF-16LE, UTF-16BE, WINDOWS-1250..1258, ISO-8859-1..9, -13, -15,
 *   KOI8-R, KOI8-U, MACINTOSH, MAC-CYRILLIC, SHIFT_JIS/CP932, EUC-JP,
 *   ISO-2022-JP, EUC-KR/CP949, GBK/GB2312/CP936, GB18030, BIG5/BIG5-HKSCS.
 * Anything else makes iconv_open() fail with EINVAL.  Errors follow POSIX:
 * EILSEQ for invalid input, EINVAL for an incomplete sequence at the end of
 * the input, E2BIG when the output buffer is full.  ISO-2022-JP is
 * stateful and is converted a whole buffer at a time.
 */
#ifndef RPC_ICONV_H
#define RPC_ICONV_H
#include "rp_compat.h"

typedef struct rpc_iconv *iconv_t;

#ifdef __cplusplus
extern "C" {
#endif
iconv_t rpc_iconv_open(const char *tocode, const char *fromcode);
size_t  rpc_iconv(iconv_t cd, char **inbuf, size_t *inleft, char **outbuf, size_t *outleft);
int     rpc_iconv_close(iconv_t cd);
#ifdef __cplusplus
}
#endif

#define iconv_open  rpc_iconv_open
#define iconv       rpc_iconv
#define iconv_close rpc_iconv_close
#endif
