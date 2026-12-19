/* canopy runtime: native core `_ssl` (CPython 3.15.3 Modules/_ssl.c).
 * Included by rt_core_ssl.c (and rt.c when CANOPY_WITH_SSL is defined).
 * Decoupled via rt_reg_mod__ssl() and EXT_RT_UNITS so programs that never import
 * _ssl / ssl compile zero bytes of this unit and link zero OpenSSL libraries.
 * Plain ISO C11 + OpenSSL 3+/4 APIs (compatible with both OpenSSL 3 and OpenSSL 4). */

#define PY_SSL_CERT_NONE     0
#define PY_SSL_CERT_OPTIONAL 1
#define PY_SSL_CERT_REQUIRED 2

#if OPENSSL_VERSION_NUMBER >= 0x40100000L
#define SSL_ASN1_LEN(s) ASN1_STRING_get_length(s)
#else
#define SSL_ASN1_LEN(s) ASN1_STRING_length(s)
#endif

#define PY_SSL_VERSION_TLS        2
#define PY_SSL_VERSION_TLS_CLIENT 16
#define PY_SSL_VERSION_TLS_SERVER 17

#define PY_PROTO_MINIMUM_SUPPORTED (-2)
#define PY_PROTO_MAXIMUM_SUPPORTED (-1)

#define PY_SSL_ERROR_SSL                1
#define PY_SSL_ERROR_WANT_READ          2
#define PY_SSL_ERROR_WANT_WRITE         3
#define PY_SSL_ERROR_WANT_X509_LOOKUP   4
#define PY_SSL_ERROR_SYSCALL            5
#define PY_SSL_ERROR_ZERO_RETURN        6
#define PY_SSL_ERROR_WANT_CONNECT       7
#define PY_SSL_ERROR_EOF                8
#define PY_SSL_ERROR_INVALID_ERROR_CODE 10

#define PY_SSL_ENCODING_PEM 1
#define PY_SSL_ENCODING_DER 2

static const char *const ssl_default_ciphers =
    "@SECLEVEL=2:ECDH+AESGCM:ECDH+CHACHA20:ECDH+AES:DHE+AES:!aNULL:!eNULL:!aDSS:!SHA1:!AESCCM";

/* ---------- object structs ---------- */

typedef struct {
    rt_obj hdr;
    BIO *bio;
    int eof_written;
} rt_ssl_bio_obj;

typedef struct {
    rt_obj hdr;
    SSL_SESSION *session;
} rt_ssl_session_obj;

typedef struct {
    rt_obj hdr;
    X509 *cert;
} rt_ssl_cert_obj;

typedef struct {
    rt_obj hdr;
    SSL *ssl;
    rt_val ctx_val;
    rt_val sock_val;
    rt_val owner_val;
    rt_val server_hostname;
    rt_val in_bio_val;
    rt_val out_bio_val;
    int server_side;
    int handshake_done;
} rt_ssl_sock_obj;

/* ---------- exception hierarchy ---------- */

static rt_class *ssl_oserr_bases[1] = { &rt_exc_OSError };
static rt_class ssl_error_class;
static rt_class *ssl_err_bases[1] = { &ssl_error_class };
static rt_class *ssl_cert_err_bases[2] = { &ssl_error_class, &rt_exc_ValueError };

static rt_class ssl_error_class = {
    .name = "SSLError",
    .size = sizeof(struct rt_exc),
    .bases = ssl_oserr_bases,
    .nbases = 1,
    .is_exc = 1,
};

static rt_class ssl_zero_return_class = {
    .name = "SSLZeroReturnError",
    .size = sizeof(struct rt_exc),
    .bases = ssl_err_bases,
    .nbases = 1,
    .is_exc = 1,
};

static rt_class ssl_want_read_class = {
    .name = "SSLWantReadError",
    .size = sizeof(struct rt_exc),
    .bases = ssl_err_bases,
    .nbases = 1,
    .is_exc = 1,
};

static rt_class ssl_want_write_class = {
    .name = "SSLWantWriteError",
    .size = sizeof(struct rt_exc),
    .bases = ssl_err_bases,
    .nbases = 1,
    .is_exc = 1,
};

static rt_class ssl_syscall_class = {
    .name = "SSLSyscallError",
    .size = sizeof(struct rt_exc),
    .bases = ssl_err_bases,
    .nbases = 1,
    .is_exc = 1,
};

static rt_class ssl_eof_class = {
    .name = "SSLEOFError",
    .size = sizeof(struct rt_exc),
    .bases = ssl_err_bases,
    .nbases = 1,
    .is_exc = 1,
};

static rt_class ssl_cert_verify_class = {
    .name = "SSLCertVerificationError",
    .size = sizeof(struct rt_exc),
    .bases = ssl_cert_err_bases,
    .nbases = 2,
    .is_exc = 1,
};

static rt_class ssl_sock_class;
static rt_class ssl_bio_class;
static rt_class ssl_session_class;
static rt_class ssl_cert_class;
static int ssl_classes_ready = 0;

static void ssl_init_classes(void);

/* ---------- helpers ---------- */

static int64_t ssl_int_arg(rt_val v)
{
    rt_int iv = 0;
    if (rt_big_to_i64(v, &iv)) return (int64_t)iv;
    if (rt_val_is_big(v)) rt_fail("OverflowError", "Python int too large to convert to C long");
    if (rt_val_is_obj(v)) {
        rt_val idx;
        if (rt_obj_special(v, "__index__", NULL, 0, &idx)) {
            if (rt_big_to_i64(idx, &iv)) return (int64_t)iv;
            if (rt_val_is_big(idx)) rt_fail("OverflowError", "Python int too large to convert to C long");
        }
    }
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
}

static char *ssl_cstr_from_val(rt_val v, size_t *len_out)
{
    rt_str s;
    if (rt_val_is_str(v)) {
        s = *rt_val_str_ptr(v);
        char *buf = malloc((size_t)s.len + 1);
        if (!buf) rt_fail("MemoryError", "out of memory");
        memcpy(buf, s.p, (size_t)s.len);
        buf[s.len] = '\0';
        if (len_out) *len_out = (size_t)s.len;
        return buf;
    }
    if (rt_val_is_bytes(v)) {
        rt_bytes *b = rt_val_bytes_ptr(v);
        char *buf = malloc((size_t)b->len + 1);
        if (!buf) rt_fail("MemoryError", "out of memory");
        memcpy(buf, b->p, (size_t)b->len);
        buf[b->len] = '\0';
        if (len_out) *len_out = (size_t)b->len;
        return buf;
    }
    if (rt_val_is_obj(v)) {
        rt_val p;
        if (rt_obj_special(v, "__fspath__", NULL, 0, &p)) {
            return ssl_cstr_from_val(p, len_out);
        }
    }
    rt_fail_fmt("TypeError", "expected str, bytes or os.PathLike object, not %s", tag_name(v));
}

static void ssl_need_byteslike(rt_val v, const unsigned char **p, int64_t *n)
{
    if (!by_flat(v, p, n)) {
        rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(v));
    }
}

static void ssl_need_writable_buf(rt_val v, unsigned char **p, int64_t *n)
{
    if (rt_val_is_bytearray(v)) {
        *p = rt_val_bytes_ptr(v)->p;
        *n = rt_val_bytes_ptr(v)->len;
        return;
    }
    if (rt_val_is_memview(v)) {
        if (rt_val_bytes_ptr(v)->ro) rt_fail("TypeError", "read() argument 2 must be read-write bytes-like object, not memoryview");
        if (by_strided(v)) by_not_contiguous();
        *p = rt_val_bytes_ptr(v)->p;
        *n = rt_val_bytes_ptr(v)->len;
        return;
    }
    if (rt_ctypes_get_buf) {
        int ro = 1;
        if (rt_ctypes_get_buf(v, p, n, &ro)) {
            if (ro) rt_fail("TypeError", "read() argument 2 must be read-write bytes-like object");
            return;
        }
    }
    rt_fail_fmt("TypeError", "read() argument 2 must be read-write bytes-like object, not %s", tag_name(v));
}

static _Noreturn void ssl_raise_err_full(
    rt_class *cls, int errcode, const char *msg,
    const char *lib, const char *reason,
    int has_verify, long verify_code, const char *verify_msg)
{
    ssl_init_classes();
    rt_val args[2] = { rt_val_int(errcode), sys_cstr(msg ? msg : "SSL error") };
    rt_val exc = exc_new_instance(cls, args, 2);
    rt_raw_setattr(exc, rt_name_c("errno"), rt_val_int(errcode));
    rt_raw_setattr(exc, rt_name_c("strerror"), args[1]);
    rt_raw_setattr(exc, rt_name_c("library"), lib ? sys_cstr(lib) : rt_val_none());
    rt_raw_setattr(exc, rt_name_c("reason"), reason ? sys_cstr(reason) : rt_val_none());
    if (has_verify) {
        rt_raw_setattr(exc, rt_name_c("verify_code"), rt_val_int((int64_t)verify_code));
        rt_raw_setattr(exc, rt_name_c("verify_message"), sys_cstr(verify_msg ? verify_msg : ""));
    }
    rt_raise_val(exc);
}

static _Noreturn void ssl_raise_oserror(int e)
{
    rt_val args[2] = { rt_val_int(e), sys_cstr(strerror(e)) };
    rt_class *cls = &rt_exc_OSError;
#ifdef ENOENT
    if (e == ENOENT) cls = &rt_exc_FileNotFoundError;
#endif
#ifdef EACCES
    if (e == EACCES) cls = &rt_exc_PermissionError;
#endif
    rt_raise_val(exc_new_instance(cls, args, 2));
}

static _Noreturn void ssl_raise_from_openssl(SSL *ssl, int ret, const char *fallback_msg)
{
    unsigned long err = ERR_peek_last_error();
    int ssl_err = ssl ? SSL_get_error(ssl, ret) : SSL_ERROR_SSL;
    if (err == 0) err = ERR_get_error();
    else ERR_clear_error();

    const char *lib = err ? ERR_lib_error_string(err) : NULL;
    const char *reason = err ? ERR_reason_error_string(err) : NULL;
    char reason_upper[128];
    const char *reason_attr = NULL;
    if (reason) {
        size_t i = 0;
        for (; reason[i] && i + 1 < sizeof reason_upper; i++) {
            unsigned char c = (unsigned char)reason[i];
            if (c >= 'a' && c <= 'z') reason_upper[i] = (char)(c - 'a' + 'A');
            else if (c == ' ' || c == '-') reason_upper[i] = '_';
            else reason_upper[i] = (char)c;
        }
        reason_upper[i] = '\0';
        reason_attr = reason_upper;
    }

    char msg[512];
    if (ssl_err == SSL_ERROR_WANT_READ) {
        ssl_raise_err_full(&ssl_want_read_class, PY_SSL_ERROR_WANT_READ,
                           "The operation did not complete (read)", "SSL", "WANT_READ", 0, 0, NULL);
    }
    if (ssl_err == SSL_ERROR_WANT_WRITE) {
        ssl_raise_err_full(&ssl_want_write_class, PY_SSL_ERROR_WANT_WRITE,
                           "The operation did not complete (write)", "SSL", "WANT_WRITE", 0, 0, NULL);
    }
    if (ssl_err == SSL_ERROR_ZERO_RETURN) {
        ssl_raise_err_full(&ssl_zero_return_class, PY_SSL_ERROR_ZERO_RETURN,
                           "TLS/SSL connection has been closed (EOF)", "SSL", "ZERO_RETURN", 0, 0, NULL);
    }
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
    if (err != 0 && ERR_GET_LIB(err) == ERR_LIB_SSL && ERR_GET_REASON(err) == SSL_R_UNEXPECTED_EOF_WHILE_READING) {
        ssl_raise_err_full(&ssl_eof_class, PY_SSL_ERROR_EOF,
                           "[SSL: UNEXPECTED_EOF_WHILE_READING] EOF occurred in violation of protocol",
                           "SSL", "UNEXPECTED_EOF_WHILE_READING", 0, 0, NULL);
    }
#endif
    if (ssl_err == SSL_ERROR_SYSCALL) {
        if (err == 0) {
            if (ret == 0 || errno == 0) {
                ssl_raise_err_full(&ssl_eof_class, PY_SSL_ERROR_EOF,
                                   "EOF occurred in violation of protocol", "SSL", "EOF", 0, 0, NULL);
            }
            ssl_raise_oserror(errno);
        }
        snprintf(msg, sizeof msg, "[%s: %s] %s", lib ? lib : "SSL", reason_attr ? reason_attr : "SYSCALL",
                 reason ? reason : (fallback_msg ? fallback_msg : "syscall error"));
        ssl_raise_err_full(&ssl_syscall_class, PY_SSL_ERROR_SYSCALL, msg, lib, reason_attr, 0, 0, NULL);
    }

    if (ssl != NULL) {
        long vr = SSL_get_verify_result(ssl);
        if (vr != X509_V_OK
#ifdef SSL_R_CERTIFICATE_VERIFY_FAILED
            || (err != 0 && ERR_GET_LIB(err) == ERR_LIB_SSL && ERR_GET_REASON(err) == SSL_R_CERTIFICATE_VERIFY_FAILED)
#endif
        ) {
            const char *vmsg = X509_verify_cert_error_string(vr);
            snprintf(msg, sizeof msg, "[SSL: CERTIFICATE_VERIFY_FAILED] certificate verify failed: %s",
                     vmsg ? vmsg : "unknown");
            ssl_raise_err_full(&ssl_cert_verify_class, PY_SSL_ERROR_SSL, msg,
                               lib ? lib : "SSL", "CERTIFICATE_VERIFY_FAILED", 1, vr, vmsg);
        }
    }

    if (reason) {
        snprintf(msg, sizeof msg, "[%s: %s] %s", lib ? lib : "SSL", reason_attr ? reason_attr : "SSL_ERROR", reason);
    } else {
        snprintf(msg, sizeof msg, "%s", fallback_msg ? fallback_msg : "SSL error");
    }
    ssl_raise_err_full(&ssl_error_class, PY_SSL_ERROR_SSL, msg, lib, reason_attr, 0, 0, NULL);
}

static rt_val ssl_str_from_asn1(const ASN1_STRING *s)
{
    unsigned char *utf8 = NULL;
    int len = ASN1_STRING_to_UTF8(&utf8, s);
    if (len < 0) {
        const unsigned char *p = ASN1_STRING_get0_data(s);
        int n = SSL_ASN1_LEN(s);
        char *buf = rt_alloc((size_t)(n > 0 ? n : 0) + 1);
        if (n > 0) memcpy(buf, p, (size_t)n);
        buf[n > 0 ? n : 0] = '\0';
        return rt_val_str((rt_str){ buf, n > 0 ? (int64_t)n : 0 });
    }
    char *buf = rt_alloc((size_t)len + 1);
    if (len > 0) memcpy(buf, utf8, (size_t)len);
    buf[len] = '\0';
    OPENSSL_free(utf8);
    return rt_val_str((rt_str){ buf, (int64_t)len });
}

static rt_val ssl_tuple_from_list(rt_list *lst)
{
    rt_tuple *t = rt_tuple_new(lst->len);
    for (int64_t i = 0; i < lst->len; i++) {
        t->items[i] = rt_list_get(lst, i);
    }
    return rt_val_tuple(t);
}

static rt_val ssl_decode_x509_name(const X509_NAME *name)
{
    rt_list *rdns = rt_list_new_cap(8);
    int n = X509_NAME_entry_count(name);
    int prev_set = -1;
    rt_list *cur_rdn = NULL;
    for (int i = 0; i < n; i++) {
        const X509_NAME_ENTRY *e = X509_NAME_get_entry(name, i);
        int set = X509_NAME_ENTRY_set(e);
        if (cur_rdn == NULL || set != prev_set) {
            if (cur_rdn != NULL) {
                rt_list_append(rdns, ssl_tuple_from_list(cur_rdn));
            }
            cur_rdn = rt_list_new_cap(2);
            prev_set = set;
        }
        const ASN1_OBJECT *obj = X509_NAME_ENTRY_get_object(e);
        const ASN1_STRING *val = X509_NAME_ENTRY_get_data(e);
        int nid = OBJ_obj2nid(obj);
        const char *kname = (nid != NID_undef) ? OBJ_nid2ln(nid) : NULL;
        char oidbuf[128];
        if (!kname) {
            OBJ_obj2txt(oidbuf, (int)sizeof oidbuf, obj, 1);
            kname = oidbuf;
        }
        rt_tuple *pair = rt_tuple_new(2);
        pair->items[0] = sys_cstr(kname);
        pair->items[1] = ssl_str_from_asn1(val);
        rt_list_append(cur_rdn, rt_val_tuple(pair));
    }
    if (cur_rdn != NULL) {
        rt_list_append(rdns, ssl_tuple_from_list(cur_rdn));
    }
    return ssl_tuple_from_list(rdns);
}

static rt_val ssl_decode_asn1_time(const ASN1_TIME *t)
{
    if (!t) return sys_cstr("");
    BIO *bio = BIO_new(BIO_s_mem());
    if (!bio) rt_fail("MemoryError", "BIO_new failed");
    ASN1_TIME_print(bio, t);
    char *p = NULL;
    long len = BIO_get_mem_data(bio, &p);
    char *buf = rt_alloc((size_t)(len > 0 ? len : 0) + 1);
    if (len > 0 && p) memcpy(buf, p, (size_t)len);
    buf[len > 0 ? len : 0] = '\0';
    BIO_free(bio);
    return rt_val_str((rt_str){ buf, len > 0 ? (int64_t)len : 0 });
}

