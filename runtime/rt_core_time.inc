/* canopy runtime: native core `time` (C in CPython: Modules/timemodule.c). Included by rt.c after rt_core_io.inc.
 *
 * Clocks & sleep: time, time_ns, monotonic, monotonic_ns, perf_counter, perf_counter_ns, process_time, process_time_ns,
 *   thread_time, thread_time_ns, clock_gettime, clock_gettime_ns, clock_getres, get_clock_info, sleep, CLOCK_* constants.
 * Broken-down time & formatting: struct_time (9-element tuple-like sequence with tm_year..tm_isdst, tm_zone, tm_gmtoff),
 *   gmtime, localtime, mktime, strftime, strptime, asctime, ctime, tzset, timezone, altzone, daylight, tzname.
 *
 * Plain standard C11 + POSIX (<time.h>, clock_gettime, nanosleep, gmtime_r, localtime_r, tzset). */

typedef struct rt_struct_time_obj {
    rt_pobj base;       /* base.payload holds the 9-tuple so isinstance(t, tuple) and t[:6] work natively */
    int64_t items[9];   /* tm_year, tm_mon, tm_mday, tm_hour, tm_min, tm_sec, tm_wday, tm_yday, tm_isdst */
    rt_val tm_zone;     /* str or None */
    rt_val tm_gmtoff;   /* int or None */
} rt_struct_time_obj;

static rt_class tm_struct_time_class;
static int tm_classes_ready;
static rt_obj *tm_module_obj;

static double tm_float_arg(rt_val v, const char *who)
{
    if (rt_val_is_int(v) || rt_val_is_bool(v)) return (double)rt_val_i48(v);
    if (rt_val_is_float(v)) return rt_val_flt(v);
    if (rt_val_is_big(v)) return rt_big_to_double(v);
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer or float in %s()", tag_name(v), who);
}

static rt_val tm_ts_float(clockid_t clk)
{
    struct timespec ts;
    if (clock_gettime(clk, &ts) != 0) pfs_error(errno, rt_val_none(), rt_val_none());
    return rt_val_float((double)ts.tv_sec + (double)ts.tv_nsec * 1e-9);
}

static rt_val tm_ts_ns(clockid_t clk)
{
    struct timespec ts;
    if (clock_gettime(clk, &ts) != 0) pfs_error(errno, rt_val_none(), rt_val_none());
    return rt_val_int((int64_t)ts.tv_sec * INT64_C(1000000000) + (int64_t)ts.tv_nsec);
}

static rt_val tm_time(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "time() takes no arguments (%lld given)", (long long)n);
    return tm_ts_float(CLOCK_REALTIME);
}

static rt_val tm_time_ns(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "time_ns() takes no arguments (%lld given)", (long long)n);
    return tm_ts_ns(CLOCK_REALTIME);
}

static rt_val tm_monotonic(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "monotonic() takes no arguments (%lld given)", (long long)n);
    return tm_ts_float(CLOCK_MONOTONIC);
}

static rt_val tm_monotonic_ns(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "monotonic_ns() takes no arguments (%lld given)", (long long)n);
    return tm_ts_ns(CLOCK_MONOTONIC);
}

static rt_val tm_perf_counter(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "perf_counter() takes no arguments (%lld given)", (long long)n);
    return tm_ts_float(CLOCK_MONOTONIC);
}

static rt_val tm_perf_counter_ns(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "perf_counter_ns() takes no arguments (%lld given)", (long long)n);
    return tm_ts_ns(CLOCK_MONOTONIC);
}

static rt_val tm_process_time(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "process_time() takes no arguments (%lld given)", (long long)n);
    return tm_ts_float(CLOCK_PROCESS_CPUTIME_ID);
}

static rt_val tm_process_time_ns(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "process_time_ns() takes no arguments (%lld given)", (long long)n);
    return tm_ts_ns(CLOCK_PROCESS_CPUTIME_ID);
}

static rt_val tm_thread_time(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "thread_time() takes no arguments (%lld given)", (long long)n);
    return tm_ts_float(CLOCK_THREAD_CPUTIME_ID);
}

static rt_val tm_thread_time_ns(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "thread_time_ns() takes no arguments (%lld given)", (long long)n);
    return tm_ts_ns(CLOCK_THREAD_CPUTIME_ID);
}

static rt_val tm_clock_gettime(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "clock_gettime() takes exactly one argument (%lld given)", (long long)n);
    return tm_ts_float((clockid_t)tm_int_arg(a[0]));
}

static rt_val tm_clock_gettime_ns(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "clock_gettime_ns() takes exactly one argument (%lld given)", (long long)n);
    return tm_ts_ns((clockid_t)tm_int_arg(a[0]));
}

static rt_val tm_clock_getres(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "clock_getres() takes exactly one argument (%lld given)", (long long)n);
    struct timespec ts;
    if (clock_getres((clockid_t)tm_int_arg(a[0]), &ts) != 0) pfs_error(errno, rt_val_none(), rt_val_none());
    return rt_val_float((double)ts.tv_sec + (double)ts.tv_nsec * 1e-9);
}

