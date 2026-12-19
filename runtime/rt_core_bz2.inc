/* canopy runtime: native core `_bz2` (CPython 3.15.3 Modules/_bz2module.c).
 * Included by rt_core_bz2.c (and rt.c amalgamation when CANOPY_WITH_BZ2 is defined).
 * Decoupled via rt_reg_mod__bz2() so programs that never import _bz2 / bz2 link zero bytes
 * of this unit. Plain ISO C11 + libbz2. */

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define BZ2_BUF_INIT 8192u

/* ---------- error & argument helpers ---------- */

static _Noreturn void bz2_raise_error(int bzerror)
{
    switch (bzerror) {
#ifdef BZ_CONFIG_ERROR
    case BZ_CONFIG_ERROR:
        rt_fail("SystemError", "the bz2 library was not compiled correctly");
#endif
    case BZ_PARAM_ERROR:
        rt_fail("ValueError", "Internal error - invalid parameters passed to libbzip2");
    case BZ_MEM_ERROR:
        rt_fail("MemoryError", "");
    case BZ_DATA_ERROR:
    case BZ_DATA_ERROR_MAGIC:
        rt_fail("OSError", "Invalid data stream");
    case BZ_IO_ERROR:
        rt_fail("OSError", "Unknown I/O error");
    case BZ_UNEXPECTED_EOF:
        rt_fail("EOFError", "Compressed file ended before the logical end-of-stream was detected");
    case BZ_SEQUENCE_ERROR:
        rt_fail("RuntimeError", "Internal error - Invalid sequence of commands sent to libbzip2");
    default:
        rt_fail_fmt("OSError", "Unrecognized error from libbzip2: %d", bzerror);
    }
}

static void bz2_need_bytes(rt_val v, const unsigned char **p_out, int64_t *n_out)
{
    if (RT_BYTESLIKE_P(v)) {
        if (by_strided(v)) by_not_contiguous();
        const rt_bytes *b = rt_val_bytes_ptr(v);
        int isz = (rt_val_is_memview(v) && b->itemsize) ? b->itemsize : 1;
        *p_out = b->p;
        *n_out = b->len * isz;
        return;
    }
    if (rt_ctypes_get_buf) {
        unsigned char *cp = NULL;
        int64_t clen = 0;
        int cro = 0;
        if (rt_ctypes_get_buf(v, &cp, &clen, &cro)) {
            *p_out = cp;
            *n_out = clen;
            return;
        }
    }
    rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(v));
}

static int bz2_cint_arg(rt_val v)
{
    if (rt_val_is_obj(v) && rt_cls_ops) rt_cls_ops->pl_unwrap_tag(&v, RT_T_INT);
    {
        rt_int iv;
        if (rt_big_to_i64(v, &iv)) {
            if (iv < (rt_int)INT_MIN || iv > (rt_int)INT_MAX) {
                rt_fail("OverflowError", "Python int too large to convert to C int");
            }
            return (int)iv;
        }
    }
    if (rt_val_is_big(v)) {
        rt_fail("OverflowError", "Python int too large to convert to C int");
    }
    if (rt_val_is_obj(v)) {
        rt_val idx;
        if (rt_obj_special(v, "__index__", NULL, 0, &idx)) {
            rt_int iv;
            if (rt_big_to_i64(idx, &iv)) {
                if (iv < (rt_int)INT_MIN || iv > (rt_int)INT_MAX) {
                    rt_fail("OverflowError", "Python int too large to convert to C int");
                }
                return (int)iv;
            }
            if (rt_val_is_big(idx)) {
                rt_fail("OverflowError", "Python int too large to convert to C int");
            }
            rt_fail_fmt("TypeError", "__index__ returned non-int (type %s)", tag_name(idx));
        }
    }
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
}

