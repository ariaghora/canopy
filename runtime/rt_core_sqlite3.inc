/* canopy runtime: native core `_sqlite3` (CPython 3.15.3 Modules/_sqlite/).
 * Included by rt_core_sqlite3.c (and rt.c when CANOPY_WITH_SQLITE3 is defined).
 * Plain ISO C11 + libsqlite3. */

#if defined(__unix__) || defined(__APPLE__)
#include <time.h>
#endif

#define SQ3_ISDUM(v) ((v).bits == rt_val_dummy().bits)
#include <limits.h>

static int sq3_callable(rt_val v)
{
    rt_val r = rt_f3_callable(&v, 1);
    return rt_vtruthy(r) ? 1 : 0;
}

/* ---------- Constants ---------- */
#define SQ3_PARSE_DECLTYPES 1
#define SQ3_PARSE_COLNAMES  2
#define SQ3_LEGACY_TRANSACTION_CONTROL (-1)

enum {
    SQ3_ISO_NONE = 0,
    SQ3_ISO_EMPTY = 1,
    SQ3_ISO_DEFERRED = 2,
    SQ3_ISO_IMMEDIATE = 3,
    SQ3_ISO_EXCLUSIVE = 4
};

/* ---------- Exception Hierarchy ---------- */
static rt_class *sq3_exc_bases[1] = { &rt_exc_Exception };
static rt_class sq3_exc_Error = {
    .name = "Error", .size = sizeof(struct rt_exc), .bases = sq3_exc_bases, .nbases = 1, .is_exc = 1
};
static rt_class sq3_exc_Warning = {
    .name = "Warning", .size = sizeof(struct rt_exc), .bases = sq3_exc_bases, .nbases = 1, .is_exc = 1
};
static rt_class *sq3_err_bases[1] = { &sq3_exc_Error };
static rt_class sq3_exc_InterfaceError = {
    .name = "InterfaceError", .size = sizeof(struct rt_exc), .bases = sq3_err_bases, .nbases = 1, .is_exc = 1
};
static rt_class sq3_exc_DatabaseError = {
    .name = "DatabaseError", .size = sizeof(struct rt_exc), .bases = sq3_err_bases, .nbases = 1, .is_exc = 1
};
static rt_class *sq3_dberr_bases[1] = { &sq3_exc_DatabaseError };
static rt_class sq3_exc_DataError = {
    .name = "DataError", .size = sizeof(struct rt_exc), .bases = sq3_dberr_bases, .nbases = 1, .is_exc = 1
};
static rt_class sq3_exc_OperationalError = {
    .name = "OperationalError", .size = sizeof(struct rt_exc), .bases = sq3_dberr_bases, .nbases = 1, .is_exc = 1
};
static rt_class sq3_exc_IntegrityError = {
    .name = "IntegrityError", .size = sizeof(struct rt_exc), .bases = sq3_dberr_bases, .nbases = 1, .is_exc = 1
};
static rt_class sq3_exc_InternalError = {
    .name = "InternalError", .size = sizeof(struct rt_exc), .bases = sq3_dberr_bases, .nbases = 1, .is_exc = 1
};
static rt_class sq3_exc_ProgrammingError = {
    .name = "ProgrammingError", .size = sizeof(struct rt_exc), .bases = sq3_dberr_bases, .nbases = 1, .is_exc = 1
};
static rt_class sq3_exc_NotSupportedError = {
    .name = "NotSupportedError", .size = sizeof(struct rt_exc), .bases = sq3_dberr_bases, .nbases = 1, .is_exc = 1
};

/* ---------- Core Types Forward Declarations ---------- */
typedef struct sq3_stmt_node sq3_stmt_node;
typedef struct sq3_blob_node sq3_blob_node;
typedef struct rt_sqlite_conn rt_sqlite_conn;
typedef struct rt_sqlite_cursor rt_sqlite_cursor;
typedef struct rt_sqlite_row rt_sqlite_row;
typedef struct rt_sqlite_blob rt_sqlite_blob;
typedef struct rt_sqlite_stmt rt_sqlite_stmt;
typedef struct sq3_cb_box sq3_cb_box;

/* Non-GC-managed refcounted handle wrappers so Connection/Cursor/Blob __del__ can run in any order safely. */
struct sq3_stmt_node {
    sqlite3_stmt *stmt;
    rt_sqlite_conn *conn;
    int conn_alive;
    int refcount;
    sq3_stmt_node *prev;
    sq3_stmt_node *next;
};

struct sq3_blob_node {
    sqlite3_blob *blob;
    rt_sqlite_conn *conn;
    int conn_alive;
    int refcount;
    sq3_blob_node *prev;
    sq3_blob_node *next;
};

struct rt_sqlite_conn {
    rt_obj hdr;
    sqlite3 *db;
    int detect_types;
    int autocommit;
    int isolation_kind;
    int check_same_thread;
    int initialized;
    double timeout;
    rt_val row_factory;
    rt_val text_factory;
    rt_val functions;        /* dict keeping sq3_cb_box alive */
    rt_val collations;       /* dict keeping sq3_cb_box alive */
    rt_val authorizer;       /* callable or None */
    rt_val progress_handler; /* callable or None */
    rt_val trace_callback;   /* callable or None */
    rt_val active_aggs;      /* list keeping active aggregate instances alive during sqlite3_step */
    sq3_stmt_node *stmts;
    sq3_blob_node *blobs;
};

struct rt_sqlite_cursor {
    rt_obj hdr;
    rt_val conn;
    rt_val row_factory;
    rt_val description;
    rt_val lastrowid;
    rt_val col_converters;
    int64_t rowcount;
    int64_t arraysize;
    int closed;
    int initialized;
    int locked;
    int has_row;
    int done;
    sq3_stmt_node *stmt_node;
};

struct rt_sqlite_row {
    rt_obj hdr;
    rt_val data;
    rt_val description;
};

struct rt_sqlite_blob {
    rt_obj hdr;
    rt_val conn;
    sq3_blob_node *blob_node;
    int64_t offset;
    int readonly;
};

struct rt_sqlite_stmt {
    rt_obj hdr;
    rt_val sql;
};

/* GC-managed callback box referenced by conn->functions / conn->collations and passed as pApp to SQLite. */
struct sq3_cb_box {
    rt_obj hdr;
    rt_val conn;
    rt_val callable;
};

typedef struct {
    int active;
    int64_t slot_idx;
} sq3_agg_ctx;

/* ---------- Module-level GC roots & state ---------- */
static struct {
    rt_val adapters;
    rt_val converters;
    rt_val connect_defaults[8];
    rt_val kw_defaults[4];
    rt_val cur_exec_defaults[1];
    rt_val cur_fetchmany_defaults[1];
    rt_val cur_setout_defaults[1];
    rt_val conn_cursor_defaults[1];
    rt_val conn_setconfig_defaults[1];
    rt_val blob_read_defaults[1];
    rt_val blob_seek_defaults[1];
    rt_val adapt_defaults[2];
    rt_val dummy_sentinel;
} sq3_roots;

static int sq3_classes_ready = 0;
static int sq3_enable_tracebacks = 0;

static rt_class sq3_conn_class;
static rt_class sq3_cursor_class;
static rt_class sq3_row_class;
static rt_class sq3_blob_class;
static rt_class sq3_prep_proto_class;
static rt_class sq3_stmt_class;
static rt_class sq3_cb_box_class;

static void sq3_init_classes(void);

/* ---------- Error Code Names & Exception Raising ---------- */
typedef struct {
    int code;
    const char *name;
} sq3_err_ent;

#define SQ3_ERR_ENT(c) { (c), #c }
static const sq3_err_ent sq3_err_names[] = {
    SQ3_ERR_ENT(SQLITE_OK),
    SQ3_ERR_ENT(SQLITE_ERROR),
    SQ3_ERR_ENT(SQLITE_INTERNAL),
    SQ3_ERR_ENT(SQLITE_PERM),
    SQ3_ERR_ENT(SQLITE_ABORT),
    SQ3_ERR_ENT(SQLITE_BUSY),
    SQ3_ERR_ENT(SQLITE_LOCKED),
    SQ3_ERR_ENT(SQLITE_NOMEM),
    SQ3_ERR_ENT(SQLITE_READONLY),
    SQ3_ERR_ENT(SQLITE_INTERRUPT),
    SQ3_ERR_ENT(SQLITE_IOERR),
    SQ3_ERR_ENT(SQLITE_CORRUPT),
    SQ3_ERR_ENT(SQLITE_NOTFOUND),
    SQ3_ERR_ENT(SQLITE_FULL),
    SQ3_ERR_ENT(SQLITE_CANTOPEN),
    SQ3_ERR_ENT(SQLITE_PROTOCOL),
    SQ3_ERR_ENT(SQLITE_EMPTY),
    SQ3_ERR_ENT(SQLITE_SCHEMA),
    SQ3_ERR_ENT(SQLITE_TOOBIG),
    SQ3_ERR_ENT(SQLITE_CONSTRAINT),
    SQ3_ERR_ENT(SQLITE_MISMATCH),
    SQ3_ERR_ENT(SQLITE_MISUSE),
    SQ3_ERR_ENT(SQLITE_NOLFS),
    SQ3_ERR_ENT(SQLITE_AUTH),
    SQ3_ERR_ENT(SQLITE_FORMAT),
    SQ3_ERR_ENT(SQLITE_RANGE),
    SQ3_ERR_ENT(SQLITE_NOTADB),
    SQ3_ERR_ENT(SQLITE_NOTICE),
    SQ3_ERR_ENT(SQLITE_WARNING),
    SQ3_ERR_ENT(SQLITE_ROW),
    SQ3_ERR_ENT(SQLITE_DONE),
    SQ3_ERR_ENT(SQLITE_ERROR_MISSING_COLLSEQ),
    SQ3_ERR_ENT(SQLITE_ERROR_RETRY),
    SQ3_ERR_ENT(SQLITE_ERROR_SNAPSHOT),
    SQ3_ERR_ENT(SQLITE_ABORT_ROLLBACK),
    SQ3_ERR_ENT(SQLITE_BUSY_RECOVERY),
    SQ3_ERR_ENT(SQLITE_BUSY_SNAPSHOT),
    SQ3_ERR_ENT(SQLITE_BUSY_TIMEOUT),
    SQ3_ERR_ENT(SQLITE_LOCKED_SHAREDCACHE),
    SQ3_ERR_ENT(SQLITE_LOCKED_VTAB),
    SQ3_ERR_ENT(SQLITE_READONLY_CANTINIT),
    SQ3_ERR_ENT(SQLITE_READONLY_CANTLOCK),
    SQ3_ERR_ENT(SQLITE_READONLY_DBMOVED),
    SQ3_ERR_ENT(SQLITE_READONLY_DIRECTORY),
    SQ3_ERR_ENT(SQLITE_READONLY_RECOVERY),
    SQ3_ERR_ENT(SQLITE_READONLY_ROLLBACK),
    SQ3_ERR_ENT(SQLITE_IOERR_READ),
    SQ3_ERR_ENT(SQLITE_IOERR_SHORT_READ),
    SQ3_ERR_ENT(SQLITE_IOERR_WRITE),
    SQ3_ERR_ENT(SQLITE_IOERR_FSYNC),
    SQ3_ERR_ENT(SQLITE_IOERR_DIR_FSYNC),
    SQ3_ERR_ENT(SQLITE_IOERR_TRUNCATE),
    SQ3_ERR_ENT(SQLITE_IOERR_FSTAT),
    SQ3_ERR_ENT(SQLITE_IOERR_UNLOCK),
    SQ3_ERR_ENT(SQLITE_IOERR_RDLOCK),
    SQ3_ERR_ENT(SQLITE_IOERR_DELETE),
    SQ3_ERR_ENT(SQLITE_IOERR_BLOCKED),
    SQ3_ERR_ENT(SQLITE_IOERR_NOMEM),
    SQ3_ERR_ENT(SQLITE_IOERR_ACCESS),
    SQ3_ERR_ENT(SQLITE_IOERR_CHECKRESERVEDLOCK),
    SQ3_ERR_ENT(SQLITE_IOERR_LOCK),
    SQ3_ERR_ENT(SQLITE_IOERR_CLOSE),
    SQ3_ERR_ENT(SQLITE_IOERR_DIR_CLOSE),
    SQ3_ERR_ENT(SQLITE_IOERR_SHMOPEN),
    SQ3_ERR_ENT(SQLITE_IOERR_SHMSIZE),
    SQ3_ERR_ENT(SQLITE_IOERR_SHMLOCK),
    SQ3_ERR_ENT(SQLITE_IOERR_SHMMAP),
    SQ3_ERR_ENT(SQLITE_IOERR_SEEK),
    SQ3_ERR_ENT(SQLITE_IOERR_DELETE_NOENT),
    SQ3_ERR_ENT(SQLITE_IOERR_MMAP),
    SQ3_ERR_ENT(SQLITE_IOERR_GETTEMPPATH),
    SQ3_ERR_ENT(SQLITE_IOERR_CONVPATH),
    SQ3_ERR_ENT(SQLITE_IOERR_VNODE),
    SQ3_ERR_ENT(SQLITE_IOERR_AUTH),
    SQ3_ERR_ENT(SQLITE_IOERR_BEGIN_ATOMIC),
    SQ3_ERR_ENT(SQLITE_IOERR_COMMIT_ATOMIC),
    SQ3_ERR_ENT(SQLITE_IOERR_ROLLBACK_ATOMIC),
    SQ3_ERR_ENT(SQLITE_IOERR_DATA),
    SQ3_ERR_ENT(SQLITE_IOERR_CORRUPTFS),
    SQ3_ERR_ENT(SQLITE_CORRUPT_VTAB),
    SQ3_ERR_ENT(SQLITE_CORRUPT_SEQUENCE),
    SQ3_ERR_ENT(SQLITE_CORRUPT_INDEX),
    SQ3_ERR_ENT(SQLITE_CANTOPEN_NOTEMPDIR),
    SQ3_ERR_ENT(SQLITE_CANTOPEN_ISDIR),
    SQ3_ERR_ENT(SQLITE_CANTOPEN_FULLPATH),
    SQ3_ERR_ENT(SQLITE_CANTOPEN_CONVPATH),
    SQ3_ERR_ENT(SQLITE_CANTOPEN_DIRTYWAL),
    SQ3_ERR_ENT(SQLITE_CANTOPEN_SYMLINK),
    SQ3_ERR_ENT(SQLITE_CONSTRAINT_CHECK),
    SQ3_ERR_ENT(SQLITE_CONSTRAINT_COMMITHOOK),
    SQ3_ERR_ENT(SQLITE_CONSTRAINT_FOREIGNKEY),
    SQ3_ERR_ENT(SQLITE_CONSTRAINT_FUNCTION),
    SQ3_ERR_ENT(SQLITE_CONSTRAINT_NOTNULL),
    SQ3_ERR_ENT(SQLITE_CONSTRAINT_PRIMARYKEY),
    SQ3_ERR_ENT(SQLITE_CONSTRAINT_TRIGGER),
    SQ3_ERR_ENT(SQLITE_CONSTRAINT_UNIQUE),
    SQ3_ERR_ENT(SQLITE_CONSTRAINT_VTAB),
    SQ3_ERR_ENT(SQLITE_CONSTRAINT_ROWID),
    SQ3_ERR_ENT(SQLITE_CONSTRAINT_PINNED),
    SQ3_ERR_ENT(SQLITE_AUTH_USER),
    SQ3_ERR_ENT(SQLITE_NOTICE_RECOVER_WAL),
    SQ3_ERR_ENT(SQLITE_NOTICE_RECOVER_ROLLBACK),
    SQ3_ERR_ENT(SQLITE_WARNING_AUTOINDEX),
    SQ3_ERR_ENT(SQLITE_OK_LOAD_PERMANENTLY),
    SQ3_ERR_ENT(SQLITE_OK_SYMLINK),
};
#undef SQ3_ERR_ENT

static const char *sq3_error_name(int code)
{
    for (size_t i = 0; i < sizeof(sq3_err_names) / sizeof(sq3_err_names[0]); i++) {
        if (sq3_err_names[i].code == code) return sq3_err_names[i].name;
    }
    return NULL;
}

static rt_class *sq3_exc_class_for(int base_rc)
{
    switch (base_rc) {
    case SQLITE_INTERNAL:
    case SQLITE_NOTFOUND:
        return &sq3_exc_InternalError;
    case SQLITE_NOMEM:
        return &rt_exc_MemoryError;
    case SQLITE_ERROR:
    case SQLITE_PERM:
    case SQLITE_ABORT:
    case SQLITE_BUSY:
    case SQLITE_LOCKED:
    case SQLITE_READONLY:
    case SQLITE_INTERRUPT:
    case SQLITE_IOERR:
    case SQLITE_FULL:
    case SQLITE_CANTOPEN:
    case SQLITE_PROTOCOL:
    case SQLITE_EMPTY:
    case SQLITE_SCHEMA:
        return &sq3_exc_OperationalError;
    case SQLITE_CORRUPT:
        return &sq3_exc_DatabaseError;
    case SQLITE_TOOBIG:
        return &sq3_exc_DataError;
    case SQLITE_CONSTRAINT:
    case SQLITE_MISMATCH:
        return &sq3_exc_IntegrityError;
    case SQLITE_MISUSE:
    case SQLITE_RANGE:
        return &sq3_exc_InterfaceError;
    default:
        return &sq3_exc_DatabaseError;
    }
}

static _Noreturn void sq3_raise_msg(rt_class *cls, const char *msg)
{
    sq3_init_classes();
    rt_val arg = sys_cstr(msg ? msg : "");
    rt_raise_val(exc_new_instance(cls, &arg, 1));
}

static _Noreturn void sq3_raise_fmt(rt_class *cls, const char *fmt, ...)
{
    sq3_init_classes();
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    rt_val arg = sys_cstr(buf);
    rt_raise_val(exc_new_instance(cls, &arg, 1));
}

static _Noreturn void sq3_raise_rc(sqlite3 *db, int rc, const char *override_msg)
{
    sq3_init_classes();
    int ext_rc = rc;
    if (db) {
        int db_rc = sqlite3_extended_errcode(db);
        if (db_rc != SQLITE_OK) ext_rc = db_rc;
    }
    int base_rc = ext_rc & 0xff;
    rt_class *cls = sq3_exc_class_for(base_rc);
    const char *msg = override_msg;
    if (!msg && db) msg = sqlite3_errmsg(db);
    if (!msg) msg = sqlite3_errstr(ext_rc);
    rt_val arg = sys_cstr(msg ? msg : "SQLite error");
    rt_val exc = exc_new_instance(cls, &arg, 1);
    if (cls != &rt_exc_MemoryError) {
        const char *en = sq3_error_name(ext_rc);
        rt_obj_extra_put(rt_val_obj_ptr(exc), rt_name_c("sqlite_errorcode"), rt_val_int((int64_t)ext_rc));
        rt_obj_extra_put(rt_val_obj_ptr(exc), rt_name_c("sqlite_errorname"), en ? sys_cstr(en) : rt_val_none());
    }
    rt_raise_val(exc);
}

static void sq3_print_cb_exc(rt_val exc)
{
    if (!sq3_enable_tracebacks) return;
    if (rt_val_is_obj(exc)) {
        rt_class *c = rt_val_obj_ptr(exc)->cls;
        rt_str s = rt_val_to_str(exc);
        if (s.len > 0) fprintf(stderr, "%s: %.*s\n", c->name, (int)s.len, s.p);
        else fprintf(stderr, "%s\n", c->name);
        fflush(stderr);
    }
}

/* ---------- Portable String / Time / Arg Helpers ---------- */
static int sq3_ascii_tolower(int c)
{
    return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
}

static int sq3_ascii_toupper(int c)
{
    return (c >= 'a' && c <= 'z') ? (c - ('a' - 'A')) : c;
}

