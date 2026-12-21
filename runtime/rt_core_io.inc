/* canopy runtime: native core `_io` (C in CPython: Modules/_io). Included by rt.c after rt_core_posix.inc.
 *
 * Implements the PEP 3116 I/O hierarchy used by the `open()` builtin, `sys.stdin`/`stdout`/`stderr`, and CPython 3.15's Lib/io.py:
 *   _IOBase, _RawIOBase, _BufferedIOBase, _TextIOBase
 *   FileIO, BufferedReader, BufferedWriter, BufferedRandom, BufferedRWPair, BytesIO, TextIOWrapper, StringIO, IncrementalNewlineDecoder
 *   open, open_code, text_encoding, DEFAULT_BUFFER_SIZE (131072), UnsupportedOperation, BlockingIOError.
 *
 * Plain standard C11 + POSIX (same boundary as rt_core_posix_fs.inc). All buffers are GC-allocated. Open FileIO/Buffered/TextIOWrapper
 * instances define `__del__` so the GC flushes and closes unclosed OS handles on reclamation and shutdown (never closing stdin/stdout/stderr
 * or double-closing). Wrapper objects tag their inner stream with a non-traced XOR-masked pointer so inner `__del__` flushes outer wrappers
 * first even if both die in the same GC cycle. */

#define IO_DEFAULT_BUFFER_SIZE 131072
#define IO_WRAP_MASK ((uintptr_t)0x5a5a5a5a5a5a5a5aULL)

static rt_class *io_unsup_bases[2] = { &rt_exc_OSError, &rt_exc_ValueError };
static rt_class rt_nc__io_UnsupportedOperation = {
    .name = "UnsupportedOperation",
    .size = sizeof(struct rt_exc),
    .bases = io_unsup_bases,
    .nbases = 2,
};

rt_class rt_nc__io__IOBase;
rt_class rt_nc__io__RawIOBase;
rt_class rt_nc__io__BufferedIOBase;
rt_class rt_nc__io__TextIOBase;

static rt_class io_fileio_class;
static rt_class io_bufreader_class;
static rt_class io_bufwriter_class;
static rt_class io_bufrandom_class;
static rt_class io_bufrwpair_class;
static rt_class io_bytesio_class;
static rt_class io_textio_class;
static rt_class io_stringio_class;
static rt_class io_incnl_class;

/* Singleton streams for sys.stdin, sys.stdout, sys.stderr (scanned as GC roots in rt_gc.inc). */
static rt_val io_std_streams[3];
static int io_classes_ready;

static _Noreturn void io_unsupported(const char *msg)
{
    rt_val arg = sys_cstr(msg);
    rt_raise_val(exc_new_instance(&rt_nc__io_UnsupportedOperation, &arg, 1));
}

static int64_t io_int_arg(rt_val v, const char *who)
{
    { rt_int _i; if (rt_big_to_i64(v, &_i)) return _i; }
    if (rt_val_is_big(v)) rt_fail("OverflowError", "Python int too large to convert to C ssize_t");
    if (rt_val_is_obj(v)) {
        rt_val idx;
        if (obj_dunder(v, "__index__", NULL, 0, &idx)) {
            rt_int _i;
            if (rt_big_to_i64(idx, &_i)) return _i;
            if (rt_val_is_big(idx)) rt_fail("OverflowError", "Python int too large to convert to C ssize_t");
        }
    }
    rt_fail_fmt("TypeError", "%s argument must be an integer, not '%s'", who, tag_name(v));
}

static int64_t io_size_arg(rt_val v)
{
    if (rt_val_is_none(v)) return -1;
    return io_int_arg(v, "read()");
}

static void io_need_byteslike(rt_val v, const unsigned char **p, int64_t *n)
{
    if (!RT_BYTESLIKE_P(v)) rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(v));
    if (!by_flat(v, p, n)) rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(v));
}

static void io_need_writable_buf(rt_val v, unsigned char **p, int64_t *n)
{
    if (rt_val_is_bytearray(v)) {
        *p = rt_val_bytes_ptr(v)->p;
        *n = rt_val_bytes_ptr(v)->len;
        return;
    }
    if (rt_val_is_memview(v)) {
        if (rt_val_bytes_ptr(v)->ro) rt_fail("TypeError", "readinto() argument must be read-write bytes-like object, not memoryview");
        if (by_strided(v)) by_not_contiguous();
        *p = rt_val_bytes_ptr(v)->p;
        *n = rt_val_bytes_ptr(v)->len;
        return;
    }
    rt_fail_fmt("TypeError", "readinto() argument must be read-write bytes-like object, not %s", tag_name(v));
}

static void io_set_doc(rt_class *cls, const char *doc)
{
    ntab_put((ntab **)&cls->extra, rt_name_c("__doc__"), sys_cstr(doc));
}

/* Forward declarations for wrapper-chain flushing during GC finalization. */
typedef struct rt_fileio_obj rt_fileio_obj;
typedef struct rt_buf_obj rt_buf_obj;
typedef struct rt_textio_obj rt_textio_obj;

static void io_flush_any_wrapper(uintptr_t tag);

static uintptr_t io_tag_encode(rt_obj *o) { return o ? ((uintptr_t)o ^ IO_WRAP_MASK) : 0; }
static rt_obj *io_tag_decode(uintptr_t tag) { return tag ? (rt_obj *)(tag ^ IO_WRAP_MASK) : NULL; }

/* ---------- structs ---------- */

struct rt_fileio_obj {
    rt_obj hdr;
    int fd;
    int readable, writable, created, appending, closefd, closed, is_std, seekable_cache;
    rt_val name;
    const char *mode;
    uintptr_t wrapper_tag;
};

struct rt_buf_obj {
    rt_obj hdr;
    rt_val raw;
    rt_val writer_raw;
    unsigned char *rbuf;
    unsigned char *wbuf;
    int64_t rpos, rlen, rcap;
    int64_t wlen, wcap;
    int64_t buf_size;
    int can_read, can_write, closed, detached, is_rwpair, is_std_stdout;
    uintptr_t wrapper_tag;
};

typedef struct rt_bytesio_obj {
    rt_obj hdr;
    unsigned char *buf;
    int64_t len, cap, pos;
    int closed;
} rt_bytesio_obj;

struct rt_textio_obj {
    rt_obj hdr;
    rt_val buffer;
    rt_val encoding_val;
    rt_val errors_val;
    rt_val mode_val;
    int codec_kind;
    int nl_mode;          /* 0=None(universal translate), 1=""(universal keep), 2="\n", 3="\r", 4="\r\n" */
    int seen_nl;          /* bit 1: \r, bit 2: \n, bit 4: \r\n */
    int line_buffering, write_through, closed, detached;
    int bom_read, bom_written, pending_cr;
    unsigned char pending[4];
    int pending_len;
    char *dbuf;
    int64_t dpos, dlen, dcap;
};

typedef struct rt_stringio_obj {
    rt_obj hdr;
    char *buf;
    int64_t blen, bcap, bpos, cp_pos, cp_len;
    int nl_mode, seen_nl, closed;
} rt_stringio_obj;

typedef struct rt_incnl_obj {
    rt_obj hdr;
    rt_val decoder;
    int translate;
    int pending_cr;
    int seen_nl;
} rt_incnl_obj;

static void io_set_inner_wrapper(rt_val inner, rt_obj *outer)
{
    if (!rt_val_is_obj(inner)) return;
    rt_class *c = rt_val_obj_ptr(inner)->cls;
    if (c == &io_fileio_class) ((rt_fileio_obj *)rt_val_obj_ptr(inner))->wrapper_tag = io_tag_encode(outer);
    else if (c == &io_bufreader_class || c == &io_bufwriter_class || c == &io_bufrandom_class || c == &io_bufrwpair_class)
        ((rt_buf_obj *)rt_val_obj_ptr(inner))->wrapper_tag = io_tag_encode(outer);
}

/* ---------- _IOBase / _RawIOBase / _BufferedIOBase / _TextIOBase ---------- */

static rt_val iob_enter(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "__enter__() takes no arguments (%lld given)", (long long)(n - 1));
    rt_val closed = rt_val_getattr_default(a[0], rt_name_c("closed"), rt_val_bool(0));
    if (rt_val_truthy(closed)) rt_fail("ValueError", "I/O operation on closed file.");
    return a[0];
}

static rt_val iob_exit(rt_val *a, int64_t n)
{
    if (n < 1) rt_fail("TypeError", "__exit__() missing receiver");
    rt_val_call_method(a[0], "close", NULL, 0);
    return rt_val_none();
}

static rt_val iob_iter(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "__iter__() takes no arguments (%lld given)", (long long)(n - 1));
    rt_val closed = rt_val_getattr_default(a[0], rt_name_c("closed"), rt_val_bool(0));
    if (rt_val_truthy(closed)) rt_fail("ValueError", "I/O operation on closed file.");
    return a[0];
}

static rt_val iob_next(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "__next__() takes no arguments (%lld given)", (long long)(n - 1));
    rt_val line = rt_val_call_method(a[0], "readline", NULL, 0);
    if (!rt_val_truthy(line)) rt_fail("StopIteration", "");
    return line;
}

static rt_val iob_close(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "close() takes no arguments (%lld given)", (long long)(n - 1));
    rt_val closed = rt_val_getattr_default(a[0], rt_name_c("_iob_closed"), rt_val_bool(0));
    if (!rt_val_truthy(closed)) {
        rt_val_call_method(a[0], "flush", NULL, 0);
        if (rt_val_is_obj(a[0])) nm_set(rt_val_obj_ptr(a[0]), "_iob_closed", rt_val_bool(1));
    }
    return rt_val_none();
}

static rt_val iob_closed_get(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail("TypeError", "closed takes no arguments");
    return rt_val_getattr_default(a[0], rt_name_c("_iob_closed"), rt_val_bool(0));
}

static rt_val iob_flush(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "flush() takes no arguments (%lld given)", (long long)(n - 1));
    rt_val closed = rt_val_getattr_default(a[0], rt_name_c("closed"), rt_val_bool(0));
    if (rt_val_truthy(closed)) rt_fail("ValueError", "I/O operation on closed file.");
    return rt_val_none();
}

static rt_val iob_false(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 1) rt_fail_fmt("TypeError", "method takes no arguments (%lld given)", (long long)(n - 1));
    return rt_val_bool(0);
}

static rt_val iob_fileno(rt_val *a, int64_t n) { (void)a; (void)n; io_unsupported("fileno"); }
static rt_val iob_seek(rt_val *a, int64_t n) { (void)a; (void)n; io_unsupported("seek"); }
static rt_val iob_truncate(rt_val *a, int64_t n) { (void)a; (void)n; io_unsupported("truncate"); }
static rt_val iob_detach(rt_val *a, int64_t n) { (void)a; (void)n; io_unsupported("detach"); }
static rt_val iob_read_unsup(rt_val *a, int64_t n) { (void)a; (void)n; io_unsupported("read"); }
static rt_val iob_read1_unsup(rt_val *a, int64_t n) { (void)a; (void)n; io_unsupported("read1"); }
static rt_val iob_readinto_unsup(rt_val *a, int64_t n) { (void)a; (void)n; io_unsupported("readinto"); }
static rt_val iob_write_unsup(rt_val *a, int64_t n) { (void)a; (void)n; io_unsupported("write"); }

static rt_val iob_tell(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "tell() takes no arguments (%lld given)", (long long)(n - 1));
    rt_val args[2] = { rt_val_int(0), rt_val_int(1) };
    return rt_val_call_method(a[0], "seek", args, 2);
}

static rt_val iob_check_closed(rt_val *a, int64_t n)
{
    rt_val closed = rt_val_getattr_default(a[0], rt_name_c("closed"), rt_val_bool(0));
    if (rt_val_truthy(closed)) {
        if (n > 1 && rt_val_is_str(a[1])) rt_fail_str("ValueError", *rt_val_str_ptr(a[1]));
        rt_fail("ValueError", "I/O operation on closed file.");
    }
    return rt_val_none();
}

static rt_val iob_check_readable(rt_val *a, int64_t n)
{
    if (!rt_val_truthy(rt_val_call_method(a[0], "readable", NULL, 0))) {
        if (n > 1 && rt_val_is_str(a[1])) io_unsupported(rt_val_str_ptr(a[1])->p);
        io_unsupported("File or stream is not readable.");
    }
    return rt_val_none();
}

static rt_val iob_check_writable(rt_val *a, int64_t n)
{
    if (!rt_val_truthy(rt_val_call_method(a[0], "writable", NULL, 0))) {
        if (n > 1 && rt_val_is_str(a[1])) io_unsupported(rt_val_str_ptr(a[1])->p);
        io_unsupported("File or stream is not writable.");
    }
    return rt_val_none();
}

static rt_val iob_check_seekable(rt_val *a, int64_t n)
{
    if (!rt_val_truthy(rt_val_call_method(a[0], "seekable", NULL, 0))) {
        if (n > 1 && rt_val_is_str(a[1])) io_unsupported(rt_val_str_ptr(a[1])->p);
        io_unsupported("File or stream is not seekable.");
    }
    return rt_val_none();
}

static rt_val iob_readline(rt_val *a, int64_t n)
{
    int64_t limit = n > 1 ? io_size_arg(a[1]) : -1;
    size_t mark = g_sb.len;
    int64_t got = 0;
    while (limit < 0 || got < limit) {
        rt_val one = rt_val_int(1);
        rt_val ch = rt_val_call_method(a[0], "read", &one, 1);
        const unsigned char *p;
        int64_t len;
        if (!RT_BYTESLIKE_P(ch)) rt_fail_fmt("TypeError", "read() should have returned a bytes object, not '%s'", tag_name(ch));
        by_flat(ch, &p, &len);
        if (len == 0) break;
        sb_put((const char *)p, (size_t)len);
        got += len;
        if (p[len - 1] == '\n') break;
    }
    return by_take(RT_T_BYTES, mark);
}

static rt_val iob_readlines(rt_val *a, int64_t n)
{
    int64_t hint = n > 1 ? io_size_arg(a[1]) : -1;
    rt_list *out = rt_list_new();
    int64_t total = 0;
    for (;;) {
        rt_val line = rt_val_call_method(a[0], "readline", NULL, 0);
        if (!rt_val_truthy(line)) break;
        rt_list_append(out, line);
        if (hint > 0) {
            total += rt_val_len(line);
            if (total >= hint) break;
        }
    }
    return rt_val_list(out);
}

static rt_val iob_writelines(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "writelines() takes exactly one argument (%lld given)", (long long)(n - 1));
    rt_val closed = rt_val_getattr_default(a[0], rt_name_c("closed"), rt_val_bool(0));
    if (rt_val_truthy(closed)) rt_fail("ValueError", "I/O operation on closed file.");
    rt_iter it = rt_val_iter(a[1]);
    rt_val item;
    while (rt_iter_next(&it, &item)) rt_val_call_method(a[0], "write", &item, 1);
    return rt_val_none();
}

static rt_val iob_del(rt_val *a, int64_t n)
{
    if (n < 1) return rt_val_none();
    rt_val closed = rt_val_getattr_default(a[0], rt_name_c("closed"), rt_val_bool(1));
    if (!rt_val_truthy(closed)) rt_val_call_method(a[0], "close", NULL, 0);
    return rt_val_none();
}

static rt_val rawb_readall(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "readall() takes no arguments (%lld given)", (long long)(n - 1));
    size_t mark = g_sb.len;
    for (;;) {
        rt_val sz = rt_val_int(IO_DEFAULT_BUFFER_SIZE);
        rt_val chunk = rt_val_call_method(a[0], "read", &sz, 1);
        if (rt_val_is_none(chunk)) {
            if (g_sb.len == mark) return rt_val_none();
            break;
        }
        const unsigned char *p;
        int64_t len;
        io_need_byteslike(chunk, &p, &len);
        if (len == 0) break;
        sb_put((const char *)p, (size_t)len);
    }
    return by_take(RT_T_BYTES, mark);
}

static rt_val rawb_read(rt_val *a, int64_t n)
{
    int64_t sz = n > 1 ? io_size_arg(a[1]) : -1;
    if (sz < 0) return rt_val_call_method(a[0], "readall", NULL, 0);
    rt_bytes *ba = by_alloc(sz, sz);
    rt_val bav = by_val(RT_T_BYTEARRAY, ba);
    rt_val got = rt_val_call_method(a[0], "readinto", &bav, 1);
    if (rt_val_is_none(got)) return rt_val_none();
    int64_t k = io_int_arg(got, "readinto()");
    if (k < 0 || k > sz) k = sz;
    return rt_bytes_from(ba->p, k);
}

static rt_val bufb_readinto(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "readinto() takes exactly one argument (%lld given)", (long long)(n - 1));
    unsigned char *dst;
    int64_t cap;
    io_need_writable_buf(a[1], &dst, &cap);
    rt_val sz = rt_val_int(cap);
    rt_val data = rt_val_call_method(a[0], "read", &sz, 1);
    const unsigned char *src;
    int64_t len;
    io_need_byteslike(data, &src, &len);
    if (len > cap) len = cap;
    if (len > 0) memcpy(dst, src, (size_t)len);
    return rt_val_int(len);
}

static rt_val bufb_readinto1(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "readinto1() takes exactly one argument (%lld given)", (long long)(n - 1));
    unsigned char *dst;
    int64_t cap;
    io_need_writable_buf(a[1], &dst, &cap);
    rt_val sz = rt_val_int(cap);
    rt_val data = rt_val_call_method(a[0], "read1", &sz, 1);
    const unsigned char *src;
    int64_t len;
    io_need_byteslike(data, &src, &len);
    if (len > cap) len = cap;
    if (len > 0) memcpy(dst, src, (size_t)len);
    return rt_val_int(len);
}

static rt_val txtb_none_prop(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_none(); }

/* ---------- FileIO ---------- */

static rt_fileio_obj *fio_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &io_fileio_class))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a '_io.FileIO' object", meth);
    return (rt_fileio_obj *)rt_val_obj_ptr(a[0]);
}

static void fio_check_open(const rt_fileio_obj *f)
{
    if (f->closed || f->fd < 0) rt_fail("ValueError", "I/O operation on closed file");
}

