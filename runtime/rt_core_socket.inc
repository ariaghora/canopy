/* canopy runtime: native core `_socket` (CPython 3.15.3 Modules/socketmodule.c).
 * Included by rt_core_socket.c (and rt.c amalgamation). Decoupled via rt_reg_mod__socket() so
 * programs that never import _socket / socket link zero bytes of this unit.
 * Plain ISO C11 + POSIX guards. */

static rt_class *sock_oserr_bases[1] = { &rt_exc_OSError };

static rt_class sock_gaierror_class = {
    .name = "gaierror",
    .size = sizeof(struct rt_exc),
    .bases = sock_oserr_bases,
    .nbases = 1,
    .is_exc = 1,
};

static rt_class sock_herror_class = {
    .name = "herror",
    .size = sizeof(struct rt_exc),
    .bases = sock_oserr_bases,
    .nbases = 1,
    .is_exc = 1,
};

static int sock_classes_ready = 0;
static int sock_default_has_timeout = 0;
static double sock_default_timeout = -1.0;

static void sock_init_classes(void);

static _Noreturn void sock_raise_oserror(int e)
{
    rt_val args[2] = { rt_val_int(e), sys_cstr(strerror(e)) };
    rt_raise_val(exc_new_instance(&rt_exc_OSError, args, 2));
}

static _Noreturn void sock_raise_oserror_msg(const char *msg)
{
    rt_val arg = sys_cstr(msg);
    rt_raise_val(exc_new_instance(&rt_exc_OSError, &arg, 1));
}

static _Noreturn void sock_raise_timeout(void)
{
    rt_val arg = sys_cstr("timed out");
    rt_raise_val(exc_new_instance(&rt_exc_TimeoutError, &arg, 1));
}

static _Noreturn void sock_raise_gaierror(int e)
{
    sock_init_classes();
#if defined(__unix__) || defined(__APPLE__)
    const char *msg = gai_strerror(e);
#else
    const char *msg = "getaddrinfo failed";
#endif
    rt_val args[2] = { rt_val_int(e), sys_cstr(msg ? msg : "unknown error") };
    rt_raise_val(exc_new_instance(&sock_gaierror_class, args, 2));
}

static _Noreturn void sock_raise_herror(int e)
{
    sock_init_classes();
    const char *msg = "Unknown host";
#if defined(__unix__) || defined(__APPLE__)
#ifdef HOST_NOT_FOUND
    if (e == HOST_NOT_FOUND) msg = "Unknown host";
#endif
#ifdef TRY_AGAIN
    if (e == TRY_AGAIN) msg = "Host name lookup failure";
#endif
#ifdef NO_RECOVERY
    if (e == NO_RECOVERY) msg = "Unknown server error";
#endif
#ifdef NO_DATA
    if (e == NO_DATA) msg = "No address associated with name";
#endif
#endif
    rt_val args[2] = { rt_val_int(e), sys_cstr(msg) };
    rt_raise_val(exc_new_instance(&sock_herror_class, args, 2));
}

static int64_t sock_int_arg(rt_val v)
{
    { rt_int _i; if (rt_big_to_i64(v, &_i)) return _i; }
    if (rt_val_is_big(v)) rt_fail("OverflowError", "Python int too large to convert to C int");
    if (rt_val_is_obj(v)) {
        rt_val idx;
        if (rt_obj_special(v, "__index__", NULL, 0, &idx)) {
            rt_int _i;
            if (rt_big_to_i64(idx, &_i)) return _i;
            if (rt_val_is_big(idx)) rt_fail("OverflowError", "Python int too large to convert to C int");
        }
    }
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
}

static int sock_parse_timeout(rt_val v, int *has_timeout, double *out_sec)
{
    if (rt_val_is_none(v)) {
        *has_timeout = 0;
        *out_sec = -1.0;
        return 1;
    }
    double t = 0.0;
    if (rt_val_is_int(v) || rt_val_is_bool(v)) {
        t = (double)rt_val_i48(v);
    } else if (rt_val_is_float(v)) {
        t = rt_val_flt(v);
    } else if (rt_val_is_big(v)) {
        t = rt_val_flt(rt_val_to_float(v));
    } else {
        rt_fail_fmt("TypeError", "a float is required, not %s", tag_name(v));
    }
    if (isnan(t) || isinf(t) || t < 0.0) {
        rt_fail("ValueError", "Timeout value out of range");
    }
    *has_timeout = 1;
    *out_sec = t;
    return 1;
}

static void sock_need_byteslike(rt_val v, const unsigned char **p, int64_t *n)
{
    if (!by_flat(v, p, n)) {
        rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(v));
    }
}

static void sock_need_writable_buf(rt_val v, unsigned char **p, int64_t *n)
{
    if (rt_val_is_bytearray(v)) {
        *p = rt_val_bytes_ptr(v)->p;
        *n = rt_val_bytes_ptr(v)->len;
        return;
    }
    if (rt_val_is_memview(v)) {
        if (rt_val_bytes_ptr(v)->ro) rt_fail("TypeError", "recv_into() argument 1 must be read-write bytes-like object, not memoryview");
        if (by_strided(v)) by_not_contiguous();
        *p = rt_val_bytes_ptr(v)->p;
        *n = rt_val_bytes_ptr(v)->len;
        return;
    }
    if (rt_ctypes_get_buf) {
        unsigned char *cp = NULL;
        int64_t clen = 0;
        int cro = 0;
        if (rt_ctypes_get_buf(v, &cp, &clen, &cro)) {
            if (cro) rt_fail("TypeError", "recv_into() argument 1 must be read-write bytes-like object");
            *p = cp;
            *n = clen;
            return;
        }
    }
    rt_fail_fmt("TypeError", "recv_into() argument 1 must be read-write bytes-like object, not %s", tag_name(v));
}

static const char *sock_cstr_of(rt_val v, int allow_bytes, char *tmp, size_t tmpcap)
{
    if (rt_val_is_str(v)) {
        if ((size_t)rt_val_str_ptr(v)->len < tmpcap) {
            memcpy(tmp, rt_val_str_ptr(v)->p, (size_t)rt_val_str_ptr(v)->len);
            tmp[rt_val_str_ptr(v)->len] = '\0';
            return tmp;
        }
        char *heap = rt_alloc((size_t)rt_val_str_ptr(v)->len + 1);
        memcpy(heap, rt_val_str_ptr(v)->p, (size_t)rt_val_str_ptr(v)->len);
        heap[rt_val_str_ptr(v)->len] = '\0';
        return heap;
    }
    if (allow_bytes) {
        const unsigned char *p = NULL;
        int64_t n = 0;
        if (by_flat(v, &p, &n)) {
            if ((size_t)n < tmpcap) {
                if (n > 0) memcpy(tmp, p, (size_t)n);
                tmp[n] = '\0';
                return tmp;
            }
            char *heap = rt_alloc((size_t)n + 1);
            if (n > 0) memcpy(heap, p, (size_t)n);
            heap[n] = '\0';
            return heap;
        }
    }
    rt_fail_fmt("TypeError", "must be str%s, not %s", allow_bytes ? " or bytes" : "", tag_name(v));
}

static rt_socket_obj *sock_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &rt_nc__socket_socket)) {
        rt_fail_fmt("TypeError", "descriptor '%s' for '_socket.socket' objects doesn't apply to a '%s' object",
                    meth, n < 1 ? "NoneType" : tag_name(a[0]));
    }
    return (rt_socket_obj *)rt_val_obj_ptr(a[0]);
}

static int sock_get_fd(const rt_socket_obj *s)
{
    return s->fd_plus_1 - 1;
}

static void sock_set_fd(rt_socket_obj *s, int fd)
{
    s->fd_plus_1 = fd < 0 ? 0 : (fd + 1);
}

static int sock_require_fd(const rt_socket_obj *s)
{
    int fd = sock_get_fd(s);
    if (fd < 0) sock_raise_oserror(EBADF);
    return fd;
}

#if defined(__unix__) || defined(__APPLE__)

static double sock_now_monotonic(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec * 1e-6;
}

static void sock_set_fd_nonblock(int fd, int nonblock)
{
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0) sock_raise_oserror(errno);
    if (nonblock) fl |= O_NONBLOCK;
    else fl &= ~O_NONBLOCK;
    if (fcntl(fd, F_SETFL, fl) < 0) sock_raise_oserror(errno);
}

static void sock_set_cloexec(int fd)
{
#ifdef FD_CLOEXEC
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
#else
    (void)fd;
#endif
}

/* Wait until fd is ready for reading (writing=0) or writing (writing=1) before deadline.
 * Returns 1 when ready, 0 on timeout, raises OSError on poll error. */
static int sock_poll_deadline(int fd, int writing, double deadline)
{
    for (;;) {
        double rem = deadline - sock_now_monotonic();
        if (rem <= 0.0) return 0;
        double rem_ms = rem * 1000.0;
        int ms = rem_ms >= (double)INT_MAX ? INT_MAX : (int)ceil(rem_ms);
        if (ms < 1) ms = 1;
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = writing ? POLLOUT : POLLIN;
        pfd.revents = 0;
        rt_gc_detach_guard dg;
        rt_gc_detach_enter(&dg);
        int rc = poll(&pfd, 1, ms);
        int err = errno;
        rt_gc_detach_leave(&dg);
        if (rc > 0) return 1;
        if (rc == 0) {
            if (sock_now_monotonic() >= deadline) return 0;
            continue;
        }
        if (err == EINTR) continue;
        sock_raise_oserror(err);
    }
}

static int sock_is_wouldblock(int e)
{
    if (e == EAGAIN) return 1;
#ifdef EWOULDBLOCK
    if (e == EWOULDBLOCK) return 1;
#endif
    return 0;
}

static void sock_parse_addr(int family, rt_val addr, struct sockaddr_storage *out, socklen_t *out_len)
{
    memset(out, 0, sizeof *out);
    if (family == AF_INET) {
        if (!rt_val_is_tuple(addr) || rt_val_tuple_ptr(addr)->len != 2) {
            rt_fail("TypeError", "AF_INET address must be a tuple of length 2");
        }
        char hbuf[256];
        const char *host = sock_cstr_of(rt_val_tuple_ptr(addr)->items[0], 1, hbuf, sizeof hbuf);
        int64_t port = sock_int_arg(rt_val_tuple_ptr(addr)->items[1]);
        if (port < 0 || port > 65535) {
            rt_fail("OverflowError", "port must be 0-65535.");
        }
        struct sockaddr_in *sin = (struct sockaddr_in *)out;
        sin->sin_family = AF_INET;
        sin->sin_port = htons((uint16_t)port);
        if (host[0] == '\0') {
            sin->sin_addr.s_addr = htonl(INADDR_ANY);
        } else if (strcmp(host, "<broadcast>") == 0) {
            sin->sin_addr.s_addr = htonl(INADDR_BROADCAST);
        } else if (inet_pton(AF_INET, host, &sin->sin_addr) == 1) {
            /* parsed directly */
        } else {
            struct addrinfo hints;
            struct addrinfo *res = NULL;
            memset(&hints, 0, sizeof hints);
            hints.ai_family = AF_INET;
            rt_gc_detach_guard dg;
            rt_gc_detach_enter(&dg);
            int rc = getaddrinfo(host, NULL, &hints, &res);
            rt_gc_detach_leave(&dg);
            if (rc != 0) sock_raise_gaierror(rc);
            if (!res || res->ai_addrlen < (socklen_t)sizeof(struct sockaddr_in)) {
                if (res) freeaddrinfo(res);
                sock_raise_gaierror(EAI_NONAME);
            }
            sin->sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
            freeaddrinfo(res);
        }
        *out_len = (socklen_t)sizeof(struct sockaddr_in);
        return;
    }
#ifdef AF_INET6
    if (family == AF_INET6) {
        if (!rt_val_is_tuple(addr) || rt_val_tuple_ptr(addr)->len < 2 || rt_val_tuple_ptr(addr)->len > 4) {
            rt_fail("TypeError", "AF_INET6 address must be a tuple of length 2 to 4");
        }
        char hbuf[256];
        const char *host = sock_cstr_of(rt_val_tuple_ptr(addr)->items[0], 1, hbuf, sizeof hbuf);
        int64_t port = sock_int_arg(rt_val_tuple_ptr(addr)->items[1]);
        if (port < 0 || port > 65535) {
            rt_fail("OverflowError", "port must be 0-65535.");
        }
        uint32_t flowinfo = 0;
        uint32_t scope_id = 0;
        if (rt_val_tuple_ptr(addr)->len >= 3) {
            int64_t f = sock_int_arg(rt_val_tuple_ptr(addr)->items[2]);
            if (f < 0 || f > 0xfffff) rt_fail("OverflowError", "flowinfo must be 0-1048575.");
            flowinfo = (uint32_t)f;
        }
        if (rt_val_tuple_ptr(addr)->len >= 4) {
            int64_t sc = sock_int_arg(rt_val_tuple_ptr(addr)->items[3]);
            if (sc < 0 || sc > (int64_t)0xffffffffUL) rt_fail("OverflowError", "scope_id out of range");
            scope_id = (uint32_t)sc;
        }
        struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)out;
        sin6->sin6_family = AF_INET6;
        sin6->sin6_port = htons((uint16_t)port);
        sin6->sin6_flowinfo = htonl(flowinfo);
        sin6->sin6_scope_id = scope_id;
        if (host[0] == '\0') {
            sin6->sin6_addr = in6addr_any;
        } else if (inet_pton(AF_INET6, host, &sin6->sin6_addr) == 1) {
            /* parsed directly */
        } else {
            struct addrinfo hints;
            struct addrinfo *res = NULL;
            memset(&hints, 0, sizeof hints);
            hints.ai_family = AF_INET6;
            rt_gc_detach_guard dg;
            rt_gc_detach_enter(&dg);
            int rc = getaddrinfo(host, NULL, &hints, &res);
            rt_gc_detach_leave(&dg);
            if (rc != 0) sock_raise_gaierror(rc);
            if (!res || res->ai_addrlen < (socklen_t)sizeof(struct sockaddr_in6)) {
                if (res) freeaddrinfo(res);
                sock_raise_gaierror(EAI_NONAME);
            }
            struct sockaddr_in6 *r6 = (struct sockaddr_in6 *)res->ai_addr;
            sin6->sin6_addr = r6->sin6_addr;
            if (rt_val_tuple_ptr(addr)->len < 4) sin6->sin6_scope_id = r6->sin6_scope_id;
            freeaddrinfo(res);
        }
        *out_len = (socklen_t)sizeof(struct sockaddr_in6);
        return;
    }
