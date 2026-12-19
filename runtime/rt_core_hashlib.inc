/* canopy runtime: native core `_hashlib` (CPython 3.15.3 Modules/_hashopenssl.c).
 * Included by rt_core_hashlib.c (and rt.c when CANOPY_WITH_HASHLIB is defined).
 * Decoupled via rt_reg_mod__hashlib() and EXT_RT_UNITS so programs that never import
 * _hashlib / hashlib compile zero bytes of this unit and link zero OpenSSL libraries.
 * Plain ISO C11 + OpenSSL 3+/4 EVP APIs. */

typedef struct {
    rt_obj hdr;
    EVP_MD_CTX *ctx;
    EVP_MD *md;
    char *py_name;
    int is_xof;
    int digest_size;
    int block_size;
} hl_hash_obj;

typedef struct {
    rt_obj hdr;
    EVP_MAC_CTX *ctx;
    EVP_MAC *mac;
    char *py_name;
    int digest_size;
    int block_size;
} hl_hmac_obj;

static rt_class *hl_valerr_bases[1] = { &rt_exc_ValueError };

static rt_class hl_unsupported_class = {
    .name = "UnsupportedDigestmodError",
    .size = sizeof(struct rt_exc),
    .bases = hl_valerr_bases,
    .nbases = 1,
    .is_exc = 1,
};

static rt_class hl_hash_class;
static rt_class hl_hashxof_class;
static rt_class hl_hmac_class;
static int hl_classes_ready = 0;

static void hl_init_classes(void);

static const unsigned char *hl_need_bytes(rt_val v, int64_t *len_out)
{
    if (rt_val_is_str(v)) rt_fail("TypeError", "Strings must be encoded before hashing");
    const unsigned char *p = NULL;
    int64_t n = 0;
    if (!by_flat(v, &p, &n)) {
        rt_fail("TypeError", "object supporting the buffer API required");
    }
    *len_out = n;
    return p;
}

static char *hl_strdup_c(const char *s)
{
    size_t n = strlen(s);
    char *r = malloc(n + 1);
    if (!r) rt_fail("MemoryError", "out of memory");
    memcpy(r, s, n + 1);
    return r;
}

static const char *hl_map_name(const char *in, char *lower_buf, size_t lower_cap, int *is_xof_out)
{
    size_t n = strlen(in);
    if (n >= lower_cap) n = lower_cap - 1;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)in[i];
        lower_buf[i] = (char)tolower(c);
    }
    lower_buf[n] = '\0';
    *is_xof_out = 0;

    if (strcmp(lower_buf, "md5") == 0) return "MD5";
    if (strcmp(lower_buf, "sha1") == 0 || strcmp(lower_buf, "sha-1") == 0) return "SHA1";
    if (strcmp(lower_buf, "sha224") == 0 || strcmp(lower_buf, "sha-224") == 0) return "SHA224";
    if (strcmp(lower_buf, "sha256") == 0 || strcmp(lower_buf, "sha-256") == 0) return "SHA256";
    if (strcmp(lower_buf, "sha384") == 0 || strcmp(lower_buf, "sha-384") == 0) return "SHA384";
    if (strcmp(lower_buf, "sha512") == 0 || strcmp(lower_buf, "sha-512") == 0) return "SHA512";
    if (strcmp(lower_buf, "sha512_224") == 0 || strcmp(lower_buf, "sha512-224") == 0) return "SHA512-224";
    if (strcmp(lower_buf, "sha512_256") == 0 || strcmp(lower_buf, "sha512-256") == 0) return "SHA512-256";
    if (strcmp(lower_buf, "sha3_224") == 0 || strcmp(lower_buf, "sha3-224") == 0) return "SHA3-224";
    if (strcmp(lower_buf, "sha3_256") == 0 || strcmp(lower_buf, "sha3-256") == 0) return "SHA3-256";
    if (strcmp(lower_buf, "sha3_384") == 0 || strcmp(lower_buf, "sha3-384") == 0) return "SHA3-384";
    if (strcmp(lower_buf, "sha3_512") == 0 || strcmp(lower_buf, "sha3-512") == 0) return "SHA3-512";
    if (strcmp(lower_buf, "shake_128") == 0 || strcmp(lower_buf, "shake128") == 0) {
        *is_xof_out = 1;
        return "SHAKE128";
    }
    if (strcmp(lower_buf, "shake_256") == 0 || strcmp(lower_buf, "shake256") == 0) {
        *is_xof_out = 1;
        return "SHAKE256";
    }
    if (strcmp(lower_buf, "blake2b") == 0) return "BLAKE2B512";
    if (strcmp(lower_buf, "blake2s") == 0) return "BLAKE2S256";
    if (strcmp(lower_buf, "sm3") == 0) return "SM3";
    if (strcmp(lower_buf, "ripemd160") == 0) return "RIPEMD160";
    if (strcmp(lower_buf, "md5-sha1") == 0) return "MD5-SHA1";
    return in;
}

static EVP_MD *hl_fetch_md(const char *py_name, char *canon_name, size_t canon_cap, int *is_xof_out)
{
    char lower[128];
    const char *ossl = hl_map_name(py_name, lower, sizeof lower, is_xof_out);
    EVP_MD *md = EVP_MD_fetch(NULL, ossl, NULL);
    if (!md) {
        md = EVP_MD_fetch(NULL, py_name, NULL);
    }
    if (!md) {
        rt_fail_fmt("ValueError", "unsupported hash algorithm %s", py_name);
    }
    if (EVP_MD_get_flags(md) & EVP_MD_FLAG_XOF) {
        *is_xof_out = 1;
    }
    size_t clen = strlen(lower);
    if (clen >= canon_cap) clen = canon_cap - 1;
    memcpy(canon_name, lower, clen);
    canon_name[clen] = '\0';
    return md;
}

