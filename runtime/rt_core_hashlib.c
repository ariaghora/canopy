/* canopy runtime: native core _hashlib (CPython Modules/_hashopenssl.c, OpenSSL 3+/4 EVP API).
 * Compiled and linked on demand ONLY when the program imports _hashlib / hashlib. */
#include "rt_internal.h"
#ifdef CANOPY_WITH_HASHLIB
#include <ctype.h>
#include <limits.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/params.h>
#include "rt_core_hashlib.inc"
#else
typedef int rt_core_hashlib_unused_tu;
#endif
