/* canopy runtime: native core `_sqlite3` (CPython 3.15.3 Modules/_sqlite/).
 * Included by rt_core_sqlite3.c (and rt.c when CANOPY_WITH_SQLITE3 is defined).
 * Plain ISO C11 + libsqlite3. */

static void nm_build__sqlite3(rt_obj *m)
{
    (void)m;
}

void rt_reg_mod__sqlite3(void) { rt_native_register("_sqlite3", nm_build__sqlite3); }