static rt_val hl_make_hash(const char *py_name, const unsigned char *data, int64_t len)
{
    hl_init_classes();
    char canon[128];
    int is_xof = 0;
    EVP_MD *md = hl_fetch_md(py_name, canon, sizeof canon, &is_xof);
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) {
        EVP_MD_free(md);
        rt_fail("MemoryError", "EVP_MD_CTX_new failed");
    }
    if (EVP_DigestInit_ex(ctx, md, NULL) != 1) {
        EVP_MD_CTX_free(ctx);
        EVP_MD_free(md);
        rt_fail_fmt("ValueError", "unsupported hash algorithm %s", py_name);
    }
    if (len > 0 && data != NULL) {
        if (EVP_DigestUpdate(ctx, data, (size_t)len) != 1) {
            EVP_MD_CTX_free(ctx);
            EVP_MD_free(md);
            rt_fail("ValueError", "EVP_DigestUpdate failed");
        }
    }
    rt_class *cls = is_xof ? &hl_hashxof_class : &hl_hash_class;
    hl_hash_obj *o = (hl_hash_obj *)rt_obj_new(cls, sizeof(hl_hash_obj));
    o->ctx = ctx;
    o->md = md;
    o->py_name = hl_strdup_c(canon);
    o->is_xof = is_xof;
    o->digest_size = is_xof ? 0 : EVP_MD_get_size(md);
    o->block_size = EVP_MD_get_block_size(md);
    return rt_val_obj(&o->hdr);
}

static hl_hash_obj *hl_hash_self(rt_val *a, int64_t n, const char *meth)
{
    if (n >= 1 && rt_val_is_obj(a[0])) {
        rt_class *c = rt_val_obj_ptr(a[0])->cls;
        if (c == &hl_hash_class || c == &hl_hashxof_class) {
            return (hl_hash_obj *)rt_val_obj_ptr(a[0]);
        }
    }
    rt_fail_fmt("TypeError", "descriptor '%s' for '_hashlib.HASH' objects doesn't apply to a '%s' object",
                meth, n < 1 ? "NoneType" : tag_name(a[0]));
}

static rt_val hl_hash_del(rt_val *a, int64_t n)
{
    if (n >= 1 && rt_val_is_obj(a[0])) {
        hl_hash_obj *o = (hl_hash_obj *)rt_val_obj_ptr(a[0]);
        if (o->ctx) { EVP_MD_CTX_free(o->ctx); o->ctx = NULL; }
        if (o->md) { EVP_MD_free(o->md); o->md = NULL; }
        if (o->py_name) { free(o->py_name); o->py_name = NULL; }
    }
    return rt_val_none();
}

static rt_val hl_hash_update(rt_val *a, int64_t n)
{
    hl_hash_obj *o = hl_hash_self(a, n, "update");
    if (n != 2) rt_fail_fmt("TypeError", "update() takes exactly one argument (%lld given)", (long long)(n - 1));
    int64_t len = 0;
    const unsigned char *p = hl_need_bytes(a[1], &len);
    if (len > 0 && o->ctx) {
        if (EVP_DigestUpdate(o->ctx, p, (size_t)len) != 1) {
            rt_fail("ValueError", "EVP_DigestUpdate failed");
        }
    }
    return rt_val_none();
}

static rt_val hl_hash_digest_bytes(hl_hash_obj *o, int64_t xof_len, int as_hex)
{
    if (!o->ctx) rt_fail("ValueError", "hash object is closed");
    EVP_MD_CTX *copy = EVP_MD_CTX_new();
    if (!copy) rt_fail("MemoryError", "EVP_MD_CTX_new failed");
    if (EVP_MD_CTX_copy_ex(copy, o->ctx) != 1) {
        EVP_MD_CTX_free(copy);
        rt_fail("ValueError", "EVP_MD_CTX_copy_ex failed");
    }
    unsigned char stack_buf[128];
    unsigned char *out = stack_buf;
    size_t out_len = 0;
    if (o->is_xof) {
        if (xof_len < 0) {
            EVP_MD_CTX_free(copy);
            rt_fail("ValueError", "length must be non-negative");
        }
        out_len = (size_t)xof_len;
        if (out_len > sizeof stack_buf) {
            out = malloc(out_len);
            if (!out) {
                EVP_MD_CTX_free(copy);
                rt_fail("MemoryError", "out of memory");
            }
        }
        if (out_len > 0 && EVP_DigestFinalXOF(copy, out, out_len) != 1) {
            if (out != stack_buf) free(out);
            EVP_MD_CTX_free(copy);
            rt_fail("ValueError", "EVP_DigestFinalXOF failed");
        }
    } else {
        unsigned int ulen = 0;
        if (EVP_DigestFinal_ex(copy, stack_buf, &ulen) != 1) {
            EVP_MD_CTX_free(copy);
            rt_fail("ValueError", "EVP_DigestFinal_ex failed");
        }
        out_len = (size_t)ulen;
    }
    EVP_MD_CTX_free(copy);
    rt_val res;
    if (!as_hex) {
        res = rt_bytes_from(out, (int64_t)out_len);
    } else {
        static const char hex[] = "0123456789abcdef";
        char *s = rt_alloc(out_len * 2 + 1);
        for (size_t i = 0; i < out_len; i++) {
            s[2 * i] = hex[out[i] >> 4];
            s[2 * i + 1] = hex[out[i] & 15];
        }
        s[out_len * 2] = '\0';
        res = rt_val_str((rt_str){ s, (int64_t)(out_len * 2) });
    }
    if (out != stack_buf) free(out);
    return res;
}

static int64_t hl_int_arg(rt_val v)
{
    rt_int iv = 0;
    if (rt_big_to_i64(v, &iv)) return (int64_t)iv;
    if (rt_val_is_big(v)) rt_fail("OverflowError", "Python int too large to convert to C long");
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
}

