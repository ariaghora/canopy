/* canopy runtime: the file system, process and path functions of the native core `posix` (C in CPython: Modules/posixmodule.c).
 * Included by rt.c before rt_core_posix.inc, which calls posix_fs_build. Written after posixmodule.c for what Lib/os.py, genericpath.py,
 * posixpath.py and random.py use of them: stat, lstat, fstat (a `stat_result` with the attributes of os.stat_result), getcwd, getcwdb, getuid,
 * readlink, mkdir, rename, rmdir, scandir (an eager listing: DirEntry objects behind a ScandirIterator), fork (with the functions of
 * register_at_fork), execv, execve, waitpid, waitstatus_to_exitcode, WIFSTOPPED, fspath, `error` (= OSError) and the constants O_RDONLY / O_NONBLOCK.
 * Error texts and exception types are CPython's (OSError(errno, strerror, filename[, None, filename2]) through oserror_new). Not done (docs/GAPS.md):
 * the keyword arguments (dir_fd=, follow_symlinks=), a file descriptor for anything but stat, and a tuple interface of stat_result. */

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/utsname.h>
#endif
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

static rt_list *pfs_fork_before, *pfs_fork_child, *pfs_fork_parent;      /* the callbacks of register_at_fork */

/* os.fspath: str and bytes as they are, else the result of __fspath__ */
static rt_val pfs_fspath_val(rt_val v)
{
    if (rt_val_is_str(v) || rt_val_is_bytes(v)) return v;
    if (rt_val_is_obj(v)) {
        rt_val f = rt_val_getattr_default(v, rt_name_c("__fspath__"), rt_val_none());
        if (!rt_val_is_none(f)) {
            rt_val r = rt_val_call(f, NULL, 0);
            if (!rt_val_is_str(r) && !rt_val_is_bytes(r)) {
                rt_fail_fmt("TypeError", "expected %s.__fspath__() to return str or bytes, not %s", rt_val_obj_ptr(v)->cls->name, tag_name(r));
            }
            return r;
        }
    }
    rt_fail_fmt("TypeError", "expected str, bytes or os.PathLike object, not %s", tag_name(v));
}

void pfs_get_path(rt_val v, const char *fname, const char *argname, int allow_fd, pfs_path *out)
{
    memset(out, 0, sizeof *out);
    out->orig = v;
    if (allow_fd && (rt_val_is_int(v) || rt_val_is_bool(v))) {
        out->is_fd = 1;
        out->fd = (int)rt_val_i48(v);
        return;
    }
    rt_val s = v;
    if (rt_val_is_obj(s)) {
        rt_val f = rt_val_getattr_default(s, rt_name_c("__fspath__"), rt_val_none());
        if (!rt_val_is_none(f)) s = pfs_fspath_val(s);
    }
    if (!rt_val_is_str(s) && !rt_val_is_bytes(s)) {
        if (allow_fd) rt_fail_fmt("TypeError", "%s: %s should be string, bytes, os.PathLike or integer, not %s", fname, argname, tag_name(v));
        rt_fail_fmt("TypeError", "%s: %s should be string, bytes or os.PathLike, not %s", fname, argname, tag_name(v));
    }
    const char *src = rt_val_is_str(s) ? rt_val_str_ptr(s)->p : (const char *)rt_val_bytes_ptr(s)->p;
    int64_t len = rt_val_is_str(s) ? rt_val_str_ptr(s)->len : rt_val_bytes_ptr(s)->len;
    if (memchr(src, 0, (size_t)len)) rt_fail("ValueError", "embedded null byte");
    out->p = rt_alloc((size_t)len + 1);
    memcpy(out->p, src, (size_t)len);
    out->p[len] = 0;
    out->len = len;
    out->is_bytes = rt_val_is_bytes(s);
}

static rt_val pfs_text(const char *p, int64_t n, int is_bytes)
{
    if (is_bytes) return rt_bytes_from(p, n);
    return rt_val_str(make_str(p, (size_t)n));
}

static void pfs_argc(const char *fname, int64_t n, int64_t lo, int64_t hi)
{
    if (n >= lo && n <= hi) return;
    if (lo == hi) rt_fail_fmt("TypeError", "%s() takes exactly %lld argument%s (%lld given)", fname, (long long)lo, lo == 1 ? "" : "s", (long long)n);
    if (n < lo) rt_fail_fmt("TypeError", "%s expected at least %lld argument%s, got %lld", fname, (long long)lo, lo == 1 ? "" : "s", (long long)n);
    rt_fail_fmt("TypeError", "%s expected at most %lld argument%s, got %lld", fname, (long long)hi, hi == 1 ? "" : "s", (long long)n);
}

static int pfs_int_arg(rt_val v)
{
    if (!rt_val_is_int(v) && !rt_val_is_bool(v)) rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
    return (int)rt_val_i48(v);
}

/* ---------- stat_result ---------- */

static rt_class pfs_stat_result_class = { .name = "stat_result" };

static void pfs_put(rt_obj *o, const char *k, rt_val v) { rt_obj_extra_put(o, rt_name_c(k), v); }

#if defined(__APPLE__)
#define PFS_ATIM(st) ((st)->st_atimespec)
#define PFS_MTIM(st) ((st)->st_mtimespec)
#define PFS_CTIM(st) ((st)->st_ctimespec)
#else
#define PFS_ATIM(st) ((st)->st_atim)
#define PFS_MTIM(st) ((st)->st_mtim)
#define PFS_CTIM(st) ((st)->st_ctim)
#endif

static void pfs_put_time(rt_obj *o, const char *fname, const char *nsname, struct timespec ts)
{
    pfs_put(o, fname, rt_val_float((double)ts.tv_sec + (double)ts.tv_nsec * 1e-9));
    if (nsname) pfs_put(o, nsname, rt_val_int((rt_int)ts.tv_sec * 1000000000 + (rt_int)ts.tv_nsec));
}

static rt_val pfs_stat_val(const struct stat *st)
{
    rt_obj *o = rt_obj_new(&pfs_stat_result_class, sizeof(rt_obj));
    pfs_put(o, "st_mode", rt_val_int((rt_int)st->st_mode));
    pfs_put(o, "st_ino", rt_val_int((rt_int)st->st_ino));
    pfs_put(o, "st_dev", rt_val_int((rt_int)st->st_dev));
    pfs_put(o, "st_nlink", rt_val_int((rt_int)st->st_nlink));
    pfs_put(o, "st_uid", rt_val_int((rt_int)st->st_uid));
    pfs_put(o, "st_gid", rt_val_int((rt_int)st->st_gid));
    pfs_put(o, "st_size", rt_val_int((rt_int)st->st_size));
    pfs_put_time(o, "st_atime", "st_atime_ns", PFS_ATIM(st));
    pfs_put_time(o, "st_mtime", "st_mtime_ns", PFS_MTIM(st));
    pfs_put_time(o, "st_ctime", "st_ctime_ns", PFS_CTIM(st));
    pfs_put(o, "st_blksize", rt_val_int((rt_int)st->st_blksize));
    pfs_put(o, "st_blocks", rt_val_int((rt_int)st->st_blocks));
    pfs_put(o, "st_rdev", rt_val_int((rt_int)st->st_rdev));
#if defined(__APPLE__)
    pfs_put(o, "st_flags", rt_val_int((rt_int)st->st_flags));
    pfs_put(o, "st_gen", rt_val_int((rt_int)st->st_gen));
    pfs_put_time(o, "st_birthtime", NULL, st->st_birthtimespec);
#endif
    return rt_val_obj(o);
}

static int pfs_dir_fd_arg(rt_val v, int *has_dfd)
{
    if (rt_val_is_dummy(v) || rt_val_is_none(v)) { *has_dfd = 0; return AT_FDCWD; }
    *has_dfd = 1;
    return pfs_int_arg(v);
}