static rt_val ssl_decode_san(X509 *cert)
{
    GENERAL_NAMES *names = (GENERAL_NAMES *)X509_get_ext_d2i(cert, NID_subject_alt_name, NULL, NULL);
    if (!names) return rt_val_none();
    int n = sk_GENERAL_NAME_num(names);
    rt_list *lst = rt_list_new_cap(n > 0 ? n : 1);
    for (int i = 0; i < n; i++) {
        GENERAL_NAME *gn = sk_GENERAL_NAME_value(names, i);
        rt_tuple *pair = rt_tuple_new(2);
        switch (gn->type) {
        case GEN_DNS:
            pair->items[0] = sys_cstr("DNS");
            pair->items[1] = ssl_str_from_asn1(gn->d.dNSName);
            rt_list_append(lst, rt_val_tuple(pair));
            break;
        case GEN_EMAIL:
            pair->items[0] = sys_cstr("email");
            pair->items[1] = ssl_str_from_asn1(gn->d.rfc822Name);
            rt_list_append(lst, rt_val_tuple(pair));
            break;
        case GEN_URI:
            pair->items[0] = sys_cstr("URI");
            pair->items[1] = ssl_str_from_asn1(gn->d.uniformResourceIdentifier);
            rt_list_append(lst, rt_val_tuple(pair));
            break;
        case GEN_DIRNAME:
            pair->items[0] = sys_cstr("DirName");
            pair->items[1] = ssl_decode_x509_name(gn->d.directoryName);
            rt_list_append(lst, rt_val_tuple(pair));
            break;
        case GEN_IPADD: {
            const unsigned char *ip = ASN1_STRING_get0_data(gn->d.iPAddress);
            int iplen = SSL_ASN1_LEN(gn->d.iPAddress);
            char ipbuf[128];
            ipbuf[0] = '\0';
#if defined(__unix__) || defined(__APPLE__)
            if (iplen == 4) {
                inet_ntop(AF_INET, ip, ipbuf, sizeof ipbuf);
            } else if (iplen == 16) {
                inet_ntop(AF_INET6, ip, ipbuf, sizeof ipbuf);
            }
#endif
            pair->items[0] = sys_cstr("IP Address");
            pair->items[1] = sys_cstr(ipbuf);
            rt_list_append(lst, rt_val_tuple(pair));
            break;
        }
        case GEN_RID: {
            char oidbuf[128];
            OBJ_obj2txt(oidbuf, (int)sizeof oidbuf, gn->d.registeredID, 1);
            pair->items[0] = sys_cstr("Registered ID");
            pair->items[1] = sys_cstr(oidbuf);
            rt_list_append(lst, rt_val_tuple(pair));
            break;
        }
        default:
            break;
        }
    }
    GENERAL_NAMES_free(names);
    if (lst->len == 0) return rt_val_none();
    return ssl_tuple_from_list(lst);
}

static rt_val ssl_decode_certificate(X509 *cert)
{
    rt_dict *d = rt_dict_new();
    dict_set_raw(d, sys_cstr("subject"), ssl_decode_x509_name(X509_get_subject_name(cert)));
    dict_set_raw(d, sys_cstr("issuer"), ssl_decode_x509_name(X509_get_issuer_name(cert)));
    dict_set_raw(d, sys_cstr("version"), rt_val_int((int64_t)(X509_get_version(cert) + 1)));

    const ASN1_INTEGER *serial = X509_get0_serialNumber(cert);
    if (serial) {
        BIGNUM *bn = ASN1_INTEGER_to_BN(serial, NULL);
        if (bn) {
            char *hex = BN_bn2hex(bn);
            if (hex) {
                dict_set_raw(d, sys_cstr("serialNumber"), sys_cstr(hex));
                OPENSSL_free(hex);
            }
            BN_free(bn);
        }
    }

    dict_set_raw(d, sys_cstr("notBefore"), ssl_decode_asn1_time(X509_get0_notBefore(cert)));
    dict_set_raw(d, sys_cstr("notAfter"), ssl_decode_asn1_time(X509_get0_notAfter(cert)));

    rt_val san = ssl_decode_san(cert);
    if (!rt_val_is_none(san)) {
        dict_set_raw(d, sys_cstr("subjectAltName"), san);
    }

    AUTHORITY_INFO_ACCESS *aia = (AUTHORITY_INFO_ACCESS *)X509_get_ext_d2i(cert, NID_info_access, NULL, NULL);
    if (aia) {
        rt_list *ocsp = rt_list_new_cap(2);
        rt_list *caiss = rt_list_new_cap(2);
        int n = sk_ACCESS_DESCRIPTION_num(aia);
        for (int i = 0; i < n; i++) {
            ACCESS_DESCRIPTION *ad = sk_ACCESS_DESCRIPTION_value(aia, i);
            int nid = OBJ_obj2nid(ad->method);
            if (ad->location && ad->location->type == GEN_URI) {
                if (nid == NID_ad_OCSP) rt_list_append(ocsp, ssl_str_from_asn1(ad->location->d.uniformResourceIdentifier));
                else if (nid == NID_ad_ca_issuers) rt_list_append(caiss, ssl_str_from_asn1(ad->location->d.uniformResourceIdentifier));
            }
        }
        if (ocsp->len > 0) dict_set_raw(d, sys_cstr("OCSP"), ssl_tuple_from_list(ocsp));
        if (caiss->len > 0) dict_set_raw(d, sys_cstr("caIssuers"), ssl_tuple_from_list(caiss));
        AUTHORITY_INFO_ACCESS_free(aia);
    }

    STACK_OF(DIST_POINT) *dps = (STACK_OF(DIST_POINT) *)X509_get_ext_d2i(cert, NID_crl_distribution_points, NULL, NULL);
    if (dps) {
        rt_list *crls = rt_list_new_cap(2);
        int n = sk_DIST_POINT_num(dps);
        for (int i = 0; i < n; i++) {
            DIST_POINT *dp = sk_DIST_POINT_value(dps, i);
            if (dp->distpoint && dp->distpoint->type == 0 && dp->distpoint->name.fullname) {
                GENERAL_NAMES *gns = dp->distpoint->name.fullname;
                int m = sk_GENERAL_NAME_num(gns);
                for (int j = 0; j < m; j++) {
                    GENERAL_NAME *gn = sk_GENERAL_NAME_value(gns, j);
                    if (gn->type == GEN_URI) {
                        rt_list_append(crls, ssl_str_from_asn1(gn->d.uniformResourceIdentifier));
                    }
                }
            }
        }
        if (crls->len > 0) dict_set_raw(d, sys_cstr("crlDistributionPoints"), ssl_tuple_from_list(crls));
        sk_DIST_POINT_pop_free(dps, DIST_POINT_free);
    }

    return rt_val_dict(d);
}

static rt_val ssl_cert_to_der(X509 *cert)
{
    int len = i2d_X509(cert, NULL);
    if (len < 0) ssl_raise_from_openssl(NULL, 0, "i2d_X509 failed");
    unsigned char *buf = malloc((size_t)len);
    if (!buf) rt_fail("MemoryError", "out of memory");
    unsigned char *p = buf;
    i2d_X509(cert, &p);
    rt_val res = rt_bytes_from(buf, (int64_t)len);
    free(buf);
    return res;
}

/* ---------- MemoryBIO ---------- */

static rt_ssl_bio_obj *ssl_bio_self(rt_val *a, int64_t n, const char *meth)
{
    if (n >= 1 && rt_val_is_obj(a[0]) && rt_val_obj_ptr(a[0])->cls == &ssl_bio_class) {
        return (rt_ssl_bio_obj *)rt_val_obj_ptr(a[0]);
    }
    rt_fail_fmt("TypeError", "descriptor '%s' for '_ssl.MemoryBIO' objects doesn't apply to a '%s' object",
                meth, n < 1 ? "NoneType" : tag_name(a[0]));
}

static rt_val ssl_bio_init(rt_val *a, int64_t n)
{
    rt_ssl_bio_obj *o = ssl_bio_self(a, n, "__init__");
    if (n != 1) rt_fail("TypeError", "MemoryBIO() takes no arguments");
    if (o->bio) BIO_free(o->bio);
    o->bio = BIO_new(BIO_s_mem());
    if (!o->bio) rt_fail("MemoryError", "BIO_new failed");
    BIO_set_mem_eof_return(o->bio, -1);
    o->eof_written = 0;
    return rt_val_none();
}

static rt_val ssl_bio_del(rt_val *a, int64_t n)
{
    if (n >= 1 && rt_val_is_obj(a[0])) {
        rt_ssl_bio_obj *o = (rt_ssl_bio_obj *)rt_val_obj_ptr(a[0]);
        if (o->bio) { BIO_free(o->bio); o->bio = NULL; }
    }
    return rt_val_none();
}

static rt_val ssl_bio_pending(rt_val *a, int64_t n)
{
    rt_ssl_bio_obj *o = ssl_bio_self(a, n, "pending");
    return rt_val_int(o->bio ? (int64_t)BIO_ctrl_pending(o->bio) : 0);
}

static rt_val ssl_bio_eof(rt_val *a, int64_t n)
{
    rt_ssl_bio_obj *o = ssl_bio_self(a, n, "eof");
    int is_eof = (o->eof_written && (!o->bio || BIO_ctrl_pending(o->bio) == 0));
    return rt_val_bool(is_eof != 0);
}

static rt_val ssl_bio_read(rt_val *a, int64_t n)
{
    rt_ssl_bio_obj *o = ssl_bio_self(a, n, "read");
    int64_t size = (n >= 2 && !rt_val_is_none(a[1])) ? ssl_int_arg(a[1]) : -1;
    if (!o->bio) return rt_bytes_from(NULL, 0);
    size_t avail = BIO_ctrl_pending(o->bio);
    size_t to_read = avail;
    if (size >= 0 && (size_t)size < to_read) to_read = (size_t)size;
    if (to_read == 0) return rt_bytes_from(NULL, 0);
    if (to_read > (size_t)INT_MAX) to_read = (size_t)INT_MAX;
    unsigned char *buf = malloc(to_read);
    if (!buf) rt_fail("MemoryError", "out of memory");
    int got = BIO_read(o->bio, buf, (int)to_read);
    rt_val res = (got > 0) ? rt_bytes_from(buf, (int64_t)got) : rt_bytes_from(NULL, 0);
    free(buf);
    return res;
}

static rt_val ssl_bio_write(rt_val *a, int64_t n)
{
    rt_ssl_bio_obj *o = ssl_bio_self(a, n, "write");
    if (n != 2) rt_fail("TypeError", "write() takes exactly one argument");
    if (o->eof_written) {
        ssl_raise_err_full(&ssl_error_class, PY_SSL_ERROR_SSL,
                           "cannot write() after write_eof()", "SSL", "EOF_WRITTEN", 0, 0, NULL);
    }
    const unsigned char *p = NULL;
    int64_t len = 0;
    ssl_need_byteslike(a[1], &p, &len);
    if (len == 0) return rt_val_int(0);
    if (len > (int64_t)INT_MAX) len = (int64_t)INT_MAX;
    int written = BIO_write(o->bio, p, (int)len);
    if (written < 0) ssl_raise_from_openssl(NULL, written, "BIO_write failed");
    return rt_val_int((int64_t)written);
}

static rt_val ssl_bio_write_eof(rt_val *a, int64_t n)
{
    rt_ssl_bio_obj *o = ssl_bio_self(a, n, "write_eof");
    if (n != 1) rt_fail("TypeError", "write_eof() takes no arguments");
    o->eof_written = 1;
    if (o->bio) BIO_set_mem_eof_return(o->bio, 0);
    return rt_val_none();
}

/* ---------- SSLSession ---------- */

static rt_ssl_session_obj *ssl_sess_self(rt_val *a, int64_t n, const char *meth)
{
    if (n >= 1 && rt_val_is_obj(a[0]) && rt_val_obj_ptr(a[0])->cls == &ssl_session_class) {
        return (rt_ssl_session_obj *)rt_val_obj_ptr(a[0]);
    }
    rt_fail_fmt("TypeError", "descriptor '%s' for '_ssl.SSLSession' objects doesn't apply to a '%s' object",
                meth, n < 1 ? "NoneType" : tag_name(a[0]));
}

static rt_val ssl_sess_del(rt_val *a, int64_t n)
{
    if (n >= 1 && rt_val_is_obj(a[0])) {
        rt_ssl_session_obj *o = (rt_ssl_session_obj *)rt_val_obj_ptr(a[0]);
        if (o->session) { SSL_SESSION_free(o->session); o->session = NULL; }
    }
    return rt_val_none();
}

static rt_val ssl_sess_id(rt_val *a, int64_t n)
{
    rt_ssl_session_obj *o = ssl_sess_self(a, n, "id");
    unsigned int len = 0;
    const unsigned char *id = o->session ? SSL_SESSION_get_id(o->session, &len) : NULL;
    return rt_bytes_from(id, (int64_t)len);
}

static rt_val ssl_sess_time(rt_val *a, int64_t n)
{
    rt_ssl_session_obj *o = ssl_sess_self(a, n, "time");
    if (!o->session) return rt_val_int(0);
#if OPENSSL_VERSION_NUMBER >= 0x30300000L
    return rt_val_int((int64_t)SSL_SESSION_get_time_ex(o->session));
#else
    return rt_val_int((int64_t)SSL_SESSION_get_time(o->session));
#endif
}

static rt_val ssl_sess_timeout(rt_val *a, int64_t n)
{
    rt_ssl_session_obj *o = ssl_sess_self(a, n, "timeout");
    return rt_val_int(o->session ? (int64_t)SSL_SESSION_get_timeout(o->session) : 0);
}

static rt_val ssl_sess_ticket_lifetime_hint(rt_val *a, int64_t n)
{
    rt_ssl_session_obj *o = ssl_sess_self(a, n, "ticket_lifetime_hint");
    return rt_val_int(o->session ? (int64_t)SSL_SESSION_get_ticket_lifetime_hint(o->session) : 0);
}

static rt_val ssl_sess_has_ticket(rt_val *a, int64_t n)
{
    rt_ssl_session_obj *o = ssl_sess_self(a, n, "has_ticket");
    return rt_val_bool(o->session && SSL_SESSION_has_ticket(o->session) != 0);
}

static rt_val ssl_sess_eq(rt_val *a, int64_t n)
{
    rt_ssl_session_obj *o = ssl_sess_self(a, n, "__eq__");
    if (n != 2 || !rt_val_is_obj(a[1]) || rt_val_obj_ptr(a[1])->cls != &ssl_session_class) {
        return rt_val_bool(false);
    }
    rt_ssl_session_obj *b = (rt_ssl_session_obj *)rt_val_obj_ptr(a[1]);
    if (!o->session || !b->session) return rt_val_bool(o->session == b->session);
    unsigned int la = 0, lb = 0;
    const unsigned char *ida = SSL_SESSION_get_id(o->session, &la);
    const unsigned char *idb = SSL_SESSION_get_id(b->session, &lb);
    return rt_val_bool(la == lb && (la == 0 || memcmp(ida, idb, la) == 0));
}

/* ---------- Certificate ---------- */

static rt_ssl_cert_obj *ssl_cert_self(rt_val *a, int64_t n, const char *meth)
{
    if (n >= 1 && rt_val_is_obj(a[0]) && rt_val_obj_ptr(a[0])->cls == &ssl_cert_class) {
        return (rt_ssl_cert_obj *)rt_val_obj_ptr(a[0]);
    }
    rt_fail_fmt("TypeError", "descriptor '%s' for '_ssl.Certificate' objects doesn't apply to a '%s' object",
                meth, n < 1 ? "NoneType" : tag_name(a[0]));
}

static rt_val ssl_cert_del(rt_val *a, int64_t n)
{
    if (n >= 1 && rt_val_is_obj(a[0])) {
        rt_ssl_cert_obj *o = (rt_ssl_cert_obj *)rt_val_obj_ptr(a[0]);
        if (o->cert) { X509_free(o->cert); o->cert = NULL; }
    }
    return rt_val_none();
}

static rt_val ssl_cert_public_bytes(rt_val *a, int64_t n)
{
    rt_ssl_cert_obj *o = ssl_cert_self(a, n, "public_bytes");
    int64_t fmt = (n >= 2) ? ssl_int_arg(a[1]) : PY_SSL_ENCODING_PEM;
    if (!o->cert) rt_fail("ValueError", "empty certificate");
    if (fmt == PY_SSL_ENCODING_DER) {
        return ssl_cert_to_der(o->cert);
    }
    if (fmt == PY_SSL_ENCODING_PEM) {
        BIO *bio = BIO_new(BIO_s_mem());
        if (!bio) rt_fail("MemoryError", "BIO_new failed");
        if (PEM_write_bio_X509(bio, o->cert) != 1) {
            BIO_free(bio);
            ssl_raise_from_openssl(NULL, 0, "PEM_write_bio_X509 failed");
        }
        char *p = NULL;
        long len = BIO_get_mem_data(bio, &p);
        char *buf = rt_alloc((size_t)(len > 0 ? len : 0) + 1);
        if (len > 0 && p) memcpy(buf, p, (size_t)len);
        buf[len > 0 ? len : 0] = '\0';
        BIO_free(bio);
        return rt_val_str((rt_str){ buf, len > 0 ? (int64_t)len : 0 });
    }
    rt_fail("ValueError", "Unsupported format");
}

static rt_val ssl_cert_get_info(rt_val *a, int64_t n)
{
    rt_ssl_cert_obj *o = ssl_cert_self(a, n, "get_info");
    if (!o->cert) rt_fail("ValueError", "empty certificate");
    return ssl_decode_certificate(o->cert);
}

/* ---------- _SSLContext ---------- */

static int ssl_is_ctx_obj(rt_val v)
{
    if (!rt_val_is_obj(v)) return 0;
    rt_class *c = rt_val_obj_ptr(v)->cls;
    return rt_class_is_subclass(c, &rt_nc__ssl__SSLContext);
}

static rt_ssl_ctx_obj *ssl_ctx_self(rt_val *a, int64_t n, const char *meth)
{
    if (n >= 1 && ssl_is_ctx_obj(a[0])) {
        return (rt_ssl_ctx_obj *)rt_val_obj_ptr(a[0]);
    }
    rt_fail_fmt("TypeError", "descriptor '%s' for '_ssl._SSLContext' objects doesn't apply to a '%s' object",
                meth, n < 1 ? "NoneType" : tag_name(a[0]));
}

