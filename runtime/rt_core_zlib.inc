/* canopy runtime: native core `zlib` (CPython 3.15.3 Modules/zlibmodule.c).
 * Included by rt_core_zlib.c (and rt.c amalgamation when CANOPY_WITH_ZLIB is defined).
 * Decoupled via rt_reg_mod_zlib() so programs that never import zlib link zero bytes.
 * Plain ISO C11 only. */

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZL_DEF_BUF_SIZE (16 * 1024)
#if MAX_MEM_LEVEL >= 8
#define ZL_DEF_MEM_LEVEL 8
#else
#define ZL_DEF_MEM_LEVEL MAX_MEM_LEVEL
#endif
#define ZL_CHUNK ((uInt)(1u << 30))

static const unsigned char zl_empty_byte = 0;

/* ---------- exception class ---------- */

static rt_class *zl_error_bases[1] = { &rt_exc_Exception };
static rt_class zl_error_class = {
    .name = "error",
    .size = sizeof(struct rt_exc),
    .bases = zl_error_bases,
    .nbases = 1,
    .is_exc = 1,
};

static int zl_classes_ready = 0;
static void zl_init_classes(void);

static _Noreturn void zl_raise_error(const char *msg)
{
    zl_init_classes();
    rt_val arg = sys_cstr(msg ? msg : "");
    rt_raise_val(exc_new_instance(&zl_error_class, &arg, 1));
}

static _Noreturn void zl_raise_zlib_err(int err, const char *zmsg, const char *ctx)
{
    char buf[384];
    const char *detail = NULL;
    if (err == Z_VERSION_ERROR) {
        detail = "library version mismatch";
    } else if (zmsg != NULL && zmsg[0] != '\0') {
        detail = zmsg;
    } else {
        switch (err) {
        case Z_BUF_ERROR:
            detail = "incomplete or truncated stream";
            break;
        case Z_STREAM_ERROR:
            detail = "inconsistent stream state";
            break;
        case Z_DATA_ERROR:
            detail = "invalid input data";
            break;
        default:
            detail = NULL;
            break;
        }
    }
    if (detail != NULL) {
        snprintf(buf, sizeof buf, "Error %d %s: %.200s", err, ctx, detail);
    } else {
        snprintf(buf, sizeof buf, "Error %d %s", err, ctx);
    }
    zl_raise_error(buf);
}

static _Noreturn void zl_error(const z_stream *zst, int err, const char *ctx)
{
    zl_raise_zlib_err(err, zst ? zst->msg : NULL, ctx);
}

/* ---------- GC / value / argument helpers ---------- */

static inline void zl_set_val(rt_val *slot, rt_val v)
{
    *slot = v;
    rt_gc_wb_val(slot, v);
}

static rt_val zl_bytes_concat(rt_val prev, const unsigned char *p, int64_t n)
{
    if (n <= 0) return prev;
    rt_val tail = rt_bytes_from(p, n);
    const unsigned char *pp = NULL;
    int64_t pn = 0;
    if (by_buf(prev, &pp, &pn) && pn == 0) return tail;
    return rt_bytes_add(prev, tail);
}

static void zl_need_bytes(rt_val v, const unsigned char **p, int64_t *n)
{
    if (by_buf(v, p, n)) return;
    if (by_strided(v)) by_not_contiguous();
    rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(v));
}

static void zl_need_zdict_buf(rt_val v, const unsigned char **p, int64_t *n)
{
    if (by_buf(v, p, n)) return;
    if (by_strided(v)) by_not_contiguous();
    rt_fail("TypeError", "zdict argument must support the buffer protocol");
}

static int64_t zl_int_arg(rt_val v)
{
    rt_int iv;
    if (rt_big_to_i64(v, &iv)) return (int64_t)iv;
    if (rt_val_is_big(v)) rt_fail("OverflowError", "Python int too large to convert to C ssize_t");
    if (rt_val_is_obj(v)) {
        rt_val idx;
        if (rt_obj_special(v, "__index__", NULL, 0, &idx)) {
            if (rt_big_to_i64(idx, &iv)) return (int64_t)iv;
            if (rt_val_is_big(idx)) rt_fail("OverflowError", "Python int too large to convert to C ssize_t");
        }
    }
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
}

static int zl_cint_arg(rt_val v)
{
    int64_t iv = zl_int_arg(v);
    if (iv < (int64_t)INT_MIN || iv > (int64_t)INT_MAX) {
        rt_fail("OverflowError", "Python int too large to convert to C int");
    }
    return (int)iv;
}

static uint32_t zl_u32_mask_arg(rt_val v)
{
    rt_int iv;
    if (rt_val_is_obj(v)) {
        rt_val idx;
        if (rt_obj_special(v, "__index__", NULL, 0, &idx)) {
            v = idx;
        }
    }
    if (rt_big_to_i64(v, &iv)) return (uint32_t)(uint64_t)iv;
    if (rt_val_is_big(v)) {
        const rt_big *bg = rt_val_big_ptr(v);
        uint32_t lo = bg->n > 0 ? bg->d[0] : 0u;
        return bg->neg ? (uint32_t)(0u - lo) : lo;
    }
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
}

/* ---------- dynamic output buffer ---------- */

typedef struct {
    unsigned char *data;
    size_t len;
    size_t cap;
} zl_buf;