static rt_val pfs_stat_path(rt_val *a, int64_t n, const char *fname, int follow, int allow_fd)
{
    int has_dfd = 0;
    int dfd = n > 1 ? pfs_dir_fd_arg(a[1], &has_dfd) : AT_FDCWD;
    if (n > 2 && !rt_val_is_dummy(a[2])) follow = rt_val_truthy(a[2]);
    pfs_path path;
    pfs_get_path(a[0], fname, "path", allow_fd, &path);
    struct stat st;
    int r;
    if (path.is_fd) r = fstat(path.fd, &st);
    else if (has_dfd) r = fstatat(dfd, path.p, &st, follow ? 0 : AT_SYMLINK_NOFOLLOW);
    else r = follow ? stat(path.p, &st) : lstat(path.p, &st);
    if (r != 0) pfs_error(errno, path.is_fd ? rt_val_none() : path.orig, rt_val_none());
    return pfs_stat_val(&st);
}

static rt_val posix_stat(rt_val *a, int64_t n) { return pfs_stat_path(a, n, "stat", 1, 1); }
static rt_val posix_lstat(rt_val *a, int64_t n) { return pfs_stat_path(a, n, "lstat", 0, 0); }

static rt_val posix_fstat(rt_val *a, int64_t n)
{
    pfs_argc("fstat", n, 1, 1);
    struct stat st;
    if (fstat(pfs_int_arg(a[0]), &st) != 0) pfs_error(errno, rt_val_none(), rt_val_none());
    return pfs_stat_val(&st);
}

/* ---------- the working directory, the user, links, directories ---------- */

static rt_val pfs_getcwd(int is_bytes)
{
    char buf[PATH_MAX + 1];
    if (!getcwd(buf, sizeof buf)) pfs_error(errno, rt_val_none(), rt_val_none());
    return pfs_text(buf, (int64_t)strlen(buf), is_bytes);
}

static rt_val posix_getcwd(rt_val *a, int64_t n) { (void)a; pfs_argc("getcwd", n, 0, 0); return pfs_getcwd(0); }
static rt_val posix_getcwdb(rt_val *a, int64_t n) { (void)a; pfs_argc("getcwdb", n, 0, 0); return pfs_getcwd(1); }
static rt_val posix_getuid(rt_val *a, int64_t n) { (void)a; pfs_argc("getuid", n, 0, 0); return rt_val_int((rt_int)getuid()); }
static rt_val posix_geteuid(rt_val *a, int64_t n) { (void)a; pfs_argc("geteuid", n, 0, 0); return rt_val_int((rt_int)geteuid()); }
static rt_val posix_getgid(rt_val *a, int64_t n) { (void)a; pfs_argc("getgid", n, 0, 0); return rt_val_int((rt_int)getgid()); }
static rt_val posix_getegid(rt_val *a, int64_t n) { (void)a; pfs_argc("getegid", n, 0, 0); return rt_val_int((rt_int)getegid()); }
static rt_val posix_getpid(rt_val *a, int64_t n) { (void)a; pfs_argc("getpid", n, 0, 0); return rt_val_int((rt_int)getpid()); }
static rt_val posix_getppid(rt_val *a, int64_t n) { (void)a; pfs_argc("getppid", n, 0, 0); return rt_val_int((rt_int)getppid()); }
static rt_val posix_isatty(rt_val *a, int64_t n) { pfs_argc("isatty", n, 1, 1); return rt_val_bool(isatty(pfs_int_arg(a[0])) != 0); }

static rt_val posix_readlink(rt_val *a, int64_t n)
{
    pfs_argc("readlink", n, 1, 1);
    pfs_path path;
    pfs_get_path(a[0], "readlink", "path", 0, &path);
    char buf[PATH_MAX + 1];
    ssize_t len = readlink(path.p, buf, PATH_MAX);
    if (len < 0) pfs_error(errno, path.orig, rt_val_none());
    return pfs_text(buf, (int64_t)len, path.is_bytes);
}

static rt_val posix_mkdir(rt_val *a, int64_t n)
{
    pfs_argc("mkdir", n, 1, 2);
    pfs_path path;
    pfs_get_path(a[0], "mkdir", "path", 0, &path);
    int mode = n > 1 ? pfs_int_arg(a[1]) : 0777;
    if (mkdir(path.p, (mode_t)mode) != 0) pfs_error(errno, path.orig, rt_val_none());
    return rt_val_none();
}

static rt_val posix_rmdir(rt_val *a, int64_t n)
{
    int has_dfd = 0;
    int dfd = n > 1 ? pfs_dir_fd_arg(a[1], &has_dfd) : AT_FDCWD;
    pfs_path path;
    pfs_get_path(a[0], "rmdir", "path", 0, &path);
    int r = has_dfd ? unlinkat(dfd, path.p, AT_REMOVEDIR) : rmdir(path.p);
    if (r != 0) pfs_error(errno, path.orig, rt_val_none());
    return rt_val_none();
}

static rt_val posix_unlink(rt_val *a, int64_t n)
{
    int has_dfd = 0;
    int dfd = n > 1 ? pfs_dir_fd_arg(a[1], &has_dfd) : AT_FDCWD;
    pfs_path path;
    pfs_get_path(a[0], "unlink", "path", 0, &path);
    int r = has_dfd ? unlinkat(dfd, path.p, 0) : unlink(path.p);
    if (r != 0) pfs_error(errno, path.orig, rt_val_none());
    return rt_val_none();
}

static rt_val posix_rename(rt_val *a, int64_t n)
{
    pfs_argc("rename", n, 2, 2);
    pfs_path src, dst;
    pfs_get_path(a[0], "rename", "src", 0, &src);
    pfs_get_path(a[1], "rename", "dst", 0, &dst);
    if (rename(src.p, dst.p) != 0) pfs_error(errno, src.orig, dst.orig);
    return rt_val_none();
}

static rt_val posix_fspath(rt_val *a, int64_t n)
{
    pfs_argc("fspath", n, 1, 1);
    return pfs_fspath_val(a[0]);
}

/* ---------- scandir ---------- */

typedef struct { rt_obj hdr; char *path; int d_type; uint64_t ino; int dir_fd; } pfs_entry;
typedef struct { rt_obj hdr; rt_list *entries; int64_t pos; } pfs_scan;

static rt_val pfs_entry_fn(rt_val *a, int64_t n, const char *meth, rt_class *cls, pfs_entry **out)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || rt_val_obj_ptr(a[0])->cls != cls) rt_fail_fmt("TypeError", "descriptor '%s' requires a 'posix.DirEntry' object", meth);
    *out = (pfs_entry *)rt_val_obj_ptr(a[0]);
    return a[0];
}

static rt_class pfs_entry_class;

static rt_val pfs_entry_stat_val(pfs_entry *e, rt_val self, int follow)
{
    struct stat st;
    int r = e->dir_fd >= 0 ? fstatat(e->dir_fd, e->path, &st, follow ? 0 : AT_SYMLINK_NOFOLLOW) : (follow ? stat(e->path, &st) : lstat(e->path, &st));
    if (r != 0) pfs_error(errno, rt_val_getattr(self, rt_name_c("path")), rt_val_none());
    return pfs_stat_val(&st);
}