static int sq3_ascii_isspace(int c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static int sq3_ascii_isident(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static int sq3_ascii_casecmp_n(const char *a, int64_t alen, const char *b, int64_t blen)
{
    if (alen != blen) return 1;
    for (int64_t i = 0; i < alen; i++) {
        if (sq3_ascii_tolower((unsigned char)a[i]) != sq3_ascii_tolower((unsigned char)b[i])) return 1;
    }
    return 0;
}

static rt_val sq3_upper_str_n(const char *p, int64_t n)
{
    char *buf = (char *)rt_alloc_atomic((size_t)n + 1);
    for (int64_t i = 0; i < n; i++) buf[i] = (char)sq3_ascii_toupper((unsigned char)p[i]);
    buf[n] = '\0';
    return rt_val_str((rt_str){ buf, n });
}

static void sq3_sleep_sec(double sec)
{
    if (sec <= 0.0) return;
#if defined(__unix__) || defined(__APPLE__)
    struct timespec ts;
    ts.tv_sec = (time_t)sec;
    ts.tv_nsec = (long)((sec - (double)ts.tv_sec) * 1e9);
    if (ts.tv_nsec < 0) ts.tv_nsec = 0;
    if (ts.tv_nsec >= 1000000000L) ts.tv_nsec = 999999999L;
    nanosleep(&ts, NULL);
#else
    (void)sec;
#endif
}

static int64_t sq3_int_arg(rt_val v, const char *who)
{
    rt_int i = 0;
    if (rt_big_to_i64(v, &i)) return i;
    if (rt_val_is_big(v)) rt_fail("OverflowError", "Python int too large to convert to C long");
    if (rt_val_is_obj(v)) {
        rt_val idx;
        if (rt_obj_special(v, "__index__", NULL, 0, &idx)) {
            if (rt_big_to_i64(idx, &i)) return i;
            if (rt_val_is_big(idx)) rt_fail("OverflowError", "Python int too large to convert to C long");
        }
    }
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer in %s", tag_name(v), who);
}

static double sq3_float_arg(rt_val v, const char *who)
{
    if (rt_val_is_int(v) || rt_val_is_bool(v)) return (double)rt_val_i48(v);
    if (rt_val_is_float(v)) return rt_val_flt(v);
    if (rt_val_is_big(v)) return rt_big_to_double(v);
    rt_fail_fmt("TypeError", "must be real number, not %s in %s", tag_name(v), who);
}

static const char *sq3_fspath_cstr(rt_val v, int64_t *out_len)
{
    rt_val s = v;
    if (rt_val_is_obj(s)) {
        rt_val f = rt_val_getattr_default(s, rt_name_c("__fspath__"), rt_val_none());
        if (!rt_val_is_none(f)) {
            s = rt_val_call(f, NULL, 0);
            if (!rt_val_is_str(s) && !rt_val_is_bytes(s)) {
                rt_fail_fmt("TypeError", "expected __fspath__() to return str or bytes, not %s", tag_name(s));
            }
        }
    }
    if (rt_val_is_str(s)) {
        const rt_str *sp = rt_val_str_ptr(s);
        for (int64_t i = 0; i < sp->len; i++) {
            if (sp->p[i] == '\0') rt_fail("ValueError", "embedded null byte");
        }
        char *copy = (char *)rt_alloc_atomic((size_t)sp->len + 1);
        if (sp->len > 0) memcpy(copy, sp->p, (size_t)sp->len);
        copy[sp->len] = '\0';
        if (out_len) *out_len = sp->len;
        return copy;
    }
    if (rt_val_is_bytes(s)) {
        const unsigned char *p = NULL;
        int64_t n = 0;
        if (by_flat(s, &p, &n)) {
            for (int64_t i = 0; i < n; i++) {
                if (p[i] == '\0') rt_fail("ValueError", "embedded null byte");
            }
            char *copy = (char *)rt_alloc_atomic((size_t)n + 1);
            if (n > 0) memcpy(copy, p, (size_t)n);
            copy[n] = '\0';
            if (out_len) *out_len = n;
            return copy;
        }
    }
    rt_fail_fmt("TypeError", "expected str, bytes or os.PathLike object, not %s", tag_name(v));
}

static const char *sq3_str_cstr_no_nul(rt_val v, const char *who, int64_t *out_len)
{
    if (!rt_val_is_str(v)) {
        rt_fail_fmt("TypeError", "%s must be str, not %s", who, tag_name(v));
    }
    const rt_str *sp = rt_val_str_ptr(v);
    for (int64_t i = 0; i < sp->len; i++) {
        if (sp->p[i] == '\0') rt_fail("ValueError", "the query contains a null character");
    }
    char *copy = (char *)rt_alloc_atomic((size_t)sp->len + 1);
    if (sp->len > 0) memcpy(copy, sp->p, (size_t)sp->len);
    copy[sp->len] = '\0';
    if (out_len) *out_len = sp->len;
    return copy;
}

/* ---------- Statement & Blob Refcounted Node Management ---------- */
static sq3_stmt_node *sq3_stmt_node_new(rt_sqlite_conn *conn, sqlite3_stmt *stmt)
{
    sq3_stmt_node *node = (sq3_stmt_node *)malloc(sizeof(sq3_stmt_node));
    if (!node) rt_fail("MemoryError", "out of memory");
    node->stmt = stmt;
    node->conn = conn;
    node->conn_alive = 1;
    node->refcount = 2; /* one held by conn->stmts, one held by cursor */
    node->prev = NULL;
    node->next = conn->stmts;
    if (conn->stmts) conn->stmts->prev = node;
    conn->stmts = node;
    return node;
}

static void sq3_stmt_node_release_cursor(sq3_stmt_node *node)
{
    if (!node) return;
    if (node->stmt) {
        sqlite3_finalize(node->stmt);
        node->stmt = NULL;
    }
    if (node->conn_alive && node->conn) {
        if (node->prev) node->prev->next = node->next;
        else node->conn->stmts = node->next;
        if (node->next) node->next->prev = node->prev;
        node->prev = NULL;
        node->next = NULL;
        node->conn_alive = 0;
        node->conn = NULL;
        node->refcount--; /* release conn's ref */
    }
    node->refcount--; /* release cursor's ref */
    if (node->refcount <= 0) free(node);
}

static void sq3_conn_finalize_all_stmts(rt_sqlite_conn *conn)
{
    sq3_stmt_node *node = conn->stmts;
    conn->stmts = NULL;
    while (node) {
        sq3_stmt_node *next = node->next;
        if (node->stmt) {
            sqlite3_finalize(node->stmt);
            node->stmt = NULL;
        }
        node->prev = NULL;
        node->next = NULL;
        node->conn_alive = 0;
        node->conn = NULL;
        node->refcount--;
        if (node->refcount <= 0) free(node);
        node = next;
    }
}

static sq3_blob_node *sq3_blob_node_new(rt_sqlite_conn *conn, sqlite3_blob *blob)
{
    sq3_blob_node *node = (sq3_blob_node *)malloc(sizeof(sq3_blob_node));
    if (!node) rt_fail("MemoryError", "out of memory");
    node->blob = blob;
    node->conn = conn;
    node->conn_alive = 1;
    node->refcount = 2;
    node->prev = NULL;
    node->next = conn->blobs;
    if (conn->blobs) conn->blobs->prev = node;
    conn->blobs = node;
    return node;
}

static void sq3_blob_node_release_blob(sq3_blob_node *node)
{
    if (!node) return;
    if (node->blob) {
        sqlite3_blob_close(node->blob);
        node->blob = NULL;
    }
    if (node->conn_alive && node->conn) {
        if (node->prev) node->prev->next = node->next;
        else node->conn->blobs = node->next;
        if (node->next) node->next->prev = node->prev;
        node->prev = NULL;
        node->next = NULL;
        node->conn_alive = 0;
        node->conn = NULL;
        node->refcount--;
    }
    node->refcount--;
    if (node->refcount <= 0) free(node);
}

static void sq3_conn_close_all_blobs(rt_sqlite_conn *conn)
{
    sq3_blob_node *node = conn->blobs;
    conn->blobs = NULL;
    while (node) {
        sq3_blob_node *next = node->next;
        if (node->blob) {
            sqlite3_blob_close(node->blob);
            node->blob = NULL;
        }
        node->prev = NULL;
        node->next = NULL;
        node->conn_alive = 0;
        node->conn = NULL;
        node->refcount--;
        if (node->refcount <= 0) free(node);
        node = next;
    }
}

/* ---------- Self Check Helpers ---------- */
static rt_sqlite_conn *sq3_conn_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &sq3_conn_class)) {
        rt_fail_fmt("TypeError", "descriptor '%s' for 'sqlite3.Connection' objects doesn't apply to a '%s' object",
                    meth, n < 1 ? "NoneType" : tag_name(a[0]));
    }
    return (rt_sqlite_conn *)rt_val_obj_ptr(a[0]);
}

static void sq3_conn_check_open(rt_sqlite_conn *c)
{
    if (!c->initialized) sq3_raise_msg(&sq3_exc_ProgrammingError, "Base Connection.__init__ not called.");
    if (!c->db) sq3_raise_msg(&sq3_exc_ProgrammingError, "Cannot operate on a closed database.");
}

static rt_sqlite_cursor *sq3_cursor_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &sq3_cursor_class)) {
        rt_fail_fmt("TypeError", "descriptor '%s' for 'sqlite3.Cursor' objects doesn't apply to a '%s' object",
                    meth, n < 1 ? "NoneType" : tag_name(a[0]));
    }
    return (rt_sqlite_cursor *)rt_val_obj_ptr(a[0]);
}

static rt_sqlite_conn *sq3_cursor_check_open(rt_sqlite_cursor *cur)
{
    if (!cur->initialized) sq3_raise_msg(&sq3_exc_ProgrammingError, "Base Cursor.__init__ not called.");
    if (cur->closed) sq3_raise_msg(&sq3_exc_ProgrammingError, "Cannot operate on a closed cursor.");
    if (!rt_val_is_obj(cur->conn)) sq3_raise_msg(&sq3_exc_ProgrammingError, "Cannot operate on a closed database.");
    rt_sqlite_conn *c = (rt_sqlite_conn *)rt_val_obj_ptr(cur->conn);
    sq3_conn_check_open(c);
    return c;
}

static rt_sqlite_row *sq3_row_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &sq3_row_class)) {
        rt_fail_fmt("TypeError", "descriptor '%s' for 'sqlite3.Row' objects doesn't apply to a '%s' object",
                    meth, n < 1 ? "NoneType" : tag_name(a[0]));
    }
    return (rt_sqlite_row *)rt_val_obj_ptr(a[0]);
}

static rt_sqlite_blob *sq3_blob_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &sq3_blob_class)) {
        rt_fail_fmt("TypeError", "descriptor '%s' for 'sqlite3.Blob' objects doesn't apply to a '%s' object",
                    meth, n < 1 ? "NoneType" : tag_name(a[0]));
    }
    return (rt_sqlite_blob *)rt_val_obj_ptr(a[0]);
}

static sqlite3_blob *sq3_blob_check_open(rt_sqlite_blob *b)
{
    if (!b->blob_node || !b->blob_node->blob) {
        sq3_raise_msg(&sq3_exc_ProgrammingError, "Cannot operate on a closed blob.");
    }
    if (rt_val_is_obj(b->conn)) {
        rt_sqlite_conn *c = (rt_sqlite_conn *)rt_val_obj_ptr(b->conn);
        if (!c->db) sq3_raise_msg(&sq3_exc_ProgrammingError, "Cannot operate on a closed database.");
    }
    return b->blob_node->blob;
}

/* ---------- Microprotocols: adapters, converters, adapt ---------- */
static int sq3_try_adapt(rt_val obj, rt_val proto, rt_val *out)
{
    rt_val obj_type = rt_val_type(obj);
    rt_val key_items[2] = { obj_type, proto };
    rt_val key = rt_val_tuple(rt_tuple_from(2, key_items));
    rt_val adapter;
    if (rt_val_is_dict(sq3_roots.adapters) && rt_dict_lookup(rt_val_dict_ptr(sq3_roots.adapters), key, &adapter)) {
        *out = rt_val_call(adapter, &obj, 1);
        return 1;
    }
    if (rt_val_is_obj(obj)) {
        rt_val conform = rt_val_getattr_default(obj, rt_name_c("__conform__"), rt_val_none());
        if (!rt_val_is_none(conform)) {
            rt_val res = rt_val_call(conform, &proto, 1);
            if (!rt_val_is_none(res)) {
                *out = res;
                return 1;
            }
        }
    }
    return 0;
}

static rt_val sq3_mod_register_adapter(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "register_adapter() takes exactly 2 arguments (%lld given)", (long long)n);
    sq3_init_classes();
    if (!rt_val_is_class(a[0])) {
        rt_fail_fmt("TypeError", "register_adapter() argument 1 must be a type, not %s", tag_name(a[0]));
    }
    rt_val key_items[2] = { a[0], rt_val_class(&sq3_prep_proto_class) };
    rt_val key = rt_val_tuple(rt_tuple_from(2, key_items));
    rt_dict_set(rt_val_dict_ptr(sq3_roots.adapters), key, a[1]);
    return rt_val_none();
}

static rt_val sq3_mod_register_converter(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "register_converter() takes exactly 2 arguments (%lld given)", (long long)n);
    sq3_init_classes();
    if (!rt_val_is_str(a[0])) {
        rt_fail_fmt("TypeError", "register_converter() argument 1 must be str, not %s", tag_name(a[0]));
    }
    const rt_str *sp = rt_val_str_ptr(a[0]);
    rt_val upper = sq3_upper_str_n(sp->p, sp->len);
    rt_dict_set(rt_val_dict_ptr(sq3_roots.converters), upper, a[1]);
    return rt_val_none();
}

static rt_val sq3_mod_adapt(rt_val *a, int64_t n)
{
    sq3_init_classes();
    if (n < 1 || n > 3) rt_fail_fmt("TypeError", "adapt() takes from 1 to 3 positional arguments (%lld given)", (long long)n);
    rt_val obj = a[0];
    rt_val proto = (n >= 2 && !SQ3_ISDUM(a[1])) ? a[1] : rt_val_class(&sq3_prep_proto_class);
    int has_alt = (n >= 3 && !SQ3_ISDUM(a[2]));
    rt_val adapted;
    if (sq3_try_adapt(obj, proto, &adapted)) return adapted;
    if (has_alt) return a[2];
    sq3_raise_msg(&sq3_exc_ProgrammingError, "can't adapt");
}

static rt_val sq3_mod_complete_statement(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "complete_statement() takes exactly one argument (%lld given)", (long long)n);
    const char *sql = sq3_str_cstr_no_nul(a[0], "statement", NULL);
    return rt_val_bool(sqlite3_complete(sql) != 0);
}

static rt_val sq3_mod_enable_callback_tracebacks(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "enable_callback_tracebacks() takes exactly one argument (%lld given)", (long long)n);
    sq3_enable_tracebacks = rt_vtruthy(a[0]) ? 1 : 0;
    return rt_val_none();
}

/* ---------- SQLite <-> Python Value Conversion ---------- */
static int sq3_bind_one_val(sqlite3 *db, sqlite3_stmt *stmt, int pos, rt_val val, int allow_adapt)
{
    if (rt_val_is_none(val)) {
        return sqlite3_bind_null(stmt, pos);
    }
    if (rt_val_is_int(val)) {
        return sqlite3_bind_int64(stmt, pos, (sqlite3_int64)rt_val_i48(val));
    }
    if (rt_val_is_big(val)) {
        rt_int i64 = 0;
        if (!rt_big_to_i64(val, &i64)) {
            rt_fail("OverflowError", "Python int too large to convert to SQLite INTEGER");
        }
        return sqlite3_bind_int64(stmt, pos, (sqlite3_int64)i64);
    }
    if (rt_val_is_float(val)) {
        return sqlite3_bind_double(stmt, pos, rt_val_flt(val));
    }
    if (rt_val_is_str(val)) {
        const rt_str *sp = rt_val_str_ptr(val);
        if (sp->len > INT_MAX) rt_fail("OverflowError", "string longer than INT_MAX bytes");
        return sqlite3_bind_text(stmt, pos, sp->p ? sp->p : "", (int)sp->len, SQLITE_TRANSIENT);
    }
    if (rt_val_is_bytes(val)) {
        const unsigned char *p = NULL;
        int64_t len = 0;
        by_flat(val, &p, &len);
        if (len > INT_MAX) rt_fail("OverflowError", "BLOB longer than INT_MAX bytes");
        return sqlite3_bind_blob(stmt, pos, p ? (const void *)p : (const void *)"", (int)len, SQLITE_TRANSIENT);
    }
    if (allow_adapt) {
        rt_val adapted;
        if (sq3_try_adapt(val, rt_val_class(&sq3_prep_proto_class), &adapted)) {
            return sq3_bind_one_val(db, stmt, pos, adapted, 0);
        }
    }
    if (rt_val_is_bool(val)) {
        return sqlite3_bind_int64(stmt, pos, rt_val_bval(val) ? 1 : 0);
    }
    if (rt_val_is_bytearray(val) || rt_val_is_memview(val)) {
        const unsigned char *p = NULL;
        int64_t len = 0;
        if (by_flat(val, &p, &len)) {
            if (len > INT_MAX) rt_fail("OverflowError", "BLOB longer than INT_MAX bytes");
            return sqlite3_bind_blob(stmt, pos, p ? (const void *)p : (const void *)"", (int)len, SQLITE_TRANSIENT);
        }
    }
    sq3_raise_fmt(&sq3_exc_ProgrammingError, "Error binding parameter %d: type '%s' is not supported", pos, tag_name(val));
}

static rt_val sq3_decode_text_col(rt_sqlite_conn *conn, const unsigned char *p, int n, const char *col_name)
{
    rt_val tf = conn->text_factory;
    if (rt_val_is_class(tf) && rt_val_class_ptr(tf) == &rt_type_str) {
        rt_try frame;
        rt_try_push(&frame);
        if (RT_SETJMP(frame.jb) == 0) {
            rt_val enc_args[2] = { cstr_val("utf-8"), cstr_val("strict") };
            rt_val s = by_decode(p ? p : (const unsigned char *)"", (int64_t)n, enc_args, 2, "decode");
            rt_try_top = frame.prev;
            return s;
        } else {
            (void)rt_try_caught(&frame);
            sq3_raise_fmt(&sq3_exc_OperationalError, "Could not decode to UTF-8 column '%s'", col_name ? col_name : "");
        }
    }
    if (rt_val_is_class(tf) && rt_val_class_ptr(tf) == &rt_type_bytes) {
        return rt_bytes_from(p ? (const void *)p : (const void *)"", (int64_t)n);
    }
    if (rt_val_is_class(tf) && rt_val_class_ptr(tf) == &rt_type_bytearray) {
        return rt_bytearray_from(p ? (const void *)p : (const void *)"", (int64_t)n);
    }
    rt_val bv = rt_bytes_from(p ? (const void *)p : (const void *)"", (int64_t)n);
    return rt_val_call(tf, &bv, 1);
}

static rt_val sq3_value_to_py(sqlite3_value *v)
{
    switch (sqlite3_value_type(v)) {
    case SQLITE_NULL:
        return rt_val_none();
    case SQLITE_INTEGER:
        return rt_val_int((int64_t)sqlite3_value_int64(v));
    case SQLITE_FLOAT:
        return rt_val_float(sqlite3_value_double(v));
    case SQLITE_BLOB: {
        const void *p = sqlite3_value_blob(v);
        int n = sqlite3_value_bytes(v);
        return rt_bytes_from(p ? p : (const void *)"", (int64_t)n);
    }
    case SQLITE_TEXT: {
        const unsigned char *p = sqlite3_value_text(v);
        int n = sqlite3_value_bytes(v);
        rt_val enc_args[2] = { cstr_val("utf-8"), cstr_val("strict") };
        return by_decode(p ? p : (const unsigned char *)"", (int64_t)n, enc_args, 2, "decode");
    }
    default:
        return rt_val_none();
    }
}

static void sq3_set_result_val(sqlite3_context *ctx, rt_val v)
{
    if (rt_val_is_none(v)) {
        sqlite3_result_null(ctx);
    } else if (rt_val_is_int(v)) {
        sqlite3_result_int64(ctx, (sqlite3_int64)rt_val_i48(v));
    } else if (rt_val_is_bool(v)) {
        sqlite3_result_int64(ctx, rt_val_bval(v) ? 1 : 0);
    } else if (rt_val_is_big(v)) {
        rt_int i64 = 0;
        if (!rt_big_to_i64(v, &i64)) {
            sqlite3_result_error(ctx, "string or blob too big", -1);
            return;
        }
        sqlite3_result_int64(ctx, (sqlite3_int64)i64);
    } else if (rt_val_is_float(v)) {
        sqlite3_result_double(ctx, rt_val_flt(v));
    } else if (rt_val_is_str(v)) {
        const rt_str *sp = rt_val_str_ptr(v);
        if (sp->len > INT_MAX) {
            sqlite3_result_error_toobig(ctx);
            return;
        }
        sqlite3_result_text(ctx, sp->p ? sp->p : "", (int)sp->len, SQLITE_TRANSIENT);
    } else {
        const unsigned char *p = NULL;
        int64_t len = 0;
        if (by_flat(v, &p, &len)) {
            if (len > INT_MAX) {
                sqlite3_result_error_toobig(ctx);
                return;
            }
            sqlite3_result_blob(ctx, p ? (const void *)p : (const void *)"", (int)len, SQLITE_TRANSIENT);
        } else {
            sqlite3_result_error(ctx, "user-defined function raised exception", -1);
        }
    }
}

/* ---------- Transaction Helpers ---------- */
static const char *sq3_begin_sql(int iso_kind)
{
    switch (iso_kind) {
    case SQ3_ISO_EMPTY:     return "BEGIN ";
    case SQ3_ISO_DEFERRED:  return "BEGIN DEFERRED";
    case SQ3_ISO_IMMEDIATE: return "BEGIN IMMEDIATE";
    case SQ3_ISO_EXCLUSIVE: return "BEGIN EXCLUSIVE";
    default:                return NULL;
    }
}

static void sq3_exec_simple(rt_sqlite_conn *c, const char *sql)
{
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(c->db, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        if (stmt) sqlite3_finalize(stmt);
        sq3_raise_rc(c->db, rc, NULL);
    }
    if (stmt) {
        rc = sqlite3_step(stmt);
        int frc = sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE && rc != SQLITE_ROW) sq3_raise_rc(c->db, rc, NULL);
        if (frc != SQLITE_OK) sq3_raise_rc(c->db, frc, NULL);
    }
}

static int sq3_sql_is_dml(const char *sql)
{
    const char *p = sql;
    for (;;) {
        while (*p && sq3_ascii_isspace((unsigned char)*p)) p++;
        if (p[0] == '-' && p[1] == '-') {
            p += 2;
            while (*p && *p != '\n') p++;
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) p++;
            if (*p) p += 2;
            continue;
        }
        break;
    }
    const char *start = p;
    while (*p && sq3_ascii_isident((unsigned char)*p)) p++;
    int64_t len = (int64_t)(p - start);
    if (len == 6 && sq3_ascii_casecmp_n(start, 6, "insert", 6) == 0) return 1;
    if (len == 6 && sq3_ascii_casecmp_n(start, 6, "update", 6) == 0) return 1;
    if (len == 6 && sq3_ascii_casecmp_n(start, 6, "delete", 6) == 0) return 1;
    if (len == 7 && sq3_ascii_casecmp_n(start, 7, "replace", 7) == 0) return 1;
    return 0;
}

static int sq3_parse_isolation_level(rt_val v)
{
    if (rt_val_is_none(v)) return SQ3_ISO_NONE;
    if (!rt_val_is_str(v)) rt_fail_fmt("TypeError", "isolation_level must be str or None, not %s", tag_name(v));
    const rt_str *sp = rt_val_str_ptr(v);
    if (sp->len == 0) return SQ3_ISO_EMPTY;
    if (sq3_ascii_casecmp_n(sp->p, sp->len, "DEFERRED", 8) == 0) return SQ3_ISO_DEFERRED;
    if (sq3_ascii_casecmp_n(sp->p, sp->len, "IMMEDIATE", 9) == 0) return SQ3_ISO_IMMEDIATE;
    if (sq3_ascii_casecmp_n(sp->p, sp->len, "EXCLUSIVE", 9) == 0) return SQ3_ISO_EXCLUSIVE;
    rt_fail("ValueError", "isolation_level string must be '', 'DEFERRED', 'IMMEDIATE', or 'EXCLUSIVE'");
}