static void zl_buf_init(zl_buf *b)
{
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void zl_buf_free(zl_buf *b)
{
    if (b->data != NULL) {
        free(b->data);
        b->data = NULL;
    }
    b->len = 0;
    b->cap = 0;
}

static int zl_buf_ensure(zl_buf *b, size_t need_extra)
{
    if (need_extra == 0) return 1;
    if (b->cap >= b->len && (b->cap - b->len) >= need_extra) return 1;
    if (need_extra > (size_t)INT64_MAX - b->len) return 0;
    size_t target = b->len + need_extra;
    size_t ncap = b->cap ? b->cap : (size_t)ZL_DEF_BUF_SIZE;
    while (ncap < target) {
        if (ncap > ((size_t)INT64_MAX / 2u)) {
            ncap = target;
            break;
        }
        ncap *= 2u;
    }
    unsigned char *np = (unsigned char *)realloc(b->data, ncap);
    if (np == NULL) return 0;
    b->data = np;
    b->cap = ncap;
    return 1;
}

static rt_val zl_buf_finish(zl_buf *b)
{
    rt_val r = rt_bytes_from(b->data ? b->data : &zl_empty_byte, (int64_t)b->len);
    zl_buf_free(b);
    return r;
}

static void zl_copy_zmsg(const z_stream *zst, char *dst, size_t dst_sz)
{
    if (zst != NULL && zst->msg != NULL && dst_sz > 0) {
        snprintf(dst, dst_sz, "%s", zst->msg);
    } else if (dst_sz > 0) {
        dst[0] = '\0';
    }
}

static int zl_apply_inflate_zdict(z_stream *zst, rt_val zdict_val)
{
    const unsigned char *dp = NULL;
    int64_t dn = 0;
    if (!by_buf(zdict_val, &dp, &dn) || dn <= 0) return Z_NEED_DICT;
    uInt dlen;
    if (dn > (int64_t)UINT_MAX) {
        dp += (dn - (int64_t)UINT_MAX);
        dlen = UINT_MAX;
    } else {
        dlen = (uInt)dn;
    }
    return inflateSetDictionary(zst, (const Bytef *)dp, dlen);
}

/* ---------- module-level compress / decompress ---------- */

static rt_val zl_compress(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *in_p = NULL;
    int64_t in_n = 0;
    zl_need_bytes(a[0], &in_p, &in_n);
    int level = zl_cint_arg(a[1]);
    int wbits = zl_cint_arg(a[2]);

    z_stream zst;
    memset(&zst, 0, sizeof zst);
    int err = deflateInit2(&zst, level, Z_DEFLATED, wbits, ZL_DEF_MEM_LEVEL, Z_DEFAULT_STRATEGY);
    if (err != Z_OK) {
        if (err == Z_MEM_ERROR) {
            rt_fail("MemoryError", "Out of memory while compressing data");
        }
        if (err == Z_STREAM_ERROR) {
            zl_raise_error("Bad compression level");
        }
        char msg[256];
        zl_copy_zmsg(&zst, msg, sizeof msg);
        deflateEnd(&zst);
        zl_raise_zlib_err(err, msg, "while compressing data");
    }

    zl_buf out;
    zl_buf_init(&out);

    size_t init_sz = (size_t)ZL_DEF_BUF_SIZE;
    if (in_n <= 1024 * 1024) {
        uLong bnd = deflateBound(&zst, (uLong)in_n);
        if (bnd < 64u) bnd = 64u;
        init_sz = (size_t)bnd;
    }
    if (!zl_buf_ensure(&out, init_sz)) {
        deflateEnd(&zst);
        rt_fail("MemoryError", "Out of memory while compressing data");
    }

    const unsigned char *cur = in_p;
    int64_t rem = in_n;
    size_t step = (size_t)ZL_DEF_BUF_SIZE;

    do {
        if (zst.avail_in == 0 && rem > 0) {
            uInt chunk = rem > (int64_t)ZL_CHUNK ? ZL_CHUNK : (uInt)rem;
            zst.next_in = (Bytef *)(uintptr_t)cur;
            zst.avail_in = chunk;
            cur += chunk;
            rem -= chunk;
        }
        if (out.cap == out.len) {
            if (!zl_buf_ensure(&out, step)) {
                deflateEnd(&zst);
                zl_buf_free(&out);
                rt_fail("MemoryError", "Out of memory while compressing data");
            }
            if (step < (size_t)(16 * 1024 * 1024)) step *= 2u;
        }
        size_t avail = out.cap - out.len;
        uInt out_chunk = avail > (size_t)ZL_CHUNK ? ZL_CHUNK : (uInt)avail;
        zst.next_out = (Bytef *)(out.data + out.len);
        zst.avail_out = out_chunk;
        err = deflate(&zst, rem > 0 ? Z_NO_FLUSH : Z_FINISH);
        out.len += (size_t)(out_chunk - zst.avail_out);
    } while (err == Z_OK || (err == Z_BUF_ERROR && zst.avail_out == 0));

    if (err != Z_STREAM_END) {
        char msg[256];
        zl_copy_zmsg(&zst, msg, sizeof msg);
        deflateEnd(&zst);
        zl_buf_free(&out);
        if (err == Z_MEM_ERROR) rt_fail("MemoryError", "Out of memory while compressing data");
        zl_raise_zlib_err(err, msg, "while compressing data");
    }

    err = deflateEnd(&zst);
    if (err != Z_OK) {
        char msg[256];
        zl_copy_zmsg(&zst, msg, sizeof msg);
        zl_buf_free(&out);
        zl_raise_zlib_err(err, msg, "while finishing compression");
    }
    return zl_buf_finish(&out);
}

static rt_val zl_decompress(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *in_p = NULL;
    int64_t in_n = 0;
    zl_need_bytes(a[0], &in_p, &in_n);
    int wbits = zl_cint_arg(a[1]);
    int64_t bufsize = zl_int_arg(a[2]);
    if (bufsize < 0) {
        rt_fail("ValueError", "bufsize cannot be negative");
    }
    if (bufsize == 0) bufsize = 1;

    z_stream zst;
    memset(&zst, 0, sizeof zst);
    int err = inflateInit2(&zst, wbits);
    if (err != Z_OK) {
        if (err == Z_MEM_ERROR) {
            rt_fail("MemoryError", "Out of memory while decompressing data");
        }
        char msg[256];
        zl_copy_zmsg(&zst, msg, sizeof msg);
        inflateEnd(&zst);
        zl_raise_zlib_err(err, msg, "while preparing to decompress data");
    }

    zl_buf out;
    zl_buf_init(&out);
    size_t init_sz = (size_t)bufsize;
    if (init_sz > (size_t)(16 * 1024 * 1024)) init_sz = (size_t)(16 * 1024 * 1024);
    if (!zl_buf_ensure(&out, init_sz)) {
        inflateEnd(&zst);
        rt_fail("MemoryError", "Out of memory while decompressing data");
    }

    const unsigned char *cur = in_p;
    int64_t rem = in_n;
    size_t step = init_sz < (size_t)ZL_DEF_BUF_SIZE ? (size_t)ZL_DEF_BUF_SIZE : init_sz;

    do {
        if (zst.avail_in == 0 && rem > 0) {
            uInt chunk = rem > (int64_t)ZL_CHUNK ? ZL_CHUNK : (uInt)rem;
            zst.next_in = (Bytef *)(uintptr_t)cur;
            zst.avail_in = chunk;
            cur += chunk;
            rem -= chunk;
        }
        if (out.cap == out.len) {
            if (!zl_buf_ensure(&out, step)) {
                inflateEnd(&zst);
                zl_buf_free(&out);
                rt_fail("MemoryError", "Out of memory while decompressing data");
            }
            if (step < (size_t)(16 * 1024 * 1024)) step *= 2u;
        }
        size_t avail = out.cap - out.len;
        uInt out_chunk = avail > (size_t)ZL_CHUNK ? ZL_CHUNK : (uInt)avail;
        zst.next_out = (Bytef *)(out.data + out.len);
        zst.avail_out = out_chunk;
        err = inflate(&zst, rem > 0 ? Z_NO_FLUSH : Z_FINISH);
        out.len += (size_t)(out_chunk - zst.avail_out);
    } while (err == Z_OK || (err == Z_BUF_ERROR && zst.avail_out == 0));

    if (err != Z_STREAM_END) {
        char msg[256];
        zl_copy_zmsg(&zst, msg, sizeof msg);
        inflateEnd(&zst);
        zl_buf_free(&out);
        if (err == Z_MEM_ERROR) rt_fail("MemoryError", "Out of memory while decompressing data");
        zl_raise_zlib_err(err, msg, "while decompressing data");
    }

    err = inflateEnd(&zst);
    if (err != Z_OK) {
        char msg[256];
        zl_copy_zmsg(&zst, msg, sizeof msg);
        zl_buf_free(&out);
        zl_raise_zlib_err(err, msg, "while finishing data decompression");
    }
    return zl_buf_finish(&out);
}

/* ---------- zlib.Compress (compressobj) ---------- */

typedef struct {
    rt_obj hdr;
    z_stream zst;
    int is_initialised;
} zl_comp_obj;

static rt_class zl_comp_class;

static zl_comp_obj *zl_comp_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) ||
        !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &zl_comp_class)) {
        rt_fail_fmt("TypeError", "descriptor '%s' for 'zlib.Compress' objects doesn't apply to a '%s' object",
                    meth, n > 0 ? tag_name(a[0]) : "NoneType");
    }
    return (zl_comp_obj *)rt_val_obj_ptr(a[0]);
}

static rt_val zl_comp_no_construct(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    rt_fail("TypeError", "cannot create 'zlib.Compress' instances");
}

static rt_val zl_comp_del(rt_val *a, int64_t n)
{
    zl_comp_obj *o = zl_comp_self(a, n, "__del__");
    if (o->is_initialised) {
        deflateEnd(&o->zst);
        o->is_initialised = 0;
    }
    return rt_val_none();
}

static rt_val zl_compressobj(rt_val *a, int64_t n)
{
    (void)n;
    zl_init_classes();
    int level = zl_cint_arg(a[0]);
    int method = zl_cint_arg(a[1]);
    int wbits = zl_cint_arg(a[2]);
    int memLevel = zl_cint_arg(a[3]);
    int strategy = zl_cint_arg(a[4]);
    int has_zdict = !rt_val_is_dummy(a[5]);
    const unsigned char *zd_p = NULL;
    int64_t zd_n = 0;
    if (has_zdict) {
        zl_need_bytes(a[5], &zd_p, &zd_n);
    }

    zl_comp_obj *o = (zl_comp_obj *)rt_obj_new(&zl_comp_class, sizeof(zl_comp_obj));
    memset(&o->zst, 0, sizeof o->zst);
    o->is_initialised = 0;

    int err = deflateInit2(&o->zst, level, method, wbits, memLevel, strategy);
    if (err != Z_OK) {
        if (err == Z_MEM_ERROR) {
            rt_fail("MemoryError", "Can't allocate memory for compression object");
        }
        if (err == Z_STREAM_ERROR) {
            rt_fail("ValueError", "Invalid initialization option");
        }
        zl_error(&o->zst, err, "while creating compression object");
    }
    o->is_initialised = 1;

    if (has_zdict) {
        uInt dlen;
        const unsigned char *dp = zd_p;
        if (zd_n > (int64_t)UINT_MAX) {
            dp += (zd_n - (int64_t)UINT_MAX);
            dlen = UINT_MAX;
        } else {
            dlen = (uInt)zd_n;
        }
        err = deflateSetDictionary(&o->zst, (const Bytef *)(dp ? dp : &zl_empty_byte), dlen);
        if (err != Z_OK) {
            char msg[256];
            zl_copy_zmsg(&o->zst, msg, sizeof msg);
            deflateEnd(&o->zst);
            o->is_initialised = 0;
            if (err == Z_STREAM_ERROR) {
                rt_fail("ValueError", "Invalid dictionary");
            }
            zl_raise_zlib_err(err, msg, "while setting zdict");
        }
    }
    return rt_val_obj(&o->hdr);
}