static int ssl_alpn_select_cb(SSL *ssl, const unsigned char **out, unsigned char *outlen,
                              const unsigned char *in, unsigned int inlen, void *arg)
{
    (void)ssl;
    rt_ssl_ctx_obj *ctx = (rt_ssl_ctx_obj *)arg;
    if (!ctx || !ctx->alpn_protos || ctx->alpn_protos_len == 0) {
        return SSL_TLSEXT_ERR_NOACK;
    }
    unsigned char *sel = NULL;
    unsigned char sellen = 0;
    if (SSL_select_next_proto(&sel, &sellen, ctx->alpn_protos, (unsigned int)ctx->alpn_protos_len, in, inlen)
        != OPENSSL_NPN_NEGOTIATED) {
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    }
    *out = sel;
    *outlen = sellen;
    return SSL_TLSEXT_ERR_OK;
}

static void ssl_keylog_cb(const SSL *ssl, const char *line)
{
    SSL_CTX *sctx = SSL_get_SSL_CTX(ssl);
    if (!sctx) return;
    rt_ssl_ctx_obj *ctx = (rt_ssl_ctx_obj *)SSL_CTX_get_app_data(sctx);
    if (!ctx || !ctx->keylog_bio) return;
    FILE *fp = (FILE *)ctx->keylog_bio;
    fputs(line, fp);
    fputc('\n', fp);
    fflush(fp);
}

static int ssl_sni_cb(SSL *ssl, int *al, void *arg)
{
    rt_ssl_ctx_obj *ctx = (rt_ssl_ctx_obj *)arg;
    if (!ctx || rt_val_is_none(ctx->sni_callback)) return SSL_TLSEXT_ERR_OK;
    rt_ssl_sock_obj *so = (rt_ssl_sock_obj *)SSL_get_app_data(ssl);
    const char *sname = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
    rt_val argv[3] = {
        so ? (!rt_val_is_none(so->owner_val) ? so->owner_val : rt_val_obj(&so->hdr)) : rt_val_none(),
        sname ? sys_cstr(sname) : rt_val_none(),
        rt_val_obj(&ctx->hdr),
    };
    rt_val ret = rt_val_call(ctx->sni_callback, argv, 3);
    if (rt_val_is_none(ret)) return SSL_TLSEXT_ERR_OK;
    if (rt_val_is_int(ret)) {
        *al = (int)rt_val_i48(ret);
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

static rt_val ssl_ctx_new(rt_val *a, int64_t n)
{
    ssl_init_classes();
    if (n < 1 || !rt_val_is_class(a[0])) {
        rt_fail("TypeError", "_SSLContext.__new__(X): X is not a type object");
    }
    rt_class *cls = rt_val_class_ptr(a[0]);
    if (!rt_class_is_subclass(cls, &rt_nc__ssl__SSLContext)) {
        rt_fail("TypeError", "_SSLContext.__new__(X): X is not a subtype of _SSLContext");
    }
    int64_t proto = (n >= 2) ? ssl_int_arg(a[1]) : PY_SSL_VERSION_TLS;
    const SSL_METHOD *method = NULL;
    if (proto == PY_SSL_VERSION_TLS) method = TLS_method();
    else if (proto == PY_SSL_VERSION_TLS_CLIENT) method = TLS_client_method();
    else if (proto == PY_SSL_VERSION_TLS_SERVER) method = TLS_server_method();
    else rt_fail("ValueError", "invalid protocol version");

    SSL_CTX *sctx = SSL_CTX_new(method);
    if (!sctx) ssl_raise_from_openssl(NULL, 0, "SSL_CTX_new failed");

    SSL_CTX_set_options(sctx,
        SSL_OP_ALL | SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3 |
        SSL_OP_NO_COMPRESSION | SSL_OP_CIPHER_SERVER_PREFERENCE |
        SSL_OP_SINGLE_DH_USE | SSL_OP_SINGLE_ECDH_USE);
    X509_VERIFY_PARAM_set_flags(SSL_CTX_get0_param(sctx), X509_V_FLAG_TRUSTED_FIRST);
    SSL_CTX_set_cipher_list(sctx, ssl_default_ciphers);
    SSL_CTX_set_mode(sctx, SSL_MODE_AUTO_RETRY | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

    size_t sz = cls->size >= sizeof(rt_ssl_ctx_obj) ? cls->size : sizeof(rt_ssl_ctx_obj);
    rt_ssl_ctx_obj *o = (rt_ssl_ctx_obj *)rt_obj_new(cls, sz);
    o->ssl_ctx = sctx;
    o->protocol = (int)proto;
    o->host_flags = X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS;
    o->sni_callback = rt_val_none();
    o->msg_callback = rt_val_none();
    o->keylog_filename = rt_val_none();
    o->keylog_bio = NULL;
    o->alpn_protos = NULL;
    o->alpn_protos_len = 0;
    o->post_handshake_auth = 0;

    if (proto == PY_SSL_VERSION_TLS_CLIENT) {
        o->check_hostname = 1;
        SSL_CTX_set_verify(sctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);
        SSL_CTX_set_min_proto_version(sctx, TLS1_2_VERSION);
    } else {
        o->check_hostname = 0;
        SSL_CTX_set_verify(sctx, SSL_VERIFY_NONE, NULL);
    }
    SSL_CTX_set_app_data(sctx, o);
    return rt_val_obj(&o->hdr);
}

static rt_val ssl_ctx_del(rt_val *a, int64_t n)
{
    if (n >= 1 && ssl_is_ctx_obj(a[0])) {
        rt_ssl_ctx_obj *o = (rt_ssl_ctx_obj *)rt_val_obj_ptr(a[0]);
        if (o->ssl_ctx) {
            SSL_CTX_set_app_data((SSL_CTX *)o->ssl_ctx, NULL);
            SSL_CTX_free((SSL_CTX *)o->ssl_ctx);
            o->ssl_ctx = NULL;
        }
        if (o->alpn_protos) { free(o->alpn_protos); o->alpn_protos = NULL; o->alpn_protos_len = 0; }
        if (o->keylog_bio) { fclose((FILE *)o->keylog_bio); o->keylog_bio = NULL; }
    }
    return rt_val_none();
}

static rt_val ssl_ctx_get_protocol(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "protocol");
    return rt_val_int(o->protocol);
}

static rt_val ssl_ctx_get_verify_mode(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "verify_mode");
    int mode = SSL_CTX_get_verify_mode((SSL_CTX *)o->ssl_ctx);
    if (mode == SSL_VERIFY_NONE) return rt_val_int(PY_SSL_CERT_NONE);
    if (mode == SSL_VERIFY_PEER) return rt_val_int(PY_SSL_CERT_OPTIONAL);
    return rt_val_int(PY_SSL_CERT_REQUIRED);
}

static rt_val ssl_ctx_set_verify_mode(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "verify_mode");
    int64_t v = ssl_int_arg(a[1]);
    int mode = 0;
    if (v == PY_SSL_CERT_NONE) {
        if (o->check_hostname) {
            rt_fail("ValueError", "Cannot set verify_mode to CERT_NONE when check_hostname is enabled.");
        }
        mode = SSL_VERIFY_NONE;
    } else if (v == PY_SSL_CERT_OPTIONAL) {
        mode = SSL_VERIFY_PEER;
    } else if (v == PY_SSL_CERT_REQUIRED) {
        mode = SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT;
    } else {
        rt_fail("ValueError", "invalid value for verify_mode");
    }
    SSL_CTX_set_verify((SSL_CTX *)o->ssl_ctx, mode, NULL);
    return rt_val_none();
}

static rt_val ssl_ctx_get_check_hostname(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "check_hostname");
    return rt_val_bool(o->check_hostname != 0);
}

static rt_val ssl_ctx_set_check_hostname(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "check_hostname");
    int truth = rt_val_truthy(a[1]) ? 1 : 0;
    if (truth && SSL_CTX_get_verify_mode((SSL_CTX *)o->ssl_ctx) == SSL_VERIFY_NONE) {
        SSL_CTX_set_verify((SSL_CTX *)o->ssl_ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);
    }
    o->check_hostname = truth;
    return rt_val_none();
}

static rt_val ssl_ctx_get_options(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "options");
    uint64_t opts = (uint64_t)SSL_CTX_get_options((SSL_CTX *)o->ssl_ctx);
    return rt_val_int((int64_t)opts);
}

static rt_val ssl_ctx_set_options(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "options");
    uint64_t new_opts = (uint64_t)ssl_int_arg(a[1]);
    SSL_CTX *ctx = (SSL_CTX *)o->ssl_ctx;
    uint64_t cur = (uint64_t)SSL_CTX_get_options(ctx);
    uint64_t clear = cur & ~new_opts;
    uint64_t set = new_opts & ~cur;
    if (clear) SSL_CTX_clear_options(ctx, clear);
    if (set) SSL_CTX_set_options(ctx, set);
    return rt_val_none();
}

static rt_val ssl_ctx_get_verify_flags(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "verify_flags");
    unsigned long fl = X509_VERIFY_PARAM_get_flags(SSL_CTX_get0_param((SSL_CTX *)o->ssl_ctx));
    return rt_val_int((int64_t)fl);
}

static rt_val ssl_ctx_set_verify_flags(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "verify_flags");
    unsigned long new_fl = (unsigned long)ssl_int_arg(a[1]);
    X509_VERIFY_PARAM *param = SSL_CTX_get0_param((SSL_CTX *)o->ssl_ctx);
    unsigned long cur = X509_VERIFY_PARAM_get_flags(param);
    unsigned long clear = cur & ~new_fl;
    unsigned long set = new_fl & ~cur;
    if (clear) X509_VERIFY_PARAM_clear_flags(param, clear);
    if (set) X509_VERIFY_PARAM_set_flags(param, set);
    return rt_val_none();
}

static rt_val ssl_ctx_get_min_version(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "minimum_version");
    long v = SSL_CTX_get_min_proto_version((SSL_CTX *)o->ssl_ctx);
    if (v == 0) return rt_val_int(PY_PROTO_MINIMUM_SUPPORTED);
    return rt_val_int((int64_t)v);
}

static rt_val ssl_ctx_set_min_version(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "minimum_version");
    int64_t v = ssl_int_arg(a[1]);
    long ov = (v == PY_PROTO_MINIMUM_SUPPORTED) ? 0 : (v == PY_PROTO_MAXIMUM_SUPPORTED ? TLS1_3_VERSION : (long)v);
    if (SSL_CTX_set_min_proto_version((SSL_CTX *)o->ssl_ctx, ov) != 1) {
        rt_fail("ValueError", "Unsupported protocol version");
    }
    return rt_val_none();
}

static rt_val ssl_ctx_get_max_version(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "maximum_version");
    long v = SSL_CTX_get_max_proto_version((SSL_CTX *)o->ssl_ctx);
    if (v == 0) return rt_val_int(PY_PROTO_MAXIMUM_SUPPORTED);
    return rt_val_int((int64_t)v);
}

static rt_val ssl_ctx_set_max_version(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "maximum_version");
    int64_t v = ssl_int_arg(a[1]);
    long ov = (v == PY_PROTO_MAXIMUM_SUPPORTED) ? 0 : (v == PY_PROTO_MINIMUM_SUPPORTED ? SSL3_VERSION : (long)v);
    if (SSL_CTX_set_max_proto_version((SSL_CTX *)o->ssl_ctx, ov) != 1) {
        rt_fail("ValueError", "Unsupported protocol version");
    }
    return rt_val_none();
}

static rt_val ssl_ctx_get_host_flags(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "_host_flags");
    return rt_val_int((int64_t)o->host_flags);
}

static rt_val ssl_ctx_set_host_flags(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "_host_flags");
    o->host_flags = (unsigned int)ssl_int_arg(a[1]);
    return rt_val_none();
}

static rt_val ssl_ctx_get_sni_callback(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "sni_callback");
    return o->sni_callback;
}

static rt_val ssl_ctx_set_sni_callback(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "sni_callback");
    if (rt_val_is_none(a[1])) {
        o->sni_callback = rt_val_none();
        SSL_CTX_set_tlsext_servername_callback((SSL_CTX *)o->ssl_ctx, NULL);
        SSL_CTX_set_tlsext_servername_arg((SSL_CTX *)o->ssl_ctx, NULL);
    } else {
        o->sni_callback = a[1];
        SSL_CTX_set_tlsext_servername_callback((SSL_CTX *)o->ssl_ctx, ssl_sni_cb);
        SSL_CTX_set_tlsext_servername_arg((SSL_CTX *)o->ssl_ctx, o);
    }
    return rt_val_none();
}

static rt_val ssl_ctx_get_msg_callback(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "_msg_callback");
    return o->msg_callback;
}

static rt_val ssl_ctx_set_msg_callback(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "_msg_callback");
    o->msg_callback = a[1];
    return rt_val_none();
}

static rt_val ssl_ctx_get_keylog(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "keylog_filename");
    return o->keylog_filename;
}

static rt_val ssl_ctx_set_keylog(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "keylog_filename");
    if (o->keylog_bio) {
        fclose((FILE *)o->keylog_bio);
        o->keylog_bio = NULL;
    }
    SSL_CTX_set_keylog_callback((SSL_CTX *)o->ssl_ctx, NULL);
    if (rt_val_is_none(a[1])) {
        o->keylog_filename = rt_val_none();
        return rt_val_none();
    }
    char *path = ssl_cstr_from_val(a[1], NULL);
    FILE *fp = fopen(path, "a");
    free(path);
    if (!fp) ssl_raise_oserror(errno);
    o->keylog_bio = fp;
    o->keylog_filename = a[1];
    SSL_CTX_set_keylog_callback((SSL_CTX *)o->ssl_ctx, ssl_keylog_cb);
    return rt_val_none();
}

static rt_val ssl_ctx_get_pha(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "post_handshake_auth");
    return rt_val_bool(o->post_handshake_auth != 0);
}

static rt_val ssl_ctx_set_pha(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "post_handshake_auth");
    int v = rt_val_truthy(a[1]) ? 1 : 0;
    o->post_handshake_auth = v;
    SSL_CTX_set_post_handshake_auth((SSL_CTX *)o->ssl_ctx, v);
    return rt_val_none();
}

static rt_val ssl_ctx_get_num_tickets(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "num_tickets");
    return rt_val_int((int64_t)SSL_CTX_get_num_tickets((SSL_CTX *)o->ssl_ctx));
}

static rt_val ssl_ctx_set_num_tickets(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "num_tickets");
    int64_t num = ssl_int_arg(a[1]);
    if (num < 0) rt_fail("ValueError", "must be non-negative");
    if (SSL_CTX_set_num_tickets((SSL_CTX *)o->ssl_ctx, (size_t)num) != 1) {
        rt_fail("ValueError", "failed to set num_tickets");
    }
    return rt_val_none();
}

static rt_val ssl_ctx_get_sec_level(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "security_level");
    return rt_val_int((int64_t)SSL_CTX_get_security_level((SSL_CTX *)o->ssl_ctx));
}

typedef struct {
    char *pw;
    size_t len;
} ssl_pw_ud;

static int ssl_pw_cb(char *buf, int size, int rwflag, void *userdata)
{
    (void)rwflag;
    ssl_pw_ud *ud = (ssl_pw_ud *)userdata;
    if (!ud || !ud->pw) return 0;
    int copy = (ud->len < (size_t)size) ? (int)ud->len : size;
    memcpy(buf, ud->pw, (size_t)copy);
    return copy;
}

static rt_val ssl_ctx_load_cert_chain(rt_val *a, int64_t n)
{
    /* (self, certfile, keyfile=None, password=None) */
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "load_cert_chain");
    if (n < 2) rt_fail("TypeError", "load_cert_chain() missing required argument 'certfile'");
    char *certfile = ssl_cstr_from_val(a[1], NULL);
    char *keyfile = (n >= 3 && !rt_val_is_none(a[2])) ? ssl_cstr_from_val(a[2], NULL) : NULL;
    rt_val pw_val = (n >= 4) ? a[3] : rt_val_none();

    ssl_pw_ud ud = { NULL, 0 };
    SSL_CTX *ctx = (SSL_CTX *)o->ssl_ctx;
    pem_password_cb *orig_cb = SSL_CTX_get_default_passwd_cb(ctx);
    void *orig_ud = SSL_CTX_get_default_passwd_cb_userdata(ctx);

    if (!rt_val_is_none(pw_val)) {
        if (!rt_val_is_str(pw_val) && !RT_BYTESLIKE_P(pw_val)) {
            pw_val = rt_val_call(pw_val, NULL, 0);
        }
        ud.pw = ssl_cstr_from_val(pw_val, &ud.len);
        SSL_CTX_set_default_passwd_cb(ctx, ssl_pw_cb);
        SSL_CTX_set_default_passwd_cb_userdata(ctx, &ud);
    }

#if defined(__unix__) || defined(__APPLE__)
    {
        struct stat st;
        if (stat(certfile, &st) != 0) {
            int e = errno;
            free(certfile); free(keyfile); free(ud.pw);
            SSL_CTX_set_default_passwd_cb(ctx, orig_cb);
            SSL_CTX_set_default_passwd_cb_userdata(ctx, orig_ud);
            ssl_raise_oserror(e);
        }
        if (keyfile && stat(keyfile, &st) != 0) {
            int e = errno;
            free(certfile); free(keyfile); free(ud.pw);
            SSL_CTX_set_default_passwd_cb(ctx, orig_cb);
            SSL_CTX_set_default_passwd_cb_userdata(ctx, orig_ud);
            ssl_raise_oserror(e);
        }
    }
