/* canopy runtime: native core _cffi_backend (zero libpython, on-demand libffi).
 * Compiled and linked on demand ONLY when the program imports _cffi_backend / cffi
 * or loads a precompiled CFFI 1.0 API-mode .so wheel (e.g. raylib._raylib_cffi). */
#include "rt_internal.h"
#ifdef CANOPY_WITH_CFFI_BACKEND
#include <dlfcn.h>
#include <ffi.h>
#include "rt_core_cffi_backend.inc"
#else
typedef int rt_core_cffi_backend_unused_tu;
#endif