/* is_dir / is_file / is_symlink: d_type when it settles the question, else a stat (ENOENT is False, as DirEntry_test_mode does) */
static rt_val pfs_entry_test(rt_val *a, int64_t n, const char *meth, int dt_want, mode_t fmt_want, int symlink_test)
{
    pfs_entry *e;
    rt_val self = pfs_entry_fn(a, n, meth, &pfs_entry_class, &e);
    pfs_argc(meth, n - 1, 0, 1);
    int follow = (n > 1 && !rt_val_is_dummy(a[1])) ? rt_val_truthy(a[1]) : 1;
    if (symlink_test) follow = 0;
    if (e->d_type != DT_UNKNOWN && !(e->d_type == DT_LNK && follow)) return rt_val_bool(e->d_type == dt_want);
    struct stat st;
    int r = e->dir_fd >= 0 ? fstatat(e->dir_fd, e->path, &st, follow ? 0 : AT_SYMLINK_NOFOLLOW) : (follow ? stat(e->path, &st) : lstat(e->path, &st));
    if (r != 0) {
        if (errno == ENOENT) return rt_val_bool(0);
        pfs_error(errno, rt_val_getattr(self, rt_name_c("path")), rt_val_none());
    }
    return rt_val_bool((st.st_mode & S_IFMT) == fmt_want);
}

static rt_val pfs_entry_is_dir(rt_val *a, int64_t n) { return pfs_entry_test(a, n, "is_dir", DT_DIR, S_IFDIR, 0); }
static rt_val pfs_entry_is_file(rt_val *a, int64_t n) { return pfs_entry_test(a, n, "is_file", DT_REG, S_IFREG, 0); }
static rt_val pfs_entry_is_symlink(rt_val *a, int64_t n) { return pfs_entry_test(a, n, "is_symlink", DT_LNK, S_IFLNK, 1); }

static rt_val pfs_entry_stat(rt_val *a, int64_t n)
{
    pfs_entry *e;
    rt_val self = pfs_entry_fn(a, n, "stat", &pfs_entry_class, &e);
    pfs_argc("stat", n - 1, 0, 1);
    return pfs_entry_stat_val(e, self, (n > 1 && !rt_val_is_dummy(a[1])) ? rt_val_truthy(a[1]) : 1);
}

static rt_val pfs_entry_inode(rt_val *a, int64_t n)
{
    pfs_entry *e;
    pfs_entry_fn(a, n, "inode", &pfs_entry_class, &e);
    return rt_val_int((rt_int)e->ino);
}

static rt_val pfs_entry_fspath(rt_val *a, int64_t n)
{
    pfs_entry *e;
    pfs_entry_fn(a, n, "__fspath__", &pfs_entry_class, &e);
    return rt_val_getattr(a[0], rt_name_c("path"));
}

static rt_val pfs_entry_repr(rt_val *a, int64_t n)
{
    pfs_entry *e;
    pfs_entry_fn(a, n, "__repr__", &pfs_entry_class, &e);
    rt_str r = rt_val_repr(rt_val_getattr(a[0], rt_name_c("name")));
    size_t mark = g_sb.len;
    sb_puts("<DirEntry ");
    sb_put(r.p, (size_t)r.len);
    sb_putc('>');
    return rt_val_str(sb_take(mark));
}

#define PFS_FUNC(var, cfn, qual) static rt_func var = { .fn = cfn, .name = qual, .nparams = -1 }
#define PFS_SLOT(label, fobj) RT_SLOT_FN(label, fobj)
static const char *const pfs_follow_pnames[] = { "self", "follow_symlinks" };
static const uint8_t pfs_follow_kwdef[1] = { 1 };
static const rt_sig pfs_follow_sig = { .nposonly = 1, .nkwonly = 1, .kwhasdef = pfs_follow_kwdef };
static rt_func pfsf_is_dir = { .fn = pfs_entry_is_dir, .name = "DirEntry.is_dir", .nparams = 1, .pnames = pfs_follow_pnames, .sig = &pfs_follow_sig };
static rt_func pfsf_is_file = { .fn = pfs_entry_is_file, .name = "DirEntry.is_file", .nparams = 1, .pnames = pfs_follow_pnames, .sig = &pfs_follow_sig };
PFS_FUNC(pfsf_is_symlink, pfs_entry_is_symlink, "DirEntry.is_symlink");
static rt_func pfsf_entry_stat = { .fn = pfs_entry_stat, .name = "DirEntry.stat", .nparams = 1, .pnames = pfs_follow_pnames, .sig = &pfs_follow_sig };
PFS_FUNC(pfsf_inode, pfs_entry_inode, "DirEntry.inode");
PFS_FUNC(pfsf_entry_fspath, pfs_entry_fspath, "DirEntry.__fspath__");
PFS_FUNC(pfsf_entry_repr, pfs_entry_repr, "DirEntry.__repr__");
static rt_slot pfs_entry_slots[] = {
    PFS_SLOT("is_dir", pfsf_is_dir), PFS_SLOT("is_file", pfsf_is_file), PFS_SLOT("is_symlink", pfsf_is_symlink), PFS_SLOT("stat", pfsf_entry_stat),
    PFS_SLOT("inode", pfsf_inode), PFS_SLOT("__fspath__", pfsf_entry_fspath), PFS_SLOT("__repr__", pfsf_entry_repr),
};
static rt_class pfs_entry_class = { .name = "DirEntry", .slots = pfs_entry_slots, .nslots = 7, .size = sizeof(pfs_entry) };

static rt_class pfs_scan_class;

static pfs_scan *pfs_scan_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || rt_val_obj_ptr(a[0])->cls != &pfs_scan_class) rt_fail_fmt("TypeError", "descriptor '%s' requires a 'posix.ScandirIterator' object", meth);
    return (pfs_scan *)rt_val_obj_ptr(a[0]);
}

static rt_val pfs_scan_iter(rt_val *a, int64_t n) { pfs_scan_self(a, n, "__iter__"); return a[0]; }

static rt_val pfs_scan_next(rt_val *a, int64_t n)
{
    pfs_scan *s = pfs_scan_self(a, n, "__next__");
    if (!s->entries || s->pos >= s->entries->len) {
        s->entries = NULL;
        rt_fail("StopIteration", "");
    }
    return rt_list_item(s->entries, s->pos++);
}

static rt_val pfs_scan_close(rt_val *a, int64_t n) { pfs_scan *s = pfs_scan_self(a, n, "close"); s->entries = NULL; return rt_val_none(); }
static rt_val pfs_scan_enter(rt_val *a, int64_t n) { pfs_scan_self(a, n, "__enter__"); return a[0]; }
static rt_val pfs_scan_exit(rt_val *a, int64_t n) { pfs_scan *s = pfs_scan_self(a, n, "__exit__"); s->entries = NULL; return rt_val_none(); }

PFS_FUNC(pfsf_scan_iter, pfs_scan_iter, "ScandirIterator.__iter__");
PFS_FUNC(pfsf_scan_next, pfs_scan_next, "ScandirIterator.__next__");
PFS_FUNC(pfsf_scan_close, pfs_scan_close, "ScandirIterator.close");
PFS_FUNC(pfsf_scan_enter, pfs_scan_enter, "ScandirIterator.__enter__");
PFS_FUNC(pfsf_scan_exit, pfs_scan_exit, "ScandirIterator.__exit__");
static rt_slot pfs_scan_slots[] = {
    PFS_SLOT("__iter__", pfsf_scan_iter), PFS_SLOT("__next__", pfsf_scan_next), PFS_SLOT("close", pfsf_scan_close),
    PFS_SLOT("__enter__", pfsf_scan_enter), PFS_SLOT("__exit__", pfsf_scan_exit),
};
static rt_class pfs_scan_class = { .name = "ScandirIterator", .slots = pfs_scan_slots, .nslots = 5, .size = sizeof(pfs_scan) };