static int64_t bz2_ssize_arg(rt_val v)
{
    if (rt_val_is_obj(v) && rt_cls_ops) rt_cls_ops->pl_unwrap_tag(&v, RT_T_INT);
    {
        rt_int iv;
        if (rt_big_to_i64(v, &iv)) return (int64_t)iv;
    }
    if (rt_val_is_big(v)) {
        rt_fail("OverflowError", "Python int too large to convert to C ssize_t");
    }
    if (rt_val_is_obj(v)) {
        rt_val idx;
        if (rt_obj_special(v, "__index__", NULL, 0, &idx)) {
            rt_int iv;
            if (rt_big_to_i64(idx, &iv)) return (int64_t)iv;
            if (rt_val_is_big(idx)) {
                rt_fail("OverflowError", "Python int too large to convert to C ssize_t");
            }
            rt_fail_fmt("TypeError", "__index__ returned non-int (type %s)", tag_name(idx));
        }
    }
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
}

/* ---------- forward class declarations ---------- */

static rt_class bz2_comp_class;
static rt_class bz2_decomp_class;
static int bz2_classes_ready = 0;

/* ---------- BZ2Compressor ---------- */

typedef struct {
    rt_obj hdr;
    bz_stream bzs;
    int inited;
    int bzs_active;
    int flushed;
} bz2_comp_obj;

static bz2_comp_obj *bz2_comp_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) ||
        !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &bz2_comp_class)) {
        rt_fail_fmt("TypeError", "descriptor '%s' requires a '_bz2.BZ2Compressor' object", meth);
    }
    return (bz2_comp_obj *)rt_val_obj_ptr(a[0]);
}

static void bz2_comp_init_stream(bz2_comp_obj *c, int compresslevel)
{
    if (compresslevel < 1 || compresslevel > 9) {
        rt_fail("ValueError", "compresslevel must be between 1 and 9");
    }
    if (c->bzs_active) {
        BZ2_bzCompressEnd(&c->bzs);
        c->bzs_active = 0;
    }
    memset(&c->bzs, 0, sizeof c->bzs);
    int bzerror = BZ2_bzCompressInit(&c->bzs, compresslevel, 0, 0);
    if (bzerror != BZ_OK) bz2_raise_error(bzerror);
    c->inited = 1;
    c->bzs_active = 1;
    c->flushed = 0;
}

static void bz2_comp_ensure_init(bz2_comp_obj *c)
{
    if (!c->inited && !c->flushed) {
        bz2_comp_init_stream(c, 9);
    }
}

static rt_val bz2_comp_init(rt_val *a, int64_t n)
{
    bz2_comp_obj *c = bz2_comp_self(a, n, "__init__");
    if (n > 2) {
        rt_fail_fmt("TypeError", "BZ2Compressor expected at most 1 argument, got %lld",
                    (long long)(n - 1));
    }
    int compresslevel = (n == 2) ? bz2_cint_arg(a[1]) : 9;
    bz2_comp_init_stream(c, compresslevel);
    return rt_val_none();
}