static rt_val zl_comp_compress(rt_val *a, int64_t n)
{
    zl_comp_obj *o = zl_comp_self(a, n, "compress");
    const unsigned char *in_p = NULL;
    int64_t in_n = 0;
    zl_need_bytes(a[1], &in_p, &in_n);

    if (!o->is_initialised) {
        zl_raise_zlib_err(Z_STREAM_ERROR, NULL, "while compressing data");
    }
    if (in_n == 0) {
        return rt_bytes_from(&zl_empty_byte, 0);
    }

    zl_buf out;
    zl_buf_init(&out);
    if (!zl_buf_ensure(&out, (size_t)ZL_DEF_BUF_SIZE)) {
        rt_fail("MemoryError", "Out of memory while compressing data");
    }

    const unsigned char *cur = in_p;
    int64_t rem = in_n;
    size_t step = (size_t)ZL_DEF_BUF_SIZE;
    int err = Z_OK;

    o->zst.avail_in = 0;
    do {
        if (o->zst.avail_in == 0 && rem > 0) {
            uInt chunk = rem > (int64_t)ZL_CHUNK ? ZL_CHUNK : (uInt)rem;
            o->zst.next_in = (Bytef *)(uintptr_t)cur;
            o->zst.avail_in = chunk;
            cur += chunk;
            rem -= chunk;
        }
        if (out.cap == out.len) {
            if (!zl_buf_ensure(&out, step)) {
                zl_buf_free(&out);
                rt_fail("MemoryError", "Out of memory while compressing data");
            }
            if (step < (size_t)(16 * 1024 * 1024)) step *= 2u;
        }
        size_t avail = out.cap - out.len;
        uInt out_chunk = avail > (size_t)ZL_CHUNK ? ZL_CHUNK : (uInt)avail;
        o->zst.next_out = (Bytef *)(out.data + out.len);
        o->zst.avail_out = out_chunk;
        err = deflate(&o->zst, Z_NO_FLUSH);
        out.len += (size_t)(out_chunk - o->zst.avail_out);
    } while (err == Z_OK && (rem > 0 || o->zst.avail_in > 0 || o->zst.avail_out == 0));

    if (err == Z_BUF_ERROR && rem == 0 && o->zst.avail_in == 0 && o->zst.avail_out > 0) {
        err = Z_OK;
    }
    if (err != Z_OK) {
        zl_buf_free(&out);
        if (err == Z_MEM_ERROR) rt_fail("MemoryError", "Out of memory while compressing data");
        zl_error(&o->zst, err, "while compressing data");
    }
    return zl_buf_finish(&out);
}

static rt_val zl_comp_flush(rt_val *a, int64_t n)
{
    zl_comp_obj *o = zl_comp_self(a, n, "flush");
    int mode = zl_cint_arg(a[1]);

    if (mode == Z_NO_FLUSH) {
        return rt_bytes_from(&zl_empty_byte, 0);
    }
    if (!o->is_initialised) {
        zl_raise_zlib_err(Z_STREAM_ERROR, NULL, "while flushing");
    }

    zl_buf out;
    zl_buf_init(&out);
    if (!zl_buf_ensure(&out, (size_t)ZL_DEF_BUF_SIZE)) {
        rt_fail("MemoryError", "Out of memory while flushing");
    }

    o->zst.next_in = (Bytef *)(uintptr_t)&zl_empty_byte;
    o->zst.avail_in = 0;

    size_t step = (size_t)ZL_DEF_BUF_SIZE;
    int err;
    for (;;) {
        if (out.cap == out.len) {
            if (!zl_buf_ensure(&out, step)) {
                zl_buf_free(&out);
                rt_fail("MemoryError", "Out of memory while flushing");
            }
            if (step < (size_t)(16 * 1024 * 1024)) step *= 2u;
        }
        size_t avail = out.cap - out.len;
        uInt out_chunk = avail > (size_t)ZL_CHUNK ? ZL_CHUNK : (uInt)avail;
        o->zst.next_out = (Bytef *)(out.data + out.len);
        o->zst.avail_out = out_chunk;
        err = deflate(&o->zst, mode);
        out.len += (size_t)(out_chunk - o->zst.avail_out);
        if (mode == Z_FINISH) {
            if (err == Z_OK || (err == Z_BUF_ERROR && o->zst.avail_out == 0)) continue;
            break;
        } else {
            if ((err == Z_OK || err == Z_BUF_ERROR) && o->zst.avail_out == 0) continue;
            break;
        }
    }

    if (mode == Z_FINISH) {
        if (err != Z_STREAM_END) {
            zl_buf_free(&out);
            if (err == Z_MEM_ERROR) rt_fail("MemoryError", "Out of memory while flushing");
            zl_error(&o->zst, err, "while flushing");
        }
        err = deflateEnd(&o->zst);
        o->is_initialised = 0;
        if (err != Z_OK) {
            char msg[256];
            zl_copy_zmsg(&o->zst, msg, sizeof msg);
            zl_buf_free(&out);
            zl_raise_zlib_err(err, msg, "while finishing compression");
        }
    } else {
        if (err != Z_OK && !(err == Z_BUF_ERROR && o->zst.avail_out > 0)) {
            zl_buf_free(&out);
            if (err == Z_MEM_ERROR) rt_fail("MemoryError", "Out of memory while flushing");
            zl_error(&o->zst, err, "while flushing");
        }
    }
    return zl_buf_finish(&out);
}

static rt_val zl_comp_copy_impl(zl_comp_obj *o)
{
    if (!o->is_initialised) {
        rt_fail("ValueError", "Inconsistent stream state");
    }
    zl_comp_obj *c = (zl_comp_obj *)rt_obj_new(&zl_comp_class, sizeof(zl_comp_obj));
    memset(&c->zst, 0, sizeof c->zst);
    c->is_initialised = 0;
    int err = deflateCopy(&c->zst, &o->zst);
    if (err != Z_OK) {
        if (err == Z_STREAM_ERROR) rt_fail("ValueError", "Inconsistent stream state");
        if (err == Z_MEM_ERROR) rt_fail("MemoryError", "Can't allocate memory for compression object");
        zl_error(&o->zst, err, "while copying compression object");
    }
    c->is_initialised = 1;
    return rt_val_obj(&c->hdr);
}

static rt_val zl_comp_copy(rt_val *a, int64_t n)
{
    zl_comp_obj *o = zl_comp_self(a, n, "copy");
    if (n != 1) rt_fail_fmt("TypeError", "copy() takes no arguments (%lld given)", (long long)(n - 1));
    return zl_comp_copy_impl(o);
}

static rt_val zl_comp_dunder_copy(rt_val *a, int64_t n)
{
    zl_comp_obj *o = zl_comp_self(a, n, "__copy__");
    if (n != 1) rt_fail_fmt("TypeError", "__copy__() takes no arguments (%lld given)", (long long)(n - 1));
    return zl_comp_copy_impl(o);
}

static rt_val zl_comp_dunder_deepcopy(rt_val *a, int64_t n)
{
    zl_comp_obj *o = zl_comp_self(a, n, "__deepcopy__");
    if (n != 2) rt_fail_fmt("TypeError", "__deepcopy__() takes exactly one argument (%lld given)", (long long)(n - 1));
    return zl_comp_copy_impl(o);
}

/* ---------- zlib.Decompress (decompressobj) ---------- */

typedef struct {
    rt_obj hdr;
    /* Exact GC-traced rt_val slots immediately after hdr (RT_CLS_GC_VALS(3)) */
    rt_val unused_data;
    rt_val unconsumed_tail;
    rt_val zdict;
    /* Non-GC C state */
    z_stream zst;
    int is_initialised;
    int eof;
    int wbits;
} zl_decomp_obj;

static rt_class zl_decomp_class;

static zl_decomp_obj *zl_decomp_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) ||
        !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &zl_decomp_class)) {
        rt_fail_fmt("TypeError", "descriptor '%s' for 'zlib.Decompress' objects doesn't apply to a '%s' object",
                    meth, n > 0 ? tag_name(a[0]) : "NoneType");
    }
    return (zl_decomp_obj *)rt_val_obj_ptr(a[0]);
}

static rt_val zl_decomp_no_construct(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    rt_fail("TypeError", "cannot create 'zlib.Decompress' instances");
}

static rt_val zl_decomp_del(rt_val *a, int64_t n)
{
    zl_decomp_obj *o = zl_decomp_self(a, n, "__del__");
    if (o->is_initialised) {
        inflateEnd(&o->zst);
        o->is_initialised = 0;
    }
    return rt_val_none();
}

static rt_val zl_decomp_prop_eof(rt_val *a, int64_t n)
{
    zl_decomp_obj *o = zl_decomp_self(a, n, "eof");
    return rt_val_bool(o->eof != 0);
}

static rt_val zl_decomp_prop_unused(rt_val *a, int64_t n)
{
    zl_decomp_obj *o = zl_decomp_self(a, n, "unused_data");
    return o->unused_data;
}

static rt_val zl_decomp_prop_unconsumed(rt_val *a, int64_t n)
{
    zl_decomp_obj *o = zl_decomp_self(a, n, "unconsumed_tail");
    return o->unconsumed_tail;
}