static rt_val posix_scandir(rt_val *a, int64_t n)
{
    pfs_argc("scandir", n, 0, 1);
    pfs_path path;
    if (n == 0 || rt_val_is_none(a[0])) pfs_get_path(rt_val_str(make_str(".", 1)), "scandir", "path", 0, &path);
    else pfs_get_path(a[0], "scandir", "path", 1, &path);
    DIR *d = NULL;
    if (path.is_fd) {
        int dfd = dup(path.fd);
        if (dfd >= 0) {
            d = fdopendir(dfd);
            if (!d) close(dfd);
        }
    } else {
        d = opendir(path.p);
    }
    if (!d) pfs_error(errno, path.is_fd ? rt_val_none() : path.orig, rt_val_none());
    rt_list *entries = rt_list_new();
    size_t plen = path.is_fd ? 0 : (size_t)path.len;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *nm = de->d_name;
        if (nm[0] == '.' && (nm[1] == 0 || (nm[1] == '.' && nm[2] == 0))) continue;
        size_t nlen = strlen(nm);
        pfs_entry *e = (pfs_entry *)rt_obj_new(&pfs_entry_class, sizeof(pfs_entry));
        e->dir_fd = path.is_fd ? path.fd : -1;
        if (path.is_fd) {
            e->path = rt_alloc(nlen + 1);
            memcpy(e->path, nm, nlen + 1);
        } else {
            int slash = plen > 0 && path.p[plen - 1] != '/';
            e->path = rt_alloc(plen + (size_t)slash + nlen + 1);
            memcpy(e->path, path.p, plen);
            if (slash) e->path[plen] = '/';
            memcpy(e->path + plen + (size_t)slash, nm, nlen + 1);
        }
        e->d_type = de->d_type;
        e->ino = (uint64_t)de->d_ino;
        pfs_put(&e->hdr, "name", pfs_text(nm, (int64_t)nlen, path.is_bytes));
        pfs_put(&e->hdr, "path", pfs_text(e->path, (int64_t)strlen(e->path), path.is_bytes));
        rt_list_append(entries, rt_val_obj(&e->hdr));
    }
    closedir(d);
    pfs_scan *s = (pfs_scan *)rt_obj_new(&pfs_scan_class, sizeof(pfs_scan));
    s->entries = entries;
    return rt_val_obj(&s->hdr);
}

/* ---------- processes ---------- */

static void pfs_run_callbacks(rt_list *l, int reverse)
{
    if (!l) return;
    for (int64_t i = 0; i < l->len; i++) rt_val_call(rt_list_item(l, reverse ? l->len - 1 - i : i), NULL, 0);
}

static rt_val posix_fork(rt_val *a, int64_t n)
{
    (void)a;
    pfs_argc("fork", n, 0, 0);
    pfs_run_callbacks(pfs_fork_before, 1);
    pid_t pid = fork();
    if (pid < 0) pfs_error(errno, rt_val_none(), rt_val_none());
    pfs_run_callbacks(pid == 0 ? pfs_fork_child : pfs_fork_parent, 0);
    return rt_val_int((rt_int)pid);
}

static char **pfs_argv(rt_val v, const char *fname)
{
    if (!rt_val_is_list(v) && !rt_val_is_tuple(v)) rt_fail_fmt("TypeError", "%s() arg 2 must be tuple or list", fname);
    int64_t len = rt_val_is_list(v) ? rt_val_list_ptr(v)->len : rt_val_tuple_ptr(v)->len;
    if (rt_val_is_list(v) && rt_val_list_ptr(v)->kind != RT_LIST_VAL) rt_list_box(rt_val_list_ptr(v));
    const rt_val *items = rt_val_is_list(v) ? rt_val_list_ptr(v)->u.v : rt_val_tuple_ptr(v)->items;
    if (len < 1) rt_fail_fmt("ValueError", "%s() arg 2 must not be empty", fname);
    char **argv = rt_alloc((size_t)(len + 1) * sizeof *argv);
    for (int64_t i = 0; i < len; i++) {
        pfs_path p;
        pfs_get_path(items[i], fname, "args", 0, &p);
        argv[i] = p.p;
    }
    argv[len] = NULL;
    if (argv[0][0] == 0) rt_fail_fmt("ValueError", "%s() arg 2 first element cannot be empty", fname);
    return argv;
}

static rt_val posix_execv(rt_val *a, int64_t n)
{
    pfs_argc("execv", n, 2, 2);
    pfs_path path;
    pfs_get_path(a[0], "execv", "path", 0, &path);
    char **argv = pfs_argv(a[1], "execv");
    execv(path.p, argv);
    pfs_error(errno, rt_val_none(), rt_val_none());
}

static rt_val posix_execve(rt_val *a, int64_t n)
{
    pfs_argc("execve", n, 3, 3);
    pfs_path path;
    pfs_get_path(a[0], "execve", "path", 0, &path);
    char **argv = pfs_argv(a[1], "execve");
    if (!rt_val_is_dict(a[2])) rt_fail("TypeError", "execve: environment must be a mapping object");
    rt_dict *d = rt_val_dict_ptr(a[2]);
    char **envp = rt_alloc((size_t)(d->len + 1) * sizeof *envp);
    int64_t k = 0;
    for (int64_t i = 0; i < d->nent; i++) {
        const rt_dict_entry *e = &d->ent[i];
        if (rt_val_is_dummy(e->key)) continue;
        pfs_path key, val;
        pfs_get_path(e->key, "execve", "environment key", 0, &key);
        pfs_get_path(e->value, "execve", "environment value", 0, &val);
        if (memchr(key.p, '=', (size_t)key.len)) rt_fail("ValueError", "illegal environment variable name");
        char *kv = rt_alloc((size_t)(key.len + val.len) + 2);
        memcpy(kv, key.p, (size_t)key.len);
        kv[key.len] = '=';
        memcpy(kv + key.len + 1, val.p, (size_t)val.len + 1);
        envp[k++] = kv;
    }
    envp[k] = NULL;
    execve(path.p, argv, envp);
    pfs_error(errno, rt_val_none(), rt_val_none());
}

static rt_val posix_waitpid(rt_val *a, int64_t n)
{
    pfs_argc("waitpid", n, 2, 2);
    pid_t pid = (pid_t)pfs_int_arg(a[0]);
    int options = pfs_int_arg(a[1]), status = 0;
    pid_t res;
    do {
        rt_gc_detach_guard dg;
        rt_gc_detach_enter(&dg);
        res = waitpid(pid, &status, options);
        int err = errno;
        rt_gc_detach_leave(&dg);
        errno = err;
    } while (res < 0 && errno == EINTR);
    if (res < 0) pfs_error(errno, rt_val_none(), rt_val_none());
    rt_tuple *t = rt_tuple_new(2);
    t->items[0] = rt_val_int((rt_int)res);
    t->items[1] = rt_val_int((rt_int)status);
    return rt_val_tuple(t);
}

static rt_val posix_waitstatus_to_exitcode(rt_val *a, int64_t n)
{
    pfs_argc("waitstatus_to_exitcode", n, 1, 1);
    int status = pfs_int_arg(a[0]);
    if (WIFEXITED(status)) return rt_val_int((rt_int)WEXITSTATUS(status));
    if (WIFSIGNALED(status)) return rt_val_int(-(rt_int)WTERMSIG(status));
    rt_fail_fmt("ValueError", "invalid wait status: %d", status);
}

static rt_val posix_wifstopped(rt_val *a, int64_t n)
{
    pfs_argc("WIFSTOPPED", n, 1, 1);
    int status = pfs_int_arg(a[0]);                       /* the macro takes the address of its argument */
    return rt_val_bool(WIFSTOPPED(status));
}