static rt_val hl_hash_digest(rt_val *a, int64_t n)
{
    hl_hash_obj *o = hl_hash_self(a, n, "digest");
    if (o->is_xof) {
        if (n != 2) rt_fail("TypeError", "digest() takes exactly one argument (length)");
        return hl_hash_digest_bytes(o, hl_int_arg(a[1]), 0);
    }
    if (n != 1) rt_fail("TypeError", "digest() takes no arguments");
    return hl_hash_digest_bytes(o, 0, 0);
}

static rt_val hl_hash_hexdigest(rt_val *a, int64_t n)
{
    hl_hash_obj *o = hl_hash_self(a, n, "hexdigest");
    if (o->is_xof) {
        if (n != 2) rt_fail("TypeError", "hexdigest() takes exactly one argument (length)");
        return hl_hash_digest_bytes(o, hl_int_arg(a[1]), 1);
    }
    if (n != 1) rt_fail("TypeError", "hexdigest() takes no arguments");
    return hl_hash_digest_bytes(o, 0, 1);
}

static rt_val hl_hash_copy(rt_val *a, int64_t n)
{
    hl_hash_obj *o = hl_hash_self(a, n, "copy");
    if (n != 1) rt_fail("TypeError", "copy() takes no arguments");
    EVP_MD_CTX *copy = EVP_MD_CTX_new();
    if (!copy) rt_fail("MemoryError", "EVP_MD_CTX_new failed");
    if (EVP_MD_CTX_copy_ex(copy, o->ctx) != 1) {
        EVP_MD_CTX_free(copy);
        rt_fail("ValueError", "EVP_MD_CTX_copy_ex failed");
    }
    EVP_MD_up_ref(o->md);
    hl_hash_obj *c = (hl_hash_obj *)rt_obj_new(o->hdr.cls, sizeof(hl_hash_obj));
    c->ctx = copy;
    c->md = o->md;
    c->py_name = hl_strdup_c(o->py_name);
    c->is_xof = o->is_xof;
    c->digest_size = o->digest_size;
    c->block_size = o->block_size;
    return rt_val_obj(&c->hdr);
}

static rt_val hl_hash_get_name(rt_val *a, int64_t n)
{
    hl_hash_obj *o = hl_hash_self(a, n, "name");
    return sys_cstr(o->py_name ? o->py_name : "");
}

static rt_val hl_hash_get_digest_size(rt_val *a, int64_t n)
{
    hl_hash_obj *o = hl_hash_self(a, n, "digest_size");
    return rt_val_int(o->digest_size);
}

static rt_val hl_hash_get_block_size(rt_val *a, int64_t n)
{
    hl_hash_obj *o = hl_hash_self(a, n, "block_size");
    return rt_val_int(o->block_size);
}

static rt_val hl_hash_repr(rt_val *a, int64_t n)
{
    hl_hash_obj *o = hl_hash_self(a, n, "__repr__");
    char buf[160];
    snprintf(buf, sizeof buf, "<%s _hashlib.HASH object @ %p>", o->py_name ? o->py_name : "?", (void *)o);
    return sys_cstr(buf);
}

/* ---------- HMAC object ---------- */

static hl_hmac_obj *hl_hmac_self(rt_val *a, int64_t n, const char *meth)
{
    if (n >= 1 && rt_val_is_obj(a[0]) && rt_val_obj_ptr(a[0])->cls == &hl_hmac_class) {
        return (hl_hmac_obj *)rt_val_obj_ptr(a[0]);
    }
    rt_fail_fmt("TypeError", "descriptor '%s' for '_hashlib.HMAC' objects doesn't apply to a '%s' object",
                meth, n < 1 ? "NoneType" : tag_name(a[0]));
}

static rt_val hl_hmac_del(rt_val *a, int64_t n)
{
    if (n >= 1 && rt_val_is_obj(a[0])) {
        hl_hmac_obj *o = (hl_hmac_obj *)rt_val_obj_ptr(a[0]);
        if (o->ctx) { EVP_MAC_CTX_free(o->ctx); o->ctx = NULL; }
        if (o->mac) { EVP_MAC_free(o->mac); o->mac = NULL; }
        if (o->py_name) { free(o->py_name); o->py_name = NULL; }
    }
    return rt_val_none();
}

static rt_val hl_hmac_update(rt_val *a, int64_t n)
{
    hl_hmac_obj *o = hl_hmac_self(a, n, "update");
    if (n != 2) rt_fail("TypeError", "update() takes exactly one argument");
    int64_t len = 0;
    const unsigned char *p = hl_need_bytes(a[1], &len);
    if (len > 0 && o->ctx) {
        if (EVP_MAC_update(o->ctx, p, (size_t)len) != 1) rt_fail("ValueError", "EVP_MAC_update failed");
    }
    return rt_val_none();
}

static rt_val hl_hmac_digest_impl(hl_hmac_obj *o, int as_hex)
{
    if (!o->ctx) rt_fail("ValueError", "HMAC object is closed");
    EVP_MAC_CTX *copy = EVP_MAC_CTX_dup(o->ctx);
    if (!copy) rt_fail("MemoryError", "EVP_MAC_CTX_dup failed");
    unsigned char out[128];
    size_t out_len = 0;
    if (EVP_MAC_final(copy, out, &out_len, sizeof out) != 1) {
        EVP_MAC_CTX_free(copy);
        rt_fail("ValueError", "EVP_MAC_final failed");
    }
    EVP_MAC_CTX_free(copy);
    if (!as_hex) return rt_bytes_from(out, (int64_t)out_len);
    static const char hex[] = "0123456789abcdef";
    char *s = rt_alloc(out_len * 2 + 1);
    for (size_t i = 0; i < out_len; i++) {
        s[2 * i] = hex[out[i] >> 4];
        s[2 * i + 1] = hex[out[i] & 15];
    }
    s[out_len * 2] = '\0';
    return rt_val_str((rt_str){ s, (int64_t)(out_len * 2) });
}