static rt_val bz2_comp_run(bz2_comp_obj *c, const unsigned char *data, int64_t len, int action)
{
    if (action == BZ_RUN && len == 0) {
        return rt_bytes_from("", 0);
    }
    size_t remaining = (size_t)len;
    const unsigned char *in_ptr = data;
    c->bzs.next_in = len > 0 ? (char *)(uintptr_t)in_ptr : (char *)(uintptr_t)"";
    c->bzs.avail_in = 0;

    size_t out_cap = BZ2_BUF_INIT;
    size_t out_len = 0;
    unsigned char *out = (unsigned char *)malloc(out_cap);
    if (!out) rt_fail("MemoryError", "");

    for (;;) {
        if (c->bzs.avail_in == 0 && remaining > 0) {
            unsigned int chunk = remaining > (size_t)UINT_MAX ? UINT_MAX : (unsigned int)remaining;
            c->bzs.next_in = (char *)(uintptr_t)in_ptr;
            c->bzs.avail_in = chunk;
            in_ptr += chunk;
            remaining -= chunk;
        }
        if (out_len == out_cap) {
            if (out_cap > SIZE_MAX / 2) {
                free(out);
                rt_fail("MemoryError", "");
            }
            size_t new_cap = out_cap * 2;
            unsigned char *nb = (unsigned char *)realloc(out, new_cap);
            if (!nb) {
                free(out);
                rt_fail("MemoryError", "");
            }
            out = nb;
            out_cap = new_cap;
        }
        size_t space = out_cap - out_len;
        unsigned int avail = space > (size_t)UINT_MAX ? UINT_MAX : (unsigned int)space;
        c->bzs.next_out = (char *)(out + out_len);
        c->bzs.avail_out = avail;

        int bzerror = BZ2_bzCompress(&c->bzs, action);
        out_len += (size_t)(avail - c->bzs.avail_out);

        if (bzerror == BZ_PARAM_ERROR && action == BZ_RUN &&
            c->bzs.avail_in == 0 && remaining == 0 && out_len > 0) {
            break;
        }
        if (bzerror != BZ_RUN_OK && bzerror != BZ_FLUSH_OK &&
            bzerror != BZ_FINISH_OK && bzerror != BZ_STREAM_END) {
            free(out);
            bz2_raise_error(bzerror);
        }

        if (action == BZ_RUN) {
            if (c->bzs.avail_in == 0 && remaining == 0 && c->bzs.avail_out > 0) break;
        } else {
            if (bzerror == BZ_STREAM_END) break;
        }
    }

    if (out_len > (size_t)INT64_MAX) {
        free(out);
        rt_fail("MemoryError", "");
    }
    rt_val res = out_len > 0 ? rt_bytes_from(out, (int64_t)out_len) : rt_bytes_from("", 0);
    free(out);
    return res;
}

static rt_val bz2_comp_compress(rt_val *a, int64_t n)
{
    bz2_comp_obj *c = bz2_comp_self(a, n, "compress");
    if (n != 2) {
        rt_fail_fmt("TypeError", "BZ2Compressor.compress() takes exactly one argument (%lld given)",
                    (long long)(n - 1));
    }
    const unsigned char *data = NULL;
    int64_t len = 0;
    bz2_need_bytes(a[1], &data, &len);
    if (c->flushed) rt_fail("ValueError", "Compressor has been flushed");
    bz2_comp_ensure_init(c);
    return bz2_comp_run(c, data, len, BZ_RUN);
}

static rt_val bz2_comp_flush(rt_val *a, int64_t n)
{
    bz2_comp_obj *c = bz2_comp_self(a, n, "flush");
    if (n != 1) {
        rt_fail_fmt("TypeError", "BZ2Compressor.flush() takes no arguments (%lld given)",
                    (long long)(n - 1));
    }
    if (c->flushed) rt_fail("ValueError", "Repeated call to flush()");
    bz2_comp_ensure_init(c);
    c->flushed = 1;
    rt_val res = bz2_comp_run(c, (const unsigned char *)"", 0, BZ_FINISH);
    if (c->bzs_active) {
        BZ2_bzCompressEnd(&c->bzs);
        c->bzs_active = 0;
    }
    return res;
}

static rt_val bz2_comp_del(rt_val *a, int64_t n)
{
    bz2_comp_obj *c = bz2_comp_self(a, n, "__del__");
    if (c->bzs_active) {
        BZ2_bzCompressEnd(&c->bzs);
        c->bzs_active = 0;
    }
    return rt_val_none();
}

/* ---------- BZ2Decompressor ---------- */

typedef struct {
    rt_obj hdr;
    rt_val unused_data;
    bz_stream bzs;
    char *input_buffer;
    size_t input_buffer_size;
    size_t bzs_avail_in_real;
    int inited;
    int bzs_active;
    int eof;
    int needs_input;
    int unusable;
} bz2_decomp_obj;

static bz2_decomp_obj *bz2_decomp_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) ||
        !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &bz2_decomp_class)) {
        rt_fail_fmt("TypeError", "descriptor '%s' requires a '_bz2.BZ2Decompressor' object", meth);
    }
    return (bz2_decomp_obj *)rt_val_obj_ptr(a[0]);
}