static rt_val fio_init(rt_val *a, int64_t n)
{
    rt_fileio_obj *f = fio_self(a, n, "__init__");
    rt_val file = a[1], mode_v = a[2], closefd_v = a[3], opener = a[4];
    if (!rt_val_is_str(mode_v)) rt_fail_fmt("TypeError", "FileIO() argument 'mode' must be str, not %s", tag_name(mode_v));
    rt_str ms = *rt_val_str_ptr(mode_v);
    int r = 0, w = 0, x = 0, ap = 0, plus = 0, bseen = 0;
    for (int64_t i = 0; i < ms.len; i++) {
        char c = ms.p[i];
        if (c == 'r') { if (r) goto bad_mode; r = 1; }
        else if (c == 'w') { if (w) goto bad_mode; w = 1; }
        else if (c == 'x') { if (x) goto bad_mode; x = 1; }
        else if (c == 'a') { if (ap) goto bad_mode; ap = 1; }
        else if (c == '+') { if (plus) goto bad_mode; plus = 1; }
        else if (c == 'b') { if (bseen) goto bad_mode; bseen = 1; }
        else goto bad_mode;
    }
    if (r + w + x + ap != 1) rt_fail("ValueError", "Must have exactly one of create/read/write/append mode and at most one plus");

    int closefd = rt_val_truthy(closefd_v) ? 1 : 0;
    int flags = O_CLOEXEC;
    if (plus) flags |= O_RDWR;
    else if (r) flags |= O_RDONLY;
    else flags |= O_WRONLY;
    if (w) flags |= O_CREAT | O_TRUNC;
    else if (x) flags |= O_CREAT | O_EXCL;
    else if (ap) flags |= O_CREAT | O_APPEND;

    pfs_path p;
    pfs_get_path(file, "FileIO", "file", 1, &p);
    int fd;
    if (p.is_fd) {
        if (p.fd < 0) rt_fail("ValueError", "negative file descriptor");
        fd = p.fd;
        struct stat st;
        if (fstat(fd, &st) < 0) pfs_error(errno, p.orig, rt_val_none());
        if (S_ISDIR(st.st_mode)) pfs_error(EISDIR, p.orig, rt_val_none());
    } else {
        if (!closefd) rt_fail("ValueError", "Cannot use closefd=False with file name");
        if (!rt_val_is_none(opener)) {
            rt_val op_args[2] = { p.orig, rt_val_int(flags) };
            rt_val res = rt_val_call(opener, op_args, 2);
            int64_t rfd = io_int_arg(res, "opener()");
            if (rfd < 0) rt_fail_fmt("ValueError", "opener returned %lld", (long long)rfd);
            fd = (int)rfd;
        } else {
            do {
                fd = open(p.p, flags, 0666);
            } while (fd < 0 && errno == EINTR);
            if (fd < 0) pfs_error(errno, p.orig, rt_val_none());
        }
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
            close(fd);
            pfs_error(EISDIR, p.orig, rt_val_none());
        }
    }
    if (f->fd >= 0 && !f->closed && f->closefd && !f->is_std) close(f->fd);
    f->fd = fd;
    f->readable = (r || plus) ? 1 : 0;
    f->writable = (w || x || ap || plus) ? 1 : 0;
    f->created = x;
    f->appending = ap;
    f->closefd = closefd;
    f->closed = 0;
    f->is_std = 0;
    f->seekable_cache = -1;
    f->name = p.orig;
    f->wrapper_tag = 0;
    if (r) f->mode = plus ? "rb+" : "rb";
    else if (w) f->mode = plus ? "wb+" : "wb";
    else if (x) f->mode = plus ? "xb+" : "xb";
    else f->mode = plus ? "ab+" : "ab";
    return rt_val_none();

bad_mode:
    rt_fail_fmt("ValueError", "invalid mode: '%.*s'", (int)ms.len, ms.p);
}

static int64_t fio_read_raw(rt_fileio_obj *f, unsigned char *dst, int64_t count)
{
    fio_check_open(f);
    if (!f->readable) io_unsupported("File not open for reading");
    if (count == 0) return 0;
    ssize_t got;
    do {
        rt_gc_detach_guard dg;
        rt_gc_detach_enter(&dg);
        got = read(f->fd, dst, (size_t)count);
        int err = errno;
        rt_gc_detach_leave(&dg);
        errno = err;
    } while (got < 0 && errno == EINTR);
    if (got < 0) pfs_error(errno, f->name, rt_val_none());
    return (int64_t)got;
}

static int64_t fio_write_raw(rt_fileio_obj *f, const unsigned char *src, int64_t count)
{
    fio_check_open(f);
    if (!f->writable) io_unsupported("File not open for writing");
    if (f->fd == 1 || f->fd == 2) out_flush();
    if (count == 0) return 0;
    ssize_t put;
    do {
        rt_gc_detach_guard dg;
        rt_gc_detach_enter(&dg);
        put = write(f->fd, src, (size_t)count);
        int err = errno;
        rt_gc_detach_leave(&dg);
        errno = err;
    } while (put < 0 && errno == EINTR);
    if (put < 0) pfs_error(errno, f->name, rt_val_none());
    return (int64_t)put;
}

static int64_t fio_seek_raw(rt_fileio_obj *f, int64_t pos, int whence)
{
    fio_check_open(f);
    int w;
    if (whence == 0) w = SEEK_SET;
    else if (whence == 1) w = SEEK_CUR;
    else if (whence == 2) w = SEEK_END;
    else rt_fail_fmt("ValueError", "invalid whence (%d, should be 0, 1 or 2)", whence);
    off_t r = lseek(f->fd, (off_t)pos, w);
    if (r < 0) pfs_error(errno, rt_val_none(), rt_val_none());
    return (int64_t)r;
}

static rt_val fio_readall(rt_val *a, int64_t n)
{
    rt_fileio_obj *f = fio_self(a, n, "readall");
    if (n != 1) rt_fail_fmt("TypeError", "readall() takes no arguments (%lld given)", (long long)(n - 1));
    fio_check_open(f);
    if (!f->readable) io_unsupported("File not open for reading");
    size_t mark = g_sb.len;
    unsigned char tmp[8192];
    for (;;) {
        int64_t got = fio_read_raw(f, tmp, (int64_t)sizeof tmp);
        if (got == 0) break;
        sb_put((const char *)tmp, (size_t)got);
    }
    return by_take(RT_T_BYTES, mark);
}

static rt_val fio_read(rt_val *a, int64_t n)
{
    rt_fileio_obj *f = fio_self(a, n, "read");
    if (n > 2) rt_fail_fmt("TypeError", "read expected at most 1 argument, got %lld", (long long)(n - 1));
    fio_check_open(f);
    if (!f->readable) io_unsupported("File not open for reading");
    int64_t sz = n > 1 ? io_size_arg(a[1]) : -1;
    if (sz < 0) return fio_readall(a, 1);
    if (sz == 0) return by_empty(RT_T_BYTES);
    rt_bytes *b = by_alloc(sz, sz);
    int64_t got = fio_read_raw(f, b->p, sz);
    b->len = got;
    b->p[got] = 0;
    return by_val(RT_T_BYTES, b);
}

static rt_val fio_readinto(rt_val *a, int64_t n)
{
    rt_fileio_obj *f = fio_self(a, n, "readinto");
    if (n != 2) rt_fail_fmt("TypeError", "readinto() takes exactly one argument (%lld given)", (long long)(n - 1));
    fio_check_open(f);
    if (!f->readable) io_unsupported("File not open for reading");
    unsigned char *dst;
    int64_t cap;
    io_need_writable_buf(a[1], &dst, &cap);
    return rt_val_int(fio_read_raw(f, dst, cap));
}

static rt_val fio_write(rt_val *a, int64_t n)
{
    rt_fileio_obj *f = fio_self(a, n, "write");
    if (n != 2) rt_fail_fmt("TypeError", "write() takes exactly one argument (%lld given)", (long long)(n - 1));
    fio_check_open(f);
    if (!f->writable) io_unsupported("File not open for writing");
    const unsigned char *src;
    int64_t len;
    io_need_byteslike(a[1], &src, &len);
    return rt_val_int(fio_write_raw(f, src, len));
}

static rt_val fio_seek(rt_val *a, int64_t n)
{
    rt_fileio_obj *f = fio_self(a, n, "seek");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "seek expected at most 2 arguments, got %lld", (long long)(n - 1));
    int64_t pos = io_int_arg(a[1], "seek()");
    int whence = n == 3 ? (int)io_int_arg(a[2], "seek()") : 0;
    return rt_val_int(fio_seek_raw(f, pos, whence));
}

static rt_val fio_tell(rt_val *a, int64_t n)
{
    rt_fileio_obj *f = fio_self(a, n, "tell");
    if (n != 1) rt_fail_fmt("TypeError", "tell() takes no arguments (%lld given)", (long long)(n - 1));
    return rt_val_int(fio_seek_raw(f, 0, 1));
}

static rt_val fio_truncate(rt_val *a, int64_t n)
{
    rt_fileio_obj *f = fio_self(a, n, "truncate");
    if (n > 2) rt_fail_fmt("TypeError", "truncate expected at most 1 argument, got %lld", (long long)(n - 1));
    fio_check_open(f);
    if (!f->writable) io_unsupported("File not open for writing");
    int64_t sz = (n == 2 && !rt_val_is_none(a[1])) ? io_int_arg(a[1], "truncate()") : fio_seek_raw(f, 0, 1);
    if (sz < 0) rt_fail_fmt("ValueError", "negative size value %lld", (long long)sz);
    int rc;
    do {
        rc = ftruncate(f->fd, (off_t)sz);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) pfs_error(errno, f->name, rt_val_none());
    return rt_val_int(sz);
}

static void fio_close_impl(rt_fileio_obj *f, int from_del)
{
    if (f->closed) return;
    if (from_del && f->is_std) return;
    if (f->wrapper_tag) {
        uintptr_t tag = f->wrapper_tag;
        f->wrapper_tag = 0;
        io_flush_any_wrapper(tag);
    }
    f->closed = 1;
    if (f->closefd && !f->is_std && f->fd >= 0) {
        int fd = f->fd;
        f->fd = -1;
        if (close(fd) < 0 && !from_del) pfs_error(errno, f->name, rt_val_none());
    } else {
        f->fd = -1;
    }
}

static rt_val fio_close(rt_val *a, int64_t n)
{
    rt_fileio_obj *f = fio_self(a, n, "close");
    if (n != 1) rt_fail_fmt("TypeError", "close() takes no arguments (%lld given)", (long long)(n - 1));
    fio_close_impl(f, 0);
    return rt_val_none();
}

static rt_val fio_del(rt_val *a, int64_t n)
{
    rt_fileio_obj *f = fio_self(a, n, "__del__");
    fio_close_impl(f, 1);
    return rt_val_none();
}

static rt_val fio_flush(rt_val *a, int64_t n)
{
    rt_fileio_obj *f = fio_self(a, n, "flush");
    if (n != 1) rt_fail_fmt("TypeError", "flush() takes no arguments (%lld given)", (long long)(n - 1));
    fio_check_open(f);
    if (f->fd == 1 || f->fd == 2) out_flush();
    return rt_val_none();
}

static rt_val fio_fileno(rt_val *a, int64_t n)
{
    rt_fileio_obj *f = fio_self(a, n, "fileno");
    if (n != 1) rt_fail_fmt("TypeError", "fileno() takes no arguments (%lld given)", (long long)(n - 1));
    fio_check_open(f);
    return rt_val_int(f->fd);
}

static rt_val fio_isatty(rt_val *a, int64_t n)
{
    rt_fileio_obj *f = fio_self(a, n, "isatty");
    if (n != 1) rt_fail_fmt("TypeError", "isatty() takes no arguments (%lld given)", (long long)(n - 1));
    fio_check_open(f);
    return rt_val_bool(isatty(f->fd) != 0);
}

static rt_val fio_readable(rt_val *a, int64_t n)
{
    rt_fileio_obj *f = fio_self(a, n, "readable");
    fio_check_open(f);
    return rt_val_bool(f->readable);
}

static rt_val fio_writable(rt_val *a, int64_t n)
{
    rt_fileio_obj *f = fio_self(a, n, "writable");
    fio_check_open(f);
    return rt_val_bool(f->writable);
}

static rt_val fio_seekable(rt_val *a, int64_t n)
{
    rt_fileio_obj *f = fio_self(a, n, "seekable");
    fio_check_open(f);
    if (f->seekable_cache < 0) f->seekable_cache = lseek(f->fd, 0, SEEK_CUR) >= 0 ? 1 : 0;
    return rt_val_bool(f->seekable_cache);
}

static rt_val fio_closed_get(rt_val *a, int64_t n) { return rt_val_bool(fio_self(a, n, "closed")->closed); }
static rt_val fio_closefd_get(rt_val *a, int64_t n) { return rt_val_bool(fio_self(a, n, "closefd")->closefd); }
static rt_val fio_mode_get(rt_val *a, int64_t n) { rt_fileio_obj *f = fio_self(a, n, "mode"); return sys_cstr(f->mode ? f->mode : ""); }
static rt_val fio_name_get(rt_val *a, int64_t n) { return fio_self(a, n, "name")->name; }

static rt_val fio_repr(rt_val *a, int64_t n)
{
    rt_fileio_obj *f = fio_self(a, n, "__repr__");
    size_t mark = g_sb.len;
    sb_puts("<_io.FileIO ");
    if (f->closed) {
        sb_puts("[closed]>");
    } else {
        sb_puts("name=");
        rt_str nr = rt_val_repr(f->name);
        sb_put(nr.p, (size_t)nr.len);
        sb_puts(" mode='");
        sb_puts(f->mode ? f->mode : "");
        sb_puts("' closefd=");
        sb_puts(f->closefd ? "True>" : "False>");
    }
    return rt_val_str(sb_take(mark));
}

/* ---------- BufferedReader / BufferedWriter / BufferedRandom / BufferedRWPair ---------- */

static rt_buf_obj *buf_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0])) rt_fail_fmt("TypeError", "descriptor '%s' requires a buffered I/O object", meth);
    rt_class *c = rt_val_obj_ptr(a[0])->cls;
    if (!rt_class_is_subclass(c, &io_bufreader_class) && !rt_class_is_subclass(c, &io_bufwriter_class) &&
        !rt_class_is_subclass(c, &io_bufrandom_class) && !rt_class_is_subclass(c, &io_bufrwpair_class))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a buffered I/O object", meth);
    return (rt_buf_obj *)rt_val_obj_ptr(a[0]);
}

static void buf_check_open(const rt_buf_obj *b)
{
    if (b->detached) rt_fail("ValueError", "raw stream has been detached");
    if (b->closed) rt_fail("ValueError", "I/O operation on closed file");
    if (rt_val_is_obj(b->raw) && rt_val_obj_ptr(b->raw)->cls == &io_fileio_class && ((rt_fileio_obj *)rt_val_obj_ptr(b->raw))->closed)
        rt_fail("ValueError", "I/O operation on closed file");
}

static int64_t buf_raw_read_into(rt_val raw, unsigned char *dst, int64_t count)
{
    if (rt_val_is_obj(raw) && rt_val_obj_ptr(raw)->cls == &io_fileio_class) {
        return fio_read_raw((rt_fileio_obj *)rt_val_obj_ptr(raw), dst, count);
    }
    rt_val sz = rt_val_int(count);
    rt_val r = rt_val_call_method(raw, "read", &sz, 1);
    if (rt_val_is_none(r)) return 0;
    const unsigned char *src;
    int64_t len;
    io_need_byteslike(r, &src, &len);
    if (len > count) len = count;
    if (len > 0) memcpy(dst, src, (size_t)len);
    return len;
}

static void buf_raw_write_all(rt_val raw, const unsigned char *src, int64_t len)
{
    int64_t off = 0;
    if (rt_val_is_obj(raw) && rt_val_obj_ptr(raw)->cls == &io_fileio_class) {
        rt_fileio_obj *f = (rt_fileio_obj *)rt_val_obj_ptr(raw);
        while (off < len) {
            int64_t put = fio_write_raw(f, src + off, len - off);
            if (put <= 0) rt_fail("OSError", "short write");
            off += put;
        }
        return;
    }
    while (off < len) {
        rt_val chunk = rt_bytes_from(src + off, len - off);
        rt_val res = rt_val_call_method(raw, "write", &chunk, 1);
        int64_t put = rt_val_is_none(res) ? 0 : io_int_arg(res, "write()");
        if (put <= 0) rt_fail("OSError", "short write");
        off += put;
    }
}

static int64_t buf_raw_seek(rt_val raw, int64_t pos, int whence)
{
    if (rt_val_is_obj(raw) && rt_val_obj_ptr(raw)->cls == &io_fileio_class)
        return fio_seek_raw((rt_fileio_obj *)rt_val_obj_ptr(raw), pos, whence);
    rt_val args[2] = { rt_val_int(pos), rt_val_int(whence) };
    return io_int_arg(rt_val_call_method(raw, "seek", args, 2), "seek()");
}

static int64_t buf_raw_tell(rt_val raw)
{
    if (rt_val_is_obj(raw) && rt_val_obj_ptr(raw)->cls == &io_fileio_class)
        return fio_seek_raw((rt_fileio_obj *)rt_val_obj_ptr(raw), 0, 1);
    return io_int_arg(rt_val_call_method(raw, "tell", NULL, 0), "tell()");
}

static void buf_flush_write(rt_buf_obj *b)
{
    if (b->wlen > 0) {
        if (b->is_std_stdout) io_stdout_dirty = 0;
        rt_val target = b->is_rwpair ? b->writer_raw : b->raw;
        int64_t n = b->wlen;
        b->wlen = 0;
        buf_raw_write_all(target, b->wbuf, n);
    }
}

static void buf_discard_read(rt_buf_obj *b)
{
    if (b->rpos < b->rlen) {
        int64_t back = b->rlen - b->rpos;
        b->rpos = b->rlen = 0;
        if (!b->is_rwpair) (void)buf_raw_seek(b->raw, -back, 1);
    } else {
        b->rpos = b->rlen = 0;
    }
}

static int64_t buf_fill_read(rt_buf_obj *b)
{
    if (!b->rbuf) {
        b->rcap = b->buf_size > 0 ? b->buf_size : IO_DEFAULT_BUFFER_SIZE;
        b->rbuf = rt_alloc_atomic((size_t)b->rcap);
    }
    b->rpos = 0;
    b->rlen = buf_raw_read_into(b->raw, b->rbuf, b->rcap);
    return b->rlen;
}