static const char *const pfs_stat_pnames[] = { "path", "dir_fd", "follow_symlinks" };
static const uint8_t pfs_stat_kwdef[2] = { 1, 1 };
static const rt_sig pfs_stat_sig = { .nposonly = 0, .nkwonly = 2, .kwhasdef = pfs_stat_kwdef };
static rt_func posixf_stat = { .fn = posix_stat, .name = "stat", .nparams = 1, .pnames = pfs_stat_pnames, .sig = &pfs_stat_sig };
static const char *const pfs_dirfd_pnames[] = { "path", "dir_fd" };
static const uint8_t pfs_dirfd_kwdef[1] = { 1 };
static const rt_sig pfs_dirfd_sig = { .nposonly = 0, .nkwonly = 1, .kwhasdef = pfs_dirfd_kwdef };
static rt_func posixf_lstat = { .fn = posix_lstat, .name = "lstat", .nparams = 1, .pnames = pfs_dirfd_pnames, .sig = &pfs_dirfd_sig };
SYS_FUNC(posixf_fstat, posix_fstat, "fstat");
SYS_FUNC(posixf_getcwd, posix_getcwd, "getcwd");
SYS_FUNC(posixf_getcwdb, posix_getcwdb, "getcwdb");
SYS_FUNC(posixf_getuid, posix_getuid, "getuid");
SYS_FUNC(posixf_geteuid, posix_geteuid, "geteuid");
SYS_FUNC(posixf_getgid, posix_getgid, "getgid");
SYS_FUNC(posixf_getegid, posix_getegid, "getegid");
SYS_FUNC(posixf_getpid, posix_getpid, "getpid");
SYS_FUNC(posixf_getppid, posix_getppid, "getppid");
SYS_FUNC(posixf_isatty, posix_isatty, "isatty");
SYS_FUNC(posixf_readlink, posix_readlink, "readlink");
SYS_FUNC(posixf_mkdir, posix_mkdir, "mkdir");
static rt_func posixf_rmdir = { .fn = posix_rmdir, .name = "rmdir", .nparams = 1, .pnames = pfs_dirfd_pnames, .sig = &pfs_dirfd_sig };
static rt_func posixf_unlink = { .fn = posix_unlink, .name = "unlink", .nparams = 1, .pnames = pfs_dirfd_pnames, .sig = &pfs_dirfd_sig };
SYS_FUNC(posixf_rename, posix_rename, "rename");
SYS_FUNC(posixf_fspath, posix_fspath, "fspath");
SYS_FUNC(posixf_scandir, posix_scandir, "scandir");
SYS_FUNC(posixf_fork, posix_fork, "fork");
SYS_FUNC(posixf_execv, posix_execv, "execv");
SYS_FUNC(posixf_execve, posix_execve, "execve");
SYS_FUNC(posixf_waitpid, posix_waitpid, "waitpid");
SYS_FUNC(posixf_waitstatus_to_exitcode, posix_waitstatus_to_exitcode, "waitstatus_to_exitcode");
SYS_FUNC(posixf_wifstopped, posix_wifstopped, "WIFSTOPPED");
static rt_val posix_open(rt_val *a, int64_t n)
{
    int has_dfd = 0;
    int dfd = n > 3 ? pfs_dir_fd_arg(a[3], &has_dfd) : AT_FDCWD;
    pfs_path p;
    pfs_get_path(a[0], "open", "path", 0, &p);
    int flags = pfs_int_arg(a[1]);
    int mode = (n > 2 && !rt_val_is_dummy(a[2])) ? pfs_int_arg(a[2]) : 0777;
    int fd;
    do {
        fd = has_dfd ? openat(dfd, p.p, flags | O_CLOEXEC, mode) : open(p.p, flags | O_CLOEXEC, mode);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) pfs_error(errno, p.orig, rt_val_none());
    return rt_val_int((rt_int)fd);
}
static rt_val posix_close(rt_val *a, int64_t n)
{
    pfs_argc("close", n, 1, 1);
    if (close(pfs_int_arg(a[0])) < 0) pfs_error(errno, rt_val_none(), rt_val_none());
    return rt_val_none();
}
static rt_val posix_read(rt_val *a, int64_t n)
{
    pfs_argc("read", n, 2, 2);
    int fd = pfs_int_arg(a[0]);
    if (!rt_val_is_int(a[1]) && !rt_val_is_bool(a[1])) rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(a[1]));
    if (rt_val_i48(a[1]) < 0) pfs_error(EINVAL, rt_val_none(), rt_val_none());
    size_t len = (size_t)rt_val_i48(a[1]);
    char *buf = rt_alloc(len ? len : 1);
    ssize_t got;
    do {
        rt_gc_detach_guard dg;
        rt_gc_detach_enter(&dg);
        got = read(fd, buf, len);
        int err = errno;
        rt_gc_detach_leave(&dg);
        errno = err;
    } while (got < 0 && errno == EINTR);
    if (got < 0) pfs_error(errno, rt_val_none(), rt_val_none());
    return rt_bytes_from(buf, (int64_t)got);
}
static rt_val posix_write(rt_val *a, int64_t n)
{
    pfs_argc("write", n, 2, 2);
    int fd = pfs_int_arg(a[0]);
    if (!RT_BYTESLIKE_P(a[1])) rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(a[1]));
    const unsigned char *ptr = rt_val_bytes_ptr(a[1])->p;
    int64_t blen = rt_val_bytes_ptr(a[1])->len;
    if (by_strided(a[1])) {
        unsigned char *tmp = blen > 0 ? (unsigned char *)rt_alloc_atomic((size_t)blen) : NULL;
        for (int64_t i = 0; i < blen; i++) tmp[i] = rt_val_bytes_ptr(a[1])->p[i * rt_val_bytes_ptr(a[1])->stride];
        ptr = tmp;
    }
    ssize_t put;
    do {
        rt_gc_detach_guard dg;
        rt_gc_detach_enter(&dg);
        put = write(fd, ptr, (size_t)blen);
        int err = errno;
        rt_gc_detach_leave(&dg);
        errno = err;
    } while (put < 0 && errno == EINTR);
    if (put < 0) pfs_error(errno, rt_val_none(), rt_val_none());
    return rt_val_int((rt_int)put);
}
static rt_val posix_access(rt_val *a, int64_t n)
{
    pfs_argc("access", n, 2, 2);
    pfs_path p;
    pfs_get_path(a[0], "access", "path", 0, &p);
    int mode = pfs_int_arg(a[1]);
    return rt_val_bool(access(p.p, mode) == 0);
}
static rt_val posix_chmod(rt_val *a, int64_t n)
{
    pfs_argc("chmod", n, 2, 2);
    pfs_path p;
    pfs_get_path(a[0], "chmod", "path", 0, &p);
    int mode = pfs_int_arg(a[1]);
    if (chmod(p.p, (mode_t)mode) < 0) pfs_error(errno, p.orig, rt_val_none());
    return rt_val_none();
}
static rt_val posix_symlink(rt_val *a, int64_t n)
{
    pfs_argc("symlink", n, 2, 3);
    pfs_path src, dst;
    pfs_get_path(a[0], "symlink", "src", 0, &src);
    pfs_get_path(a[1], "symlink", "dst", 0, &dst);
    if (symlink(src.p, dst.p) < 0) pfs_error(errno, src.orig, dst.orig);
    return rt_val_none();
}
static rt_val posix_lseek(rt_val *a, int64_t n)
{
    pfs_argc("lseek", n, 3, 3);
    int fd = pfs_int_arg(a[0]);
    off_t pos = (off_t)rt_val_as_int(a[1]);
    int whence = pfs_int_arg(a[2]);
    off_t res = lseek(fd, pos, whence);
    if (res == (off_t)-1) pfs_error(errno, rt_val_none(), rt_val_none());
    return rt_val_int((rt_int)res);
}
static rt_val posix_listdir(rt_val *a, int64_t n)
{
    pfs_argc("listdir", n, 0, 1);
    pfs_path p;
    if (n == 0 || rt_val_is_none(a[0])) { p.p = "."; p.is_bytes = false; p.orig = cstr_val("."); }
    else pfs_get_path(a[0], "listdir", "path", 0, &p);
    DIR *d = opendir(p.p);
    if (!d) pfs_error(errno, p.orig, rt_val_none());
    rt_list *out = rt_list_new();
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        size_t nl = strlen(ent->d_name);
        rt_list_append(out, p.is_bytes ? rt_bytes_from(ent->d_name, (int64_t)nl) : rt_val_str(make_str(ent->d_name, nl)));
    }
    closedir(d);
    return rt_val_list(out);
}
static const char *const pfs_open_pnames[] = { "path", "flags", "mode", "dir_fd" };
static rt_val pfs_open_dflts[1] = { RT_VAL_INT_INIT(0777) };
static const uint8_t pfs_open_kwdef[1] = { 1 };
static const rt_sig pfs_open_sig = { .nposonly = 0, .nkwonly = 1, .kwhasdef = pfs_open_kwdef };
static rt_func posixf_open = { .fn = posix_open, .name = "open", .nparams = 3, .ndefaults = 1, .defaults = pfs_open_dflts, .pnames = pfs_open_pnames, .sig = &pfs_open_sig };
SYS_FUNC(posixf_close, posix_close, "close");
SYS_FUNC(posixf_read, posix_read, "read");
SYS_FUNC(posixf_write, posix_write, "write");
SYS_FUNC(posixf_access, posix_access, "access");
SYS_FUNC(posixf_chmod, posix_chmod, "chmod");
SYS_FUNC(posixf_symlink, posix_symlink, "symlink");
SYS_FUNC(posixf_lseek, posix_lseek, "lseek");
SYS_FUNC(posixf_listdir, posix_listdir, "listdir");