static void bz2_decomp_init_state(bz2_decomp_obj *d)
{
    if (d->bzs_active) {
        BZ2_bzDecompressEnd(&d->bzs);
        d->bzs_active = 0;
    }
    if (d->input_buffer) {
        free(d->input_buffer);
        d->input_buffer = NULL;
        d->input_buffer_size = 0;
    }
    memset(&d->bzs, 0, sizeof d->bzs);
    int bzerror = BZ2_bzDecompressInit(&d->bzs, 0, 0);
    if (bzerror != BZ_OK) bz2_raise_error(bzerror);
    d->inited = 1;
    d->bzs_active = 1;
    d->eof = 0;
    d->needs_input = 1;
    d->unusable = 0;
    d->bzs_avail_in_real = 0;
    rt_val empty = rt_bytes_from("", 0);
    d->unused_data = empty;
    rt_gc_wb_val(&d->unused_data, empty);
}

static void bz2_decomp_ensure_init(bz2_decomp_obj *d)
{
    if (!d->inited) {
        bz2_decomp_init_state(d);
    }
}

static rt_val bz2_decomp_init(rt_val *a, int64_t n)
{
    bz2_decomp_obj *d = bz2_decomp_self(a, n, "__init__");
    if (n != 1) {
        rt_fail("TypeError", "BZ2Decompressor() takes no positional arguments");
    }
    bz2_decomp_init_state(d);
    return rt_val_none();
}