static void buf_setup(rt_buf_obj *b, rt_val raw, rt_val writer_raw, int64_t bsz, int can_r, int can_w, int is_rw)
{
    if (bsz <= 0) rt_fail("ValueError", "buffer size must be strictly positive");
    if (can_r && !rt_val_truthy(rt_val_call_method(raw, "readable", NULL, 0))) io_unsupported("File or stream is not readable.");
    rt_val wraw = is_rw ? writer_raw : raw;
    if (can_w && !rt_val_truthy(rt_val_call_method(wraw, "writable", NULL, 0))) io_unsupported("File or stream is not writable.");
    b->raw = raw;
    b->writer_raw = writer_raw;
    b->buf_size = bsz;
    b->can_read = can_r;
    b->can_write = can_w;
    b->is_rwpair = is_rw;
    b->closed = 0;
    b->detached = 0;
    b->rpos = b->rlen = b->rcap = 0;
    b->wlen = b->wcap = 0;
    b->rbuf = NULL;
    b->wbuf = NULL;
    b->wrapper_tag = 0;
    io_set_inner_wrapper(raw, &b->hdr);
    if (is_rw) io_set_inner_wrapper(writer_raw, &b->hdr);
}

static rt_val bufr_init(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "__init__");
    buf_setup(b, a[1], rt_val_none(), io_int_arg(a[2], "BufferedReader()"), 1, 0, 0);
    return rt_val_none();
}

static rt_val bufw_init(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "__init__");
    buf_setup(b, a[1], rt_val_none(), io_int_arg(a[2], "BufferedWriter()"), 0, 1, 0);
    return rt_val_none();
}

static rt_val bufrnd_init(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "__init__");
    if (!rt_val_truthy(rt_val_call_method(a[1], "seekable", NULL, 0))) io_unsupported("File or stream is not seekable.");
    buf_setup(b, a[1], rt_val_none(), io_int_arg(a[2], "BufferedRandom()"), 1, 1, 0);
    return rt_val_none();
}

static rt_val bufrwp_init(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "__init__");
    buf_setup(b, a[1], a[2], io_int_arg(a[3], "BufferedRWPair()"), 1, 1, 1);
    return rt_val_none();
}

static int64_t buf_read_bytes(rt_buf_obj *b, unsigned char *dst, int64_t want, int only_one)
{
    buf_check_open(b);
    if (!b->can_read) io_unsupported("read");
    if (b->wlen > 0 && !b->is_rwpair) buf_flush_write(b);
    int64_t got = 0;
    while (got < want) {
        int64_t avail = b->rlen - b->rpos;
        if (avail > 0) {
            int64_t take = want - got;
            if (take > avail) take = avail;
            memcpy(dst + got, b->rbuf + b->rpos, (size_t)take);
            b->rpos += take;
            got += take;
            if (only_one) break;
            continue;
        }
        if (want - got >= b->buf_size) {
            int64_t r = buf_raw_read_into(b->raw, dst + got, want - got);
            if (r == 0) break;
            got += r;
            if (only_one) break;
        } else {
            if (buf_fill_read(b) == 0) break;
            if (only_one) {
                int64_t take = want - got;
                if (take > b->rlen) take = b->rlen;
                memcpy(dst + got, b->rbuf, (size_t)take);
                b->rpos = take;
                got += take;
                break;
            }
        }
    }
    return got;
}

static rt_val buf_read(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "read");
    if (n > 2) rt_fail_fmt("TypeError", "read expected at most 1 argument, got %lld", (long long)(n - 1));
    buf_check_open(b);
    if (!b->can_read) io_unsupported("read");
    if (b->wlen > 0 && !b->is_rwpair) buf_flush_write(b);
    int64_t sz = n > 1 ? io_size_arg(a[1]) : -1;
    if (sz < 0) {
        size_t mark = g_sb.len;
        if (b->rpos < b->rlen) {
            sb_put((const char *)(b->rbuf + b->rpos), (size_t)(b->rlen - b->rpos));
            b->rpos = b->rlen = 0;
        }
        unsigned char tmp[16384];
        for (;;) {
            int64_t got = buf_raw_read_into(b->raw, tmp, (int64_t)sizeof tmp);
            if (got == 0) break;
            sb_put((const char *)tmp, (size_t)got);
        }
        return by_take(RT_T_BYTES, mark);
    }
    if (sz == 0) return by_empty(RT_T_BYTES);
    rt_bytes *out = by_alloc(sz, sz);
    int64_t got = buf_read_bytes(b, out->p, sz, 0);
    out->len = got;
    out->p[got] = 0;
    return by_val(RT_T_BYTES, out);
}

static rt_val buf_read1(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "read1");
    if (n > 2) rt_fail_fmt("TypeError", "read1 expected at most 1 argument, got %lld", (long long)(n - 1));
    buf_check_open(b);
    if (!b->can_read) io_unsupported("read1");
    if (b->wlen > 0 && !b->is_rwpair) buf_flush_write(b);
    int64_t sz = n > 1 ? io_size_arg(a[1]) : -1;
    if (sz < 0) sz = b->buf_size;
    if (sz == 0) return by_empty(RT_T_BYTES);
    rt_bytes *out = by_alloc(sz, sz);
    int64_t got = buf_read_bytes(b, out->p, sz, 1);
    out->len = got;
    out->p[got] = 0;
    return by_val(RT_T_BYTES, out);
}

static rt_val buf_readinto(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "readinto");
    if (n != 2) rt_fail_fmt("TypeError", "readinto() takes exactly one argument (%lld given)", (long long)(n - 1));
    unsigned char *dst;
    int64_t cap;
    io_need_writable_buf(a[1], &dst, &cap);
    return rt_val_int(buf_read_bytes(b, dst, cap, 0));
}

static rt_val buf_readinto1(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "readinto1");
    if (n != 2) rt_fail_fmt("TypeError", "readinto1() takes exactly one argument (%lld given)", (long long)(n - 1));
    unsigned char *dst;
    int64_t cap;
    io_need_writable_buf(a[1], &dst, &cap);
    return rt_val_int(buf_read_bytes(b, dst, cap, 1));
}

static rt_val buf_peek(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "peek");
    if (n > 2) rt_fail_fmt("TypeError", "peek expected at most 1 argument, got %lld", (long long)(n - 1));
    buf_check_open(b);
    if (!b->can_read) io_unsupported("peek");
    if (b->wlen > 0 && !b->is_rwpair) buf_flush_write(b);
    if (b->rpos >= b->rlen) (void)buf_fill_read(b);
    return rt_bytes_from(b->rbuf + b->rpos, b->rlen - b->rpos);
}

static rt_val buf_readline(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "readline");
    if (n > 2) rt_fail_fmt("TypeError", "readline expected at most 1 argument, got %lld", (long long)(n - 1));
    buf_check_open(b);
    if (!b->can_read) io_unsupported("read");
    if (b->wlen > 0 && !b->is_rwpair) buf_flush_write(b);
    int64_t limit = n > 1 ? io_size_arg(a[1]) : -1;
    size_t mark = g_sb.len;
    int64_t got = 0;
    while (limit < 0 || got < limit) {
        if (b->rpos >= b->rlen) {
            if (buf_fill_read(b) == 0) break;
        }
        int64_t avail = b->rlen - b->rpos;
        int64_t max_scan = (limit >= 0 && limit - got < avail) ? (limit - got) : avail;
        const unsigned char *start = b->rbuf + b->rpos;
        const unsigned char *nl = memchr(start, '\n', (size_t)max_scan);
        int64_t take = nl ? (int64_t)(nl - start) + 1 : max_scan;
        sb_put((const char *)start, (size_t)take);
        b->rpos += take;
        got += take;
        if (nl) break;
    }
    return by_take(RT_T_BYTES, mark);
}

static rt_val buf_write(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "write");
    if (n != 2) rt_fail_fmt("TypeError", "write() takes exactly one argument (%lld given)", (long long)(n - 1));
    buf_check_open(b);
    if (!b->can_write) io_unsupported("write");
    const unsigned char *src;
    int64_t len;
    io_need_byteslike(a[1], &src, &len);
    if (b->rpos < b->rlen && !b->is_rwpair) buf_discard_read(b);
    if (len == 0) return rt_val_int(0);
    if (b->is_std_stdout && out_len > 0) out_flush();
    if (!b->wbuf) {
        b->wcap = b->buf_size > 0 ? b->buf_size : IO_DEFAULT_BUFFER_SIZE;
        b->wbuf = rt_alloc_atomic((size_t)b->wcap);
    }
    if (b->wlen + len > b->wcap) {
        buf_flush_write(b);
        if (len >= b->wcap) {
            buf_raw_write_all(b->is_rwpair ? b->writer_raw : b->raw, src, len);
            return rt_val_int(len);
        }
    }
    memcpy(b->wbuf + b->wlen, src, (size_t)len);
    b->wlen += len;
    if (b->is_std_stdout) io_stdout_dirty = 1;
    return rt_val_int(len);
}

static rt_val buf_flush(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "flush");
    if (n != 1) rt_fail_fmt("TypeError", "flush() takes no arguments (%lld given)", (long long)(n - 1));
    buf_check_open(b);
    buf_flush_write(b);
    rt_val target = b->is_rwpair ? b->writer_raw : b->raw;
    if (rt_val_is_obj(target) && rt_val_obj_ptr(target)->cls == &io_fileio_class) {
        rt_fileio_obj *f = (rt_fileio_obj *)rt_val_obj_ptr(target);
        if (f->fd == 1 || f->fd == 2) out_flush();
    } else {
        rt_val_call_method(target, "flush", NULL, 0);
    }
    return rt_val_none();
}

static rt_val buf_seek(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "seek");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "seek expected at most 2 arguments, got %lld", (long long)(n - 1));
    buf_check_open(b);
    if (b->is_rwpair) io_unsupported("BufferedRWPair object is not seekable");
    int64_t pos = io_int_arg(a[1], "seek()");
    int whence = n == 3 ? (int)io_int_arg(a[2], "seek()") : 0;
    if (whence < 0 || whence > 2) rt_fail_fmt("ValueError", "whence value %d unsupported", whence);
    buf_flush_write(b);
    if (whence == 1) pos -= (b->rlen - b->rpos);
    b->rpos = b->rlen = 0;
    return rt_val_int(buf_raw_seek(b->raw, pos, whence));
}

static rt_val buf_tell(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "tell");
    if (n != 1) rt_fail_fmt("TypeError", "tell() takes no arguments (%lld given)", (long long)(n - 1));
    buf_check_open(b);
    if (b->is_rwpair) io_unsupported("BufferedRWPair object is not seekable");
    int64_t base = buf_raw_tell(b->raw);
    return rt_val_int(base - (b->rlen - b->rpos) + b->wlen);
}

static rt_val buf_truncate(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "truncate");
    if (n > 2) rt_fail_fmt("TypeError", "truncate expected at most 1 argument, got %lld", (long long)(n - 1));
    buf_check_open(b);
    if (!b->can_write) io_unsupported("truncate");
    buf_flush_write(b);
    if (b->rpos < b->rlen) buf_discard_read(b);
    rt_val arg = n == 2 ? a[1] : rt_val_none();
    return rt_val_call_method(b->raw, "truncate", &arg, 1);
}

static rt_val buf_detach(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "detach");
    if (n != 1) rt_fail_fmt("TypeError", "detach() takes no arguments (%lld given)", (long long)(n - 1));
    buf_check_open(b);
    buf_flush_write(b);
    rt_val raw = b->raw;
    io_set_inner_wrapper(raw, NULL);
    b->raw = rt_val_none();
    b->detached = 1;
    return raw;
}

static void buf_close_impl(rt_buf_obj *b, int from_del)
{
    if (b->closed || b->detached) return;
    if (b->wrapper_tag) {
        uintptr_t tag = b->wrapper_tag;
        b->wrapper_tag = 0;
        io_flush_any_wrapper(tag);
    }
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        buf_flush_write(b);
        rt_try_pop(&t);
    } else {
        rt_val exc = rt_try_caught(&t);
        b->closed = 1;
        io_set_inner_wrapper(b->raw, NULL);
        if (!from_del) rt_raise_val(exc);
    }
    b->closed = 1;
    io_set_inner_wrapper(b->raw, NULL);
    if (b->is_rwpair) io_set_inner_wrapper(b->writer_raw, NULL);
    if (rt_val_is_obj(b->raw) && rt_val_obj_ptr(b->raw)->cls == &io_fileio_class) {
        fio_close_impl((rt_fileio_obj *)rt_val_obj_ptr(b->raw), from_del);
    } else if (!from_del && !rt_val_is_none(b->raw)) {
        rt_val_call_method(b->raw, "close", NULL, 0);
    }
    if (b->is_rwpair) {
        if (rt_val_is_obj(b->writer_raw) && rt_val_obj_ptr(b->writer_raw)->cls == &io_fileio_class) {
            fio_close_impl((rt_fileio_obj *)rt_val_obj_ptr(b->writer_raw), from_del);
        } else if (!from_del && !rt_val_is_none(b->writer_raw)) {
            rt_val_call_method(b->writer_raw, "close", NULL, 0);
        }
    }
}

static rt_val buf_close(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "close");
    if (n != 1) rt_fail_fmt("TypeError", "close() takes no arguments (%lld given)", (long long)(n - 1));
    buf_close_impl(b, 0);
    return rt_val_none();
}

static rt_val buf_del(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "__del__");
    buf_close_impl(b, 1);
    return rt_val_none();
}

static rt_val buf_fileno(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "fileno");
    buf_check_open(b);
    return rt_val_call_method(b->raw, "fileno", NULL, 0);
}

static rt_val buf_isatty(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "isatty");
    buf_check_open(b);
    return rt_val_call_method(b->raw, "isatty", NULL, 0);
}

static rt_val buf_readable(rt_val *a, int64_t n) { rt_buf_obj *b = buf_self(a, n, "readable"); buf_check_open(b); return rt_val_bool(b->can_read); }
static rt_val buf_writable(rt_val *a, int64_t n) { rt_buf_obj *b = buf_self(a, n, "writable"); buf_check_open(b); return rt_val_bool(b->can_write); }
static rt_val buf_seekable(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "seekable");
    buf_check_open(b);
    if (b->is_rwpair) return rt_val_bool(0);
    return rt_val_call_method(b->raw, "seekable", NULL, 0);
}

static rt_val buf_closed_get(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "closed");
    if (b->closed || b->detached) return rt_val_bool(1);
    return rt_val_getattr_default(b->raw, rt_name_c("closed"), rt_val_bool(0));
}

static rt_val buf_raw_get(rt_val *a, int64_t n) { return buf_self(a, n, "raw")->raw; }
static rt_val buf_name_get(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "name");
    if (b->detached) rt_fail("ValueError", "raw stream has been detached");
    return rt_val_getattr(b->raw, rt_name_c("name"));
}
static rt_val buf_mode_get(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "mode");
    if (b->detached) rt_fail("ValueError", "raw stream has been detached");
    return rt_val_getattr(b->raw, rt_name_c("mode"));
}

static rt_val buf_repr(rt_val *a, int64_t n)
{
    rt_buf_obj *b = buf_self(a, n, "__repr__");
    size_t mark = g_sb.len;
    sb_puts("<_io.");
    sb_puts(b->hdr.cls->name);
    if (!b->detached) {
        rt_val nm = rt_val_getattr_default(b->raw, rt_name_c("name"), rt_val_none());
        if (!rt_val_is_none(nm)) {
            sb_puts(" name=");
            rt_str nr = rt_val_repr(nm);
            sb_put(nr.p, (size_t)nr.len);
        }
    }
    sb_putc('>');
    return rt_val_str(sb_take(mark));
}

/* ---------- BytesIO ---------- */

static rt_bytesio_obj *bio_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &io_bytesio_class))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a '_io.BytesIO' object", meth);
    return (rt_bytesio_obj *)rt_val_obj_ptr(a[0]);
}

static void bio_check_open(const rt_bytesio_obj *b)
{
    if (b->closed) rt_fail("ValueError", "I/O operation on closed file.");
}

static void bio_ensure(rt_bytesio_obj *b, int64_t need)
{
    if (need <= b->cap) return;
    int64_t nc = b->cap ? b->cap * 2 : 64;
    while (nc < need) nc *= 2;
    unsigned char *nb = rt_alloc_atomic((size_t)nc);
    if (b->len > 0) memcpy(nb, b->buf, (size_t)b->len);
    b->buf = nb;
    b->cap = nc;
}

static rt_val bio_init(rt_val *a, int64_t n)
{
    rt_bytesio_obj *b = bio_self(a, n, "__init__");
    b->buf = NULL;
    b->len = b->cap = b->pos = 0;
    b->closed = 0;
    if (!rt_val_is_none(a[1])) {
        const unsigned char *src;
        int64_t len;
        io_need_byteslike(a[1], &src, &len);
        if (len > 0) {
            bio_ensure(b, len);
            memcpy(b->buf, src, (size_t)len);
            b->len = len;
        }
    }
    return rt_val_none();
}

static rt_val bio_getvalue(rt_val *a, int64_t n)
{
    rt_bytesio_obj *b = bio_self(a, n, "getvalue");
    if (n != 1) rt_fail_fmt("TypeError", "getvalue() takes no arguments (%lld given)", (long long)(n - 1));
    bio_check_open(b);
    return b->len > 0 ? rt_bytes_from(b->buf, b->len) : by_empty(RT_T_BYTES);
}

static rt_val bio_getbuffer(rt_val *a, int64_t n)
{
    rt_bytesio_obj *b = bio_self(a, n, "getbuffer");
    if (n != 1) rt_fail_fmt("TypeError", "getbuffer() takes no arguments (%lld given)", (long long)(n - 1));
    bio_check_open(b);
    rt_bytes *mv = rt_alloc(sizeof *mv);
    mv->p = b->buf ? b->buf : (unsigned char *)"";
    mv->len = b->len;
    mv->cap = b->cap;
    mv->ro = 0;
    mv->stride = 1;
    return by_val(RT_T_MEMVIEW, mv);
}

static rt_val bio_read(rt_val *a, int64_t n)
{
    rt_bytesio_obj *b = bio_self(a, n, "read");
    if (n > 2) rt_fail_fmt("TypeError", "read expected at most 1 argument, got %lld", (long long)(n - 1));
    bio_check_open(b);
    int64_t sz = n > 1 ? io_size_arg(a[1]) : -1;
    if (b->pos >= b->len || sz == 0) return by_empty(RT_T_BYTES);
    int64_t avail = b->len - b->pos;
    int64_t take = (sz < 0 || sz > avail) ? avail : sz;
    rt_val res = rt_bytes_from(b->buf + b->pos, take);
    b->pos += take;
    return res;
}

