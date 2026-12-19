/* canopy runtime: opt-in libpython bridge (--pybridge).
 * Compiled ONLY when --pybridge is passed (with -DCANOPY_WITH_PYBRIDGE and -I<INCLUDEPY>).
 * Without CANOPY_WITH_PYBRIDGE, this file compiles as an empty ISO C11 translation unit so
 * default builds and tests/portable_native.py never touch <Python.h> or link libpython. */
#ifdef CANOPY_WITH_PYBRIDGE
#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include "rt_internal.h"
#include "rt_pybridge.inc"
#else
typedef int rt_pybridge_unused_c11_tu_;
#endif