/* ---------- terminal_size ---------- */

static rt_class pfs_terminal_size_class;

static rt_val pfs_ts_init(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "os.terminal_size() takes 1 argument (%lld given)", (long long)(n - 1));
    if (!rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &pfs_terminal_size_class))
        rt_fail("TypeError", "descriptor '__init__' requires an 'os.terminal_size' object");
    rt_iter it = rt_val_iter(a[1]);
    rt_val item;
    rt_val vals[2];
    int64_t cnt = 0;
    while (rt_iter_next(&it, &item)) {
        if (cnt < 2) vals[cnt] = item;
        cnt++;
    }
    if (cnt != 2) rt_fail_fmt("TypeError", "os.terminal_size() takes a 2-sequence (%lld-sequence given)", (long long)cnt);
    rt_pobj *po = (rt_pobj *)rt_val_obj_ptr(a[0]);
    po->payload = rt_val_tuple(rt_tuple_from(2, vals));
    pfs_put(rt_val_obj_ptr(a[0]), "columns", vals[0]);
    pfs_put(rt_val_obj_ptr(a[0]), "lines", vals[1]);
    return rt_val_none();
}

static rt_val pfs_ts_repr(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &pfs_terminal_size_class))
        rt_fail("TypeError", "descriptor '__repr__' requires an 'os.terminal_size' object");
    rt_pobj *po = (rt_pobj *)rt_val_obj_ptr(a[0]);
    rt_val c = rt_val_is_tuple(po->payload) && rt_val_tuple_ptr(po->payload)->len >= 2 ? rt_val_tuple_ptr(po->payload)->items[0] : rt_val_int(0);
    rt_val l = rt_val_is_tuple(po->payload) && rt_val_tuple_ptr(po->payload)->len >= 2 ? rt_val_tuple_ptr(po->payload)->items[1] : rt_val_int(0);
    rt_str cr = rt_val_repr(c);
    rt_str lr = rt_val_repr(l);
    size_t mark = g_sb.len;
    sb_puts("os.terminal_size(columns=");
    sb_put(cr.p, (size_t)cr.len);
    sb_puts(", lines=");
    sb_put(lr.p, (size_t)lr.len);
    sb_putc(')');
    return rt_val_str(sb_take(mark));
}

PFS_FUNC(pfsf_ts_init, pfs_ts_init, "terminal_size.__init__");
PFS_FUNC(pfsf_ts_repr, pfs_ts_repr, "terminal_size.__repr__");
static rt_slot pfs_ts_slots[] = {
    PFS_SLOT("__init__", pfsf_ts_init),
    PFS_SLOT("__repr__", pfsf_ts_repr),
};
static rt_class *pfs_ts_bases[1] = { &rt_type_tuple };
static rt_class pfs_terminal_size_class = {
    .name = "terminal_size",
    .slots = pfs_ts_slots,
    .nslots = 2,
    .size = sizeof(rt_pobj),
    .bases = pfs_ts_bases,
    .nbases = 1,
};

static rt_val posix_get_terminal_size(rt_val *a, int64_t n)
{
    if (n > 1) rt_fail_fmt("TypeError", "get_terminal_size() takes at most 1 argument (%lld given)", (long long)n);
    int fd = STDOUT_FILENO;
    if (n == 1) {
        int64_t v = tm_int_arg(a[0]);
        if (v < INT_MIN || v > INT_MAX) rt_fail("OverflowError", "Python int too large to convert to C int");
        fd = (int)v;
    }
#if defined(__unix__) || defined(__APPLE__)
    struct winsize ws;
    memset(&ws, 0, sizeof ws);
    if (ioctl(fd, TIOCGWINSZ, &ws) < 0) pfs_error(errno, rt_val_none(), rt_val_none());
    rt_val vals[2] = { rt_val_int((rt_int)ws.ws_col), rt_val_int((rt_int)ws.ws_row) };
#else
    (void)fd;
    rt_val vals[2] = { rt_val_int(80), rt_val_int(24) };
#endif
    rt_pobj *po = (rt_pobj *)rt_obj_new(&pfs_terminal_size_class, sizeof(rt_pobj));
    po->payload = rt_val_tuple(rt_tuple_from(2, vals));
    pfs_put(&po->hdr, "columns", vals[0]);
    pfs_put(&po->hdr, "lines", vals[1]);
    return rt_val_obj(&po->hdr);
}
SYS_FUNC(posixf_get_terminal_size, posix_get_terminal_size, "get_terminal_size");

static rt_class pfs_uname_result_class;

static rt_val pfs_uname_init(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "posix.uname_result() takes 1 argument (%lld given)", (long long)(n - 1));
    if (!rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &pfs_uname_result_class))
        rt_fail("TypeError", "descriptor '__init__' requires a 'posix.uname_result' object");
    rt_iter it = rt_val_iter(a[1]);
    rt_val item, vals[5];
    int64_t cnt = 0;
    while (rt_iter_next(&it, &item)) {
        if (cnt < 5) vals[cnt] = item;
        cnt++;
    }
    if (cnt != 5) rt_fail_fmt("TypeError", "posix.uname_result() takes a 5-sequence (%lld-sequence given)", (long long)cnt);
    rt_pobj *po = (rt_pobj *)rt_val_obj_ptr(a[0]);
    po->payload = rt_val_tuple(rt_tuple_from(5, vals));
    pfs_put(rt_val_obj_ptr(a[0]), "sysname", vals[0]);
    pfs_put(rt_val_obj_ptr(a[0]), "nodename", vals[1]);
    pfs_put(rt_val_obj_ptr(a[0]), "release", vals[2]);
    pfs_put(rt_val_obj_ptr(a[0]), "version", vals[3]);
    pfs_put(rt_val_obj_ptr(a[0]), "machine", vals[4]);
    return rt_val_none();
}

