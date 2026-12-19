/* canopy runtime: native core pyexpat (CPython 3.15.3 Modules/pyexpat.c).
 * Compiled and linked on demand ONLY when the program imports pyexpat / xml.parsers.expat. */
#include "rt_internal.h"
#ifndef XML_DTD
#define XML_DTD 1
#endif
#include <expat.h>
#include "rt_core_pyexpat.inc"
