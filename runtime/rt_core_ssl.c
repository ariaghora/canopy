/* canopy runtime: native core _ssl (CPython 3.15.3 Modules/_ssl.c, OpenSSL 3+/4 API).
 * Compiled and linked on demand ONLY when the program imports _ssl / ssl. */
#include "rt_internal.h"
#ifdef CANOPY_WITH_SSL
#if defined(__unix__) || defined(__APPLE__)
#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#endif
#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/crypto.h>
#include <openssl/dh.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/objects.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include "rt_core_ssl.inc"
#else
typedef int rt_core_ssl_unused_tu;
#endif