static rt_val sq3_isolation_val(int kind)
{
    switch (kind) {
    case SQ3_ISO_NONE:      return rt_val_none();
    case SQ3_ISO_EMPTY:     return cstr_val("");
    case SQ3_ISO_DEFERRED:  return cstr_val("DEFERRED");
    case SQ3_ISO_IMMEDIATE: return cstr_val("IMMEDIATE");
    case SQ3_ISO_EXCLUSIVE: return cstr_val("EXCLUSIVE");
    default:                return rt_val_none();
    }
}

static int sq3_parse_autocommit(rt_val v)
{
    if (rt_val_is_bool(v)) return rt_val_bval(v) ? 1 : 0;
    if (rt_val_is_int(v)) {
        int64_t i = rt_val_i48(v);
        if (i == SQ3_LEGACY_TRANSACTION_CONTROL) return SQ3_LEGACY_TRANSACTION_CONTROL;
    }
    rt_fail("ValueError", "autocommit must be True, False, or sqlite3.LEGACY_TRANSACTION_CONTROL");
}

/* ---------- SQLite C Callbacks (all safely wrapped with rt_try / RT_SETJMP) ---------- */
static void sq3_func_cb(sqlite3_context *ctx, int argc, sqlite3_value **argv)
{
    sq3_cb_box *box = (sq3_cb_box *)sqlite3_user_data(ctx);
    if (!box) {
        sqlite3_result_error(ctx, "user-defined function raised exception", -1);
        return;
    }
    rt_try frame;
    rt_try_push(&frame);
    if (RT_SETJMP(frame.jb) == 0) {
        rt_val sbuf[16];
        rt_val *args = argc <= 16 ? sbuf : (rt_val *)rt_alloc_kind((size_t)argc * sizeof(rt_val), RT_GCK_VALS);
        for (int i = 0; i < argc; i++) args[i] = sq3_value_to_py(argv[i]);
        rt_val res = rt_val_call(box->callable, args, (int64_t)argc);
        sq3_set_result_val(ctx, res);
        rt_try_top = frame.prev;
    } else {
        rt_val exc = rt_try_caught(&frame);
        sq3_print_cb_exc(exc);
        sqlite3_result_error(ctx, "user-defined function raised exception", -1);
    }
}

static int sq3_agg_ensure_instance(sqlite3_context *ctx, sq3_cb_box *box, sq3_agg_ctx **out_ac, rt_val *out_inst)
{
    sq3_agg_ctx *ac = (sq3_agg_ctx *)sqlite3_aggregate_context(ctx, (int)sizeof(sq3_agg_ctx));
    if (!ac) {
        sqlite3_result_error_nomem(ctx);
        return 0;
    }
    rt_sqlite_conn *conn = (rt_sqlite_conn *)rt_val_obj_ptr(box->conn);
    rt_list *aggs = rt_val_list_ptr(conn->active_aggs);
    if (!ac->active) {
        rt_try frame;
        rt_try_push(&frame);
        if (RT_SETJMP(frame.jb) == 0) {
            rt_val inst = rt_val_call(box->callable, NULL, 0);
            int64_t idx = aggs->len;
            rt_list_append(aggs, inst);
            ac->active = 1;
            ac->slot_idx = idx;
            rt_try_top = frame.prev;
            *out_ac = ac;
            *out_inst = inst;
            return 1;
        } else {
            rt_val exc = rt_try_caught(&frame);
            sq3_print_cb_exc(exc);
            sqlite3_result_error(ctx, "user-defined aggregate's '__init__' method raised error", -1);
            return 0;
        }
    }
    *out_ac = ac;
    *out_inst = rt_list_get(aggs, ac->slot_idx);
    return 1;
}

static void sq3_agg_step_cb(sqlite3_context *ctx, int argc, sqlite3_value **argv)
{
    sq3_cb_box *box = (sq3_cb_box *)sqlite3_user_data(ctx);
    sq3_agg_ctx *ac = NULL;
    rt_val inst = rt_val_none();
    if (!sq3_agg_ensure_instance(ctx, box, &ac, &inst)) return;
    rt_try frame;
    rt_try_push(&frame);
    if (RT_SETJMP(frame.jb) == 0) {
        rt_val meth = rt_val_getattr(inst, rt_name_c("step"));
        rt_val sbuf[16];
        rt_val *args = argc <= 16 ? sbuf : (rt_val *)rt_alloc_kind((size_t)argc * sizeof(rt_val), RT_GCK_VALS);
        for (int i = 0; i < argc; i++) args[i] = sq3_value_to_py(argv[i]);
        (void)rt_val_call(meth, args, (int64_t)argc);
        rt_try_top = frame.prev;
    } else {
        rt_val exc = rt_try_caught(&frame);
        sq3_print_cb_exc(exc);
        sqlite3_result_error(ctx, "user-defined aggregate's 'step' method raised error", -1);
    }
}

static void sq3_agg_final_cb(sqlite3_context *ctx)
{
    sq3_cb_box *box = (sq3_cb_box *)sqlite3_user_data(ctx);
    sq3_agg_ctx *ac = (sq3_agg_ctx *)sqlite3_aggregate_context(ctx, 0);
    if (!ac || !ac->active) {
        sqlite3_result_null(ctx);
        return;
    }
    rt_sqlite_conn *conn = (rt_sqlite_conn *)rt_val_obj_ptr(box->conn);
    rt_list *aggs = rt_val_list_ptr(conn->active_aggs);
    rt_val inst = rt_list_get(aggs, ac->slot_idx);
    rt_list_set(aggs, ac->slot_idx, rt_val_none());
    ac->active = 0;
    rt_try frame;
    rt_try_push(&frame);
    if (RT_SETJMP(frame.jb) == 0) {
        rt_val meth = rt_val_getattr(inst, rt_name_c("finalize"));
        rt_val res = rt_val_call(meth, NULL, 0);
        sq3_set_result_val(ctx, res);
        rt_try_top = frame.prev;
    } else {
        rt_val exc = rt_try_caught(&frame);
        sq3_print_cb_exc(exc);
        sqlite3_result_error(ctx, "user-defined aggregate's 'finalize' method raised error", -1);
    }
}

static void sq3_win_value_cb(sqlite3_context *ctx)
{
    sq3_cb_box *box = (sq3_cb_box *)sqlite3_user_data(ctx);
    sq3_agg_ctx *ac = (sq3_agg_ctx *)sqlite3_aggregate_context(ctx, 0);
    if (!ac || !ac->active) {
        sqlite3_result_null(ctx);
        return;
    }
    rt_sqlite_conn *conn = (rt_sqlite_conn *)rt_val_obj_ptr(box->conn);
    rt_list *aggs = rt_val_list_ptr(conn->active_aggs);
    rt_val inst = rt_list_get(aggs, ac->slot_idx);
    rt_try frame;
    rt_try_push(&frame);
    if (RT_SETJMP(frame.jb) == 0) {
        rt_val meth = rt_val_getattr(inst, rt_name_c("value"));
        rt_val res = rt_val_call(meth, NULL, 0);
        sq3_set_result_val(ctx, res);
        rt_try_top = frame.prev;
    } else {
        rt_val exc = rt_try_caught(&frame);
        sq3_print_cb_exc(exc);
        sqlite3_result_error(ctx, "user-defined aggregate's 'value' method raised error", -1);
    }
}

static void sq3_win_inverse_cb(sqlite3_context *ctx, int argc, sqlite3_value **argv)
{
    sq3_cb_box *box = (sq3_cb_box *)sqlite3_user_data(ctx);
    sq3_agg_ctx *ac = (sq3_agg_ctx *)sqlite3_aggregate_context(ctx, 0);
    if (!ac || !ac->active) return;
    rt_sqlite_conn *conn = (rt_sqlite_conn *)rt_val_obj_ptr(box->conn);
    rt_list *aggs = rt_val_list_ptr(conn->active_aggs);
    rt_val inst = rt_list_get(aggs, ac->slot_idx);
    rt_try frame;
    rt_try_push(&frame);
    if (RT_SETJMP(frame.jb) == 0) {
        rt_val meth = rt_val_getattr(inst, rt_name_c("inverse"));
        rt_val sbuf[16];
        rt_val *args = argc <= 16 ? sbuf : (rt_val *)rt_alloc_kind((size_t)argc * sizeof(rt_val), RT_GCK_VALS);
        for (int i = 0; i < argc; i++) args[i] = sq3_value_to_py(argv[i]);
        (void)rt_val_call(meth, args, (int64_t)argc);
        rt_try_top = frame.prev;
    } else {
        rt_val exc = rt_try_caught(&frame);
        sq3_print_cb_exc(exc);
        sqlite3_result_error(ctx, "user-defined aggregate's 'inverse' method raised error", -1);
    }
}

static int sq3_collation_cb(void *ctx, int n1, const void *p1, int n2, const void *p2)
{
    sq3_cb_box *box = (sq3_cb_box *)ctx;
    if (!box) return 0;
    int cmp = 0;
    rt_try frame;
    rt_try_push(&frame);
    if (RT_SETJMP(frame.jb) == 0) {
        rt_val enc_args[2] = { cstr_val("utf-8"), cstr_val("surrogateescape") };
        rt_val s1 = by_decode((const unsigned char *)p1, (int64_t)n1, enc_args, 2, "decode");
        rt_val s2 = by_decode((const unsigned char *)p2, (int64_t)n2, enc_args, 2, "decode");
        rt_val args[2] = { s1, s2 };
        rt_val res = rt_val_call(box->callable, args, 2);
        int64_t v = sq3_int_arg(res, "collation");
        cmp = (v < 0) ? -1 : (v > 0 ? 1 : 0);
        rt_try_top = frame.prev;
    } else {
        rt_val exc = rt_try_caught(&frame);
        sq3_print_cb_exc(exc);
        cmp = 0;
    }
    return cmp;
}

static int sq3_authorizer_cb(void *ctx, int action, const char *arg1, const char *arg2, const char *dbname, const char *source)
{
    rt_sqlite_conn *conn = (rt_sqlite_conn *)ctx;
    if (!conn || rt_val_is_none(conn->authorizer)) return SQLITE_OK;
    int ret = SQLITE_DENY;
    rt_try frame;
    rt_try_push(&frame);
    if (RT_SETJMP(frame.jb) == 0) {
        rt_val args[5];
        args[0] = rt_val_int((int64_t)action);
        args[1] = arg1 ? sys_cstr(arg1) : rt_val_none();
        args[2] = arg2 ? sys_cstr(arg2) : rt_val_none();
        args[3] = dbname ? sys_cstr(dbname) : rt_val_none();
        args[4] = source ? sys_cstr(source) : rt_val_none();
        rt_val res = rt_val_call(conn->authorizer, args, 5);
        if (rt_val_is_int(res) || rt_val_is_bool(res)) {
            ret = (int)rt_val_i48(res);
        } else {
            ret = SQLITE_DENY;
        }
        rt_try_top = frame.prev;
    } else {
        rt_val exc = rt_try_caught(&frame);
        sq3_print_cb_exc(exc);
        ret = SQLITE_DENY;
    }
    return ret;
}

static int sq3_progress_cb(void *ctx)
{
    rt_sqlite_conn *conn = (rt_sqlite_conn *)ctx;
    if (!conn || rt_val_is_none(conn->progress_handler)) return 0;
    int ret = 1;
    rt_try frame;
    rt_try_push(&frame);
    if (RT_SETJMP(frame.jb) == 0) {
        rt_val res = rt_val_call(conn->progress_handler, NULL, 0);
        ret = rt_vtruthy(res) ? 1 : 0;
        rt_try_top = frame.prev;
    } else {
        rt_val exc = rt_try_caught(&frame);
        sq3_print_cb_exc(exc);
        ret = 1;
    }
    return ret;
}

static int sq3_trace_cb(unsigned mask, void *ctx, void *p, void *x)
{
    (void)mask;
    (void)x;
    rt_sqlite_conn *conn = (rt_sqlite_conn *)ctx;
    if (!conn || rt_val_is_none(conn->trace_callback)) return 0;
    sqlite3_stmt *stmt = (sqlite3_stmt *)p;
    char *expanded = stmt ? sqlite3_expanded_sql(stmt) : NULL;
    const char *sql = expanded ? expanded : (stmt ? sqlite3_sql(stmt) : NULL);
    if (!sql) {
        if (expanded) sqlite3_free(expanded);
        return 0;
    }
    rt_try frame;
    rt_try_push(&frame);
    if (RT_SETJMP(frame.jb) == 0) {
        rt_val arg = sys_cstr(sql);
        (void)rt_val_call(conn->trace_callback, &arg, 1);
        rt_try_top = frame.prev;
    } else {
        rt_val exc = rt_try_caught(&frame);
        sq3_print_cb_exc(exc);
    }
    if (expanded) sqlite3_free(expanded);
    return 0;
}

/* ---------- Row Object ---------- */
static rt_val sq3_row_make_fast(rt_val description, rt_val data_tuple)
{
    sq3_init_classes();
    rt_sqlite_row *r = (rt_sqlite_row *)rt_obj_new(&sq3_row_class, sizeof(rt_sqlite_row));
    r->data = data_tuple;
    r->description = description;
    rt_gc_wb_val(&r->data, r->data);
    rt_gc_wb_val(&r->description, r->description);
    return rt_val_obj(&r->hdr);
}

static rt_val sq3_row_init(rt_val *a, int64_t n)
{
    rt_sqlite_row *r = sq3_row_self(a, n, "__init__");
    if (n != 3) rt_fail_fmt("TypeError", "Row() takes exactly 2 arguments (%lld given)", (long long)(n - 1));
    if (!rt_val_is_obj(a[1]) || !rt_class_is_subclass(rt_val_obj_ptr(a[1])->cls, &sq3_cursor_class)) {
        rt_fail_fmt("TypeError", "Row() argument 1 must be sqlite3.Cursor, not %s", tag_name(a[1]));
    }
    if (!rt_val_is_tuple(a[2])) {
        rt_fail_fmt("TypeError", "Row() argument 2 must be tuple, not %s", tag_name(a[2]));
    }
    rt_sqlite_cursor *cur = (rt_sqlite_cursor *)rt_val_obj_ptr(a[1]);
    r->description = cur->description;
    r->data = a[2];
    rt_gc_wb_val(&r->description, r->description);
    rt_gc_wb_val(&r->data, r->data);
    return rt_val_none();
}

static rt_val sq3_row_len(rt_val *a, int64_t n)
{
    rt_sqlite_row *r = sq3_row_self(a, n, "__len__");
    if (!rt_val_is_tuple(r->data)) return rt_val_int(0);
    return rt_val_int(rt_val_tuple_ptr(r->data)->len);
}

static rt_val sq3_row_iter(rt_val *a, int64_t n)
{
    rt_sqlite_row *r = sq3_row_self(a, n, "__iter__");
    rt_val d = rt_val_is_tuple(r->data) ? r->data : rt_val_tuple(rt_tuple_empty());
    return rt_iter_builtin(d, 0, rt_val_none());
}

static rt_val sq3_row_keys(rt_val *a, int64_t n)
{
    rt_sqlite_row *r = sq3_row_self(a, n, "keys");
    if (n != 1) rt_fail_fmt("TypeError", "Row.keys() takes no arguments (%lld given)", (long long)(n - 1));
    rt_list *out = rt_list_new();
    if (rt_val_is_tuple(r->description)) {
        rt_tuple *desc = rt_val_tuple_ptr(r->description);
        for (int64_t i = 0; i < desc->len; i++) {
            rt_val col = desc->items[i];
            if (rt_val_is_tuple(col) && rt_val_tuple_ptr(col)->len > 0) {
                rt_list_append(out, rt_val_tuple_ptr(col)->items[0]);
            }
        }
    }
    return rt_val_list(out);
}

static rt_val sq3_row_getitem(rt_val *a, int64_t n)
{
    rt_sqlite_row *r = sq3_row_self(a, n, "__getitem__");
    if (n != 2) rt_fail("TypeError", "Row.__getitem__ takes exactly 1 argument");
    rt_val key = a[1];
    rt_tuple *data = rt_val_is_tuple(r->data) ? rt_val_tuple_ptr(r->data) : rt_tuple_empty();
    if (rt_val_is_str(key)) {
        const rt_str *ks = rt_val_str_ptr(key);
        if (rt_val_is_tuple(r->description)) {
            rt_tuple *desc = rt_val_tuple_ptr(r->description);
            for (int64_t i = 0; i < desc->len && i < data->len; i++) {
                rt_val col = desc->items[i];
                if (rt_val_is_tuple(col) && rt_val_tuple_ptr(col)->len > 0) {
                    rt_val cname = rt_val_tuple_ptr(col)->items[0];
                    if (rt_val_is_str(cname)) {
                        const rt_str *cs = rt_val_str_ptr(cname);
                        if (sq3_ascii_casecmp_n(cs->p, cs->len, ks->p, ks->len) == 0) {
                            return data->items[i];
                        }
                    }
                }
            }
        }
        rt_fail("IndexError", "No item with that key");
    }
    rt_val s0, s1, s2;
    if (rt_slice_unpack(key, &s0, &s1, &s2)) {
        return rt_val_slice(r->data, s0, s1, s2);
    }
    int64_t idx = sq3_int_arg(key, "Row.__getitem__");
    if (idx < 0) idx += data->len;
    if (idx < 0 || idx >= data->len) rt_fail("IndexError", "tuple index out of range");
    return data->items[idx];
}

static rt_val sq3_row_eq(rt_val *a, int64_t n)
{
    rt_sqlite_row *r = sq3_row_self(a, n, "__eq__");
    if (n != 2 || !rt_val_is_obj(a[1]) || !rt_class_is_subclass(rt_val_obj_ptr(a[1])->cls, &sq3_row_class)) {
        return rt_not_implemented();
    }
    rt_sqlite_row *o = (rt_sqlite_row *)rt_val_obj_ptr(a[1]);
    return rt_val_bool(rt_val_eq(r->description, o->description) && rt_val_eq(r->data, o->data));
}

static rt_val sq3_row_ne(rt_val *a, int64_t n)
{
    rt_val eq = sq3_row_eq(a, n);
    if (eq.bits == rt_not_implemented().bits) return eq;
    return rt_val_bool(!rt_val_bval(eq));
}

static rt_val sq3_row_hash(rt_val *a, int64_t n)
{
    rt_sqlite_row *r = sq3_row_self(a, n, "__hash__");
    int64_t h1 = rt_val_hash(r->description);
    int64_t h2 = rt_val_hash(r->data);
    return rt_val_int(h1 ^ h2);
}

static rt_val sq3_row_repr(rt_val *a, int64_t n)
{
    rt_sqlite_row *r = sq3_row_self(a, n, "__repr__");
    char buf[96];
    snprintf(buf, sizeof buf, "<sqlite3.Row object at %p>", (void *)r);
    return sys_cstr(buf);
}

/* ---------- Cursor Execution & Fetching ---------- */
static void sq3_cursor_clear_stmt(rt_sqlite_cursor *cur)
{
    if (cur->stmt_node) {
        sq3_stmt_node_release_cursor(cur->stmt_node);
        cur->stmt_node = NULL;
    }
    cur->has_row = 0;
    cur->done = 1;
}

static void sq3_cursor_build_desc_and_convs(rt_sqlite_cursor *cur, rt_sqlite_conn *conn, sqlite3_stmt *stmt)
{
    int ncols = sqlite3_column_count(stmt);
    if (ncols <= 0) {
        cur->description = rt_val_none();
        cur->col_converters = rt_val_none();
        return;
    }
    rt_tuple *desc = rt_tuple_new((int64_t)ncols);
    rt_tuple *convs = rt_tuple_new((int64_t)ncols);
    for (int i = 0; i < ncols; i++) {
        const char *raw_name = sqlite3_column_name(stmt, i);
        if (!raw_name) raw_name = "";
        size_t name_len = strlen(raw_name);
        rt_val conv = rt_val_none();
        if (conn->detect_types & SQ3_PARSE_COLNAMES) {
            const char *lb = strchr(raw_name, '[');
            if (lb) {
                const char *rb = strchr(lb + 1, ']');
                if (rb && rb > lb + 1) {
                    rt_val key = sq3_upper_str_n(lb + 1, (int64_t)(rb - (lb + 1)));
                    rt_val fn;
                    if (rt_dict_lookup(rt_val_dict_ptr(sq3_roots.converters), key, &fn)) {
                        conv = fn;
                    }
                    size_t cut = (size_t)(lb - raw_name);
                    while (cut > 0 && raw_name[cut - 1] == ' ') cut--;
                    name_len = cut;
                }
            }
        }
        if (rt_val_is_none(conv) && (conn->detect_types & SQ3_PARSE_DECLTYPES)) {
            const char *decl = sqlite3_column_decltype(stmt, i);
            if (decl) {
                const char *end = decl;
                while (*end && *end != ' ' && *end != '(') end++;
                if (end > decl) {
                    rt_val key = sq3_upper_str_n(decl, (int64_t)(end - decl));
                    rt_val fn;
                    if (rt_dict_lookup(rt_val_dict_ptr(sq3_roots.converters), key, &fn)) {
                        conv = fn;
                    }
                }
            }
        }
        rt_tuple *entry = rt_tuple_new(7);
        entry->items[0] = rt_val_str(make_str(raw_name, name_len));
        for (int k = 1; k < 7; k++) entry->items[k] = rt_val_none();
        rt_gc_wb_range(entry->items, 7 * sizeof(rt_val));
        desc->items[i] = rt_val_tuple(entry);
        convs->items[i] = conv;
    }
    rt_gc_wb_range(desc->items, (size_t)ncols * sizeof(rt_val));
    rt_gc_wb_range(convs->items, (size_t)ncols * sizeof(rt_val));
    cur->description = rt_val_tuple(desc);
    cur->col_converters = rt_val_tuple(convs);
    rt_gc_wb_val(&cur->description, cur->description);
    rt_gc_wb_val(&cur->col_converters, cur->col_converters);
}