#endif

    ERR_clear_error();
    int r1 = SSL_CTX_use_certificate_chain_file(ctx, certfile);
    int r2 = (r1 == 1) ? SSL_CTX_use_PrivateKey_file(ctx, keyfile ? keyfile : certfile, SSL_FILETYPE_PEM) : 0;
    int r3 = (r2 == 1) ? SSL_CTX_check_private_key(ctx) : 0;

    SSL_CTX_set_default_passwd_cb(ctx, orig_cb);
    SSL_CTX_set_default_passwd_cb_userdata(ctx, orig_ud);
    free(certfile);
    free(keyfile);
    free(ud.pw);

    if (r1 != 1 || r2 != 1 || r3 != 1) {
        ssl_raise_from_openssl(NULL, 0, "load_cert_chain failed");
    }
    return rt_val_none();
}

static rt_val ssl_ctx_load_verify_locations(rt_val *a, int64_t n)
{
    /* (self, cafile=None, capath=None, cadata=None) */
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "load_verify_locations");
    rt_val cafile_v = (n >= 2) ? a[1] : rt_val_none();
    rt_val capath_v = (n >= 3) ? a[2] : rt_val_none();
    rt_val cadata_v = (n >= 4) ? a[3] : rt_val_none();

    if (rt_val_is_none(cafile_v) && rt_val_is_none(capath_v) && rt_val_is_none(cadata_v)) {
        rt_fail("TypeError", "cafile, capath and cadata cannot be all omitted");
    }
    SSL_CTX *ctx = (SSL_CTX *)o->ssl_ctx;
    char *cafile = !rt_val_is_none(cafile_v) ? ssl_cstr_from_val(cafile_v, NULL) : NULL;
    char *capath = !rt_val_is_none(capath_v) ? ssl_cstr_from_val(capath_v, NULL) : NULL;

    if (cafile || capath) {
#if defined(__unix__) || defined(__APPLE__)
        struct stat st;
        if (cafile && stat(cafile, &st) != 0) {
            int e = errno;
            free(cafile); free(capath);
            ssl_raise_oserror(e);
        }
        if (capath && stat(capath, &st) != 0) {
            int e = errno;
            free(cafile); free(capath);
            ssl_raise_oserror(e);
        }
#endif
        ERR_clear_error();
        int r = SSL_CTX_load_verify_locations(ctx, cafile, capath);
        free(cafile);
        free(capath);
        if (r != 1) ssl_raise_from_openssl(NULL, r, "load_verify_locations failed");
    }

    if (!rt_val_is_none(cadata_v)) {
        X509_STORE *store = SSL_CTX_get_cert_store(ctx);
        if (rt_val_is_str(cadata_v)) {
            rt_str s = *rt_val_str_ptr(cadata_v);
            BIO *bio = BIO_new_mem_buf(s.p, (int)s.len);
            if (!bio) rt_fail("MemoryError", "BIO_new_mem_buf failed");
            int loaded = 0;
            ERR_clear_error();
            for (;;) {
                X509 *cert = PEM_read_bio_X509_AUX(bio, NULL, NULL, NULL);
                if (!cert) {
                    unsigned long err = ERR_peek_last_error();
                    if (ERR_GET_LIB(err) == ERR_LIB_PEM && ERR_GET_REASON(err) == PEM_R_NO_START_LINE && loaded > 0) {
                        ERR_clear_error();
                        break;
                    }
                    BIO_free(bio);
                    ssl_raise_from_openssl(NULL, 0, "no certificate or crl found");
                }
                if (X509_STORE_add_cert(store, cert) != 1) {
                    unsigned long err = ERR_peek_last_error();
                    if (ERR_GET_LIB(err) == ERR_LIB_X509 && ERR_GET_REASON(err) == X509_R_CERT_ALREADY_IN_HASH_TABLE) {
                        ERR_clear_error();
                    } else {
                        X509_free(cert);
                        BIO_free(bio);
                        ssl_raise_from_openssl(NULL, 0, "X509_STORE_add_cert failed");
                    }
                }
                X509_free(cert);
                loaded++;
            }
            BIO_free(bio);
        } else {
            const unsigned char *p = NULL;
            int64_t len = 0;
            ssl_need_byteslike(cadata_v, &p, &len);
            if (len == 0) rt_fail("ValueError", "Empty certificate data");
            const unsigned char *cur = p;
            const unsigned char *end = p + len;
            int loaded = 0;
            ERR_clear_error();
            while (cur < end) {
                X509 *cert = d2i_X509(NULL, &cur, (long)(end - cur));
                if (!cert) {
                    ssl_raise_from_openssl(NULL, 0, "not enough data");
                }
                if (X509_STORE_add_cert(store, cert) != 1) {
                    unsigned long err = ERR_peek_last_error();
                    if (ERR_GET_LIB(err) == ERR_LIB_X509 && ERR_GET_REASON(err) == X509_R_CERT_ALREADY_IN_HASH_TABLE) {
                        ERR_clear_error();
                    } else {
                        X509_free(cert);
                        ssl_raise_from_openssl(NULL, 0, "X509_STORE_add_cert failed");
                    }
                }
                X509_free(cert);
                loaded++;
            }
            if (loaded == 0) rt_fail("ValueError", "Empty certificate data");
        }
    }
    return rt_val_none();
}

static rt_val ssl_ctx_set_default_verify_paths(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "set_default_verify_paths");
    if (n != 1) rt_fail("TypeError", "set_default_verify_paths() takes no arguments");
    if (SSL_CTX_set_default_verify_paths((SSL_CTX *)o->ssl_ctx) != 1) {
        ssl_raise_from_openssl(NULL, 0, "set_default_verify_paths failed");
    }
    return rt_val_none();
}

static rt_val ssl_ctx_set_ciphers(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "set_ciphers");
    if (n != 2) rt_fail("TypeError", "set_ciphers() takes exactly one argument");
    char *cs = ssl_cstr_from_val(a[1], NULL);
    ERR_clear_error();
    int r = SSL_CTX_set_cipher_list((SSL_CTX *)o->ssl_ctx, cs);
    free(cs);
    if (r != 1) {
        ssl_raise_err_full(&ssl_error_class, PY_SSL_ERROR_SSL,
                           "No cipher can be selected.", "SSL", "NO_CIPHER_MATCH", 0, 0, NULL);
    }
    return rt_val_none();
}

static rt_val ssl_ctx_set_ciphersuites(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "set_ciphersuites");
    if (n != 2) rt_fail("TypeError", "set_ciphersuites() takes exactly one argument");
    char *cs = ssl_cstr_from_val(a[1], NULL);
    ERR_clear_error();
    int r = SSL_CTX_set_ciphersuites((SSL_CTX *)o->ssl_ctx, cs);
    free(cs);
    if (r != 1) {
        ssl_raise_err_full(&ssl_error_class, PY_SSL_ERROR_SSL,
                           "No cipher can be selected.", "SSL", "NO_CIPHER_MATCH", 0, 0, NULL);
    }
    return rt_val_none();
}

static rt_val ssl_ctx_set_alpn_protocols(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "_set_alpn_protocols");
    if (n != 2) rt_fail("TypeError", "_set_alpn_protocols() takes exactly one argument");
    const unsigned char *p = NULL;
    int64_t len = 0;
    ssl_need_byteslike(a[1], &p, &len);
    free(o->alpn_protos);
    o->alpn_protos = NULL;
    o->alpn_protos_len = 0;
    SSL_CTX *ctx = (SSL_CTX *)o->ssl_ctx;
    if (len > 0) {
        o->alpn_protos = malloc((size_t)len);
        if (!o->alpn_protos) rt_fail("MemoryError", "out of memory");
        memcpy(o->alpn_protos, p, (size_t)len);
        o->alpn_protos_len = (size_t)len;
        if (SSL_CTX_set_alpn_protos(ctx, o->alpn_protos, (unsigned int)o->alpn_protos_len) != 0) {
            rt_fail("MemoryError", "SSL_CTX_set_alpn_protos failed");
        }
        SSL_CTX_set_alpn_select_cb(ctx, ssl_alpn_select_cb, o);
    } else {
        SSL_CTX_set_alpn_protos(ctx, NULL, 0);
        SSL_CTX_set_alpn_select_cb(ctx, NULL, NULL);
    }
    return rt_val_none();
}

static rt_val ssl_ctx_get_ciphers(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "get_ciphers");
    STACK_OF(SSL_CIPHER) *ciphers = SSL_CTX_get_ciphers((SSL_CTX *)o->ssl_ctx);
    int cnt = ciphers ? sk_SSL_CIPHER_num(ciphers) : 0;
    rt_list *lst = rt_list_new_cap(cnt > 0 ? cnt : 1);
    for (int i = 0; i < cnt; i++) {
        const SSL_CIPHER *c = sk_SSL_CIPHER_value(ciphers, i);
        rt_dict *d = rt_dict_new();
        int alg_bits = 0;
        int strength_bits = SSL_CIPHER_get_bits(c, &alg_bits);
        char desc[256];
        SSL_CIPHER_description(c, desc, (int)sizeof desc);
        dict_set_raw(d, sys_cstr("id"), rt_val_int((int64_t)SSL_CIPHER_get_id(c)));
        dict_set_raw(d, sys_cstr("name"), sys_cstr(SSL_CIPHER_get_name(c)));
        dict_set_raw(d, sys_cstr("protocol"), sys_cstr(SSL_CIPHER_get_version(c)));
        dict_set_raw(d, sys_cstr("description"), sys_cstr(desc));
        dict_set_raw(d, sys_cstr("strength_bits"), rt_val_int(strength_bits));
        dict_set_raw(d, sys_cstr("alg_bits"), rt_val_int(alg_bits));
        rt_list_append(lst, rt_val_dict(d));
    }
    return rt_val_list(lst);
}

static rt_val ssl_ctx_cert_store_stats(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "cert_store_stats");
    X509_STORE *store = SSL_CTX_get_cert_store((SSL_CTX *)o->ssl_ctx);
    int x509 = 0, crl = 0, ca = 0;
    if (store) {
        STACK_OF(X509_OBJECT) *objs = X509_STORE_get1_objects(store);
        int cnt = objs ? sk_X509_OBJECT_num(objs) : 0;
        for (int i = 0; i < cnt; i++) {
            X509_OBJECT *obj = sk_X509_OBJECT_value(objs, i);
            X509_LOOKUP_TYPE t = X509_OBJECT_get_type(obj);
            if (t == X509_LU_X509) {
                x509++;
                if (X509_check_ca(X509_OBJECT_get0_X509(obj)) > 0) ca++;
            } else if (t == X509_LU_CRL) {
                crl++;
            }
        }
        if (objs) sk_X509_OBJECT_pop_free(objs, X509_OBJECT_free);
    }
    rt_dict *d = rt_dict_new();
    dict_set_raw(d, sys_cstr("x509"), rt_val_int(x509));
    dict_set_raw(d, sys_cstr("crl"), rt_val_int(crl));
    dict_set_raw(d, sys_cstr("x509_ca"), rt_val_int(ca));
    return rt_val_dict(d);
}

static rt_val ssl_ctx_get_ca_certs(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "get_ca_certs");
    int binary = (n >= 2) ? (rt_val_truthy(a[1]) ? 1 : 0) : 0;
    X509_STORE *store = SSL_CTX_get_cert_store((SSL_CTX *)o->ssl_ctx);
    rt_list *lst = rt_list_new_cap(8);
    if (store) {
        STACK_OF(X509_OBJECT) *objs = X509_STORE_get1_objects(store);
        int cnt = objs ? sk_X509_OBJECT_num(objs) : 0;
        for (int i = 0; i < cnt; i++) {
            X509_OBJECT *obj = sk_X509_OBJECT_value(objs, i);
            if (X509_OBJECT_get_type(obj) == X509_LU_X509) {
                X509 *cert = X509_OBJECT_get0_X509(obj);
                if (X509_check_ca(cert) > 0) {
                    rt_list_append(lst, binary ? ssl_cert_to_der(cert) : ssl_decode_certificate(cert));
                }
            }
        }
        if (objs) sk_X509_OBJECT_pop_free(objs, X509_OBJECT_free);
    }
    return rt_val_list(lst);
}

static rt_val ssl_ctx_session_stats(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "session_stats");
    SSL_CTX *ctx = (SSL_CTX *)o->ssl_ctx;
    rt_dict *d = rt_dict_new();
    dict_set_raw(d, sys_cstr("number"), rt_val_int((int64_t)SSL_CTX_sess_number(ctx)));
    dict_set_raw(d, sys_cstr("connect"), rt_val_int((int64_t)SSL_CTX_sess_connect(ctx)));
    dict_set_raw(d, sys_cstr("connect_good"), rt_val_int((int64_t)SSL_CTX_sess_connect_good(ctx)));
    dict_set_raw(d, sys_cstr("connect_renegotiate"), rt_val_int((int64_t)SSL_CTX_sess_connect_renegotiate(ctx)));
    dict_set_raw(d, sys_cstr("accept"), rt_val_int((int64_t)SSL_CTX_sess_accept(ctx)));
    dict_set_raw(d, sys_cstr("accept_good"), rt_val_int((int64_t)SSL_CTX_sess_accept_good(ctx)));
    dict_set_raw(d, sys_cstr("accept_renegotiate"), rt_val_int((int64_t)SSL_CTX_sess_accept_renegotiate(ctx)));
    dict_set_raw(d, sys_cstr("hits"), rt_val_int((int64_t)SSL_CTX_sess_hits(ctx)));
    dict_set_raw(d, sys_cstr("misses"), rt_val_int((int64_t)SSL_CTX_sess_misses(ctx)));
    dict_set_raw(d, sys_cstr("timeouts"), rt_val_int((int64_t)SSL_CTX_sess_timeouts(ctx)));
    dict_set_raw(d, sys_cstr("cache_full"), rt_val_int((int64_t)SSL_CTX_sess_cache_full(ctx)));
    return rt_val_dict(d);
}

static rt_val ssl_ctx_set_ecdh_curve(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "set_ecdh_curve");
    if (n != 2) rt_fail("TypeError", "set_ecdh_curve() takes exactly one argument");
    char *name = ssl_cstr_from_val(a[1], NULL);
    int r = (int)SSL_CTX_set1_groups_list((SSL_CTX *)o->ssl_ctx, name);
    free(name);
    if (r != 1) rt_fail("ValueError", "unknown elliptic curve name");
    return rt_val_none();
}

static rt_val ssl_ctx_set_groups(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "set_groups");
    if (n != 2) rt_fail("TypeError", "set_groups() takes exactly one argument");
    char *g = ssl_cstr_from_val(a[1], NULL);
    int r = (int)SSL_CTX_set1_groups_list((SSL_CTX *)o->ssl_ctx, g);
    free(g);
    if (r != 1) ssl_raise_from_openssl(NULL, 0, "set_groups failed");
    return rt_val_none();
}

static rt_val ssl_ctx_set_client_sigalgs(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "set_client_sigalgs");
    if (n != 2) rt_fail("TypeError", "set_client_sigalgs() takes exactly one argument");
    char *s = ssl_cstr_from_val(a[1], NULL);
    int r = (int)SSL_CTX_set1_client_sigalgs_list((SSL_CTX *)o->ssl_ctx, s);
    free(s);
    if (r != 1) ssl_raise_from_openssl(NULL, 0, "set_client_sigalgs failed");
    return rt_val_none();
}

static rt_val ssl_ctx_set_server_sigalgs(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "set_server_sigalgs");
    if (n != 2) rt_fail("TypeError", "set_server_sigalgs() takes exactly one argument");
    char *s = ssl_cstr_from_val(a[1], NULL);
    int r = (int)SSL_CTX_set1_sigalgs_list((SSL_CTX *)o->ssl_ctx, s);
    free(s);
    if (r != 1) ssl_raise_from_openssl(NULL, 0, "set_server_sigalgs failed");
    return rt_val_none();
}

static rt_val ssl_ctx_load_dh_params(rt_val *a, int64_t n)
{
    rt_ssl_ctx_obj *o = ssl_ctx_self(a, n, "load_dh_params");
    if (n != 2) rt_fail("TypeError", "load_dh_params() takes exactly one argument");
    char *path = ssl_cstr_from_val(a[1], NULL);
    BIO *bio = BIO_new_file(path, "r");
    free(path);
    if (!bio) ssl_raise_oserror(errno);
    EVP_PKEY *pkey = PEM_read_bio_Parameters(bio, NULL);
    BIO_free(bio);
    if (!pkey) ssl_raise_from_openssl(NULL, 0, "PEM_read_bio_Parameters failed");
    if (SSL_CTX_set0_tmp_dh_pkey((SSL_CTX *)o->ssl_ctx, pkey) != 1) {
        EVP_PKEY_free(pkey);
        ssl_raise_from_openssl(NULL, 0, "SSL_CTX_set0_tmp_dh_pkey failed");
    }
    return rt_val_none();
}

static int ssl_is_ip_literal(const char *host, unsigned char *ip_out, size_t *iplen_out)
{
#if defined(__unix__) || defined(__APPLE__)
    if (inet_pton(AF_INET, host, ip_out) == 1) {
        *iplen_out = 4;
        return 1;
    }
    if (inet_pton(AF_INET6, host, ip_out) == 1) {
        *iplen_out = 16;
        return 1;
    }
#else
    (void)host; (void)ip_out; (void)iplen_out;
#endif
    return 0;
}