static rt_val bz2_decomp_decompress(rt_val *a, int64_t n)
{
    /* rt_sig: (self, /, data, max_length=-1) */
    bz2_decomp_obj *d = bz2_decomp_self(a, n, "decompress");
    const unsigned char *in_data = NULL;
    int64_t in_len = 0;
    bz2_need_bytes(a[1], &in_data, &in_len);
    int64_t max_length = bz2_ssize_arg(a[2]);

    bz2_decomp_ensure_init(d);

    if (d->eof) rt_fail("EOFError", "End of stream already reached");
    if (d->unusable) rt_fail("ValueError", "Decompressor is unusable after a previous error");

    int use_input_buffer = 0;
    if (d->bzs_avail_in_real == 0) {
        d->bzs.next_in = in_len > 0 ? (char *)(uintptr_t)in_data : (char *)(uintptr_t)"";
        d->bzs_avail_in_real = (size_t)in_len;
        d->bzs.avail_in = 0;
    } else {
        use_input_buffer = 1;
        if (in_len > 0) {
            size_t avail_now = d->bzs_avail_in_real;
            size_t add_len = (size_t)in_len;
            if (add_len > SIZE_MAX - avail_now) rt_fail("MemoryError", "");
            size_t total_in = avail_now + add_len;
            size_t used_now = (size_t)(d->bzs.next_in - d->input_buffer);
            if (d->input_buffer_size - used_now < total_in) {
                if (used_now > 0) {
                    memmove(d->input_buffer, d->bzs.next_in, avail_now);
                    d->bzs.next_in = d->input_buffer;
                    used_now = 0;
                }
                if (d->input_buffer_size < total_in) {
                    size_t new_cap = d->input_buffer_size ? d->input_buffer_size : BZ2_BUF_INIT;
                    while (new_cap < total_in) {
                        if (new_cap > SIZE_MAX / 2) {
                            new_cap = total_in;
                            break;
                        }
                        new_cap *= 2;
                    }
                    char *nb = (char *)realloc(d->input_buffer, new_cap);
                    if (!nb) rt_fail("MemoryError", "");
                    d->input_buffer = nb;
                    d->input_buffer_size = new_cap;
                    d->bzs.next_in = d->input_buffer;
                }
            }
            memcpy(d->bzs.next_in + avail_now, in_data, add_len);
            d->bzs_avail_in_real = total_in;
        }
    }

    size_t extra_in = d->bzs_avail_in_real;
    d->bzs.avail_in = 0;

    unsigned char *out = NULL;
    size_t out_cap = 0;
    size_t out_len = 0;
    char dummy_out = 0;

    if (max_length != 0) {
        size_t init_cap = BZ2_BUF_INIT;
        if (max_length > 0 && (size_t)max_length < init_cap) {
            init_cap = (size_t)max_length;
        }
        out = (unsigned char *)malloc(init_cap);
        if (!out) {
            if (!use_input_buffer) {
                d->bzs.next_in = NULL;
                d->bzs.avail_in = 0;
                d->bzs_avail_in_real = 0;
            }
            rt_fail("MemoryError", "");
        }
        out_cap = init_cap;
    }

    for (;;) {
        if (d->bzs.avail_in == 0 && extra_in > 0) {
            unsigned int chunk = extra_in > (size_t)UINT_MAX ? UINT_MAX : (unsigned int)extra_in;
            d->bzs.avail_in = chunk;
            extra_in -= chunk;
        }

        unsigned int avail_out_before = 0;
        if (max_length == 0) {
            d->bzs.next_out = &dummy_out;
            d->bzs.avail_out = 0;
            avail_out_before = 0;
        } else {
            if (out_len == out_cap) {
                size_t new_cap = (out_cap > SIZE_MAX / 2) ? SIZE_MAX : (out_cap * 2);
                if (max_length > 0 && new_cap > (size_t)max_length) {
                    new_cap = (size_t)max_length;
                }
                if (new_cap <= out_cap) {
                    free(out);
                    if (!use_input_buffer) {
                        d->bzs.next_in = NULL;
                        d->bzs.avail_in = 0;
                        d->bzs_avail_in_real = 0;
                    }
                    rt_fail("MemoryError", "");
                }
                unsigned char *nb = (unsigned char *)realloc(out, new_cap);
                if (!nb) {
                    free(out);
                    if (!use_input_buffer) {
                        d->bzs.next_in = NULL;
                        d->bzs.avail_in = 0;
                        d->bzs_avail_in_real = 0;
                    }
                    rt_fail("MemoryError", "");
                }
                out = nb;
                out_cap = new_cap;
            }
            size_t space = out_cap - out_len;
            avail_out_before = space > (size_t)UINT_MAX ? UINT_MAX : (unsigned int)space;
            d->bzs.next_out = (char *)(out + out_len);
            d->bzs.avail_out = avail_out_before;
        }

        int bzerror = BZ2_bzDecompress(&d->bzs);
        out_len += (size_t)(avail_out_before - d->bzs.avail_out);

        if (bzerror == BZ_STREAM_END) {
            d->eof = 1;
            break;
        }
        if (bzerror != BZ_OK) {
            free(out);
            d->unusable = 1;
            d->needs_input = 0;
            d->bzs.next_in = NULL;
            d->bzs.avail_in = 0;
            d->bzs_avail_in_real = 0;
            if (d->bzs_active) {
                BZ2_bzDecompressEnd(&d->bzs);
                d->bzs_active = 0;
            }
            if (d->input_buffer) {
                free(d->input_buffer);
                d->input_buffer = NULL;
                d->input_buffer_size = 0;
            }
            bz2_raise_error(bzerror);
        }

        if (max_length == 0) {
            if (d->bzs.avail_in > 0 || extra_in == 0) break;
        } else if (max_length > 0 && out_len == (size_t)max_length) {
            break;
        } else if (d->bzs.avail_in == 0 && extra_in == 0 && d->bzs.avail_out > 0) {
            break;
        }
    }

    d->bzs_avail_in_real = (size_t)d->bzs.avail_in + extra_in;
    d->bzs.avail_in = 0;

    if (out_len > (size_t)INT64_MAX) {
        free(out);
        if (!use_input_buffer) {
            d->bzs.next_in = NULL;
            d->bzs_avail_in_real = 0;
        }
        rt_fail("MemoryError", "");
    }
    rt_val res = out_len > 0 ? rt_bytes_from(out, (int64_t)out_len) : rt_bytes_from("", 0);
    free(out);

    if (d->eof) {
        d->needs_input = 0;
        if (d->bzs_avail_in_real > 0) {
            if (d->bzs_avail_in_real > (size_t)INT64_MAX) {
                d->bzs_avail_in_real = 0;
                d->bzs.next_in = NULL;
                rt_fail("MemoryError", "");
            }
            rt_val ud = rt_bytes_from(d->bzs.next_in, (int64_t)d->bzs_avail_in_real);
            d->unused_data = ud;
            rt_gc_wb_val(&d->unused_data, ud);
            d->bzs_avail_in_real = 0;
            d->bzs.next_in = NULL;
        }
        if (d->bzs_active) {
            BZ2_bzDecompressEnd(&d->bzs);
            d->bzs_active = 0;
        }
        if (d->input_buffer) {
            free(d->input_buffer);
            d->input_buffer = NULL;
            d->input_buffer_size = 0;
        }
    } else if (d->bzs_avail_in_real == 0) {
        d->needs_input = 1;
        d->bzs.next_in = d->input_buffer;
    } else {
        d->needs_input = 0;
        if (!use_input_buffer) {
            if (d->input_buffer_size < d->bzs_avail_in_real) {
                char *nb = (char *)realloc(d->input_buffer, d->bzs_avail_in_real);
                if (!nb) {
                    d->bzs_avail_in_real = 0;
                    d->bzs.next_in = NULL;
                    rt_fail("MemoryError", "");
                }
                d->input_buffer = nb;
                d->input_buffer_size = d->bzs_avail_in_real;
            }
            memcpy(d->input_buffer, d->bzs.next_in, d->bzs_avail_in_real);
            d->bzs.next_in = d->input_buffer;
        }
    }

    return res;
}