static rt_val zl_decompressobj(rt_val *a, int64_t n)
{
    (void)n;
    zl_init_classes();
    int wbits = zl_cint_arg(a[0]);
    const unsigned char *zd_p = NULL;
    int64_t zd_n = 0;
    rt_val zd_bytes;
    if (!rt_val_is_dummy(a[1])) {
        zl_need_zdict_buf(a[1], &zd_p, &zd_n);
        zd_bytes = rt_bytes_from(zd_p ? zd_p : &zl_empty_byte, zd_n);
    } else {
        zd_bytes = rt_bytes_from(&zl_empty_byte, 0);
    }

    zl_decomp_obj *o = (zl_decomp_obj *)rt_obj_new(&zl_decomp_class, sizeof(zl_decomp_obj));
    rt_val empty = rt_bytes_from(&zl_empty_byte, 0);
    zl_set_val(&o->unused_data, empty);
    zl_set_val(&o->unconsumed_tail, empty);
    zl_set_val(&o->zdict, zd_bytes);
    memset(&o->zst, 0, sizeof o->zst);
    o->is_initialised = 0;
    o->eof = 0;
    o->wbits = wbits;

    int err = inflateInit2(&o->zst, wbits);
    if (err != Z_OK) {
        if (err == Z_STREAM_ERROR) rt_fail("ValueError", "Invalid initialization option");
        if (err == Z_MEM_ERROR) rt_fail("MemoryError", "Can't allocate memory for decompression object");
        zl_error(&o->zst, err, "while creating decompression object");
    }
    o->is_initialised = 1;

    if (wbits < 0 && zd_n > 0) {
        err = zl_apply_inflate_zdict(&o->zst, o->zdict);
        if (err != Z_OK) {
            char msg[256];
            zl_copy_zmsg(&o->zst, msg, sizeof msg);
            inflateEnd(&o->zst);
            o->is_initialised = 0;
            zl_raise_zlib_err(err, msg, "while setting zdict");
        }
    }
    return rt_val_obj(&o->hdr);
}

static rt_val zl_decomp_decompress(rt_val *a, int64_t n)
{
    zl_decomp_obj *o = zl_decomp_self(a, n, "decompress");
    const unsigned char *in_p = NULL;
    int64_t in_n = 0;
    zl_need_bytes(a[1], &in_p, &in_n);
    int64_t max_length = zl_int_arg(a[2]);
    if (max_length < 0) {
        rt_fail("ValueError", "max_length cannot be negative");
    }
    if (!o->is_initialised) {
        zl_raise_zlib_err(Z_STREAM_ERROR, NULL, "while decompressing data");
    }
    if (o->eof) {
        rt_val nu = zl_bytes_concat(o->unused_data, in_p, in_n);
        zl_set_val(&o->unused_data, nu);
        zl_set_val(&o->unconsumed_tail, rt_bytes_from(&zl_empty_byte, 0));
        return rt_bytes_from(&zl_empty_byte, 0);
    }

    zl_buf out;
    zl_buf_init(&out);
    size_t step = (size_t)ZL_DEF_BUF_SIZE;
    if (max_length > 0 && (size_t)max_length < step) {
        step = (size_t)max_length;
    }
    if (!zl_buf_ensure(&out, step)) {
        rt_fail("MemoryError", "Out of memory while decompressing data");
    }

    const unsigned char *cur = in_p;
    int64_t rem = in_n;
    o->zst.next_in = (Bytef *)(uintptr_t)(in_p ? in_p : &zl_empty_byte);
    o->zst.avail_in = 0;

    int err = Z_OK;
    for (;;) {
        if (o->zst.avail_in == 0 && rem > 0) {
            uInt chunk = rem > (int64_t)ZL_CHUNK ? ZL_CHUNK : (uInt)rem;
            o->zst.next_in = (Bytef *)(uintptr_t)cur;
            o->zst.avail_in = chunk;
            cur += chunk;
            rem -= chunk;
        }
        size_t want;
        if (max_length > 0) {
            int64_t left = max_length - (int64_t)out.len;
            if (left <= 0) break;
            want = (size_t)left;
            if (want > step) want = step;
        } else {
            want = step;
        }
        if (out.cap - out.len < want) {
            if (!zl_buf_ensure(&out, want)) {
                zl_buf_free(&out);
                rt_fail("MemoryError", "Out of memory while decompressing data");
            }
        }
        size_t avail = out.cap - out.len;
        if (max_length > 0) {
            size_t left = (size_t)(max_length - (int64_t)out.len);
            if (avail > left) avail = left;
        }
        uInt out_chunk = avail > (size_t)ZL_CHUNK ? ZL_CHUNK : (uInt)avail;
        o->zst.next_out = (Bytef *)(out.data + out.len);
        o->zst.avail_out = out_chunk;

        err = inflate(&o->zst, Z_SYNC_FLUSH);
        out.len += (size_t)(out_chunk - o->zst.avail_out);

        if (err == Z_NEED_DICT) {
            int derr = zl_apply_inflate_zdict(&o->zst, o->zdict);
            if (derr == Z_OK) continue;
            err = derr;
        }
        if (err == Z_STREAM_END) {
            o->eof = 1;
            int64_t uncons = (int64_t)o->zst.avail_in + rem;
            if (uncons > 0) {
                const unsigned char *up = (const unsigned char *)o->zst.next_in;
                rt_val nu = zl_bytes_concat(o->unused_data, up, uncons);
                zl_set_val(&o->unused_data, nu);
            }
            zl_set_val(&o->unconsumed_tail, rt_bytes_from(&zl_empty_byte, 0));
            return zl_buf_finish(&out);
        }
        if (err == Z_BUF_ERROR) {
            if (o->zst.avail_out == 0) {
                if (max_length > 0 && (int64_t)out.len >= max_length) break;
                if (step < (size_t)(16 * 1024 * 1024)) step *= 2u;
                continue;
            }
            break;
        }
        if (err == Z_OK) {
            if (max_length > 0 && (int64_t)out.len >= max_length) break;
            if (o->zst.avail_out == 0) {
                if (step < (size_t)(16 * 1024 * 1024)) step *= 2u;
                continue;
            }
            if (o->zst.avail_in > 0 || rem > 0) continue;
            break;
        }
        zl_buf_free(&out);
        if (err == Z_MEM_ERROR) rt_fail("MemoryError", "Out of memory while decompressing data");
        zl_error(&o->zst, err, "while decompressing data");
    }

    int64_t uncons = (int64_t)o->zst.avail_in + rem;
    rt_val ut = uncons > 0
        ? rt_bytes_from((const unsigned char *)o->zst.next_in, uncons)
        : rt_bytes_from(&zl_empty_byte, 0);
    zl_set_val(&o->unconsumed_tail, ut);
    return zl_buf_finish(&out);
}

static rt_val zl_decomp_flush(rt_val *a, int64_t n)
{
    zl_decomp_obj *o = zl_decomp_self(a, n, "flush");
    int64_t length = zl_int_arg(a[1]);
    if (length <= 0) {
        rt_fail("ValueError", "length must be greater than zero");
    }
    if (!o->is_initialised) {
        return rt_bytes_from(&zl_empty_byte, 0);
    }
    if (o->eof) {
        int e = inflateEnd(&o->zst);
        o->is_initialised = 0;
        if (e != Z_OK) {
            char msg[256];
            zl_copy_zmsg(&o->zst, msg, sizeof msg);
            zl_raise_zlib_err(e, msg, "while finishing data decompression");
        }
        return rt_bytes_from(&zl_empty_byte, 0);
    }

    /* Keep old unconsumed_tail rooted while inflating from it */
    rt_val ut_hold = o->unconsumed_tail;
    const unsigned char *in_p = NULL;
    int64_t in_n = 0;
    if (!by_buf(ut_hold, &in_p, &in_n)) {
        in_p = &zl_empty_byte;
        in_n = 0;
    }

    zl_buf out;
    zl_buf_init(&out);
    size_t step = (size_t)length;
    if (step > (size_t)(16 * 1024 * 1024)) step = (size_t)(16 * 1024 * 1024);
    if (!zl_buf_ensure(&out, step)) {
        rt_fail("MemoryError", "Out of memory while decompressing data");
    }

    const unsigned char *cur = in_p;
    int64_t rem = in_n;
    o->zst.next_in = (Bytef *)(uintptr_t)(in_p ? in_p : &zl_empty_byte);
    o->zst.avail_in = 0;

    int err = Z_OK;
    for (;;) {
        if (o->zst.avail_in == 0 && rem > 0) {
            uInt chunk = rem > (int64_t)ZL_CHUNK ? ZL_CHUNK : (uInt)rem;
            o->zst.next_in = (Bytef *)(uintptr_t)cur;
            o->zst.avail_in = chunk;
            cur += chunk;
            rem -= chunk;
        }
        if (out.cap == out.len) {
            if (!zl_buf_ensure(&out, step)) {
                zl_buf_free(&out);
                rt_fail("MemoryError", "Out of memory while decompressing data");
            }
            if (step < (size_t)(16 * 1024 * 1024)) step *= 2u;
        }
        size_t avail = out.cap - out.len;
        uInt out_chunk = avail > (size_t)ZL_CHUNK ? ZL_CHUNK : (uInt)avail;
        o->zst.next_out = (Bytef *)(out.data + out.len);
        o->zst.avail_out = out_chunk;

        err = inflate(&o->zst, rem > 0 ? Z_NO_FLUSH : Z_FINISH);
        out.len += (size_t)(out_chunk - o->zst.avail_out);

        if (err == Z_NEED_DICT) {
            int derr = zl_apply_inflate_zdict(&o->zst, o->zdict);
            if (derr == Z_OK) continue;
            err = derr;
        }
        if (err == Z_OK || (err == Z_BUF_ERROR && o->zst.avail_out == 0)) {
            continue;
        }
        break;
    }

    int64_t uncons = (int64_t)o->zst.avail_in + rem;
    if (err == Z_STREAM_END) {
        o->eof = 1;
        if (uncons > 0) {
            const unsigned char *up = (const unsigned char *)o->zst.next_in;
            rt_val nu = zl_bytes_concat(o->unused_data, up, uncons);
            zl_set_val(&o->unused_data, nu);
        }
        zl_set_val(&o->unconsumed_tail, rt_bytes_from(&zl_empty_byte, 0));
        int e = inflateEnd(&o->zst);
        o->is_initialised = 0;
        if (e != Z_OK) {
            char msg[256];
            zl_copy_zmsg(&o->zst, msg, sizeof msg);
            zl_buf_free(&out);
            zl_raise_zlib_err(e, msg, "while finishing data decompression");
        }
        (void)ut_hold;
        return zl_buf_finish(&out);
    }

    if (err == Z_BUF_ERROR) {
        rt_val ut = uncons > 0
            ? rt_bytes_from((const unsigned char *)o->zst.next_in, uncons)
            : rt_bytes_from(&zl_empty_byte, 0);
        zl_set_val(&o->unconsumed_tail, ut);
        (void)ut_hold;
        return zl_buf_finish(&out);
    }

    zl_buf_free(&out);
    (void)ut_hold;
    if (err == Z_MEM_ERROR) rt_fail("MemoryError", "Out of memory while decompressing data");
    zl_error(&o->zst, err, "while flushing");
}