static rt_val ssl_create_sslobj(
    rt_ssl_ctx_obj *ctx, rt_val ctx_val,
    rt_val sock_val, rt_ssl_bio_obj *in_bio, rt_val in_bio_val,
    rt_ssl_bio_obj *out_bio, rt_val out_bio_val,
    int server_side, rt_val hostname_val, rt_val owner_val, rt_val session_val)
{
    ssl_init_classes();
    if (!server_side && ctx->check_hostname && rt_val_is_none(hostname_val)) {
        rt_fail("ValueError", "check_hostname requires server_hostname");
    }
    if (server_side && !rt_val_is_none(hostname_val)) {
        rt_fail("ValueError", "server_hostname can only be specified in client mode");
    }
    SSL *ssl = SSL_new((SSL_CTX *)ctx->ssl_ctx);
    if (!ssl) ssl_raise_from_openssl(NULL, 0, "SSL_new failed");

    if (server_side) {
        SSL_set_accept_state(ssl);
    } else {
        SSL_set_connect_state(ssl);
    }

    if (!rt_val_is_none(sock_val)) {
        int fd = -1;
        if (rt_val_is_obj(sock_val) && rt_class_is_subclass(rt_val_obj_ptr(sock_val)->cls, &rt_nc__socket_socket)) {
            rt_socket_obj *so = (rt_socket_obj *)rt_val_obj_ptr(sock_val);
            fd = so->fd_plus_1 - 1;
        } else {
            rt_val fn = rt_val_getattr(sock_val, rt_name_c("fileno"));
            rt_val fdv = rt_val_call(fn, NULL, 0);
            fd = (int)ssl_int_arg(fdv);
        }
        if (fd < 0) {
            SSL_free(ssl);
            rt_fail("ValueError", "Underlying socket connection gone");
        }
        if (SSL_set_fd(ssl, fd) != 1) {
            SSL_free(ssl);
            ssl_raise_from_openssl(NULL, 0, "SSL_set_fd failed");
        }
    } else if (in_bio && out_bio && in_bio->bio && out_bio->bio) {
        BIO_up_ref(in_bio->bio);
        BIO_up_ref(out_bio->bio);
        SSL_set_bio(ssl, in_bio->bio, out_bio->bio);
    } else {
        SSL_free(ssl);
        rt_fail("ValueError", "invalid BIO or socket");
    }

    if (!server_side && !rt_val_is_none(hostname_val)) {
        size_t hlen = 0;
        char *host = ssl_cstr_from_val(hostname_val, &hlen);
        unsigned char ipbuf[16];
        size_t iplen = 0;
        int is_ip = ssl_is_ip_literal(host, ipbuf, &iplen);
        if (!is_ip) {
            SSL_set_tlsext_host_name(ssl, host);
        }
        if (ctx->check_hostname) {
            X509_VERIFY_PARAM *param = SSL_get0_param(ssl);
            X509_VERIFY_PARAM_set_hostflags(param, ctx->host_flags);
            if (is_ip) {
                X509_VERIFY_PARAM_set1_ip(param, ipbuf, iplen);
            } else {
                X509_VERIFY_PARAM_set1_host(param, host, hlen);
            }
        }
        free(host);
    }

    if (!rt_val_is_none(session_val)) {
        if (!rt_val_is_obj(session_val) || rt_val_obj_ptr(session_val)->cls != &ssl_session_class) {
            SSL_free(ssl);
            rt_fail("TypeError", "session must be an SSLSession");
        }
        rt_ssl_session_obj *sess = (rt_ssl_session_obj *)rt_val_obj_ptr(session_val);
        if (sess->session) {
            SSL_set_session(ssl, sess->session);
        }
    }

    rt_ssl_sock_obj *o = (rt_ssl_sock_obj *)rt_obj_new(&ssl_sock_class, sizeof(rt_ssl_sock_obj));
    o->ssl = ssl;
    o->ctx_val = ctx_val;
    o->sock_val = sock_val;
    o->owner_val = owner_val;
    o->server_hostname = hostname_val;
    o->in_bio_val = in_bio_val;
    o->out_bio_val = out_bio_val;
    o->server_side = server_side;
    o->handshake_done = 0;
    SSL_set_app_data(ssl, o);
    return rt_val_obj(&o->hdr);
}

static rt_val ssl_ctx_wrap_socket(rt_val *a, int64_t n)
{
    /* (self, sock, server_side, server_hostname=None, owner=None, session=None) */
    rt_ssl_ctx_obj *ctx = ssl_ctx_self(a, n, "_wrap_socket");
    if (n < 3) rt_fail("TypeError", "_wrap_socket() missing required arguments");
    int server_side = rt_val_truthy(a[2]) ? 1 : 0;
    rt_val host = (n >= 4) ? a[3] : rt_val_none();
    rt_val owner = (n >= 5) ? a[4] : rt_val_none();
    rt_val sess = (n >= 6) ? a[5] : rt_val_none();
    return ssl_create_sslobj(ctx, a[0], a[1], NULL, rt_val_none(), NULL, rt_val_none(),
                             server_side, host, owner, sess);
}

static rt_val ssl_ctx_wrap_bio(rt_val *a, int64_t n)
{
    /* (self, incoming, outgoing, server_side, server_hostname=None, owner=None, session=None) */
    rt_ssl_ctx_obj *ctx = ssl_ctx_self(a, n, "_wrap_bio");
    if (n < 4) rt_fail("TypeError", "_wrap_bio() missing required arguments");
    if (!rt_val_is_obj(a[1]) || rt_val_obj_ptr(a[1])->cls != &ssl_bio_class ||
        !rt_val_is_obj(a[2]) || rt_val_obj_ptr(a[2])->cls != &ssl_bio_class) {
        rt_fail("TypeError", "incoming and outgoing must be MemoryBIO objects");
    }
    rt_ssl_bio_obj *in_bio = (rt_ssl_bio_obj *)rt_val_obj_ptr(a[1]);
    rt_ssl_bio_obj *out_bio = (rt_ssl_bio_obj *)rt_val_obj_ptr(a[2]);
    int server_side = rt_val_truthy(a[3]) ? 1 : 0;
    rt_val host = (n >= 5) ? a[4] : rt_val_none();
    rt_val owner = (n >= 6) ? a[5] : rt_val_none();
    rt_val sess = (n >= 7) ? a[6] : rt_val_none();
    return ssl_create_sslobj(ctx, a[0], rt_val_none(), in_bio, a[1], out_bio, a[2],
                             server_side, host, owner, sess);
}

/* ---------- _SSLSocket ---------- */

static rt_ssl_sock_obj *ssl_sock_self(rt_val *a, int64_t n, const char *meth)
{
    if (n >= 1 && rt_val_is_obj(a[0]) && rt_val_obj_ptr(a[0])->cls == &ssl_sock_class) {
        return (rt_ssl_sock_obj *)rt_val_obj_ptr(a[0]);
    }
    rt_fail_fmt("TypeError", "descriptor '%s' for '_ssl._SSLSocket' objects doesn't apply to a '%s' object",
                meth, n < 1 ? "NoneType" : tag_name(a[0]));
}

static rt_val ssl_sock_del(rt_val *a, int64_t n)
{
    if (n >= 1 && rt_val_is_obj(a[0])) {
        rt_ssl_sock_obj *o = (rt_ssl_sock_obj *)rt_val_obj_ptr(a[0]);
        if (o->ssl) {
            SSL_set_app_data(o->ssl, NULL);
            SSL_free(o->ssl);
            o->ssl = NULL;
        }
    }
    return rt_val_none();
}

static double ssl_now_sec(void)
{
#if defined(__unix__) || defined(__APPLE__)
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec * 1e-6;
#else
    return 0.0;
#endif
}

/* Wait on underlying socket for WANT_READ / WANT_WRITE.
 * Returns 1 to retry, 0 if non-blocking/BIO (caller should raise WantRead/WantWrite),
 * or raises TimeoutError on timeout. */
static int ssl_wait_socket(rt_ssl_sock_obj *o, int ssl_err, double deadline, int has_timeout)
{
    if (rt_val_is_none(o->sock_val)) return 0; /* MemoryBIO: never block */
#if defined(__unix__) || defined(__APPLE__)
    int fd = SSL_get_fd(o->ssl);
    if (fd < 0) return 0;
    int has_t = 0;
    double timeout_s = -1.0;
    if (rt_val_is_obj(o->sock_val) && rt_class_is_subclass(rt_val_obj_ptr(o->sock_val)->cls, &rt_nc__socket_socket)) {
        rt_socket_obj *so = (rt_socket_obj *)rt_val_obj_ptr(o->sock_val);
        has_t = so->has_timeout;
        timeout_s = so->timeout_sec;
    }
    if (has_t && timeout_s == 0.0) return 0; /* non-blocking socket */
    int ms = -1;
    if (has_timeout) {
        double rem = deadline - ssl_now_sec();
        if (rem <= 0.0) {
            rt_val arg = sys_cstr("The read operation timed out");
            rt_raise_val(exc_new_instance(&rt_exc_TimeoutError, &arg, 1));
        }
        ms = (int)(rem * 1000.0);
        if (ms < 1) ms = 1;
    }
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = (ssl_err == SSL_ERROR_WANT_WRITE) ? POLLOUT : POLLIN;
    pfd.revents = 0;
    int pr;
    do {
        pr = poll(&pfd, 1, ms);
    } while (pr < 0 && errno == EINTR);
    if (pr == 0) {
        rt_val arg = sys_cstr("timed out");
        rt_raise_val(exc_new_instance(&rt_exc_TimeoutError, &arg, 1));
    }
    if (pr < 0) ssl_raise_oserror(errno);
    return 1;
#else
    (void)o; (void)ssl_err; (void)deadline; (void)has_timeout;
    return 0;
#endif
}

static void ssl_get_deadline(rt_ssl_sock_obj *o, int *has_timeout, double *deadline)
{
    *has_timeout = 0;
    *deadline = 0.0;
    if (!rt_val_is_none(o->sock_val) && rt_val_is_obj(o->sock_val) &&
        rt_class_is_subclass(rt_val_obj_ptr(o->sock_val)->cls, &rt_nc__socket_socket)) {
        rt_socket_obj *so = (rt_socket_obj *)rt_val_obj_ptr(o->sock_val);
        if (so->has_timeout && so->timeout_sec > 0.0) {
            *has_timeout = 1;
            *deadline = ssl_now_sec() + so->timeout_sec;
        }
    }
}

static rt_val ssl_sock_do_handshake(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "do_handshake");
    if (!o->ssl) rt_fail("ValueError", "SSL object closed");
    int has_t = 0;
    double deadline = 0.0;
    ssl_get_deadline(o, &has_t, &deadline);
    for (;;) {
        ERR_clear_error();
        int r = SSL_do_handshake(o->ssl);
        if (r == 1) {
            o->handshake_done = 1;
            return rt_val_none();
        }
        int err = SSL_get_error(o->ssl, r);
        if ((err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) &&
            ssl_wait_socket(o, err, deadline, has_t)) {
            continue;
        }
        ssl_raise_from_openssl(o->ssl, r, "handshake failed");
    }
}

static rt_val ssl_sock_read(rt_val *a, int64_t n)
{
    /* (self, len=1024, buffer=None) */
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "read");
    if (!o->ssl) rt_fail("ValueError", "SSL object closed");
    int64_t req = (n >= 2 && !rt_val_is_none(a[1])) ? ssl_int_arg(a[1]) : 1024;
    int has_buf = (n >= 3 && !rt_val_is_none(a[2]));
    unsigned char *dst = NULL;
    int64_t dst_cap = 0;

    if (has_buf) {
        ssl_need_writable_buf(a[2], &dst, &dst_cap);
        if (req == 0) req = dst_cap;
        if (req < 0) rt_fail("ValueError", "size should not be negative");
        if (req > dst_cap) rt_fail("ValueError", "buffer too small for requested bytes");
        if (req == 0) return rt_val_int(0);
    } else {
        if (req < 0) rt_fail("ValueError", "size should not be negative");
        if (req == 0) return rt_bytes_from(NULL, 0);
        if (req > (int64_t)INT_MAX) req = (int64_t)INT_MAX;
        dst = malloc((size_t)req);
        if (!dst) rt_fail("MemoryError", "out of memory");
    }

    int has_t = 0;
    double deadline = 0.0;
    ssl_get_deadline(o, &has_t, &deadline);
    for (;;) {
        ERR_clear_error();
        int got = SSL_read(o->ssl, dst, (int)req);
        if (got > 0) {
            if (has_buf) return rt_val_int((int64_t)got);
            rt_val res = rt_bytes_from(dst, (int64_t)got);
            free(dst);
            return res;
        }
        int err = SSL_get_error(o->ssl, got);
        if (err == SSL_ERROR_ZERO_RETURN) {
            if (has_buf) return rt_val_int(0);
            free(dst);
            return rt_bytes_from(NULL, 0);
        }
        if ((err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) &&
            ssl_wait_socket(o, err, deadline, has_t)) {
            continue;
        }
        if (!has_buf) free(dst);
        ssl_raise_from_openssl(o->ssl, got, "SSL_read failed");
    }
}

static rt_val ssl_sock_write(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "write");
    if (n != 2) rt_fail("TypeError", "write() takes exactly one argument");
    if (!o->ssl) rt_fail("ValueError", "SSL object closed");
    const unsigned char *p = NULL;
    int64_t len = 0;
    ssl_need_byteslike(a[1], &p, &len);
    if (len == 0) return rt_val_int(0);
    if (len > (int64_t)INT_MAX) len = (int64_t)INT_MAX;

    int has_t = 0;
    double deadline = 0.0;
    ssl_get_deadline(o, &has_t, &deadline);
    for (;;) {
        ERR_clear_error();
        int sent = SSL_write(o->ssl, p, (int)len);
        if (sent > 0) return rt_val_int((int64_t)sent);
        int err = SSL_get_error(o->ssl, sent);
        if ((err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) &&
            ssl_wait_socket(o, err, deadline, has_t)) {
            continue;
        }
        ssl_raise_from_openssl(o->ssl, sent, "SSL_write failed");
    }
}

static rt_val ssl_sock_shutdown(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "shutdown");
    if (!o->ssl) rt_fail("ValueError", "SSL object closed");
    int has_t = 0;
    double deadline = 0.0;
    ssl_get_deadline(o, &has_t, &deadline);
    for (;;) {
        ERR_clear_error();
        int r = SSL_shutdown(o->ssl);
        if (r == 1) {
            return o->sock_val;
        }
        if (r == 0) {
            /* First half of bidirectional shutdown sent; wait for peer close_notify */
            if (rt_val_is_none(o->sock_val)) {
                ssl_raise_err_full(&ssl_want_read_class, PY_SSL_ERROR_WANT_READ,
                                   "The operation did not complete (read)", "SSL", "WANT_READ", 0, 0, NULL);
            }
            continue;
        }
        int err = SSL_get_error(o->ssl, r);
        if ((err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) &&
            ssl_wait_socket(o, err, deadline, has_t)) {
            continue;
        }
        if (err == SSL_ERROR_ZERO_RETURN) return o->sock_val;
        ssl_raise_from_openssl(o->ssl, r, "SSL_shutdown failed");
    }
}

static rt_val ssl_sock_pending(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "pending");
    return rt_val_int(o->ssl ? (int64_t)SSL_pending(o->ssl) : 0);
}

static rt_val ssl_sock_version(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "version");
    if (!o->ssl) return rt_val_none();
    const char *v = SSL_get_version(o->ssl);
    if (!v || strcmp(v, "unknown") == 0) return rt_val_none();
    return sys_cstr(v);
}

static rt_val ssl_sock_cipher(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "cipher");
    if (!o->ssl) return rt_val_none();
    const SSL_CIPHER *c = SSL_get_current_cipher(o->ssl);
    if (!c) return rt_val_none();
    int alg_bits = 0;
    int bits = SSL_CIPHER_get_bits(c, &alg_bits);
    rt_tuple *t = rt_tuple_new(3);
    t->items[0] = sys_cstr(SSL_CIPHER_get_name(c));
    t->items[1] = sys_cstr(SSL_CIPHER_get_version(c));
    t->items[2] = rt_val_int(bits);
    return rt_val_tuple(t);
}

static rt_val ssl_sock_shared_ciphers(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "shared_ciphers");
    if (!o->ssl || !o->server_side) return rt_val_none();
    STACK_OF(SSL_CIPHER) *sk = SSL_get_client_ciphers(o->ssl);
    if (!sk) return rt_val_none();
    int cnt = sk_SSL_CIPHER_num(sk);
    rt_list *lst = rt_list_new_cap(cnt > 0 ? cnt : 1);
    for (int i = 0; i < cnt; i++) {
        const SSL_CIPHER *c = sk_SSL_CIPHER_value(sk, i);
        int alg_bits = 0;
        int bits = SSL_CIPHER_get_bits(c, &alg_bits);
        rt_tuple *t = rt_tuple_new(3);
        t->items[0] = sys_cstr(SSL_CIPHER_get_name(c));
        t->items[1] = sys_cstr(SSL_CIPHER_get_version(c));
        t->items[2] = rt_val_int(bits);
        rt_list_append(lst, rt_val_tuple(t));
    }
    return rt_val_list(lst);
}

static rt_val ssl_sock_selected_alpn(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "selected_alpn_protocol");
    if (!o->ssl) return rt_val_none();
    const unsigned char *data = NULL;
    unsigned int len = 0;
    SSL_get0_alpn_selected(o->ssl, &data, &len);
    if (!data || len == 0) return rt_val_none();
    char *s = rt_alloc((size_t)len + 1);
    memcpy(s, data, (size_t)len);
    s[len] = '\0';
    return rt_val_str((rt_str){ s, (int64_t)len });
}

static rt_val ssl_sock_compression(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "compression");
    (void)o;
    return rt_val_none();
}

static rt_val ssl_sock_getpeercert(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "getpeercert");
    int binary = (n >= 2) ? (rt_val_truthy(a[1]) ? 1 : 0) : 0;
    if (!o->ssl) rt_fail("ValueError", "SSL object closed");
    if (!o->handshake_done) rt_fail("ValueError", "handshake not done yet");
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    X509 *cert = SSL_get1_peer_certificate(o->ssl);
#else
    X509 *cert = SSL_get_peer_certificate(o->ssl);
#endif
    if (!cert) return rt_val_none();
    if (binary) {
        rt_val der = ssl_cert_to_der(cert);
        X509_free(cert);
        return der;
    }
    int mode = SSL_get_verify_mode(o->ssl);
    if (!(mode & SSL_VERIFY_PEER)) {
        X509_free(cert);
        return rt_val_dict(rt_dict_new());
    }
    rt_val res = ssl_decode_certificate(cert);
    X509_free(cert);
    return res;
}