static rt_val pfs_uname_repr(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &pfs_uname_result_class))
        rt_fail("TypeError", "descriptor '__repr__' requires a 'posix.uname_result' object");
    static const char *const fnames[5] = { "sysname", "nodename", "release", "version", "machine" };
    rt_pobj *po = (rt_pobj *)rt_val_obj_ptr(a[0]);
    size_t mark = g_sb.len;
    sb_puts("posix.uname_result(");
    for (int i = 0; i < 5; i++) {
        if (i > 0) sb_puts(", ");
        sb_puts(fnames[i]);
        sb_putc('=');
        rt_val fv = (rt_val_is_tuple(po->payload) && rt_val_tuple_ptr(po->payload)->len >= 5) ? rt_val_tuple_ptr(po->payload)->items[i] : sys_cstr("");
        rt_str fr = rt_val_repr(fv);
        sb_put(fr.p, (size_t)fr.len);
    }
    sb_putc(')');
    return rt_val_str(sb_take(mark));
}

PFS_FUNC(pfsf_uname_init, pfs_uname_init, "uname_result.__init__");
PFS_FUNC(pfsf_uname_repr, pfs_uname_repr, "uname_result.__repr__");
static rt_slot pfs_uname_slots[] = {
    PFS_SLOT("__init__", pfsf_uname_init),
    PFS_SLOT("__repr__", pfsf_uname_repr),
};
static rt_class pfs_uname_result_class = {
    .name = "uname_result",
    .slots = pfs_uname_slots,
    .nslots = 2,
    .size = sizeof(rt_pobj),
    .bases = pfs_ts_bases,
    .nbases = 1,
};

static rt_val posix_uname(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "uname() takes no arguments (%lld given)", (long long)n);
#if defined(__unix__) || defined(__APPLE__)
    struct utsname u;
    if (uname(&u) != 0) pfs_error(errno, rt_val_none(), rt_val_none());
    rt_val vals[5] = {
        sys_cstr(u.sysname),
        sys_cstr(u.nodename),
        sys_cstr(u.release),
        sys_cstr(u.version),
        sys_cstr(u.machine),
    };
#else
    rt_val vals[5] = { sys_cstr(""), sys_cstr(""), sys_cstr(""), sys_cstr(""), sys_cstr("") };
#endif
    rt_pobj *po = (rt_pobj *)rt_obj_new(&pfs_uname_result_class, sizeof(rt_pobj));
    po->payload = rt_val_tuple(rt_tuple_from(5, vals));
    pfs_put(&po->hdr, "sysname", vals[0]);
    pfs_put(&po->hdr, "nodename", vals[1]);
    pfs_put(&po->hdr, "release", vals[2]);
    pfs_put(&po->hdr, "version", vals[3]);
    pfs_put(&po->hdr, "machine", vals[4]);
    return rt_val_obj(&po->hdr);
}
SYS_FUNC(posixf_uname, posix_uname, "uname");

static rt_val posix_pipe(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "pipe() takes no arguments (%lld given)", (long long)n);
    int fds[2];
    if (pipe(fds) != 0) pfs_error(errno, rt_val_none(), rt_val_none());
    for (int i = 0; i < 2; i++) {
        int fl = fcntl(fds[i], F_GETFD);
        if (fl >= 0) (void)fcntl(fds[i], F_SETFD, fl | FD_CLOEXEC);
    }
    rt_val pair[2] = { rt_val_int(fds[0]), rt_val_int(fds[1]) };
    return rt_val_tuple(rt_tuple_from(2, pair));
}
SYS_FUNC(posixf_pipe, posix_pipe, "pipe");

static rt_val posix_dup(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "dup() takes exactly one argument (%lld given)", (long long)n);
    int fd = (int)tm_int_arg(a[0]);
    int nfd = dup(fd);
    if (nfd < 0) pfs_error(errno, rt_val_none(), rt_val_none());
    int fl = fcntl(nfd, F_GETFD);
    if (fl >= 0) (void)fcntl(nfd, F_SETFD, fl | FD_CLOEXEC);
    return rt_val_int(nfd);
}
SYS_FUNC(posixf_dup, posix_dup, "dup");

static rt_val posix_kill(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "kill() takes exactly 2 arguments (%lld given)", (long long)n);
    pid_t pid = (pid_t)tm_int_arg(a[0]);
    int sig = (int)tm_int_arg(a[1]);
    if (kill(pid, sig) != 0) pfs_error(errno, rt_val_none(), rt_val_none());
    return rt_val_none();
}
SYS_FUNC(posixf_kill, posix_kill, "kill");

static rt_val posix_set_blocking(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "set_blocking() takes exactly 2 arguments (%lld given)", (long long)n);
    int fd = (int)tm_int_arg(a[0]);
    int blocking = rt_val_truthy(a[1]);
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0) pfs_error(errno, rt_val_none(), rt_val_none());
    if (blocking) fl &= ~O_NONBLOCK;
    else fl |= O_NONBLOCK;
    if (fcntl(fd, F_SETFL, fl) < 0) pfs_error(errno, rt_val_none(), rt_val_none());
    return rt_val_none();
}
SYS_FUNC(posixf_set_blocking, posix_set_blocking, "set_blocking");

static rt_val posix_get_blocking(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "get_blocking() takes exactly one argument (%lld given)", (long long)n);
    int fd = (int)tm_int_arg(a[0]);
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0) pfs_error(errno, rt_val_none(), rt_val_none());
    return rt_val_bool((fl & O_NONBLOCK) == 0);
}
SYS_FUNC(posixf_get_blocking, posix_get_blocking, "get_blocking");

static rt_val posix_get_inheritable(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "get_inheritable() takes exactly one argument (%lld given)", (long long)n);
    int fd = (int)tm_int_arg(a[0]);
    int fl = fcntl(fd, F_GETFD);
    if (fl < 0) pfs_error(errno, rt_val_none(), rt_val_none());
    return rt_val_bool((fl & FD_CLOEXEC) == 0);
}
SYS_FUNC(posixf_get_inheritable, posix_get_inheritable, "get_inheritable");

static rt_val posix_set_inheritable(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "set_inheritable() takes exactly 2 arguments (%lld given)", (long long)n);
    int fd = (int)tm_int_arg(a[0]);
    int inh = rt_val_truthy(a[1]);
    int fl = fcntl(fd, F_GETFD);
    if (fl < 0) pfs_error(errno, rt_val_none(), rt_val_none());
    if (inh) fl &= ~FD_CLOEXEC;
    else fl |= FD_CLOEXEC;
    if (fcntl(fd, F_SETFD, fl) < 0) pfs_error(errno, rt_val_none(), rt_val_none());
    return rt_val_none();
}
SYS_FUNC(posixf_set_inheritable, posix_set_inheritable, "set_inheritable");

static rt_val posix_setsid(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "setsid() takes no arguments (%lld given)", (long long)n);
    pid_t sid = setsid();
    if (sid == (pid_t)-1) pfs_error(errno, rt_val_none(), rt_val_none());
    return rt_val_int((int64_t)sid);
}
SYS_FUNC(posixf_setsid, posix_setsid, "setsid");

static rt_val posix_openpty(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "openpty() takes no arguments (%lld given)", (long long)n);
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) pfs_error(errno, rt_val_none(), rt_val_none());
    if (grantpt(master) < 0 || unlockpt(master) < 0) {
        int e = errno;
        close(master);
        pfs_error(e, rt_val_none(), rt_val_none());
    }
    const char *name = ptsname(master);
    if (!name) {
        int e = errno;
        close(master);
        pfs_error(e, rt_val_none(), rt_val_none());
    }
    int slave = open(name, O_RDWR | O_NOCTTY);
    if (slave < 0) {
        int e = errno;
        close(master);
        pfs_error(e, rt_val_none(), rt_val_none());
    }
    (void)fcntl(master, F_SETFD, FD_CLOEXEC);
    (void)fcntl(slave, F_SETFD, FD_CLOEXEC);
    rt_val pair[2] = { rt_val_int((int64_t)master), rt_val_int((int64_t)slave) };
    return rt_val_tuple(rt_tuple_from(2, pair));
}
SYS_FUNC(posixf_openpty, posix_openpty, "openpty");

