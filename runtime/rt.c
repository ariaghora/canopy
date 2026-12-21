/* canopy runtime amalgamation: includes all standalone plain-C11 translation units.
 * Canopy's driver compiles each rt_*.c unit individually into its build cache and links them as a static archive;
 * this file keeps single-TU compilation (e.g. tests/big_driver.c, tests/difftest.py, cc prog.c runtime/rt.c) working identically. */
#ifdef CANOPY_WITH_PYBRIDGE
#define PY_SSIZE_T_CLEAN
#include <Python.h>
#endif
#include "rt_codecs.c"
#include "rt_base.c"
#include "rt_gc.c"
#include "rt_unicode.c"
#include "rt_str.c"
#include "rt_big.c"
#include "rt_cont.c"
#include "rt_val.c"
#include "rt_set.c"
#include "rt_bytes.c"
#include "rt_complex.c"
#include "rt_meth.c"
#include "rt_obj.c"
#include "rt_cls.c"
#include "rt_exc.c"
#include "rt_fmt.c"
#include "rt_iterfn.c"
#include "rt_gen.c"
#include "rt_math.c"
#include "rt_tstr.c"
#include "rt_core.c"
#include "rt_core_random.c"
#include "rt_core_itertools.c"
#include "rt_core_sys.c"
#include "rt_core_posix.c"
#include "rt_core_io.c"
#include "rt_core_time.c"
#include "rt_core_thread.c"
#include "rt_core_builtins.c"
#include "rt_core_bisect.c"
#include "rt_core_sha2.c"
#include "rt_core_operator.c"
#include "rt_core_abc.c"
#include "rt_core_genalias.c"
#include "rt_core_atexit.c"
#include "rt_core_gc.c"
#include "rt_core_collections.c"
#include "rt_core_sre.c"
#include "rt_core_types.c"
#include "rt_core_codecs.c"
#include "rt_core_eval.c"
#include "rt_core_cmath.c"
#include "rt_core_contextvars.c"
#include "rt_core_string.c"
#include "rt_core_imp.c"
#include "rt_core_signal.c"
#include "rt_core_opcode.c"
#include "rt_core_struct.c"
#include "rt_core__typing.c"
#include "rt_core_tokenize.c"
#include "rt_core_unicodedata.c"
#include "rt_core_array.c"
#include "rt_core_warnings.c"
#include "rt_core_ast.c"
#include "rt_core_marshal.c"
#include "rt_core_select.c"
#include "rt_core_posixsubprocess.c"
#include "rt_core_termios.c"
#include "rt_core_fcntl.c"
#include "rt_core_socket.c"
#include "rt_core_binascii.c"
#include "rt_core_scproxy.c"
#include "rt_core_functools.c"
#include "rt_core_math.c"
#ifdef CANOPY_WITH_PYBRIDGE
#include "rt_pybridge.c"
#endif
#ifdef CANOPY_WITH_SQLITE3
#include "rt_core_sqlite3.c"
#endif
#ifdef CANOPY_WITH_PYEXPAT
#include "rt_core_pyexpat.c"
#endif
#ifdef CANOPY_WITH_ZLIB
#include "rt_core_zlib.c"
#endif
#ifdef CANOPY_WITH_BZ2
#include "rt_core_bz2.c"
#endif
#ifdef CANOPY_WITH_LZMA
#include "rt_core_lzma.c"
#endif
#ifdef CANOPY_WITH_SSL
#include "rt_core_ssl.c"
#endif
#ifdef CANOPY_WITH_HASHLIB
#include "rt_core_hashlib.c"
#endif
#ifdef CANOPY_WITH_CTYPES
#include "rt_core_ctypes.c"
#endif
#ifdef CANOPY_WITH_CFFI_BACKEND
#include "rt_core_cffi_backend.c"
#endif
