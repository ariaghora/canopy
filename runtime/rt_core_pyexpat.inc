/* canopy runtime: native core `pyexpat` (CPython 3.15.3 Modules/pyexpat.c).
 * Included by rt_core_pyexpat.c (and rt.c when CANOPY_WITH_PYEXPAT is defined).
 * Plain ISO C11 + libexpat. */

static void nm_build_pyexpat(rt_obj *m)
{
    (void)m;
}

void rt_reg_mod_pyexpat(void) { rt_native_register("pyexpat", nm_build_pyexpat); }