static rt_val posix_wstopsig(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "WSTOPSIG() takes exactly one argument (%lld given)", (long long)n);
    int st = (int)tm_int_arg(a[0]);
    return rt_val_int(WSTOPSIG(st));
}
SYS_FUNC(posixf_wstopsig, posix_wstopsig, "WSTOPSIG");

static void posix_fs_build(rt_obj *m)
{
    nm_set(m, "stat", sys_func_val(&posixf_stat));
    nm_set(m, "lstat", sys_func_val(&posixf_lstat));
    nm_set(m, "fstat", sys_func_val(&posixf_fstat));
    nm_set(m, "getcwd", sys_func_val(&posixf_getcwd));
    nm_set(m, "getcwdb", sys_func_val(&posixf_getcwdb));
    nm_set(m, "getuid", sys_func_val(&posixf_getuid));
    nm_set(m, "geteuid", sys_func_val(&posixf_geteuid));
    nm_set(m, "getgid", sys_func_val(&posixf_getgid));
    nm_set(m, "getegid", sys_func_val(&posixf_getegid));
    nm_set(m, "getpid", sys_func_val(&posixf_getpid));
    nm_set(m, "getppid", sys_func_val(&posixf_getppid));
    nm_set(m, "isatty", sys_func_val(&posixf_isatty));
    nm_set(m, "readlink", sys_func_val(&posixf_readlink));
    nm_set(m, "mkdir", sys_func_val(&posixf_mkdir));
    nm_set(m, "rmdir", sys_func_val(&posixf_rmdir));
    nm_set(m, "unlink", sys_func_val(&posixf_unlink));
    nm_set(m, "remove", sys_func_val(&posixf_unlink));
    nm_set(m, "rename", sys_func_val(&posixf_rename));
    nm_set(m, "fspath", sys_func_val(&posixf_fspath));
    nm_set(m, "scandir", sys_func_val(&posixf_scandir));
    nm_set(m, "fork", sys_func_val(&posixf_fork));
    nm_set(m, "execv", sys_func_val(&posixf_execv));
    nm_set(m, "execve", sys_func_val(&posixf_execve));
    nm_set(m, "waitpid", sys_func_val(&posixf_waitpid));
    nm_set(m, "waitstatus_to_exitcode", sys_func_val(&posixf_waitstatus_to_exitcode));
    nm_set(m, "WIFSTOPPED", sys_func_val(&posixf_wifstopped));
    nm_set(m, "WSTOPSIG", sys_func_val(&posixf_wstopsig));
    nm_set(m, "WNOHANG", rt_val_int(WNOHANG));
    nm_set(m, "pipe", sys_func_val(&posixf_pipe));
    nm_set(m, "dup", sys_func_val(&posixf_dup));
    nm_set(m, "kill", sys_func_val(&posixf_kill));
    nm_set(m, "set_blocking", sys_func_val(&posixf_set_blocking));
    nm_set(m, "get_blocking", sys_func_val(&posixf_get_blocking));
    nm_set(m, "get_inheritable", sys_func_val(&posixf_get_inheritable));
    nm_set(m, "set_inheritable", sys_func_val(&posixf_set_inheritable));
    nm_set(m, "setsid", sys_func_val(&posixf_setsid));
    nm_set(m, "openpty", sys_func_val(&posixf_openpty));
    nm_set(m, "open", sys_func_val(&posixf_open));
    nm_set(m, "close", sys_func_val(&posixf_close));
    nm_set(m, "read", sys_func_val(&posixf_read));
    nm_set(m, "write", sys_func_val(&posixf_write));
    nm_set(m, "access", sys_func_val(&posixf_access));
    nm_set(m, "chmod", sys_func_val(&posixf_chmod));
    nm_set(m, "symlink", sys_func_val(&posixf_symlink));
    nm_set(m, "lseek", sys_func_val(&posixf_lseek));
    nm_set(m, "listdir", sys_func_val(&posixf_listdir));
    nm_set(m, "error", rt_val_class(&rt_exc_OSError));
    nm_set(m, "stat_result", rt_val_class(&pfs_stat_result_class));
    rt_cls_enable();
    rt_class_init(&pfs_terminal_size_class);
    ntab_put((ntab **)&pfs_terminal_size_class.extra, rt_name_c("n_fields"), rt_val_int(2));
    ntab_put((ntab **)&pfs_terminal_size_class.extra, rt_name_c("n_sequence_fields"), rt_val_int(2));
    ntab_put((ntab **)&pfs_terminal_size_class.extra, rt_name_c("n_unnamed_fields"), rt_val_int(0));
    nm_set(m, "terminal_size", rt_val_class(&pfs_terminal_size_class));
    nm_set(m, "get_terminal_size", sys_func_val(&posixf_get_terminal_size));
    rt_class_init(&pfs_uname_result_class);
    ntab_put((ntab **)&pfs_uname_result_class.extra, rt_name_c("n_fields"), rt_val_int(5));
    ntab_put((ntab **)&pfs_uname_result_class.extra, rt_name_c("n_sequence_fields"), rt_val_int(5));
    ntab_put((ntab **)&pfs_uname_result_class.extra, rt_name_c("n_unnamed_fields"), rt_val_int(0));
    nm_set(m, "uname_result", rt_val_class(&pfs_uname_result_class));
    nm_set(m, "uname", sys_func_val(&posixf_uname));
    nm_set(m, "DirEntry", rt_val_class(&pfs_entry_class));
    nm_set(m, "O_RDONLY", rt_val_int(O_RDONLY));
    nm_set(m, "O_WRONLY", rt_val_int(O_WRONLY));
    nm_set(m, "O_RDWR", rt_val_int(O_RDWR));
    nm_set(m, "O_NONBLOCK", rt_val_int(O_NONBLOCK));
    nm_set(m, "O_APPEND", rt_val_int(O_APPEND));
    nm_set(m, "O_CREAT", rt_val_int(O_CREAT));
    nm_set(m, "O_EXCL", rt_val_int(O_EXCL));
    nm_set(m, "O_TRUNC", rt_val_int(O_TRUNC));
    nm_set(m, "O_CLOEXEC", rt_val_int(O_CLOEXEC));
#ifdef O_NOFOLLOW
    nm_set(m, "O_NOFOLLOW", rt_val_int(O_NOFOLLOW));
#endif
#ifdef O_DIRECTORY
    nm_set(m, "O_DIRECTORY", rt_val_int(O_DIRECTORY));
#endif
#ifdef O_NOCTTY
    nm_set(m, "O_NOCTTY", rt_val_int(O_NOCTTY));
#endif
#ifdef O_SYNC
    nm_set(m, "O_SYNC", rt_val_int(O_SYNC));
#endif
#ifdef O_DSYNC
    nm_set(m, "O_DSYNC", rt_val_int(O_DSYNC));
#endif
    nm_set(m, "F_OK", rt_val_int(F_OK));
    nm_set(m, "R_OK", rt_val_int(R_OK));
    nm_set(m, "W_OK", rt_val_int(W_OK));
    nm_set(m, "X_OK", rt_val_int(X_OK));
    nm_set(m, "SEEK_SET", rt_val_int(SEEK_SET));
    nm_set(m, "SEEK_CUR", rt_val_int(SEEK_CUR));
    nm_set(m, "SEEK_END", rt_val_int(SEEK_END));
}