#endif
#ifdef AF_UNIX
    if (family == AF_UNIX) {
        const char *path = NULL;
        int64_t plen = 0;
        if (rt_val_is_str(addr)) {
            path = rt_val_str_ptr(addr)->p;
            plen = rt_val_str_ptr(addr)->len;
        } else {
            const unsigned char *bp = NULL;
            if (by_flat(addr, &bp, &plen)) {
                path = (const char *)bp;
            } else {
                rt_fail_fmt("TypeError", "AF_UNIX path must be str or bytes, not %s", tag_name(addr));
            }
        }
        struct sockaddr_un *un = (struct sockaddr_un *)out;
        un->sun_family = AF_UNIX;
        if ((size_t)plen >= sizeof(un->sun_path)) {
            sock_raise_oserror_msg("AF_UNIX path too long");
        }
        if (plen > 0) memcpy(un->sun_path, path, (size_t)plen);
        un->sun_path[plen] = '\0';
        *out_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (size_t)plen + 1);
        return;
    }
#endif
    sock_raise_oserror(EAFNOSUPPORT);
}

static rt_val sock_format_addr(const struct sockaddr *sa, socklen_t salen)
{
    if (!sa || salen == 0) return rt_val_none();
    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)sa;
        char buf[INET_ADDRSTRLEN];
        if (!inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof buf)) buf[0] = '\0';
        rt_val pair[2] = { sys_cstr(buf), rt_val_int((int64_t)ntohs(sin->sin_port)) };
        return rt_val_tuple(rt_tuple_from(2, pair));
    }
#ifdef AF_INET6
    if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)sa;
        char buf[INET6_ADDRSTRLEN];
        if (!inet_ntop(AF_INET6, &sin6->sin6_addr, buf, sizeof buf)) buf[0] = '\0';
        rt_val quad[4] = {
            sys_cstr(buf),
            rt_val_int((int64_t)ntohs(sin6->sin6_port)),
            rt_val_int((int64_t)ntohl(sin6->sin6_flowinfo)),
            rt_val_int((int64_t)sin6->sin6_scope_id),
        };
        return rt_val_tuple(rt_tuple_from(4, quad));
    }
#endif
#ifdef AF_UNIX
    if (sa->sa_family == AF_UNIX) {
        const struct sockaddr_un *un = (const struct sockaddr_un *)sa;
        size_t off = offsetof(struct sockaddr_un, sun_path);
        if ((size_t)salen <= off) return sys_cstr("");
        size_t max_len = (size_t)salen - off;
        if (max_len > sizeof(un->sun_path)) max_len = sizeof(un->sun_path);
        size_t len = 0;
        while (len < max_len && un->sun_path[len] != '\0') len++;
        char *copy = rt_alloc(len + 1);
        if (len > 0) memcpy(copy, un->sun_path, len);
        copy[len] = '\0';
        return rt_val_str((rt_str){ copy, (int64_t)len });
    }
#endif
    return rt_val_none();
}

static rt_val sock_init(rt_val *a, int64_t n)
{
    sock_init_classes();
    rt_socket_obj *s = sock_self(a, n, "__init__");
    if (n > 5) rt_fail_fmt("TypeError", "socket() takes at most 4 arguments (%lld given)", (long long)(n - 1));

    int family = (n >= 2) ? (int)sock_int_arg(a[1]) : -1;
    int type = (n >= 3) ? (int)sock_int_arg(a[2]) : -1;
    int proto = (n >= 4) ? (int)sock_int_arg(a[3]) : -1;
    rt_val fileno_val = (n >= 5) ? a[4] : rt_val_none();

    if (!rt_val_is_none(fileno_val)) {
        int fd = -1;
        if (rt_val_is_int(fileno_val) || rt_val_is_bool(fileno_val)) {
            fd = (int)rt_val_i48(fileno_val);
        } else {
            rt_val fn = rt_val_getattr_default(fileno_val, rt_name_c("fileno"), rt_val_none());
            if (rt_val_is_none(fn)) {
                fd = (int)sock_int_arg(fileno_val);
            } else {
                fd = (int)sock_int_arg(rt_val_call(fn, NULL, 0));
            }
        }
        if (fd < 0) rt_fail("ValueError", "invalid file descriptor");

        if (family == -1) {
            struct sockaddr_storage ss;
            socklen_t slen = (socklen_t)sizeof ss;
            memset(&ss, 0, sizeof ss);
            if (getsockname(fd, (struct sockaddr *)&ss, &slen) == 0) {
                family = (int)ss.ss_family;
            } else {
                sock_raise_oserror(errno);
            }
        }
        if (type == -1) {
            int st = 0;
            socklen_t stlen = (socklen_t)sizeof st;
            if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &st, &stlen) == 0) {
                type = st;
            } else {
                sock_raise_oserror(errno);
            }
        }
        if (proto == -1) proto = 0;

        sock_set_fd(s, fd);
        s->family = family;
        s->type = type;
        s->proto = proto;
        if (sock_default_has_timeout) {
            s->has_timeout = 1;
            s->timeout_sec = sock_default_timeout;
            sock_set_fd_nonblock(fd, 1);
        } else {
            int fl = fcntl(fd, F_GETFL);
            if (fl >= 0 && (fl & O_NONBLOCK)) {
                s->has_timeout = 1;
                s->timeout_sec = 0.0;
            } else {
                s->has_timeout = 0;
                s->timeout_sec = -1.0;
            }
        }
        return rt_val_none();
    }

    if (family == -1) family = AF_INET;
    if (type == -1) type = SOCK_STREAM;
    if (proto == -1) proto = 0;

    int fd = socket(family, type, proto);
    if (fd < 0) sock_raise_oserror(errno);
    sock_set_cloexec(fd);

    sock_set_fd(s, fd);
    s->family = family;
    s->type = type;
    s->proto = proto;
    if (sock_default_has_timeout) {
        s->has_timeout = 1;
        s->timeout_sec = sock_default_timeout;
        sock_set_fd_nonblock(fd, 1);
    } else {
        s->has_timeout = 0;
        s->timeout_sec = -1.0;
    }
    return rt_val_none();
}

static rt_val sock_repr(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "__repr__");
    char buf[160];
    snprintf(buf, sizeof buf, "<socket object, fd=%d, family=%d, type=%d, proto=%d>",
             sock_get_fd(s), s->family, s->type, s->proto);
    return sys_cstr(buf);
}

static rt_val sock_fileno(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "fileno");
    if (n != 1) rt_fail_fmt("TypeError", "fileno() takes no arguments (%lld given)", (long long)(n - 1));
    return rt_val_int((int64_t)sock_get_fd(s));
}

static rt_val sock_close_meth(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "close");
    if (n != 1) rt_fail_fmt("TypeError", "close() takes no arguments (%lld given)", (long long)(n - 1));
    int fd = sock_get_fd(s);
    if (fd >= 0) {
        sock_set_fd(s, -1);
        int rc;
        do {
            rc = close(fd);
        } while (rc == -1 && errno == EINTR);
        if (rc == -1) sock_raise_oserror(errno);
    }
    return rt_val_none();
}

static rt_val sock_detach(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "detach");
    if (n != 1) rt_fail_fmt("TypeError", "detach() takes no arguments (%lld given)", (long long)(n - 1));
    int fd = sock_get_fd(s);
    sock_set_fd(s, -1);
    return rt_val_int((int64_t)fd);
}

static rt_val sock_bind(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "bind");
    if (n != 2) rt_fail_fmt("TypeError", "bind() takes exactly one argument (%lld given)", (long long)(n - 1));
    int fd = sock_require_fd(s);
    struct sockaddr_storage ss;
    socklen_t slen = 0;
    sock_parse_addr(s->family, a[1], &ss, &slen);
    if (bind(fd, (struct sockaddr *)&ss, slen) < 0) sock_raise_oserror(errno);
    return rt_val_none();
}

static rt_val sock_listen(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "listen");
    if (n > 2) rt_fail_fmt("TypeError", "listen() takes at most 1 argument (%lld given)", (long long)(n - 1));
    int fd = sock_require_fd(s);
    int backlog = SOMAXCONN;
    if (n == 2) {
        int64_t b = sock_int_arg(a[1]);
        if (b < 0) b = 0;
        if (b > INT_MAX) b = INT_MAX;
        backlog = (int)b;
    }
    if (listen(fd, backlog) < 0) sock_raise_oserror(errno);
    return rt_val_none();
}

static rt_val sock_accept_raw(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "_accept");
    if (n != 1) rt_fail_fmt("TypeError", "_accept() takes no arguments (%lld given)", (long long)(n - 1));
    int fd = sock_require_fd(s);
    struct sockaddr_storage ss;
    socklen_t slen = (socklen_t)sizeof ss;
    double deadline = (s->has_timeout && s->timeout_sec > 0.0) ? (sock_now_monotonic() + s->timeout_sec) : 0.0;

    int newfd = -1;
    for (;;) {
        if (s->has_timeout && s->timeout_sec > 0.0) {
            if (!sock_poll_deadline(fd, 0, deadline)) sock_raise_timeout();
        }
        slen = (socklen_t)sizeof ss;
        memset(&ss, 0, sizeof ss);
        rt_gc_detach_guard dg;
        rt_gc_detach_enter(&dg);
        newfd = accept(fd, (struct sockaddr *)&ss, &slen);
        int err = errno;
        rt_gc_detach_leave(&dg);
        if (newfd >= 0) break;
        if (err == EINTR) continue;
        if (s->has_timeout && s->timeout_sec > 0.0 && sock_is_wouldblock(err)) continue;
        sock_raise_oserror(err);
    }
    sock_set_cloexec(newfd);
    rt_val pair[2] = { rt_val_int((int64_t)newfd), sock_format_addr((struct sockaddr *)&ss, slen) };
    return rt_val_tuple(rt_tuple_from(2, pair));
}

static int sock_connect_internal(rt_socket_obj *s, rt_val addr, int raise_on_err)
{
    int fd = sock_require_fd(s);
    struct sockaddr_storage ss;
    socklen_t slen = 0;
    sock_parse_addr(s->family, addr, &ss, &slen);

    double deadline = (s->has_timeout && s->timeout_sec > 0.0) ? (sock_now_monotonic() + s->timeout_sec) : 0.0;
    int rc;
    do {
        rt_gc_detach_guard dg;
        rt_gc_detach_enter(&dg);
        rc = connect(fd, (struct sockaddr *)&ss, slen);
        int err = errno;
        rt_gc_detach_leave(&dg);
        errno = err;
    } while (rc < 0 && errno == EINTR);

    if (rc == 0) return 0;
    int err = errno;
    if (err == EINPROGRESS && s->has_timeout && s->timeout_sec > 0.0) {
        if (!sock_poll_deadline(fd, 1, deadline)) {
            if (raise_on_err) sock_raise_timeout();
            return EAGAIN;
        }
        int so_err = 0;
        socklen_t elen = (socklen_t)sizeof so_err;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &elen) < 0) {
            err = errno;
        } else {
            err = so_err;
        }
        if (err == 0) return 0;
    }
    if (raise_on_err) sock_raise_oserror(err);
    return err;
}