static rt_val sq3_cursor_read_current_row(rt_sqlite_cursor *cur, rt_sqlite_conn *conn, sqlite3_stmt *stmt, rt_val cur_val)
{
    int ncols = sqlite3_column_count(stmt);
    rt_tuple *row = rt_tuple_new((int64_t)ncols);
    rt_tuple *convs = rt_val_is_tuple(cur->col_converters) ? rt_val_tuple_ptr(cur->col_converters) : NULL;
    for (int i = 0; i < ncols; i++) {
        int ct = sqlite3_column_type(stmt, i);
        rt_val val = rt_val_none();
        if (ct == SQLITE_NULL) {
            val = rt_val_none();
        } else if (convs && i < convs->len && !rt_val_is_none(convs->items[i])) {
            const void *p = sqlite3_column_blob(stmt, i);
            int n = sqlite3_column_bytes(stmt, i);
            rt_val bv = rt_bytes_from(p ? p : (const void *)"", (int64_t)n);
            val = rt_val_call(convs->items[i], &bv, 1);
        } else {
            switch (ct) {
            case SQLITE_INTEGER:
                val = rt_val_int((int64_t)sqlite3_column_int64(stmt, i));
                break;
            case SQLITE_FLOAT:
                val = rt_val_float(sqlite3_column_double(stmt, i));
                break;
            case SQLITE_BLOB: {
                const void *p = sqlite3_column_blob(stmt, i);
                int n = sqlite3_column_bytes(stmt, i);
                val = rt_bytes_from(p ? p : (const void *)"", (int64_t)n);
                break;
            }
            case SQLITE_TEXT: {
                const unsigned char *p = sqlite3_column_text(stmt, i);
                int n = sqlite3_column_bytes(stmt, i);
                val = sq3_decode_text_col(conn, p, n, sqlite3_column_name(stmt, i));
                break;
            }
            default:
                val = rt_val_none();
                break;
            }
        }
        row->items[i] = val;
    }
    rt_gc_wb_range(row->items, (size_t)ncols * sizeof(rt_val));
    rt_val row_tuple = rt_val_tuple(row);
    if (!rt_val_is_none(cur->row_factory)) {
        if (rt_val_is_class(cur->row_factory) && rt_val_class_ptr(cur->row_factory) == &sq3_row_class) {
            return sq3_row_make_fast(cur->description, row_tuple);
        }
        rt_val fargs[2] = { cur_val, row_tuple };
        return rt_val_call(cur->row_factory, fargs, 2);
    }
    return row_tuple;
}

static int sq3_is_mapping_params(rt_val params)
{
    if (rt_val_is_dict(params)) return 1;
    if (rt_val_is_tuple(params) || rt_val_is_list(params) || rt_val_is_str(params) ||
        rt_val_is_bytes(params) || rt_val_is_bytearray(params) || rt_val_is_memview(params)) {
        return 0;
    }
    if (rt_val_is_obj(params)) {
        rt_val keys_m = rt_val_getattr_default(params, rt_name_c("keys"), rt_val_none());
        if (!rt_val_is_none(keys_m)) return 1;
    }
    return 0;
}

static void sq3_bind_parameters(rt_sqlite_conn *conn, sqlite3_stmt *stmt, rt_val params)
{
    int nparams = sqlite3_bind_parameter_count(stmt);
    if (sq3_is_mapping_params(params)) {
        for (volatile int i = 1; i <= nparams; i++) {
            const char *pname = sqlite3_bind_parameter_name(stmt, i);
            if (!pname || pname[0] == '\0') {
                sq3_raise_fmt(&sq3_exc_ProgrammingError,
                              "Binding %d has no name, but you supplied a dictionary (which has only names).", i);
            }
            rt_val key = sys_cstr(pname + 1);
            rt_val val;
            if (rt_val_is_dict(params)) {
                if (!rt_dict_lookup(rt_val_dict_ptr(params), key, &val)) {
                    sq3_raise_fmt(&sq3_exc_ProgrammingError,
                                  "You did not supply a value for binding parameter :%s.", pname + 1);
                }
            } else {
                rt_try frame;
                rt_try_push(&frame);
                if (RT_SETJMP(frame.jb) == 0) {
                    val = rt_val_getitem(params, key);
                    rt_try_top = frame.prev;
                } else {
                    rt_val exc = rt_try_caught(&frame);
                    if (rt_exc_match(exc, &rt_exc_KeyError)) {
                        sq3_raise_fmt(&sq3_exc_ProgrammingError,
                                      "You did not supply a value for binding parameter :%s.", pname + 1);
                    }
                    rt_raise_again(exc);
                }
            }
            int rc = sq3_bind_one_val(conn->db, stmt, i, val, 1);
            if (rc != SQLITE_OK) sq3_raise_rc(conn->db, rc, NULL);
        }
        return;
    }
    /* Sequence / positional bindings */
    int64_t given = 0;
    if (rt_val_is_tuple(params)) {
        rt_tuple *t = rt_val_tuple_ptr(params);
        given = t->len;
        if (given != (int64_t)nparams) {
            sq3_raise_fmt(&sq3_exc_ProgrammingError,
                          "Incorrect number of bindings supplied. The current statement uses %d, and there are %lld supplied.",
                          nparams, (long long)given);
        }
        for (int i = 0; i < nparams; i++) {
            int rc = sq3_bind_one_val(conn->db, stmt, i + 1, t->items[i], 1);
            if (rc != SQLITE_OK) sq3_raise_rc(conn->db, rc, NULL);
        }
    } else if (rt_val_is_list(params)) {
        rt_list *l = rt_val_list_ptr(params);
        given = l->len;
        if (given != (int64_t)nparams) {
            sq3_raise_fmt(&sq3_exc_ProgrammingError,
                          "Incorrect number of bindings supplied. The current statement uses %d, and there are %lld supplied.",
                          nparams, (long long)given);
        }
        for (int i = 0; i < nparams; i++) {
            int rc = sq3_bind_one_val(conn->db, stmt, i + 1, rt_list_get(l, i), 1);
            if (rc != SQLITE_OK) sq3_raise_rc(conn->db, rc, NULL);
        }
    } else {
        /* Generic sequence via len + getitem */
        rt_try frame;
        rt_try_push(&frame);
        if (RT_SETJMP(frame.jb) == 0) {
            given = rt_val_len(params);
            rt_try_top = frame.prev;
        } else {
            (void)rt_try_caught(&frame);
            sq3_raise_fmt(&sq3_exc_ProgrammingError, "parameters are of unsupported type");
        }
        if (given != (int64_t)nparams) {
            sq3_raise_fmt(&sq3_exc_ProgrammingError,
                          "Incorrect number of bindings supplied. The current statement uses %d, and there are %lld supplied.",
                          nparams, (long long)given);
        }
        for (int i = 0; i < nparams; i++) {
            rt_val item = rt_val_getitem(params, rt_val_int((int64_t)i));
            int rc = sq3_bind_one_val(conn->db, stmt, i + 1, item, 1);
            if (rc != SQLITE_OK) sq3_raise_rc(conn->db, rc, NULL);
        }
    }
}

static int sq3_has_trailing_sql(const char *tail)
{
    if (!tail) return 0;
    const char *p = tail;
    for (;;) {
        while (*p && sq3_ascii_isspace((unsigned char)*p)) p++;
        if (p[0] == '-' && p[1] == '-') {
            p += 2;
            while (*p && *p != '\n') p++;
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) p++;
            if (*p) p += 2;
            continue;
        }
        break;
    }
    return *p != '\0';
}

static void sq3_maybe_begin_dml(rt_sqlite_conn *conn, const char *sql)
{
    if (conn->autocommit == SQ3_LEGACY_TRANSACTION_CONTROL &&
        conn->isolation_kind != SQ3_ISO_NONE &&
        sqlite3_get_autocommit(conn->db) != 0 &&
        sq3_sql_is_dml(sql)) {
        const char *bsql = sq3_begin_sql(conn->isolation_kind);
        if (bsql) sq3_exec_simple(conn, bsql);
    }
}

static rt_val sq3_cursor_init(rt_val *a, int64_t n)
{
    rt_sqlite_cursor *cur = sq3_cursor_self(a, n, "__init__");
    if (n != 2) rt_fail_fmt("TypeError", "Cursor() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    if (!rt_val_is_obj(a[1]) || !rt_class_is_subclass(rt_val_obj_ptr(a[1])->cls, &sq3_conn_class)) {
        rt_fail_fmt("TypeError", "Cursor() argument 1 must be sqlite3.Connection, not %s", tag_name(a[1]));
    }
    rt_sqlite_conn *conn = (rt_sqlite_conn *)rt_val_obj_ptr(a[1]);
    cur->conn = a[1];
    cur->row_factory = conn->row_factory;
    cur->description = rt_val_none();
    cur->lastrowid = rt_val_none();
    cur->col_converters = rt_val_none();
    cur->rowcount = -1;
    cur->arraysize = 1;
    cur->closed = 0;
    cur->initialized = 1;
    cur->locked = 0;
    cur->has_row = 0;
    cur->done = 1;
    cur->stmt_node = NULL;
    rt_gc_wb_val(&cur->conn, cur->conn);
    rt_gc_wb_val(&cur->row_factory, cur->row_factory);
    return rt_val_none();
}

static rt_val sq3_cursor_del(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_obj(a[0])) return rt_val_none();
    rt_sqlite_cursor *cur = (rt_sqlite_cursor *)rt_val_obj_ptr(a[0]);
    sq3_cursor_clear_stmt(cur);
    return rt_val_none();
}

static rt_val sq3_cursor_close(rt_val *a, int64_t n)
{
    rt_sqlite_cursor *cur = sq3_cursor_self(a, n, "close");
    if (n != 1) rt_fail_fmt("TypeError", "Cursor.close() takes no arguments (%lld given)", (long long)(n - 1));
    if (!cur->initialized) sq3_raise_msg(&sq3_exc_ProgrammingError, "Base Cursor.__init__ not called.");
    if (rt_val_is_obj(cur->conn)) {
        rt_sqlite_conn *c = (rt_sqlite_conn *)rt_val_obj_ptr(cur->conn);
        if (c->initialized && !c->db) sq3_raise_msg(&sq3_exc_ProgrammingError, "Cannot operate on a closed database.");
    }
    sq3_cursor_clear_stmt(cur);
    cur->closed = 1;
    return rt_val_none();
}

static rt_val sq3_cursor_execute(rt_val *a, int64_t n)
{
    rt_sqlite_cursor *cur = sq3_cursor_self(a, n, "execute");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "execute() takes 1 or 2 arguments (%lld given)", (long long)(n - 1));
    rt_sqlite_conn *conn = sq3_cursor_check_open(cur);
    if (cur->locked) sq3_raise_msg(&sq3_exc_ProgrammingError, "Recursive use of cursors not allowed.");
    int64_t sql_len = 0;
    const char *sql = sq3_str_cstr_no_nul(a[1], "sql", &sql_len);
    volatile rt_val params_v = (n >= 3 && !SQ3_ISDUM(a[2])) ? a[2] : rt_val_tuple(rt_tuple_empty());

    sq3_cursor_clear_stmt(cur);
    cur->description = rt_val_none();
    cur->col_converters = rt_val_none();
    cur->rowcount = -1;
    cur->locked = 1;

    sqlite3_stmt *stmt = NULL;
    const char *tail = NULL;
    rt_try frame;
    rt_try_push(&frame);
    if (RT_SETJMP(frame.jb) == 0) {
        if (sql_len > INT_MAX) rt_fail("OverflowError", "query string too long");
        int rc = sqlite3_prepare_v2(conn->db, sql, (int)sql_len, &stmt, &tail);
        if (rc != SQLITE_OK) {
            if (stmt) { sqlite3_finalize(stmt); stmt = NULL; }
            sq3_raise_rc(conn->db, rc, NULL);
        }
        if (sq3_has_trailing_sql(tail)) {
            if (stmt) { sqlite3_finalize(stmt); stmt = NULL; }
            sq3_raise_msg(&sq3_exc_ProgrammingError, "You can only execute one statement at a time.");
        }
        if (!stmt) {
            cur->locked = 0;
            rt_try_top = frame.prev;
            return a[0];
        }
        int is_dml = sq3_sql_is_dml(sql);
        sq3_maybe_begin_dml(conn, sql);
        rt_val params = params_v;
        sq3_bind_parameters(conn, stmt, params);
        cur->stmt_node = sq3_stmt_node_new(conn, stmt);
        stmt = NULL; /* owned by cur->stmt_node now */

        int ncols = sqlite3_column_count(cur->stmt_node->stmt);
        if (ncols > 0) sq3_cursor_build_desc_and_convs(cur, conn, cur->stmt_node->stmt);

        rc = sqlite3_step(cur->stmt_node->stmt);
        if (rc == SQLITE_ROW) {
            cur->has_row = 1;
            cur->done = 0;
            if (is_dml && ncols == 0) cur->rowcount = (int64_t)sqlite3_changes(conn->db);
            cur->lastrowid = rt_val_int((int64_t)sqlite3_last_insert_rowid(conn->db));
            rt_gc_wb_val(&cur->lastrowid, cur->lastrowid);
        } else if (rc == SQLITE_DONE) {
            cur->has_row = 0;
            cur->done = 1;
            if (is_dml) cur->rowcount = (int64_t)sqlite3_changes(conn->db);
            cur->lastrowid = rt_val_int((int64_t)sqlite3_last_insert_rowid(conn->db));
            rt_gc_wb_val(&cur->lastrowid, cur->lastrowid);
            sq3_cursor_clear_stmt(cur);
        } else {
            sq3_cursor_clear_stmt(cur);
            sq3_raise_rc(conn->db, rc, NULL);
        }
        cur->locked = 0;
        rt_try_top = frame.prev;
        return a[0];
    } else {
        rt_val exc = rt_try_caught(&frame);
        if (stmt) sqlite3_finalize(stmt);
        sq3_cursor_clear_stmt(cur);
        cur->locked = 0;
        rt_raise_again(exc);
    }
}

static rt_val sq3_cursor_executemany(rt_val *a, int64_t n)
{
    rt_sqlite_cursor *cur = sq3_cursor_self(a, n, "executemany");
    if (n != 3) rt_fail_fmt("TypeError", "executemany() takes exactly 2 arguments (%lld given)", (long long)(n - 1));
    rt_sqlite_conn *conn = sq3_cursor_check_open(cur);
    if (cur->locked) sq3_raise_msg(&sq3_exc_ProgrammingError, "Recursive use of cursors not allowed.");
    int64_t sql_len = 0;
    const char *sql = sq3_str_cstr_no_nul(a[1], "sql", &sql_len);
    rt_val seq = a[2];

    sq3_cursor_clear_stmt(cur);
    cur->description = rt_val_none();
    cur->col_converters = rt_val_none();
    cur->rowcount = -1;
    cur->locked = 1;

    sqlite3_stmt *stmt = NULL;
    const char *tail = NULL;
    rt_try frame;
    rt_try_push(&frame);
    if (RT_SETJMP(frame.jb) == 0) {
        if (sql_len > INT_MAX) rt_fail("OverflowError", "query string too long");
        int rc = sqlite3_prepare_v2(conn->db, sql, (int)sql_len, &stmt, &tail);
        if (rc != SQLITE_OK) {
            if (stmt) { sqlite3_finalize(stmt); stmt = NULL; }
            sq3_raise_rc(conn->db, rc, NULL);
        }
        if (sq3_has_trailing_sql(tail)) {
            if (stmt) { sqlite3_finalize(stmt); stmt = NULL; }
            sq3_raise_msg(&sq3_exc_ProgrammingError, "You can only execute one statement at a time.");
        }
        if (!stmt) {
            cur->locked = 0;
            rt_try_top = frame.prev;
            return a[0];
        }
        if (sqlite3_column_count(stmt) > 0) {
            sqlite3_finalize(stmt);
            stmt = NULL;
            sq3_raise_msg(&sq3_exc_ProgrammingError, "executemany() can only execute DML statements.");
        }
        int is_dml = sq3_sql_is_dml(sql);
        sq3_maybe_begin_dml(conn, sql);
        cur->stmt_node = sq3_stmt_node_new(conn, stmt);
        stmt = NULL;
        if (is_dml) cur->rowcount = 0;

        rt_iter it = rt_val_iter(seq);
        rt_val params;
        while (rt_iter_next(&it, &params)) {
            sqlite3_stmt *st = cur->stmt_node ? cur->stmt_node->stmt : NULL;
            if (!st) sq3_raise_msg(&sq3_exc_ProgrammingError, "Cannot operate on a closed cursor.");
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
            sq3_bind_parameters(conn, st, params);
            rc = sqlite3_step(st);
            if (rc == SQLITE_ROW) {
                sq3_raise_msg(&sq3_exc_ProgrammingError, "executemany() can only execute DML statements.");
            } else if (rc != SQLITE_DONE) {
                sq3_raise_rc(conn->db, rc, NULL);
            }
            if (is_dml) cur->rowcount += (int64_t)sqlite3_changes(conn->db);
        }
        sq3_cursor_clear_stmt(cur);
        cur->locked = 0;
        rt_try_top = frame.prev;
        return a[0];
    } else {
        rt_val exc = rt_try_caught(&frame);
        if (stmt) sqlite3_finalize(stmt);
        sq3_cursor_clear_stmt(cur);
        cur->locked = 0;
        rt_raise_again(exc);
    }
}

static rt_val sq3_cursor_executescript(rt_val *a, int64_t n)
{
    rt_sqlite_cursor *cur = sq3_cursor_self(a, n, "executescript");
    if (n != 2) rt_fail_fmt("TypeError", "executescript() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    rt_sqlite_conn *conn = sq3_cursor_check_open(cur);
    if (cur->locked) sq3_raise_msg(&sq3_exc_ProgrammingError, "Recursive use of cursors not allowed.");
    int64_t sql_len = 0;
    const char *sql = sq3_str_cstr_no_nul(a[1], "sql_script", &sql_len);

    sq3_cursor_clear_stmt(cur);
    cur->description = rt_val_none();
    cur->col_converters = rt_val_none();
    cur->rowcount = -1;
    cur->locked = 1;

    if (conn->autocommit == SQ3_LEGACY_TRANSACTION_CONTROL && !sqlite3_get_autocommit(conn->db)) {
        rt_try f0;
        rt_try_push(&f0);
        if (RT_SETJMP(f0.jb) == 0) {
            sq3_exec_simple(conn, "COMMIT");
            rt_try_top = f0.prev;
        } else {
            rt_val exc = rt_try_caught(&f0);
            cur->locked = 0;
            rt_raise_again(exc);
        }
    }

    sqlite3_stmt *stmt = NULL;
    rt_try frame;
    rt_try_push(&frame);
    if (RT_SETJMP(frame.jb) == 0) {
        const char *p = sql;
        const char *end = sql + sql_len;
        while (p < end) {
            const char *tail = NULL;
            int rem = (end - p) > INT_MAX ? INT_MAX : (int)(end - p);
            int rc = sqlite3_prepare_v2(conn->db, p, rem, &stmt, &tail);
            if (rc != SQLITE_OK) {
                if (stmt) { sqlite3_finalize(stmt); stmt = NULL; }
                sq3_raise_rc(conn->db, rc, NULL);
            }
            if (stmt) {
                do {
                    rc = sqlite3_step(stmt);
                } while (rc == SQLITE_ROW);
                int frc = sqlite3_finalize(stmt);
                stmt = NULL;
                if (rc != SQLITE_DONE) sq3_raise_rc(conn->db, rc, NULL);
                if (frc != SQLITE_OK) sq3_raise_rc(conn->db, frc, NULL);
            }
            if (!tail || tail <= p) break;
            p = tail;
        }
        cur->locked = 0;
        rt_try_top = frame.prev;
        return a[0];
    } else {
        rt_val exc = rt_try_caught(&frame);
        if (stmt) sqlite3_finalize(stmt);
        cur->locked = 0;
        rt_raise_again(exc);
    }
}

static int sq3_cursor_fetch_one_internal(rt_sqlite_cursor *cur, rt_val cur_val, rt_val *out_row)
{
    rt_sqlite_conn *conn = sq3_cursor_check_open(cur);
    if (cur->done || !cur->stmt_node || !cur->stmt_node->stmt) return 0;
    sqlite3_stmt *stmt = cur->stmt_node->stmt;
    if (!cur->has_row) {
        int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE) {
            sq3_cursor_clear_stmt(cur);
            return 0;
        }
        if (rc != SQLITE_ROW) {
            sq3_cursor_clear_stmt(cur);
            sq3_raise_rc(conn->db, rc, NULL);
        }
        cur->has_row = 1;
    }
    *out_row = sq3_cursor_read_current_row(cur, conn, stmt, cur_val);
    cur->has_row = 0;
    return 1;
}

static rt_val sq3_cursor_fetchone(rt_val *a, int64_t n)
{
    rt_sqlite_cursor *cur = sq3_cursor_self(a, n, "fetchone");
    if (n != 1) rt_fail_fmt("TypeError", "fetchone() takes no arguments (%lld given)", (long long)(n - 1));
    rt_val row;
    if (!sq3_cursor_fetch_one_internal(cur, a[0], &row)) return rt_val_none();
    return row;
}

static rt_val sq3_cursor_fetchmany(rt_val *a, int64_t n)
{
    rt_sqlite_cursor *cur = sq3_cursor_self(a, n, "fetchmany");
    if (n > 2) rt_fail_fmt("TypeError", "fetchmany() takes at most 1 argument (%lld given)", (long long)(n - 1));
    (void)sq3_cursor_check_open(cur);
    int64_t maxrows = cur->arraysize;
    if (n >= 2 && !SQ3_ISDUM(a[1])) {
        maxrows = sq3_int_arg(a[1], "fetchmany");
    }
    rt_list *out = rt_list_new();
    for (int64_t i = 0; i < maxrows; i++) {
        rt_val row;
        if (!sq3_cursor_fetch_one_internal(cur, a[0], &row)) break;
        rt_list_append(out, row);
    }
    return rt_val_list(out);
}