static rt_val hl_hmac_digest(rt_val *a, int64_t n)
{
    hl_hmac_obj *o = hl_hmac_self(a, n, "digest");
    if (n != 1) rt_fail("TypeError", "digest() takes no arguments");
    return hl_hmac_digest_impl(o, 0);
}

static rt_val hl_hmac_hexdigest(rt_val *a, int64_t n)
{
    hl_hmac_obj *o = hl_hmac_self(a, n, "hexdigest");
    if (n != 1) rt_fail("TypeError", "hexdigest() takes no arguments");
    return hl_hmac_digest_impl(o, 1);
}

static rt_val hl_hmac_copy(rt_val *a, int64_t n)
{
    hl_hmac_obj *o = hl_hmac_self(a, n, "copy");
    if (n != 1) rt_fail("TypeError", "copy() takes no arguments");
    EVP_MAC_CTX *copy = EVP_MAC_CTX_dup(o->ctx);
    if (!copy) rt_fail("MemoryError", "EVP_MAC_CTX_dup failed");
    EVP_MAC_up_ref(o->mac);
    hl_hmac_obj *c = (hl_hmac_obj *)rt_obj_new(&hl_hmac_class, sizeof(hl_hmac_obj));
    c->ctx = copy;
    c->mac = o->mac;
    c->py_name = hl_strdup_c(o->py_name);
    c->digest_size = o->digest_size;
    c->block_size = o->block_size;
    return rt_val_obj(&c->hdr);
}

static rt_val hl_hmac_get_name(rt_val *a, int64_t n)
{
    hl_hmac_obj *o = hl_hmac_self(a, n, "name");
    return sys_cstr(o->py_name ? o->py_name : "");
}

static rt_val hl_hmac_get_digest_size(rt_val *a, int64_t n)
{
    hl_hmac_obj *o = hl_hmac_self(a, n, "digest_size");
    return rt_val_int(o->digest_size);
}

static rt_val hl_hmac_get_block_size(rt_val *a, int64_t n)
{
    hl_hmac_obj *o = hl_hmac_self(a, n, "block_size");
    return rt_val_int(o->block_size);
}

/* ---------- module functions ---------- */

static rt_val hl_ctor_common(const char *alg_name, rt_val *a, int64_t n)
{
    /* args: (data=None, usedforsecurity=True, string=None) */
    rt_val data_v = (n >= 1) ? a[0] : rt_val_none();
    rt_val str_v = (n >= 3) ? a[2] : rt_val_none();
    if (!rt_val_is_none(data_v) && !rt_val_is_none(str_v)) {
        rt_fail("TypeError", "'data' and 'string' are mutually exclusive");
    }
    rt_val src = !rt_val_is_none(data_v) ? data_v : str_v;
    const unsigned char *p = NULL;
    int64_t len = 0;
    if (!rt_val_is_none(src)) {
        p = hl_need_bytes(src, &len);
    }
    return hl_make_hash(alg_name, p, len);
}

static rt_val hl_fn_new(rt_val *a, int64_t n)
{
    /* (name, data=None, usedforsecurity=True, string=None) */
    if (n < 1 || !rt_val_is_str(a[0])) {
        rt_fail("TypeError", "new() argument 1 must be str");
    }
    rt_str ns = *rt_val_str_ptr(a[0]);
    char nbuf[128];
    if (ns.len <= 0 || (size_t)ns.len >= sizeof nbuf) {
        rt_fail("ValueError", "unsupported hash algorithm");
    }
    memcpy(nbuf, ns.p, (size_t)ns.len);
    nbuf[ns.len] = '\0';
    return hl_ctor_common(nbuf, a + 1, n - 1);
}

#define HL_DEF_CTOR(fn_name, alg_str) \
    static rt_val fn_name(rt_val *a, int64_t n) { return hl_ctor_common(alg_str, a, n); }

HL_DEF_CTOR(hl_fn_md5, "md5")
HL_DEF_CTOR(hl_fn_sha1, "sha1")
HL_DEF_CTOR(hl_fn_sha224, "sha224")
HL_DEF_CTOR(hl_fn_sha256, "sha256")
HL_DEF_CTOR(hl_fn_sha384, "sha384")
HL_DEF_CTOR(hl_fn_sha512, "sha512")
HL_DEF_CTOR(hl_fn_sha3_224, "sha3_224")
HL_DEF_CTOR(hl_fn_sha3_256, "sha3_256")
HL_DEF_CTOR(hl_fn_sha3_384, "sha3_384")
HL_DEF_CTOR(hl_fn_sha3_512, "sha3_512")
HL_DEF_CTOR(hl_fn_shake_128, "shake_128")
HL_DEF_CTOR(hl_fn_shake_256, "shake_256")

