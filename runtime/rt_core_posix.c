/* canopy runtime: native cores posix and errno. */
#include "rt_internal.h"
#if defined(__unix__) || defined(__APPLE__)
#include <sys/ioctl.h>
#endif
#include "rt_core_posix_fs.inc"
#include "rt_core_posix.inc"