static rt_val sq3_cursor_fetchall(rt_val *a, int64_t n)
{
    rt_sqlite_cursor *cur = sq3_cursor_self(a, n, "fetchall");
    if (n != 1) rt_fail_fmt("TypeError", "fetchall() takes no arguments (%lld given)", (long long)(n - 1));
    (void)sq3_cursor_check_open(cur);
    rt_list *out = rt_list_new();
    for (;;) {
        rt_val row;
        if (!sq3_cursor_fetch_one_internal(cur, a[0], &row)) break;
        rt_list_append(out, row);
    }
    return rt_val_list(out);
}

static rt_val sq3_cursor_iter(rt_val *a, int64_t n)
{
    (void)sq3_cursor_self(a, n, "__iter__");
    return a[0];
}

static rt_val sq3_cursor_next(rt_val *a, int64_t n)
{
    rt_sqlite_cursor *cur = sq3_cursor_self(a, n, "__next__");
    rt_val row;
    if (!sq3_cursor_fetch_one_internal(cur, a[0], &row)) {
        rt_fail("StopIteration", "");
    }
    return row;
}

static rt_val sq3_cursor_setinputsizes(rt_val *a, int64_t n)
{
    rt_sqlite_cursor *cur = sq3_cursor_self(a, n, "setinputsizes");
    if (n != 2) rt_fail_fmt("TypeError", "setinputsizes() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    (void)sq3_cursor_check_open(cur);
    return rt_val_none();
}

static rt_val sq3_cursor_setoutputsize(rt_val *a, int64_t n)
{
    rt_sqlite_cursor *cur = sq3_cursor_self(a, n, "setoutputsize");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "setoutputsize() takes 1 or 2 arguments (%lld given)", (long long)(n - 1));
    (void)sq3_cursor_check_open(cur);
    return rt_val_none();
}

static rt_val sq3_cursor_repr(rt_val *a, int64_t n)
{
    rt_sqlite_cursor *cur = sq3_cursor_self(a, n, "__repr__");
    char buf[96];
    snprintf(buf, sizeof buf, "<sqlite3.Cursor object at %p>", (void *)cur);
    return sys_cstr(buf);
}

/* Cursor Properties */
static rt_val sq3_cur_get_conn(rt_val *a, int64_t n) { return sq3_cursor_self(a, n, "connection")->conn; }
static rt_val sq3_cur_get_desc(rt_val *a, int64_t n) { return sq3_cursor_self(a, n, "description")->description; }
static rt_val sq3_cur_get_rowcount(rt_val *a, int64_t n) { return rt_val_int(sq3_cursor_self(a, n, "rowcount")->rowcount); }
static rt_val sq3_cur_get_lastrowid(rt_val *a, int64_t n) { return sq3_cursor_self(a, n, "lastrowid")->lastrowid; }
static rt_val sq3_cur_get_arraysize(rt_val *a, int64_t n) { return rt_val_int(sq3_cursor_self(a, n, "arraysize")->arraysize); }
static rt_val sq3_cur_set_arraysize(rt_val *a, int64_t n)
{
    rt_sqlite_cursor *cur = sq3_cursor_self(a, n, "arraysize");
    cur->arraysize = sq3_int_arg(a[1], "arraysize");
    return rt_val_none();
}
static rt_val sq3_cur_get_row_factory(rt_val *a, int64_t n) { return sq3_cursor_self(a, n, "row_factory")->row_factory; }
static rt_val sq3_cur_set_row_factory(rt_val *a, int64_t n)
{
    rt_sqlite_cursor *cur = sq3_cursor_self(a, n, "row_factory");
    cur->row_factory = a[1];
    rt_gc_wb_val(&cur->row_factory, cur->row_factory);
    return rt_val_none();
}

/* ---------- Blob Object ---------- */
static void sq3_slice_indices(rt_val s0, rt_val s1, rt_val s2, int64_t len,
                              int64_t *out_start, int64_t *out_stop, int64_t *out_step, int64_t *out_slen)
{
    int64_t step = rt_val_is_none(s2) ? 1 : sq3_int_arg(s2, "slice");
    if (step == 0) rt_fail("ValueError", "slice step cannot be zero");
    int64_t start, stop;
    if (rt_val_is_none(s0)) {
        start = step < 0 ? len - 1 : 0;
    } else {
        start = sq3_int_arg(s0, "slice");
        if (start < 0) start += len;
        if (start < 0) start = step < 0 ? -1 : 0;
        if (start >= len) start = step < 0 ? len - 1 : len;
    }
    if (rt_val_is_none(s1)) {
        stop = step < 0 ? -1 : len;
    } else {
        stop = sq3_int_arg(s1, "slice");
        if (stop < 0) stop += len;
        if (stop < 0) stop = step < 0 ? -1 : 0;
        if (stop >= len) stop = step < 0 ? len - 1 : len;
    }
    int64_t slen = 0;
    if (step > 0 && start < stop) slen = (stop - start - 1) / step + 1;
    else if (step < 0 && stop < start) slen = (start - stop - 1) / (-step) + 1;
    *out_start = start;
    *out_stop = stop;
    *out_step = step;
    *out_slen = slen;
}

static rt_val sq3_blob_close(rt_val *a, int64_t n)
{
    rt_sqlite_blob *b = sq3_blob_self(a, n, "close");
    if (n != 1) rt_fail_fmt("TypeError", "Blob.close() takes no arguments (%lld given)", (long long)(n - 1));
    if (b->blob_node) {
        sq3_blob_node_release_blob(b->blob_node);
        b->blob_node = NULL;
    }
    return rt_val_none();
}

static rt_val sq3_blob_del(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_obj(a[0])) return rt_val_none();
    rt_sqlite_blob *b = (rt_sqlite_blob *)rt_val_obj_ptr(a[0]);
    if (b->blob_node) {
        sq3_blob_node_release_blob(b->blob_node);
        b->blob_node = NULL;
    }
    return rt_val_none();
}

static rt_val sq3_blob_enter(rt_val *a, int64_t n)
{
    rt_sqlite_blob *b = sq3_blob_self(a, n, "__enter__");
    (void)sq3_blob_check_open(b);
    return a[0];
}

static rt_val sq3_blob_exit(rt_val *a, int64_t n)
{
    rt_sqlite_blob *b = sq3_blob_self(a, n, "__exit__");
    if (b->blob_node) {
        sq3_blob_node_release_blob(b->blob_node);
        b->blob_node = NULL;
    }
    return rt_val_bool(false);
}

static rt_val sq3_blob_len(rt_val *a, int64_t n)
{
    rt_sqlite_blob *b = sq3_blob_self(a, n, "__len__");
    sqlite3_blob *bl = sq3_blob_check_open(b);
    return rt_val_int((int64_t)sqlite3_blob_bytes(bl));
}

static rt_val sq3_blob_read(rt_val *a, int64_t n)
{
    rt_sqlite_blob *b = sq3_blob_self(a, n, "read");
    sqlite3_blob *bl = sq3_blob_check_open(b);
    int64_t total = (int64_t)sqlite3_blob_bytes(bl);
    int64_t req = (n >= 2 && !SQ3_ISDUM(a[1])) ? sq3_int_arg(a[1], "read") : -1;
    int64_t avail = total - b->offset;
    if (avail <= 0 || req == 0) return rt_bytes_from("", 0);
    int64_t to_read = (req < 0 || req > avail) ? avail : req;
    unsigned char *buf = (unsigned char *)malloc((size_t)to_read);
    if (!buf) rt_fail("MemoryError", "out of memory");
    int rc = sqlite3_blob_read(bl, buf, (int)to_read, (int)b->offset);
    if (rc != SQLITE_OK) {
        free(buf);
        rt_sqlite_conn *c = (rt_sqlite_conn *)rt_val_obj_ptr(b->conn);
        sq3_raise_rc(c->db, rc, NULL);
    }
    b->offset += to_read;
    rt_val res = rt_bytes_from(buf, to_read);
    free(buf);
    return res;
}

static rt_val sq3_blob_write(rt_val *a, int64_t n)
{
    rt_sqlite_blob *b = sq3_blob_self(a, n, "write");
    if (n != 2) rt_fail_fmt("TypeError", "Blob.write() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    sqlite3_blob *bl = sq3_blob_check_open(b);
    const unsigned char *p = NULL;
    int64_t len = 0;
    if (!by_flat(a[1], &p, &len)) {
        rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(a[1]));
    }
    int64_t total = (int64_t)sqlite3_blob_bytes(bl);
    if (len > total - b->offset) rt_fail("ValueError", "data longer than blob length");
    if (len > 0) {
        int rc = sqlite3_blob_write(bl, p, (int)len, (int)b->offset);
        if (rc != SQLITE_OK) {
            rt_sqlite_conn *c = (rt_sqlite_conn *)rt_val_obj_ptr(b->conn);
            sq3_raise_rc(c->db, rc, NULL);
        }
        b->offset += len;
    }
    return rt_val_none();
}

static rt_val sq3_blob_seek(rt_val *a, int64_t n)
{
    rt_sqlite_blob *b = sq3_blob_self(a, n, "seek");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "Blob.seek() takes 1 or 2 arguments (%lld given)", (long long)(n - 1));
    sqlite3_blob *bl = sq3_blob_check_open(b);
    int64_t off = sq3_int_arg(a[1], "seek");
    int64_t origin = (n >= 3 && !SQ3_ISDUM(a[2])) ? sq3_int_arg(a[2], "seek") : 0;
    int64_t total = (int64_t)sqlite3_blob_bytes(bl);
    int64_t target;
    if (origin == 0) target = off;
    else if (origin == 1) target = b->offset + off;
    else if (origin == 2) target = total + off;
    else rt_fail("ValueError", "'origin' should be os.SEEK_SET, os.SEEK_CUR, or os.SEEK_END");
    if (target < 0 || target > total) rt_fail("ValueError", "offset out of blob boundary");
    b->offset = target;
    return rt_val_none();
}

static rt_val sq3_blob_tell(rt_val *a, int64_t n)
{
    rt_sqlite_blob *b = sq3_blob_self(a, n, "tell");
    if (n != 1) rt_fail_fmt("TypeError", "Blob.tell() takes no arguments (%lld given)", (long long)(n - 1));
    (void)sq3_blob_check_open(b);
    return rt_val_int(b->offset);
}

static rt_val sq3_blob_getitem(rt_val *a, int64_t n)
{
    rt_sqlite_blob *b = sq3_blob_self(a, n, "__getitem__");
    if (n != 2) rt_fail("TypeError", "Blob.__getitem__ takes 1 argument");
    sqlite3_blob *bl = sq3_blob_check_open(b);
    int64_t total = (int64_t)sqlite3_blob_bytes(bl);
    rt_val s0, s1, s2;
    if (rt_slice_unpack(a[1], &s0, &s1, &s2)) {
        int64_t start, stop, step, slen;
        sq3_slice_indices(s0, s1, s2, total, &start, &stop, &step, &slen);
        if (slen == 0) return rt_bytes_from("", 0);
        unsigned char *buf = (unsigned char *)malloc((size_t)slen);
        if (!buf) rt_fail("MemoryError", "out of memory");
        if (step == 1) {
            int rc = sqlite3_blob_read(bl, buf, (int)slen, (int)start);
            if (rc != SQLITE_OK) {
                free(buf);
                rt_sqlite_conn *c = (rt_sqlite_conn *)rt_val_obj_ptr(b->conn);
                sq3_raise_rc(c->db, rc, NULL);
            }
        } else {
            for (int64_t i = 0; i < slen; i++) {
                int rc = sqlite3_blob_read(bl, &buf[i], 1, (int)(start + i * step));
                if (rc != SQLITE_OK) {
                    free(buf);
                    rt_sqlite_conn *c = (rt_sqlite_conn *)rt_val_obj_ptr(b->conn);
                    sq3_raise_rc(c->db, rc, NULL);
                }
            }
        }
        rt_val res = rt_bytes_from(buf, slen);
        free(buf);
        return res;
    }
    int64_t idx = sq3_int_arg(a[1], "Blob.__getitem__");
    if (idx < 0) idx += total;
    if (idx < 0 || idx >= total) rt_fail("IndexError", "Blob index out of range");
    unsigned char byte = 0;
    int rc = sqlite3_blob_read(bl, &byte, 1, (int)idx);
    if (rc != SQLITE_OK) {
        rt_sqlite_conn *c = (rt_sqlite_conn *)rt_val_obj_ptr(b->conn);
        sq3_raise_rc(c->db, rc, NULL);
    }
    return rt_val_int((int64_t)byte);
}

static rt_val sq3_blob_setitem(rt_val *a, int64_t n)
{
    rt_sqlite_blob *b = sq3_blob_self(a, n, "__setitem__");
    if (n != 3) rt_fail("TypeError", "Blob.__setitem__ takes 2 arguments");
    sqlite3_blob *bl = sq3_blob_check_open(b);
    int64_t total = (int64_t)sqlite3_blob_bytes(bl);
    rt_val s0, s1, s2;
    if (rt_slice_unpack(a[1], &s0, &s1, &s2)) {
        int64_t start, stop, step, slen;
        sq3_slice_indices(s0, s1, s2, total, &start, &stop, &step, &slen);
        const unsigned char *p = NULL;
        int64_t vlen = 0;
        if (!by_flat(a[2], &p, &vlen)) {
            rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(a[2]));
        }
        if (vlen != slen) rt_fail("IndexError", "Blob slice assignment is wrong size");
        if (slen == 0) return rt_val_none();
        if (step == 1) {
            int rc = sqlite3_blob_write(bl, p, (int)slen, (int)start);
            if (rc != SQLITE_OK) {
                rt_sqlite_conn *c = (rt_sqlite_conn *)rt_val_obj_ptr(b->conn);
                sq3_raise_rc(c->db, rc, NULL);
            }
        } else {
            for (int64_t i = 0; i < slen; i++) {
                int rc = sqlite3_blob_write(bl, &p[i], 1, (int)(start + i * step));
                if (rc != SQLITE_OK) {
                    rt_sqlite_conn *c = (rt_sqlite_conn *)rt_val_obj_ptr(b->conn);
                    sq3_raise_rc(c->db, rc, NULL);
                }
            }
        }
        return rt_val_none();
    }
    int64_t idx = sq3_int_arg(a[1], "Blob.__setitem__");
    if (idx < 0) idx += total;
    if (idx < 0 || idx >= total) rt_fail("IndexError", "Blob index out of range");
    int64_t v = sq3_int_arg(a[2], "Blob.__setitem__");
    if (v < 0 || v > 255) rt_fail("ValueError", "byte must be in range(0, 256)");
    unsigned char byte = (unsigned char)v;
    int rc = sqlite3_blob_write(bl, &byte, 1, (int)idx);
    if (rc != SQLITE_OK) {
        rt_sqlite_conn *c = (rt_sqlite_conn *)rt_val_obj_ptr(b->conn);
        sq3_raise_rc(c->db, rc, NULL);
    }
    return rt_val_none();
}

static rt_val sq3_blob_repr(rt_val *a, int64_t n)
{
    rt_sqlite_blob *b = sq3_blob_self(a, n, "__repr__");
    char buf[96];
    snprintf(buf, sizeof buf, "<sqlite3.Blob object at %p>", (void *)b);
    return sys_cstr(buf);
}

/* ---------- Connection Object ---------- */
static void sq3_conn_open_impl(rt_sqlite_conn *c, rt_val database, double timeout, int detect_types,
                               rt_val isolation_level, int check_same_thread, int uri, int autocommit)
{
    if (c->db) {
        sq3_conn_finalize_all_stmts(c);
        sq3_conn_close_all_blobs(c);
        sqlite3_close_v2(c->db);
        c->db = NULL;
    }
    int iso_kind = sq3_parse_isolation_level(isolation_level);
    const char *path = sq3_fspath_cstr(database, NULL);
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;
    if (uri) flags |= SQLITE_OPEN_URI;
    if (!check_same_thread) flags |= SQLITE_OPEN_NOMUTEX;
    sqlite3 *db = NULL;
    int rc = sqlite3_open_v2(path, &db, flags, NULL);
    if (rc != SQLITE_OK) {
        if (db) {
            int ext = sqlite3_extended_errcode(db);
            const char *msg = sqlite3_errmsg(db);
            char copy[512];
            snprintf(copy, sizeof copy, "%s", msg ? msg : "unable to open database file");
            sqlite3_close_v2(db);
            sq3_raise_rc(NULL, ext, copy);
        }
        sq3_raise_rc(NULL, rc, NULL);
    }
    sqlite3_extended_result_codes(db, 1);
    if (timeout > 0.0) {
        int ms = (int)(timeout * 1000.0);
        if (ms > 0) sqlite3_busy_timeout(db, ms);
    }
    c->db = db;
    c->detect_types = detect_types;
    c->autocommit = autocommit;
    c->isolation_kind = iso_kind;
    c->check_same_thread = check_same_thread;
    c->timeout = timeout;
    c->row_factory = rt_val_none();
    c->text_factory = rt_val_class(&rt_type_str);
    c->functions = rt_val_dict(rt_dict_new());
    c->collations = rt_val_dict(rt_dict_new());
    c->authorizer = rt_val_none();
    c->progress_handler = rt_val_none();
    c->trace_callback = rt_val_none();
    c->active_aggs = rt_val_list(rt_list_new());
    c->stmts = NULL;
    c->blobs = NULL;
    c->initialized = 1;
    rt_gc_wb_range(&c->row_factory, 7 * sizeof(rt_val));
    if (autocommit == 0) {
        sq3_exec_simple(c, "BEGIN");
    }
}

static rt_val sq3_conn_init(rt_val *a, int64_t n)
{
    sq3_init_classes();
    rt_sqlite_conn *c = sq3_conn_self(a, n, "__init__");
    /* a[0]=self, a[1]=database, a[2]=timeout, a[3]=detect_types, a[4]=isolation_level,
       a[5]=check_same_thread, a[6]=factory, a[7]=cached_statements, a[8]=uri, a[9]=autocommit (kwonly) */
    rt_val database = a[1];
    double timeout = sq3_float_arg(a[2], "connect");
    int detect_types = (int)sq3_int_arg(a[3], "connect");
    rt_val isolation_level = a[4];
    int check_same_thread = rt_vtruthy(a[5]) ? 1 : 0;
    (void)sq3_int_arg(a[7], "connect"); /* cached_statements validated */
    int uri = rt_vtruthy(a[8]) ? 1 : 0;
    int autocommit = SQ3_ISDUM(a[9]) ? SQ3_LEGACY_TRANSACTION_CONTROL : sq3_parse_autocommit(a[9]);
    sq3_conn_open_impl(c, database, timeout, detect_types, isolation_level, check_same_thread, uri, autocommit);
    return rt_val_none();
}

static rt_val sq3_mod_connect(rt_val *a, int64_t n)
{
    (void)n;
    sq3_init_classes();
    /* a[0]=database, a[1]=timeout, a[2]=detect_types, a[3]=isolation_level,
       a[4]=check_same_thread, a[5]=factory, a[6]=cached_statements, a[7]=uri, a[8]=autocommit (kwonly) */
    rt_val factory = a[5];
    if (rt_val_is_none(factory) || (rt_val_is_class(factory) && rt_val_class_ptr(factory) == &sq3_conn_class)) {
        rt_sqlite_conn *c = (rt_sqlite_conn *)rt_obj_new(&sq3_conn_class, sizeof(rt_sqlite_conn));
        double timeout = sq3_float_arg(a[1], "connect");
        int detect_types = (int)sq3_int_arg(a[2], "connect");
        int check_same_thread = rt_vtruthy(a[4]) ? 1 : 0;
        (void)sq3_int_arg(a[6], "connect");
        int uri = rt_vtruthy(a[7]) ? 1 : 0;
        int autocommit = SQ3_ISDUM(a[8]) ? SQ3_LEGACY_TRANSACTION_CONTROL : sq3_parse_autocommit(a[8]);
        sq3_conn_open_impl(c, a[0], timeout, detect_types, a[3], check_same_thread, uri, autocommit);
        return rt_val_obj(&c->hdr);
    }
    /* Custom factory: forward arguments */
    static const char *const kns[8] = {
        "timeout", "detect_types", "isolation_level", "check_same_thread",
        "factory", "cached_statements", "uri", "autocommit"
    };
    rt_val kvs[8];
    kvs[0] = a[1];
    kvs[1] = a[2];
    kvs[2] = a[3];
    kvs[3] = a[4];
    kvs[4] = factory;
    kvs[5] = a[6];
    kvs[6] = a[7];
    kvs[7] = SQ3_ISDUM(a[8]) ? rt_val_int(SQ3_LEGACY_TRANSACTION_CONTROL) : a[8];
    return rt_call_kw(factory, &a[0], 1, kns, kvs, 8);
}

static void sq3_conn_close_impl(rt_sqlite_conn *c)
{
    if (!c->db) return;
    sq3_conn_finalize_all_stmts(c);
    sq3_conn_close_all_blobs(c);
    sqlite3_set_authorizer(c->db, NULL, NULL);
    sqlite3_progress_handler(c->db, 0, NULL, NULL);
    sqlite3_trace_v2(c->db, 0, NULL, NULL);
    sqlite3_close_v2(c->db);
    c->db = NULL;
}

static rt_val sq3_conn_del(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_obj(a[0])) return rt_val_none();
    rt_sqlite_conn *c = (rt_sqlite_conn *)rt_val_obj_ptr(a[0]);
    sq3_conn_close_impl(c);
    return rt_val_none();
}

static rt_val sq3_conn_close(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "close");
    if (n != 1) rt_fail_fmt("TypeError", "Connection.close() takes no arguments (%lld given)", (long long)(n - 1));
    if (!c->initialized) sq3_raise_msg(&sq3_exc_ProgrammingError, "Base Connection.__init__ not called.");
    sq3_conn_close_impl(c);
    return rt_val_none();
}