static rt_val tm_get_clock_info(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "get_clock_info() takes exactly one argument (%lld given)", (long long)n);
    if (!rt_val_is_str(a[0])) rt_fail_fmt("TypeError", "get_clock_info() argument must be str, not %s", tag_name(a[0]));
    rt_str s = *rt_val_str_ptr(a[0]);
    clockid_t clk;
    const char *impl;
    int mono = 0, adj = 0;
    if (s.len == 4 && memcmp(s.p, "time", 4) == 0) { clk = CLOCK_REALTIME; impl = "clock_gettime(CLOCK_REALTIME)"; adj = 1; }
    else if (s.len == 9 && memcmp(s.p, "monotonic", 9) == 0) { clk = CLOCK_MONOTONIC; impl = "clock_gettime(CLOCK_MONOTONIC)"; mono = 1; }
    else if (s.len == 12 && memcmp(s.p, "perf_counter", 12) == 0) { clk = CLOCK_MONOTONIC; impl = "clock_gettime(CLOCK_MONOTONIC)"; mono = 1; }
    else if (s.len == 12 && memcmp(s.p, "process_time", 12) == 0) { clk = CLOCK_PROCESS_CPUTIME_ID; impl = "clock_gettime(CLOCK_PROCESS_CPUTIME_ID)"; mono = 1; }
    else if (s.len == 11 && memcmp(s.p, "thread_time", 11) == 0) { clk = CLOCK_THREAD_CPUTIME_ID; impl = "clock_gettime(CLOCK_THREAD_CPUTIME_ID)"; mono = 1; }
    else rt_fail("ValueError", "unknown clock");
    struct timespec ts;
    double res = 1e-9;
    if (clock_getres(clk, &ts) == 0) res = (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    rt_class_init(&itl_ns_class);
    rt_obj *ns = rt_obj_new(&itl_ns_class, sizeof(rt_obj));
    nm_set(ns, "implementation", sys_cstr(impl));
    nm_set(ns, "monotonic", rt_val_bool(mono));
    nm_set(ns, "adjustable", rt_val_bool(adj));
    nm_set(ns, "resolution", rt_val_float(res));
    return rt_val_obj(ns);
}

rt_val tm_sleep(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "sleep() takes exactly one argument (%lld given)", (long long)n);
    double secs = tm_float_arg(a[0], "sleep");
    if (isnan(secs) || secs < 0.0) rt_fail("ValueError", "sleep length must be non-negative");
    if (isinf(secs) || secs > 1e15) rt_fail("OverflowError", "sleep length is too large");
    if (secs == 0.0) return rt_val_none();
    struct timespec req, rem;
    time_t whole = (time_t)secs;
    long nsec = (long)((secs - (double)whole) * 1e9);
    if (nsec < 0) nsec = 0;
    if (nsec >= 1000000000L) { whole += 1; nsec -= 1000000000L; }
    req.tv_sec = whole;
    req.tv_nsec = nsec;
    for (;;) {
        rt_gc_detach_guard dg;
        rt_gc_detach_enter(&dg);
        int rc = nanosleep(&req, &rem);
        int err = errno;
        rt_gc_detach_leave(&dg);
        if (rc == 0) break;
        if (err == EINTR) { req = rem; continue; }
        pfs_error(err, rt_val_none(), rt_val_none());
    }
    return rt_val_none();
}

/* ---------- struct_time ---------- */

static void tm_init_classes(void);

static rt_struct_time_obj *st_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &tm_struct_time_class))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a 'time.struct_time' object", meth);
    return (rt_struct_time_obj *)rt_val_obj_ptr(a[0]);
}

static rt_tuple *st_as_tuple(const rt_struct_time_obj *o);

static rt_val st_from_tm(const struct tm *tm, const char *zone, int has_gmtoff, long gmtoff)
{
    tm_init_classes();
    rt_struct_time_obj *o = (rt_struct_time_obj *)rt_obj_new(&tm_struct_time_class, sizeof *o);
    o->items[0] = (int64_t)tm->tm_year + 1900;
    o->items[1] = (int64_t)tm->tm_mon + 1;
    o->items[2] = (int64_t)tm->tm_mday;
    o->items[3] = (int64_t)tm->tm_hour;
    o->items[4] = (int64_t)tm->tm_min;
    o->items[5] = (int64_t)tm->tm_sec;
    o->items[6] = ((int64_t)tm->tm_wday + 6) % 7;
    o->items[7] = (int64_t)tm->tm_yday + 1;
    o->items[8] = (int64_t)tm->tm_isdst;
    o->tm_zone = zone ? sys_cstr(zone) : rt_val_none();
    o->tm_gmtoff = has_gmtoff ? rt_val_int((int64_t)gmtoff) : rt_val_none();
    o->base.payload = rt_val_tuple(st_as_tuple(o));
    return rt_val_obj(&o->base.hdr);
}