static rt_val ssl_wrap_cert_chain(STACK_OF(X509) *sk)
{
    if (!sk) return rt_val_none();
    int cnt = sk_X509_num(sk);
    rt_list *lst = rt_list_new_cap(cnt > 0 ? cnt : 1);
    for (int i = 0; i < cnt; i++) {
        X509 *c = sk_X509_value(sk, i);
        if (c) {
            X509_up_ref(c);
            rt_ssl_cert_obj *co = (rt_ssl_cert_obj *)rt_obj_new(&ssl_cert_class, sizeof(rt_ssl_cert_obj));
            co->cert = c;
            rt_list_append(lst, rt_val_obj(&co->hdr));
        }
    }
    return rt_val_list(lst);
}

static rt_val ssl_sock_get_verified_chain(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "get_verified_chain");
    if (!o->ssl) return rt_val_none();
    return ssl_wrap_cert_chain(SSL_get0_verified_chain(o->ssl));
}

static rt_val ssl_sock_get_unverified_chain(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "get_unverified_chain");
    if (!o->ssl) return rt_val_none();
    return ssl_wrap_cert_chain(SSL_get_peer_cert_chain(o->ssl));
}

static rt_val ssl_sock_get_channel_binding(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "get_channel_binding");
    if (n >= 2 && rt_val_is_str(a[1])) {
        rt_str s = *rt_val_str_ptr(a[1]);
        if (s.len != 10 || memcmp(s.p, "tls-unique", 10) != 0) {
            rt_fail("ValueError", "Unsupported channel binding type");
        }
    }
    if (!o->ssl || !o->handshake_done) return rt_val_none();
    if (SSL_version(o->ssl) >= TLS1_3_VERSION) return rt_val_none();
    unsigned char buf[128];
    size_t len = 0;
    if (SSL_session_reused(o->ssl) ^ o->server_side) {
        len = SSL_get_peer_finished(o->ssl, buf, sizeof buf);
    } else {
        len = SSL_get_finished(o->ssl, buf, sizeof buf);
    }
    if (len == 0) return rt_val_none();
    return rt_bytes_from(buf, (int64_t)len);
}

static rt_val ssl_sock_group(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "group");
    if (!o->ssl || !o->handshake_done) return rt_val_none();
#ifdef SSL_get_negotiated_group
    int nid = (int)SSL_get_negotiated_group(o->ssl);
    if (nid != NID_undef) {
        const char *name = OBJ_nid2sn(nid);
        if (name) return sys_cstr(name);
    }
#endif
    return rt_val_none();
}

static rt_val ssl_sock_client_sigalg(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "client_sigalg");
    if (!o->ssl || !o->handshake_done) return rt_val_none();
    const char *name = NULL;
#if OPENSSL_VERSION_NUMBER >= 0x30500000L
    if (o->server_side) SSL_get0_peer_signature_name(o->ssl, &name);
    else SSL_get0_signature_name(o->ssl, &name);
#endif
    return name ? sys_cstr(name) : rt_val_none();
}

static rt_val ssl_sock_server_sigalg(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "server_sigalg");
    if (!o->ssl || !o->handshake_done) return rt_val_none();
    const char *name = NULL;
#if OPENSSL_VERSION_NUMBER >= 0x30500000L
    if (o->server_side) SSL_get0_signature_name(o->ssl, &name);
    else SSL_get0_peer_signature_name(o->ssl, &name);
#endif
    return name ? sys_cstr(name) : rt_val_none();
}

static rt_val ssl_sock_verify_pha(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "verify_client_post_handshake");
    if (!o->ssl) rt_fail("ValueError", "SSL object closed");
    if (SSL_verify_client_post_handshake(o->ssl) != 1) {
        ssl_raise_from_openssl(o->ssl, 0, "verify_client_post_handshake failed");
    }
    return rt_val_none();
}

static rt_val ssl_sock_uses_ktls(rt_val *a, int64_t n)
{
    (void)ssl_sock_self(a, n, "uses_ktls");
    return rt_val_bool(false);
}

static rt_val ssl_sock_get_context(rt_val *a, int64_t n)
{
    return ssl_sock_self(a, n, "context")->ctx_val;
}

static rt_val ssl_sock_set_context(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "context");
    if (!ssl_is_ctx_obj(a[1])) rt_fail("TypeError", "context must be an SSLContext");
    rt_ssl_ctx_obj *ctx = (rt_ssl_ctx_obj *)rt_val_obj_ptr(a[1]);
    SSL_set_SSL_CTX(o->ssl, (SSL_CTX *)ctx->ssl_ctx);
    o->ctx_val = a[1];
    return rt_val_none();
}

static rt_val ssl_sock_get_owner(rt_val *a, int64_t n)
{
    return ssl_sock_self(a, n, "owner")->owner_val;
}

static rt_val ssl_sock_set_owner(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "owner");
    o->owner_val = a[1];
    return rt_val_none();
}

static rt_val ssl_sock_get_server_side(rt_val *a, int64_t n)
{
    return rt_val_bool(ssl_sock_self(a, n, "server_side")->server_side != 0);
}

static rt_val ssl_sock_get_server_hostname(rt_val *a, int64_t n)
{
    return ssl_sock_self(a, n, "server_hostname")->server_hostname;
}

static rt_val ssl_sock_get_session(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "session");
    if (!o->ssl) return rt_val_none();
    SSL_SESSION *sess = SSL_get1_session(o->ssl);
    if (!sess) return rt_val_none();
    rt_ssl_session_obj *so = (rt_ssl_session_obj *)rt_obj_new(&ssl_session_class, sizeof(rt_ssl_session_obj));
    so->session = sess;
    return rt_val_obj(&so->hdr);
}

static rt_val ssl_sock_set_session(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "session");
    if (rt_val_is_none(a[1])) return rt_val_none();
    if (!rt_val_is_obj(a[1]) || rt_val_obj_ptr(a[1])->cls != &ssl_session_class) {
        rt_fail("TypeError", "session must be an SSLSession");
    }
    rt_ssl_session_obj *so = (rt_ssl_session_obj *)rt_val_obj_ptr(a[1]);
    if (so->session && o->ssl) {
        SSL_set_session(o->ssl, so->session);
    }
    return rt_val_none();
}

static rt_val ssl_sock_get_session_reused(rt_val *a, int64_t n)
{
    rt_ssl_sock_obj *o = ssl_sock_self(a, n, "session_reused");
    return rt_val_bool(o->ssl && SSL_session_reused(o->ssl) != 0);
}

/* ---------- module functions ---------- */

static rt_val ssl_obj_to_tuple(const ASN1_OBJECT *obj)
{
    int nid = OBJ_obj2nid(obj);
    const char *sn = (nid != NID_undef) ? OBJ_nid2sn(nid) : NULL;
    const char *ln = (nid != NID_undef) ? OBJ_nid2ln(nid) : NULL;
    char oid[128];
    int olen = OBJ_obj2txt(oid, (int)sizeof oid, obj, 1);
    rt_tuple *t = rt_tuple_new(4);
    t->items[0] = rt_val_int(nid);
    t->items[1] = sn ? sys_cstr(sn) : rt_val_none();
    t->items[2] = ln ? sys_cstr(ln) : rt_val_none();
    t->items[3] = (olen > 0) ? sys_cstr(oid) : rt_val_none();
    return rt_val_tuple(t);
}

static rt_val ssl_mod_txt2obj(rt_val *a, int64_t n)
{
    /* (txt, name=False) */
    if (n < 1 || !rt_val_is_str(a[0])) rt_fail("TypeError", "txt2obj() argument 1 must be str");
    int allow_name = (n >= 2) ? (rt_val_truthy(a[1]) ? 1 : 0) : 0;
    char *txt = ssl_cstr_from_val(a[0], NULL);
    ASN1_OBJECT *obj = OBJ_txt2obj(txt, !allow_name);
    if (!obj) {
        char msg[256];
        snprintf(msg, sizeof msg, "unknown object '%s'", txt);
        free(txt);
        rt_fail("ValueError", msg);
    }
    free(txt);
    rt_val res = ssl_obj_to_tuple(obj);
    ASN1_OBJECT_free(obj);
    return res;
}

static rt_val ssl_mod_nid2obj(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail("TypeError", "nid2obj() takes exactly one argument");
    int64_t nid = ssl_int_arg(a[0]);
    if (nid <= 0) rt_fail("ValueError", "NID must be positive");
    ASN1_OBJECT *obj = OBJ_nid2obj((int)nid);
    if (!obj) rt_fail_fmt("ValueError", "unknown NID %lld", (long long)nid);
    return ssl_obj_to_tuple(obj);
}

static rt_val ssl_mod_get_default_verify_paths(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail("TypeError", "get_default_verify_paths() takes no arguments");
    rt_tuple *t = rt_tuple_new(4);
    t->items[0] = sys_cstr(X509_get_default_cert_file_env());
    t->items[1] = sys_cstr(X509_get_default_cert_file());
    t->items[2] = sys_cstr(X509_get_default_cert_dir_env());
    t->items[3] = sys_cstr(X509_get_default_cert_dir());
    return rt_val_tuple(t);
}

static rt_val ssl_mod_rand_bytes(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail("TypeError", "RAND_bytes() takes exactly one argument");
    int64_t cnt = ssl_int_arg(a[0]);
    if (cnt < 0) rt_fail("ValueError", "num must be positive");
    if (cnt == 0) return rt_bytes_from(NULL, 0);
    if (cnt > (int64_t)INT_MAX) rt_fail("OverflowError", "num too large");
    unsigned char *buf = malloc((size_t)cnt);
    if (!buf) rt_fail("MemoryError", "out of memory");
    if (RAND_bytes(buf, (int)cnt) != 1) {
        free(buf);
        ssl_raise_from_openssl(NULL, 0, "RAND_bytes failed");
    }
    rt_val res = rt_bytes_from(buf, cnt);
    free(buf);
    return res;
}

static rt_val ssl_mod_rand_status(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail("TypeError", "RAND_status() takes no arguments");
    return rt_val_bool(RAND_status() == 1);
}

static rt_val ssl_mod_rand_add(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail("TypeError", "RAND_add() takes exactly 2 arguments");
    double entropy = rt_val_is_float(a[1]) ? rt_val_flt(a[1]) : (double)ssl_int_arg(a[1]);
    if (rt_val_is_str(a[0])) {
        rt_str s = *rt_val_str_ptr(a[0]);
        RAND_add(s.p, (int)s.len, entropy);
    } else {
        const unsigned char *p = NULL;
        int64_t len = 0;
        ssl_need_byteslike(a[0], &p, &len);
        RAND_add(p, (int)len, entropy);
    }
    return rt_val_none();
}

static rt_val ssl_mod_get_sigalgs(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail("TypeError", "get_sigalgs() takes no arguments");
    static const char *const defaults[] = {
        "ecdsa_secp256r1_sha256", "ecdsa_secp384r1_sha384", "ecdsa_secp521r1_sha512",
        "ed25519", "ed448",
        "rsa_pss_pss_sha256", "rsa_pss_pss_sha384", "rsa_pss_pss_sha512",
        "rsa_pss_rsae_sha256", "rsa_pss_rsae_sha384", "rsa_pss_rsae_sha512",
        "rsa_pkcs1_sha256", "rsa_pkcs1_sha384", "rsa_pkcs1_sha512",
    };
    rt_list *lst = rt_list_new_cap(16);
    for (size_t i = 0; i < sizeof defaults / sizeof defaults[0]; i++) {
        rt_list_append(lst, sys_cstr(defaults[i]));
    }
    return rt_val_list(lst);
}

static rt_val ssl_mod_test_decode_cert(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail("TypeError", "_test_decode_cert() takes exactly one argument");
    char *path = ssl_cstr_from_val(a[0], NULL);
    BIO *bio = BIO_new_file(path, "r");
    free(path);
    if (!bio) ssl_raise_oserror(errno);
    X509 *cert = PEM_read_bio_X509_AUX(bio, NULL, NULL, NULL);
    BIO_free(bio);
    if (!cert) ssl_raise_from_openssl(NULL, 0, "cannot decode certificate");
    rt_val res = ssl_decode_certificate(cert);
    X509_free(cert);
    return res;
}

/* ---------- class tables & descriptors ---------- */

static rt_val ssl_error_str(rt_val *a, int64_t n)
{
    if (n >= 1 && rt_val_is_obj(a[0])) {
        struct rt_exc *e = (struct rt_exc *)rt_val_obj_ptr(a[0]);
        if (rt_val_is_tuple(e->args)) {
            rt_tuple *t = rt_val_tuple_ptr(e->args);
            if (t->len == 2 && rt_val_is_str(t->items[1])) return t->items[1];
            if (t->len == 1) return rt_val_str(rt_val_to_str(t->items[0]));
        }
    }
    return rt_val_str(RT_STR(""));
}

SYS_FUNC(sslf_err_str, ssl_error_str, "SSLError.__str__");
static rt_slot ssl_err_slots[] = {
    RT_SLOT_FN("__str__", sslf_err_str),
};

/* MemoryBIO */
SYS_FUNC(sslf_bio_init, ssl_bio_init, "MemoryBIO.__init__");
SYS_FUNC(sslf_bio_del, ssl_bio_del, "MemoryBIO.__del__");
SYS_FUNC(sslf_bio_pending, ssl_bio_pending, "MemoryBIO.pending");
SYS_FUNC(sslf_bio_eof, ssl_bio_eof, "MemoryBIO.eof");
SYS_FUNC(sslf_bio_write, ssl_bio_write, "MemoryBIO.write");
SYS_FUNC(sslf_bio_write_eof, ssl_bio_write_eof, "MemoryBIO.write_eof");
static const char *const ssl_bio_read_pnames[2] = { "self", "size" };
static rt_val ssl_bio_read_defs[1] = { RT_VAL_INT_INIT(-1) };
static rt_func sslf_bio_read = {
    .fn = ssl_bio_read, .name = "MemoryBIO.read",
    .nparams = 2, .ndefaults = 1, .defaults = ssl_bio_read_defs, .pnames = ssl_bio_read_pnames,
};
static rt_slot ssl_bio_slots[] = {
    RT_SLOT_FN("__init__", sslf_bio_init),
    RT_SLOT_FN("__del__", sslf_bio_del),
    RT_SLOT_FN("read", sslf_bio_read),
    RT_SLOT_FN("write", sslf_bio_write),
    RT_SLOT_FN("write_eof", sslf_bio_write_eof),
};
static rt_class ssl_bio_class = {
    .name = "MemoryBIO",
    .slots = ssl_bio_slots,
    .nslots = (int32_t)(sizeof ssl_bio_slots / sizeof ssl_bio_slots[0]),
    .size = sizeof(rt_ssl_bio_obj),
};

/* SSLSession */
SYS_FUNC(sslf_sess_del, ssl_sess_del, "SSLSession.__del__");
SYS_FUNC(sslf_sess_eq, ssl_sess_eq, "SSLSession.__eq__");
SYS_FUNC(sslf_sess_id, ssl_sess_id, "SSLSession.id");
SYS_FUNC(sslf_sess_time, ssl_sess_time, "SSLSession.time");
SYS_FUNC(sslf_sess_timeout, ssl_sess_timeout, "SSLSession.timeout");
SYS_FUNC(sslf_sess_tlh, ssl_sess_ticket_lifetime_hint, "SSLSession.ticket_lifetime_hint");
SYS_FUNC(sslf_sess_ht, ssl_sess_has_ticket, "SSLSession.has_ticket");
static rt_slot ssl_sess_slots[] = {
    RT_SLOT_FN("__del__", sslf_sess_del),
    RT_SLOT_FN("__eq__", sslf_sess_eq),
};
static rt_class ssl_session_class = {
    .name = "SSLSession",
    .slots = ssl_sess_slots,
    .nslots = (int32_t)(sizeof ssl_sess_slots / sizeof ssl_sess_slots[0]),
    .size = sizeof(rt_ssl_session_obj),
};

/* Certificate */
SYS_FUNC(sslf_cert_del, ssl_cert_del, "Certificate.__del__");
SYS_FUNC(sslf_cert_get_info, ssl_cert_get_info, "Certificate.get_info");
static const char *const ssl_cert_pb_pnames[2] = { "self", "format" };
static rt_val ssl_cert_pb_defs[1] = { RT_VAL_INT_INIT(PY_SSL_ENCODING_PEM) };
static rt_func sslf_cert_pb = {
    .fn = ssl_cert_public_bytes, .name = "Certificate.public_bytes",
    .nparams = 2, .ndefaults = 1, .defaults = ssl_cert_pb_defs, .pnames = ssl_cert_pb_pnames,
};
static rt_slot ssl_cert_slots[] = {
    RT_SLOT_FN("__del__", sslf_cert_del),
    RT_SLOT_FN("public_bytes", sslf_cert_pb),
    RT_SLOT_FN("get_info", sslf_cert_get_info),
};
static rt_class ssl_cert_class = {
    .name = "Certificate",
    .slots = ssl_cert_slots,
    .nslots = (int32_t)(sizeof ssl_cert_slots / sizeof ssl_cert_slots[0]),
    .size = sizeof(rt_ssl_cert_obj),
};