static rt_val hl_fn_pbkdf2_hmac(rt_val *a, int64_t n)
{
    /* (hash_name, password, salt, iterations, dklen=None) */
    if (n < 4 || !rt_val_is_str(a[0])) rt_fail("TypeError", "pbkdf2_hmac() invalid arguments");
    rt_str ns = *rt_val_str_ptr(a[0]);
    char nbuf[128];
    if (ns.len <= 0 || (size_t)ns.len >= sizeof nbuf) rt_fail("ValueError", "unsupported hash type");
    memcpy(nbuf, ns.p, (size_t)ns.len);
    nbuf[ns.len] = '\0';

    int64_t pw_len = 0, salt_len = 0;
    const unsigned char *pw = hl_need_bytes(a[1], &pw_len);
    const unsigned char *salt = hl_need_bytes(a[2], &salt_len);
    int64_t iter = hl_int_arg(a[3]);
    if (iter < 1) rt_fail("ValueError", "iteration value must be greater than 0.");
    if (iter > INT_MAX) rt_fail("OverflowError", "iteration value is too great.");

    char canon[128];
    int is_xof = 0;
    EVP_MD *md = hl_fetch_md(nbuf, canon, sizeof canon, &is_xof);
    if (is_xof) {
        EVP_MD_free(md);
        rt_fail("ValueError", "unsupported hash type");
    }
    int64_t dklen = (n >= 5 && !rt_val_is_none(a[4])) ? hl_int_arg(a[4]) : (int64_t)EVP_MD_get_size(md);
    if (dklen < 1) {
        EVP_MD_free(md);
        rt_fail("ValueError", "key length must be greater than 0.");
    }
    if (dklen > INT_MAX) {
        EVP_MD_free(md);
        rt_fail("OverflowError", "key length is too great.");
    }
    unsigned char *out = malloc((size_t)dklen);
    if (!out) {
        EVP_MD_free(md);
        rt_fail("MemoryError", "out of memory");
    }
    int ok = PKCS5_PBKDF2_HMAC((const char *)pw, (int)pw_len, salt, (int)salt_len, (int)iter, md, (int)dklen, out);
    EVP_MD_free(md);
    if (ok != 1) {
        free(out);
        rt_fail("ValueError", "PKCS5_PBKDF2_HMAC failed");
    }
    rt_val res = rt_bytes_from(out, dklen);
    free(out);
    return res;
}

static rt_val hl_fn_scrypt(rt_val *a, int64_t n)
{
    /* (password, salt=None, n=None, r=None, p=None, maxmem=0, dklen=64) */
    if (n < 5 || rt_val_is_none(a[1]) || rt_val_is_none(a[2]) || rt_val_is_none(a[3]) || rt_val_is_none(a[4])) {
        rt_fail("TypeError", "scrypt() missing required arguments");
    }
    int64_t pw_len = 0, salt_len = 0;
    const unsigned char *pw = hl_need_bytes(a[0], &pw_len);
    const unsigned char *salt = hl_need_bytes(a[1], &salt_len);
    int64_t N = hl_int_arg(a[2]);
    int64_t r = hl_int_arg(a[3]);
    int64_t p = hl_int_arg(a[4]);
    int64_t maxmem = (n >= 6 && !rt_val_is_none(a[5])) ? hl_int_arg(a[5]) : 0;
    int64_t dklen = (n >= 7 && !rt_val_is_none(a[6])) ? hl_int_arg(a[6]) : 64;
    if (N <= 1 || (N & (N - 1)) != 0) rt_fail("ValueError", "n must be a power of 2 greater than 1.");
    if (r < 1) rt_fail("ValueError", "r must be positive.");
    if (p < 1) rt_fail("ValueError", "p must be positive.");
    if (maxmem < 0) rt_fail("ValueError", "maxmem must be positive.");
    if (maxmem == 0) maxmem = 32 * 1024 * 1024 + 1024;
    if (dklen < 1) rt_fail("ValueError", "dklen must be positive.");

    unsigned char *out = malloc((size_t)dklen);
    if (!out) rt_fail("MemoryError", "out of memory");
    int ok = EVP_PBE_scrypt((const char *)pw, (size_t)pw_len, salt, (size_t)salt_len,
                            (uint64_t)N, (uint64_t)r, (uint64_t)p, (uint64_t)maxmem,
                            out, (size_t)dklen);
    if (ok != 1) {
        free(out);
        rt_fail("ValueError", "scrypt parameters invalid or memory limit exceeded");
    }
    rt_val res = rt_bytes_from(out, dklen);
    free(out);
    return res;
}

static rt_val hl_fn_hmac_new(rt_val *a, int64_t n)
{
    /* (key, msg=None, digestmod=None) */
    hl_init_classes();
    if (n < 3 || rt_val_is_none(a[2]) || !rt_val_is_str(a[2])) {
        rt_val arg = sys_cstr("unsupported digestmod");
        rt_raise_val(exc_new_instance(&hl_unsupported_class, &arg, 1));
    }
    int64_t key_len = 0, msg_len = 0;
    const unsigned char *key = hl_need_bytes(a[0], &key_len);
    const unsigned char *msg = NULL;
    if (!rt_val_is_none(a[1])) msg = hl_need_bytes(a[1], &msg_len);

    rt_str ds = *rt_val_str_ptr(a[2]);
    char dbuf[128];
    if (ds.len <= 0 || (size_t)ds.len >= sizeof dbuf) {
        rt_val arg = sys_cstr("unsupported digestmod");
        rt_raise_val(exc_new_instance(&hl_unsupported_class, &arg, 1));
    }
    memcpy(dbuf, ds.p, (size_t)ds.len);
    dbuf[ds.len] = '\0';

    char lower[128];
    int is_xof = 0;
    const char *ossl = hl_map_name(dbuf, lower, sizeof lower, &is_xof);
    EVP_MD *md = EVP_MD_fetch(NULL, ossl, NULL);
    if (!md || is_xof) {
        if (md) EVP_MD_free(md);
        rt_val arg = sys_cstr("unsupported digestmod");
        rt_raise_val(exc_new_instance(&hl_unsupported_class, &arg, 1));
    }
    int dsize = EVP_MD_get_size(md);
    int bsize = EVP_MD_get_block_size(md);
    EVP_MD_free(md);

    EVP_MAC *mac = EVP_MAC_fetch(NULL, "HMAC", NULL);
    if (!mac) rt_fail("ValueError", "HMAC unavailable");
    EVP_MAC_CTX *ctx = EVP_MAC_CTX_new(mac);
    if (!ctx) {
        EVP_MAC_free(mac);
        rt_fail("MemoryError", "EVP_MAC_CTX_new failed");
    }
    OSSL_PARAM params[2];
    params[0] = OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, (char *)ossl, 0);
    params[1] = OSSL_PARAM_construct_end();
    if (EVP_MAC_init(ctx, key, (size_t)key_len, params) != 1) {
        EVP_MAC_CTX_free(ctx);
        EVP_MAC_free(mac);
        rt_fail("ValueError", "EVP_MAC_init failed");
    }
    if (msg_len > 0 && msg != NULL) {
        if (EVP_MAC_update(ctx, msg, (size_t)msg_len) != 1) {
            EVP_MAC_CTX_free(ctx);
            EVP_MAC_free(mac);
            rt_fail("ValueError", "EVP_MAC_update failed");
        }
    }
    char full_name[144];
    snprintf(full_name, sizeof full_name, "hmac-%s", lower);
    hl_hmac_obj *o = (hl_hmac_obj *)rt_obj_new(&hl_hmac_class, sizeof(hl_hmac_obj));
    o->ctx = ctx;
    o->mac = mac;
    o->py_name = hl_strdup_c(full_name);
    o->digest_size = dsize;
    o->block_size = bsize;
    return rt_val_obj(&o->hdr);
}