static rt_tuple *st_as_tuple(const rt_struct_time_obj *o)
{
    rt_tuple *t = rt_tuple_new(9);
    for (int i = 0; i < 9; i++) t->items[i] = rt_val_int(o->items[i]);
    return t;
}

static rt_val st_init(rt_val *a, int64_t n)
{
    rt_struct_time_obj *o = st_self(a, n, "__init__");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "struct_time() takes at most 2 arguments (%lld given)", (long long)(n - 1));
    rt_iter it = rt_val_iter(a[1]);
    rt_val item;
    int64_t cnt = 0;
    rt_val vals[11];
    while (rt_iter_next(&it, &item)) {
        if (cnt < 11) vals[cnt] = item;
        cnt++;
    }
    if (cnt < 9 || cnt > 11) rt_fail_fmt("TypeError", "time.struct_time() takes a 9-sequence (%lld-sequence given)", (long long)cnt);
    for (int i = 0; i < 9; i++) o->items[i] = tm_int_arg(vals[i]);
    o->tm_zone = cnt >= 10 ? vals[9] : rt_val_none();
    o->tm_gmtoff = cnt >= 11 ? vals[10] : rt_val_none();
    if (n == 3 && rt_val_is_dict(a[2])) {
        rt_val kz = sys_cstr("tm_zone"), kg = sys_cstr("tm_gmtoff");
        if (rt_dict_has(rt_val_dict_ptr(a[2]), kz)) o->tm_zone = rt_dict_get(rt_val_dict_ptr(a[2]), kz);
        if (rt_dict_has(rt_val_dict_ptr(a[2]), kg)) o->tm_gmtoff = rt_dict_get(rt_val_dict_ptr(a[2]), kg);
    }
    o->base.payload = rt_val_tuple(st_as_tuple(o));
    return rt_val_none();
}

static rt_val st_repr(rt_val *a, int64_t n)
{
    rt_struct_time_obj *o = st_self(a, n, "__repr__");
    char buf[256];
    int len = snprintf(buf, sizeof buf,
        "time.struct_time(tm_year=%lld, tm_mon=%lld, tm_mday=%lld, tm_hour=%lld, tm_min=%lld, tm_sec=%lld, tm_wday=%lld, tm_yday=%lld, tm_isdst=%lld)",
        (long long)o->items[0], (long long)o->items[1], (long long)o->items[2],
        (long long)o->items[3], (long long)o->items[4], (long long)o->items[5],
        (long long)o->items[6], (long long)o->items[7], (long long)o->items[8]);
    return rt_val_str(make_str(buf, (size_t)len));
}

#define ST_PROP_GET(fnname, idx) static rt_val fnname(rt_val *a, int64_t n) { return rt_val_int(st_self(a, n, #fnname)->items[idx]); }
ST_PROP_GET(st_get_year, 0)
ST_PROP_GET(st_get_mon, 1)
ST_PROP_GET(st_get_mday, 2)
ST_PROP_GET(st_get_hour, 3)
ST_PROP_GET(st_get_min, 4)
ST_PROP_GET(st_get_sec, 5)
ST_PROP_GET(st_get_wday, 6)
ST_PROP_GET(st_get_yday, 7)
ST_PROP_GET(st_get_isdst, 8)
static rt_val st_get_zone(rt_val *a, int64_t n) { return st_self(a, n, "tm_zone")->tm_zone; }
static rt_val st_get_gmtoff(rt_val *a, int64_t n) { return st_self(a, n, "tm_gmtoff")->tm_gmtoff; }

static void tm_extract_tuple(rt_val v, struct tm *out, const char **zone_out, long *gmtoff_out, int *has_gmtoff)
{
    int64_t items[9];
    memset(out, 0, sizeof *out);
    if (zone_out) *zone_out = NULL;
    if (has_gmtoff) *has_gmtoff = 0;
    if (rt_val_is_obj(v) && rt_class_is_subclass(rt_val_obj_ptr(v)->cls, &tm_struct_time_class)) {
        rt_struct_time_obj *o = (rt_struct_time_obj *)rt_val_obj_ptr(v);
        for (int i = 0; i < 9; i++) items[i] = o->items[i];
        if (zone_out && rt_val_is_str(o->tm_zone)) *zone_out = rt_val_str_ptr(o->tm_zone)->p;
        if (has_gmtoff && gmtoff_out && (rt_val_is_int(o->tm_gmtoff) || rt_val_is_bool(o->tm_gmtoff))) {
            *gmtoff_out = (long)rt_val_i48(o->tm_gmtoff);
            *has_gmtoff = 1;
        }
    } else if (rt_val_is_tuple(v)) {
        if (rt_val_tuple_ptr(v)->len != 9) rt_fail("TypeError", "Tuple or struct_time argument required");
        for (int i = 0; i < 9; i++) items[i] = tm_int_arg(rt_val_tuple_ptr(v)->items[i]);
    } else {
        rt_fail("TypeError", "Tuple or struct_time argument required");
    }
    int64_t mon = items[1], mday = items[2], hour = items[3], min = items[4], sec = items[5], wday = items[6], yday = items[7];
    if (mon == 0) mon = 1;
    if (mday == 0) mday = 1;
    if (yday == 0) yday = 1;
    if (mon < 1 || mon > 12) rt_fail("ValueError", "month out of range");
    if (mday < 1 || mday > 31) rt_fail("ValueError", "day of month out of range");
    if (hour < 0 || hour > 23) rt_fail("ValueError", "hour out of range");
    if (min < 0 || min > 59) rt_fail("ValueError", "minute out of range");
    if (sec < 0 || sec > 61) rt_fail("ValueError", "seconds out of range");
    if (wday < -1 || wday > 6) rt_fail("ValueError", "day of week out of range");
    if (yday < 1 || yday > 366) rt_fail("ValueError", "day of year out of range");
    out->tm_year = (int)(items[0] - 1900);
    out->tm_mon = (int)(mon - 1);
    out->tm_mday = (int)mday;
    out->tm_hour = (int)hour;
    out->tm_min = (int)min;
    out->tm_sec = (int)sec;
    out->tm_wday = wday < 0 ? 0 : (int)((wday + 1) % 7);
    out->tm_yday = (int)(yday - 1);
    out->tm_isdst = (int)items[8];
}