/* _SSLContext */
static const char *const ssl_ctx_new_pnames[2] = { "cls", "protocol" };
static rt_val ssl_ctx_new_defs[1] = { RT_VAL_INT_INIT(PY_SSL_VERSION_TLS) };
static rt_func sslf_ctx_new = {
    .fn = ssl_ctx_new, .name = "_SSLContext.__new__",
    .nparams = 2, .ndefaults = 1, .defaults = ssl_ctx_new_defs, .pnames = ssl_ctx_new_pnames,
};
SYS_FUNC(sslf_ctx_del, ssl_ctx_del, "_SSLContext.__del__");
SYS_FUNC(sslf_ctx_get_proto, ssl_ctx_get_protocol, "_SSLContext.protocol");
SYS_FUNC(sslf_ctx_get_vm, ssl_ctx_get_verify_mode, "_SSLContext.verify_mode");
SYS_FUNC(sslf_ctx_set_vm, ssl_ctx_set_verify_mode, "_SSLContext.verify_mode");
SYS_FUNC(sslf_ctx_get_ch, ssl_ctx_get_check_hostname, "_SSLContext.check_hostname");
SYS_FUNC(sslf_ctx_set_ch, ssl_ctx_set_check_hostname, "_SSLContext.check_hostname");
SYS_FUNC(sslf_ctx_get_opts, ssl_ctx_get_options, "_SSLContext.options");
SYS_FUNC(sslf_ctx_set_opts, ssl_ctx_set_options, "_SSLContext.options");
SYS_FUNC(sslf_ctx_get_vf, ssl_ctx_get_verify_flags, "_SSLContext.verify_flags");
SYS_FUNC(sslf_ctx_set_vf, ssl_ctx_set_verify_flags, "_SSLContext.verify_flags");
SYS_FUNC(sslf_ctx_get_minv, ssl_ctx_get_min_version, "_SSLContext.minimum_version");
SYS_FUNC(sslf_ctx_set_minv, ssl_ctx_set_min_version, "_SSLContext.minimum_version");
SYS_FUNC(sslf_ctx_get_maxv, ssl_ctx_get_max_version, "_SSLContext.maximum_version");
SYS_FUNC(sslf_ctx_set_maxv, ssl_ctx_set_max_version, "_SSLContext.maximum_version");
SYS_FUNC(sslf_ctx_get_hf, ssl_ctx_get_host_flags, "_SSLContext._host_flags");
SYS_FUNC(sslf_ctx_set_hf, ssl_ctx_set_host_flags, "_SSLContext._host_flags");
SYS_FUNC(sslf_ctx_get_sni, ssl_ctx_get_sni_callback, "_SSLContext.sni_callback");
SYS_FUNC(sslf_ctx_set_sni, ssl_ctx_set_sni_callback, "_SSLContext.sni_callback");
SYS_FUNC(sslf_ctx_get_msg, ssl_ctx_get_msg_callback, "_SSLContext._msg_callback");
SYS_FUNC(sslf_ctx_set_msg, ssl_ctx_set_msg_callback, "_SSLContext._msg_callback");
SYS_FUNC(sslf_ctx_get_kl, ssl_ctx_get_keylog, "_SSLContext.keylog_filename");
SYS_FUNC(sslf_ctx_set_kl, ssl_ctx_set_keylog, "_SSLContext.keylog_filename");
SYS_FUNC(sslf_ctx_get_pha, ssl_ctx_get_pha, "_SSLContext.post_handshake_auth");
SYS_FUNC(sslf_ctx_set_pha, ssl_ctx_set_pha, "_SSLContext.post_handshake_auth");
SYS_FUNC(sslf_ctx_get_nt, ssl_ctx_get_num_tickets, "_SSLContext.num_tickets");
SYS_FUNC(sslf_ctx_set_nt, ssl_ctx_set_num_tickets, "_SSLContext.num_tickets");
SYS_FUNC(sslf_ctx_get_sl, ssl_ctx_get_sec_level, "_SSLContext.security_level");

static const char *const ssl_lcc_pnames[4] = { "self", "certfile", "keyfile", "password" };
static rt_val ssl_lcc_defs[2] = { RT_VAL_NONE_INIT, RT_VAL_NONE_INIT };
static rt_func sslf_ctx_lcc = {
    .fn = ssl_ctx_load_cert_chain, .name = "_SSLContext.load_cert_chain",
    .nparams = 4, .ndefaults = 2, .defaults = ssl_lcc_defs, .pnames = ssl_lcc_pnames,
};

static const char *const ssl_lvl_pnames[4] = { "self", "cafile", "capath", "cadata" };
static rt_val ssl_lvl_defs[3] = { RT_VAL_NONE_INIT, RT_VAL_NONE_INIT, RT_VAL_NONE_INIT };
static rt_func sslf_ctx_lvl = {
    .fn = ssl_ctx_load_verify_locations, .name = "_SSLContext.load_verify_locations",
    .nparams = 4, .ndefaults = 3, .defaults = ssl_lvl_defs, .pnames = ssl_lvl_pnames,
};

static const char *const ssl_ws_pnames[6] = { "self", "sock", "server_side", "server_hostname", "owner", "session" };
static rt_val ssl_ws_defs[3] = { RT_VAL_NONE_INIT, RT_VAL_NONE_INIT, RT_VAL_NONE_INIT };
static rt_func sslf_ctx_ws = {
    .fn = ssl_ctx_wrap_socket, .name = "_SSLContext._wrap_socket",
    .nparams = 6, .ndefaults = 3, .defaults = ssl_ws_defs, .pnames = ssl_ws_pnames,
};

static const char *const ssl_wb_pnames[7] = { "self", "incoming", "outgoing", "server_side", "server_hostname", "owner", "session" };
static rt_val ssl_wb_defs[3] = { RT_VAL_NONE_INIT, RT_VAL_NONE_INIT, RT_VAL_NONE_INIT };
static rt_func sslf_ctx_wb = {
    .fn = ssl_ctx_wrap_bio, .name = "_SSLContext._wrap_bio",
    .nparams = 7, .ndefaults = 3, .defaults = ssl_wb_defs, .pnames = ssl_wb_pnames,
};

static const char *const ssl_gcc_pnames[2] = { "self", "binary_form" };
static rt_val ssl_gcc_defs[1] = { RT_VAL_BOOL_INIT(0) };
static rt_func sslf_ctx_gcc = {
    .fn = ssl_ctx_get_ca_certs, .name = "_SSLContext.get_ca_certs",
    .nparams = 2, .ndefaults = 1, .defaults = ssl_gcc_defs, .pnames = ssl_gcc_pnames,
};

SYS_FUNC(sslf_ctx_sdvp, ssl_ctx_set_default_verify_paths, "_SSLContext.set_default_verify_paths");
SYS_FUNC(sslf_ctx_sc, ssl_ctx_set_ciphers, "_SSLContext.set_ciphers");
SYS_FUNC(sslf_ctx_scs, ssl_ctx_set_ciphersuites, "_SSLContext.set_ciphersuites");
SYS_FUNC(sslf_ctx_alpn, ssl_ctx_set_alpn_protocols, "_SSLContext._set_alpn_protocols");
SYS_FUNC(sslf_ctx_gc, ssl_ctx_get_ciphers, "_SSLContext.get_ciphers");
SYS_FUNC(sslf_ctx_css, ssl_ctx_cert_store_stats, "_SSLContext.cert_store_stats");
SYS_FUNC(sslf_ctx_ss, ssl_ctx_session_stats, "_SSLContext.session_stats");
SYS_FUNC(sslf_ctx_ecdh, ssl_ctx_set_ecdh_curve, "_SSLContext.set_ecdh_curve");
SYS_FUNC(sslf_ctx_sg, ssl_ctx_set_groups, "_SSLContext.set_groups");
SYS_FUNC(sslf_ctx_csig, ssl_ctx_set_client_sigalgs, "_SSLContext.set_client_sigalgs");
SYS_FUNC(sslf_ctx_ssig, ssl_ctx_set_server_sigalgs, "_SSLContext.set_server_sigalgs");
SYS_FUNC(sslf_ctx_dh, ssl_ctx_load_dh_params, "_SSLContext.load_dh_params");

static rt_slot ssl_ctx_slots[] = {
    RT_SLOT_FN("__new__", sslf_ctx_new),
    RT_SLOT_FN("__del__", sslf_ctx_del),
    RT_SLOT_FN("load_cert_chain", sslf_ctx_lcc),
    RT_SLOT_FN("load_verify_locations", sslf_ctx_lvl),
    RT_SLOT_FN("set_default_verify_paths", sslf_ctx_sdvp),
    RT_SLOT_FN("set_ciphers", sslf_ctx_sc),
    RT_SLOT_FN("set_ciphersuites", sslf_ctx_scs),
    RT_SLOT_FN("_set_alpn_protocols", sslf_ctx_alpn),
    RT_SLOT_FN("_wrap_socket", sslf_ctx_ws),
    RT_SLOT_FN("_wrap_bio", sslf_ctx_wb),
    RT_SLOT_FN("get_ciphers", sslf_ctx_gc),
    RT_SLOT_FN("cert_store_stats", sslf_ctx_css),
    RT_SLOT_FN("get_ca_certs", sslf_ctx_gcc),
    RT_SLOT_FN("session_stats", sslf_ctx_ss),
    RT_SLOT_FN("set_ecdh_curve", sslf_ctx_ecdh),
    RT_SLOT_FN("set_groups", sslf_ctx_sg),
    RT_SLOT_FN("set_client_sigalgs", sslf_ctx_csig),
    RT_SLOT_FN("set_server_sigalgs", sslf_ctx_ssig),
    RT_SLOT_FN("load_dh_params", sslf_ctx_dh),
};

rt_class rt_nc__ssl__SSLContext = {
    .name = "_SSLContext",
    .slots = ssl_ctx_slots,
    .nslots = (int32_t)(sizeof ssl_ctx_slots / sizeof ssl_ctx_slots[0]),
    .size = sizeof(rt_ssl_ctx_obj),
};

/* _SSLSocket */
SYS_FUNC(sslf_sock_del, ssl_sock_del, "_SSLSocket.__del__");
SYS_FUNC(sslf_sock_dh, ssl_sock_do_handshake, "_SSLSocket.do_handshake");
SYS_FUNC(sslf_sock_write, ssl_sock_write, "_SSLSocket.write");
SYS_FUNC(sslf_sock_shut, ssl_sock_shutdown, "_SSLSocket.shutdown");
SYS_FUNC(sslf_sock_pend, ssl_sock_pending, "_SSLSocket.pending");
SYS_FUNC(sslf_sock_ver, ssl_sock_version, "_SSLSocket.version");
SYS_FUNC(sslf_sock_ciph, ssl_sock_cipher, "_SSLSocket.cipher");
SYS_FUNC(sslf_sock_sciph, ssl_sock_shared_ciphers, "_SSLSocket.shared_ciphers");
SYS_FUNC(sslf_sock_alpn, ssl_sock_selected_alpn, "_SSLSocket.selected_alpn_protocol");
SYS_FUNC(sslf_sock_comp, ssl_sock_compression, "_SSLSocket.compression");
SYS_FUNC(sslf_sock_vchain, ssl_sock_get_verified_chain, "_SSLSocket.get_verified_chain");
SYS_FUNC(sslf_sock_uchain, ssl_sock_get_unverified_chain, "_SSLSocket.get_unverified_chain");
SYS_FUNC(sslf_sock_grp, ssl_sock_group, "_SSLSocket.group");
SYS_FUNC(sslf_sock_csig, ssl_sock_client_sigalg, "_SSLSocket.client_sigalg");
SYS_FUNC(sslf_sock_ssig, ssl_sock_server_sigalg, "_SSLSocket.server_sigalg");
SYS_FUNC(sslf_sock_pha, ssl_sock_verify_pha, "_SSLSocket.verify_client_post_handshake");
SYS_FUNC(sslf_sock_ktls, ssl_sock_uses_ktls, "_SSLSocket.uses_ktls");
SYS_FUNC(sslf_sock_get_ctx, ssl_sock_get_context, "_SSLSocket.context");
SYS_FUNC(sslf_sock_set_ctx, ssl_sock_set_context, "_SSLSocket.context");
SYS_FUNC(sslf_sock_get_own, ssl_sock_get_owner, "_SSLSocket.owner");
SYS_FUNC(sslf_sock_set_own, ssl_sock_set_owner, "_SSLSocket.owner");
SYS_FUNC(sslf_sock_get_ss, ssl_sock_get_server_side, "_SSLSocket.server_side");
SYS_FUNC(sslf_sock_get_sh, ssl_sock_get_server_hostname, "_SSLSocket.server_hostname");
SYS_FUNC(sslf_sock_get_sess, ssl_sock_get_session, "_SSLSocket.session");
SYS_FUNC(sslf_sock_set_sess, ssl_sock_set_session, "_SSLSocket.session");
SYS_FUNC(sslf_sock_get_sr, ssl_sock_get_session_reused, "_SSLSocket.session_reused");

static const char *const ssl_read_pnames[3] = { "self", "len", "buffer" };
static rt_val ssl_read_defs[2] = { RT_VAL_INT_INIT(1024), RT_VAL_NONE_INIT };
static rt_func sslf_sock_read = {
    .fn = ssl_sock_read, .name = "_SSLSocket.read",
    .nparams = 3, .ndefaults = 2, .defaults = ssl_read_defs, .pnames = ssl_read_pnames,
};

static const char *const ssl_gpc_pnames[2] = { "self", "binary_form" };
static rt_val ssl_gpc_defs[1] = { RT_VAL_BOOL_INIT(0) };
static rt_func sslf_sock_gpc = {
    .fn = ssl_sock_getpeercert, .name = "_SSLSocket.getpeercert",
    .nparams = 2, .ndefaults = 1, .defaults = ssl_gpc_defs, .pnames = ssl_gpc_pnames,
};

static const char *const ssl_cb_pnames[2] = { "self", "cb_type" };
static rt_val ssl_cb_defs[1] = { RT_VAL_NONE_INIT };
static rt_func sslf_sock_cb = {
    .fn = ssl_sock_get_channel_binding, .name = "_SSLSocket.get_channel_binding",
    .nparams = 2, .ndefaults = 1, .defaults = ssl_cb_defs, .pnames = ssl_cb_pnames,
};

static rt_slot ssl_sock_slots[] = {
    RT_SLOT_FN("__del__", sslf_sock_del),
    RT_SLOT_FN("do_handshake", sslf_sock_dh),
    RT_SLOT_FN("read", sslf_sock_read),
    RT_SLOT_FN("write", sslf_sock_write),
    RT_SLOT_FN("shutdown", sslf_sock_shut),
    RT_SLOT_FN("pending", sslf_sock_pend),
    RT_SLOT_FN("version", sslf_sock_ver),
    RT_SLOT_FN("cipher", sslf_sock_ciph),
    RT_SLOT_FN("shared_ciphers", sslf_sock_sciph),
    RT_SLOT_FN("selected_alpn_protocol", sslf_sock_alpn),
    RT_SLOT_FN("compression", sslf_sock_comp),
    RT_SLOT_FN("getpeercert", sslf_sock_gpc),
    RT_SLOT_FN("get_verified_chain", sslf_sock_vchain),
    RT_SLOT_FN("get_unverified_chain", sslf_sock_uchain),
    RT_SLOT_FN("get_channel_binding", sslf_sock_cb),
    RT_SLOT_FN("group", sslf_sock_grp),
    RT_SLOT_FN("client_sigalg", sslf_sock_csig),
    RT_SLOT_FN("server_sigalg", sslf_sock_ssig),
    RT_SLOT_FN("verify_client_post_handshake", sslf_sock_pha),
    RT_SLOT_FN("uses_ktls_for_recv", sslf_sock_ktls),
    RT_SLOT_FN("uses_ktls_for_send", sslf_sock_ktls),
};

static rt_class ssl_sock_class = {
    .name = "_SSLSocket",
    .slots = ssl_sock_slots,
    .nslots = (int32_t)(sizeof ssl_sock_slots / sizeof ssl_sock_slots[0]),
    .size = sizeof(rt_ssl_sock_obj),
};

/* Module functions */
static const char *const ssl_t2o_pnames[2] = { "txt", "name" };
static rt_val ssl_t2o_defs[1] = { RT_VAL_BOOL_INIT(0) };
static rt_func sslf_mod_txt2obj = {
    .fn = ssl_mod_txt2obj, .name = "_ssl.txt2obj",
    .nparams = 2, .ndefaults = 1, .defaults = ssl_t2o_defs, .pnames = ssl_t2o_pnames,
};
SYS_FUNC(sslf_mod_nid2obj, ssl_mod_nid2obj, "_ssl.nid2obj");
SYS_FUNC(sslf_mod_dvp, ssl_mod_get_default_verify_paths, "_ssl.get_default_verify_paths");
SYS_FUNC(sslf_mod_rbytes, ssl_mod_rand_bytes, "_ssl.RAND_bytes");
SYS_FUNC(sslf_mod_rstat, ssl_mod_rand_status, "_ssl.RAND_status");
SYS_FUNC(sslf_mod_radd, ssl_mod_rand_add, "_ssl.RAND_add");
SYS_FUNC(sslf_mod_sigalgs, ssl_mod_get_sigalgs, "_ssl.get_sigalgs");
SYS_FUNC(sslf_mod_tdc, ssl_mod_test_decode_cert, "_ssl._test_decode_cert");

static void ssl_set_rw_prop(rt_class *cls, const char *name, rt_func *getter, rt_func *setter)
{
    rt_val p = rt_property_new(sys_func_val(getter), sys_func_val(setter), rt_val_none(), rt_val_none());
    ntab_put((ntab **)&cls->extra, rt_name_c(name), p);
}