static rt_val hl_fn_hmac_digest(rt_val *a, int64_t n)
{
    /* (key, msg, digest) */
    if (n != 3) rt_fail("TypeError", "hmac_digest() takes exactly 3 arguments");
    if (!rt_val_is_str(a[2])) {
        rt_val arg = sys_cstr("unsupported digestmod");
        rt_raise_val(exc_new_instance(&hl_unsupported_class, &arg, 1));
    }
    int64_t key_len = 0, msg_len = 0;
    const unsigned char *key = hl_need_bytes(a[0], &key_len);
    const unsigned char *msg = hl_need_bytes(a[1], &msg_len);
    rt_str ds = *rt_val_str_ptr(a[2]);
    char dbuf[128];
    if (ds.len <= 0 || (size_t)ds.len >= sizeof dbuf) {
        rt_val arg = sys_cstr("unsupported digestmod");
        rt_raise_val(exc_new_instance(&hl_unsupported_class, &arg, 1));
    }
    memcpy(dbuf, ds.p, (size_t)ds.len);
    dbuf[ds.len] = '\0';

    char canon[128];
    int is_xof = 0;
    EVP_MD *md = hl_fetch_md(dbuf, canon, sizeof canon, &is_xof);
    if (is_xof) {
        EVP_MD_free(md);
        rt_val arg = sys_cstr("unsupported digestmod");
        rt_raise_val(exc_new_instance(&hl_unsupported_class, &arg, 1));
    }
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned int out_len = 0;
    unsigned char *r = HMAC(md, key, (int)key_len, msg, (size_t)msg_len, out, &out_len);
    EVP_MD_free(md);
    if (!r) rt_fail("ValueError", "HMAC failed");
    return rt_bytes_from(out, (int64_t)out_len);
}

static rt_val hl_fn_compare_digest(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail("TypeError", "compare_digest() takes exactly 2 arguments");
    if (rt_val_is_str(a[0]) && rt_val_is_str(a[1])) {
        rt_str sa = *rt_val_str_ptr(a[0]);
        rt_str sb = *rt_val_str_ptr(a[1]);
        for (int64_t i = 0; i < sa.len; i++) {
            if ((unsigned char)sa.p[i] >= 0x80) rt_fail("TypeError", "comparing strings with non-ASCII characters is not supported");
        }
        for (int64_t i = 0; i < sb.len; i++) {
            if ((unsigned char)sb.p[i] >= 0x80) rt_fail("TypeError", "comparing strings with non-ASCII characters is not supported");
        }
        if (sa.len != sb.len) return rt_val_bool(false);
        if (sa.len == 0) return rt_val_bool(true);
        return rt_val_bool(CRYPTO_memcmp(sa.p, sb.p, (size_t)sa.len) == 0);
    }
    const unsigned char *pa = NULL, *pb = NULL;
    int64_t na = 0, nb = 0;
    if (!by_flat(a[0], &pa, &na) || !by_flat(a[1], &pb, &nb)) {
        rt_fail("TypeError", "unsupported operand types(s) or combination of types");
    }
    if (na != nb) return rt_val_bool(false);
    if (na == 0) return rt_val_bool(true);
    return rt_val_bool(CRYPTO_memcmp(pa, pb, (size_t)na) == 0);
}

static rt_val hl_fn_get_fips_mode(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail("TypeError", "get_fips_mode() takes no arguments");
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    return rt_val_int(EVP_default_properties_is_fips_enabled(NULL) ? 1 : 0);
#else
    return rt_val_int(0);
#endif
}

/* ---------- descriptors & registration ---------- */

SYS_FUNC(hlf_hash_update, hl_hash_update, "HASH.update");
SYS_FUNC(hlf_hash_digest, hl_hash_digest, "HASH.digest");
SYS_FUNC(hlf_hash_hexdigest, hl_hash_hexdigest, "HASH.hexdigest");
SYS_FUNC(hlf_hash_copy, hl_hash_copy, "HASH.copy");
SYS_FUNC(hlf_hash_del, hl_hash_del, "HASH.__del__");
SYS_FUNC(hlf_hash_repr, hl_hash_repr, "HASH.__repr__");
SYS_FUNC(hlf_hash_name, hl_hash_get_name, "HASH.name");
SYS_FUNC(hlf_hash_dsize, hl_hash_get_digest_size, "HASH.digest_size");
SYS_FUNC(hlf_hash_bsize, hl_hash_get_block_size, "HASH.block_size");

static rt_slot hl_hash_slots[] = {
    RT_SLOT_FN("update", hlf_hash_update),
    RT_SLOT_FN("digest", hlf_hash_digest),
    RT_SLOT_FN("hexdigest", hlf_hash_hexdigest),
    RT_SLOT_FN("copy", hlf_hash_copy),
    RT_SLOT_FN("__del__", hlf_hash_del),
    RT_SLOT_FN("__repr__", hlf_hash_repr),
};