static time_t tm_opt_seconds(rt_val *a, int64_t n, const char *who)
{
    if (n > 1) rt_fail_fmt("TypeError", "%s expected at most 1 argument, got %lld", who, (long long)n);
    if (n == 0 || rt_val_is_none(a[0])) return time(NULL);
    double s = tm_float_arg(a[0], who);
    if (isnan(s) || isinf(s)) rt_fail("ValueError", "timestamp out of range");
    return (time_t)floor(s);
}

static rt_val tm_gmtime(rt_val *a, int64_t n)
{
    time_t t = tm_opt_seconds(a, n, "gmtime");
    struct tm out;
    if (!gmtime_r(&t, &out)) pfs_error(errno, rt_val_none(), rt_val_none());
    return st_from_tm(&out, "UTC", 1, 0);
}

static rt_val tm_localtime(rt_val *a, int64_t n)
{
    time_t t = tm_opt_seconds(a, n, "localtime");
    struct tm out;
    if (!localtime_r(&t, &out)) pfs_error(errno, rt_val_none(), rt_val_none());
    return st_from_tm(&out, out.tm_zone, 1, out.tm_gmtoff);
}

static rt_val tm_mktime(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "mktime() takes exactly one argument (%lld given)", (long long)n);
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    int64_t items[9];
    if (rt_val_is_obj(a[0]) && rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &tm_struct_time_class)) {
        rt_struct_time_obj *o = (rt_struct_time_obj *)rt_val_obj_ptr(a[0]);
        for (int i = 0; i < 9; i++) items[i] = o->items[i];
    } else if (rt_val_is_tuple(a[0])) {
        if (rt_val_tuple_ptr(a[0])->len != 9) rt_fail("TypeError", "Tuple or struct_time argument required");
        for (int i = 0; i < 9; i++) items[i] = tm_int_arg(rt_val_tuple_ptr(a[0])->items[i]);
    } else {
        rt_fail("TypeError", "Tuple or struct_time argument required");
    }
    tm.tm_year = (int)(items[0] - 1900);
    tm.tm_mon = (int)(items[1] - 1);
    tm.tm_mday = (int)items[2];
    tm.tm_hour = (int)items[3];
    tm.tm_min = (int)items[4];
    tm.tm_sec = (int)items[5];
    tm.tm_wday = (int)((items[6] + 1) % 7);
    tm.tm_yday = (int)(items[7] - 1);
    tm.tm_isdst = (int)items[8];
    errno = 0;
    time_t r = mktime(&tm);
    if (r == (time_t)-1 && errno != 0) rt_fail("OverflowError", "mktime argument out of range");
    return rt_val_float((double)r);
}

static rt_val tm_strftime(rt_val *a, int64_t n)
{
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "strftime expected at most 2 arguments, got %lld", (long long)n);
    if (!rt_val_is_str(a[0])) rt_fail_fmt("TypeError", "strftime() argument 1 must be str, not %s", tag_name(a[0]));
    rt_str fmt = *rt_val_str_ptr(a[0]);
    if (memchr(fmt.p, 0, (size_t)fmt.len)) rt_fail("ValueError", "embedded null character");
    struct tm tm;
    const char *zone = NULL;
    long gmtoff = 0;
    int has_gmtoff = 0;
    if (n == 2) {
        tm_extract_tuple(a[1], &tm, &zone, &gmtoff, &has_gmtoff);
        if (zone) tm.tm_zone = (char *)zone;
        if (has_gmtoff) tm.tm_gmtoff = gmtoff;
    } else {
        time_t now = time(NULL);
        localtime_r(&now, &tm);
    }
    if (fmt.len == 0) return rt_val_str(RT_STR(""));
    char *fmt_z = rt_alloc_atomic((size_t)fmt.len + 1);
    memcpy(fmt_z, fmt.p, (size_t)fmt.len);
    fmt_z[fmt.len] = 0;
    size_t cap = (size_t)fmt.len * 4 + 64;
    for (int tries = 0; tries < 8; tries++) {
        char *buf = rt_alloc_atomic(cap);
        size_t got = strftime(buf, cap, fmt_z, &tm);
        if (got > 0) return rt_val_str(make_str(buf, got));
        cap *= 2;
    }
    return rt_val_str(RT_STR(""));
}