static rt_val sock_connect(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "connect");
    if (n != 2) rt_fail_fmt("TypeError", "connect() takes exactly one argument (%lld given)", (long long)(n - 1));
    sock_connect_internal(s, a[1], 1);
    return rt_val_none();
}

static rt_val sock_connect_ex(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "connect_ex");
    if (n != 2) rt_fail_fmt("TypeError", "connect_ex() takes exactly one argument (%lld given)", (long long)(n - 1));
    int err = sock_connect_internal(s, a[1], 0);
    return rt_val_int((int64_t)err);
}

static ssize_t sock_send_once(rt_socket_obj *s, int fd, const unsigned char *buf, size_t len, int flags, int has_deadline, double deadline)
{
    (void)s;
    for (;;) {
        if (has_deadline) {
            if (!sock_poll_deadline(fd, 1, deadline)) sock_raise_timeout();
        }
        rt_gc_detach_guard dg;
        rt_gc_detach_enter(&dg);
        ssize_t sent = send(fd, buf, len, flags);
        int err = errno;
        rt_gc_detach_leave(&dg);
        if (sent >= 0) return sent;
        if (err == EINTR) continue;
        if (has_deadline && sock_is_wouldblock(err)) continue;
        sock_raise_oserror(err);
    }
}

static rt_val sock_send(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "send");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "send() takes 1 or 2 arguments (%lld given)", (long long)(n - 1));
    int fd = sock_require_fd(s);
    const unsigned char *buf = NULL;
    int64_t len = 0;
    sock_need_byteslike(a[1], &buf, &len);
    int flags = (n >= 3) ? (int)sock_int_arg(a[2]) : 0;
    int has_dl = (s->has_timeout && s->timeout_sec > 0.0);
    double dl = has_dl ? (sock_now_monotonic() + s->timeout_sec) : 0.0;
    ssize_t sent = sock_send_once(s, fd, buf, (size_t)len, flags, has_dl, dl);
    return rt_val_int((int64_t)sent);
}

static rt_val sock_sendall(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "sendall");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "sendall() takes 1 or 2 arguments (%lld given)", (long long)(n - 1));
    int fd = sock_require_fd(s);
    const unsigned char *buf = NULL;
    int64_t len = 0;
    sock_need_byteslike(a[1], &buf, &len);
    int flags = (n >= 3) ? (int)sock_int_arg(a[2]) : 0;
    int has_dl = (s->has_timeout && s->timeout_sec > 0.0);
    double dl = has_dl ? (sock_now_monotonic() + s->timeout_sec) : 0.0;
    int64_t off = 0;
    while (off < len) {
        ssize_t sent = sock_send_once(s, fd, buf + off, (size_t)(len - off), flags, has_dl, dl);
        if (sent == 0) sock_raise_oserror(EPIPE);
        off += (int64_t)sent;
    }
    return rt_val_none();
}

static rt_val sock_sendto(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "sendto");
    if (n != 3 && n != 4) rt_fail_fmt("TypeError", "sendto() takes 2 or 3 arguments (%lld given)", (long long)(n - 1));
    int fd = sock_require_fd(s);
    const unsigned char *buf = NULL;
    int64_t len = 0;
    sock_need_byteslike(a[1], &buf, &len);
    int flags = 0;
    rt_val addr;
    if (n == 3) {
        addr = a[2];
    } else {
        flags = (int)sock_int_arg(a[2]);
        addr = a[3];
    }
    struct sockaddr_storage ss;
    socklen_t slen = 0;
    sock_parse_addr(s->family, addr, &ss, &slen);
    int has_dl = (s->has_timeout && s->timeout_sec > 0.0);
    double dl = has_dl ? (sock_now_monotonic() + s->timeout_sec) : 0.0;
    for (;;) {
        if (has_dl) {
            if (!sock_poll_deadline(fd, 1, dl)) sock_raise_timeout();
        }
        rt_gc_detach_guard dg;
        rt_gc_detach_enter(&dg);
        ssize_t sent = sendto(fd, buf, (size_t)len, flags, (struct sockaddr *)&ss, slen);
        int err = errno;
        rt_gc_detach_leave(&dg);
        if (sent >= 0) return rt_val_int((int64_t)sent);
        if (err == EINTR) continue;
        if (has_dl && sock_is_wouldblock(err)) continue;
        sock_raise_oserror(err);
    }
}

static ssize_t sock_recv_once(rt_socket_obj *s, int fd, unsigned char *buf, size_t len, int flags, struct sockaddr_storage *from, socklen_t *fromlen)
{
    int has_dl = (s->has_timeout && s->timeout_sec > 0.0);
    double dl = has_dl ? (sock_now_monotonic() + s->timeout_sec) : 0.0;
    for (;;) {
        if (has_dl) {
            if (!sock_poll_deadline(fd, 0, dl)) sock_raise_timeout();
        }
        ssize_t got;
        if (from && fromlen) {
            *fromlen = (socklen_t)sizeof(*from);
            memset(from, 0, sizeof(*from));
            rt_gc_detach_guard dg;
            rt_gc_detach_enter(&dg);
            got = recvfrom(fd, buf, len, flags, (struct sockaddr *)from, fromlen);
            int err = errno;
            rt_gc_detach_leave(&dg);
            errno = err;
        } else {
            rt_gc_detach_guard dg;
            rt_gc_detach_enter(&dg);
            got = recv(fd, buf, len, flags);
            int err = errno;
            rt_gc_detach_leave(&dg);
            errno = err;
        }
        if (got >= 0) return got;
        if (errno == EINTR) continue;
        if (has_dl && sock_is_wouldblock(errno)) continue;
        sock_raise_oserror(errno);
    }
}

static rt_val sock_recv(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "recv");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "recv() takes 1 or 2 arguments (%lld given)", (long long)(n - 1));
    int fd = sock_require_fd(s);
    int64_t bufsize = sock_int_arg(a[1]);
    if (bufsize < 0) rt_fail("ValueError", "negative buffersize in recv");
    int flags = (n >= 3) ? (int)sock_int_arg(a[2]) : 0;
    if (bufsize == 0) return rt_bytes_from("", 0);
    rt_bytes *b = by_alloc(bufsize, bufsize);
    ssize_t got = sock_recv_once(s, fd, b->p, (size_t)bufsize, flags, NULL, NULL);
    b->len = (int64_t)got;
    b->p[got] = 0;
    return by_val(RT_T_BYTES, b);
}

static rt_val sock_recv_into(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "recv_into");
    if (n < 2 || n > 4) rt_fail_fmt("TypeError", "recv_into() takes 1 to 3 arguments (%lld given)", (long long)(n - 1));
    int fd = sock_require_fd(s);
    unsigned char *dst = NULL;
    int64_t cap = 0;
    sock_need_writable_buf(a[1], &dst, &cap);
    int64_t nbytes = (n >= 3) ? sock_int_arg(a[2]) : 0;
    int flags = (n >= 4) ? (int)sock_int_arg(a[3]) : 0;
    if (nbytes < 0) rt_fail("ValueError", "negative buffersize in recv_into");
    if (nbytes == 0) nbytes = cap;
    if (nbytes > cap) rt_fail("ValueError", "buffer too small for requested bytes");
    if (nbytes == 0) return rt_val_int(0);
    ssize_t got = sock_recv_once(s, fd, dst, (size_t)nbytes, flags, NULL, NULL);
    return rt_val_int((int64_t)got);
}

static rt_val sock_recvfrom(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "recvfrom");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "recvfrom() takes 1 or 2 arguments (%lld given)", (long long)(n - 1));
    int fd = sock_require_fd(s);
    int64_t bufsize = sock_int_arg(a[1]);
    if (bufsize < 0) rt_fail("ValueError", "negative buffersize in recvfrom");
    int flags = (n >= 3) ? (int)sock_int_arg(a[2]) : 0;
    rt_bytes *b = by_alloc(bufsize > 0 ? bufsize : 1, bufsize > 0 ? bufsize : 1);
    struct sockaddr_storage from;
    socklen_t fromlen = (socklen_t)sizeof from;
    ssize_t got = sock_recv_once(s, fd, b->p, (size_t)bufsize, flags, &from, &fromlen);
    b->len = (int64_t)got;
    b->p[got] = 0;
    rt_val pair[2] = { by_val(RT_T_BYTES, b), sock_format_addr((struct sockaddr *)&from, fromlen) };
    return rt_val_tuple(rt_tuple_from(2, pair));
}

static rt_val sock_recvfrom_into(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "recvfrom_into");
    if (n < 2 || n > 4) rt_fail_fmt("TypeError", "recvfrom_into() takes 1 to 3 arguments (%lld given)", (long long)(n - 1));
    int fd = sock_require_fd(s);
    unsigned char *dst = NULL;
    int64_t cap = 0;
    sock_need_writable_buf(a[1], &dst, &cap);
    int64_t nbytes = (n >= 3) ? sock_int_arg(a[2]) : 0;
    int flags = (n >= 4) ? (int)sock_int_arg(a[3]) : 0;
    if (nbytes < 0) rt_fail("ValueError", "negative buffersize in recvfrom_into");
    if (nbytes == 0) nbytes = cap;
    if (nbytes > cap) rt_fail("ValueError", "nbytes is greater than the length of the buffer");
    struct sockaddr_storage from;
    socklen_t fromlen = (socklen_t)sizeof from;
    ssize_t got = sock_recv_once(s, fd, dst, (size_t)nbytes, flags, &from, &fromlen);
    rt_val pair[2] = { rt_val_int((int64_t)got), sock_format_addr((struct sockaddr *)&from, fromlen) };
    return rt_val_tuple(rt_tuple_from(2, pair));
}

static rt_val sock_shutdown(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "shutdown");
    if (n != 2) rt_fail_fmt("TypeError", "shutdown() takes exactly one argument (%lld given)", (long long)(n - 1));
    int fd = sock_require_fd(s);
    int how = (int)sock_int_arg(a[1]);
    if (shutdown(fd, how) < 0) sock_raise_oserror(errno);
    return rt_val_none();
}

static rt_val sock_setsockopt(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "setsockopt");
    if (n != 4 && n != 5) rt_fail_fmt("TypeError", "setsockopt() takes 3 or 4 arguments (%lld given)", (long long)(n - 1));
    int fd = sock_require_fd(s);
    int level = (int)sock_int_arg(a[1]);
    int optname = (int)sock_int_arg(a[2]);

    if (n == 5) {
        if (!rt_val_is_none(a[3])) rt_fail("TypeError", "setsockopt() expected None for 3rd argument when 4th argument is given");
        int64_t optlen = sock_int_arg(a[4]);
        if (optlen < 0) rt_fail("ValueError", "optlen must be non-negative");
        if (setsockopt(fd, level, optname, NULL, (socklen_t)optlen) < 0) sock_raise_oserror(errno);
        return rt_val_none();
    }

    if (rt_val_is_int(a[3]) || rt_val_is_bool(a[3])) {
        int flag = (int)rt_val_i48(a[3]);
        if (setsockopt(fd, level, optname, &flag, (socklen_t)sizeof flag) < 0) sock_raise_oserror(errno);
        return rt_val_none();
    }
    const unsigned char *buf = NULL;
    int64_t len = 0;
    if (by_flat(a[3], &buf, &len)) {
        if (setsockopt(fd, level, optname, buf, (socklen_t)len) < 0) sock_raise_oserror(errno);
        return rt_val_none();
    }
    int flag = (int)sock_int_arg(a[3]);
    if (setsockopt(fd, level, optname, &flag, (socklen_t)sizeof flag) < 0) sock_raise_oserror(errno);
    return rt_val_none();
}