static rt_val zl_decomp_copy_impl(zl_decomp_obj *o)
{
    if (!o->is_initialised) {
        rt_fail("ValueError", "Inconsistent stream state");
    }
    zl_decomp_obj *c = (zl_decomp_obj *)rt_obj_new(&zl_decomp_class, sizeof(zl_decomp_obj));
    zl_set_val(&c->unused_data, o->unused_data);
    zl_set_val(&c->unconsumed_tail, o->unconsumed_tail);
    zl_set_val(&c->zdict, o->zdict);
    memset(&c->zst, 0, sizeof c->zst);
    c->is_initialised = 0;
    c->eof = o->eof;
    c->wbits = o->wbits;

    int err = inflateCopy(&c->zst, &o->zst);
    if (err != Z_OK) {
        if (err == Z_STREAM_ERROR) rt_fail("ValueError", "Inconsistent stream state");
        if (err == Z_MEM_ERROR) rt_fail("MemoryError", "Can't allocate memory for decompression object");
        zl_error(&o->zst, err, "while copying decompression object");
    }
    c->is_initialised = 1;
    return rt_val_obj(&c->hdr);
}

static rt_val zl_decomp_copy(rt_val *a, int64_t n)
{
    zl_decomp_obj *o = zl_decomp_self(a, n, "copy");
    if (n != 1) rt_fail_fmt("TypeError", "copy() takes no arguments (%lld given)", (long long)(n - 1));
    return zl_decomp_copy_impl(o);
}

static rt_val zl_decomp_dunder_copy(rt_val *a, int64_t n)
{
    zl_decomp_obj *o = zl_decomp_self(a, n, "__copy__");
    if (n != 1) rt_fail_fmt("TypeError", "__copy__() takes no arguments (%lld given)", (long long)(n - 1));
    return zl_decomp_copy_impl(o);
}

static rt_val zl_decomp_dunder_deepcopy(rt_val *a, int64_t n)
{
    zl_decomp_obj *o = zl_decomp_self(a, n, "__deepcopy__");
    if (n != 2) rt_fail_fmt("TypeError", "__deepcopy__() takes exactly one argument (%lld given)", (long long)(n - 1));
    return zl_decomp_copy_impl(o);
}

/* ---------- zlib._ZlibDecompressor (CPython 3.15.3) ---------- */

typedef struct {
    rt_obj hdr;
    /* Exact GC-traced rt_val slots immediately after hdr (RT_CLS_GC_VALS(2)) */
    rt_val unused_data;
    rt_val zdict;
    /* Non-GC C state */
    z_stream zst;
    unsigned char *in_buf;
    size_t in_cap;
    size_t in_off;
    size_t in_len;
    int is_initialised;
    int eof;
    int needs_input;
    int wbits;
} zl_zdecomp_obj;

static rt_class zl_zdecomp_class;

static zl_zdecomp_obj *zl_zdecomp_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) ||
        !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &zl_zdecomp_class)) {
        rt_fail_fmt("TypeError", "descriptor '%s' for 'zlib._ZlibDecompressor' objects doesn't apply to a '%s' object",
                    meth, n > 0 ? tag_name(a[0]) : "NoneType");
    }
    return (zl_zdecomp_obj *)rt_val_obj_ptr(a[0]);
}

static void zl_zdecomp_free_inbuf(zl_zdecomp_obj *o)
{
    if (o->in_buf != NULL) {
        free(o->in_buf);
        o->in_buf = NULL;
    }
    o->in_cap = 0;
    o->in_off = 0;
    o->in_len = 0;
}

static int zl_zdecomp_inbuf_append(zl_zdecomp_obj *o, const unsigned char *p, size_t n)
{
    if (n == 0) return 1;
    size_t rem = o->in_len - o->in_off;
    if (rem == 0) {
        o->in_off = 0;
        o->in_len = 0;
    } else if (o->in_off > 0 && o->in_cap - o->in_len < n) {
        memmove(o->in_buf, o->in_buf + o->in_off, rem);
        o->in_off = 0;
        o->in_len = rem;
    }
    if (n > (size_t)INT64_MAX - o->in_len) return 0;
    size_t need = o->in_len + n;
    if (need > o->in_cap) {
        size_t ncap = o->in_cap ? o->in_cap : (size_t)ZL_DEF_BUF_SIZE;
        while (ncap < need) {
            if (ncap > ((size_t)INT64_MAX / 2u)) {
                ncap = need;
                break;
            }
            ncap *= 2u;
        }
        unsigned char *np = (unsigned char *)realloc(o->in_buf, ncap);
        if (np == NULL) return 0;
        o->in_buf = np;
        o->in_cap = ncap;
    }
    memcpy(o->in_buf + o->in_len, p, n);
    o->in_len += n;
    return 1;
}

static rt_val zl_zdecomp_del(rt_val *a, int64_t n)
{
    zl_zdecomp_obj *o = zl_zdecomp_self(a, n, "__del__");
    if (o->is_initialised) {
        inflateEnd(&o->zst);
        o->is_initialised = 0;
    }
    zl_zdecomp_free_inbuf(o);
    return rt_val_none();
}

static rt_val zl_zdecomp_prop_eof(rt_val *a, int64_t n)
{
    zl_zdecomp_obj *o = zl_zdecomp_self(a, n, "eof");
    return rt_val_bool(o->eof != 0);
}

static rt_val zl_zdecomp_prop_needs_input(rt_val *a, int64_t n)
{
    zl_zdecomp_obj *o = zl_zdecomp_self(a, n, "needs_input");
    return rt_val_bool(o->needs_input != 0);
}

static rt_val zl_zdecomp_prop_unused(rt_val *a, int64_t n)
{
    zl_zdecomp_obj *o = zl_zdecomp_self(a, n, "unused_data");
    return o->unused_data;
}

static rt_val zl_zdecomp_init(rt_val *a, int64_t n)
{
    zl_zdecomp_obj *o = zl_zdecomp_self(a, n, "__init__");
    int wbits = zl_cint_arg(a[1]);
    const unsigned char *zd_p = NULL;
    int64_t zd_n = 0;
    rt_val zd_bytes;
    if (!rt_val_is_dummy(a[2]) && !rt_val_is_none(a[2])) {
        zl_need_zdict_buf(a[2], &zd_p, &zd_n);
        zd_bytes = rt_bytes_from(zd_p ? zd_p : &zl_empty_byte, zd_n);
    } else {
        zd_bytes = rt_bytes_from(&zl_empty_byte, 0);
    }

    if (o->is_initialised) {
        inflateEnd(&o->zst);
        o->is_initialised = 0;
    }
    zl_zdecomp_free_inbuf(o);
    memset(&o->zst, 0, sizeof o->zst);

    zl_set_val(&o->unused_data, rt_bytes_from(&zl_empty_byte, 0));
    zl_set_val(&o->zdict, zd_bytes);
    o->eof = 0;
    o->needs_input = 1;
    o->wbits = wbits;

    int err = inflateInit2(&o->zst, wbits);
    if (err != Z_OK) {
        if (err == Z_STREAM_ERROR) rt_fail("ValueError", "Invalid initialization option");
        if (err == Z_MEM_ERROR) rt_fail("MemoryError", "Can't allocate memory for decompression object");
        zl_error(&o->zst, err, "while creating decompression object");
    }
    o->is_initialised = 1;

    if (wbits < 0 && zd_n > 0) {
        err = zl_apply_inflate_zdict(&o->zst, o->zdict);
        if (err != Z_OK) {
            char msg[256];
            zl_copy_zmsg(&o->zst, msg, sizeof msg);
            inflateEnd(&o->zst);
            o->is_initialised = 0;
            zl_raise_zlib_err(err, msg, "while setting zdict");
        }
    }
    return rt_val_none();
}