static rt_val bz2_decomp_eof(rt_val *a, int64_t n)
{
    bz2_decomp_obj *d = bz2_decomp_self(a, n, "eof");
    return rt_val_bool(d->inited ? (d->eof != 0) : false);
}

static rt_val bz2_decomp_needs_input(rt_val *a, int64_t n)
{
    bz2_decomp_obj *d = bz2_decomp_self(a, n, "needs_input");
    return rt_val_bool(d->inited ? (d->needs_input != 0) : true);
}

static rt_val bz2_decomp_unused_data(rt_val *a, int64_t n)
{
    bz2_decomp_obj *d = bz2_decomp_self(a, n, "unused_data");
    return d->inited ? d->unused_data : rt_bytes_from("", 0);
}

static rt_val bz2_decomp_del(rt_val *a, int64_t n)
{
    bz2_decomp_obj *d = bz2_decomp_self(a, n, "__del__");
    if (d->bzs_active) {
        BZ2_bzDecompressEnd(&d->bzs);
        d->bzs_active = 0;
    }
    if (d->input_buffer) {
        free(d->input_buffer);
        d->input_buffer = NULL;
        d->input_buffer_size = 0;
    }
    return rt_val_none();
}

/* ---------- class descriptors & module registration ---------- */

static rt_func bz2f_comp_init = {
    .fn = bz2_comp_init,
    .name = "BZ2Compressor",
    .nparams = -1,
};
SYS_FUNC(bz2f_comp_compress, bz2_comp_compress, "BZ2Compressor.compress");
SYS_FUNC(bz2f_comp_flush, bz2_comp_flush, "BZ2Compressor.flush");
SYS_FUNC(bz2f_comp_del, bz2_comp_del, "BZ2Compressor.__del__");

static rt_slot bz2_comp_slots[] = {
    IOS("__init__", bz2f_comp_init),
    IOS("compress", bz2f_comp_compress),
    IOS("flush", bz2f_comp_flush),
    IOS("__del__", bz2f_comp_del),
};