static rt_class hl_hash_class = {
    .name = "HASH",
    .slots = hl_hash_slots,
    .nslots = (int32_t)(sizeof hl_hash_slots / sizeof hl_hash_slots[0]),
    .size = sizeof(hl_hash_obj),
};

static rt_class hl_hashxof_class = {
    .name = "HASHXOF",
    .slots = hl_hash_slots,
    .nslots = (int32_t)(sizeof hl_hash_slots / sizeof hl_hash_slots[0]),
    .size = sizeof(hl_hash_obj),
};

SYS_FUNC(hlf_hmac_update, hl_hmac_update, "HMAC.update");
SYS_FUNC(hlf_hmac_digest, hl_hmac_digest, "HMAC.digest");
SYS_FUNC(hlf_hmac_hexdigest, hl_hmac_hexdigest, "HMAC.hexdigest");
SYS_FUNC(hlf_hmac_copy, hl_hmac_copy, "HMAC.copy");
SYS_FUNC(hlf_hmac_del, hl_hmac_del, "HMAC.__del__");
SYS_FUNC(hlf_hmac_name, hl_hmac_get_name, "HMAC.name");
SYS_FUNC(hlf_hmac_dsize, hl_hmac_get_digest_size, "HMAC.digest_size");
SYS_FUNC(hlf_hmac_bsize, hl_hmac_get_block_size, "HMAC.block_size");

static rt_slot hl_hmac_slots[] = {
    RT_SLOT_FN("update", hlf_hmac_update),
    RT_SLOT_FN("digest", hlf_hmac_digest),
    RT_SLOT_FN("hexdigest", hlf_hmac_hexdigest),
    RT_SLOT_FN("copy", hlf_hmac_copy),
    RT_SLOT_FN("__del__", hlf_hmac_del),
};

static rt_class hl_hmac_class = {
    .name = "HMAC",
    .slots = hl_hmac_slots,
    .nslots = (int32_t)(sizeof hl_hmac_slots / sizeof hl_hmac_slots[0]),
    .size = sizeof(hl_hmac_obj),
};

static const char *const hl_new_pnames[4] = { "name", "data", "usedforsecurity", "string" };
static rt_val hl_new_defs[3] = { RT_VAL_NONE_INIT, RT_VAL_BOOL_INIT(1), RT_VAL_NONE_INIT };
static rt_func hlf_mod_new = {
    .fn = hl_fn_new, .name = "_hashlib.new",
    .nparams = 4, .ndefaults = 3, .defaults = hl_new_defs, .pnames = hl_new_pnames,
};

static const char *const hl_ctor_pnames[3] = { "data", "usedforsecurity", "string" };
static rt_val hl_ctor_defs[3] = { RT_VAL_NONE_INIT, RT_VAL_BOOL_INIT(1), RT_VAL_NONE_INIT };
#define HL_CTOR_FUNC(var, cfn, qname) \
    static rt_func var = { .fn = cfn, .name = qname, .nparams = 3, .ndefaults = 3, .defaults = hl_ctor_defs, .pnames = hl_ctor_pnames }

HL_CTOR_FUNC(hlf_mod_md5, hl_fn_md5, "_hashlib.openssl_md5");
HL_CTOR_FUNC(hlf_mod_sha1, hl_fn_sha1, "_hashlib.openssl_sha1");
HL_CTOR_FUNC(hlf_mod_sha224, hl_fn_sha224, "_hashlib.openssl_sha224");
HL_CTOR_FUNC(hlf_mod_sha256, hl_fn_sha256, "_hashlib.openssl_sha256");
HL_CTOR_FUNC(hlf_mod_sha384, hl_fn_sha384, "_hashlib.openssl_sha384");
HL_CTOR_FUNC(hlf_mod_sha512, hl_fn_sha512, "_hashlib.openssl_sha512");
HL_CTOR_FUNC(hlf_mod_sha3_224, hl_fn_sha3_224, "_hashlib.openssl_sha3_224");
HL_CTOR_FUNC(hlf_mod_sha3_256, hl_fn_sha3_256, "_hashlib.openssl_sha3_256");
HL_CTOR_FUNC(hlf_mod_sha3_384, hl_fn_sha3_384, "_hashlib.openssl_sha3_384");
HL_CTOR_FUNC(hlf_mod_sha3_512, hl_fn_sha3_512, "_hashlib.openssl_sha3_512");
HL_CTOR_FUNC(hlf_mod_shake_128, hl_fn_shake_128, "_hashlib.openssl_shake_128");
HL_CTOR_FUNC(hlf_mod_shake_256, hl_fn_shake_256, "_hashlib.openssl_shake_256");

static const char *const hl_pbkdf2_pnames[5] = { "hash_name", "password", "salt", "iterations", "dklen" };
static rt_val hl_pbkdf2_defs[1] = { RT_VAL_NONE_INIT };
static rt_func hlf_mod_pbkdf2 = {
    .fn = hl_fn_pbkdf2_hmac, .name = "_hashlib.pbkdf2_hmac",
    .nparams = 5, .ndefaults = 1, .defaults = hl_pbkdf2_defs, .pnames = hl_pbkdf2_pnames,
};

static const char *const hl_scrypt_pnames[7] = { "password", "salt", "n", "r", "p", "maxmem", "dklen" };
static rt_val hl_scrypt_defs[6] = {
    RT_VAL_NONE_INIT, RT_VAL_NONE_INIT, RT_VAL_NONE_INIT, RT_VAL_NONE_INIT,
    RT_VAL_INT_INIT(0), RT_VAL_INT_INIT(64),
};
static rt_func hlf_mod_scrypt = {
    .fn = hl_fn_scrypt, .name = "_hashlib.scrypt",
    .nparams = 7, .ndefaults = 6, .defaults = hl_scrypt_defs, .pnames = hl_scrypt_pnames,
};