static rt_val zl_zdecomp_decompress(rt_val *a, int64_t n)
{
    zl_zdecomp_obj *o = zl_zdecomp_self(a, n, "decompress");
    const unsigned char *in_p = NULL;
    int64_t in_n = 0;
    zl_need_bytes(a[1], &in_p, &in_n);
    int64_t max_length = zl_int_arg(a[2]);

    if (o->eof) {
        rt_fail("EOFError", "End of stream already reached");
    }
    if (!o->is_initialised) {
        rt_fail("ValueError", "Decompressor is not initialized");
    }

    int using_inbuf = (o->in_len > o->in_off);
    const unsigned char *src_p;
    int64_t src_n;
    if (using_inbuf) {
        if (in_n > 0) {
            if (!zl_zdecomp_inbuf_append(o, in_p, (size_t)in_n)) {
                rt_fail("MemoryError", "Out of memory while decompressing data");
            }
        }
        src_p = o->in_buf + o->in_off;
        src_n = (int64_t)(o->in_len - o->in_off);
    } else {
        src_p = in_p ? in_p : &zl_empty_byte;
        src_n = in_n;
    }

    zl_buf out;
    zl_buf_init(&out);
    int limited = (max_length >= 0);
    size_t step = (size_t)ZL_DEF_BUF_SIZE;
    if (max_length > 0 && (size_t)max_length < step) {
        step = (size_t)max_length;
    }
    if (max_length != 0) {
        if (!zl_buf_ensure(&out, step)) {
            rt_fail("MemoryError", "Out of memory while decompressing data");
        }
    }

    const unsigned char *cur = src_p;
    int64_t rem = src_n;
    o->zst.next_in = (Bytef *)(uintptr_t)src_p;
    o->zst.avail_in = 0;

    int prev_needs_input = o->needs_input;
    int err = Z_OK;
    int hit_limit = 0;

    for (;;) {
        if (o->zst.avail_in == 0 && rem > 0) {
            uInt chunk = rem > (int64_t)ZL_CHUNK ? ZL_CHUNK : (uInt)rem;
            o->zst.next_in = (Bytef *)(uintptr_t)cur;
            o->zst.avail_in = chunk;
            cur += chunk;
            rem -= chunk;
        }

        uInt out_chunk;
        if (max_length == 0) {
            o->zst.next_out = (Bytef *)(uintptr_t)&zl_empty_byte;
            out_chunk = 0;
        } else {
            size_t want;
            if (limited) {
                int64_t left = max_length - (int64_t)out.len;
                if (left <= 0) {
                    hit_limit = 1;
                    break;
                }
                want = (size_t)left;
                if (want > step) want = step;
            } else {
                want = step;
            }
            if (out.cap - out.len < want) {
                if (!zl_buf_ensure(&out, want)) {
                    zl_buf_free(&out);
                    rt_fail("MemoryError", "Out of memory while decompressing data");
                }
            }
            size_t avail = out.cap - out.len;
            if (limited) {
                size_t left = (size_t)(max_length - (int64_t)out.len);
                if (avail > left) avail = left;
            }
            out_chunk = avail > (size_t)ZL_CHUNK ? ZL_CHUNK : (uInt)avail;
            o->zst.next_out = (Bytef *)(out.data + out.len);
        }
        o->zst.avail_out = out_chunk;

        err = inflate(&o->zst, Z_NO_FLUSH);
        out.len += (size_t)(out_chunk - o->zst.avail_out);

        if (err == Z_NEED_DICT) {
            int derr = zl_apply_inflate_zdict(&o->zst, o->zdict);
            if (derr == Z_OK) continue;
            err = derr;
        }
        if (err == Z_STREAM_END) {
            o->eof = 1;
            o->needs_input = 0;
            int64_t uncons = (int64_t)o->zst.avail_in + rem;
            if (uncons > 0) {
                const unsigned char *up = (const unsigned char *)o->zst.next_in;
                zl_set_val(&o->unused_data, rt_bytes_from(up, uncons));
            } else {
                zl_set_val(&o->unused_data, rt_bytes_from(&zl_empty_byte, 0));
            }
            zl_zdecomp_free_inbuf(o);
            inflateEnd(&o->zst);
            o->is_initialised = 0;
            return zl_buf_finish(&out);
        }
        if (err == Z_BUF_ERROR) {
            if (max_length == 0) {
                hit_limit = ((int64_t)o->zst.avail_in + rem > 0 || !prev_needs_input);
                break;
            }
            if (o->zst.avail_out == 0) {
                if (limited && (int64_t)out.len >= max_length) {
                    hit_limit = 1;
                    break;
                }
                if (step < (size_t)(16 * 1024 * 1024)) step *= 2u;
                continue;
            }
            break;
        }
        if (err == Z_OK) {
            if (max_length == 0) {
                hit_limit = ((int64_t)o->zst.avail_in + rem > 0 || !prev_needs_input);
                break;
            }
            if (limited && (int64_t)out.len >= max_length) {
                hit_limit = 1;
                break;
            }
            if (o->zst.avail_out == 0) {
                if (step < (size_t)(16 * 1024 * 1024)) step *= 2u;
                continue;
            }
            if (o->zst.avail_in > 0 || rem > 0) continue;
            break;
        }

        /* Error from inflate: update in_buf position before raising */
        {
            int64_t uncons = (int64_t)o->zst.avail_in + rem;
            if (using_inbuf) {
                o->in_off = o->in_len - (size_t)uncons;
                if (o->in_off == o->in_len) { o->in_off = 0; o->in_len = 0; }
            }
        }
        zl_buf_free(&out);
        if (err == Z_MEM_ERROR) rt_fail("MemoryError", "Out of memory while decompressing data");
        zl_error(&o->zst, err, "while decompressing data");
    }

    int64_t uncons = (int64_t)o->zst.avail_in + rem;
    if (using_inbuf) {
        o->in_off = o->in_len - (size_t)uncons;
        if (o->in_off == o->in_len) {
            o->in_off = 0;
            o->in_len = 0;
        }
    } else if (uncons > 0) {
        const unsigned char *up = (const unsigned char *)o->zst.next_in;
        if (!zl_zdecomp_inbuf_append(o, up, (size_t)uncons)) {
            zl_buf_free(&out);
            rt_fail("MemoryError", "Out of memory while buffering compressed data");
        }
    }

    o->needs_input = (hit_limit || uncons > 0) ? 0 : 1;
    return zl_buf_finish(&out);
}

/* ---------- checksums & combine ---------- */

static rt_val zl_crc32(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *p = NULL;
    int64_t len = 0;
    zl_need_bytes(a[0], &p, &len);
    uLong val = (uLong)zl_u32_mask_arg(a[1]);
    if (len == 0) {
        val = crc32(val, &zl_empty_byte, 0);
    } else {
        const unsigned char *cur = p;
        int64_t rem = len;
        while (rem > 0) {
            uInt chunk = rem > (int64_t)ZL_CHUNK ? ZL_CHUNK : (uInt)rem;
            val = crc32(val, (const Bytef *)cur, chunk);
            cur += chunk;
            rem -= chunk;
        }
    }
    return rt_val_int((rt_int)(uint32_t)(val & 0xffffffffu));
}

static rt_val zl_adler32(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *p = NULL;
    int64_t len = 0;
    zl_need_bytes(a[0], &p, &len);
    uLong val = (uLong)zl_u32_mask_arg(a[1]);
    if (len == 0) {
        val = adler32(val, &zl_empty_byte, 0);
    } else {
        const unsigned char *cur = p;
        int64_t rem = len;
        while (rem > 0) {
            uInt chunk = rem > (int64_t)ZL_CHUNK ? ZL_CHUNK : (uInt)rem;
            val = adler32(val, (const Bytef *)cur, chunk);
            cur += chunk;
            rem -= chunk;
        }
    }
    return rt_val_int((rt_int)(uint32_t)(val & 0xffffffffu));
}

static rt_val zl_crc32_combine(rt_val *a, int64_t n)
{
    (void)n;
    uint32_t crc1 = zl_u32_mask_arg(a[0]);
    uint32_t crc2 = zl_u32_mask_arg(a[1]);
    int64_t len2 = zl_int_arg(a[2]);
    if (len2 < 0) {
        rt_fail("ValueError", "len2 must be non-negative");
    }
    z_off_t zlen = (z_off_t)len2;
    if ((int64_t)zlen != len2) {
        rt_fail("OverflowError", "len2 too large for zlib z_off_t");
    }
    uLong res = crc32_combine((uLong)crc1, (uLong)crc2, zlen);
    return rt_val_int((rt_int)(uint32_t)(res & 0xffffffffu));
}