static rt_val bio_readline(rt_val *a, int64_t n)
{
    rt_bytesio_obj *b = bio_self(a, n, "readline");
    if (n > 2) rt_fail_fmt("TypeError", "readline expected at most 1 argument, got %lld", (long long)(n - 1));
    bio_check_open(b);
    int64_t sz = n > 1 ? io_size_arg(a[1]) : -1;
    if (b->pos >= b->len || sz == 0) return by_empty(RT_T_BYTES);
    int64_t avail = b->len - b->pos;
    int64_t max_scan = (sz >= 0 && sz < avail) ? sz : avail;
    const unsigned char *start = b->buf + b->pos;
    const unsigned char *nl = memchr(start, '\n', (size_t)max_scan);
    int64_t take = nl ? (int64_t)(nl - start) + 1 : max_scan;
    rt_val res = rt_bytes_from(start, take);
    b->pos += take;
    return res;
}

static rt_val bio_readinto(rt_val *a, int64_t n)
{
    rt_bytesio_obj *b = bio_self(a, n, "readinto");
    if (n != 2) rt_fail_fmt("TypeError", "readinto() takes exactly one argument (%lld given)", (long long)(n - 1));
    bio_check_open(b);
    unsigned char *dst;
    int64_t cap;
    io_need_writable_buf(a[1], &dst, &cap);
    if (b->pos >= b->len || cap == 0) return rt_val_int(0);
    int64_t take = b->len - b->pos;
    if (take > cap) take = cap;
    memcpy(dst, b->buf + b->pos, (size_t)take);
    b->pos += take;
    return rt_val_int(take);
}

static rt_val bio_write(rt_val *a, int64_t n)
{
    rt_bytesio_obj *b = bio_self(a, n, "write");
    if (n != 2) rt_fail_fmt("TypeError", "write() takes exactly one argument (%lld given)", (long long)(n - 1));
    bio_check_open(b);
    const unsigned char *src;
    int64_t len;
    io_need_byteslike(a[1], &src, &len);
    if (len == 0) return rt_val_int(0);
    int64_t end = b->pos + len;
    bio_ensure(b, end);
    if (b->pos > b->len) memset(b->buf + b->len, 0, (size_t)(b->pos - b->len));
    memcpy(b->buf + b->pos, src, (size_t)len);
    b->pos = end;
    if (end > b->len) b->len = end;
    return rt_val_int(len);
}

static rt_val bio_seek(rt_val *a, int64_t n)
{
    rt_bytesio_obj *b = bio_self(a, n, "seek");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "seek expected at most 2 arguments, got %lld", (long long)(n - 1));
    bio_check_open(b);
    int64_t pos = io_int_arg(a[1], "seek()");
    int whence = n == 3 ? (int)io_int_arg(a[2], "seek()") : 0;
    int64_t target;
    if (whence == 0) {
        if (pos < 0) rt_fail_fmt("ValueError", "negative seek value %lld", (long long)pos);
        target = pos;
    } else if (whence == 1) {
        target = b->pos + pos;
        if (target < 0) target = 0;
    } else if (whence == 2) {
        target = b->len + pos;
        if (target < 0) target = 0;
    } else {
        rt_fail("ValueError", "invalid whence value");
    }
    b->pos = target;
    return rt_val_int(b->pos);
}

static rt_val bio_tell(rt_val *a, int64_t n)
{
    rt_bytesio_obj *b = bio_self(a, n, "tell");
    bio_check_open(b);
    return rt_val_int(b->pos);
}

static rt_val bio_truncate(rt_val *a, int64_t n)
{
    rt_bytesio_obj *b = bio_self(a, n, "truncate");
    if (n > 2) rt_fail_fmt("TypeError", "truncate expected at most 1 argument, got %lld", (long long)(n - 1));
    bio_check_open(b);
    int64_t sz = (n == 2 && !rt_val_is_none(a[1])) ? io_int_arg(a[1], "truncate()") : b->pos;
    if (sz < 0) rt_fail_fmt("ValueError", "negative size value %lld", (long long)sz);
    if (sz < b->len) b->len = sz;
    return rt_val_int(sz);
}

static rt_val bio_flush(rt_val *a, int64_t n) { bio_check_open(bio_self(a, n, "flush")); return rt_val_none(); }
static rt_val bio_close(rt_val *a, int64_t n) { rt_bytesio_obj *b = bio_self(a, n, "close"); b->closed = 1; b->buf = NULL; b->len = b->cap = b->pos = 0; return rt_val_none(); }
static rt_val bio_true_open(rt_val *a, int64_t n) { bio_check_open(bio_self(a, n, "readable")); return rt_val_bool(1); }
static rt_val bio_isatty(rt_val *a, int64_t n) { bio_check_open(bio_self(a, n, "isatty")); return rt_val_bool(0); }
static rt_val bio_closed_get(rt_val *a, int64_t n) { return rt_val_bool(bio_self(a, n, "closed")->closed); }

/* ---------- newline helpers shared by TextIOWrapper, StringIO, IncrementalNewlineDecoder ---------- */

static int io_parse_newline(rt_val nl)
{
    if (rt_val_is_none(nl)) return 0;
    if (!rt_val_is_str(nl)) rt_fail_fmt("TypeError", "newline must be str or None, not %s", tag_name(nl));
    rt_str s = *rt_val_str_ptr(nl);
    if (s.len == 0) return 1;
    if (s.len == 1 && s.p[0] == '\n') return 2;
    if (s.len == 1 && s.p[0] == '\r') return 3;
    if (s.len == 2 && s.p[0] == '\r' && s.p[1] == '\n') return 4;
    rt_fail_fmt("ValueError", "illegal newline value: '%.*s'", (int)s.len, s.p);
}

static rt_val io_newlines_val(int mask)
{
    if (mask == 0) return rt_val_none();
    int cnt = ((mask & 1) ? 1 : 0) + ((mask & 2) ? 1 : 0) + ((mask & 4) ? 1 : 0);
    if (cnt == 1) {
        if (mask & 1) return sys_cstr("\r");
        if (mask & 2) return sys_cstr("\n");
        return sys_cstr("\r\n");
    }
    rt_tuple *t = rt_tuple_new(cnt);
    int k = 0;
    if (mask & 1) t->items[k++] = sys_cstr("\r");
    if (mask & 2) t->items[k++] = sys_cstr("\n");
    if (mask & 4) t->items[k++] = sys_cstr("\r\n");
    return rt_val_tuple(t);
}

/* Translate universal newlines for a chunk; updates *pending_cr and *seen_nl. Returns new string in g_sb starting at mark. */
static rt_str io_nl_decode_chunk(const char *src, int64_t len, int translate, int *pending_cr, int *seen_nl, int is_final)
{
    size_t mark = g_sb.len;
    int64_t i = 0;
    if (*pending_cr) {
        *pending_cr = 0;
        if (i < len && src[i] == '\n') {
            *seen_nl |= 4;
            if (translate) sb_putc('\n');
            else sb_put("\r\n", 2);
            i++;
        } else {
            *seen_nl |= 1;
            sb_putc(translate ? '\n' : '\r');
        }
    }
    for (; i < len; i++) {
        char c = src[i];
        if (c == '\r') {
            if (i + 1 < len) {
                if (src[i + 1] == '\n') {
                    *seen_nl |= 4;
                    if (translate) sb_putc('\n');
                    else sb_put("\r\n", 2);
                    i++;
                } else {
                    *seen_nl |= 1;
                    sb_putc(translate ? '\n' : '\r');
                }
            } else if (is_final) {
                *seen_nl |= 1;
                sb_putc(translate ? '\n' : '\r');
            } else {
                *pending_cr = 1;
            }
        } else if (c == '\n') {
            *seen_nl |= 2;
            sb_putc('\n');
        } else {
            sb_putc(c);
        }
    }
    return sb_take(mark);
}

static rt_str io_nl_encode_write(rt_str s, int nl_mode)
{
    if (nl_mode != 3 && nl_mode != 4) return s;
    if (!memchr(s.p, '\n', (size_t)s.len)) return s;
    size_t mark = g_sb.len;
    for (int64_t i = 0; i < s.len; i++) {
        if (s.p[i] == '\n') {
            if (nl_mode == 3) sb_putc('\r');
            else sb_put("\r\n", 2);
        } else {
            sb_putc(s.p[i]);
        }
    }
    return sb_take(mark);
}

/* ---------- TextIOWrapper ---------- */

static rt_textio_obj *tio_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &io_textio_class))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a '_io.TextIOWrapper' object", meth);
    return (rt_textio_obj *)rt_val_obj_ptr(a[0]);
}

static void tio_check_open(const rt_textio_obj *t)
{
    if (t->detached) rt_fail("ValueError", "underlying buffer has been detached");
    if (t->closed) rt_fail("ValueError", "I/O operation on closed file.");
    rt_val bc = rt_val_getattr_default(t->buffer, rt_name_c("closed"), rt_val_bool(0));
    if (rt_val_truthy(bc)) rt_fail("ValueError", "I/O operation on closed file.");
}

static void tio_reset_read(rt_textio_obj *t)
{
    t->dpos = t->dlen = 0;
    t->pending_len = 0;
    t->pending_cr = 0;
}

static void tio_dbuf_append(rt_textio_obj *t, const char *p, int64_t len)
{
    if (len <= 0) return;
    if (t->dpos > 0 && t->dpos == t->dlen) t->dpos = t->dlen = 0;
    if (t->dlen + len > t->dcap) {
        int64_t live = t->dlen - t->dpos;
        if (t->dpos > 0 && live + len <= t->dcap) {
            memmove(t->dbuf, t->dbuf + t->dpos, (size_t)live);
            t->dpos = 0;
            t->dlen = live;
        } else {
            int64_t nc = t->dcap ? t->dcap * 2 : 8192;
            while (nc < live + len) nc *= 2;
            char *nb = rt_alloc_atomic((size_t)nc);
            if (live > 0) memcpy(nb, t->dbuf + t->dpos, (size_t)live);
            t->dbuf = nb;
            t->dpos = 0;
            t->dlen = live;
            t->dcap = nc;
        }
    }
    memcpy(t->dbuf + t->dlen, p, (size_t)len);
    t->dlen += len;
}

/* Split trailing incomplete UTF-8 sequence into t->pending so incremental reads across chunk boundaries decode cleanly. */
static int64_t tio_utf8_split_incomplete(const unsigned char *p, int64_t len, unsigned char pending[4], int *pending_len)
{
    *pending_len = 0;
    if (len == 0) return 0;
    int back = 0;
    while (back < 3 && back < len && (p[len - 1 - back] & 0xC0) == 0x80) back++;
    if (back >= len) return len;
    unsigned char lead = p[len - 1 - back];
    int need = 1;
    if (lead < 0x80) need = 1;
    else if (lead >= 0xC2 && lead < 0xE0) need = 2;
    else if (lead >= 0xE0 && lead < 0xF0) need = 3;
    else if (lead >= 0xF0 && lead < 0xF5) need = 4;
    else return len;
    int have = back + 1;
    if (have < need) {
        *pending_len = have;
        memcpy(pending, p + (len - have), (size_t)have);
        return len - have;
    }
    return len;
}

/* Pull one chunk from underlying buffer into t->dbuf. Returns 1 if any decoded bytes were added, 0 on EOF. */
static int tio_read_chunk(rt_textio_obj *t)
{
    rt_val sz = rt_val_int(8192);
    rt_val raw_b;
    if (rt_val_is_obj(t->buffer) &&
        (rt_val_obj_ptr(t->buffer)->cls == &io_bufreader_class || rt_val_obj_ptr(t->buffer)->cls == &io_bufrandom_class || rt_val_obj_ptr(t->buffer)->cls == &io_bufrwpair_class)) {
        rt_val ra[2] = { t->buffer, sz };
        raw_b = buf_read1(ra, 2);
    } else {
        rt_val fn = rt_val_getattr_default(t->buffer, rt_name_c("read1"), rt_val_none());
        if (!rt_val_is_none(fn)) raw_b = rt_val_call(fn, &sz, 1);
        else raw_b = rt_val_call_method(t->buffer, "read", &sz, 1);
    }
    const unsigned char *p;
    int64_t len;
    io_need_byteslike(raw_b, &p, &len);
    int is_eof = (len == 0);

    const unsigned char *buf = p;
    int64_t total = len;
    if (t->pending_len > 0) {
        unsigned char *comb = rt_alloc_atomic((size_t)(t->pending_len + len));
        memcpy(comb, t->pending, (size_t)t->pending_len);
        if (len > 0) memcpy(comb + t->pending_len, p, (size_t)len);
        buf = comb;
        total = t->pending_len + len;
        t->pending_len = 0;
    }

    if (total == 0) {
        if (t->pending_cr && (t->nl_mode == 0 || t->nl_mode == 1)) {
            rt_str fin = io_nl_decode_chunk("", 0, t->nl_mode == 0, &t->pending_cr, &t->seen_nl, 1);
            tio_dbuf_append(t, fin.p, fin.len);
            return fin.len > 0;
        }
        return 0;
    }

    int64_t dec_len = total;
    if (!is_eof && (t->codec_kind == CK_UTF8 || t->codec_kind == CK_UTF8SIG)) {
        dec_len = tio_utf8_split_incomplete(buf, total, t->pending, &t->pending_len);
    } else if (!is_eof && t->codec_kind == CK_UTF16 && (total & 1)) {
        t->pending[0] = buf[total - 1];
        t->pending_len = 1;
        dec_len = total - 1;
    } else if (!is_eof && t->codec_kind == CK_UTF32 && (total & 3)) {
        int rem = (int)(total & 3);
        memcpy(t->pending, buf + total - rem, (size_t)rem);
        t->pending_len = rem;
        dec_len = total - rem;
    }

    if (dec_len == 0) return is_eof ? 0 : tio_read_chunk(t);

    /* For utf-8-sig, only strip the BOM on the very first read chunk. */
    rt_val enc_use = t->encoding_val;
    if (t->codec_kind == CK_UTF8SIG) {
        if (t->bom_read) enc_use = sys_cstr("utf-8");
        else t->bom_read = 1;
    }
    rt_val dargs[2] = { enc_use, t->errors_val };
    rt_val dec = by_decode(buf, dec_len, dargs, 2, "decode");
    rt_str s = *rt_val_str_ptr(dec);
    if (t->nl_mode == 0 || t->nl_mode == 1) {
        s = io_nl_decode_chunk(s.p, s.len, t->nl_mode == 0, &t->pending_cr, &t->seen_nl, is_eof);
    }
    tio_dbuf_append(t, s.p, s.len);
    if (t->dlen == t->dpos && !is_eof) return tio_read_chunk(t);
    return t->dlen > t->dpos;
}

static rt_val tio_init(rt_val *a, int64_t n)
{
    rt_textio_obj *t = tio_self(a, n, "__init__");
    rt_val buffer = a[1], enc = a[2], errs = a[3], nl = a[4], lb = a[5], wt = a[6];
    if (rt_val_is_none(enc)) enc = sys_cstr("utf-8");
    if (rt_val_is_none(errs)) errs = sys_cstr("strict");
    const char *canon;
    int ck = by_codec(enc, "TextIOWrapper", &canon);
    int eh = by_handler(errs, "TextIOWrapper");
    if (eh == EH_UNKNOWN) by_unknown_handler(errs);
    int nlm = io_parse_newline(nl);

    t->buffer = buffer;
    t->encoding_val = enc;
    t->errors_val = errs;
    t->mode_val = rt_val_none();
    t->codec_kind = ck;
    t->nl_mode = nlm;
    t->seen_nl = 0;
    t->line_buffering = rt_val_truthy(lb) ? 1 : 0;
    t->write_through = rt_val_truthy(wt) ? 1 : 0;
    t->closed = 0;
    t->detached = 0;
    t->bom_read = 0;
    t->bom_written = 0;
    t->pending_cr = 0;
    t->pending_len = 0;
    t->dbuf = NULL;
    t->dpos = t->dlen = t->dcap = 0;
    io_set_inner_wrapper(buffer, &t->hdr);
    return rt_val_none();
}

static rt_val tio_read(rt_val *a, int64_t n)
{
    rt_textio_obj *t = tio_self(a, n, "read");
    if (n > 2) rt_fail_fmt("TypeError", "read expected at most 1 argument, got %lld", (long long)(n - 1));
    tio_check_open(t);
    if (!rt_val_truthy(rt_val_call_method(t->buffer, "readable", NULL, 0))) io_unsupported("not readable");
    int64_t limit = n > 1 ? io_size_arg(a[1]) : -1;
    if (limit == 0) return rt_val_str(RT_STR(""));
    size_t mark = g_sb.len;
    if (limit < 0) {
        if (t->dpos < t->dlen) {
            sb_put(t->dbuf + t->dpos, (size_t)(t->dlen - t->dpos));
            t->dpos = t->dlen = 0;
        }
        while (tio_read_chunk(t)) {
            sb_put(t->dbuf + t->dpos, (size_t)(t->dlen - t->dpos));
            t->dpos = t->dlen = 0;
        }
        return rt_val_str(sb_take(mark));
    }
    int64_t got_cp = 0;
    while (got_cp < limit) {
        if (t->dpos >= t->dlen) {
            if (!tio_read_chunk(t)) break;
        }
        int64_t start = t->dpos;
        while (t->dpos < t->dlen && got_cp < limit) {
            int step;
            (void)u8_decode((const unsigned char *)t->dbuf + t->dpos, &step);
            t->dpos += step;
            got_cp++;
        }
        sb_put(t->dbuf + start, (size_t)(t->dpos - start));
    }
    return rt_val_str(sb_take(mark));
}