static const char *const hl_hmac_new_pnames[3] = { "key", "msg", "digestmod" };
static rt_val hl_hmac_new_defs[2] = { RT_VAL_NONE_INIT, RT_VAL_NONE_INIT };
static rt_func hlf_mod_hmac_new = {
    .fn = hl_fn_hmac_new, .name = "_hashlib.hmac_new",
    .nparams = 3, .ndefaults = 2, .defaults = hl_hmac_new_defs, .pnames = hl_hmac_new_pnames,
};

SYS_FUNC(hlf_mod_hmac_digest, hl_fn_hmac_digest, "_hashlib.hmac_digest");
SYS_FUNC(hlf_mod_compare_digest, hl_fn_compare_digest, "_hashlib.compare_digest");
SYS_FUNC(hlf_mod_get_fips_mode, hl_fn_get_fips_mode, "_hashlib.get_fips_mode");

static void hl_init_classes(void)
{
    if (hl_classes_ready) return;
    hl_classes_ready = 1;
    rt_cls_enable();
    rt_class_init(&hl_unsupported_class);
    rt_class_init(&hl_hash_class);
    rt_class_init(&hl_hashxof_class);
    rt_class_init(&hl_hmac_class);
    ntab_put((ntab **)&hl_unsupported_class.extra, rt_name_c("__module__"), sys_cstr("_hashlib"));
    ntab_put((ntab **)&hl_hash_class.extra, rt_name_c("__module__"), sys_cstr("_hashlib"));
    ntab_put((ntab **)&hl_hashxof_class.extra, rt_name_c("__module__"), sys_cstr("_hashlib"));
    ntab_put((ntab **)&hl_hmac_class.extra, rt_name_c("__module__"), sys_cstr("_hashlib"));
    io_set_prop(&hl_hash_class, "name", &hlf_hash_name);
    io_set_prop(&hl_hash_class, "digest_size", &hlf_hash_dsize);
    io_set_prop(&hl_hash_class, "block_size", &hlf_hash_bsize);
    io_set_prop(&hl_hashxof_class, "name", &hlf_hash_name);
    io_set_prop(&hl_hashxof_class, "digest_size", &hlf_hash_dsize);
    io_set_prop(&hl_hashxof_class, "block_size", &hlf_hash_bsize);
    io_set_prop(&hl_hmac_class, "name", &hlf_hmac_name);
    io_set_prop(&hl_hmac_class, "digest_size", &hlf_hmac_dsize);
    io_set_prop(&hl_hmac_class, "block_size", &hlf_hmac_bsize);
}

static void nm_build__hashlib(rt_obj *m)
{
    hl_init_classes();
    nm_set(m, "HASH", rt_val_class(&hl_hash_class));
    nm_set(m, "HASHXOF", rt_val_class(&hl_hashxof_class));
    nm_set(m, "HMAC", rt_val_class(&hl_hmac_class));
    nm_set(m, "UnsupportedDigestmodError", rt_val_class(&hl_unsupported_class));
    nm_set(m, "_GIL_MINSIZE", rt_val_int(2048));
    nm_set(m, "new", sys_func_val(&hlf_mod_new));
    nm_set(m, "openssl_md5", sys_func_val(&hlf_mod_md5));
    nm_set(m, "openssl_sha1", sys_func_val(&hlf_mod_sha1));
    nm_set(m, "openssl_sha224", sys_func_val(&hlf_mod_sha224));
    nm_set(m, "openssl_sha256", sys_func_val(&hlf_mod_sha256));
    nm_set(m, "openssl_sha384", sys_func_val(&hlf_mod_sha384));
    nm_set(m, "openssl_sha512", sys_func_val(&hlf_mod_sha512));
    nm_set(m, "openssl_sha3_224", sys_func_val(&hlf_mod_sha3_224));
    nm_set(m, "openssl_sha3_256", sys_func_val(&hlf_mod_sha3_256));
    nm_set(m, "openssl_sha3_384", sys_func_val(&hlf_mod_sha3_384));
    nm_set(m, "openssl_sha3_512", sys_func_val(&hlf_mod_sha3_512));
    nm_set(m, "openssl_shake_128", sys_func_val(&hlf_mod_shake_128));
    nm_set(m, "openssl_shake_256", sys_func_val(&hlf_mod_shake_256));
    nm_set(m, "pbkdf2_hmac", sys_func_val(&hlf_mod_pbkdf2));
    nm_set(m, "scrypt", sys_func_val(&hlf_mod_scrypt));
    nm_set(m, "hmac_new", sys_func_val(&hlf_mod_hmac_new));
    nm_set(m, "hmac_digest", sys_func_val(&hlf_mod_hmac_digest));
    nm_set(m, "compare_digest", sys_func_val(&hlf_mod_compare_digest));
    nm_set(m, "get_fips_mode", sys_func_val(&hlf_mod_get_fips_mode));

    static const char *const candidates[] = {
        "md5", "sha1", "sha224", "sha256", "sha384", "sha512",
        "sha512_224", "sha512_256",
        "sha3_224", "sha3_256", "sha3_384", "sha3_512",
        "shake_128", "shake_256",
        "blake2b", "blake2s", "sm3", "ripemd160", "md5-sha1",
    };
    rt_list *lst = rt_list_new_cap(16);
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
        char lower[64];
        int xof = 0;
        const char *ossl = hl_map_name(candidates[i], lower, sizeof lower, &xof);
        EVP_MD *md = EVP_MD_fetch(NULL, ossl, NULL);
        if (md) {
            EVP_MD_free(md);
            rt_list_append(lst, sys_cstr(candidates[i]));
        }
    }
    nm_set(m, "openssl_md_meth_names", rt_set_from(rt_val_list(lst), 1));
}

void rt_reg_mod__hashlib(void) { rt_native_register("_hashlib", nm_build__hashlib); }
