/* canopy runtime: native core `_lzma` (CPython 3.15.3 Modules/_lzmamodule.c).
 * Compiled and linked on demand ONLY when the program imports _lzma / lzma. */
#include "rt_internal.h"
#ifdef CANOPY_WITH_LZMA
#include <lzma.h>
#include "rt_core_lzma.inc"
#endif