static rt_val sq3_conn_commit(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "commit");
    if (n != 1) rt_fail_fmt("TypeError", "Connection.commit() takes no arguments (%lld given)", (long long)(n - 1));
    sq3_conn_check_open(c);
    if (c->autocommit == 1) return rt_val_none();
    if (!sqlite3_get_autocommit(c->db)) {
        sq3_exec_simple(c, "COMMIT");
    }
    if (c->autocommit == 0) {
        sq3_exec_simple(c, "BEGIN");
    }
    return rt_val_none();
}

static rt_val sq3_conn_rollback(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "rollback");
    if (n != 1) rt_fail_fmt("TypeError", "Connection.rollback() takes no arguments (%lld given)", (long long)(n - 1));
    sq3_conn_check_open(c);
    if (c->autocommit == 1) return rt_val_none();
    if (!sqlite3_get_autocommit(c->db)) {
        sq3_exec_simple(c, "ROLLBACK");
    }
    if (c->autocommit == 0) {
        sq3_exec_simple(c, "BEGIN");
    }
    return rt_val_none();
}

static rt_val sq3_conn_interrupt(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "interrupt");
    if (n != 1) rt_fail_fmt("TypeError", "Connection.interrupt() takes no arguments (%lld given)", (long long)(n - 1));
    sq3_conn_check_open(c);
    sqlite3_interrupt(c->db);
    return rt_val_none();
}

static rt_val sq3_conn_enter(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "__enter__");
    sq3_conn_check_open(c);
    return a[0];
}

static rt_val sq3_conn_exit(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "__exit__");
    sq3_conn_check_open(c);
    if (n >= 4 && rt_val_is_none(a[1]) && rt_val_is_none(a[2]) && rt_val_is_none(a[3])) {
        rt_val fn = rt_val_getattr(a[0], rt_name_c("commit"));
        (void)rt_val_call(fn, NULL, 0);
    } else {
        rt_val fn = rt_val_getattr(a[0], rt_name_c("rollback"));
        (void)rt_val_call(fn, NULL, 0);
    }
    return rt_val_bool(false);
}

static rt_val sq3_conn_call(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "__call__");
    sq3_conn_check_open(c);
    if (n != 2) rt_fail_fmt("TypeError", "Connection.__call__() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    (void)sq3_str_cstr_no_nul(a[1], "sql", NULL);
    rt_sqlite_stmt *st = (rt_sqlite_stmt *)rt_obj_new(&sq3_stmt_class, sizeof(rt_sqlite_stmt));
    st->sql = a[1];
    rt_gc_wb_val(&st->sql, st->sql);
    return rt_val_obj(&st->hdr);
}

static rt_val sq3_conn_cursor(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "cursor");
    if (n > 2) rt_fail_fmt("TypeError", "cursor() takes at most 1 argument (%lld given)", (long long)(n - 1));
    sq3_conn_check_open(c);
    rt_val factory = (n >= 2 && !SQ3_ISDUM(a[1])) ? a[1] : rt_val_class(&sq3_cursor_class);
    rt_val cur = rt_val_call(factory, &a[0], 1);
    if (!rt_val_is_obj(cur) || !rt_class_is_subclass(rt_val_obj_ptr(cur)->cls, &sq3_cursor_class)) {
        rt_fail("TypeError", "factory must return a cursor, not a different object");
    }
    return cur;
}

static rt_val sq3_conn_execute(rt_val *a, int64_t n)
{
    (void)sq3_conn_self(a, n, "execute");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "execute() takes 1 or 2 arguments (%lld given)", (long long)(n - 1));
    rt_val cm = rt_val_getattr(a[0], rt_name_c("cursor"));
    rt_val cur = rt_val_call(cm, NULL, 0);
    rt_val em = rt_val_getattr(cur, rt_name_c("execute"));
    if (n >= 3 && !SQ3_ISDUM(a[2])) {
        rt_val eargs[2] = { a[1], a[2] };
        return rt_val_call(em, eargs, 2);
    }
    return rt_val_call(em, &a[1], 1);
}

static rt_val sq3_conn_executemany(rt_val *a, int64_t n)
{
    (void)sq3_conn_self(a, n, "executemany");
    if (n != 3) rt_fail_fmt("TypeError", "executemany() takes exactly 2 arguments (%lld given)", (long long)(n - 1));
    rt_val cm = rt_val_getattr(a[0], rt_name_c("cursor"));
    rt_val cur = rt_val_call(cm, NULL, 0);
    rt_val em = rt_val_getattr(cur, rt_name_c("executemany"));
    rt_val eargs[2] = { a[1], a[2] };
    return rt_val_call(em, eargs, 2);
}

static rt_val sq3_conn_executescript(rt_val *a, int64_t n)
{
    (void)sq3_conn_self(a, n, "executescript");
    if (n != 2) rt_fail_fmt("TypeError", "executescript() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    rt_val cm = rt_val_getattr(a[0], rt_name_c("cursor"));
    rt_val cur = rt_val_call(cm, NULL, 0);
    rt_val em = rt_val_getattr(cur, rt_name_c("executescript"));
    return rt_val_call(em, &a[1], 1);
}

static sq3_cb_box *sq3_cb_box_new(rt_val conn_val, rt_val callable)
{
    sq3_cb_box *box = (sq3_cb_box *)rt_obj_new(&sq3_cb_box_class, sizeof(sq3_cb_box));
    box->conn = conn_val;
    box->callable = callable;
    rt_gc_wb_val(&box->conn, box->conn);
    rt_gc_wb_val(&box->callable, box->callable);
    return box;
}

static rt_val sq3_conn_create_function(rt_val *a, int64_t n)
{
    (void)n;
    rt_sqlite_conn *c = sq3_conn_self(a, 1, "create_function");
    sq3_conn_check_open(c);
    /* a[0]=self, a[1]=name, a[2]=narg, a[3]=func, a[4]=deterministic (kwonly) */
    const char *name = sq3_str_cstr_no_nul(a[1], "name", NULL);
    int64_t narg = sq3_int_arg(a[2], "create_function");
    if (narg < -1 || narg > 127) rt_fail("ValueError", "number of arguments must be between -1 and 127");
    rt_val func = a[3];
    int det = (!SQ3_ISDUM(a[4]) && rt_vtruthy(a[4])) ? 1 : 0;
    int flags = SQLITE_UTF8;
    if (det) flags |= SQLITE_DETERMINISTIC;
    rt_val key_items[2] = { sq3_upper_str_n(name, (int64_t)strlen(name)), rt_val_int(narg) };
    rt_val key = rt_val_tuple(rt_tuple_from(2, key_items));
    if (rt_val_is_none(func)) {
        int rc = sqlite3_create_function_v2(c->db, name, (int)narg, flags, NULL, NULL, NULL, NULL, NULL);
        if (rc != SQLITE_OK) sq3_raise_rc(c->db, rc, NULL);
        rt_dict_set(rt_val_dict_ptr(c->functions), key, rt_val_none());
        return rt_val_none();
    }
    sq3_cb_box *box = sq3_cb_box_new(a[0], func);
    int rc = sqlite3_create_function_v2(c->db, name, (int)narg, flags, box, sq3_func_cb, NULL, NULL, NULL);
    if (rc != SQLITE_OK) sq3_raise_rc(c->db, rc, NULL);
    rt_dict_set(rt_val_dict_ptr(c->functions), key, rt_val_obj(&box->hdr));
    return rt_val_none();
}

static rt_val sq3_conn_create_aggregate(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "create_aggregate");
    if (n != 4) rt_fail_fmt("TypeError", "create_aggregate() takes exactly 3 arguments (%lld given)", (long long)(n - 1));
    sq3_conn_check_open(c);
    const char *name = sq3_str_cstr_no_nul(a[1], "name", NULL);
    int64_t narg = sq3_int_arg(a[2], "create_aggregate");
    if (narg < -1 || narg > 127) rt_fail("ValueError", "number of arguments must be between -1 and 127");
    rt_val cls = a[3];
    rt_val key_items[2] = { sq3_upper_str_n(name, (int64_t)strlen(name)), rt_val_int(narg) };
    rt_val key = rt_val_tuple(rt_tuple_from(2, key_items));
    if (rt_val_is_none(cls)) {
        int rc = sqlite3_create_function_v2(c->db, name, (int)narg, SQLITE_UTF8, NULL, NULL, NULL, NULL, NULL);
        if (rc != SQLITE_OK) sq3_raise_rc(c->db, rc, NULL);
        rt_dict_set(rt_val_dict_ptr(c->functions), key, rt_val_none());
        return rt_val_none();
    }
    sq3_cb_box *box = sq3_cb_box_new(a[0], cls);
    int rc = sqlite3_create_function_v2(c->db, name, (int)narg, SQLITE_UTF8, box, NULL, sq3_agg_step_cb, sq3_agg_final_cb, NULL);
    if (rc != SQLITE_OK) sq3_raise_rc(c->db, rc, NULL);
    rt_dict_set(rt_val_dict_ptr(c->functions), key, rt_val_obj(&box->hdr));
    return rt_val_none();
}

static rt_val sq3_conn_create_window_function(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "create_window_function");
    if (n != 4) rt_fail_fmt("TypeError", "create_window_function() takes exactly 3 arguments (%lld given)", (long long)(n - 1));
    sq3_conn_check_open(c);
    const char *name = sq3_str_cstr_no_nul(a[1], "name", NULL);
    int64_t narg = sq3_int_arg(a[2], "create_window_function");
    if (narg < -1 || narg > 127) rt_fail("ValueError", "number of arguments must be between -1 and 127");
    rt_val cls = a[3];
    rt_val key_items[2] = { sq3_upper_str_n(name, (int64_t)strlen(name)), rt_val_int(narg) };
    rt_val key = rt_val_tuple(rt_tuple_from(2, key_items));
    if (rt_val_is_none(cls)) {
        int rc = sqlite3_create_window_function(c->db, name, (int)narg, SQLITE_UTF8, NULL, NULL, NULL, NULL, NULL, NULL);
        if (rc != SQLITE_OK) sq3_raise_rc(c->db, rc, NULL);
        rt_dict_set(rt_val_dict_ptr(c->functions), key, rt_val_none());
        return rt_val_none();
    }
    sq3_cb_box *box = sq3_cb_box_new(a[0], cls);
    int rc = sqlite3_create_window_function(c->db, name, (int)narg, SQLITE_UTF8, box,
                                            sq3_agg_step_cb, sq3_agg_final_cb,
                                            sq3_win_value_cb, sq3_win_inverse_cb, NULL);
    if (rc != SQLITE_OK) sq3_raise_rc(c->db, rc, NULL);
    rt_dict_set(rt_val_dict_ptr(c->functions), key, rt_val_obj(&box->hdr));
    return rt_val_none();
}

static rt_val sq3_conn_create_collation(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "create_collation");
    if (n != 3) rt_fail_fmt("TypeError", "create_collation() takes exactly 2 arguments (%lld given)", (long long)(n - 1));
    sq3_conn_check_open(c);
    const char *name = sq3_str_cstr_no_nul(a[1], "name", NULL);
    rt_val cb = a[2];
    rt_val key = sq3_upper_str_n(name, (int64_t)strlen(name));
    if (rt_val_is_none(cb)) {
        int rc = sqlite3_create_collation_v2(c->db, name, SQLITE_UTF8, NULL, NULL, NULL);
        if (rc != SQLITE_OK) sq3_raise_rc(c->db, rc, NULL);
        rt_dict_set(rt_val_dict_ptr(c->collations), key, rt_val_none());
        return rt_val_none();
    }
    if (!sq3_callable(cb)) rt_fail("TypeError", "parameter must be callable");
    sq3_cb_box *box = sq3_cb_box_new(a[0], cb);
    int rc = sqlite3_create_collation_v2(c->db, name, SQLITE_UTF8, box, sq3_collation_cb, NULL);
    if (rc != SQLITE_OK) sq3_raise_rc(c->db, rc, NULL);
    rt_dict_set(rt_val_dict_ptr(c->collations), key, rt_val_obj(&box->hdr));
    return rt_val_none();
}

static rt_val sq3_conn_set_authorizer(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "set_authorizer");
    if (n != 2) rt_fail_fmt("TypeError", "set_authorizer() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    sq3_conn_check_open(c);
    rt_val cb = a[1];
    int rc;
    if (rt_val_is_none(cb)) {
        rc = sqlite3_set_authorizer(c->db, NULL, NULL);
        c->authorizer = rt_val_none();
    } else {
        c->authorizer = cb;
        rt_gc_wb_val(&c->authorizer, c->authorizer);
        rc = sqlite3_set_authorizer(c->db, sq3_authorizer_cb, c);
    }
    if (rc != SQLITE_OK) sq3_raise_rc(c->db, rc, NULL);
    return rt_val_none();
}

static rt_val sq3_conn_set_progress_handler(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "set_progress_handler");
    if (n != 3) rt_fail_fmt("TypeError", "set_progress_handler() takes exactly 2 arguments (%lld given)", (long long)(n - 1));
    sq3_conn_check_open(c);
    rt_val cb = a[1];
    int64_t nsteps = sq3_int_arg(a[2], "set_progress_handler");
    if (rt_val_is_none(cb) || nsteps <= 0) {
        sqlite3_progress_handler(c->db, 0, NULL, NULL);
        c->progress_handler = rt_val_none();
    } else {
        c->progress_handler = cb;
        rt_gc_wb_val(&c->progress_handler, c->progress_handler);
        sqlite3_progress_handler(c->db, (int)nsteps, sq3_progress_cb, c);
    }
    return rt_val_none();
}

static rt_val sq3_conn_set_trace_callback(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "set_trace_callback");
    if (n != 2) rt_fail_fmt("TypeError", "set_trace_callback() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    sq3_conn_check_open(c);
    rt_val cb = a[1];
    if (rt_val_is_none(cb)) {
        sqlite3_trace_v2(c->db, 0, NULL, NULL);
        c->trace_callback = rt_val_none();
    } else {
        c->trace_callback = cb;
        rt_gc_wb_val(&c->trace_callback, c->trace_callback);
        sqlite3_trace_v2(c->db, SQLITE_TRACE_STMT, sq3_trace_cb, c);
    }
    return rt_val_none();
}

static rt_val sq3_conn_getlimit(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "getlimit");
    if (n != 2) rt_fail_fmt("TypeError", "getlimit() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    sq3_conn_check_open(c);
    int cat = (int)sq3_int_arg(a[1], "getlimit");
    int val = sqlite3_limit(c->db, cat, -1);
    if (val < 0) sq3_raise_msg(&sq3_exc_ProgrammingError, "invalid limit category");
    return rt_val_int((int64_t)val);
}

static rt_val sq3_conn_setlimit(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "setlimit");
    if (n != 3) rt_fail_fmt("TypeError", "setlimit() takes exactly 2 arguments (%lld given)", (long long)(n - 1));
    sq3_conn_check_open(c);
    int cat = (int)sq3_int_arg(a[1], "setlimit");
    int lim = (int)sq3_int_arg(a[2], "setlimit");
    int prev = sqlite3_limit(c->db, cat, lim);
    if (prev < 0) sq3_raise_msg(&sq3_exc_ProgrammingError, "invalid limit category");
    return rt_val_int((int64_t)prev);
}

static rt_val sq3_conn_getconfig(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "getconfig");
    if (n != 2) rt_fail_fmt("TypeError", "getconfig() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    sq3_conn_check_open(c);
    int op = (int)sq3_int_arg(a[1], "getconfig");
    int cur = 0;
    int rc = sqlite3_db_config(c->db, op, -1, &cur);
    if (rc != SQLITE_OK) sq3_raise_rc(c->db, rc, NULL);
    return rt_val_bool(cur != 0);
}

static rt_val sq3_conn_setconfig(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "setconfig");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "setconfig() takes 1 or 2 arguments (%lld given)", (long long)(n - 1));
    sq3_conn_check_open(c);
    int op = (int)sq3_int_arg(a[1], "setconfig");
    int en = (n >= 3 && !SQ3_ISDUM(a[2])) ? (rt_vtruthy(a[2]) ? 1 : 0) : 1;
    int cur = 0;
    int rc = sqlite3_db_config(c->db, op, en, &cur);
    if (rc != SQLITE_OK) sq3_raise_rc(c->db, rc, NULL);
    return rt_val_none();
}

static rt_val sq3_conn_serialize(rt_val *a, int64_t n)
{
    (void)n;
    rt_sqlite_conn *c = sq3_conn_self(a, 1, "serialize");
    sq3_conn_check_open(c);
    const char *name = SQ3_ISDUM(a[1]) ? "main" : sq3_str_cstr_no_nul(a[1], "name", NULL);
    sqlite3_int64 sz = 0;
    unsigned char *buf = sqlite3_serialize(c->db, name, &sz, 0);
    if (!buf) {
        /* an empty in-memory db has no pages: retry asking for a copy */
        sz = 0;
        buf = sqlite3_serialize(c->db, name, &sz, SQLITE_SERIALIZE_NOCOPY);
    }
    if (!buf) sq3_raise_fmt(&sq3_exc_OperationalError, "unable to serialize '%s'", name);
    rt_val res = rt_bytes_from(buf, (int64_t)sz);
    sqlite3_free(buf);
    return res;
}

static rt_val sq3_conn_deserialize(rt_val *a, int64_t n)
{
    (void)n;
    rt_sqlite_conn *c = sq3_conn_self(a, 1, "deserialize");
    sq3_conn_check_open(c);
    const unsigned char *p = NULL;
    int64_t len = 0;
    if (!by_flat(a[1], &p, &len)) {
        rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(a[1]));
    }
    const char *name = SQ3_ISDUM(a[2]) ? "main" : sq3_str_cstr_no_nul(a[2], "name", NULL);
    unsigned char *buf = (unsigned char *)sqlite3_malloc64((sqlite3_uint64)(len > 0 ? len : 1));
    if (!buf) rt_fail("MemoryError", "out of memory");
    if (len > 0) memcpy(buf, p, (size_t)len);
    unsigned flags = SQLITE_DESERIALIZE_FREEONCLOSE | SQLITE_DESERIALIZE_RESIZEABLE;
    int rc = sqlite3_deserialize(c->db, name, buf, (sqlite3_int64)len, (sqlite3_int64)len, flags);
    if (rc != SQLITE_OK) sq3_raise_rc(c->db, rc, NULL);
    return rt_val_none();
}

static rt_val sq3_conn_backup(rt_val *a, int64_t n)
{
    (void)n;
    /* a[0]=self, a[1]=target, a[2]=pages (kwonly), a[3]=progress (kwonly), a[4]=name (kwonly), a[5]=sleep (kwonly) */
    rt_sqlite_conn *src = sq3_conn_self(a, 1, "backup");
    sq3_conn_check_open(src);
    if (!rt_val_is_obj(a[1]) || !rt_class_is_subclass(rt_val_obj_ptr(a[1])->cls, &sq3_conn_class)) {
        rt_fail_fmt("TypeError", "backup() argument 'target' must be sqlite3.Connection, not %s", tag_name(a[1]));
    }
    rt_sqlite_conn *dst = (rt_sqlite_conn *)rt_val_obj_ptr(a[1]);
    sq3_conn_check_open(dst);
    if (src == dst) rt_fail("ValueError", "target cannot be the same connection instance");

    int pages = SQ3_ISDUM(a[2]) ? -1 : (int)sq3_int_arg(a[2], "backup");
    rt_val progress = SQ3_ISDUM(a[3]) ? rt_val_none() : a[3];
    const char *name = SQ3_ISDUM(a[4]) ? "main" : sq3_str_cstr_no_nul(a[4], "name", NULL);
    double sleep_sec = SQ3_ISDUM(a[5]) ? 0.25 : sq3_float_arg(a[5], "backup");
    if (!rt_val_is_none(progress) && !sq3_callable(progress)) {
        rt_fail("TypeError", "progress argument must be a callable");
    }
    sqlite3_backup *bk = sqlite3_backup_init(dst->db, "main", src->db, name);
    if (!bk) sq3_raise_rc(dst->db, sqlite3_errcode(dst->db), NULL);
    int rc = SQLITE_OK;
    rt_try frame;
    rt_try_push(&frame);
    if (RT_SETJMP(frame.jb) == 0) {
        do {
            rc = sqlite3_backup_step(bk, pages);
            if (!rt_val_is_none(progress)) {
                rt_val pargs[3] = {
                    rt_val_int((int64_t)rc),
                    rt_val_int((int64_t)sqlite3_backup_remaining(bk)),
                    rt_val_int((int64_t)sqlite3_backup_pagecount(bk))
                };
                (void)rt_val_call(progress, pargs, 3);
            }
            if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) {
                sq3_sleep_sec(sleep_sec);
            }
        } while (rc == SQLITE_OK || rc == SQLITE_BUSY || rc == SQLITE_LOCKED);
        int frc = sqlite3_backup_finish(bk);
        bk = NULL;
        if (rc != SQLITE_DONE) sq3_raise_rc(dst->db, rc, NULL);
        if (frc != SQLITE_OK) sq3_raise_rc(dst->db, frc, NULL);
        rt_try_top = frame.prev;
        return rt_val_none();
    } else {
        rt_val exc = rt_try_caught(&frame);
        if (bk) sqlite3_backup_finish(bk);
        rt_raise_again(exc);
    }
}

static rt_val sq3_conn_blobopen(rt_val *a, int64_t n)
{
    (void)n;
    /* a[0]=self, a[1]=table, a[2]=column, a[3]=rowid, a[4]=readonly (kwonly), a[5]=name (kwonly) */
    rt_sqlite_conn *c = sq3_conn_self(a, 1, "blobopen");
    sq3_conn_check_open(c);
    const char *table = sq3_str_cstr_no_nul(a[1], "table", NULL);
    const char *col = sq3_str_cstr_no_nul(a[2], "column", NULL);
    int64_t rowid = sq3_int_arg(a[3], "blobopen");
    int readonly = (!SQ3_ISDUM(a[4]) && rt_vtruthy(a[4])) ? 1 : 0;
    const char *name = SQ3_ISDUM(a[5]) ? "main" : sq3_str_cstr_no_nul(a[5], "name", NULL);
    sqlite3_blob *bl = NULL;
    int rc = sqlite3_blob_open(c->db, name, table, col, (sqlite3_int64)rowid, readonly ? 0 : 1, &bl);
    if (rc != SQLITE_OK) {
        if (bl) sqlite3_blob_close(bl);
        sq3_raise_rc(c->db, rc, NULL);
    }
    rt_sqlite_blob *obj = (rt_sqlite_blob *)rt_obj_new(&sq3_blob_class, sizeof(rt_sqlite_blob));
    obj->conn = a[0];
    obj->blob_node = sq3_blob_node_new(c, bl);
    obj->offset = 0;
    obj->readonly = readonly;
    rt_gc_wb_val(&obj->conn, obj->conn);
    return rt_val_obj(&obj->hdr);
}