static void ssl_init_classes(void)
{
    if (ssl_classes_ready) return;
    ssl_classes_ready = 1;
    rt_cls_enable();

    ssl_error_class.slots = ssl_err_slots;
    ssl_error_class.nslots = 1;

    rt_class_init(&ssl_error_class);
    rt_class_init(&ssl_zero_return_class);
    rt_class_init(&ssl_want_read_class);
    rt_class_init(&ssl_want_write_class);
    rt_class_init(&ssl_syscall_class);
    rt_class_init(&ssl_eof_class);
    rt_class_init(&ssl_cert_verify_class);
    rt_class_init(&ssl_bio_class);
    rt_class_init(&ssl_session_class);
    rt_class_init(&ssl_cert_class);
    rt_class_init(&rt_nc__ssl__SSLContext);
    rt_class_init(&ssl_sock_class);

    ntab_put((ntab **)&ssl_error_class.extra, rt_name_c("__module__"), sys_cstr("ssl"));
    ntab_put((ntab **)&ssl_zero_return_class.extra, rt_name_c("__module__"), sys_cstr("ssl"));
    ntab_put((ntab **)&ssl_want_read_class.extra, rt_name_c("__module__"), sys_cstr("ssl"));
    ntab_put((ntab **)&ssl_want_write_class.extra, rt_name_c("__module__"), sys_cstr("ssl"));
    ntab_put((ntab **)&ssl_syscall_class.extra, rt_name_c("__module__"), sys_cstr("ssl"));
    ntab_put((ntab **)&ssl_eof_class.extra, rt_name_c("__module__"), sys_cstr("ssl"));
    ntab_put((ntab **)&ssl_cert_verify_class.extra, rt_name_c("__module__"), sys_cstr("ssl"));
    ntab_put((ntab **)&ssl_bio_class.extra, rt_name_c("__module__"), sys_cstr("_ssl"));
    ntab_put((ntab **)&ssl_session_class.extra, rt_name_c("__module__"), sys_cstr("_ssl"));
    ntab_put((ntab **)&ssl_cert_class.extra, rt_name_c("__module__"), sys_cstr("_ssl"));
    ntab_put((ntab **)&rt_nc__ssl__SSLContext.extra, rt_name_c("__module__"), sys_cstr("_ssl"));
    ntab_put((ntab **)&ssl_sock_class.extra, rt_name_c("__module__"), sys_cstr("_ssl"));

    io_set_prop(&ssl_bio_class, "pending", &sslf_bio_pending);
    io_set_prop(&ssl_bio_class, "eof", &sslf_bio_eof);

    io_set_prop(&ssl_session_class, "id", &sslf_sess_id);
    io_set_prop(&ssl_session_class, "time", &sslf_sess_time);
    io_set_prop(&ssl_session_class, "timeout", &sslf_sess_timeout);
    io_set_prop(&ssl_session_class, "ticket_lifetime_hint", &sslf_sess_tlh);
    io_set_prop(&ssl_session_class, "has_ticket", &sslf_sess_ht);

    io_set_prop(&rt_nc__ssl__SSLContext, "protocol", &sslf_ctx_get_proto);
    ssl_set_rw_prop(&rt_nc__ssl__SSLContext, "verify_mode", &sslf_ctx_get_vm, &sslf_ctx_set_vm);
    ssl_set_rw_prop(&rt_nc__ssl__SSLContext, "check_hostname", &sslf_ctx_get_ch, &sslf_ctx_set_ch);
    ssl_set_rw_prop(&rt_nc__ssl__SSLContext, "options", &sslf_ctx_get_opts, &sslf_ctx_set_opts);
    ssl_set_rw_prop(&rt_nc__ssl__SSLContext, "verify_flags", &sslf_ctx_get_vf, &sslf_ctx_set_vf);
    ssl_set_rw_prop(&rt_nc__ssl__SSLContext, "minimum_version", &sslf_ctx_get_minv, &sslf_ctx_set_minv);
    ssl_set_rw_prop(&rt_nc__ssl__SSLContext, "maximum_version", &sslf_ctx_get_maxv, &sslf_ctx_set_maxv);
    ssl_set_rw_prop(&rt_nc__ssl__SSLContext, "_host_flags", &sslf_ctx_get_hf, &sslf_ctx_set_hf);
    ssl_set_rw_prop(&rt_nc__ssl__SSLContext, "sni_callback", &sslf_ctx_get_sni, &sslf_ctx_set_sni);
    ssl_set_rw_prop(&rt_nc__ssl__SSLContext, "_msg_callback", &sslf_ctx_get_msg, &sslf_ctx_set_msg);
    ssl_set_rw_prop(&rt_nc__ssl__SSLContext, "keylog_filename", &sslf_ctx_get_kl, &sslf_ctx_set_kl);
    ssl_set_rw_prop(&rt_nc__ssl__SSLContext, "post_handshake_auth", &sslf_ctx_get_pha, &sslf_ctx_set_pha);
    ssl_set_rw_prop(&rt_nc__ssl__SSLContext, "num_tickets", &sslf_ctx_get_nt, &sslf_ctx_set_nt);
    io_set_prop(&rt_nc__ssl__SSLContext, "security_level", &sslf_ctx_get_sl);

    ssl_set_rw_prop(&ssl_sock_class, "context", &sslf_sock_get_ctx, &sslf_sock_set_ctx);
    ssl_set_rw_prop(&ssl_sock_class, "owner", &sslf_sock_get_own, &sslf_sock_set_own);
    io_set_prop(&ssl_sock_class, "server_side", &sslf_sock_get_ss);
    io_set_prop(&ssl_sock_class, "server_hostname", &sslf_sock_get_sh);
    ssl_set_rw_prop(&ssl_sock_class, "session", &sslf_sock_get_sess, &sslf_sock_set_sess);
    io_set_prop(&ssl_sock_class, "session_reused", &sslf_sock_get_sr);
}

static rt_val ssl_version_tuple(unsigned long v)
{
    rt_tuple *t = rt_tuple_new(5);
    t->items[0] = rt_val_int((int64_t)((v >> 28) & 0xffUL));
    t->items[1] = rt_val_int((int64_t)((v >> 20) & 0xffUL));
    t->items[2] = rt_val_int((int64_t)((v >> 12) & 0xffUL));
    t->items[3] = rt_val_int((int64_t)((v >> 4) & 0xffUL));
    t->items[4] = rt_val_int((int64_t)(v & 0xfUL));
    return rt_val_tuple(t);
}

#define SSL_ADD_I(m, name, val) nm_set((m), (name), rt_val_int((int64_t)(val)))
#define SSL_ADD_B(m, name, val) nm_set((m), (name), rt_val_bool((val) != 0))

static void nm_build__ssl(rt_obj *m)
{
    ssl_init_classes();

    /* Classes & exceptions */
    nm_set(m, "_SSLContext", rt_val_class(&rt_nc__ssl__SSLContext));
    nm_set(m, "_SSLSocket", rt_val_class(&ssl_sock_class));
    nm_set(m, "MemoryBIO", rt_val_class(&ssl_bio_class));
    nm_set(m, "SSLSession", rt_val_class(&ssl_session_class));
    nm_set(m, "Certificate", rt_val_class(&ssl_cert_class));
    nm_set(m, "SSLError", rt_val_class(&ssl_error_class));
    nm_set(m, "SSLZeroReturnError", rt_val_class(&ssl_zero_return_class));
    nm_set(m, "SSLWantReadError", rt_val_class(&ssl_want_read_class));
    nm_set(m, "SSLWantWriteError", rt_val_class(&ssl_want_write_class));
    nm_set(m, "SSLSyscallError", rt_val_class(&ssl_syscall_class));
    nm_set(m, "SSLEOFError", rt_val_class(&ssl_eof_class));
    nm_set(m, "SSLCertVerificationError", rt_val_class(&ssl_cert_verify_class));

    /* Version info */
    unsigned long vnum = OpenSSL_version_num();
    nm_set(m, "OPENSSL_VERSION", sys_cstr(OpenSSL_version(OPENSSL_VERSION)));
    nm_set(m, "OPENSSL_VERSION_NUMBER", rt_val_int((int64_t)vnum));
    nm_set(m, "OPENSSL_VERSION_INFO", ssl_version_tuple(vnum));
    nm_set(m, "_OPENSSL_API_VERSION", ssl_version_tuple((unsigned long)OPENSSL_VERSION_NUMBER));
    nm_set(m, "_DEFAULT_CIPHERS", sys_cstr(ssl_default_ciphers));

    /* Functions */
    nm_set(m, "txt2obj", sys_func_val(&sslf_mod_txt2obj));
    nm_set(m, "nid2obj", sys_func_val(&sslf_mod_nid2obj));
    nm_set(m, "get_default_verify_paths", sys_func_val(&sslf_mod_dvp));
    nm_set(m, "RAND_bytes", sys_func_val(&sslf_mod_rbytes));
    nm_set(m, "RAND_status", sys_func_val(&sslf_mod_rstat));
    nm_set(m, "RAND_add", sys_func_val(&sslf_mod_radd));
    nm_set(m, "get_sigalgs", sys_func_val(&sslf_mod_sigalgs));
    nm_set(m, "_test_decode_cert", sys_func_val(&sslf_mod_tdc));

    /* Protocol constants */
    SSL_ADD_I(m, "PROTOCOL_TLS", PY_SSL_VERSION_TLS);
    SSL_ADD_I(m, "PROTOCOL_SSLv23", PY_SSL_VERSION_TLS);
    SSL_ADD_I(m, "PROTOCOL_TLS_CLIENT", PY_SSL_VERSION_TLS_CLIENT);
    SSL_ADD_I(m, "PROTOCOL_TLS_SERVER", PY_SSL_VERSION_TLS_SERVER);

    /* TLSVersion PROTO_* */
    SSL_ADD_I(m, "PROTO_MINIMUM_SUPPORTED", PY_PROTO_MINIMUM_SUPPORTED);
    SSL_ADD_I(m, "PROTO_MAXIMUM_SUPPORTED", PY_PROTO_MAXIMUM_SUPPORTED);
    SSL_ADD_I(m, "PROTO_SSLv3", SSL3_VERSION);
    SSL_ADD_I(m, "PROTO_TLSv1", TLS1_VERSION);
    SSL_ADD_I(m, "PROTO_TLSv1_1", TLS1_1_VERSION);
    SSL_ADD_I(m, "PROTO_TLSv1_2", TLS1_2_VERSION);
    SSL_ADD_I(m, "PROTO_TLSv1_3", TLS1_3_VERSION);

    /* Verify modes */
    SSL_ADD_I(m, "CERT_NONE", PY_SSL_CERT_NONE);
    SSL_ADD_I(m, "CERT_OPTIONAL", PY_SSL_CERT_OPTIONAL);
    SSL_ADD_I(m, "CERT_REQUIRED", PY_SSL_CERT_REQUIRED);

    /* Verify flags */
    SSL_ADD_I(m, "VERIFY_DEFAULT", 0);
    SSL_ADD_I(m, "VERIFY_CRL_CHECK_LEAF", X509_V_FLAG_CRL_CHECK);
    SSL_ADD_I(m, "VERIFY_CRL_CHECK_CHAIN", X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL);
    SSL_ADD_I(m, "VERIFY_X509_STRICT", X509_V_FLAG_X509_STRICT);
    SSL_ADD_I(m, "VERIFY_X509_TRUSTED_FIRST", X509_V_FLAG_TRUSTED_FIRST);
    SSL_ADD_I(m, "VERIFY_ALLOW_PROXY_CERTS", X509_V_FLAG_ALLOW_PROXY_CERTS);
    SSL_ADD_I(m, "VERIFY_X509_PARTIAL_CHAIN", X509_V_FLAG_PARTIAL_CHAIN);

    /* Options */
    SSL_ADD_I(m, "OP_ALL", SSL_OP_ALL);
    SSL_ADD_I(m, "OP_NO_SSLv2", 0);
    SSL_ADD_I(m, "OP_NO_SSLv3", SSL_OP_NO_SSLv3);
    SSL_ADD_I(m, "OP_NO_TLSv1", SSL_OP_NO_TLSv1);
    SSL_ADD_I(m, "OP_NO_TLSv1_1", SSL_OP_NO_TLSv1_1);
    SSL_ADD_I(m, "OP_NO_TLSv1_2", SSL_OP_NO_TLSv1_2);
    SSL_ADD_I(m, "OP_NO_TLSv1_3", SSL_OP_NO_TLSv1_3);
    SSL_ADD_I(m, "OP_CIPHER_SERVER_PREFERENCE", SSL_OP_CIPHER_SERVER_PREFERENCE);
    SSL_ADD_I(m, "OP_SINGLE_DH_USE", SSL_OP_SINGLE_DH_USE);
    SSL_ADD_I(m, "OP_SINGLE_ECDH_USE", SSL_OP_SINGLE_ECDH_USE);
    SSL_ADD_I(m, "OP_NO_COMPRESSION", SSL_OP_NO_COMPRESSION);
    SSL_ADD_I(m, "OP_NO_TICKET", SSL_OP_NO_TICKET);
    SSL_ADD_I(m, "OP_NO_RENEGOTIATION", SSL_OP_NO_RENEGOTIATION);
    SSL_ADD_I(m, "OP_ENABLE_MIDDLEBOX_COMPAT", SSL_OP_ENABLE_MIDDLEBOX_COMPAT);
#ifdef SSL_OP_IGNORE_UNEXPECTED_EOF
    SSL_ADD_I(m, "OP_IGNORE_UNEXPECTED_EOF", SSL_OP_IGNORE_UNEXPECTED_EOF);
#endif
#ifdef SSL_OP_LEGACY_SERVER_CONNECT
    SSL_ADD_I(m, "OP_LEGACY_SERVER_CONNECT", SSL_OP_LEGACY_SERVER_CONNECT);
#endif
#ifdef SSL_OP_ENABLE_KTLS
    SSL_ADD_I(m, "OP_ENABLE_KTLS", SSL_OP_ENABLE_KTLS);
#endif

    /* Feature booleans */
    SSL_ADD_B(m, "HAS_SNI", 1);
    SSL_ADD_B(m, "HAS_ECDH", 1);
    SSL_ADD_B(m, "HAS_NPN", 0);
    SSL_ADD_B(m, "HAS_ALPN", 1);
    SSL_ADD_B(m, "HAS_SSLv2", 0);
    SSL_ADD_B(m, "HAS_SSLv3", 0);
    SSL_ADD_B(m, "HAS_TLSv1", 1);
    SSL_ADD_B(m, "HAS_TLSv1_1", 1);
    SSL_ADD_B(m, "HAS_TLSv1_2", 1);
    SSL_ADD_B(m, "HAS_TLSv1_3", 1);
    SSL_ADD_B(m, "HAS_PSK", 1);
    SSL_ADD_B(m, "HAS_PSK_TLS13", 1);
    SSL_ADD_B(m, "HAS_PHA", 1);
    SSL_ADD_B(m, "HAS_TLS_UNIQUE", 1);

    /* Host flags */
    SSL_ADD_I(m, "HOSTFLAG_ALWAYS_CHECK_SUBJECT", X509_CHECK_FLAG_ALWAYS_CHECK_SUBJECT);
    SSL_ADD_I(m, "HOSTFLAG_NO_WILDCARDS", X509_CHECK_FLAG_NO_WILDCARDS);
    SSL_ADD_I(m, "HOSTFLAG_NO_PARTIAL_WILDCARDS", X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
    SSL_ADD_I(m, "HOSTFLAG_MULTI_LABEL_WILDCARDS", X509_CHECK_FLAG_MULTI_LABEL_WILDCARDS);
    SSL_ADD_I(m, "HOSTFLAG_SINGLE_LABEL_SUBDOMAINS", X509_CHECK_FLAG_SINGLE_LABEL_SUBDOMAINS);
    SSL_ADD_I(m, "HOSTFLAG_NEVER_CHECK_SUBJECT", X509_CHECK_FLAG_NEVER_CHECK_SUBJECT);

    /* Encodings */
    SSL_ADD_I(m, "ENCODING_PEM", PY_SSL_ENCODING_PEM);
    SSL_ADD_I(m, "ENCODING_DER", PY_SSL_ENCODING_DER);

    /* Error numbers */
    SSL_ADD_I(m, "SSL_ERROR_SSL", PY_SSL_ERROR_SSL);
    SSL_ADD_I(m, "SSL_ERROR_WANT_READ", PY_SSL_ERROR_WANT_READ);
    SSL_ADD_I(m, "SSL_ERROR_WANT_WRITE", PY_SSL_ERROR_WANT_WRITE);
    SSL_ADD_I(m, "SSL_ERROR_WANT_X509_LOOKUP", PY_SSL_ERROR_WANT_X509_LOOKUP);
    SSL_ADD_I(m, "SSL_ERROR_SYSCALL", PY_SSL_ERROR_SYSCALL);
    SSL_ADD_I(m, "SSL_ERROR_ZERO_RETURN", PY_SSL_ERROR_ZERO_RETURN);
    SSL_ADD_I(m, "SSL_ERROR_WANT_CONNECT", PY_SSL_ERROR_WANT_CONNECT);
    SSL_ADD_I(m, "SSL_ERROR_EOF", PY_SSL_ERROR_EOF);
    SSL_ADD_I(m, "SSL_ERROR_INVALID_ERROR_CODE", PY_SSL_ERROR_INVALID_ERROR_CODE);

    /* Alert descriptions */
    SSL_ADD_I(m, "ALERT_DESCRIPTION_CLOSE_NOTIFY", 0);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_UNEXPECTED_MESSAGE", 10);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_BAD_RECORD_MAC", 20);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_RECORD_OVERFLOW", 22);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_DECOMPRESSION_FAILURE", 30);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_HANDSHAKE_FAILURE", 40);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_BAD_CERTIFICATE", 42);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_UNSUPPORTED_CERTIFICATE", 43);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_CERTIFICATE_REVOKED", 44);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_CERTIFICATE_EXPIRED", 45);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_CERTIFICATE_UNKNOWN", 46);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_ILLEGAL_PARAMETER", 47);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_UNKNOWN_CA", 48);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_ACCESS_DENIED", 49);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_DECODE_ERROR", 50);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_DECRYPT_ERROR", 51);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_PROTOCOL_VERSION", 70);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_INSUFFICIENT_SECURITY", 71);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_INTERNAL_ERROR", 80);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_USER_CANCELLED", 90);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_NO_RENEGOTIATION", 100);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_UNSUPPORTED_EXTENSION", 110);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_CERTIFICATE_UNOBTAINABLE", 111);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_UNRECOGNIZED_NAME", 112);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_BAD_CERTIFICATE_STATUS_RESPONSE", 113);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_BAD_CERTIFICATE_HASH_VALUE", 114);
    SSL_ADD_I(m, "ALERT_DESCRIPTION_UNKNOWN_PSK_IDENTITY", 115);
}

void rt_reg_mod__ssl(void) { rt_native_register("_ssl", nm_build__ssl); }