static rt_val tio_readline(rt_val *a, int64_t n)
{
    rt_textio_obj *t = tio_self(a, n, "readline");
    if (n > 2) rt_fail_fmt("TypeError", "readline expected at most 1 argument, got %lld", (long long)(n - 1));
    tio_check_open(t);
    if (!rt_val_truthy(rt_val_call_method(t->buffer, "readable", NULL, 0))) io_unsupported("not readable");
    int64_t limit = n > 1 ? io_size_arg(a[1]) : -1;
    if (limit == 0) return rt_val_str(RT_STR(""));
    size_t mark = g_sb.len;
    int64_t got_cp = 0;
    int done = 0;
    while (!done && (limit < 0 || got_cp < limit)) {
        if (t->dpos >= t->dlen) {
            if (!tio_read_chunk(t)) break;
        }
        int64_t start = t->dpos;
        while (t->dpos < t->dlen && (limit < 0 || got_cp < limit)) {
            unsigned char c = (unsigned char)t->dbuf[t->dpos];
            int step;
            (void)u8_decode((const unsigned char *)t->dbuf + t->dpos, &step);
            t->dpos += step;
            got_cp++;
            if (t->nl_mode == 0 || t->nl_mode == 2) {
                if (c == '\n') { done = 1; break; }
            } else if (t->nl_mode == 3) {
                if (c == '\r') { done = 1; break; }
            } else if (t->nl_mode == 1) {
                if (c == '\n') { done = 1; break; }
                if (c == '\r') {
                    if (t->dpos < t->dlen && t->dbuf[t->dpos] == '\n') {
                        if (limit < 0 || got_cp < limit) { t->dpos++; got_cp++; }
                    }
                    done = 1;
                    break;
                }
            } else if (t->nl_mode == 4) {
                if (c == '\n' && (g_sb.len > mark || t->dpos - start >= 2)) {
                    char prev = (t->dpos - start >= 2) ? t->dbuf[t->dpos - 2] : g_sb.p[g_sb.len - 1];
                    if (prev == '\r') { done = 1; break; }
                }
            }
        }
        sb_put(t->dbuf + start, (size_t)(t->dpos - start));
    }
    return rt_val_str(sb_take(mark));
}

static rt_val tio_write(rt_val *a, int64_t n)
{
    rt_textio_obj *t = tio_self(a, n, "write");
    if (n != 2) rt_fail_fmt("TypeError", "write() takes exactly one argument (%lld given)", (long long)(n - 1));
    tio_check_open(t);
    if (!rt_val_is_str(a[1])) rt_fail_fmt("TypeError", "write() argument must be str, not %s", tag_name(a[1]));
    if (!rt_val_truthy(rt_val_call_method(t->buffer, "writable", NULL, 0))) io_unsupported("not writable");
    rt_str orig = *rt_val_str_ptr(a[1]);
    int64_t nchars = rt_str_len(orig);
    rt_str s = io_nl_encode_write(orig, t->nl_mode);
    rt_val enc_use = t->encoding_val;
    if (t->codec_kind == CK_UTF8SIG) {
        if (t->bom_written) enc_use = sys_cstr("utf-8");
        else t->bom_written = 1;
    }
    rt_val eargs[2] = { enc_use, t->errors_val };
    rt_val encoded = rt_str_encode(s, eargs, 2);
    if (t->dpos < t->dlen || t->pending_len > 0) tio_reset_read(t);
    if (rt_val_bytes_ptr(encoded)->len > 0) rt_val_call_method(t->buffer, "write", &encoded, 1);
    if (t->write_through || (t->line_buffering && (memchr(orig.p, '\n', (size_t)orig.len) || memchr(orig.p, '\r', (size_t)orig.len)))) {
        rt_val_call_method(t->buffer, "flush", NULL, 0);
    }
    return rt_val_int(nchars);
}

static rt_val tio_flush(rt_val *a, int64_t n)
{
    rt_textio_obj *t = tio_self(a, n, "flush");
    if (n != 1) rt_fail_fmt("TypeError", "flush() takes no arguments (%lld given)", (long long)(n - 1));
    tio_check_open(t);
    rt_val_call_method(t->buffer, "flush", NULL, 0);
    return rt_val_none();
}

static rt_val tio_seek(rt_val *a, int64_t n)
{
    rt_textio_obj *t = tio_self(a, n, "seek");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "seek expected at most 2 arguments, got %lld", (long long)(n - 1));
    tio_check_open(t);
    int64_t cookie = io_int_arg(a[1], "seek()");
    int whence = n == 3 ? (int)io_int_arg(a[2], "seek()") : 0;
    if (whence == 1) {
        if (cookie != 0) io_unsupported("can't do nonzero cur-relative seeks");
        return rt_val_call_method(a[0], "tell", NULL, 0);
    }
    if (whence == 2) {
        if (cookie != 0) io_unsupported("can't do nonzero end-relative seeks");
        rt_val_call_method(t->buffer, "flush", NULL, 0);
        tio_reset_read(t);
        rt_val sargs[2] = { rt_val_int(0), rt_val_int(2) };
        return rt_val_call_method(t->buffer, "seek", sargs, 2);
    }
    if (whence != 0) rt_fail_fmt("ValueError", "invalid whence (%d, should be 0, 1 or 2)", whence);
    if (cookie < 0) rt_fail_fmt("ValueError", "negative seek position %lld", (long long)cookie);
    rt_val_call_method(t->buffer, "flush", NULL, 0);
    tio_reset_read(t);
    if (cookie == 0) { t->bom_read = 0; t->bom_written = 0; }
    rt_val sargs[2] = { rt_val_int(cookie), rt_val_int(0) };
    return rt_val_call_method(t->buffer, "seek", sargs, 2);
}

static rt_val tio_tell(rt_val *a, int64_t n)
{
    rt_textio_obj *t = tio_self(a, n, "tell");
    if (n != 1) rt_fail_fmt("TypeError", "tell() takes no arguments (%lld given)", (long long)(n - 1));
    tio_check_open(t);
    int64_t raw_pos = io_int_arg(rt_val_call_method(t->buffer, "tell", NULL, 0), "tell()");
    int64_t back = t->pending_len;
    if (t->dpos < t->dlen) {
        rt_str rem = { t->dbuf + t->dpos, t->dlen - t->dpos };
        if (t->codec_kind == CK_UTF8 || t->codec_kind == CK_UTF8SIG || t->codec_kind == CK_ASCII) {
            back += rem.len;
        } else {
            rt_val eargs[2] = { t->encoding_val, t->errors_val };
            rt_val enc = rt_str_encode(rem, eargs, 2);
            back += rt_val_bytes_ptr(enc)->len;
        }
    }
    if (raw_pos >= back) raw_pos -= back;
    return rt_val_int(raw_pos);
}

static rt_val tio_truncate(rt_val *a, int64_t n)
{
    rt_textio_obj *t = tio_self(a, n, "truncate");
    if (n > 2) rt_fail_fmt("TypeError", "truncate expected at most 1 argument, got %lld", (long long)(n - 1));
    tio_check_open(t);
    rt_val_call_method(t->buffer, "flush", NULL, 0);
    rt_val pos_v = (n == 2 && !rt_val_is_none(a[1])) ? a[1] : tio_tell(a, 1);
    rt_val sargs[2] = { pos_v, rt_val_int(0) };
    tio_reset_read(t);
    rt_val_call_method(t->buffer, "seek", sargs, 2);
    return rt_val_call_method(t->buffer, "truncate", &pos_v, 1);
}

static rt_val tio_detach(rt_val *a, int64_t n)
{
    rt_textio_obj *t = tio_self(a, n, "detach");
    if (n != 1) rt_fail_fmt("TypeError", "detach() takes no arguments (%lld given)", (long long)(n - 1));
    tio_check_open(t);
    rt_val_call_method(t->buffer, "flush", NULL, 0);
    rt_val buf = t->buffer;
    io_set_inner_wrapper(buf, NULL);
    if (rt_val_is_obj(buf) && (rt_val_obj_ptr(buf)->cls == &io_bufwriter_class || rt_val_obj_ptr(buf)->cls == &io_bufrandom_class || rt_val_obj_ptr(buf)->cls == &io_bufrwpair_class))
        ((rt_buf_obj *)rt_val_obj_ptr(buf))->is_std_stdout = 0;
    t->buffer = rt_val_none();
    t->detached = 1;
    return buf;
}

static void tio_close_impl(rt_textio_obj *t, int from_del)
{
    if (t->closed || t->detached) return;
    t->closed = 1;
    io_set_inner_wrapper(t->buffer, NULL);
    if (rt_val_is_obj(t->buffer) &&
        (rt_val_obj_ptr(t->buffer)->cls == &io_bufreader_class || rt_val_obj_ptr(t->buffer)->cls == &io_bufwriter_class ||
         rt_val_obj_ptr(t->buffer)->cls == &io_bufrandom_class || rt_val_obj_ptr(t->buffer)->cls == &io_bufrwpair_class)) {
        buf_close_impl((rt_buf_obj *)rt_val_obj_ptr(t->buffer), from_del);
    } else if (!from_del && !rt_val_is_none(t->buffer)) {
        rt_val_call_method(t->buffer, "close", NULL, 0);
    }
}

static rt_val tio_close(rt_val *a, int64_t n)
{
    rt_textio_obj *t = tio_self(a, n, "close");
    if (n != 1) rt_fail_fmt("TypeError", "close() takes no arguments (%lld given)", (long long)(n - 1));
    tio_close_impl(t, 0);
    return rt_val_none();
}

static rt_val tio_del(rt_val *a, int64_t n)
{
    rt_textio_obj *t = tio_self(a, n, "__del__");
    tio_close_impl(t, 1);
    return rt_val_none();
}

static rt_val tio_reconfigure(rt_val *a, int64_t n)
{
    rt_textio_obj *t = tio_self(a, n, "reconfigure");
    tio_check_open(t);
    rt_val_call_method(t->buffer, "flush", NULL, 0);
    if (!rt_val_is_none(a[1])) {
        const char *canon;
        t->codec_kind = by_codec(a[1], "reconfigure", &canon);
        t->encoding_val = a[1];
    }
    if (!rt_val_is_none(a[2])) {
        int eh = by_handler(a[2], "reconfigure");
        if (eh == EH_UNKNOWN) by_unknown_handler(a[2]);
        t->errors_val = a[2];
    }
    if (!rt_val_is_dummy(a[3])) t->nl_mode = io_parse_newline(a[3]);
    if (!rt_val_is_none(a[4])) t->line_buffering = rt_val_truthy(a[4]) ? 1 : 0;
    if (!rt_val_is_none(a[5])) t->write_through = rt_val_truthy(a[5]) ? 1 : 0;
    return rt_val_none();
}

static rt_val tio_fileno(rt_val *a, int64_t n) { rt_textio_obj *t = tio_self(a, n, "fileno"); tio_check_open(t); return rt_val_call_method(t->buffer, "fileno", NULL, 0); }
static rt_val tio_isatty(rt_val *a, int64_t n) { rt_textio_obj *t = tio_self(a, n, "isatty"); tio_check_open(t); return rt_val_call_method(t->buffer, "isatty", NULL, 0); }
static rt_val tio_readable(rt_val *a, int64_t n) { rt_textio_obj *t = tio_self(a, n, "readable"); tio_check_open(t); return rt_val_call_method(t->buffer, "readable", NULL, 0); }
static rt_val tio_writable(rt_val *a, int64_t n) { rt_textio_obj *t = tio_self(a, n, "writable"); tio_check_open(t); return rt_val_call_method(t->buffer, "writable", NULL, 0); }
static rt_val tio_seekable(rt_val *a, int64_t n) { rt_textio_obj *t = tio_self(a, n, "seekable"); tio_check_open(t); return rt_val_call_method(t->buffer, "seekable", NULL, 0); }

static rt_val tio_buffer_get(rt_val *a, int64_t n) { return tio_self(a, n, "buffer")->buffer; }
static rt_val tio_encoding_get(rt_val *a, int64_t n) { return tio_self(a, n, "encoding")->encoding_val; }
static rt_val tio_errors_get(rt_val *a, int64_t n) { return tio_self(a, n, "errors")->errors_val; }
static rt_val tio_newlines_get(rt_val *a, int64_t n) { return io_newlines_val(tio_self(a, n, "newlines")->seen_nl); }
static rt_val tio_lb_get(rt_val *a, int64_t n) { return rt_val_bool(tio_self(a, n, "line_buffering")->line_buffering); }
static rt_val tio_wt_get(rt_val *a, int64_t n) { return rt_val_bool(tio_self(a, n, "write_through")->write_through); }

static rt_val tio_closed_get(rt_val *a, int64_t n)
{
    rt_textio_obj *t = tio_self(a, n, "closed");
    if (t->closed || t->detached) return rt_val_bool(1);
    return rt_val_getattr_default(t->buffer, rt_name_c("closed"), rt_val_bool(0));
}

static rt_val tio_name_get(rt_val *a, int64_t n)
{
    rt_textio_obj *t = tio_self(a, n, "name");
    if (t->detached) rt_fail("ValueError", "underlying buffer has been detached");
    return rt_val_getattr(t->buffer, rt_name_c("name"));
}

static rt_val tio_mode_get(rt_val *a, int64_t n)
{
    rt_textio_obj *t = tio_self(a, n, "mode");
    if (!rt_val_is_none(t->mode_val)) return t->mode_val;
    return rt_val_getattr(t->buffer, rt_name_c("mode"));
}

static rt_val tio_mode_set(rt_val *a, int64_t n)
{
    rt_textio_obj *t = tio_self(a, n, "mode");
    if (n != 2) rt_fail_fmt("TypeError", "mode setter expected 1 argument, got %lld", (long long)(n - 1));
    t->mode_val = a[1];
    return rt_val_none();
}

static rt_val tio_repr(rt_val *a, int64_t n)
{
    rt_textio_obj *t = tio_self(a, n, "__repr__");
    size_t mark = g_sb.len;
    sb_puts("<_io.TextIOWrapper");
    if (!t->detached) {
        rt_val nm = rt_val_getattr_default(t->buffer, rt_name_c("name"), rt_val_none());
        if (!rt_val_is_none(nm)) {
            sb_puts(" name=");
            rt_str nr = rt_val_repr(nm);
            sb_put(nr.p, (size_t)nr.len);
        }
        if (rt_val_is_str(t->mode_val)) {
            sb_puts(" mode='");
            sb_put(rt_val_str_ptr(t->mode_val)->p, (size_t)rt_val_str_ptr(t->mode_val)->len);
            sb_putc('\'');
        }
    }
    sb_puts(" encoding='");
    sb_put(rt_val_str_ptr(t->encoding_val)->p, (size_t)rt_val_str_ptr(t->encoding_val)->len);
    sb_puts("'>");
    return rt_val_str(sb_take(mark));
}

static void io_flush_any_wrapper(uintptr_t tag)
{
    rt_obj *o = io_tag_decode(tag);
    if (!o) return;
    if (o->cls == &io_bufreader_class || o->cls == &io_bufwriter_class ||
        o->cls == &io_bufrandom_class || o->cls == &io_bufrwpair_class) {
        rt_buf_obj *b = (rt_buf_obj *)o;
        if (b->wrapper_tag) {
            uintptr_t up = b->wrapper_tag;
            b->wrapper_tag = 0;
            io_flush_any_wrapper(up);
        }
        if (!b->closed && !b->detached) {
            rt_try t;
            rt_try_push(&t);
            if (RT_SETJMP(t.jb) == 0) {
                buf_flush_write(b);
                rt_try_pop(&t);
            } else {
                (void)rt_try_caught(&t);
            }
        }
    } else if (o->cls == &io_textio_class) {
        rt_textio_obj *t = (rt_textio_obj *)o;
        if (!t->closed && !t->detached && rt_val_is_obj(t->buffer)) {
            io_flush_any_wrapper(io_tag_encode(rt_val_obj_ptr(t->buffer)));
        }
    }
}

/* ---------- StringIO ---------- */

static rt_stringio_obj *sio_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &io_stringio_class))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a '_io.StringIO' object", meth);
    return (rt_stringio_obj *)rt_val_obj_ptr(a[0]);
}

static void sio_check_open(const rt_stringio_obj *s)
{
    if (s->closed) rt_fail("ValueError", "I/O operation on closed file");
}

static void sio_ensure(rt_stringio_obj *s, int64_t need)
{
    if (need <= s->bcap) return;
    int64_t nc = s->bcap ? s->bcap * 2 : 64;
    while (nc < need) nc *= 2;
    char *nb = rt_alloc_atomic((size_t)nc);
    if (s->blen > 0) memcpy(nb, s->buf, (size_t)s->blen);
    s->buf = nb;
    s->bcap = nc;
}

static int64_t sio_byte_of_cp(const rt_stringio_obj *s, int64_t target_cp)
{
    if (target_cp <= 0) return 0;
    if (target_cp >= s->cp_len) return s->blen;
    int64_t bi = 0, ci = 0;
    if (target_cp >= s->cp_pos && s->cp_pos <= s->cp_len) { bi = s->bpos; ci = s->cp_pos; }
    while (ci < target_cp && bi < s->blen) {
        int step;
        (void)u8_decode((const unsigned char *)s->buf + bi, &step);
        bi += step;
        ci++;
    }
    return bi;
}

static int64_t sio_write_str(rt_stringio_obj *s, rt_str raw)
{
    int64_t nchars = rt_str_len(raw);
    rt_str ins = raw;
    if (s->nl_mode == 0 || s->nl_mode == 1) {
        int pcr = 0;
        ins = io_nl_decode_chunk(raw.p, raw.len, s->nl_mode == 0, &pcr, &s->seen_nl, 1);
    } else if (s->nl_mode == 3 || s->nl_mode == 4) {
        ins = io_nl_encode_write(raw, s->nl_mode);
    }
    int64_t ins_cp = rt_str_len(ins);
    if (ins.len == 0) return nchars;
    if (s->cp_pos > s->cp_len) {
        int64_t pad = s->cp_pos - s->cp_len;
        sio_ensure(s, s->blen + pad + ins.len);
        memset(s->buf + s->blen, 0, (size_t)pad);
        s->blen += pad;
        s->cp_len += pad;
        s->bpos = s->blen;
    }
    if (s->cp_pos == s->cp_len) {
        sio_ensure(s, s->blen + ins.len);
        memcpy(s->buf + s->blen, ins.p, (size_t)ins.len);
        s->blen += ins.len;
        s->bpos = s->blen;
        s->cp_len += ins_cp;
        s->cp_pos = s->cp_len;
        return nchars;
    }
    /* Overwrite middle code points [cp_pos, min(cp_len, cp_pos + ins_cp)). */
    int64_t end_cp = s->cp_pos + ins_cp;
    int64_t end_byte = end_cp >= s->cp_len ? s->blen : sio_byte_of_cp(s, end_cp);
    int64_t tail_bytes = s->blen - end_byte;
    int64_t new_blen = s->bpos + ins.len + tail_bytes;
    sio_ensure(s, new_blen);
    if (tail_bytes > 0 && s->bpos + ins.len != end_byte) {
        memmove(s->buf + s->bpos + ins.len, s->buf + end_byte, (size_t)tail_bytes);
    }
    memcpy(s->buf + s->bpos, ins.p, (size_t)ins.len);
    s->blen = new_blen;
    s->bpos += ins.len;
    s->cp_pos = end_cp;
    if (end_cp > s->cp_len) s->cp_len = end_cp;
    return nchars;
}