static rt_val sq3_conn_enable_load_extension(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "enable_load_extension");
    if (n != 2) rt_fail_fmt("TypeError", "enable_load_extension() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    sq3_conn_check_open(c);
    sq3_raise_msg(&sq3_exc_NotSupportedError, "extension loading is not supported");
}

static rt_val sq3_conn_iterdump(rt_val *a, int64_t n)
{
    (void)n;
    /* a[0]=self, a[1]=filter (kwonly) */
    rt_sqlite_conn *c = sq3_conn_self(a, 1, "iterdump");
    sq3_conn_check_open(c);
    rt_val filter = SQ3_ISDUM(a[1]) ? rt_val_none() : a[1];
    rt_val imp = rt_builtin_import_val();
    rt_val from_items[1] = { cstr_val("_iterdump") };
    rt_val imp_args[5] = {
        cstr_val("sqlite3.dump"),
        rt_val_none(),
        rt_val_none(),
        rt_val_tuple(rt_tuple_from(1, from_items)),
        rt_val_int(0)
    };
    rt_val dump_mod = rt_val_call(imp, imp_args, 5);
    rt_val fn = rt_val_getattr(dump_mod, rt_name_c("_iterdump"));
    static const char *const kns[1] = { "filter" };
    return rt_call_kw(fn, &a[0], 1, kns, &filter, 1);
}

static rt_val sq3_conn_repr(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "__repr__");
    char buf[96];
    snprintf(buf, sizeof buf, "<sqlite3.Connection object at %p>", (void *)c);
    return sys_cstr(buf);
}

/* Connection Properties */
static rt_val sq3_conn_get_in_tx(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "in_transaction");
    if (!c->db) return rt_val_bool(false);
    return rt_val_bool(sqlite3_get_autocommit(c->db) == 0);
}

static rt_val sq3_conn_get_total_changes(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "total_changes");
    sq3_conn_check_open(c);
    return rt_val_int((int64_t)sqlite3_total_changes(c->db));
}

static rt_val sq3_conn_get_iso(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "isolation_level");
    sq3_conn_check_open(c);
    return sq3_isolation_val(c->isolation_kind);
}

static rt_val sq3_conn_set_iso(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "isolation_level");
    sq3_conn_check_open(c);
    int kind = sq3_parse_isolation_level(a[1]);
    if (kind == SQ3_ISO_NONE && c->autocommit == SQ3_LEGACY_TRANSACTION_CONTROL && !sqlite3_get_autocommit(c->db)) {
        sq3_exec_simple(c, "COMMIT");
    }
    c->isolation_kind = kind;
    return rt_val_none();
}

static rt_val sq3_conn_get_autocommit(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "autocommit");
    sq3_conn_check_open(c);
    if (c->autocommit == SQ3_LEGACY_TRANSACTION_CONTROL) return rt_val_int(SQ3_LEGACY_TRANSACTION_CONTROL);
    return rt_val_bool(c->autocommit != 0);
}

static rt_val sq3_conn_set_autocommit(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "autocommit");
    sq3_conn_check_open(c);
    int nv = sq3_parse_autocommit(a[1]);
    if (nv == 1 && !sqlite3_get_autocommit(c->db)) {
        sq3_exec_simple(c, "COMMIT");
    } else if (nv == 0 && sqlite3_get_autocommit(c->db)) {
        sq3_exec_simple(c, "BEGIN");
    }
    c->autocommit = nv;
    return rt_val_none();
}

static rt_val sq3_conn_get_row_factory(rt_val *a, int64_t n)
{
    return sq3_conn_self(a, n, "row_factory")->row_factory;
}

static rt_val sq3_conn_set_row_factory(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "row_factory");
    c->row_factory = a[1];
    rt_gc_wb_val(&c->row_factory, c->row_factory);
    return rt_val_none();
}

static rt_val sq3_conn_get_text_factory(rt_val *a, int64_t n)
{
    return sq3_conn_self(a, n, "text_factory")->text_factory;
}

static rt_val sq3_conn_set_text_factory(rt_val *a, int64_t n)
{
    rt_sqlite_conn *c = sq3_conn_self(a, n, "text_factory");
    c->text_factory = a[1];
    rt_gc_wb_val(&c->text_factory, c->text_factory);
    return rt_val_none();
}

/* ---------- Statement repr ---------- */
static rt_val sq3_stmt_repr(rt_val *a, int64_t n)
{
    (void)n;
    char buf[96];
    snprintf(buf, sizeof buf, "<sqlite3.Statement object at %p>", (void *)rt_val_obj_ptr(a[0]));
    return sys_cstr(buf);
}

/* ---------- Function & Method Descriptors ---------- */
static const char *const sq3_connect_pnames[] = {
    "database", "timeout", "detect_types", "isolation_level",
    "check_same_thread", "factory", "cached_statements", "uri", "autocommit"
};
static const uint8_t sq3_connect_kwdef[1] = { 1 };
static const rt_sig sq3_connect_sig = { .nposonly = 0, .nkwonly = 1, .kwhasdef = sq3_connect_kwdef };
static rt_func sq3f_mod_connect = {
    .fn = sq3_mod_connect, .name = "connect", .nparams = 9, .ndefaults = 8,
    .defaults = sq3_roots.connect_defaults, .pnames = sq3_connect_pnames,
    .has_env = RT_FUNC_NOBIND, .sig = &sq3_connect_sig
};

static const char *const sq3_conn_init_pnames[] = {
    "self", "database", "timeout", "detect_types", "isolation_level",
    "check_same_thread", "factory", "cached_statements", "uri", "autocommit"
};
static const rt_sig sq3_conn_init_sig = { .nposonly = 1, .nkwonly = 1, .kwhasdef = sq3_connect_kwdef };
static rt_func sq3f_conn_init = {
    .fn = sq3_conn_init, .name = "Connection.__init__", .nparams = 10, .ndefaults = 8,
    .defaults = sq3_roots.connect_defaults, .pnames = sq3_conn_init_pnames, .sig = &sq3_conn_init_sig
};

static const char *const sq3_cf_pnames[] = { "self", "name", "narg", "func", "deterministic" };
static const uint8_t sq3_kw1_def[1] = { 1 };
static const rt_sig sq3_cf_sig = { .nposonly = 4, .nkwonly = 1, .kwhasdef = sq3_kw1_def };
static rt_func sq3f_conn_create_function = {
    .fn = sq3_conn_create_function, .name = "Connection.create_function", .nparams = 5,
    .ndefaults = 1, .defaults = sq3_roots.kw_defaults,
    .pnames = sq3_cf_pnames, .sig = &sq3_cf_sig
};

static const char *const sq3_ser_pnames[] = { "self", "name" };
static const rt_sig sq3_ser_sig = { .nposonly = 1, .nkwonly = 1, .kwhasdef = sq3_kw1_def };
static rt_func sq3f_conn_serialize = {
    .fn = sq3_conn_serialize, .name = "Connection.serialize", .nparams = 2,
    .ndefaults = 1, .defaults = sq3_roots.kw_defaults,
    .pnames = sq3_ser_pnames, .sig = &sq3_ser_sig
};

static const char *const sq3_deser_pnames[] = { "self", "data", "name" };
static const rt_sig sq3_deser_sig = { .nposonly = 2, .nkwonly = 1, .kwhasdef = sq3_kw1_def };
static rt_func sq3f_conn_deserialize = {
    .fn = sq3_conn_deserialize, .name = "Connection.deserialize", .nparams = 3,
    .ndefaults = 1, .defaults = sq3_roots.kw_defaults,
    .pnames = sq3_deser_pnames, .sig = &sq3_deser_sig
};

static const char *const sq3_backup_pnames[] = { "self", "target", "pages", "progress", "name", "sleep" };
static const uint8_t sq3_kw4_def[4] = { 1, 1, 1, 1 };
static const rt_sig sq3_backup_sig = { .nposonly = 2, .nkwonly = 4, .kwhasdef = sq3_kw4_def };
static rt_func sq3f_conn_backup = {
    .fn = sq3_conn_backup, .name = "Connection.backup", .nparams = 6,
    .ndefaults = 4, .defaults = sq3_roots.kw_defaults,
    .pnames = sq3_backup_pnames, .sig = &sq3_backup_sig
};

static const char *const sq3_blobopen_pnames[] = { "self", "table", "column", "rowid", "readonly", "name" };
static const uint8_t sq3_kw2_def[2] = { 1, 1 };
static const rt_sig sq3_blobopen_sig = { .nposonly = 4, .nkwonly = 2, .kwhasdef = sq3_kw2_def };
static rt_func sq3f_conn_blobopen = {
    .fn = sq3_conn_blobopen, .name = "Connection.blobopen", .nparams = 6,
    .ndefaults = 2, .defaults = sq3_roots.kw_defaults,
    .pnames = sq3_blobopen_pnames, .sig = &sq3_blobopen_sig
};

static const char *const sq3_iterdump_pnames[] = { "self", "filter" };
static const rt_sig sq3_iterdump_sig = { .nposonly = 1, .nkwonly = 1, .kwhasdef = sq3_kw1_def };
static rt_func sq3f_conn_iterdump = {
    .fn = sq3_conn_iterdump, .name = "Connection.iterdump", .nparams = 2,
    .ndefaults = 1, .defaults = sq3_roots.kw_defaults,
    .pnames = sq3_iterdump_pnames, .sig = &sq3_iterdump_sig
};

static const char *const sq3_cursor_pnames[] = { "self", "factory" };
static const rt_sig sq3_pos1_sig = { .nposonly = 1 };
static rt_func sq3f_conn_cursor = {
    .fn = sq3_conn_cursor, .name = "Connection.cursor", .nparams = 2, .ndefaults = 1,
    .defaults = sq3_roots.conn_cursor_defaults, .pnames = sq3_cursor_pnames, .sig = &sq3_pos1_sig
};

static const char *const sq3_setconfig_pnames[] = { "self", "op", "enable" };
static const rt_sig sq3_pos3_sig = { .nposonly = 3 };
static rt_func sq3f_conn_setconfig = {
    .fn = sq3_conn_setconfig, .name = "Connection.setconfig", .nparams = 3, .ndefaults = 1,
    .defaults = sq3_roots.conn_setconfig_defaults, .pnames = sq3_setconfig_pnames, .sig = &sq3_pos3_sig
};

static const char *const sq3_fetchmany_pnames[] = { "self", "size" };
static rt_func sq3f_cur_fetchmany = {
    .fn = sq3_cursor_fetchmany, .name = "Cursor.fetchmany", .nparams = 2, .ndefaults = 1,
    .defaults = sq3_roots.cur_fetchmany_defaults, .pnames = sq3_fetchmany_pnames, .sig = &sq3_pos1_sig
};

static const char *const sq3_exec_pnames[] = { "self", "sql", "parameters" };
static rt_func sq3f_cur_execute = {
    .fn = sq3_cursor_execute, .name = "Cursor.execute", .nparams = 3, .ndefaults = 1,
    .defaults = sq3_roots.cur_exec_defaults, .pnames = sq3_exec_pnames, .sig = &sq3_pos3_sig
};
static rt_func sq3f_conn_execute = {
    .fn = sq3_conn_execute, .name = "Connection.execute", .nparams = 3, .ndefaults = 1,
    .defaults = sq3_roots.cur_exec_defaults, .pnames = sq3_exec_pnames, .sig = &sq3_pos3_sig
};

static const char *const sq3_setout_pnames[] = { "self", "size", "column" };
static rt_func sq3f_cur_setoutputsize = {
    .fn = sq3_cursor_setoutputsize, .name = "Cursor.setoutputsize", .nparams = 3, .ndefaults = 1,
    .defaults = sq3_roots.cur_setout_defaults, .pnames = sq3_setout_pnames, .sig = &sq3_pos3_sig
};

static const char *const sq3_blob_read_pnames[] = { "self", "length" };
static const rt_sig sq3_pos2_sig = { .nposonly = 2 };
static rt_func sq3f_blob_read = {
    .fn = sq3_blob_read, .name = "Blob.read", .nparams = 2, .ndefaults = 1,
    .defaults = sq3_roots.blob_read_defaults, .pnames = sq3_blob_read_pnames, .sig = &sq3_pos2_sig
};

static const char *const sq3_blob_seek_pnames[] = { "self", "offset", "origin" };
static rt_func sq3f_blob_seek = {
    .fn = sq3_blob_seek, .name = "Blob.seek", .nparams = 3, .ndefaults = 1,
    .defaults = sq3_roots.blob_seek_defaults, .pnames = sq3_blob_seek_pnames, .sig = &sq3_pos3_sig
};

static const char *const sq3_adapt_pnames[] = { "obj", "proto", "alt" };
static rt_func sq3f_mod_adapt = {
    .fn = sq3_mod_adapt, .name = "adapt", .nparams = 3, .ndefaults = 2,
    .defaults = sq3_roots.adapt_defaults, .pnames = sq3_adapt_pnames,
    .has_env = RT_FUNC_NOBIND, .sig = &sq3_pos3_sig
};

SYS_FUNC(sq3f_mod_complete, sq3_mod_complete_statement, "complete_statement");
SYS_FUNC(sq3f_mod_tracebacks, sq3_mod_enable_callback_tracebacks, "enable_callback_tracebacks");
SYS_FUNC(sq3f_mod_reg_adapter, sq3_mod_register_adapter, "register_adapter");
SYS_FUNC(sq3f_mod_reg_converter, sq3_mod_register_converter, "register_converter");

/* Connection methods & properties */
SYS_FUNC(sq3f_conn_del, sq3_conn_del, "Connection.__del__");
SYS_FUNC(sq3f_conn_close, sq3_conn_close, "Connection.close");
SYS_FUNC(sq3f_conn_commit, sq3_conn_commit, "Connection.commit");
SYS_FUNC(sq3f_conn_rollback, sq3_conn_rollback, "Connection.rollback");
SYS_FUNC(sq3f_conn_interrupt, sq3_conn_interrupt, "Connection.interrupt");
SYS_FUNC(sq3f_conn_enter, sq3_conn_enter, "Connection.__enter__");
SYS_FUNC(sq3f_conn_exit, sq3_conn_exit, "Connection.__exit__");
SYS_FUNC(sq3f_conn_call, sq3_conn_call, "Connection.__call__");
SYS_FUNC(sq3f_conn_executemany, sq3_conn_executemany, "Connection.executemany");
SYS_FUNC(sq3f_conn_executescript, sq3_conn_executescript, "Connection.executescript");
SYS_FUNC(sq3f_conn_create_aggregate, sq3_conn_create_aggregate, "Connection.create_aggregate");
SYS_FUNC(sq3f_conn_create_window, sq3_conn_create_window_function, "Connection.create_window_function");
SYS_FUNC(sq3f_conn_create_collation, sq3_conn_create_collation, "Connection.create_collation");
SYS_FUNC(sq3f_conn_set_authorizer, sq3_conn_set_authorizer, "Connection.set_authorizer");
SYS_FUNC(sq3f_conn_set_progress, sq3_conn_set_progress_handler, "Connection.set_progress_handler");
SYS_FUNC(sq3f_conn_set_trace, sq3_conn_set_trace_callback, "Connection.set_trace_callback");
SYS_FUNC(sq3f_conn_getlimit, sq3_conn_getlimit, "Connection.getlimit");
SYS_FUNC(sq3f_conn_setlimit, sq3_conn_setlimit, "Connection.setlimit");
SYS_FUNC(sq3f_conn_getconfig, sq3_conn_getconfig, "Connection.getconfig");
SYS_FUNC(sq3f_conn_enable_load_ext, sq3_conn_enable_load_extension, "Connection.enable_load_extension");
SYS_FUNC(sq3f_conn_repr, sq3_conn_repr, "Connection.__repr__");
SYS_FUNC(sq3f_conn_get_in_tx, sq3_conn_get_in_tx, "Connection.in_transaction");
SYS_FUNC(sq3f_conn_get_total_changes, sq3_conn_get_total_changes, "Connection.total_changes");
SYS_FUNC(sq3f_conn_get_iso, sq3_conn_get_iso, "Connection.isolation_level");
SYS_FUNC(sq3f_conn_set_iso, sq3_conn_set_iso, "Connection.isolation_level");
SYS_FUNC(sq3f_conn_get_ac, sq3_conn_get_autocommit, "Connection.autocommit");
SYS_FUNC(sq3f_conn_set_ac, sq3_conn_set_autocommit, "Connection.autocommit");
SYS_FUNC(sq3f_conn_get_rf, sq3_conn_get_row_factory, "Connection.row_factory");
SYS_FUNC(sq3f_conn_set_rf, sq3_conn_set_row_factory, "Connection.row_factory");
SYS_FUNC(sq3f_conn_get_tf, sq3_conn_get_text_factory, "Connection.text_factory");
SYS_FUNC(sq3f_conn_set_tf, sq3_conn_set_text_factory, "Connection.text_factory");

static rt_slot sq3_conn_slots[] = {
    IOS("__init__", sq3f_conn_init),
    IOS("__del__", sq3f_conn_del),
    IOS("__enter__", sq3f_conn_enter),
    IOS("__exit__", sq3f_conn_exit),
    IOS("__call__", sq3f_conn_call),
    IOS("__repr__", sq3f_conn_repr),
    IOS("close", sq3f_conn_close),
    IOS("commit", sq3f_conn_commit),
    IOS("rollback", sq3f_conn_rollback),
    IOS("interrupt", sq3f_conn_interrupt),
    IOS("cursor", sq3f_conn_cursor),
    IOS("execute", sq3f_conn_execute),
    IOS("executemany", sq3f_conn_executemany),
    IOS("executescript", sq3f_conn_executescript),
    IOS("create_function", sq3f_conn_create_function),
    IOS("create_aggregate", sq3f_conn_create_aggregate),
    IOS("create_window_function", sq3f_conn_create_window),
    IOS("create_collation", sq3f_conn_create_collation),
    IOS("set_authorizer", sq3f_conn_set_authorizer),
    IOS("set_progress_handler", sq3f_conn_set_progress),
    IOS("set_trace_callback", sq3f_conn_set_trace),
    IOS("getlimit", sq3f_conn_getlimit),
    IOS("setlimit", sq3f_conn_setlimit),
    IOS("getconfig", sq3f_conn_getconfig),
    IOS("setconfig", sq3f_conn_setconfig),
    IOS("serialize", sq3f_conn_serialize),
    IOS("deserialize", sq3f_conn_deserialize),
    IOS("backup", sq3f_conn_backup),
    IOS("blobopen", sq3f_conn_blobopen),
    IOS("enable_load_extension", sq3f_conn_enable_load_ext),
    IOS("iterdump", sq3f_conn_iterdump),
};

/* Cursor methods & properties */
SYS_FUNC(sq3f_cur_init, sq3_cursor_init, "Cursor.__init__");
SYS_FUNC(sq3f_cur_del, sq3_cursor_del, "Cursor.__del__");
SYS_FUNC(sq3f_cur_close, sq3_cursor_close, "Cursor.close");
SYS_FUNC(sq3f_cur_executemany, sq3_cursor_executemany, "Cursor.executemany");
SYS_FUNC(sq3f_cur_executescript, sq3_cursor_executescript, "Cursor.executescript");
SYS_FUNC(sq3f_cur_fetchone, sq3_cursor_fetchone, "Cursor.fetchone");
SYS_FUNC(sq3f_cur_fetchall, sq3_cursor_fetchall, "Cursor.fetchall");
SYS_FUNC(sq3f_cur_iter, sq3_cursor_iter, "Cursor.__iter__");
SYS_FUNC(sq3f_cur_next, sq3_cursor_next, "Cursor.__next__");
SYS_FUNC(sq3f_cur_setinputsizes, sq3_cursor_setinputsizes, "Cursor.setinputsizes");
SYS_FUNC(sq3f_cur_repr, sq3_cursor_repr, "Cursor.__repr__");
SYS_FUNC(sq3f_cur_get_conn, sq3_cur_get_conn, "Cursor.connection");
SYS_FUNC(sq3f_cur_get_desc, sq3_cur_get_desc, "Cursor.description");
SYS_FUNC(sq3f_cur_get_rowcount, sq3_cur_get_rowcount, "Cursor.rowcount");
SYS_FUNC(sq3f_cur_get_lastrowid, sq3_cur_get_lastrowid, "Cursor.lastrowid");
SYS_FUNC(sq3f_cur_get_arraysize, sq3_cur_get_arraysize, "Cursor.arraysize");
SYS_FUNC(sq3f_cur_set_arraysize, sq3_cur_set_arraysize, "Cursor.arraysize");
SYS_FUNC(sq3f_cur_get_rf, sq3_cur_get_row_factory, "Cursor.row_factory");
SYS_FUNC(sq3f_cur_set_rf, sq3_cur_set_row_factory, "Cursor.row_factory");

static rt_slot sq3_cursor_slots[] = {
    IOS("__init__", sq3f_cur_init),
    IOS("__del__", sq3f_cur_del),
    IOS("__iter__", sq3f_cur_iter),
    IOS("__next__", sq3f_cur_next),
    IOS("__repr__", sq3f_cur_repr),
    IOS("close", sq3f_cur_close),
    IOS("execute", sq3f_cur_execute),
    IOS("executemany", sq3f_cur_executemany),
    IOS("executescript", sq3f_cur_executescript),
    IOS("fetchone", sq3f_cur_fetchone),
    IOS("fetchmany", sq3f_cur_fetchmany),
    IOS("fetchall", sq3f_cur_fetchall),
    IOS("setinputsizes", sq3f_cur_setinputsizes),
    IOS("setoutputsize", sq3f_cur_setoutputsize),
};