static rt_val sock_getsockopt(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "getsockopt");
    if (n < 3 || n > 4) rt_fail_fmt("TypeError", "getsockopt() takes 2 or 3 arguments (%lld given)", (long long)(n - 1));
    int fd = sock_require_fd(s);
    int level = (int)sock_int_arg(a[1]);
    int optname = (int)sock_int_arg(a[2]);
    int64_t buflen = (n >= 4) ? sock_int_arg(a[3]) : 0;

    if (buflen == 0) {
        int flag = 0;
        socklen_t flen = (socklen_t)sizeof flag;
        if (getsockopt(fd, level, optname, &flag, &flen) < 0) sock_raise_oserror(errno);
        return rt_val_int((int64_t)flag);
    }
    if (buflen < 0 || buflen > 65536) sock_raise_oserror_msg("getsockopt buflen out of range");
    rt_bytes *b = by_alloc(buflen, buflen);
    socklen_t blen = (socklen_t)buflen;
    if (getsockopt(fd, level, optname, b->p, &blen) < 0) sock_raise_oserror(errno);
    b->len = (int64_t)blen;
    b->p[blen] = 0;
    return by_val(RT_T_BYTES, b);
}

static rt_val sock_getsockname(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "getsockname");
    if (n != 1) rt_fail_fmt("TypeError", "getsockname() takes no arguments (%lld given)", (long long)(n - 1));
    int fd = sock_require_fd(s);
    struct sockaddr_storage ss;
    socklen_t slen = (socklen_t)sizeof ss;
    memset(&ss, 0, sizeof ss);
    if (getsockname(fd, (struct sockaddr *)&ss, &slen) < 0) sock_raise_oserror(errno);
    return sock_format_addr((struct sockaddr *)&ss, slen);
}

static rt_val sock_getpeername(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "getpeername");
    if (n != 1) rt_fail_fmt("TypeError", "getpeername() takes no arguments (%lld given)", (long long)(n - 1));
    int fd = sock_require_fd(s);
    struct sockaddr_storage ss;
    socklen_t slen = (socklen_t)sizeof ss;
    memset(&ss, 0, sizeof ss);
    if (getpeername(fd, (struct sockaddr *)&ss, &slen) < 0) sock_raise_oserror(errno);
    return sock_format_addr((struct sockaddr *)&ss, slen);
}

static rt_val sock_setblocking(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "setblocking");
    if (n != 2) rt_fail_fmt("TypeError", "setblocking() takes exactly one argument (%lld given)", (long long)(n - 1));
    int blocking = rt_val_truthy(a[1]);
    int fd = sock_require_fd(s);
    if (blocking) {
        s->has_timeout = 0;
        s->timeout_sec = -1.0;
        sock_set_fd_nonblock(fd, 0);
    } else {
        s->has_timeout = 1;
        s->timeout_sec = 0.0;
        sock_set_fd_nonblock(fd, 1);
    }
    return rt_val_none();
}

static rt_val sock_getblocking(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "getblocking");
    if (n != 1) rt_fail_fmt("TypeError", "getblocking() takes no arguments (%lld given)", (long long)(n - 1));
    return rt_val_bool(!s->has_timeout || s->timeout_sec != 0.0);
}

static rt_val sock_settimeout(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "settimeout");
    if (n != 2) rt_fail_fmt("TypeError", "settimeout() takes exactly one argument (%lld given)", (long long)(n - 1));
    int has_t = 0;
    double sec = -1.0;
    sock_parse_timeout(a[1], &has_t, &sec);
    int fd = sock_get_fd(s);
    s->has_timeout = has_t;
    s->timeout_sec = sec;
    if (fd >= 0) {
        sock_set_fd_nonblock(fd, has_t ? 1 : 0);
    }
    return rt_val_none();
}

static rt_val sock_gettimeout(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "gettimeout");
    if (n != 1) rt_fail_fmt("TypeError", "gettimeout() takes no arguments (%lld given)", (long long)(n - 1));
    return s->has_timeout ? rt_val_float(s->timeout_sec) : rt_val_none();
}

static rt_val sock_prop_family(rt_val *a, int64_t n) { return rt_val_int((int64_t)sock_self(a, n, "family")->family); }
static rt_val sock_prop_type(rt_val *a, int64_t n) { return rt_val_int((int64_t)sock_self(a, n, "type")->type); }
static rt_val sock_prop_proto(rt_val *a, int64_t n) { return rt_val_int((int64_t)sock_self(a, n, "proto")->proto); }
static rt_val sock_prop_timeout(rt_val *a, int64_t n)
{
    rt_socket_obj *s = sock_self(a, n, "timeout");
    return s->has_timeout ? rt_val_float(s->timeout_sec) : rt_val_none();
}

/* ---------- module-level functions ---------- */

static rt_val sock_mod_socketpair(rt_val *a, int64_t n)
{
    sock_init_classes();
    if (n > 3) rt_fail_fmt("TypeError", "socketpair() takes at most 3 arguments (%lld given)", (long long)n);
#ifdef AF_UNIX
    int family = (n >= 1) ? (int)sock_int_arg(a[0]) : AF_UNIX;
#else
    int family = (n >= 1) ? (int)sock_int_arg(a[0]) : AF_INET;
#endif
    int type = (n >= 2) ? (int)sock_int_arg(a[1]) : SOCK_STREAM;
    int proto = (n >= 3) ? (int)sock_int_arg(a[2]) : 0;

    int sv[2] = { -1, -1 };
    if (socketpair(family, type, proto, sv) < 0) sock_raise_oserror(errno);
    sock_set_cloexec(sv[0]);
    sock_set_cloexec(sv[1]);

    rt_val pair[2];
    for (int i = 0; i < 2; i++) {
        rt_socket_obj *so = (rt_socket_obj *)rt_obj_new(&rt_nc__socket_socket, sizeof(rt_socket_obj));
        sock_set_fd(so, sv[i]);
        so->family = family;
        so->type = type;
        so->proto = proto;
        if (sock_default_has_timeout) {
            so->has_timeout = 1;
            so->timeout_sec = sock_default_timeout;
            sock_set_fd_nonblock(sv[i], 1);
        } else {
            so->has_timeout = 0;
            so->timeout_sec = -1.0;
        }
        pair[i] = rt_val_obj(&so->hdr);
    }
    return rt_val_tuple(rt_tuple_from(2, pair));
}

static rt_val sock_mod_dup(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "dup() takes exactly one argument (%lld given)", (long long)n);
    int fd = (int)sock_int_arg(a[0]);
    if (fd < 0) sock_raise_oserror(EBADF);
    int nfd;
#ifdef F_DUPFD_CLOEXEC
    do {
        nfd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    } while (nfd < 0 && errno == EINTR);
#else
    do {
        nfd = dup(fd);
    } while (nfd < 0 && errno == EINTR);
    if (nfd >= 0) sock_set_cloexec(nfd);
#endif
    if (nfd < 0) sock_raise_oserror(errno);
    return rt_val_int((int64_t)nfd);
}

static rt_val sock_mod_close(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "close() takes exactly one argument (%lld given)", (long long)n);
    int fd = (int)sock_int_arg(a[0]);
    int rc;
    do {
        rc = close(fd);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) sock_raise_oserror(errno);
    return rt_val_none();
}

static rt_val sock_mod_getdefaulttimeout(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "getdefaulttimeout() takes no arguments (%lld given)", (long long)n);
    return sock_default_has_timeout ? rt_val_float(sock_default_timeout) : rt_val_none();
}

static rt_val sock_mod_setdefaulttimeout(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "setdefaulttimeout() takes exactly one argument (%lld given)", (long long)n);
    sock_parse_timeout(a[0], &sock_default_has_timeout, &sock_default_timeout);
    return rt_val_none();
}

static rt_val sock_mod_gethostname(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "gethostname() takes no arguments (%lld given)", (long long)n);
    char buf[1024];
    memset(buf, 0, sizeof buf);
    if (gethostname(buf, sizeof(buf) - 1) < 0) sock_raise_oserror(errno);
    buf[sizeof(buf) - 1] = '\0';
    return sys_cstr(buf);
}

static rt_val sock_mod_gethostbyname(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "gethostbyname() takes exactly one argument (%lld given)", (long long)n);
    char hbuf[256];
    const char *host = sock_cstr_of(a[0], 1, hbuf, sizeof hbuf);
    if (host[0] == '\0') return sys_cstr("0.0.0.0");
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    int rc = getaddrinfo(host, NULL, &hints, &res);
    if (rc != 0) sock_raise_gaierror(rc);
    char ip[INET_ADDRSTRLEN];
    if (!res || !inet_ntop(AF_INET, &((struct sockaddr_in *)res->ai_addr)->sin_addr, ip, sizeof ip)) {
        if (res) freeaddrinfo(res);
        sock_raise_gaierror(EAI_NONAME);
    }
    freeaddrinfo(res);
    return sys_cstr(ip);
}

static rt_val sock_mod_gethostbyname_ex(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "gethostbyname_ex() takes exactly one argument (%lld given)", (long long)n);
    char hbuf[256];
    const char *host = sock_cstr_of(a[0], 1, hbuf, sizeof hbuf);
    struct hostent *hp = gethostbyname(host);
    if (!hp) sock_raise_herror(h_errno);
    rt_list *aliases = rt_list_new();
    if (hp->h_aliases) {
        for (char **p = hp->h_aliases; *p; p++) rt_list_append(aliases, sys_cstr(*p));
    }
    rt_list *addrs = rt_list_new();
    if (hp->h_addr_list) {
        for (char **p = hp->h_addr_list; *p; p++) {
            char ip[INET6_ADDRSTRLEN];
            if (inet_ntop(hp->h_addrtype, *p, ip, sizeof ip)) {
                rt_list_append(addrs, sys_cstr(ip));
            }
        }
    }
    rt_val tri[3] = { sys_cstr(hp->h_name ? hp->h_name : host), rt_val_list(aliases), rt_val_list(addrs) };
    return rt_val_tuple(rt_tuple_from(3, tri));
}

static rt_val sock_mod_gethostbyaddr(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "gethostbyaddr() takes exactly one argument (%lld given)", (long long)n);
    char hbuf[256];
    const char *host = sock_cstr_of(a[0], 1, hbuf, sizeof hbuf);
    struct in_addr in4;
    struct hostent *hp = NULL;
    if (inet_pton(AF_INET, host, &in4) == 1) {
        hp = gethostbyaddr(&in4, (socklen_t)sizeof in4, AF_INET);
    }
#ifdef AF_INET6
    else {
        struct in6_addr in6;
        if (inet_pton(AF_INET6, host, &in6) == 1) {
            hp = gethostbyaddr(&in6, (socklen_t)sizeof in6, AF_INET6);
        } else {
            hp = gethostbyname(host);
        }
    }
#else
    else {
        hp = gethostbyname(host);
    }
#endif
    if (!hp) sock_raise_herror(h_errno);
    rt_list *aliases = rt_list_new();
    if (hp->h_aliases) {
        for (char **p = hp->h_aliases; *p; p++) rt_list_append(aliases, sys_cstr(*p));
    }
    rt_list *addrs = rt_list_new();
    if (hp->h_addr_list) {
        for (char **p = hp->h_addr_list; *p; p++) {
            char ip[INET6_ADDRSTRLEN];
            if (inet_ntop(hp->h_addrtype, *p, ip, sizeof ip)) {
                rt_list_append(addrs, sys_cstr(ip));
            }
        }
    }
    rt_val tri[3] = { sys_cstr(hp->h_name ? hp->h_name : host), rt_val_list(aliases), rt_val_list(addrs) };
    return rt_val_tuple(rt_tuple_from(3, tri));
}

static rt_val sock_mod_getservbyname(rt_val *a, int64_t n)
{
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "getservbyname() takes 1 or 2 arguments (%lld given)", (long long)n);
    char sbuf[128], pbuf[128];
    const char *name = sock_cstr_of(a[0], 0, sbuf, sizeof sbuf);
    const char *proto = (n >= 2 && !rt_val_is_none(a[1])) ? sock_cstr_of(a[1], 0, pbuf, sizeof pbuf) : NULL;
    struct servent *sp = getservbyname(name, proto);
    if (!sp) sock_raise_oserror_msg("service/proto not found");
    return rt_val_int((int64_t)ntohs((uint16_t)sp->s_port));
}

static rt_val sock_mod_getservbyport(rt_val *a, int64_t n)
{
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "getservbyport() takes 1 or 2 arguments (%lld given)", (long long)n);
    int64_t port = sock_int_arg(a[0]);
    if (port < 0 || port > 65535) rt_fail("OverflowError", "getservbyport: port must be 0-65535.");
    char pbuf[128];
    const char *proto = (n >= 2 && !rt_val_is_none(a[1])) ? sock_cstr_of(a[1], 0, pbuf, sizeof pbuf) : NULL;
    struct servent *sp = getservbyport((int)htons((uint16_t)port), proto);
    if (!sp) sock_raise_oserror_msg("port/proto not found");
    return sys_cstr(sp->s_name);
}