static rt_val sio_init(rt_val *a, int64_t n)
{
    rt_stringio_obj *s = sio_self(a, n, "__init__");
    s->buf = NULL;
    s->blen = s->bcap = s->bpos = s->cp_pos = s->cp_len = 0;
    s->seen_nl = 0;
    s->closed = 0;
    s->nl_mode = io_parse_newline(a[2]);
    if (!rt_val_is_none(a[1])) {
        if (!rt_val_is_str(a[1])) rt_fail_fmt("TypeError", "initial_value must be str or None, not %s", tag_name(a[1]));
        (void)sio_write_str(s, *rt_val_str_ptr(a[1]));
        s->bpos = 0;
        s->cp_pos = 0;
    }
    return rt_val_none();
}

static rt_val sio_getvalue(rt_val *a, int64_t n)
{
    rt_stringio_obj *s = sio_self(a, n, "getvalue");
    if (n != 1) rt_fail_fmt("TypeError", "getvalue() takes no arguments (%lld given)", (long long)(n - 1));
    sio_check_open(s);
    return rt_val_str(make_str(s->buf ? s->buf : "", (size_t)s->blen));
}

static rt_val sio_read(rt_val *a, int64_t n)
{
    rt_stringio_obj *s = sio_self(a, n, "read");
    if (n > 2) rt_fail_fmt("TypeError", "read expected at most 1 argument, got %lld", (long long)(n - 1));
    sio_check_open(s);
    int64_t sz = n > 1 ? io_size_arg(a[1]) : -1;
    if (s->cp_pos >= s->cp_len || sz == 0) return rt_val_str(RT_STR(""));
    int64_t start_b = s->bpos;
    if (sz < 0 || s->cp_pos + sz >= s->cp_len) {
        s->bpos = s->blen;
        s->cp_pos = s->cp_len;
    } else {
        int64_t target = s->cp_pos + sz;
        s->bpos = sio_byte_of_cp(s, target);
        s->cp_pos = target;
    }
    return rt_val_str(make_str(s->buf + start_b, (size_t)(s->bpos - start_b)));
}

static rt_val sio_readline(rt_val *a, int64_t n)
{
    rt_stringio_obj *s = sio_self(a, n, "readline");
    if (n > 2) rt_fail_fmt("TypeError", "readline expected at most 1 argument, got %lld", (long long)(n - 1));
    sio_check_open(s);
    int64_t limit = n > 1 ? io_size_arg(a[1]) : -1;
    if (s->cp_pos >= s->cp_len || limit == 0) return rt_val_str(RT_STR(""));
    int64_t start_b = s->bpos;
    int64_t got = 0;
    while (s->bpos < s->blen && (limit < 0 || got < limit)) {
        unsigned char c = (unsigned char)s->buf[s->bpos];
        int step;
        (void)u8_decode((const unsigned char *)s->buf + s->bpos, &step);
        s->bpos += step;
        s->cp_pos++;
        got++;
        if (s->nl_mode == 0 || s->nl_mode == 2) {
            if (c == '\n') break;
        } else if (s->nl_mode == 3) {
            if (c == '\r') break;
        } else if (s->nl_mode == 1) {
            if (c == '\n') break;
            if (c == '\r') {
                if (s->bpos < s->blen && s->buf[s->bpos] == '\n' && (limit < 0 || got < limit)) {
                    s->bpos++;
                    s->cp_pos++;
                    got++;
                }
                break;
            }
        } else if (s->nl_mode == 4) {
            if (c == '\n' && s->bpos - start_b >= 2 && s->buf[s->bpos - 2] == '\r') break;
        }
    }
    return rt_val_str(make_str(s->buf + start_b, (size_t)(s->bpos - start_b)));
}

static rt_val sio_write(rt_val *a, int64_t n)
{
    rt_stringio_obj *s = sio_self(a, n, "write");
    if (n != 2) rt_fail_fmt("TypeError", "write() takes exactly one argument (%lld given)", (long long)(n - 1));
    sio_check_open(s);
    if (!rt_val_is_str(a[1])) rt_fail_fmt("TypeError", "string argument expected, got '%s'", tag_name(a[1]));
    return rt_val_int(sio_write_str(s, *rt_val_str_ptr(a[1])));
}

static rt_val sio_seek(rt_val *a, int64_t n)
{
    rt_stringio_obj *s = sio_self(a, n, "seek");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "seek expected at most 2 arguments, got %lld", (long long)(n - 1));
    sio_check_open(s);
    int64_t pos = io_int_arg(a[1], "seek()");
    int whence = n == 3 ? (int)io_int_arg(a[2], "seek()") : 0;
    if (whence == 0) {
        if (pos < 0) rt_fail_fmt("ValueError", "Negative seek position %lld", (long long)pos);
        int64_t nb = sio_byte_of_cp(s, pos);
        s->bpos = nb;
        s->cp_pos = pos;
    } else if (whence == 1) {
        if (pos != 0) rt_fail("OSError", "Can't do nonzero cur-relative seeks");
    } else if (whence == 2) {
        if (pos != 0) rt_fail("OSError", "Can't do nonzero cur-relative seeks");
        s->cp_pos = s->cp_len;
        s->bpos = s->blen;
    } else {
        rt_fail_fmt("ValueError", "Invalid whence (%d, should be 0, 1 or 2)", whence);
    }
    return rt_val_int(s->cp_pos);
}

static rt_val sio_tell(rt_val *a, int64_t n) { rt_stringio_obj *s = sio_self(a, n, "tell"); sio_check_open(s); return rt_val_int(s->cp_pos); }

static rt_val sio_truncate(rt_val *a, int64_t n)
{
    rt_stringio_obj *s = sio_self(a, n, "truncate");
    if (n > 2) rt_fail_fmt("TypeError", "truncate expected at most 1 argument, got %lld", (long long)(n - 1));
    sio_check_open(s);
    int64_t sz = (n == 2 && !rt_val_is_none(a[1])) ? io_int_arg(a[1], "truncate()") : s->cp_pos;
    if (sz < 0) rt_fail_fmt("ValueError", "Negative size value %lld", (long long)sz);
    if (sz < s->cp_len) {
        int64_t nb = sio_byte_of_cp(s, sz);
        s->blen = nb;
        s->cp_len = sz;
        if (s->cp_pos > sz) { s->bpos = nb; }
    }
    return rt_val_int(sz);
}

static rt_val sio_flush(rt_val *a, int64_t n) { (void)sio_self(a, n, "flush"); return rt_val_none(); }
static rt_val sio_close(rt_val *a, int64_t n) { rt_stringio_obj *s = sio_self(a, n, "close"); s->closed = 1; s->buf = NULL; s->blen = s->bcap = s->bpos = s->cp_pos = s->cp_len = 0; return rt_val_none(); }
static rt_val sio_true_open(rt_val *a, int64_t n) { sio_check_open(sio_self(a, n, "readable")); return rt_val_bool(1); }
static rt_val sio_isatty(rt_val *a, int64_t n) { sio_check_open(sio_self(a, n, "isatty")); return rt_val_bool(0); }
static rt_val sio_closed_get(rt_val *a, int64_t n) { return rt_val_bool(sio_self(a, n, "closed")->closed); }
static rt_val sio_newlines_get(rt_val *a, int64_t n) { return io_newlines_val(sio_self(a, n, "newlines")->seen_nl); }
static rt_val sio_lb_get(rt_val *a, int64_t n) { (void)sio_self(a, n, "line_buffering"); return rt_val_bool(0); }

/* ---------- IncrementalNewlineDecoder ---------- */

static rt_incnl_obj *incnl_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &io_incnl_class))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a '_io.IncrementalNewlineDecoder' object", meth);
    return (rt_incnl_obj *)rt_val_obj_ptr(a[0]);
}

static rt_val incnl_init(rt_val *a, int64_t n)
{
    rt_incnl_obj *d = incnl_self(a, n, "__init__");
    d->decoder = a[1];
    d->translate = rt_val_truthy(a[2]) ? 1 : 0;
    d->pending_cr = 0;
    d->seen_nl = 0;
    return rt_val_none();
}

static rt_val incnl_decode(rt_val *a, int64_t n)
{
    rt_incnl_obj *d = incnl_self(a, n, "decode");
    rt_val inp = a[1];
    int fin = rt_val_truthy(a[2]) ? 1 : 0;
    if (!rt_val_is_none(d->decoder)) {
        rt_val dargs[2] = { inp, rt_val_bool(fin) };
        inp = rt_val_call_method(d->decoder, "decode", dargs, 2);
    }
    if (!rt_val_is_str(inp)) rt_fail_fmt("TypeError", "expected str, got %s", tag_name(inp));
    return rt_val_str(io_nl_decode_chunk(rt_val_str_ptr(inp)->p, rt_val_str_ptr(inp)->len, d->translate, &d->pending_cr, &d->seen_nl, fin));
}

static rt_val incnl_getstate(rt_val *a, int64_t n)
{
    rt_incnl_obj *d = incnl_self(a, n, "getstate");
    rt_tuple *t = rt_tuple_new(2);
    if (!rt_val_is_none(d->decoder)) {
        rt_val st = rt_val_call_method(d->decoder, "getstate", NULL, 0);
        t->items[0] = rt_val_getitem(st, rt_val_int(0));
        int64_t fl = io_int_arg(rt_val_getitem(st, rt_val_int(1)), "getstate()");
        t->items[1] = rt_val_int((fl << 1) | (d->pending_cr ? 1 : 0));
    } else {
        t->items[0] = by_empty(RT_T_BYTES);
        t->items[1] = rt_val_int(d->pending_cr ? 1 : 0);
    }
    return rt_val_tuple(t);
}

static rt_val incnl_setstate(rt_val *a, int64_t n)
{
    rt_incnl_obj *d = incnl_self(a, n, "setstate");
    if (n != 2) rt_fail("TypeError", "setstate() takes exactly one argument");
    rt_val buf = rt_val_getitem(a[1], rt_val_int(0));
    int64_t fl = io_int_arg(rt_val_getitem(a[1], rt_val_int(1)), "setstate()");
    d->pending_cr = (int)(fl & 1);
    if (!rt_val_is_none(d->decoder)) {
        rt_tuple *st = rt_tuple_new(2);
        st->items[0] = buf;
        st->items[1] = rt_val_int(fl >> 1);
        rt_val sv = rt_val_tuple(st);
        rt_val_call_method(d->decoder, "setstate", &sv, 1);
    }
    return rt_val_none();
}

static rt_val incnl_reset(rt_val *a, int64_t n)
{
    rt_incnl_obj *d = incnl_self(a, n, "reset");
    d->pending_cr = 0;
    d->seen_nl = 0;
    if (!rt_val_is_none(d->decoder)) rt_val_call_method(d->decoder, "reset", NULL, 0);
    return rt_val_none();
}

static rt_val incnl_newlines_get(rt_val *a, int64_t n) { return io_newlines_val(incnl_self(a, n, "newlines")->seen_nl); }

/* ---------- open(), open_code(), text_encoding() ---------- */

static void io_init_classes(void);

static rt_val io_open_impl(rt_val *a, int64_t n)
{
    (void)n;
    io_init_classes();
    rt_val file = a[0], mode_v = a[1], buffering_v = a[2], encoding = a[3], errors = a[4], newline = a[5], closefd = a[6], opener = a[7];
    if (!rt_val_is_str(mode_v)) rt_fail_fmt("TypeError", "open() argument 'mode' must be str, not %s", tag_name(mode_v));
    rt_str ms = *rt_val_str_ptr(mode_v);
    int r = 0, w = 0, x = 0, ap = 0, plus = 0, binary = 0, text = 0;
    for (int64_t i = 0; i < ms.len; i++) {
        char c = ms.p[i];
        if (c == 'r') { if (r) goto bad_mode; r = 1; }
        else if (c == 'w') { if (w) goto bad_mode; w = 1; }
        else if (c == 'x') { if (x) goto bad_mode; x = 1; }
        else if (c == 'a') { if (ap) goto bad_mode; ap = 1; }
        else if (c == '+') { if (plus) goto bad_mode; plus = 1; }
        else if (c == 'b') { if (binary) goto bad_mode; binary = 1; }
        else if (c == 't') { if (text) goto bad_mode; text = 1; }
        else goto bad_mode;
    }
    if (binary && text) rt_fail("ValueError", "can't have text and binary mode at once");
    if (r + w + x + ap != 1) rt_fail("ValueError", "must have exactly one of create/read/write/append mode");
    if (!binary) text = 1;
    if (binary) {
        if (!rt_val_is_none(encoding)) rt_fail("ValueError", "binary mode doesn't take an encoding argument");
        if (!rt_val_is_none(errors)) rt_fail("ValueError", "binary mode doesn't take an errors argument");
        if (!rt_val_is_none(newline)) rt_fail("ValueError", "binary mode doesn't take a newline argument");
    }
    int64_t buffering = io_int_arg(buffering_v, "open()");

    char raw_mode[4];
    int rm = 0;
    if (r) raw_mode[rm++] = 'r';
    else if (w) raw_mode[rm++] = 'w';
    else if (x) raw_mode[rm++] = 'x';
    else raw_mode[rm++] = 'a';
    if (plus) raw_mode[rm++] = '+';
    raw_mode[rm] = 0;

    rt_val fio_args[4] = { file, sys_cstr(raw_mode), closefd, opener };
    rt_val raw = rt_val_call(rt_val_class(&io_fileio_class), fio_args, 4);

    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        rt_val result;
        int line_buffering = 0;
        int64_t buf_size = IO_DEFAULT_BUFFER_SIZE;
        if (buffering == 0) {
            if (text) rt_fail("ValueError", "can't have unbuffered text I/O");
            rt_try_pop(&t);
            return raw;
        }
        if (buffering == 1) {
            line_buffering = 1;
        } else if (buffering > 1) {
            buf_size = buffering;
        } else {
            rt_fileio_obj *f = (rt_fileio_obj *)rt_val_obj_ptr(raw);
            struct stat st;
            if (fstat(f->fd, &st) == 0 && st.st_blksize > 1) buf_size = (int64_t)st.st_blksize;
            if (isatty(f->fd)) line_buffering = 1;
        }
        rt_class *bcls = plus ? &io_bufrandom_class : (r ? &io_bufreader_class : &io_bufwriter_class);
        rt_val bargs[2] = { raw, rt_val_int(buf_size) };
        rt_val buf = rt_val_call(rt_val_class(bcls), bargs, 2);
        if (binary) {
            result = buf;
        } else {
            rt_val targs[6] = { buf, encoding, errors, newline, rt_val_bool(line_buffering), rt_val_bool(0) };
            result = rt_val_call(rt_val_class(&io_textio_class), targs, 6);
            ((rt_textio_obj *)rt_val_obj_ptr(result))->mode_val = mode_v;
        }
        rt_try_pop(&t);
        return result;
    } else {
        rt_val exc = rt_try_caught(&t);
        fio_close_impl((rt_fileio_obj *)rt_val_obj_ptr(raw), 1);
        rt_raise_val(exc);
    }

bad_mode:
    rt_fail_fmt("ValueError", "invalid mode: '%.*s'", (int)ms.len, ms.p);
}

static rt_val io_open_code_impl(rt_val *a, int64_t n)
{
    (void)n;
    if (!rt_val_is_str(a[0])) rt_fail_fmt("TypeError", "open_code() argument 'path' must be str, not %s", tag_name(a[0]));
    rt_val oargs[8] = { a[0], sys_cstr("rb"), rt_val_int(-1), rt_val_none(), rt_val_none(), rt_val_none(), rt_val_bool(1), rt_val_none() };
    return io_open_impl(oargs, 8);
}

static rt_val io_text_encoding_impl(rt_val *a, int64_t n)
{
    (void)n;
    if (rt_val_is_none(a[0])) return sys_cstr("utf-8");
    return a[0];
}

/* ---------- function descriptors and class tables ---------- */

#define IOF(var, cfn, qual) static rt_func var = { .fn = cfn, .name = qual, .nparams = -1 }

/* _IOBase / _RawIOBase / _BufferedIOBase / _TextIOBase */
IOF(iof_iob_enter, iob_enter, "_IOBase.__enter__");
IOF(iof_iob_exit, iob_exit, "_IOBase.__exit__");
IOF(iof_iob_iter, iob_iter, "_IOBase.__iter__");
IOF(iof_iob_next, iob_next, "_IOBase.__next__");
IOF(iof_iob_close, iob_close, "_IOBase.close");
IOF(iof_iob_closed, iob_closed_get, "_IOBase.closed");
IOF(iof_iob_flush, iob_flush, "_IOBase.flush");
IOF(iof_iob_false, iob_false, "_IOBase.false");
IOF(iof_iob_fileno, iob_fileno, "_IOBase.fileno");
IOF(iof_iob_seek, iob_seek, "_IOBase.seek");
IOF(iof_iob_tell, iob_tell, "_IOBase.tell");
IOF(iof_iob_truncate, iob_truncate, "_IOBase.truncate");
IOF(iof_iob_readline, iob_readline, "_IOBase.readline");
IOF(iof_iob_readlines, iob_readlines, "_IOBase.readlines");
IOF(iof_iob_writelines, iob_writelines, "_IOBase.writelines");
IOF(iof_iob_chk_closed, iob_check_closed, "_IOBase._checkClosed");
IOF(iof_iob_chk_read, iob_check_readable, "_IOBase._checkReadable");
IOF(iof_iob_chk_write, iob_check_writable, "_IOBase._checkWritable");
IOF(iof_iob_chk_seek, iob_check_seekable, "_IOBase._checkSeekable");
IOF(iof_iob_del, iob_del, "_IOBase.__del__");

IOF(iof_rawb_read, rawb_read, "_RawIOBase.read");
IOF(iof_rawb_readall, rawb_readall, "_RawIOBase.readall");
IOF(iof_rawb_readinto, iob_readinto_unsup, "_RawIOBase.readinto");
IOF(iof_rawb_write, iob_write_unsup, "_RawIOBase.write");

IOF(iof_bufb_detach, iob_detach, "_BufferedIOBase.detach");
IOF(iof_bufb_read, iob_read_unsup, "_BufferedIOBase.read");
IOF(iof_bufb_read1, iob_read1_unsup, "_BufferedIOBase.read1");
IOF(iof_bufb_readinto, bufb_readinto, "_BufferedIOBase.readinto");
IOF(iof_bufb_readinto1, bufb_readinto1, "_BufferedIOBase.readinto1");
IOF(iof_bufb_write, iob_write_unsup, "_BufferedIOBase.write");

