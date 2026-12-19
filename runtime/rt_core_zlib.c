/* canopy runtime: native core zlib (CPython 3.15.3 Modules/zlibmodule.c).
 * Compiled and linked on demand ONLY when the program imports zlib. */
#include "rt_internal.h"
#include <zlib.h>
#include "rt_core_zlib.inc"