static rt_val tm_asctime_from_tm(const struct tm *tm)
{
    static const char *const wdays[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char *const mons[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    char buf[64];
    int wd = tm->tm_wday >= 0 && tm->tm_wday < 7 ? tm->tm_wday : 0;
    int mo = tm->tm_mon >= 0 && tm->tm_mon < 12 ? tm->tm_mon : 0;
    int len = snprintf(buf, sizeof buf, "%s %s %2d %02d:%02d:%02d %d",
        wdays[wd], mons[mo], tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec, tm->tm_year + 1900);
    return rt_val_str(make_str(buf, (size_t)len));
}

static rt_val tm_asctime(rt_val *a, int64_t n)
{
    if (n > 1) rt_fail_fmt("TypeError", "asctime expected at most 1 argument, got %lld", (long long)n);
    struct tm tm;
    if (n == 0 || rt_val_is_none(a[0])) {
        time_t now = time(NULL);
        localtime_r(&now, &tm);
    } else {
        tm_extract_tuple(a[0], &tm, NULL, NULL, NULL);
    }
    return tm_asctime_from_tm(&tm);
}

static rt_val tm_ctime(rt_val *a, int64_t n)
{
    time_t t = tm_opt_seconds(a, n, "ctime");
    struct tm out;
    if (!localtime_r(&t, &out)) pfs_error(errno, rt_val_none(), rt_val_none());
    return tm_asctime_from_tm(&out);
}

/* Minimal portable C11 strptime covering the common POSIX/Python directives without needing _strptime/re. */
static int tm_parse_int(const char *s, int64_t len, int64_t *pos, int min_d, int max_d, int *out)
{
    int64_t start = *pos;
    int v = 0, cnt = 0;
    while (*pos < len && cnt < max_d && s[*pos] >= '0' && s[*pos] <= '9') {
        v = v * 10 + (s[*pos] - '0');
        (*pos)++;
        cnt++;
    }
    if (cnt < min_d) { *pos = start; return 0; }
    *out = v;
    return 1;
}

static int tm_ci_prefix(const char *s, int64_t len, int64_t pos, const char *word)
{
    size_t wl = strlen(word);
    if (pos + (int64_t)wl > len) return 0;
    for (size_t i = 0; i < wl; i++) {
        char a = s[pos + (int64_t)i], b = word[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return 0;
    }
    return 1;
}

static rt_val tm_strptime(rt_val *a, int64_t n)
{
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "strptime expected at most 2 arguments, got %lld", (long long)n);
    if (!rt_val_is_str(a[0])) rt_fail_fmt("TypeError", "strptime() argument 1 must be str, not %s", tag_name(a[0]));
    rt_str inp = *rt_val_str_ptr(a[0]);
    rt_str fmt = RT_STR("%a %b %d %H:%M:%S %Y");
    if (n == 2) {
        if (!rt_val_is_str(a[1])) rt_fail_fmt("TypeError", "strptime() argument 2 must be str, not %s", tag_name(a[1]));
        fmt = *rt_val_str_ptr(a[1]);
    }
    static const char *const wshort[7] = { "mon", "tue", "wed", "thu", "fri", "sat", "sun" };
    static const char *const wlong[7] = { "monday", "tuesday", "wednesday", "thursday", "friday", "saturday", "sunday" };
    static const char *const mshort[12] = { "jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec" };
    static const char *const mlong[12] = { "january", "february", "march", "april", "may", "june", "july", "august", "september", "october", "november", "december" };
    int year = 1900, mon = 1, mday = 1, hour = 0, min = 0, sec = 0, wday = -1, yday = -1, isdst = -1;
    int ampm = 0; /* 1=AM, 2=PM */
    int64_t si = 0, fi = 0;
    while (fi < fmt.len) {
        char fc = fmt.p[fi++];
        if (fc == ' ' || fc == '\t' || fc == '\n' || fc == '\r') {
            while (si < inp.len && (inp.p[si] == ' ' || inp.p[si] == '\t' || inp.p[si] == '\n' || inp.p[si] == '\r')) si++;
            continue;
        }
        if (fc != '%') {
            if (si >= inp.len || inp.p[si] != fc) goto mismatch;
            si++;
            continue;
        }
        if (fi >= fmt.len) goto mismatch;
        char d = fmt.p[fi++];
        int val = 0;
        switch (d) {
        case '%': if (si >= inp.len || inp.p[si] != '%') goto mismatch; si++; break;
        case 'Y': if (!tm_parse_int(inp.p, inp.len, &si, 1, 4, &year)) goto mismatch; break;
        case 'y': if (!tm_parse_int(inp.p, inp.len, &si, 1, 2, &val)) goto mismatch; year = val >= 69 ? 1900 + val : 2000 + val; break;
        case 'm': if (!tm_parse_int(inp.p, inp.len, &si, 1, 2, &mon) || mon < 1 || mon > 12) goto mismatch; break;
        case 'd': if (!tm_parse_int(inp.p, inp.len, &si, 1, 2, &mday) || mday < 1 || mday > 31) goto mismatch; break;
        case 'H': if (!tm_parse_int(inp.p, inp.len, &si, 1, 2, &hour) || hour < 0 || hour > 23) goto mismatch; break;
        case 'I': if (!tm_parse_int(inp.p, inp.len, &si, 1, 2, &hour) || hour < 1 || hour > 12) goto mismatch; break;
        case 'M': if (!tm_parse_int(inp.p, inp.len, &si, 1, 2, &min) || min < 0 || min > 59) goto mismatch; break;
        case 'S': if (!tm_parse_int(inp.p, inp.len, &si, 1, 2, &sec) || sec < 0 || sec > 61) goto mismatch; break;
        case 'j': if (!tm_parse_int(inp.p, inp.len, &si, 1, 3, &yday) || yday < 1 || yday > 366) goto mismatch; break;
        case 'p':
            if (tm_ci_prefix(inp.p, inp.len, si, "am")) { ampm = 1; si += 2; }
            else if (tm_ci_prefix(inp.p, inp.len, si, "pm")) { ampm = 2; si += 2; }
            else goto mismatch;
            break;
        case 'a': case 'A': {
            const char *const *tbl = d == 'a' ? wshort : wlong;
            int found = -1;
            for (int i = 0; i < 7; i++) if (tm_ci_prefix(inp.p, inp.len, si, tbl[i])) { found = i; si += (int64_t)strlen(tbl[i]); break; }
            if (found < 0) goto mismatch;
            wday = found;
            break;
        }
        case 'b': case 'B': {
            const char *const *tbl = d == 'b' ? mshort : mlong;
            int found = -1;
            for (int i = 0; i < 12; i++) if (tm_ci_prefix(inp.p, inp.len, si, tbl[i])) { found = i + 1; si += (int64_t)strlen(tbl[i]); break; }
            if (found < 0) goto mismatch;
            mon = found;
            break;
        }
        default:
            rt_fail_fmt("ValueError", "'%c' is a bad directive in format '%.*s'", d, (int)fmt.len, fmt.p);
        }
    }
    if (si != inp.len) goto mismatch;
    if (ampm == 1 && hour == 12) hour = 0;
    else if (ampm == 2 && hour < 12) hour += 12;
    /* Compute wday and yday from year/mon/mday if not explicitly supplied. */
    static const int mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int leap = (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) ? 1 : 0;
    if (yday < 0) {
        yday = mday;
        for (int i = 0; i < mon - 1; i++) yday += mdays[i] + (i == 1 ? leap : 0);
    }
    if (wday < 0) {
        /* Sakamoto's algorithm (0=Sun..6=Sat -> Python 0=Mon..6=Sun). */
        static const int t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
        int y = year - (mon < 3 ? 1 : 0);
        int dow = (y + y / 4 - y / 100 + y / 400 + t[mon - 1] + mday) % 7;
        wday = (dow + 6) % 7;
    }
    struct tm res;
    memset(&res, 0, sizeof res);
    res.tm_year = year - 1900;
    res.tm_mon = mon - 1;
    res.tm_mday = mday;
    res.tm_hour = hour;
    res.tm_min = min;
    res.tm_sec = sec;
    res.tm_wday = (wday + 1) % 7;
    res.tm_yday = yday - 1;
    res.tm_isdst = isdst;
    return st_from_tm(&res, NULL, 0, 0);

mismatch:
    rt_fail_fmt("ValueError", "time data '%.*s' does not match format '%.*s'", (int)inp.len, inp.p, (int)fmt.len, fmt.p);
}

static void tm_refresh_tz(rt_obj *m)
{
    tzset();
    /* Match CPython's inittimezone using Jan 1 and Jul 1 of the current year. */
    time_t now = time(NULL);
    struct tm cur;
    localtime_r(&now, &cur);
    int yr = cur.tm_year;
    struct tm jan_in, jul_in, jan, jul;
    memset(&jan_in, 0, sizeof jan_in);
    jan_in.tm_year = yr; jan_in.tm_mon = 0; jan_in.tm_mday = 1; jan_in.tm_isdst = -1;
    time_t tjan = mktime(&jan_in);
    localtime_r(&tjan, &jan);
    memset(&jul_in, 0, sizeof jul_in);
    jul_in.tm_year = yr; jul_in.tm_mon = 6; jul_in.tm_mday = 1; jul_in.tm_isdst = -1;
    time_t tjul = mktime(&jul_in);
    localtime_r(&tjul, &jul);

    long tz = -jan.tm_gmtoff;
    long altz = -jul.tm_gmtoff;
    int dl = 0;
    const char *std_name = jan.tm_zone ? jan.tm_zone : "";
    const char *dst_name = jul.tm_zone ? jul.tm_zone : std_name;
    if (jan.tm_isdst > 0 && jul.tm_isdst == 0) {
        tz = -jul.tm_gmtoff;
        altz = -jan.tm_gmtoff;
        std_name = jul.tm_zone ? jul.tm_zone : "";
        dst_name = jan.tm_zone ? jan.tm_zone : std_name;
        dl = 1;
    } else if (jul.tm_isdst > 0 && jan.tm_isdst == 0) {
        dl = 1;
    } else {
        altz = tz;
        dst_name = std_name;
    }
    nm_set(m, "timezone", rt_val_int((int64_t)tz));
    nm_set(m, "altzone", rt_val_int((int64_t)altz));
    nm_set(m, "daylight", rt_val_int(dl));
    rt_tuple *tzn = rt_tuple_new(2);
    tzn->items[0] = sys_cstr(std_name);
    tzn->items[1] = sys_cstr(dst_name);
    nm_set(m, "tzname", rt_val_tuple(tzn));
}

static rt_val tm_tzset(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "tzset() takes no arguments (%lld given)", (long long)n);
    if (tm_module_obj) tm_refresh_tz(tm_module_obj);
    return rt_val_none();
}

SYS_FUNC(tmf_time, tm_time, "time");
SYS_FUNC(tmf_time_ns, tm_time_ns, "time_ns");
SYS_FUNC(tmf_monotonic, tm_monotonic, "monotonic");
SYS_FUNC(tmf_monotonic_ns, tm_monotonic_ns, "monotonic_ns");
SYS_FUNC(tmf_perf_counter, tm_perf_counter, "perf_counter");
SYS_FUNC(tmf_perf_counter_ns, tm_perf_counter_ns, "perf_counter_ns");
SYS_FUNC(tmf_process_time, tm_process_time, "process_time");
SYS_FUNC(tmf_process_time_ns, tm_process_time_ns, "process_time_ns");
SYS_FUNC(tmf_thread_time, tm_thread_time, "thread_time");
SYS_FUNC(tmf_thread_time_ns, tm_thread_time_ns, "thread_time_ns");
SYS_FUNC(tmf_clock_gettime, tm_clock_gettime, "clock_gettime");
SYS_FUNC(tmf_clock_gettime_ns, tm_clock_gettime_ns, "clock_gettime_ns");
SYS_FUNC(tmf_clock_getres, tm_clock_getres, "clock_getres");
SYS_FUNC(tmf_get_clock_info, tm_get_clock_info, "get_clock_info");
SYS_FUNC(tmf_sleep, tm_sleep, "sleep");
SYS_FUNC(tmf_gmtime, tm_gmtime, "gmtime");
SYS_FUNC(tmf_localtime, tm_localtime, "localtime");
SYS_FUNC(tmf_mktime, tm_mktime, "mktime");
SYS_FUNC(tmf_strftime, tm_strftime, "strftime");
SYS_FUNC(tmf_strptime, tm_strptime, "strptime");
SYS_FUNC(tmf_asctime, tm_asctime, "asctime");
SYS_FUNC(tmf_ctime, tm_ctime, "ctime");
SYS_FUNC(tmf_tzset, tm_tzset, "tzset");

SYS_FUNC(stf_init, st_init, "struct_time.__init__");
SYS_FUNC(stf_repr, st_repr, "struct_time.__repr__");
SYS_FUNC(stf_year, st_get_year, "struct_time.tm_year");
SYS_FUNC(stf_mon, st_get_mon, "struct_time.tm_mon");
SYS_FUNC(stf_mday, st_get_mday, "struct_time.tm_mday");
SYS_FUNC(stf_hour, st_get_hour, "struct_time.tm_hour");
SYS_FUNC(stf_min, st_get_min, "struct_time.tm_min");
SYS_FUNC(stf_sec, st_get_sec, "struct_time.tm_sec");
SYS_FUNC(stf_wday, st_get_wday, "struct_time.tm_wday");
SYS_FUNC(stf_yday, st_get_yday, "struct_time.tm_yday");
SYS_FUNC(stf_isdst, st_get_isdst, "struct_time.tm_isdst");
SYS_FUNC(stf_zone, st_get_zone, "struct_time.tm_zone");
SYS_FUNC(stf_gmtoff, st_get_gmtoff, "struct_time.tm_gmtoff");

static rt_slot st_slots[] = {
    IOS("__init__", stf_init), IOS("__repr__", stf_repr),
};

static rt_class *tm_st_bases[1] = { &rt_type_tuple };
static rt_class tm_struct_time_class = {
    .name = "struct_time",
    .slots = st_slots,
    .nslots = (int32_t)(sizeof st_slots / sizeof st_slots[0]),
    .size = sizeof(rt_struct_time_obj),
    .bases = tm_st_bases,
    .nbases = 1,
};

static void tm_init_classes(void)
{
    if (tm_classes_ready) return;
    tm_classes_ready = 1;
    rt_cls_enable();
    rt_class_init(&tm_struct_time_class);
    io_set_prop(&tm_struct_time_class, "tm_year", &stf_year);
    io_set_prop(&tm_struct_time_class, "tm_mon", &stf_mon);
    io_set_prop(&tm_struct_time_class, "tm_mday", &stf_mday);
    io_set_prop(&tm_struct_time_class, "tm_hour", &stf_hour);
    io_set_prop(&tm_struct_time_class, "tm_min", &stf_min);
    io_set_prop(&tm_struct_time_class, "tm_sec", &stf_sec);
    io_set_prop(&tm_struct_time_class, "tm_wday", &stf_wday);
    io_set_prop(&tm_struct_time_class, "tm_yday", &stf_yday);
    io_set_prop(&tm_struct_time_class, "tm_isdst", &stf_isdst);
    io_set_prop(&tm_struct_time_class, "tm_zone", &stf_zone);
    io_set_prop(&tm_struct_time_class, "tm_gmtoff", &stf_gmtoff);
    ntab_put((ntab **)&tm_struct_time_class.extra, rt_name_c("n_fields"), rt_val_int(11));
    ntab_put((ntab **)&tm_struct_time_class.extra, rt_name_c("n_sequence_fields"), rt_val_int(9));
    ntab_put((ntab **)&tm_struct_time_class.extra, rt_name_c("n_unnamed_fields"), rt_val_int(0));
}

static void nm_build_time(rt_obj *m)
{
    tm_init_classes();
    tm_module_obj = m;
    rt_gc_add_root(&tm_module_obj, sizeof tm_module_obj);
    nm_set(m, "time", sys_func_val(&tmf_time));
    nm_set(m, "time_ns", sys_func_val(&tmf_time_ns));
    nm_set(m, "monotonic", sys_func_val(&tmf_monotonic));
    nm_set(m, "monotonic_ns", sys_func_val(&tmf_monotonic_ns));
    nm_set(m, "perf_counter", sys_func_val(&tmf_perf_counter));
    nm_set(m, "perf_counter_ns", sys_func_val(&tmf_perf_counter_ns));
    nm_set(m, "process_time", sys_func_val(&tmf_process_time));
    nm_set(m, "process_time_ns", sys_func_val(&tmf_process_time_ns));
    nm_set(m, "thread_time", sys_func_val(&tmf_thread_time));
    nm_set(m, "thread_time_ns", sys_func_val(&tmf_thread_time_ns));
    nm_set(m, "clock_gettime", sys_func_val(&tmf_clock_gettime));
    nm_set(m, "clock_gettime_ns", sys_func_val(&tmf_clock_gettime_ns));
    nm_set(m, "clock_getres", sys_func_val(&tmf_clock_getres));
    nm_set(m, "get_clock_info", sys_func_val(&tmf_get_clock_info));
    nm_set(m, "sleep", sys_func_val(&tmf_sleep));
    nm_set(m, "gmtime", sys_func_val(&tmf_gmtime));
    nm_set(m, "localtime", sys_func_val(&tmf_localtime));
    nm_set(m, "mktime", sys_func_val(&tmf_mktime));
    nm_set(m, "strftime", sys_func_val(&tmf_strftime));
    nm_set(m, "strptime", sys_func_val(&tmf_strptime));
    nm_set(m, "asctime", sys_func_val(&tmf_asctime));
    nm_set(m, "ctime", sys_func_val(&tmf_ctime));
    nm_set(m, "tzset", sys_func_val(&tmf_tzset));
    nm_set(m, "struct_time", rt_val_class(&tm_struct_time_class));
    nm_set(m, "_STRUCT_TM_ITEMS", rt_val_int(11));
    nm_set(m, "CLOCK_REALTIME", rt_val_int((int64_t)CLOCK_REALTIME));
    nm_set(m, "CLOCK_MONOTONIC", rt_val_int((int64_t)CLOCK_MONOTONIC));
    nm_set(m, "CLOCK_PROCESS_CPUTIME_ID", rt_val_int((int64_t)CLOCK_PROCESS_CPUTIME_ID));
    nm_set(m, "CLOCK_THREAD_CPUTIME_ID", rt_val_int((int64_t)CLOCK_THREAD_CPUTIME_ID));
#ifdef CLOCK_MONOTONIC_RAW
    nm_set(m, "CLOCK_MONOTONIC_RAW", rt_val_int((int64_t)CLOCK_MONOTONIC_RAW));
#endif
    tm_refresh_tz(m);
}

void rt_reg_mod_time(void) { rt_native_register("time", nm_build_time); }