IOF(iof_txtb_detach, iob_detach, "_TextIOBase.detach");
IOF(iof_txtb_read, iob_read_unsup, "_TextIOBase.read");
IOF(iof_txtb_readline, iob_read_unsup, "_TextIOBase.readline");
IOF(iof_txtb_write, iob_write_unsup, "_TextIOBase.write");
IOF(iof_txtb_none, txtb_none_prop, "_TextIOBase.none");

/* FileIO */
static const char *const fio_init_pnames[] = { "self", "file", "mode", "closefd", "opener" };
static rt_val fio_init_defaults[3];
static rt_func iof_fio_init = { .fn = fio_init, .name = "FileIO.__init__", .nparams = 5, .ndefaults = 3, .defaults = fio_init_defaults, .pnames = fio_init_pnames };
IOF(iof_fio_read, fio_read, "FileIO.read");
IOF(iof_fio_readall, fio_readall, "FileIO.readall");
IOF(iof_fio_readinto, fio_readinto, "FileIO.readinto");
IOF(iof_fio_write, fio_write, "FileIO.write");
IOF(iof_fio_seek, fio_seek, "FileIO.seek");
IOF(iof_fio_tell, fio_tell, "FileIO.tell");
IOF(iof_fio_truncate, fio_truncate, "FileIO.truncate");
IOF(iof_fio_close, fio_close, "FileIO.close");
IOF(iof_fio_flush, fio_flush, "FileIO.flush");
IOF(iof_fio_fileno, fio_fileno, "FileIO.fileno");
IOF(iof_fio_isatty, fio_isatty, "FileIO.isatty");
IOF(iof_fio_readable, fio_readable, "FileIO.readable");
IOF(iof_fio_writable, fio_writable, "FileIO.writable");
IOF(iof_fio_seekable, fio_seekable, "FileIO.seekable");
IOF(iof_fio_closed, fio_closed_get, "FileIO.closed");
IOF(iof_fio_closefd, fio_closefd_get, "FileIO.closefd");
IOF(iof_fio_mode, fio_mode_get, "FileIO.mode");
IOF(iof_fio_name, fio_name_get, "FileIO.name");
IOF(iof_fio_repr, fio_repr, "FileIO.__repr__");
IOF(iof_fio_del, fio_del, "FileIO.__del__");

/* Buffered* */
static const char *const buf_init_pnames[] = { "self", "raw", "buffer_size" };
static rt_val buf_init_defaults[1];
static rt_func iof_bufr_init = { .fn = bufr_init, .name = "BufferedReader.__init__", .nparams = 3, .ndefaults = 1, .defaults = buf_init_defaults, .pnames = buf_init_pnames };
static rt_func iof_bufw_init = { .fn = bufw_init, .name = "BufferedWriter.__init__", .nparams = 3, .ndefaults = 1, .defaults = buf_init_defaults, .pnames = buf_init_pnames };
static rt_func iof_bufrnd_init = { .fn = bufrnd_init, .name = "BufferedRandom.__init__", .nparams = 3, .ndefaults = 1, .defaults = buf_init_defaults, .pnames = buf_init_pnames };
static const char *const bufrwp_init_pnames[] = { "self", "reader", "writer", "buffer_size" };
static rt_func iof_bufrwp_init = { .fn = bufrwp_init, .name = "BufferedRWPair.__init__", .nparams = 4, .ndefaults = 1, .defaults = buf_init_defaults, .pnames = bufrwp_init_pnames };
IOF(iof_buf_read, buf_read, "Buffered.read");
IOF(iof_buf_read1, buf_read1, "Buffered.read1");
IOF(iof_buf_readinto, buf_readinto, "Buffered.readinto");
IOF(iof_buf_readinto1, buf_readinto1, "Buffered.readinto1");
IOF(iof_buf_peek, buf_peek, "Buffered.peek");
IOF(iof_buf_readline, buf_readline, "Buffered.readline");
IOF(iof_buf_write, buf_write, "Buffered.write");
IOF(iof_buf_flush, buf_flush, "Buffered.flush");
IOF(iof_buf_seek, buf_seek, "Buffered.seek");
IOF(iof_buf_tell, buf_tell, "Buffered.tell");
IOF(iof_buf_truncate, buf_truncate, "Buffered.truncate");
IOF(iof_buf_detach, buf_detach, "Buffered.detach");
IOF(iof_buf_close, buf_close, "Buffered.close");
IOF(iof_buf_fileno, buf_fileno, "Buffered.fileno");
IOF(iof_buf_isatty, buf_isatty, "Buffered.isatty");
IOF(iof_buf_readable, buf_readable, "Buffered.readable");
IOF(iof_buf_writable, buf_writable, "Buffered.writable");
IOF(iof_buf_seekable, buf_seekable, "Buffered.seekable");
IOF(iof_buf_closed, buf_closed_get, "Buffered.closed");
IOF(iof_buf_raw, buf_raw_get, "Buffered.raw");
IOF(iof_buf_name, buf_name_get, "Buffered.name");
IOF(iof_buf_mode, buf_mode_get, "Buffered.mode");
IOF(iof_buf_repr, buf_repr, "Buffered.__repr__");
IOF(iof_buf_del, buf_del, "Buffered.__del__");

/* BytesIO */
static const char *const bio_init_pnames[] = { "self", "initial_bytes" };
static rt_val bio_init_defaults[1];
static rt_func iof_bio_init = { .fn = bio_init, .name = "BytesIO.__init__", .nparams = 2, .ndefaults = 1, .defaults = bio_init_defaults, .pnames = bio_init_pnames };
IOF(iof_bio_getvalue, bio_getvalue, "BytesIO.getvalue");
IOF(iof_bio_getbuffer, bio_getbuffer, "BytesIO.getbuffer");
IOF(iof_bio_read, bio_read, "BytesIO.read");
IOF(iof_bio_readline, bio_readline, "BytesIO.readline");
IOF(iof_bio_readinto, bio_readinto, "BytesIO.readinto");
IOF(iof_bio_write, bio_write, "BytesIO.write");
IOF(iof_bio_seek, bio_seek, "BytesIO.seek");
IOF(iof_bio_tell, bio_tell, "BytesIO.tell");
IOF(iof_bio_truncate, bio_truncate, "BytesIO.truncate");
IOF(iof_bio_flush, bio_flush, "BytesIO.flush");
IOF(iof_bio_close, bio_close, "BytesIO.close");
IOF(iof_bio_true, bio_true_open, "BytesIO.readable");
IOF(iof_bio_isatty, bio_isatty, "BytesIO.isatty");
IOF(iof_bio_closed, bio_closed_get, "BytesIO.closed");

/* TextIOWrapper */
static const char *const tio_init_pnames[] = { "self", "buffer", "encoding", "errors", "newline", "line_buffering", "write_through" };
static rt_val tio_init_defaults[5];
static rt_func iof_tio_init = { .fn = tio_init, .name = "TextIOWrapper.__init__", .nparams = 7, .ndefaults = 5, .defaults = tio_init_defaults, .pnames = tio_init_pnames };
static const char *const tio_reconf_pnames[] = { "self", "encoding", "errors", "newline", "line_buffering", "write_through" };
static rt_val tio_reconf_defaults[5];
static rt_func iof_tio_reconf = { .fn = tio_reconfigure, .name = "TextIOWrapper.reconfigure", .nparams = 6, .ndefaults = 5, .defaults = tio_reconf_defaults, .pnames = tio_reconf_pnames };
IOF(iof_tio_read, tio_read, "TextIOWrapper.read");
IOF(iof_tio_readline, tio_readline, "TextIOWrapper.readline");
IOF(iof_tio_write, tio_write, "TextIOWrapper.write");
IOF(iof_tio_flush, tio_flush, "TextIOWrapper.flush");
IOF(iof_tio_seek, tio_seek, "TextIOWrapper.seek");
IOF(iof_tio_tell, tio_tell, "TextIOWrapper.tell");
IOF(iof_tio_truncate, tio_truncate, "TextIOWrapper.truncate");
IOF(iof_tio_detach, tio_detach, "TextIOWrapper.detach");
IOF(iof_tio_close, tio_close, "TextIOWrapper.close");
IOF(iof_tio_fileno, tio_fileno, "TextIOWrapper.fileno");
IOF(iof_tio_isatty, tio_isatty, "TextIOWrapper.isatty");
IOF(iof_tio_readable, tio_readable, "TextIOWrapper.readable");
IOF(iof_tio_writable, tio_writable, "TextIOWrapper.writable");
IOF(iof_tio_seekable, tio_seekable, "TextIOWrapper.seekable");
IOF(iof_tio_buffer, tio_buffer_get, "TextIOWrapper.buffer");
IOF(iof_tio_encoding, tio_encoding_get, "TextIOWrapper.encoding");
IOF(iof_tio_errors, tio_errors_get, "TextIOWrapper.errors");
IOF(iof_tio_newlines, tio_newlines_get, "TextIOWrapper.newlines");
IOF(iof_tio_lb, tio_lb_get, "TextIOWrapper.line_buffering");
IOF(iof_tio_wt, tio_wt_get, "TextIOWrapper.write_through");
IOF(iof_tio_closed, tio_closed_get, "TextIOWrapper.closed");
IOF(iof_tio_name, tio_name_get, "TextIOWrapper.name");
IOF(iof_tio_mode, tio_mode_get, "TextIOWrapper.mode");
IOF(iof_tio_mode_set, tio_mode_set, "TextIOWrapper.mode");
IOF(iof_tio_repr, tio_repr, "TextIOWrapper.__repr__");
IOF(iof_tio_del, tio_del, "TextIOWrapper.__del__");

/* StringIO */
static const char *const sio_init_pnames[] = { "self", "initial_value", "newline" };
static rt_val sio_init_defaults[2];
static rt_func iof_sio_init = { .fn = sio_init, .name = "StringIO.__init__", .nparams = 3, .ndefaults = 2, .defaults = sio_init_defaults, .pnames = sio_init_pnames };
IOF(iof_sio_getvalue, sio_getvalue, "StringIO.getvalue");
IOF(iof_sio_read, sio_read, "StringIO.read");
IOF(iof_sio_readline, sio_readline, "StringIO.readline");
IOF(iof_sio_write, sio_write, "StringIO.write");
IOF(iof_sio_seek, sio_seek, "StringIO.seek");
IOF(iof_sio_tell, sio_tell, "StringIO.tell");
IOF(iof_sio_truncate, sio_truncate, "StringIO.truncate");
IOF(iof_sio_flush, sio_flush, "StringIO.flush");
IOF(iof_sio_close, sio_close, "StringIO.close");
IOF(iof_sio_true, sio_true_open, "StringIO.readable");
IOF(iof_sio_isatty, sio_isatty, "StringIO.isatty");
IOF(iof_sio_closed, sio_closed_get, "StringIO.closed");
IOF(iof_sio_newlines, sio_newlines_get, "StringIO.newlines");
IOF(iof_sio_lb, sio_lb_get, "StringIO.line_buffering");

/* IncrementalNewlineDecoder */
static const char *const incnl_init_pnames[] = { "self", "decoder", "translate", "errors" };
static rt_val incnl_init_defaults[1];
static rt_func iof_incnl_init = { .fn = incnl_init, .name = "IncrementalNewlineDecoder.__init__", .nparams = 4, .ndefaults = 1, .defaults = incnl_init_defaults, .pnames = incnl_init_pnames };
static const char *const incnl_dec_pnames[] = { "self", "input", "final" };
static rt_val incnl_dec_defaults[1];
static rt_func iof_incnl_dec = { .fn = incnl_decode, .name = "IncrementalNewlineDecoder.decode", .nparams = 3, .ndefaults = 1, .defaults = incnl_dec_defaults, .pnames = incnl_dec_pnames };
IOF(iof_incnl_getstate, incnl_getstate, "IncrementalNewlineDecoder.getstate");
IOF(iof_incnl_setstate, incnl_setstate, "IncrementalNewlineDecoder.setstate");
IOF(iof_incnl_reset, incnl_reset, "IncrementalNewlineDecoder.reset");
IOF(iof_incnl_newlines, incnl_newlines_get, "IncrementalNewlineDecoder.newlines");

/* Module-level functions */
static const char *const io_open_pnames[] = { "file", "mode", "buffering", "encoding", "errors", "newline", "closefd", "opener" };
static rt_val io_open_defaults[7];
static rt_func iof_open = { .fn = io_open_impl, .name = "open", .nparams = 8, .ndefaults = 7, .defaults = io_open_defaults, .pnames = io_open_pnames, .has_env = RT_FUNC_NOBIND };

static const char *const io_open_code_pnames[] = { "path" };
static rt_func iof_open_code = { .fn = io_open_code_impl, .name = "open_code", .nparams = 1, .ndefaults = 0, .defaults = NULL, .pnames = io_open_code_pnames, .has_env = RT_FUNC_NOBIND };

static const char *const io_text_enc_pnames[] = { "encoding", "stacklevel" };
static rt_val io_text_enc_defaults[1];
static rt_func iof_text_encoding = { .fn = io_text_encoding_impl, .name = "text_encoding", .nparams = 2, .ndefaults = 1, .defaults = io_text_enc_defaults, .pnames = io_text_enc_pnames };

static rt_slot iob_slots[] = {
    IOS("__enter__", iof_iob_enter), IOS("__exit__", iof_iob_exit), IOS("__iter__", iof_iob_iter), IOS("__next__", iof_iob_next),
    IOS("close", iof_iob_close), IOS("flush", iof_iob_flush), IOS("fileno", iof_iob_fileno), IOS("isatty", iof_iob_false),
    IOS("readable", iof_iob_false), IOS("writable", iof_iob_false), IOS("seekable", iof_iob_false), IOS("seek", iof_iob_seek),
    IOS("tell", iof_iob_tell), IOS("truncate", iof_iob_truncate), IOS("readline", iof_iob_readline), IOS("readlines", iof_iob_readlines),
    IOS("writelines", iof_iob_writelines), IOS("_checkClosed", iof_iob_chk_closed), IOS("_checkReadable", iof_iob_chk_read),
    IOS("_checkWritable", iof_iob_chk_write), IOS("_checkSeekable", iof_iob_chk_seek), IOS("__del__", iof_iob_del),
};

static rt_slot rawb_slots[] = {
    IOS("read", iof_rawb_read), IOS("readall", iof_rawb_readall), IOS("readinto", iof_rawb_readinto), IOS("write", iof_rawb_write),
};

static rt_slot bufb_slots[] = {
    IOS("detach", iof_bufb_detach), IOS("read", iof_bufb_read), IOS("read1", iof_bufb_read1), IOS("readinto", iof_bufb_readinto),
    IOS("readinto1", iof_bufb_readinto1), IOS("write", iof_bufb_write),
};

static rt_slot txtb_slots[] = {
    IOS("detach", iof_txtb_detach), IOS("read", iof_txtb_read), IOS("readline", iof_txtb_readline), IOS("write", iof_txtb_write),
};

static rt_slot fio_slots[] = {
    IOS("__init__", iof_fio_init), IOS("read", iof_fio_read), IOS("readall", iof_fio_readall), IOS("readinto", iof_fio_readinto),
    IOS("write", iof_fio_write), IOS("seek", iof_fio_seek), IOS("tell", iof_fio_tell), IOS("truncate", iof_fio_truncate),
    IOS("close", iof_fio_close), IOS("flush", iof_fio_flush), IOS("fileno", iof_fio_fileno), IOS("isatty", iof_fio_isatty),
    IOS("readable", iof_fio_readable), IOS("writable", iof_fio_writable), IOS("seekable", iof_fio_seekable),
    IOS("__repr__", iof_fio_repr), IOS("__del__", iof_fio_del),
};

static rt_slot bufr_slots[] = {
    IOS("__init__", iof_bufr_init), IOS("read", iof_buf_read), IOS("read1", iof_buf_read1), IOS("readinto", iof_buf_readinto),
    IOS("readinto1", iof_buf_readinto1), IOS("peek", iof_buf_peek), IOS("readline", iof_buf_readline), IOS("flush", iof_buf_flush),
    IOS("seek", iof_buf_seek), IOS("tell", iof_buf_tell), IOS("detach", iof_buf_detach), IOS("close", iof_buf_close),
    IOS("fileno", iof_buf_fileno), IOS("isatty", iof_buf_isatty), IOS("readable", iof_buf_readable), IOS("writable", iof_buf_writable),
    IOS("seekable", iof_buf_seekable), IOS("__repr__", iof_buf_repr), IOS("__del__", iof_buf_del),
};

static rt_slot bufw_slots[] = {
    IOS("__init__", iof_bufw_init), IOS("write", iof_buf_write), IOS("flush", iof_buf_flush), IOS("seek", iof_buf_seek),
    IOS("tell", iof_buf_tell), IOS("truncate", iof_buf_truncate), IOS("detach", iof_buf_detach), IOS("close", iof_buf_close),
    IOS("fileno", iof_buf_fileno), IOS("isatty", iof_buf_isatty), IOS("readable", iof_buf_readable), IOS("writable", iof_buf_writable),
    IOS("seekable", iof_buf_seekable), IOS("__repr__", iof_buf_repr), IOS("__del__", iof_buf_del),
};

static rt_slot bufrnd_slots[] = {
    IOS("__init__", iof_bufrnd_init), IOS("read", iof_buf_read), IOS("read1", iof_buf_read1), IOS("readinto", iof_buf_readinto),
    IOS("readinto1", iof_buf_readinto1), IOS("peek", iof_buf_peek), IOS("readline", iof_buf_readline), IOS("write", iof_buf_write),
    IOS("flush", iof_buf_flush), IOS("seek", iof_buf_seek), IOS("tell", iof_buf_tell), IOS("truncate", iof_buf_truncate),
    IOS("detach", iof_buf_detach), IOS("close", iof_buf_close), IOS("fileno", iof_buf_fileno), IOS("isatty", iof_buf_isatty),
    IOS("readable", iof_buf_readable), IOS("writable", iof_buf_writable), IOS("seekable", iof_buf_seekable),
    IOS("__repr__", iof_buf_repr), IOS("__del__", iof_buf_del),
};