static rt_val zl_adler32_combine(rt_val *a, int64_t n)
{
    (void)n;
    uint32_t adler1 = zl_u32_mask_arg(a[0]);
    uint32_t adler2 = zl_u32_mask_arg(a[1]);
    int64_t len2 = zl_int_arg(a[2]);
    if (len2 < 0) {
        rt_fail("ValueError", "len2 must be non-negative");
    }
    z_off_t zlen = (z_off_t)len2;
    if ((int64_t)zlen != len2) {
        rt_fail("OverflowError", "len2 too large for zlib z_off_t");
    }
    uLong res = adler32_combine((uLong)adler1, (uLong)adler2, zlen);
    return rt_val_int((rt_int)(uint32_t)(res & 0xffffffffu));
}

/* ---------- signatures, methods & class descriptors ---------- */

static const rt_sig zl_sig_pos1 = { .nposonly = 1 };
static const rt_sig zl_sig_pos2 = { .nposonly = 2 };
static const rt_sig zl_sig_pos3 = { .nposonly = 3 };

/* Compress methods */
static const char *const zl_pn_comp_compress[2] = { "self", "data" };
static rt_func zlf_comp_compress = {
    .fn = zl_comp_compress,
    .name = "Compress.compress",
    .nparams = 2,
    .ndefaults = 0,
    .pnames = zl_pn_comp_compress,
    .sig = &zl_sig_pos2,
};

static rt_val zl_def_comp_flush[1] = { RT_VAL_INT_INIT(Z_FINISH) };
static const char *const zl_pn_comp_flush[2] = { "self", "mode" };
static rt_func zlf_comp_flush = {
    .fn = zl_comp_flush,
    .name = "Compress.flush",
    .nparams = 2,
    .ndefaults = 1,
    .defaults = zl_def_comp_flush,
    .pnames = zl_pn_comp_flush,
    .sig = &zl_sig_pos2,
};

SYS_FUNC(zlf_comp_copy, zl_comp_copy, "Compress.copy");
SYS_FUNC(zlf_comp_dunder_copy, zl_comp_dunder_copy, "Compress.__copy__");
SYS_FUNC(zlf_comp_dunder_deepcopy, zl_comp_dunder_deepcopy, "Compress.__deepcopy__");
SYS_FUNC(zlf_comp_del, zl_comp_del, "Compress.__del__");

static rt_slot zl_comp_slots[] = {
    IOS("compress", zlf_comp_compress),
    IOS("flush", zlf_comp_flush),
    IOS("copy", zlf_comp_copy),
    IOS("__copy__", zlf_comp_dunder_copy),
    IOS("__deepcopy__", zlf_comp_dunder_deepcopy),
    IOS("__del__", zlf_comp_del),
};

static rt_class zl_comp_class = {
    .name = "Compress",
    .slots = zl_comp_slots,
    .nslots = (int32_t)(sizeof zl_comp_slots / sizeof zl_comp_slots[0]),
    .size = sizeof(zl_comp_obj),
    .construct = zl_comp_no_construct,
    .ready = RT_CLS_GC_EXACT | RT_CLS_GC_VALS(0),
};

/* Decompress methods & properties */
static rt_val zl_def_decomp_decompress[1] = { RT_VAL_INT_INIT(0) };
static const char *const zl_pn_decomp_decompress[3] = { "self", "data", "max_length" };
static rt_func zlf_decomp_decompress = {
    .fn = zl_decomp_decompress,
    .name = "Decompress.decompress",
    .nparams = 3,
    .ndefaults = 1,
    .defaults = zl_def_decomp_decompress,
    .pnames = zl_pn_decomp_decompress,
    .sig = &zl_sig_pos2,
};

static rt_val zl_def_decomp_flush[1] = { RT_VAL_INT_INIT(ZL_DEF_BUF_SIZE) };
static const char *const zl_pn_decomp_flush[2] = { "self", "length" };
static rt_func zlf_decomp_flush = {
    .fn = zl_decomp_flush,
    .name = "Decompress.flush",
    .nparams = 2,
    .ndefaults = 1,
    .defaults = zl_def_decomp_flush,
    .pnames = zl_pn_decomp_flush,
    .sig = &zl_sig_pos2,
};

SYS_FUNC(zlf_decomp_copy, zl_decomp_copy, "Decompress.copy");
SYS_FUNC(zlf_decomp_dunder_copy, zl_decomp_dunder_copy, "Decompress.__copy__");
SYS_FUNC(zlf_decomp_dunder_deepcopy, zl_decomp_dunder_deepcopy, "Decompress.__deepcopy__");
SYS_FUNC(zlf_decomp_del, zl_decomp_del, "Decompress.__del__");
SYS_FUNC(zlf_decomp_prop_eof, zl_decomp_prop_eof, "Decompress.eof");
SYS_FUNC(zlf_decomp_prop_unused, zl_decomp_prop_unused, "Decompress.unused_data");
SYS_FUNC(zlf_decomp_prop_unconsumed, zl_decomp_prop_unconsumed, "Decompress.unconsumed_tail");

static rt_slot zl_decomp_slots[] = {
    IOS("decompress", zlf_decomp_decompress),
    IOS("flush", zlf_decomp_flush),
    IOS("copy", zlf_decomp_copy),
    IOS("__copy__", zlf_decomp_dunder_copy),
    IOS("__deepcopy__", zlf_decomp_dunder_deepcopy),
    IOS("__del__", zlf_decomp_del),
};

static rt_class zl_decomp_class = {
    .name = "Decompress",
    .slots = zl_decomp_slots,
    .nslots = (int32_t)(sizeof zl_decomp_slots / sizeof zl_decomp_slots[0]),
    .size = sizeof(zl_decomp_obj),
    .construct = zl_decomp_no_construct,
    .ready = RT_CLS_GC_EXACT | RT_CLS_GC_VALS(3),
};

/* _ZlibDecompressor methods & properties */
static rt_val zl_def_zdecomp_init[2] = { RT_VAL_INT_INIT(MAX_WBITS), RT_VAL_DUMMY_INIT };
static const char *const zl_pn_zdecomp_init[3] = { "self", "wbits", "zdict" };
static rt_func zlf_zdecomp_init = {
    .fn = zl_zdecomp_init,
    .name = "_ZlibDecompressor.__init__",
    .nparams = 3,
    .ndefaults = 2,
    .defaults = zl_def_zdecomp_init,
    .pnames = zl_pn_zdecomp_init,
};

static rt_val zl_def_zdecomp_decompress[1] = { RT_VAL_INT_INIT(-1) };
static const char *const zl_pn_zdecomp_decompress[3] = { "self", "data", "max_length" };
static rt_func zlf_zdecomp_decompress = {
    .fn = zl_zdecomp_decompress,
    .name = "_ZlibDecompressor.decompress",
    .nparams = 3,
    .ndefaults = 1,
    .defaults = zl_def_zdecomp_decompress,
    .pnames = zl_pn_zdecomp_decompress,
};

SYS_FUNC(zlf_zdecomp_del, zl_zdecomp_del, "_ZlibDecompressor.__del__");
SYS_FUNC(zlf_zdecomp_prop_eof, zl_zdecomp_prop_eof, "_ZlibDecompressor.eof");
SYS_FUNC(zlf_zdecomp_prop_needs_input, zl_zdecomp_prop_needs_input, "_ZlibDecompressor.needs_input");
SYS_FUNC(zlf_zdecomp_prop_unused, zl_zdecomp_prop_unused, "_ZlibDecompressor.unused_data");

static rt_slot zl_zdecomp_slots[] = {
    IOS("__init__", zlf_zdecomp_init),
    IOS("decompress", zlf_zdecomp_decompress),
    IOS("__del__", zlf_zdecomp_del),
};

static rt_class zl_zdecomp_class = {
    .name = "_ZlibDecompressor",
    .slots = zl_zdecomp_slots,
    .nslots = (int32_t)(sizeof zl_zdecomp_slots / sizeof zl_zdecomp_slots[0]),
    .size = sizeof(zl_zdecomp_obj),
    .ready = RT_CLS_GC_EXACT | RT_CLS_GC_VALS(2),
};

static void zl_init_classes(void)
{
    if (zl_classes_ready) return;
    zl_classes_ready = 1;
    rt_cls_enable();
    rt_class_init(&zl_error_class);
    rt_class_init(&zl_comp_class);
    rt_class_init(&zl_decomp_class);
    rt_class_init(&zl_zdecomp_class);

    ntab_put((ntab **)&zl_error_class.extra, rt_name_c("__module__"), sys_cstr("zlib"));
    ntab_put((ntab **)&zl_comp_class.extra, rt_name_c("__module__"), sys_cstr("zlib"));
    ntab_put((ntab **)&zl_decomp_class.extra, rt_name_c("__module__"), sys_cstr("zlib"));
    ntab_put((ntab **)&zl_zdecomp_class.extra, rt_name_c("__module__"), sys_cstr("zlib"));

    io_set_prop(&zl_decomp_class, "eof", &zlf_decomp_prop_eof);
    io_set_prop(&zl_decomp_class, "unused_data", &zlf_decomp_prop_unused);
    io_set_prop(&zl_decomp_class, "unconsumed_tail", &zlf_decomp_prop_unconsumed);

    io_set_prop(&zl_zdecomp_class, "eof", &zlf_zdecomp_prop_eof);
    io_set_prop(&zl_zdecomp_class, "needs_input", &zlf_zdecomp_prop_needs_input);
    io_set_prop(&zl_zdecomp_class, "unused_data", &zlf_zdecomp_prop_unused);
}