static rt_val sock_mod_getprotobyname(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "getprotobyname() takes exactly one argument (%lld given)", (long long)n);
    char pbuf[128];
    const char *name = sock_cstr_of(a[0], 0, pbuf, sizeof pbuf);
    struct protoent *pp = getprotobyname(name);
    if (!pp) sock_raise_oserror_msg("protocol not found");
    return rt_val_int((int64_t)pp->p_proto);
}

static rt_val sock_mod_getaddrinfo(rt_val *a, int64_t n)
{
    if (n < 2 || n > 6) rt_fail_fmt("TypeError", "getaddrinfo() takes 2 to 6 arguments (%lld given)", (long long)n);
    char hbuf[256], pbuf[128];
    const char *hptr = NULL;
    const char *pptr = NULL;

    if (!rt_val_is_none(a[0])) {
        hptr = sock_cstr_of(a[0], 1, hbuf, sizeof hbuf);
    }
    if (rt_val_is_none(a[1])) {
        pptr = NULL;
    } else if (rt_val_is_int(a[1]) || rt_val_is_bool(a[1])) {
        snprintf(pbuf, sizeof pbuf, "%lld", (long long)rt_val_i48(a[1]));
        pptr = pbuf;
    } else {
        pptr = sock_cstr_of(a[1], 1, pbuf, sizeof pbuf);
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = (n >= 3) ? (int)sock_int_arg(a[2]) : 0;
    hints.ai_socktype = (n >= 4) ? (int)sock_int_arg(a[3]) : 0;
    hints.ai_protocol = (n >= 5) ? (int)sock_int_arg(a[4]) : 0;
    hints.ai_flags = (n >= 6) ? (int)sock_int_arg(a[5]) : 0;

    struct addrinfo *res = NULL;
    int rc = getaddrinfo(hptr, pptr, &hints, &res);
    if (rc != 0) sock_raise_gaierror(rc);

    rt_list *out = rt_list_new();
    for (struct addrinfo *p = res; p; p = p->ai_next) {
        rt_val sa = sock_format_addr(p->ai_addr, p->ai_addrlen);
        if (rt_val_is_none(sa)) continue;
        rt_val tup[5] = {
            rt_val_int((int64_t)p->ai_family),
            rt_val_int((int64_t)p->ai_socktype),
            rt_val_int((int64_t)p->ai_protocol),
            sys_cstr(p->ai_canonname ? p->ai_canonname : ""),
            sa,
        };
        rt_list_append(out, rt_val_tuple(rt_tuple_from(5, tup)));
    }
    freeaddrinfo(res);
    return rt_val_list(out);
}

static rt_val sock_mod_getnameinfo(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "getnameinfo() takes exactly 2 arguments (%lld given)", (long long)n);
    if (!rt_val_is_tuple(a[0]) || rt_val_tuple_ptr(a[0])->len < 2 || rt_val_tuple_ptr(a[0])->len > 4) {
        rt_fail("TypeError", "getnameinfo() argument 1 must be a 2-tuple or 4-tuple");
    }
    int flags = (int)sock_int_arg(a[1]);
    struct sockaddr_storage ss;
    socklen_t slen = 0;
    int fam = AF_INET;
#ifdef AF_INET6
    if (rt_val_tuple_ptr(a[0])->len > 2) {
        fam = AF_INET6;
    } else if (rt_val_is_str(rt_val_tuple_ptr(a[0])->items[0]) && memchr(rt_val_str_ptr(rt_val_tuple_ptr(a[0])->items[0])->p, ':', (size_t)rt_val_str_ptr(rt_val_tuple_ptr(a[0])->items[0])->len) != NULL) {
        fam = AF_INET6;
    }
#endif
    sock_parse_addr(fam, a[0], &ss, &slen);
    char hbuf[NI_MAXHOST];
    char sbuf[NI_MAXSERV];
    int rc = getnameinfo((struct sockaddr *)&ss, slen, hbuf, (socklen_t)sizeof hbuf, sbuf, (socklen_t)sizeof sbuf, flags);
    if (rc != 0) sock_raise_gaierror(rc);
    rt_val pair[2] = { sys_cstr(hbuf), sys_cstr(sbuf) };
    return rt_val_tuple(rt_tuple_from(2, pair));
}

static rt_val sock_mod_inet_aton(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "inet_aton() takes exactly one argument (%lld given)", (long long)n);
    char buf[128];
    const char *s = sock_cstr_of(a[0], 0, buf, sizeof buf);
    struct in_addr in;
    if (inet_aton(s, &in) == 0) {
        sock_raise_oserror_msg("illegal IP address string passed to inet_aton");
    }
    return rt_bytes_from(&in.s_addr, 4);
}

static rt_val sock_mod_inet_ntoa(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "inet_ntoa() takes exactly one argument (%lld given)", (long long)n);
    const unsigned char *p = NULL;
    int64_t len = 0;
    sock_need_byteslike(a[0], &p, &len);
    if (len != 4) sock_raise_oserror_msg("packed IP wrong length for inet_ntoa");
    struct in_addr in;
    memcpy(&in.s_addr, p, 4);
    char buf[INET_ADDRSTRLEN];
    if (!inet_ntop(AF_INET, &in, buf, sizeof buf)) sock_raise_oserror(errno);
    return sys_cstr(buf);
}

static rt_val sock_mod_inet_pton(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "inet_pton() takes exactly 2 arguments (%lld given)", (long long)n);
    int fam = (int)sock_int_arg(a[0]);
    char sbuf[256];
    const char *ip = sock_cstr_of(a[1], 0, sbuf, sizeof sbuf);
    if (fam == AF_INET) {
        struct in_addr in;
        int rc = inet_pton(AF_INET, ip, &in);
        if (rc == 1) return rt_bytes_from(&in, 4);
        if (rc == 0) sock_raise_oserror_msg("illegal IP address string passed to inet_pton");
        sock_raise_oserror(errno);
    }
#ifdef AF_INET6
    if (fam == AF_INET6) {
        struct in6_addr in6;
        int rc = inet_pton(AF_INET6, ip, &in6);
        if (rc == 1) return rt_bytes_from(&in6, 16);
        if (rc == 0) sock_raise_oserror_msg("illegal IP address string passed to inet_pton");
        sock_raise_oserror(errno);
    }
#endif
    sock_raise_oserror(EAFNOSUPPORT);
}

static rt_val sock_mod_inet_ntop(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "inet_ntop() takes exactly 2 arguments (%lld given)", (long long)n);
    int fam = (int)sock_int_arg(a[0]);
    const unsigned char *p = NULL;
    int64_t len = 0;
    sock_need_byteslike(a[1], &p, &len);
    char buf[INET6_ADDRSTRLEN];
    if (fam == AF_INET) {
        if (len != 4) rt_fail("ValueError", "invalid length of packed IP address string");
        if (!inet_ntop(AF_INET, p, buf, sizeof buf)) sock_raise_oserror(errno);
        return sys_cstr(buf);
    }
#ifdef AF_INET6
    if (fam == AF_INET6) {
        if (len != 16) rt_fail("ValueError", "invalid length of packed IP address string");
        if (!inet_ntop(AF_INET6, p, buf, sizeof buf)) sock_raise_oserror(errno);
        return sys_cstr(buf);
    }
#endif
    rt_fail_fmt("ValueError", "unknown address family %d", fam);
}

static uint16_t sock_u16_arg(rt_val v)
{
    if (rt_val_is_int(v) || rt_val_is_bool(v)) {
        if (rt_val_i48(v) < 0) rt_fail("ValueError", "Cannot convert negative int");
        if (rt_val_i48(v) > 0xffff) rt_fail("OverflowError", "Python int too large for C uint16_t");
        return (uint16_t)rt_val_i48(v);
    }
    if (rt_val_is_big(v)) {
        bview bv;
        bv_set(&bv, v);
        if (bv.neg) rt_fail("ValueError", "Cannot convert negative int");
        rt_fail("OverflowError", "Python int too large for C uint16_t");
    }
    int64_t iv = sock_int_arg(v);
    if (iv < 0) rt_fail("ValueError", "Cannot convert negative int");
    if (iv > 0xffff) rt_fail("OverflowError", "Python int too large for C uint16_t");
    return (uint16_t)iv;
}

static uint32_t sock_u32_arg(rt_val v)
{
    if (rt_val_is_int(v) || rt_val_is_bool(v)) {
        if (rt_val_i48(v) < 0) rt_fail("ValueError", "Cannot convert negative int");
        if ((uint64_t)rt_val_i48(v) > 0xffffffffULL) rt_fail("OverflowError", "Python int too large for C uint32_t");
        return (uint32_t)rt_val_i48(v);
    }
    if (rt_val_is_big(v)) {
        bview bv;
        bv_set(&bv, v);
        if (bv.neg) rt_fail("ValueError", "Cannot convert negative int");
        rt_fail("OverflowError", "Python int too large for C uint32_t");
    }
    int64_t iv = sock_int_arg(v);
    if (iv < 0) rt_fail("ValueError", "Cannot convert negative int");
    if ((uint64_t)iv > 0xffffffffULL) rt_fail("OverflowError", "Python int too large for C uint32_t");
    return (uint32_t)iv;
}

static rt_val sock_mod_htons(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "htons() takes exactly one argument (%lld given)", (long long)n);
    return rt_val_int((int64_t)(uint16_t)htons(sock_u16_arg(a[0])));
}

static rt_val sock_mod_ntohs(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "ntohs() takes exactly one argument (%lld given)", (long long)n);
    return rt_val_int((int64_t)(uint16_t)ntohs(sock_u16_arg(a[0])));
}

static rt_val sock_mod_htonl(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "htonl() takes exactly one argument (%lld given)", (long long)n);
    return rt_val_int((int64_t)(uint32_t)htonl(sock_u32_arg(a[0])));
}

static rt_val sock_mod_ntohl(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "ntohl() takes exactly one argument (%lld given)", (long long)n);
    return rt_val_int((int64_t)(uint32_t)ntohl(sock_u32_arg(a[0])));
}

static rt_val sock_mod_if_nameindex(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "if_nameindex() takes no arguments (%lld given)", (long long)n);
    struct if_nameindex *ni = if_nameindex();
    if (!ni) sock_raise_oserror(errno);
    rt_list *out = rt_list_new();
    for (size_t i = 0; ni[i].if_index != 0 || ni[i].if_name != NULL; i++) {
        rt_val pair[2] = { rt_val_int((int64_t)ni[i].if_index), sys_cstr(ni[i].if_name ? ni[i].if_name : "") };
        rt_list_append(out, rt_val_tuple(rt_tuple_from(2, pair)));
    }
    if_freenameindex(ni);
    return rt_val_list(out);
}

static rt_val sock_mod_if_nametoindex(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "if_nametoindex() takes exactly one argument (%lld given)", (long long)n);
    char buf[256];
    const char *name = sock_cstr_of(a[0], 0, buf, sizeof buf);
    unsigned int idx = if_nametoindex(name);
    if (idx == 0) sock_raise_oserror_msg("no interface with this name");
    return rt_val_int((int64_t)idx);
}

static rt_val sock_mod_if_indextoname(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "if_indextoname() takes exactly one argument (%lld given)", (long long)n);
    uint32_t idx = sock_u32_arg(a[0]);
    char buf[IF_NAMESIZE + 1];
    memset(buf, 0, sizeof buf);
    if (!if_indextoname((unsigned int)idx, buf)) sock_raise_oserror(errno);
    return sys_cstr(buf);
}

static rt_val sock_mod_cmsg_len(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "CMSG_LEN() takes exactly one argument (%lld given)", (long long)n);
    int64_t len = sock_int_arg(a[0]);
    if (len < 0) rt_fail("OverflowError", "CMSG_LEN() argument out of range");
#ifdef CMSG_LEN
    return rt_val_int((int64_t)CMSG_LEN((unsigned int)len));
#else
    return rt_val_int(len);
#endif
}

static rt_val sock_mod_cmsg_space(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "CMSG_SPACE() takes exactly one argument (%lld given)", (long long)n);
    int64_t len = sock_int_arg(a[0]);
    if (len < 0) rt_fail("OverflowError", "CMSG_SPACE() argument out of range");
#ifdef CMSG_SPACE
    return rt_val_int((int64_t)CMSG_SPACE((unsigned int)len));
#else
    return rt_val_int(len);
#endif
}

#else