static rt_slot bufrwp_slots[] = {
    IOS("__init__", iof_bufrwp_init), IOS("read", iof_buf_read), IOS("read1", iof_buf_read1), IOS("readinto", iof_buf_readinto),
    IOS("readinto1", iof_buf_readinto1), IOS("peek", iof_buf_peek), IOS("readline", iof_buf_readline), IOS("write", iof_buf_write),
    IOS("flush", iof_buf_flush), IOS("close", iof_buf_close), IOS("isatty", iof_buf_isatty),
    IOS("readable", iof_buf_readable), IOS("writable", iof_buf_writable), IOS("seekable", iof_buf_seekable),
    IOS("__repr__", iof_buf_repr), IOS("__del__", iof_buf_del),
};

static rt_slot bio_slots[] = {
    IOS("__init__", iof_bio_init), IOS("getvalue", iof_bio_getvalue), IOS("getbuffer", iof_bio_getbuffer),
    IOS("read", iof_bio_read), IOS("read1", iof_bio_read), IOS("readline", iof_bio_readline), IOS("readinto", iof_bio_readinto),
    IOS("readinto1", iof_bio_readinto), IOS("write", iof_bio_write), IOS("seek", iof_bio_seek), IOS("tell", iof_bio_tell),
    IOS("truncate", iof_bio_truncate), IOS("flush", iof_bio_flush), IOS("close", iof_bio_close),
    IOS("readable", iof_bio_true), IOS("writable", iof_bio_true), IOS("seekable", iof_bio_true), IOS("isatty", iof_bio_isatty),
};

static rt_slot tio_slots[] = {
    IOS("__init__", iof_tio_init), IOS("read", iof_tio_read), IOS("readline", iof_tio_readline), IOS("write", iof_tio_write),
    IOS("flush", iof_tio_flush), IOS("seek", iof_tio_seek), IOS("tell", iof_tio_tell), IOS("truncate", iof_tio_truncate),
    IOS("detach", iof_tio_detach), IOS("close", iof_tio_close), IOS("reconfigure", iof_tio_reconf),
    IOS("fileno", iof_tio_fileno), IOS("isatty", iof_tio_isatty), IOS("readable", iof_tio_readable),
    IOS("writable", iof_tio_writable), IOS("seekable", iof_tio_seekable), IOS("__repr__", iof_tio_repr), IOS("__del__", iof_tio_del),
};

static rt_slot sio_slots[] = {
    IOS("__init__", iof_sio_init), IOS("getvalue", iof_sio_getvalue), IOS("read", iof_sio_read), IOS("readline", iof_sio_readline),
    IOS("write", iof_sio_write), IOS("seek", iof_sio_seek), IOS("tell", iof_sio_tell), IOS("truncate", iof_sio_truncate),
    IOS("flush", iof_sio_flush), IOS("close", iof_sio_close),
    IOS("readable", iof_sio_true), IOS("writable", iof_sio_true), IOS("seekable", iof_sio_true), IOS("isatty", iof_sio_isatty),
};

static rt_slot incnl_slots[] = {
    IOS("__init__", iof_incnl_init), IOS("decode", iof_incnl_dec), IOS("getstate", iof_incnl_getstate),
    IOS("setstate", iof_incnl_setstate), IOS("reset", iof_incnl_reset),
};

static rt_class *io_base_iob[1] = { &rt_nc__io__IOBase };
static rt_class *io_base_raw[1] = { &rt_nc__io__RawIOBase };
static rt_class *io_base_buf[1] = { &rt_nc__io__BufferedIOBase };
static rt_class *io_base_txt[1] = { &rt_nc__io__TextIOBase };

rt_class rt_nc__io__IOBase = { .name = "_IOBase", .slots = iob_slots, .nslots = (int32_t)(sizeof iob_slots / sizeof iob_slots[0]), .size = sizeof(rt_obj) };
rt_class rt_nc__io__RawIOBase = { .name = "_RawIOBase", .slots = rawb_slots, .nslots = (int32_t)(sizeof rawb_slots / sizeof rawb_slots[0]), .size = sizeof(rt_obj), .bases = io_base_iob, .nbases = 1 };
rt_class rt_nc__io__BufferedIOBase = { .name = "_BufferedIOBase", .slots = bufb_slots, .nslots = (int32_t)(sizeof bufb_slots / sizeof bufb_slots[0]), .size = sizeof(rt_obj), .bases = io_base_iob, .nbases = 1 };
rt_class rt_nc__io__TextIOBase = { .name = "_TextIOBase", .slots = txtb_slots, .nslots = (int32_t)(sizeof txtb_slots / sizeof txtb_slots[0]), .size = sizeof(rt_obj), .bases = io_base_iob, .nbases = 1 };

static rt_class io_fileio_class = { .name = "FileIO", .slots = fio_slots, .nslots = (int32_t)(sizeof fio_slots / sizeof fio_slots[0]), .size = sizeof(rt_fileio_obj), .bases = io_base_raw, .nbases = 1 };
static rt_class io_bufreader_class = { .name = "BufferedReader", .slots = bufr_slots, .nslots = (int32_t)(sizeof bufr_slots / sizeof bufr_slots[0]), .size = sizeof(rt_buf_obj), .bases = io_base_buf, .nbases = 1 };
static rt_class io_bufwriter_class = { .name = "BufferedWriter", .slots = bufw_slots, .nslots = (int32_t)(sizeof bufw_slots / sizeof bufw_slots[0]), .size = sizeof(rt_buf_obj), .bases = io_base_buf, .nbases = 1 };
static rt_class io_bufrandom_class = { .name = "BufferedRandom", .slots = bufrnd_slots, .nslots = (int32_t)(sizeof bufrnd_slots / sizeof bufrnd_slots[0]), .size = sizeof(rt_buf_obj), .bases = io_base_buf, .nbases = 1 };
static rt_class io_bufrwpair_class = { .name = "BufferedRWPair", .slots = bufrwp_slots, .nslots = (int32_t)(sizeof bufrwp_slots / sizeof bufrwp_slots[0]), .size = sizeof(rt_buf_obj), .bases = io_base_buf, .nbases = 1 };
static rt_class io_bytesio_class = { .name = "BytesIO", .slots = bio_slots, .nslots = (int32_t)(sizeof bio_slots / sizeof bio_slots[0]), .size = sizeof(rt_bytesio_obj), .bases = io_base_buf, .nbases = 1 };
static rt_class io_textio_class = { .name = "TextIOWrapper", .slots = tio_slots, .nslots = (int32_t)(sizeof tio_slots / sizeof tio_slots[0]), .size = sizeof(rt_textio_obj), .bases = io_base_txt, .nbases = 1 };
static rt_class io_stringio_class = { .name = "StringIO", .slots = sio_slots, .nslots = (int32_t)(sizeof sio_slots / sizeof sio_slots[0]), .size = sizeof(rt_stringio_obj), .bases = io_base_txt, .nbases = 1 };
static rt_class io_incnl_class = { .name = "IncrementalNewlineDecoder", .slots = incnl_slots, .nslots = (int32_t)(sizeof incnl_slots / sizeof incnl_slots[0]), .size = sizeof(rt_incnl_obj) };

static void rt_io_flush_stdout(void);
static void rt_io_flush_std(void);

static void io_init_classes(void)
{
    if (io_classes_ready) return;
    io_classes_ready = 1;

    /* Default argument arrays (must be populated at runtime because strings are heap/literal rt_val). */
    fio_init_defaults[0] = sys_cstr("r");
    fio_init_defaults[1] = rt_val_bool(1);
    fio_init_defaults[2] = rt_val_none();

    buf_init_defaults[0] = rt_val_int(IO_DEFAULT_BUFFER_SIZE);

    bio_init_defaults[0] = rt_val_none();

    tio_init_defaults[0] = rt_val_none();
    tio_init_defaults[1] = rt_val_none();
    tio_init_defaults[2] = rt_val_none();
    tio_init_defaults[3] = rt_val_bool(0);
    tio_init_defaults[4] = rt_val_bool(0);

    tio_reconf_defaults[0] = rt_val_none();
    tio_reconf_defaults[1] = rt_val_none();
    tio_reconf_defaults[2] = rt_val_none();
    tio_reconf_defaults[2] = rt_val_dummy();
    tio_reconf_defaults[3] = rt_val_none();
    tio_reconf_defaults[4] = rt_val_none();

    sio_init_defaults[0] = rt_val_none();
    sio_init_defaults[1] = sys_cstr("\n");

    incnl_init_defaults[0] = sys_cstr("strict");
    incnl_dec_defaults[0] = rt_val_bool(0);

    io_open_defaults[0] = sys_cstr("r");
    io_open_defaults[1] = rt_val_int(-1);
    io_open_defaults[2] = rt_val_none();
    io_open_defaults[3] = rt_val_none();
    io_open_defaults[4] = rt_val_none();
    io_open_defaults[5] = rt_val_bool(1);
    io_open_defaults[6] = rt_val_none();

    io_text_enc_defaults[0] = rt_val_int(2);

    /* Register classes and attach properties & __doc__ strings. */
    rt_gc_add_root(io_std_streams, sizeof io_std_streams);
    rt_io_flush_stdout_hook = rt_io_flush_stdout;
    rt_io_flush_std_hook = rt_io_flush_std;
    rt_class_init(&rt_nc__io_UnsupportedOperation);
    rt_class_init(&rt_nc__io__IOBase);
    rt_class_init(&rt_nc__io__RawIOBase);
    rt_class_init(&rt_nc__io__BufferedIOBase);
    rt_class_init(&rt_nc__io__TextIOBase);
    rt_class_init(&io_fileio_class);
    rt_class_init(&io_bufreader_class);
    rt_class_init(&io_bufwriter_class);
    rt_class_init(&io_bufrandom_class);
    rt_class_init(&io_bufrwpair_class);
    rt_class_init(&io_bytesio_class);
    rt_class_init(&io_textio_class);
    rt_class_init(&io_stringio_class);
    rt_class_init(&io_incnl_class);

    io_set_doc(&rt_nc__io__IOBase, "The abstract base class for all I/O classes.");
    io_set_doc(&rt_nc__io__RawIOBase, "Base class for raw binary I/O.");
    io_set_doc(&rt_nc__io__BufferedIOBase, "Base class for buffered IO objects.");
    io_set_doc(&rt_nc__io__TextIOBase, "Base class for text I/O.");

    io_set_prop(&rt_nc__io__IOBase, "closed", &iof_iob_closed);
    io_set_prop(&rt_nc__io__TextIOBase, "encoding", &iof_txtb_none);
    io_set_prop(&rt_nc__io__TextIOBase, "errors", &iof_txtb_none);
    io_set_prop(&rt_nc__io__TextIOBase, "newlines", &iof_txtb_none);

    io_set_prop(&io_fileio_class, "closed", &iof_fio_closed);
    io_set_prop(&io_fileio_class, "closefd", &iof_fio_closefd);
    io_set_prop(&io_fileio_class, "mode", &iof_fio_mode);
    io_set_prop(&io_fileio_class, "name", &iof_fio_name);

    rt_class *bclasses[4] = { &io_bufreader_class, &io_bufwriter_class, &io_bufrandom_class, &io_bufrwpair_class };
    for (int i = 0; i < 4; i++) {
        io_set_prop(bclasses[i], "closed", &iof_buf_closed);
        if (i < 3) {
            io_set_prop(bclasses[i], "raw", &iof_buf_raw);
            io_set_prop(bclasses[i], "name", &iof_buf_name);
            io_set_prop(bclasses[i], "mode", &iof_buf_mode);
        }
    }

    io_set_prop(&io_bytesio_class, "closed", &iof_bio_closed);

    io_set_prop(&io_textio_class, "buffer", &iof_tio_buffer);
    io_set_prop(&io_textio_class, "encoding", &iof_tio_encoding);
    io_set_prop(&io_textio_class, "errors", &iof_tio_errors);
    io_set_prop(&io_textio_class, "newlines", &iof_tio_newlines);
    io_set_prop(&io_textio_class, "line_buffering", &iof_tio_lb);
    io_set_prop(&io_textio_class, "write_through", &iof_tio_wt);
    io_set_prop(&io_textio_class, "closed", &iof_tio_closed);
    io_set_prop(&io_textio_class, "name", &iof_tio_name);
    ntab_put((ntab **)&io_textio_class.extra, rt_name_c("mode"),
             rt_property_new(sys_func_val(&iof_tio_mode), sys_func_val(&iof_tio_mode_set), rt_val_none(), rt_val_none()));

    io_set_prop(&io_stringio_class, "closed", &iof_sio_closed);
    io_set_prop(&io_stringio_class, "newlines", &iof_sio_newlines);
    io_set_prop(&io_stringio_class, "line_buffering", &iof_sio_lb);

    io_set_prop(&io_incnl_class, "newlines", &iof_incnl_newlines);

    /* Ensure default arrays containing GC pointers stay live via GC root registration. */
    rt_gc_add_root(fio_init_defaults, sizeof fio_init_defaults);
    rt_gc_add_root(sio_init_defaults, sizeof sio_init_defaults);
    rt_gc_add_root(incnl_init_defaults, sizeof incnl_init_defaults);
    rt_gc_add_root(io_open_defaults, sizeof io_open_defaults);
}

rt_val rt_io_open_val(void)
{
    io_init_classes();
    return sys_func_val(&iof_open);
}

static rt_val rt_io_std_stream(int which)
{
    io_init_classes();
    if (rt_val_is_obj(io_std_streams[which])) return io_std_streams[which];
    int fd = which;
    const char *sname = which == 0 ? "<stdin>" : (which == 1 ? "<stdout>" : "<stderr>");
    const char *mode = which == 0 ? "r" : "w";
    const char *raw_mode = which == 0 ? "rb" : "wb";
    const char *errs = which == 2 ? "backslashreplace" : "surrogateescape";

    rt_fileio_obj *f = (rt_fileio_obj *)rt_obj_new(&io_fileio_class, sizeof *f);
    f->fd = fd;
    f->readable = (which == 0);
    f->writable = (which != 0);
    f->closefd = 0;
    f->closed = 0;
    f->is_std = 1;
    f->seekable_cache = -1;
    f->name = sys_cstr(sname);
    f->mode = raw_mode;
    f->wrapper_tag = 0;

    rt_class *bcls = which == 0 ? &io_bufreader_class : &io_bufwriter_class;
    rt_val bargs[2] = { rt_val_obj(&f->hdr), rt_val_int(IO_DEFAULT_BUFFER_SIZE) };
    rt_val buf = rt_val_call(rt_val_class(bcls), bargs, 2);
    if (which == 1) ((rt_buf_obj *)rt_val_obj_ptr(buf))->is_std_stdout = 1;

    int lb = (which == 2 || isatty(fd)) ? 1 : 0;
    rt_val targs[6] = { buf, sys_cstr("utf-8"), sys_cstr(errs), rt_val_none(), rt_val_bool(lb), rt_val_bool(0) };
    rt_val tw = rt_val_call(rt_val_class(&io_textio_class), targs, 6);
    ((rt_textio_obj *)rt_val_obj_ptr(tw))->mode_val = sys_cstr(mode);
    io_std_streams[which] = tw;
    return tw;
}

static void rt_io_flush_stdout(void)
{
    io_stdout_dirty = 0;
    if (!rt_val_is_obj(io_std_streams[1])) return;
    rt_textio_obj *t = (rt_textio_obj *)rt_val_obj_ptr(io_std_streams[1]);
    if (t->closed || t->detached || !rt_val_is_obj(t->buffer)) return;
    rt_class *bc = rt_val_obj_ptr(t->buffer)->cls;
    if (bc == &io_bufwriter_class || bc == &io_bufrandom_class || bc == &io_bufrwpair_class) {
        rt_buf_obj *b = (rt_buf_obj *)rt_val_obj_ptr(t->buffer);
        if (!b->closed && !b->detached && b->wlen > 0) {
            rt_try tr;
            rt_try_push(&tr);
            if (RT_SETJMP(tr.jb) == 0) {
                buf_flush_write(b);
                rt_try_pop(&tr);
            } else {
                (void)rt_try_caught(&tr);
            }
        }
    }
}

static void rt_io_flush_std(void)
{
    for (int i = 1; i <= 2; i++) {
        if (rt_val_is_obj(io_std_streams[i])) {
            rt_textio_obj *t = (rt_textio_obj *)rt_val_obj_ptr(io_std_streams[i]);
            if (!t->closed && !t->detached && rt_val_is_obj(t->buffer)) {
                rt_try tr;
                rt_try_push(&tr);
                if (RT_SETJMP(tr.jb) == 0) {
                    rt_val_call_method(t->buffer, "flush", NULL, 0);
                    rt_try_pop(&tr);
                } else {
                    (void)rt_try_caught(&tr);
                }
            }
        }
    }
}

static void nm_build__io(rt_obj *m)
{
    io_init_classes();
    nm_set(m, "DEFAULT_BUFFER_SIZE", rt_val_int(IO_DEFAULT_BUFFER_SIZE));
    nm_set(m, "BlockingIOError", rt_val_class(&rt_exc_BlockingIOError));
    nm_set(m, "UnsupportedOperation", rt_val_class(&rt_nc__io_UnsupportedOperation));
    nm_set(m, "_IOBase", rt_val_class(&rt_nc__io__IOBase));
    nm_set(m, "_RawIOBase", rt_val_class(&rt_nc__io__RawIOBase));
    nm_set(m, "_BufferedIOBase", rt_val_class(&rt_nc__io__BufferedIOBase));
    nm_set(m, "_TextIOBase", rt_val_class(&rt_nc__io__TextIOBase));
    nm_set(m, "FileIO", rt_val_class(&io_fileio_class));
    nm_set(m, "BufferedReader", rt_val_class(&io_bufreader_class));
    nm_set(m, "BufferedWriter", rt_val_class(&io_bufwriter_class));
    nm_set(m, "BufferedRandom", rt_val_class(&io_bufrandom_class));
    nm_set(m, "BufferedRWPair", rt_val_class(&io_bufrwpair_class));
    nm_set(m, "BytesIO", rt_val_class(&io_bytesio_class));
    nm_set(m, "TextIOWrapper", rt_val_class(&io_textio_class));
    nm_set(m, "StringIO", rt_val_class(&io_stringio_class));
    nm_set(m, "IncrementalNewlineDecoder", rt_val_class(&io_incnl_class));
    nm_set(m, "open", sys_func_val(&iof_open));
    nm_set(m, "open_code", sys_func_val(&iof_open_code));
    nm_set(m, "text_encoding", sys_func_val(&iof_text_encoding));
}

void rt_reg_mod__io(void)
{
    rt_native_register("_io", nm_build__io);
    rt_io_std_stream_hook = rt_io_std_stream;
    rt_io_open_val_hook = rt_io_open_val;
}