/* Row methods */
SYS_FUNC(sq3f_row_init, sq3_row_init, "Row.__init__");
SYS_FUNC(sq3f_row_len, sq3_row_len, "Row.__len__");
SYS_FUNC(sq3f_row_iter, sq3_row_iter, "Row.__iter__");
SYS_FUNC(sq3f_row_keys, sq3_row_keys, "Row.keys");
SYS_FUNC(sq3f_row_getitem, sq3_row_getitem, "Row.__getitem__");
SYS_FUNC(sq3f_row_eq, sq3_row_eq, "Row.__eq__");
SYS_FUNC(sq3f_row_ne, sq3_row_ne, "Row.__ne__");
SYS_FUNC(sq3f_row_hash, sq3_row_hash, "Row.__hash__");
SYS_FUNC(sq3f_row_repr, sq3_row_repr, "Row.__repr__");

static rt_slot sq3_row_slots[] = {
    IOS("__init__", sq3f_row_init),
    IOS("__len__", sq3f_row_len),
    IOS("__iter__", sq3f_row_iter),
    IOS("__getitem__", sq3f_row_getitem),
    IOS("__eq__", sq3f_row_eq),
    IOS("__ne__", sq3f_row_ne),
    IOS("__hash__", sq3f_row_hash),
    IOS("__repr__", sq3f_row_repr),
    IOS("keys", sq3f_row_keys),
};

/* Blob methods */
SYS_FUNC(sq3f_blob_del, sq3_blob_del, "Blob.__del__");
SYS_FUNC(sq3f_blob_close, sq3_blob_close, "Blob.close");
SYS_FUNC(sq3f_blob_enter, sq3_blob_enter, "Blob.__enter__");
SYS_FUNC(sq3f_blob_exit, sq3_blob_exit, "Blob.__exit__");
SYS_FUNC(sq3f_blob_len, sq3_blob_len, "Blob.__len__");
SYS_FUNC(sq3f_blob_write, sq3_blob_write, "Blob.write");
SYS_FUNC(sq3f_blob_tell, sq3_blob_tell, "Blob.tell");
SYS_FUNC(sq3f_blob_getitem, sq3_blob_getitem, "Blob.__getitem__");
SYS_FUNC(sq3f_blob_setitem, sq3_blob_setitem, "Blob.__setitem__");
SYS_FUNC(sq3f_blob_repr, sq3_blob_repr, "Blob.__repr__");

static rt_slot sq3_blob_slots[] = {
    IOS("__del__", sq3f_blob_del),
    IOS("__enter__", sq3f_blob_enter),
    IOS("__exit__", sq3f_blob_exit),
    IOS("__len__", sq3f_blob_len),
    IOS("__getitem__", sq3f_blob_getitem),
    IOS("__setitem__", sq3f_blob_setitem),
    IOS("__repr__", sq3f_blob_repr),
    IOS("close", sq3f_blob_close),
    IOS("read", sq3f_blob_read),
    IOS("write", sq3f_blob_write),
    IOS("seek", sq3f_blob_seek),
    IOS("tell", sq3f_blob_tell),
};

SYS_FUNC(sq3f_stmt_repr, sq3_stmt_repr, "Statement.__repr__");
static rt_slot sq3_stmt_slots[] = {
    IOS("__repr__", sq3f_stmt_repr),
};

static rt_class sq3_conn_class = {
    .name = "Connection",
    .slots = sq3_conn_slots,
    .nslots = (int32_t)(sizeof(sq3_conn_slots) / sizeof(sq3_conn_slots[0])),
    .size = sizeof(rt_sqlite_conn),
};

static rt_class sq3_cursor_class = {
    .name = "Cursor",
    .slots = sq3_cursor_slots,
    .nslots = (int32_t)(sizeof(sq3_cursor_slots) / sizeof(sq3_cursor_slots[0])),
    .size = sizeof(rt_sqlite_cursor),
};

static rt_class sq3_row_class = {
    .name = "Row",
    .slots = sq3_row_slots,
    .nslots = (int32_t)(sizeof(sq3_row_slots) / sizeof(sq3_row_slots[0])),
    .size = sizeof(rt_sqlite_row),
};

static rt_class sq3_blob_class = {
    .name = "Blob",
    .slots = sq3_blob_slots,
    .nslots = (int32_t)(sizeof(sq3_blob_slots) / sizeof(sq3_blob_slots[0])),
    .size = sizeof(rt_sqlite_blob),
};

static rt_class sq3_prep_proto_class = {
    .name = "PrepareProtocol",
    .size = sizeof(rt_obj),
};

static rt_class sq3_stmt_class = {
    .name = "Statement",
    .slots = sq3_stmt_slots,
    .nslots = 1,
    .size = sizeof(rt_sqlite_stmt),
};

static rt_class sq3_cb_box_class = {
    .name = "_CallbackBox",
    .size = sizeof(sq3_cb_box),
};

static void sq3_set_rw_prop(rt_class *cls, const char *name, rt_func *getter, rt_func *setter)
{
    rt_val p = rt_property_new(sys_func_val(getter), sys_func_val(setter), rt_val_none(), rt_val_none());
    ntab_put((ntab **)&cls->extra, rt_name_c(name), p);
    rt_mro_cache_invalidate();
}

static void sq3_init_classes(void)
{
    if (sq3_classes_ready) return;
    sq3_classes_ready = 1;
    rt_cls_enable();
    rt_gc_add_root(&sq3_roots, sizeof sq3_roots);
    sq3_roots.adapters = rt_val_dict(rt_dict_new());
    sq3_roots.converters = rt_val_dict(rt_dict_new());
    sq3_roots.dummy_sentinel = rt_val_dummy();

    sq3_roots.connect_defaults[0] = rt_val_float(5.0);
    sq3_roots.connect_defaults[1] = rt_val_int(0);
    sq3_roots.connect_defaults[2] = cstr_val("");
    sq3_roots.connect_defaults[3] = rt_val_bool(true);
    sq3_roots.connect_defaults[4] = rt_val_class(&sq3_conn_class);
    sq3_roots.connect_defaults[5] = rt_val_int(128);
    sq3_roots.connect_defaults[6] = rt_val_bool(false);
    sq3_roots.connect_defaults[7] = rt_val_dummy();
    for (int i = 0; i < 4; i++) sq3_roots.kw_defaults[i] = rt_val_dummy();

    sq3_roots.cur_exec_defaults[0] = rt_val_dummy();
    sq3_roots.cur_fetchmany_defaults[0] = rt_val_dummy();
    sq3_roots.cur_setout_defaults[0] = rt_val_none();
    sq3_roots.conn_cursor_defaults[0] = rt_val_dummy();
    sq3_roots.conn_setconfig_defaults[0] = rt_val_bool(true);
    sq3_roots.blob_read_defaults[0] = rt_val_int(-1);
    sq3_roots.blob_seek_defaults[0] = rt_val_int(0);
    sq3_roots.adapt_defaults[0] = rt_val_dummy();
    sq3_roots.adapt_defaults[1] = rt_val_dummy();

    rt_class_init(&sq3_exc_Error);
    rt_class_init(&sq3_exc_Warning);
    rt_class_init(&sq3_exc_InterfaceError);
    rt_class_init(&sq3_exc_DatabaseError);
    rt_class_init(&sq3_exc_DataError);
    rt_class_init(&sq3_exc_OperationalError);
    rt_class_init(&sq3_exc_IntegrityError);
    rt_class_init(&sq3_exc_InternalError);
    rt_class_init(&sq3_exc_ProgrammingError);
    rt_class_init(&sq3_exc_NotSupportedError);
    rt_class_init(&sq3_conn_class);
    rt_class_init(&sq3_cursor_class);
    rt_class_init(&sq3_row_class);
    rt_class_init(&sq3_blob_class);
    rt_class_init(&sq3_prep_proto_class);
    rt_class_init(&sq3_stmt_class);
    rt_class_init(&sq3_cb_box_class);

    /* Set __module__ = "sqlite3" on public types */
    rt_val mod_s = cstr_val("sqlite3");
    rt_class *pub_classes[] = {
        &sq3_exc_Error, &sq3_exc_Warning, &sq3_exc_InterfaceError, &sq3_exc_DatabaseError,
        &sq3_exc_DataError, &sq3_exc_OperationalError, &sq3_exc_IntegrityError,
        &sq3_exc_InternalError, &sq3_exc_ProgrammingError, &sq3_exc_NotSupportedError,
        &sq3_conn_class, &sq3_cursor_class, &sq3_row_class, &sq3_blob_class, &sq3_prep_proto_class
    };
    for (size_t i = 0; i < sizeof(pub_classes) / sizeof(pub_classes[0]); i++) {
        ntab_put((ntab **)&pub_classes[i]->extra, rt_wk(RT_WK_MODULE), mod_s);
    }

    /* Connection properties */
    io_set_prop(&sq3_conn_class, "in_transaction", &sq3f_conn_get_in_tx);
    io_set_prop(&sq3_conn_class, "total_changes", &sq3f_conn_get_total_changes);
    sq3_set_rw_prop(&sq3_conn_class, "isolation_level", &sq3f_conn_get_iso, &sq3f_conn_set_iso);
    sq3_set_rw_prop(&sq3_conn_class, "autocommit", &sq3f_conn_get_ac, &sq3f_conn_set_ac);
    sq3_set_rw_prop(&sq3_conn_class, "row_factory", &sq3f_conn_get_rf, &sq3f_conn_set_rf);
    sq3_set_rw_prop(&sq3_conn_class, "text_factory", &sq3f_conn_get_tf, &sq3f_conn_set_tf);

    /* Exception classes accessible as attributes on Connection */
    ntab_put((ntab **)&sq3_conn_class.extra, rt_name_c("Error"), rt_val_class(&sq3_exc_Error));
    ntab_put((ntab **)&sq3_conn_class.extra, rt_name_c("Warning"), rt_val_class(&sq3_exc_Warning));
    ntab_put((ntab **)&sq3_conn_class.extra, rt_name_c("InterfaceError"), rt_val_class(&sq3_exc_InterfaceError));
    ntab_put((ntab **)&sq3_conn_class.extra, rt_name_c("DatabaseError"), rt_val_class(&sq3_exc_DatabaseError));
    ntab_put((ntab **)&sq3_conn_class.extra, rt_name_c("DataError"), rt_val_class(&sq3_exc_DataError));
    ntab_put((ntab **)&sq3_conn_class.extra, rt_name_c("OperationalError"), rt_val_class(&sq3_exc_OperationalError));
    ntab_put((ntab **)&sq3_conn_class.extra, rt_name_c("IntegrityError"), rt_val_class(&sq3_exc_IntegrityError));
    ntab_put((ntab **)&sq3_conn_class.extra, rt_name_c("InternalError"), rt_val_class(&sq3_exc_InternalError));
    ntab_put((ntab **)&sq3_conn_class.extra, rt_name_c("ProgrammingError"), rt_val_class(&sq3_exc_ProgrammingError));
    ntab_put((ntab **)&sq3_conn_class.extra, rt_name_c("NotSupportedError"), rt_val_class(&sq3_exc_NotSupportedError));

    /* Cursor properties */
    io_set_prop(&sq3_cursor_class, "connection", &sq3f_cur_get_conn);
    io_set_prop(&sq3_cursor_class, "description", &sq3f_cur_get_desc);
    io_set_prop(&sq3_cursor_class, "rowcount", &sq3f_cur_get_rowcount);
    io_set_prop(&sq3_cursor_class, "lastrowid", &sq3f_cur_get_lastrowid);
    sq3_set_rw_prop(&sq3_cursor_class, "arraysize", &sq3f_cur_get_arraysize, &sq3f_cur_set_arraysize);
    sq3_set_rw_prop(&sq3_cursor_class, "row_factory", &sq3f_cur_get_rf, &sq3f_cur_set_rf);
}

#define SQ3_ADD_I(m, c) nm_set((m), #c, rt_val_int((int64_t)(c)))

static rt_val sq3_build_version_info(const char *ver)
{
    rt_list *parts = rt_list_new();
    const char *p = ver;
    while (*p) {
        int64_t v = 0;
        int any = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10 + (*p - '0');
            any = 1;
            p++;
        }
        if (any) rt_list_append(parts, rt_val_int(v));
        if (*p == '.') p++;
        else break;
    }
    rt_tuple *t = rt_tuple_new(parts->len);
    for (int64_t i = 0; i < parts->len; i++) t->items[i] = rt_list_get(parts, i);
    rt_gc_wb_range(t->items, (size_t)parts->len * sizeof(rt_val));
    return rt_val_tuple(t);
}

static rt_val sq3_build_keywords(void)
{
    int n = sqlite3_keyword_count();
    rt_tuple *t = rt_tuple_new((int64_t)n);
    for (int i = 0; i < n; i++) {
        const char *kw = NULL;
        int len = 0;
        if (sqlite3_keyword_name(i, &kw, &len) == SQLITE_OK && kw) {
            t->items[i] = rt_val_str(make_str(kw, (size_t)len));
        } else {
            t->items[i] = cstr_val("");
        }
    }
    rt_gc_wb_range(t->items, (size_t)n * sizeof(rt_val));
    return rt_val_tuple(t);
}

static void nm_build__sqlite3(rt_obj *m)
{
    sq3_init_classes();

    /* Types */
    nm_set(m, "Connection", rt_val_class(&sq3_conn_class));
    nm_set(m, "Cursor", rt_val_class(&sq3_cursor_class));
    nm_set(m, "Row", rt_val_class(&sq3_row_class));
    nm_set(m, "Blob", rt_val_class(&sq3_blob_class));
    nm_set(m, "PrepareProtocol", rt_val_class(&sq3_prep_proto_class));

    /* Exceptions */
    nm_set(m, "Error", rt_val_class(&sq3_exc_Error));
    nm_set(m, "Warning", rt_val_class(&sq3_exc_Warning));
    nm_set(m, "InterfaceError", rt_val_class(&sq3_exc_InterfaceError));
    nm_set(m, "DatabaseError", rt_val_class(&sq3_exc_DatabaseError));
    nm_set(m, "DataError", rt_val_class(&sq3_exc_DataError));
    nm_set(m, "OperationalError", rt_val_class(&sq3_exc_OperationalError));
    nm_set(m, "IntegrityError", rt_val_class(&sq3_exc_IntegrityError));
    nm_set(m, "InternalError", rt_val_class(&sq3_exc_InternalError));
    nm_set(m, "ProgrammingError", rt_val_class(&sq3_exc_ProgrammingError));
    nm_set(m, "NotSupportedError", rt_val_class(&sq3_exc_NotSupportedError));

    /* Functions & registries */
    nm_set(m, "connect", sys_func_val(&sq3f_mod_connect));
    nm_set(m, "complete_statement", sys_func_val(&sq3f_mod_complete));
    nm_set(m, "enable_callback_tracebacks", sys_func_val(&sq3f_mod_tracebacks));
    nm_set(m, "register_adapter", sys_func_val(&sq3f_mod_reg_adapter));
    nm_set(m, "register_converter", sys_func_val(&sq3f_mod_reg_converter));
    nm_set(m, "adapt", sys_func_val(&sq3f_mod_adapt));
    nm_set(m, "adapters", sq3_roots.adapters);
    nm_set(m, "converters", sq3_roots.converters);

    /* Version & metadata */
    const char *ver = sqlite3_libversion();
    nm_set(m, "sqlite_version", sys_cstr(ver));
    nm_set(m, "sqlite_version_info", sq3_build_version_info(ver));
    int ts = sqlite3_threadsafe();
    int py_ts = (ts == 1) ? 3 : ((ts == 2) ? 1 : 0);
    nm_set(m, "threadsafety", rt_val_int((int64_t)py_ts));
    nm_set(m, "PARSE_DECLTYPES", rt_val_int(SQ3_PARSE_DECLTYPES));
    nm_set(m, "PARSE_COLNAMES", rt_val_int(SQ3_PARSE_COLNAMES));
    nm_set(m, "LEGACY_TRANSACTION_CONTROL", rt_val_int(SQ3_LEGACY_TRANSACTION_CONTROL));
    nm_set(m, "SQLITE_KEYWORDS", sq3_build_keywords());

    /* All result / extended error constants */
    for (size_t i = 0; i < sizeof(sq3_err_names) / sizeof(sq3_err_names[0]); i++) {
        nm_set(m, sq3_err_names[i].name, rt_val_int((int64_t)sq3_err_names[i].code));
    }

    /* Authorizer return & action codes */
    SQ3_ADD_I(m, SQLITE_DENY);
    SQ3_ADD_I(m, SQLITE_IGNORE);
    SQ3_ADD_I(m, SQLITE_CREATE_INDEX);
    SQ3_ADD_I(m, SQLITE_CREATE_TABLE);
    SQ3_ADD_I(m, SQLITE_CREATE_TEMP_INDEX);
    SQ3_ADD_I(m, SQLITE_CREATE_TEMP_TABLE);
    SQ3_ADD_I(m, SQLITE_CREATE_TEMP_TRIGGER);
    SQ3_ADD_I(m, SQLITE_CREATE_TEMP_VIEW);
    SQ3_ADD_I(m, SQLITE_CREATE_TRIGGER);
    SQ3_ADD_I(m, SQLITE_CREATE_VIEW);
    SQ3_ADD_I(m, SQLITE_DELETE);
    SQ3_ADD_I(m, SQLITE_DROP_INDEX);
    SQ3_ADD_I(m, SQLITE_DROP_TABLE);
    SQ3_ADD_I(m, SQLITE_DROP_TEMP_INDEX);
    SQ3_ADD_I(m, SQLITE_DROP_TEMP_TABLE);
    SQ3_ADD_I(m, SQLITE_DROP_TEMP_TRIGGER);
    SQ3_ADD_I(m, SQLITE_DROP_TEMP_VIEW);
    SQ3_ADD_I(m, SQLITE_DROP_TRIGGER);
    SQ3_ADD_I(m, SQLITE_DROP_VIEW);
    SQ3_ADD_I(m, SQLITE_INSERT);
    SQ3_ADD_I(m, SQLITE_PRAGMA);
    SQ3_ADD_I(m, SQLITE_READ);
    SQ3_ADD_I(m, SQLITE_SELECT);
    SQ3_ADD_I(m, SQLITE_TRANSACTION);
    SQ3_ADD_I(m, SQLITE_UPDATE);
    SQ3_ADD_I(m, SQLITE_ATTACH);
    SQ3_ADD_I(m, SQLITE_DETACH);
    SQ3_ADD_I(m, SQLITE_ALTER_TABLE);
    SQ3_ADD_I(m, SQLITE_REINDEX);
    SQ3_ADD_I(m, SQLITE_ANALYZE);
    SQ3_ADD_I(m, SQLITE_CREATE_VTABLE);
    SQ3_ADD_I(m, SQLITE_DROP_VTABLE);
    SQ3_ADD_I(m, SQLITE_FUNCTION);
    SQ3_ADD_I(m, SQLITE_SAVEPOINT);
    SQ3_ADD_I(m, SQLITE_RECURSIVE);

    /* Limits */
    SQ3_ADD_I(m, SQLITE_LIMIT_LENGTH);
    SQ3_ADD_I(m, SQLITE_LIMIT_SQL_LENGTH);
    SQ3_ADD_I(m, SQLITE_LIMIT_COLUMN);
    SQ3_ADD_I(m, SQLITE_LIMIT_EXPR_DEPTH);
    SQ3_ADD_I(m, SQLITE_LIMIT_COMPOUND_SELECT);
    SQ3_ADD_I(m, SQLITE_LIMIT_VDBE_OP);
    SQ3_ADD_I(m, SQLITE_LIMIT_FUNCTION_ARG);
    SQ3_ADD_I(m, SQLITE_LIMIT_ATTACHED);
    SQ3_ADD_I(m, SQLITE_LIMIT_LIKE_PATTERN_LENGTH);
    SQ3_ADD_I(m, SQLITE_LIMIT_VARIABLE_NUMBER);
    SQ3_ADD_I(m, SQLITE_LIMIT_TRIGGER_DEPTH);
    SQ3_ADD_I(m, SQLITE_LIMIT_WORKER_THREADS);

    /* DBCONFIG */
    SQ3_ADD_I(m, SQLITE_DBCONFIG_DEFENSIVE);
    SQ3_ADD_I(m, SQLITE_DBCONFIG_DQS_DDL);
    SQ3_ADD_I(m, SQLITE_DBCONFIG_DQS_DML);
    SQ3_ADD_I(m, SQLITE_DBCONFIG_ENABLE_FKEY);
    SQ3_ADD_I(m, SQLITE_DBCONFIG_ENABLE_FTS3_TOKENIZER);
    SQ3_ADD_I(m, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION);
    SQ3_ADD_I(m, SQLITE_DBCONFIG_ENABLE_QPSG);
    SQ3_ADD_I(m, SQLITE_DBCONFIG_ENABLE_TRIGGER);
    SQ3_ADD_I(m, SQLITE_DBCONFIG_ENABLE_VIEW);
    SQ3_ADD_I(m, SQLITE_DBCONFIG_LEGACY_ALTER_TABLE);
    SQ3_ADD_I(m, SQLITE_DBCONFIG_LEGACY_FILE_FORMAT);
    SQ3_ADD_I(m, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE);
    SQ3_ADD_I(m, SQLITE_DBCONFIG_RESET_DATABASE);
    SQ3_ADD_I(m, SQLITE_DBCONFIG_TRIGGER_EQP);
    SQ3_ADD_I(m, SQLITE_DBCONFIG_TRUSTED_SCHEMA);
    SQ3_ADD_I(m, SQLITE_DBCONFIG_WRITABLE_SCHEMA);
}
#undef SQ3_ADD_I

void rt_reg_mod__sqlite3(void) { rt_native_register("_sqlite3", nm_build__sqlite3); }