static rt_class bz2_comp_class = {
    .name = "BZ2Compressor",
    .slots = bz2_comp_slots,
    .nslots = (int32_t)(sizeof bz2_comp_slots / sizeof bz2_comp_slots[0]),
    .size = sizeof(bz2_comp_obj),
};

static rt_func bz2f_decomp_init = {
    .fn = bz2_decomp_init,
    .name = "BZ2Decompressor",
    .nparams = -1,
};

static rt_val bz2_decomp_defaults[1] = { RT_VAL_INT_INIT(-1) };
static const rt_sig bz2_decomp_sig = { .nposonly = 1, .nkwonly = 0, .varargs = 0, .varkw = 0 };
static const char *const bz2_decomp_pnames[] = { "self", "data", "max_length" };
static rt_func bz2f_decomp_decompress = {
    .fn = bz2_decomp_decompress,
    .name = "BZ2Decompressor.decompress",
    .nparams = 3,
    .ndefaults = 1,
    .defaults = bz2_decomp_defaults,
    .pnames = bz2_decomp_pnames,
    .sig = &bz2_decomp_sig,
};

SYS_FUNC(bz2f_decomp_eof, bz2_decomp_eof, "BZ2Decompressor.eof");
SYS_FUNC(bz2f_decomp_needs_input, bz2_decomp_needs_input, "BZ2Decompressor.needs_input");
SYS_FUNC(bz2f_decomp_unused_data, bz2_decomp_unused_data, "BZ2Decompressor.unused_data");
SYS_FUNC(bz2f_decomp_del, bz2_decomp_del, "BZ2Decompressor.__del__");

static rt_slot bz2_decomp_slots[] = {
    IOS("__init__", bz2f_decomp_init),
    IOS("decompress", bz2f_decomp_decompress),
    IOS("__del__", bz2f_decomp_del),
};

static rt_class bz2_decomp_class = {
    .name = "BZ2Decompressor",
    .slots = bz2_decomp_slots,
    .nslots = (int32_t)(sizeof bz2_decomp_slots / sizeof bz2_decomp_slots[0]),
    .size = sizeof(bz2_decomp_obj),
};

static void bz2_init_classes(void)
{
    if (bz2_classes_ready) return;
    bz2_classes_ready = 1;

    rt_class_init(&bz2_comp_class);
    ntab_put((ntab **)&bz2_comp_class.extra, rt_name_c("__module__"), sys_cstr("_bz2"));
    ntab_put((ntab **)&bz2_comp_class.extra, rt_name_c("__doc__"), sys_cstr(
        "Create a compressor object for compressing data incrementally.\n"
        "\n"
        "  compresslevel\n"
        "    Compression level, as a number between 1 and 9.\n"
        "\n"
        "For one-shot compression, use the compress() function instead."));
    rt_gc_class_wb(&bz2_comp_class);

    rt_class_init(&bz2_decomp_class);
    io_set_prop(&bz2_decomp_class, "eof", &bz2f_decomp_eof);
    io_set_prop(&bz2_decomp_class, "needs_input", &bz2f_decomp_needs_input);
    io_set_prop(&bz2_decomp_class, "unused_data", &bz2f_decomp_unused_data);
    ntab_put((ntab **)&bz2_decomp_class.extra, rt_name_c("__module__"), sys_cstr("_bz2"));
    ntab_put((ntab **)&bz2_decomp_class.extra, rt_name_c("__doc__"), sys_cstr(
        "Create a decompressor object for decompressing data incrementally.\n"
        "\n"
        "For one-shot decompression, use the decompress() function instead."));
    rt_gc_class_wb(&bz2_decomp_class);
}

static void nm_build__bz2(rt_obj *m)
{
    bz2_init_classes();
    nm_set(m, "BZ2Compressor", rt_val_class(&bz2_comp_class));
    nm_set(m, "BZ2Decompressor", rt_val_class(&bz2_decomp_class));
    nm_set(m, "__doc__", rt_val_none());
}

void rt_reg_mod__bz2(void) { rt_native_register("_bz2", nm_build__bz2); }
