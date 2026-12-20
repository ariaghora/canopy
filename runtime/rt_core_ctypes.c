/* canopy runtime: native core _ctypes (CPython 3.15.3 Modules/_ctypes, on-demand libffi).
 * Compiled and linked on demand ONLY when the program imports _ctypes / ctypes. */
#include "rt_internal.h"
#ifdef CANOPY_WITH_CTYPES
#include <dlfcn.h>
#include <ffi.h>
#include "rt_core_ctypes.inc"
#else
typedef int rt_core_ctypes_unused_tu;
#endif