/* Module-level function descriptors */
static rt_val zl_def_compress[2] = { RT_VAL_INT_INIT(Z_DEFAULT_COMPRESSION), RT_VAL_INT_INIT(MAX_WBITS) };
static const char *const zl_pn_compress[3] = { "data", "level", "wbits" };
static rt_func zlf_compress = {
    .fn = zl_compress,
    .name = "compress",
    .nparams = 3,
    .ndefaults = 2,
    .defaults = zl_def_compress,
    .pnames = zl_pn_compress,
    .sig = &zl_sig_pos1,
};

static rt_val zl_def_decompress[2] = { RT_VAL_INT_INIT(MAX_WBITS), RT_VAL_INT_INIT(ZL_DEF_BUF_SIZE) };
static const char *const zl_pn_decompress[3] = { "data", "wbits", "bufsize" };
static rt_func zlf_decompress = {
    .fn = zl_decompress,
    .name = "decompress",
    .nparams = 3,
    .ndefaults = 2,
    .defaults = zl_def_decompress,
    .pnames = zl_pn_decompress,
    .sig = &zl_sig_pos1,
};

static rt_val zl_def_compressobj[6] = {
    RT_VAL_INT_INIT(Z_DEFAULT_COMPRESSION),
    RT_VAL_INT_INIT(Z_DEFLATED),
    RT_VAL_INT_INIT(MAX_WBITS),
    RT_VAL_INT_INIT(ZL_DEF_MEM_LEVEL),
    RT_VAL_INT_INIT(Z_DEFAULT_STRATEGY),
    RT_VAL_DUMMY_INIT,
};
static const char *const zl_pn_compressobj[6] = { "level", "method", "wbits", "memLevel", "strategy", "zdict" };
static rt_func zlf_compressobj = {
    .fn = zl_compressobj,
    .name = "compressobj",
    .nparams = 6,
    .ndefaults = 6,
    .defaults = zl_def_compressobj,
    .pnames = zl_pn_compressobj,
};

static rt_val zl_def_decompressobj[2] = { RT_VAL_INT_INIT(MAX_WBITS), RT_VAL_DUMMY_INIT };
static const char *const zl_pn_decompressobj[2] = { "wbits", "zdict" };
static rt_func zlf_decompressobj = {
    .fn = zl_decompressobj,
    .name = "decompressobj",
    .nparams = 2,
    .ndefaults = 2,
    .defaults = zl_def_decompressobj,
    .pnames = zl_pn_decompressobj,
};

static rt_val zl_def_crc32[1] = { RT_VAL_INT_INIT(0) };
static const char *const zl_pn_crc32[2] = { "data", "value" };
static rt_func zlf_crc32 = {
    .fn = zl_crc32,
    .name = "crc32",
    .nparams = 2,
    .ndefaults = 1,
    .defaults = zl_def_crc32,
    .pnames = zl_pn_crc32,
    .sig = &zl_sig_pos2,
};

static rt_val zl_def_adler32[1] = { RT_VAL_INT_INIT(1) };
static const char *const zl_pn_adler32[2] = { "data", "value" };
static rt_func zlf_adler32 = {
    .fn = zl_adler32,
    .name = "adler32",
    .nparams = 2,
    .ndefaults = 1,
    .defaults = zl_def_adler32,
    .pnames = zl_pn_adler32,
    .sig = &zl_sig_pos2,
};

static const char *const zl_pn_crc32_combine[3] = { "crc1", "crc2", "len2" };
static rt_func zlf_crc32_combine = {
    .fn = zl_crc32_combine,
    .name = "crc32_combine",
    .nparams = 3,
    .ndefaults = 0,
    .pnames = zl_pn_crc32_combine,
    .sig = &zl_sig_pos3,
};

static const char *const zl_pn_adler32_combine[3] = { "adler1", "adler2", "len2" };
static rt_func zlf_adler32_combine = {
    .fn = zl_adler32_combine,
    .name = "adler32_combine",
    .nparams = 3,
    .ndefaults = 0,
    .pnames = zl_pn_adler32_combine,
    .sig = &zl_sig_pos3,
};

/* ---------- module registration ---------- */

static void nm_build_zlib(rt_obj *m)
{
    zl_init_classes();

    nm_set(m, "error", rt_val_class(&zl_error_class));
    nm_set(m, "_ZlibDecompressor", rt_val_class(&zl_zdecomp_class));

    nm_set(m, "compress", sys_func_val(&zlf_compress));
    nm_set(m, "decompress", sys_func_val(&zlf_decompress));
    nm_set(m, "compressobj", sys_func_val(&zlf_compressobj));
    nm_set(m, "decompressobj", sys_func_val(&zlf_decompressobj));
    nm_set(m, "crc32", sys_func_val(&zlf_crc32));
    nm_set(m, "adler32", sys_func_val(&zlf_adler32));
    nm_set(m, "crc32_combine", sys_func_val(&zlf_crc32_combine));
    nm_set(m, "adler32_combine", sys_func_val(&zlf_adler32_combine));

    nm_set(m, "MAX_WBITS", rt_val_int((rt_int)MAX_WBITS));
    nm_set(m, "DEFLATED", rt_val_int((rt_int)Z_DEFLATED));
    nm_set(m, "DEF_MEM_LEVEL", rt_val_int((rt_int)ZL_DEF_MEM_LEVEL));
    nm_set(m, "DEF_BUF_SIZE", rt_val_int((rt_int)ZL_DEF_BUF_SIZE));

    nm_set(m, "Z_NO_COMPRESSION", rt_val_int((rt_int)Z_NO_COMPRESSION));
    nm_set(m, "Z_BEST_SPEED", rt_val_int((rt_int)Z_BEST_SPEED));
    nm_set(m, "Z_BEST_COMPRESSION", rt_val_int((rt_int)Z_BEST_COMPRESSION));
    nm_set(m, "Z_DEFAULT_COMPRESSION", rt_val_int((rt_int)Z_DEFAULT_COMPRESSION));

    nm_set(m, "Z_FILTERED", rt_val_int((rt_int)Z_FILTERED));
    nm_set(m, "Z_HUFFMAN_ONLY", rt_val_int((rt_int)Z_HUFFMAN_ONLY));
#ifdef Z_RLE
    nm_set(m, "Z_RLE", rt_val_int((rt_int)Z_RLE));
#endif
#ifdef Z_FIXED
    nm_set(m, "Z_FIXED", rt_val_int((rt_int)Z_FIXED));
#endif
    nm_set(m, "Z_DEFAULT_STRATEGY", rt_val_int((rt_int)Z_DEFAULT_STRATEGY));

    nm_set(m, "Z_NO_FLUSH", rt_val_int((rt_int)Z_NO_FLUSH));
    nm_set(m, "Z_PARTIAL_FLUSH", rt_val_int((rt_int)Z_PARTIAL_FLUSH));
    nm_set(m, "Z_SYNC_FLUSH", rt_val_int((rt_int)Z_SYNC_FLUSH));
    nm_set(m, "Z_FULL_FLUSH", rt_val_int((rt_int)Z_FULL_FLUSH));
    nm_set(m, "Z_FINISH", rt_val_int((rt_int)Z_FINISH));
#ifdef Z_BLOCK
    nm_set(m, "Z_BLOCK", rt_val_int((rt_int)Z_BLOCK));
#endif
#ifdef Z_TREES
    nm_set(m, "Z_TREES", rt_val_int((rt_int)Z_TREES));
#endif

    nm_set(m, "ZLIB_VERSION", sys_cstr(ZLIB_VERSION));
    nm_set(m, "ZLIB_RUNTIME_VERSION", sys_cstr(zlibVersion()));
    nm_set(m, "__doc__", sys_cstr(
        "The functions in this module allow compression and decompression using the\n"
        "zlib library, which is based on GNU zip.\n\n"
        "adler32(string[, start]) -- Compute an Adler-32 checksum.\n"
        "adler32_combine(adler1, adler2, len2, /) -- Combine two Adler-32 checksums.\n"
        "compress(data[, level]) -- Compress data, with compression level 0-9 or -1.\n"
        "compressobj([level[, ...]]) -- Return a compressor object.\n"
        "crc32(string[, start]) -- Compute a CRC-32 checksum.\n"
        "crc32_combine(crc1, crc2, len2, /) -- Combine two CRC-32 checksums.\n"
        "decompress(string,[wbits],[bufsize]) -- Decompresses a compressed string.\n"
        "decompressobj([wbits[, zdict]]) -- Return a decompressor object.\n\n"
        "'wbits' is window buffer size and container format.\n"
        "Compressor objects support compress() and flush() methods; decompressor\n"
        "objects support decompress() and flush()."));
}

void rt_reg_mod_zlib(void)
{
    rt_native_register("zlib", nm_build_zlib);
}