static rt_val sock_init(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_repr(rt_val *a, int64_t n) { (void)a; (void)n; return sys_cstr("<socket object>"); }
static rt_val sock_fileno(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_int(-1); }
static rt_val sock_close_meth(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_none(); }
static rt_val sock_detach(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_int(-1); }
static rt_val sock_bind(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_listen(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_accept_raw(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_connect(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_connect_ex(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_send(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_sendall(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_sendto(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_recv(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_recv_into(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_recvfrom(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_recvfrom_into(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_shutdown(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_setsockopt(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_getsockopt(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_getsockname(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_getpeername(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_setblocking(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_getblocking(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_bool(true); }
static rt_val sock_settimeout(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_gettimeout(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_none(); }
static rt_val sock_prop_family(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_int(0); }
static rt_val sock_prop_type(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_int(0); }
static rt_val sock_prop_proto(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_int(0); }
static rt_val sock_prop_timeout(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_none(); }
static rt_val sock_mod_socketpair(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_dup(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_close(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_getdefaulttimeout(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_none(); }
static rt_val sock_mod_setdefaulttimeout(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_none(); }
static rt_val sock_mod_gethostname(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_gethostbyname(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_gethostbyname_ex(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_gethostbyaddr(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_getservbyname(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_getservbyport(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_getprotobyname(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_getaddrinfo(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_getnameinfo(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_inet_aton(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_inet_ntoa(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_inet_pton(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_inet_ntop(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_htons(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_ntohs(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_htonl(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_ntohl(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_if_nameindex(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_if_nametoindex(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_if_indextoname(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_cmsg_len(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }
static rt_val sock_mod_cmsg_space(rt_val *a, int64_t n) { (void)a; (void)n; sock_raise_oserror(ENOSYS); }

#endif

static rt_val sock_init_defs[4] = {
    RT_VAL_INT_INIT(-1),
    RT_VAL_INT_INIT(-1),
    RT_VAL_INT_INIT(-1),
    RT_VAL_NONE_INIT,
};
static const char *const sock_init_pnames[5] = { "self", "family", "type", "proto", "fileno" };
static rt_func sockf_init = {
    .fn = sock_init,
    .name = "socket.__init__",
    .nparams = 5,
    .ndefaults = 4,
    .defaults = sock_init_defs,
    .pnames = sock_init_pnames,
};

static rt_val sock_recv_into_defs[2] = { RT_VAL_INT_INIT(0), RT_VAL_INT_INIT(0) };
static const char *const sock_recv_into_pnames[4] = { "self", "buffer", "nbytes", "flags" };
static rt_func sockf_recv_into = {
    .fn = sock_recv_into,
    .name = "socket.recv_into",
    .nparams = 4,
    .ndefaults = 2,
    .defaults = sock_recv_into_defs,
    .pnames = sock_recv_into_pnames,
};

static rt_func sockf_recvfrom_into = {
    .fn = sock_recvfrom_into,
    .name = "socket.recvfrom_into",
    .nparams = 4,
    .ndefaults = 2,
    .defaults = sock_recv_into_defs,
    .pnames = sock_recv_into_pnames,
};

SYS_FUNC(sockf_repr, sock_repr, "socket.__repr__");
SYS_FUNC(sockf_fileno, sock_fileno, "socket.fileno");
SYS_FUNC(sockf_close, sock_close_meth, "socket.close");
SYS_FUNC(sockf_detach, sock_detach, "socket.detach");
SYS_FUNC(sockf_bind, sock_bind, "socket.bind");
SYS_FUNC(sockf_listen, sock_listen, "socket.listen");
SYS_FUNC(sockf_accept, sock_accept_raw, "socket._accept");
SYS_FUNC(sockf_connect, sock_connect, "socket.connect");
SYS_FUNC(sockf_connect_ex, sock_connect_ex, "socket.connect_ex");
SYS_FUNC(sockf_send, sock_send, "socket.send");
SYS_FUNC(sockf_sendall, sock_sendall, "socket.sendall");
SYS_FUNC(sockf_sendto, sock_sendto, "socket.sendto");
SYS_FUNC(sockf_recv, sock_recv, "socket.recv");
SYS_FUNC(sockf_recvfrom, sock_recvfrom, "socket.recvfrom");
SYS_FUNC(sockf_shutdown, sock_shutdown, "socket.shutdown");
SYS_FUNC(sockf_setsockopt, sock_setsockopt, "socket.setsockopt");
SYS_FUNC(sockf_getsockopt, sock_getsockopt, "socket.getsockopt");
SYS_FUNC(sockf_getsockname, sock_getsockname, "socket.getsockname");
SYS_FUNC(sockf_getpeername, sock_getpeername, "socket.getpeername");
SYS_FUNC(sockf_setblocking, sock_setblocking, "socket.setblocking");
SYS_FUNC(sockf_getblocking, sock_getblocking, "socket.getblocking");
SYS_FUNC(sockf_settimeout, sock_settimeout, "socket.settimeout");
SYS_FUNC(sockf_gettimeout, sock_gettimeout, "socket.gettimeout");

SYS_FUNC(sockf_prop_family, sock_prop_family, "socket.family");
SYS_FUNC(sockf_prop_type, sock_prop_type, "socket.type");
SYS_FUNC(sockf_prop_proto, sock_prop_proto, "socket.proto");
SYS_FUNC(sockf_prop_timeout, sock_prop_timeout, "socket.timeout");

static rt_slot sock_slots[] = {
    IOS("__init__", sockf_init),
    IOS("__repr__", sockf_repr),
    IOS("fileno", sockf_fileno),
    IOS("close", sockf_close),
    IOS("detach", sockf_detach),
    IOS("bind", sockf_bind),
    IOS("listen", sockf_listen),
    IOS("_accept", sockf_accept),
    IOS("connect", sockf_connect),
    IOS("connect_ex", sockf_connect_ex),
    IOS("send", sockf_send),
    IOS("sendall", sockf_sendall),
    IOS("sendto", sockf_sendto),
    IOS("recv", sockf_recv),
    IOS("recv_into", sockf_recv_into),
    IOS("recvfrom", sockf_recvfrom),
    IOS("recvfrom_into", sockf_recvfrom_into),
    IOS("shutdown", sockf_shutdown),
    IOS("setsockopt", sockf_setsockopt),
    IOS("getsockopt", sockf_getsockopt),
    IOS("getsockname", sockf_getsockname),
    IOS("getpeername", sockf_getpeername),
    IOS("setblocking", sockf_setblocking),
    IOS("getblocking", sockf_getblocking),
    IOS("settimeout", sockf_settimeout),
    IOS("gettimeout", sockf_gettimeout),
};

rt_class rt_nc__socket_socket = {
    .name = "socket",
    .slots = sock_slots,
    .nslots = (int32_t)(sizeof sock_slots / sizeof sock_slots[0]),
    .size = sizeof(rt_socket_obj),
};

static void sock_init_classes(void)
{
    if (sock_classes_ready) return;
    sock_classes_ready = 1;
    rt_cls_enable();
    rt_class_init(&sock_gaierror_class);
    rt_class_init(&sock_herror_class);
    rt_class_init(&rt_nc__socket_socket);
    ntab_put((ntab **)&sock_gaierror_class.extra, rt_name_c("__module__"), sys_cstr("socket"));
    ntab_put((ntab **)&sock_herror_class.extra, rt_name_c("__module__"), sys_cstr("socket"));
    ntab_put((ntab **)&rt_nc__socket_socket.extra, rt_name_c("__module__"), sys_cstr("_socket"));
    io_set_prop(&rt_nc__socket_socket, "family", &sockf_prop_family);
    io_set_prop(&rt_nc__socket_socket, "type", &sockf_prop_type);
    io_set_prop(&rt_nc__socket_socket, "proto", &sockf_prop_proto);
    io_set_prop(&rt_nc__socket_socket, "timeout", &sockf_prop_timeout);
}

static rt_val sock_gai_defs[4] = {
    RT_VAL_INT_INIT(0),
    RT_VAL_INT_INIT(0),
    RT_VAL_INT_INIT(0),
    RT_VAL_INT_INIT(0),
};
static const char *const sock_gai_pnames[6] = { "host", "port", "family", "type", "proto", "flags" };
static rt_func sockf_mod_getaddrinfo = {
    .fn = sock_mod_getaddrinfo,
    .name = "getaddrinfo",
    .nparams = 6,
    .ndefaults = 4,
    .defaults = sock_gai_defs,
    .pnames = sock_gai_pnames,
};

SYS_FUNC(sockf_mod_socketpair, sock_mod_socketpair, "socketpair");
SYS_FUNC(sockf_mod_dup, sock_mod_dup, "dup");
SYS_FUNC(sockf_mod_close, sock_mod_close, "close");
SYS_FUNC(sockf_mod_getdefaulttimeout, sock_mod_getdefaulttimeout, "getdefaulttimeout");
SYS_FUNC(sockf_mod_setdefaulttimeout, sock_mod_setdefaulttimeout, "setdefaulttimeout");
SYS_FUNC(sockf_mod_gethostname, sock_mod_gethostname, "gethostname");
SYS_FUNC(sockf_mod_gethostbyname, sock_mod_gethostbyname, "gethostbyname");
SYS_FUNC(sockf_mod_gethostbyname_ex, sock_mod_gethostbyname_ex, "gethostbyname_ex");
SYS_FUNC(sockf_mod_gethostbyaddr, sock_mod_gethostbyaddr, "gethostbyaddr");
SYS_FUNC(sockf_mod_getservbyname, sock_mod_getservbyname, "getservbyname");
SYS_FUNC(sockf_mod_getservbyport, sock_mod_getservbyport, "getservbyport");
SYS_FUNC(sockf_mod_getprotobyname, sock_mod_getprotobyname, "getprotobyname");
SYS_FUNC(sockf_mod_getnameinfo, sock_mod_getnameinfo, "getnameinfo");
SYS_FUNC(sockf_mod_inet_aton, sock_mod_inet_aton, "inet_aton");
SYS_FUNC(sockf_mod_inet_ntoa, sock_mod_inet_ntoa, "inet_ntoa");
SYS_FUNC(sockf_mod_inet_pton, sock_mod_inet_pton, "inet_pton");
SYS_FUNC(sockf_mod_inet_ntop, sock_mod_inet_ntop, "inet_ntop");
SYS_FUNC(sockf_mod_htons, sock_mod_htons, "htons");
SYS_FUNC(sockf_mod_ntohs, sock_mod_ntohs, "ntohs");
SYS_FUNC(sockf_mod_htonl, sock_mod_htonl, "htonl");
SYS_FUNC(sockf_mod_ntohl, sock_mod_ntohl, "ntohl");
SYS_FUNC(sockf_mod_if_nameindex, sock_mod_if_nameindex, "if_nameindex");
SYS_FUNC(sockf_mod_if_nametoindex, sock_mod_if_nametoindex, "if_nametoindex");
SYS_FUNC(sockf_mod_if_indextoname, sock_mod_if_indextoname, "if_indextoname");
SYS_FUNC(sockf_mod_cmsg_len, sock_mod_cmsg_len, "CMSG_LEN");
SYS_FUNC(sockf_mod_cmsg_space, sock_mod_cmsg_space, "CMSG_SPACE");

#define SOCK_ADD_I(m, c) nm_set((m), #c, rt_val_int((int64_t)(c)))
#define SOCK_ADD_U32(m, c) nm_set((m), #c, rt_val_int((int64_t)(uint32_t)(c)))

static void nm_build__socket(rt_obj *m)
{
    sock_init_classes();

    nm_set(m, "socket", rt_val_class(&rt_nc__socket_socket));
    nm_set(m, "SocketType", rt_val_class(&rt_nc__socket_socket));
    nm_set(m, "error", rt_val_class(&rt_exc_OSError));
    nm_set(m, "timeout", rt_val_class(&rt_exc_TimeoutError));
    nm_set(m, "gaierror", rt_val_class(&sock_gaierror_class));
    nm_set(m, "herror", rt_val_class(&sock_herror_class));
#ifdef AF_INET6
    nm_set(m, "has_ipv6", rt_val_bool(true));
#else
    nm_set(m, "has_ipv6", rt_val_bool(false));
#endif

    nm_set(m, "socketpair", sys_func_val(&sockf_mod_socketpair));
    nm_set(m, "dup", sys_func_val(&sockf_mod_dup));
    nm_set(m, "close", sys_func_val(&sockf_mod_close));
    nm_set(m, "getdefaulttimeout", sys_func_val(&sockf_mod_getdefaulttimeout));
    nm_set(m, "setdefaulttimeout", sys_func_val(&sockf_mod_setdefaulttimeout));
    nm_set(m, "gethostname", sys_func_val(&sockf_mod_gethostname));
    nm_set(m, "gethostbyname", sys_func_val(&sockf_mod_gethostbyname));
    nm_set(m, "gethostbyname_ex", sys_func_val(&sockf_mod_gethostbyname_ex));
    nm_set(m, "gethostbyaddr", sys_func_val(&sockf_mod_gethostbyaddr));
    nm_set(m, "getservbyname", sys_func_val(&sockf_mod_getservbyname));
    nm_set(m, "getservbyport", sys_func_val(&sockf_mod_getservbyport));
    nm_set(m, "getprotobyname", sys_func_val(&sockf_mod_getprotobyname));
    nm_set(m, "getaddrinfo", sys_func_val(&sockf_mod_getaddrinfo));
    nm_set(m, "getnameinfo", sys_func_val(&sockf_mod_getnameinfo));
    nm_set(m, "inet_aton", sys_func_val(&sockf_mod_inet_aton));
    nm_set(m, "inet_ntoa", sys_func_val(&sockf_mod_inet_ntoa));
    nm_set(m, "inet_pton", sys_func_val(&sockf_mod_inet_pton));
    nm_set(m, "inet_ntop", sys_func_val(&sockf_mod_inet_ntop));
    nm_set(m, "htons", sys_func_val(&sockf_mod_htons));
    nm_set(m, "ntohs", sys_func_val(&sockf_mod_ntohs));
    nm_set(m, "htonl", sys_func_val(&sockf_mod_htonl));
    nm_set(m, "ntohl", sys_func_val(&sockf_mod_ntohl));
    nm_set(m, "if_nameindex", sys_func_val(&sockf_mod_if_nameindex));
    nm_set(m, "if_nametoindex", sys_func_val(&sockf_mod_if_nametoindex));
    nm_set(m, "if_indextoname", sys_func_val(&sockf_mod_if_indextoname));
    nm_set(m, "CMSG_LEN", sys_func_val(&sockf_mod_cmsg_len));
    nm_set(m, "CMSG_SPACE", sys_func_val(&sockf_mod_cmsg_space));

#if defined(__unix__) || defined(__APPLE__)
    /* Address families */
#ifdef AF_UNSPEC
    SOCK_ADD_I(m, AF_UNSPEC);
#endif
#ifdef AF_UNIX
    SOCK_ADD_I(m, AF_UNIX);
#endif
#ifdef AF_INET
    SOCK_ADD_I(m, AF_INET);
#endif
#ifdef AF_INET6
    SOCK_ADD_I(m, AF_INET6);
#endif
#ifdef AF_SNA
    SOCK_ADD_I(m, AF_SNA);
#endif
#ifdef AF_DECnet
    SOCK_ADD_I(m, AF_DECnet);
#endif
#ifdef AF_APPLETALK
    SOCK_ADD_I(m, AF_APPLETALK);
#endif
#ifdef AF_ROUTE
    SOCK_ADD_I(m, AF_ROUTE);
#endif
#ifdef AF_LINK
    SOCK_ADD_I(m, AF_LINK);
#endif
#ifdef AF_IPX
    SOCK_ADD_I(m, AF_IPX);
#endif
#ifdef AF_SYSTEM
    SOCK_ADD_I(m, AF_SYSTEM);
#endif
#ifdef PF_SYSTEM
    SOCK_ADD_I(m, PF_SYSTEM);
#endif
#ifdef AF_PACKET
    SOCK_ADD_I(m, AF_PACKET);
#endif
#ifdef AF_NETLINK
    SOCK_ADD_I(m, AF_NETLINK);
#endif

    /* Socket types */
#ifdef SOCK_STREAM
    SOCK_ADD_I(m, SOCK_STREAM);
#endif
#ifdef SOCK_DGRAM
    SOCK_ADD_I(m, SOCK_DGRAM);
#endif
#ifdef SOCK_RAW
    SOCK_ADD_I(m, SOCK_RAW);
#endif
#ifdef SOCK_RDM
    SOCK_ADD_I(m, SOCK_RDM);
#endif
#ifdef SOCK_SEQPACKET
    SOCK_ADD_I(m, SOCK_SEQPACKET);
#endif
#ifdef SOCK_CLOEXEC
    SOCK_ADD_I(m, SOCK_CLOEXEC);
#endif
#ifdef SOCK_NONBLOCK
    SOCK_ADD_I(m, SOCK_NONBLOCK);
#endif

    /* Shutdown */
#ifdef SHUT_RD
    SOCK_ADD_I(m, SHUT_RD);
#endif
#ifdef SHUT_WR
    SOCK_ADD_I(m, SHUT_WR);
#endif
#ifdef SHUT_RDWR
    SOCK_ADD_I(m, SHUT_RDWR);
#endif

    /* SOMAXCONN and SOL_* */
#ifdef SOMAXCONN
    SOCK_ADD_I(m, SOMAXCONN);
#endif
#ifdef SOL_SOCKET
    SOCK_ADD_I(m, SOL_SOCKET);
#endif
#ifdef SOL_IP
    SOCK_ADD_I(m, SOL_IP);
#elif defined(IPPROTO_IP)
    nm_set(m, "SOL_IP", rt_val_int((int64_t)IPPROTO_IP));
#endif
#ifdef SOL_TCP
    SOCK_ADD_I(m, SOL_TCP);
#elif defined(IPPROTO_TCP)
    nm_set(m, "SOL_TCP", rt_val_int((int64_t)IPPROTO_TCP));
#endif
#ifdef SOL_UDP
    SOCK_ADD_I(m, SOL_UDP);
#elif defined(IPPROTO_UDP)
    nm_set(m, "SOL_UDP", rt_val_int((int64_t)IPPROTO_UDP));
#endif

    /* SO_* */
#ifdef SO_DEBUG
    SOCK_ADD_I(m, SO_DEBUG);
#endif
#ifdef SO_ACCEPTCONN
    SOCK_ADD_I(m, SO_ACCEPTCONN);
#endif
#ifdef SO_REUSEADDR
    SOCK_ADD_I(m, SO_REUSEADDR);
#endif
#ifdef SO_KEEPALIVE
    SOCK_ADD_I(m, SO_KEEPALIVE);
#endif
#ifdef SO_DONTROUTE
    SOCK_ADD_I(m, SO_DONTROUTE);
#endif
#ifdef SO_BROADCAST
    SOCK_ADD_I(m, SO_BROADCAST);
#endif
#ifdef SO_USELOOPBACK
    SOCK_ADD_I(m, SO_USELOOPBACK);
#endif
#ifdef SO_LINGER
    SOCK_ADD_I(m, SO_LINGER);
#endif
#ifdef SO_OOBINLINE
    SOCK_ADD_I(m, SO_OOBINLINE);
#endif
#ifdef SO_REUSEPORT
    SOCK_ADD_I(m, SO_REUSEPORT);
#endif
#ifdef SO_SNDBUF
    SOCK_ADD_I(m, SO_SNDBUF);
#endif
#ifdef SO_RCVBUF
    SOCK_ADD_I(m, SO_RCVBUF);
#endif
#ifdef SO_SNDLOWAT
    SOCK_ADD_I(m, SO_SNDLOWAT);
#endif
#ifdef SO_RCVLOWAT
    SOCK_ADD_I(m, SO_RCVLOWAT);
#endif
#ifdef SO_SNDTIMEO
    SOCK_ADD_I(m, SO_SNDTIMEO);
#endif
#ifdef SO_RCVTIMEO
    SOCK_ADD_I(m, SO_RCVTIMEO);
#endif
#ifdef SO_ERROR
    SOCK_ADD_I(m, SO_ERROR);
#endif
#ifdef SO_TYPE
    SOCK_ADD_I(m, SO_TYPE);
#endif
#ifdef SO_BINDTODEVICE
    SOCK_ADD_I(m, SO_BINDTODEVICE);
#endif
#ifdef SCM_RIGHTS
    SOCK_ADD_I(m, SCM_RIGHTS);
#endif
#ifdef SCM_CREDS
    SOCK_ADD_I(m, SCM_CREDS);
#endif
#ifdef LOCAL_PEERCRED
    SOCK_ADD_I(m, LOCAL_PEERCRED);
#endif

    /* IPPROTO_* */
#ifdef IPPROTO_IP
    SOCK_ADD_I(m, IPPROTO_IP);
#endif
#ifdef IPPROTO_HOPOPTS
    SOCK_ADD_I(m, IPPROTO_HOPOPTS);
#endif
#ifdef IPPROTO_ICMP
    SOCK_ADD_I(m, IPPROTO_ICMP);
#endif
#ifdef IPPROTO_IGMP
    SOCK_ADD_I(m, IPPROTO_IGMP);
#endif
#ifdef IPPROTO_GGP
    SOCK_ADD_I(m, IPPROTO_GGP);
#endif
#ifdef IPPROTO_IPV4
    SOCK_ADD_I(m, IPPROTO_IPV4);
#endif
#ifdef IPPROTO_IPIP
    SOCK_ADD_I(m, IPPROTO_IPIP);
#endif
#ifdef IPPROTO_TCP
    SOCK_ADD_I(m, IPPROTO_TCP);
#endif
#ifdef IPPROTO_EGP
    SOCK_ADD_I(m, IPPROTO_EGP);
#endif
#ifdef IPPROTO_PUP
    SOCK_ADD_I(m, IPPROTO_PUP);
#endif
#ifdef IPPROTO_UDP
    SOCK_ADD_I(m, IPPROTO_UDP);
#endif
#ifdef IPPROTO_IDP
    SOCK_ADD_I(m, IPPROTO_IDP);
#endif
#ifdef IPPROTO_TP
    SOCK_ADD_I(m, IPPROTO_TP);
#endif
#ifdef IPPROTO_XTP
    SOCK_ADD_I(m, IPPROTO_XTP);
#endif
#ifdef IPPROTO_IPV6
    SOCK_ADD_I(m, IPPROTO_IPV6);
#endif
#ifdef IPPROTO_ROUTING
    SOCK_ADD_I(m, IPPROTO_ROUTING);
#endif
#ifdef IPPROTO_FRAGMENT
    SOCK_ADD_I(m, IPPROTO_FRAGMENT);
#endif
#ifdef IPPROTO_RSVP
    SOCK_ADD_I(m, IPPROTO_RSVP);
#endif
#ifdef IPPROTO_GRE
    SOCK_ADD_I(m, IPPROTO_GRE);
#endif
#ifdef IPPROTO_ESP
    SOCK_ADD_I(m, IPPROTO_ESP);
#endif
#ifdef IPPROTO_AH
    SOCK_ADD_I(m, IPPROTO_AH);
#endif
#ifdef IPPROTO_ICMPV6
    SOCK_ADD_I(m, IPPROTO_ICMPV6);
#endif
#ifdef IPPROTO_NONE
    SOCK_ADD_I(m, IPPROTO_NONE);
#endif
#ifdef IPPROTO_DSTOPTS
    SOCK_ADD_I(m, IPPROTO_DSTOPTS);
#endif
#ifdef IPPROTO_HELLO
    SOCK_ADD_I(m, IPPROTO_HELLO);
#endif
#ifdef IPPROTO_ND
    SOCK_ADD_I(m, IPPROTO_ND);
#endif
#ifdef IPPROTO_EON
    SOCK_ADD_I(m, IPPROTO_EON);
#endif
#ifdef IPPROTO_PIM
    SOCK_ADD_I(m, IPPROTO_PIM);
#endif
#ifdef IPPROTO_IPCOMP
    SOCK_ADD_I(m, IPPROTO_IPCOMP);
#endif
#ifdef IPPROTO_SCTP
    SOCK_ADD_I(m, IPPROTO_SCTP);
#endif
#ifdef IPPROTO_RAW
    SOCK_ADD_I(m, IPPROTO_RAW);
#endif
#ifdef IPPROTO_MAX
    SOCK_ADD_I(m, IPPROTO_MAX);
#endif

    /* IP_* */
#ifdef IP_OPTIONS
    SOCK_ADD_I(m, IP_OPTIONS);
#endif
#ifdef IP_HDRINCL
    SOCK_ADD_I(m, IP_HDRINCL);
#endif
#ifdef IP_TOS
    SOCK_ADD_I(m, IP_TOS);
#endif
#ifdef IP_TTL
    SOCK_ADD_I(m, IP_TTL);
#endif
#ifdef IP_RECVOPTS
    SOCK_ADD_I(m, IP_RECVOPTS);
#endif
#ifdef IP_RECVRETOPTS
    SOCK_ADD_I(m, IP_RECVRETOPTS);
#endif
#ifdef IP_RECVDSTADDR
    SOCK_ADD_I(m, IP_RECVDSTADDR);
#endif
#ifdef IP_RETOPTS
    SOCK_ADD_I(m, IP_RETOPTS);
#endif
#ifdef IP_MULTICAST_IF
    SOCK_ADD_I(m, IP_MULTICAST_IF);
#endif
#ifdef IP_MULTICAST_TTL
    SOCK_ADD_I(m, IP_MULTICAST_TTL);
#endif
#ifdef IP_MULTICAST_LOOP
    SOCK_ADD_I(m, IP_MULTICAST_LOOP);
#endif
#ifdef IP_ADD_MEMBERSHIP
    SOCK_ADD_I(m, IP_ADD_MEMBERSHIP);
#endif
#ifdef IP_DROP_MEMBERSHIP
    SOCK_ADD_I(m, IP_DROP_MEMBERSHIP);
#endif
#ifdef IP_DEFAULT_MULTICAST_TTL
    SOCK_ADD_I(m, IP_DEFAULT_MULTICAST_TTL);
#endif
#ifdef IP_DEFAULT_MULTICAST_LOOP
    SOCK_ADD_I(m, IP_DEFAULT_MULTICAST_LOOP);
#endif
#ifdef IP_MAX_MEMBERSHIPS
    SOCK_ADD_I(m, IP_MAX_MEMBERSHIPS);
#endif
#ifdef IP_RECVTTL
    SOCK_ADD_I(m, IP_RECVTTL);
#endif
#ifdef IP_PKTINFO
    SOCK_ADD_I(m, IP_PKTINFO);
#endif
#ifdef IP_RECVTOS
    SOCK_ADD_I(m, IP_RECVTOS);
#endif
#ifdef IP_ADD_SOURCE_MEMBERSHIP
    SOCK_ADD_I(m, IP_ADD_SOURCE_MEMBERSHIP);
#endif
#ifdef IP_DROP_SOURCE_MEMBERSHIP
    SOCK_ADD_I(m, IP_DROP_SOURCE_MEMBERSHIP);
#endif
#ifdef IP_BLOCK_SOURCE
    SOCK_ADD_I(m, IP_BLOCK_SOURCE);
#endif
#ifdef IP_UNBLOCK_SOURCE
    SOCK_ADD_I(m, IP_UNBLOCK_SOURCE);
#endif

    /* IPV6_* */
#ifdef IPV6_JOIN_GROUP
    SOCK_ADD_I(m, IPV6_JOIN_GROUP);
#endif
#ifdef IPV6_LEAVE_GROUP
    SOCK_ADD_I(m, IPV6_LEAVE_GROUP);
#endif
#ifdef IPV6_MULTICAST_HOPS
    SOCK_ADD_I(m, IPV6_MULTICAST_HOPS);
#endif
#ifdef IPV6_MULTICAST_IF
    SOCK_ADD_I(m, IPV6_MULTICAST_IF);
#endif
#ifdef IPV6_MULTICAST_LOOP
    SOCK_ADD_I(m, IPV6_MULTICAST_LOOP);
#endif
#ifdef IPV6_UNICAST_HOPS
    SOCK_ADD_I(m, IPV6_UNICAST_HOPS);
#endif
#ifdef IPV6_V6ONLY
    SOCK_ADD_I(m, IPV6_V6ONLY);
#endif
#ifdef IPV6_CHECKSUM
    SOCK_ADD_I(m, IPV6_CHECKSUM);
#endif
#ifdef IPV6_DONTFRAG
    SOCK_ADD_I(m, IPV6_DONTFRAG);
#endif
#ifdef IPV6_DSTOPTS
    SOCK_ADD_I(m, IPV6_DSTOPTS);
#endif
#ifdef IPV6_HOPLIMIT
    SOCK_ADD_I(m, IPV6_HOPLIMIT);
#endif
#ifdef IPV6_HOPOPTS
    SOCK_ADD_I(m, IPV6_HOPOPTS);
#endif
#ifdef IPV6_NEXTHOP
    SOCK_ADD_I(m, IPV6_NEXTHOP);
#endif
#ifdef IPV6_PATHMTU
    SOCK_ADD_I(m, IPV6_PATHMTU);
#endif
#ifdef IPV6_PKTINFO
    SOCK_ADD_I(m, IPV6_PKTINFO);
#endif
#ifdef IPV6_RECVDSTOPTS
    SOCK_ADD_I(m, IPV6_RECVDSTOPTS);
#endif
#ifdef IPV6_RECVHOPLIMIT
    SOCK_ADD_I(m, IPV6_RECVHOPLIMIT);
#endif
#ifdef IPV6_RECVHOPOPTS
    SOCK_ADD_I(m, IPV6_RECVHOPOPTS);
#endif
#ifdef IPV6_RECVPATHMTU
    SOCK_ADD_I(m, IPV6_RECVPATHMTU);
#endif
#ifdef IPV6_RECVPKTINFO
    SOCK_ADD_I(m, IPV6_RECVPKTINFO);
#endif
#ifdef IPV6_RECVRTHDR
    SOCK_ADD_I(m, IPV6_RECVRTHDR);
#endif
#ifdef IPV6_RECVTCLASS
    SOCK_ADD_I(m, IPV6_RECVTCLASS);
#endif
#ifdef IPV6_RTHDR
    SOCK_ADD_I(m, IPV6_RTHDR);
#endif
#ifdef IPV6_RTHDRDSTOPTS
    SOCK_ADD_I(m, IPV6_RTHDRDSTOPTS);
#endif
#ifdef IPV6_RTHDR_TYPE_0
    SOCK_ADD_I(m, IPV6_RTHDR_TYPE_0);
#endif
#ifdef IPV6_TCLASS
    SOCK_ADD_I(m, IPV6_TCLASS);
#endif
#ifdef IPV6_USE_MIN_MTU
    SOCK_ADD_I(m, IPV6_USE_MIN_MTU);
#endif

    /* TCP_* */
#ifdef TCP_NODELAY
    SOCK_ADD_I(m, TCP_NODELAY);
#endif
#ifdef TCP_MAXSEG
    SOCK_ADD_I(m, TCP_MAXSEG);
#endif
#ifdef TCP_KEEPALIVE
    SOCK_ADD_I(m, TCP_KEEPALIVE);
#endif
#ifdef TCP_KEEPIDLE
    SOCK_ADD_I(m, TCP_KEEPIDLE);
#endif
#ifdef TCP_KEEPINTVL
    SOCK_ADD_I(m, TCP_KEEPINTVL);
#endif
#ifdef TCP_KEEPCNT
    SOCK_ADD_I(m, TCP_KEEPCNT);
#endif
#ifdef TCP_FASTOPEN
    SOCK_ADD_I(m, TCP_FASTOPEN);
#endif
#ifdef TCP_NOTSENT_LOWAT
    SOCK_ADD_I(m, TCP_NOTSENT_LOWAT);
#endif
#ifdef TCP_CONNECTION_INFO
    SOCK_ADD_I(m, TCP_CONNECTION_INFO);
#endif

    /* MSG_* */
#ifdef MSG_OOB
    SOCK_ADD_I(m, MSG_OOB);
#endif
#ifdef MSG_PEEK
    SOCK_ADD_I(m, MSG_PEEK);
#endif
#ifdef MSG_DONTROUTE
    SOCK_ADD_I(m, MSG_DONTROUTE);
#endif
#ifdef MSG_EOR
    SOCK_ADD_I(m, MSG_EOR);
#endif
#ifdef MSG_TRUNC
    SOCK_ADD_I(m, MSG_TRUNC);
#endif
#ifdef MSG_CTRUNC
    SOCK_ADD_I(m, MSG_CTRUNC);
#endif
#ifdef MSG_WAITALL
    SOCK_ADD_I(m, MSG_WAITALL);
#endif
#ifdef MSG_DONTWAIT
    SOCK_ADD_I(m, MSG_DONTWAIT);
#endif
#ifdef MSG_EOF
    SOCK_ADD_I(m, MSG_EOF);
#endif
#ifdef MSG_NOSIGNAL
    SOCK_ADD_I(m, MSG_NOSIGNAL);
#endif

    /* AI_*, NI_*, EAI_* */
#ifdef AI_PASSIVE
    SOCK_ADD_I(m, AI_PASSIVE);
#endif
#ifdef AI_CANONNAME
    SOCK_ADD_I(m, AI_CANONNAME);
#endif
#ifdef AI_NUMERICHOST
    SOCK_ADD_I(m, AI_NUMERICHOST);
#endif
#ifdef AI_NUMERICSERV
    SOCK_ADD_I(m, AI_NUMERICSERV);
#endif
#ifdef AI_V4MAPPED
    SOCK_ADD_I(m, AI_V4MAPPED);
#endif
#ifdef AI_V4MAPPED_CFG
    SOCK_ADD_I(m, AI_V4MAPPED_CFG);
#endif
#ifdef AI_ALL
    SOCK_ADD_I(m, AI_ALL);
#endif
#ifdef AI_ADDRCONFIG
    SOCK_ADD_I(m, AI_ADDRCONFIG);
#endif
#ifdef AI_DEFAULT
    SOCK_ADD_I(m, AI_DEFAULT);
#endif
#ifdef AI_MASK
    SOCK_ADD_I(m, AI_MASK);
#endif

#ifdef NI_MAXHOST
    SOCK_ADD_I(m, NI_MAXHOST);
#endif
#ifdef NI_MAXSERV
    SOCK_ADD_I(m, NI_MAXSERV);
#endif
#ifdef NI_NOFQDN
    SOCK_ADD_I(m, NI_NOFQDN);
#endif
#ifdef NI_NUMERICHOST
    SOCK_ADD_I(m, NI_NUMERICHOST);
#endif
#ifdef NI_NAMEREQD
    SOCK_ADD_I(m, NI_NAMEREQD);
#endif
#ifdef NI_NUMERICSERV
    SOCK_ADD_I(m, NI_NUMERICSERV);
#endif
#ifdef NI_DGRAM
    SOCK_ADD_I(m, NI_DGRAM);
#endif

#ifdef EAI_ADDRFAMILY
    SOCK_ADD_I(m, EAI_ADDRFAMILY);
#endif
#ifdef EAI_AGAIN
    SOCK_ADD_I(m, EAI_AGAIN);
#endif
#ifdef EAI_BADFLAGS
    SOCK_ADD_I(m, EAI_BADFLAGS);
#endif
#ifdef EAI_FAIL
    SOCK_ADD_I(m, EAI_FAIL);
#endif
#ifdef EAI_FAMILY
    SOCK_ADD_I(m, EAI_FAMILY);
#endif
#ifdef EAI_MEMORY
    SOCK_ADD_I(m, EAI_MEMORY);
#endif
#ifdef EAI_NODATA
    SOCK_ADD_I(m, EAI_NODATA);
#endif
#ifdef EAI_NONAME
    SOCK_ADD_I(m, EAI_NONAME);
#endif
#ifdef EAI_SERVICE
    SOCK_ADD_I(m, EAI_SERVICE);
#endif
#ifdef EAI_SOCKTYPE
    SOCK_ADD_I(m, EAI_SOCKTYPE);
#endif
#ifdef EAI_SYSTEM
    SOCK_ADD_I(m, EAI_SYSTEM);
#endif
#ifdef EAI_BADHINTS
    SOCK_ADD_I(m, EAI_BADHINTS);
#endif
#ifdef EAI_PROTOCOL
    SOCK_ADD_I(m, EAI_PROTOCOL);
#endif
#ifdef EAI_OVERFLOW
    SOCK_ADD_I(m, EAI_OVERFLOW);
#endif
#ifdef EAI_MAX
    SOCK_ADD_I(m, EAI_MAX);
#endif

    /* INADDR_* and IPPORT_* */
#ifdef INADDR_ANY
    SOCK_ADD_U32(m, INADDR_ANY);
#endif
#ifdef INADDR_BROADCAST
    SOCK_ADD_U32(m, INADDR_BROADCAST);
#endif
#ifdef INADDR_LOOPBACK
    SOCK_ADD_U32(m, INADDR_LOOPBACK);
#endif
#ifdef INADDR_UNSPEC_GROUP
    SOCK_ADD_U32(m, INADDR_UNSPEC_GROUP);
#endif
#ifdef INADDR_ALLHOSTS_GROUP
    SOCK_ADD_U32(m, INADDR_ALLHOSTS_GROUP);
#endif
#ifdef INADDR_MAX_LOCAL_GROUP
    SOCK_ADD_U32(m, INADDR_MAX_LOCAL_GROUP);
#endif
#ifdef INADDR_NONE
    SOCK_ADD_U32(m, INADDR_NONE);
#endif
#ifdef IPPORT_RESERVED
    SOCK_ADD_I(m, IPPORT_RESERVED);
#endif
#ifdef IPPORT_USERRESERVED
    SOCK_ADD_I(m, IPPORT_USERRESERVED);
#endif
#endif
}

void rt_reg_mod__socket(void) { rt_native_register("_socket", nm_build__socket); }
