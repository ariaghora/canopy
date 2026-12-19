/* canopy runtime: native core `cmath` (C in CPython: Modules/cmathmodule.c).
 * Included by rt_core_cmath.c (and rt.c amalgamation). Decoupled via rt_reg_mod_cmath() so
 * programs that never import cmath link zero bytes of this translation unit.
 * Plain ISO C11 only: uses <math.h> / <float.h> / <errno.h> + rt_complex (no C99 _Complex). */

#define CM_PI       3.14159265358979323846264338327950288
#define CM_E        2.71828182845904523536028747135266250
#define CM_TAU      6.28318530717958647692528676655900577
#define CM_PI_2     1.57079632679489661923132169163975144
#define CM_PI_4     0.78539816339744830961566084581987572
#define CM_PI_34    2.35619449019234492884698253745962716
#define CM_LN2      0.69314718055994530941723212145817657
#define CM_LN10     2.30258509299404568401799145468436421

#define CM_LARGE_DOUBLE      (DBL_MAX / 4.0)
#define CM_SQRT_LARGE_DOUBLE 6.7039039649712985e+153       /* sqrt(DBL_MAX / 4.0) */
#define CM_LOG_LARGE_DOUBLE  708.3964185322641             /* log(DBL_MAX / 4.0) */
#define CM_SQRT_DBL_MIN      1.4916681462400413e-154       /* sqrt(DBL_MIN) */
#define CM_SQRT_SCALE_UP     (2 * (DBL_MANT_DIG / 2) + 2)  /* even, >= DBL_MANT_DIG + 1 */
#define CM_SQRT_SCALE_DOWN   (-(CM_SQRT_SCALE_UP / 2))

/* Classification of a double component for the 7x7 C99 Annex G / CPython special-value tables. */
enum cm_st {
    CM_NINF = 0,
    CM_NEG  = 1,
    CM_NZERO = 2,
    CM_PZERO = 3,
    CM_POS  = 4,
    CM_INF  = 5,
    CM_NAN  = 6
};

static enum cm_st cm_classify(double x)
{
    if (isfinite(x)) {
        if (x != 0.0) return x > 0.0 ? CM_POS : CM_NEG;
        return signbit(x) ? CM_NZERO : CM_PZERO;
    }
    if (isinf(x)) return x > 0.0 ? CM_INF : CM_NINF;
    return CM_NAN;
}

/* Compact integer codes for 7x7 special-value tables (avoids non-constant float initializers in strict ISO C11). */
enum {
    CV_U = 0,    /* finite cell: unused when !isfinite */
    CV_N,        /* NaN */
    CV_INF,      /* +inf */
    CV_NINF,     /* -inf */
    CV_P0,       /* +0.0 */
    CV_N0,       /* -0.0 */
    CV_P1,       /* +1.0 */
    CV_N1,       /* -1.0 */
    CV_P,        /* +pi */
    CV_NP,       /* -pi */
    CV_P12,      /* +pi/2 */
    CV_NP12,     /* -pi/2 */
    CV_P14,      /* +pi/4 */
    CV_NP14,     /* -pi/4 */
    CV_P34,      /* +3*pi/4 */
    CV_NP34,     /* -3*pi/4 */
    CV_EDOM,     /* domain error */
    CV_TRIG      /* depends on cos/sin(y) */
};

static double cm_decode(uint8_t code)
{
    switch (code) {
    case CV_N:    return (double)NAN;
    case CV_INF:  return (double)INFINITY;
    case CV_NINF: return -(double)INFINITY;
    case CV_P0:   return 0.0;
    case CV_N0:   return copysign(0.0, -1.0);
    case CV_P1:   return 1.0;
    case CV_N1:   return -1.0;
    case CV_P:    return CM_PI;
    case CV_NP:   return -CM_PI;
    case CV_P12:  return CM_PI_2;
    case CV_NP12: return -CM_PI_2;
    case CV_P14:  return CM_PI_4;
    case CV_NP14: return -CM_PI_4;
    case CV_P34:  return CM_PI_34;
    case CV_NP34: return -CM_PI_34;
    default:      return (double)NAN;
    }
}

static rt_complex cm_lookup(const uint8_t tbl[7][7][2], enum cm_st cx, enum cm_st cy)
{
    uint8_t a = tbl[cx][cy][0];
    uint8_t b = tbl[cx][cy][1];
    if (a == CV_EDOM) {
        errno = EDOM;
        return (rt_complex){ (double)NAN, (double)NAN };
    }
    return (rt_complex){ cm_decode(a), cm_decode(b) };
}

#define CM_C(a, b) { CV_##a, CV_##b }
#define CM_U       { CV_U, CV_U }
#define CM_EDOM    { CV_EDOM, CV_EDOM }
#define CM_TRIG    { CV_TRIG, CV_TRIG }

static const uint8_t cm_acos_tbl[7][7][2] = {
    { CM_C(P34,INF), CM_C(P,INF),   CM_C(P,INF),   CM_C(P,NINF),  CM_C(P,NINF),  CM_C(P34,NINF), CM_C(N,INF)  },
    { CM_C(P12,INF), CM_U,          CM_U,          CM_U,          CM_U,          CM_C(P12,NINF), CM_C(N,N)    },
    { CM_C(P12,INF), CM_U,          CM_U,          CM_U,          CM_U,          CM_C(P12,NINF), CM_C(P12,N)  },
    { CM_C(P12,INF), CM_U,          CM_U,          CM_U,          CM_U,          CM_C(P12,NINF), CM_C(P12,N)  },
    { CM_C(P12,INF), CM_U,          CM_U,          CM_U,          CM_U,          CM_C(P12,NINF), CM_C(N,N)    },
    { CM_C(P14,INF), CM_C(P0,INF),  CM_C(P0,INF),  CM_C(P0,NINF), CM_C(P0,NINF), CM_C(P14,NINF), CM_C(N,INF)  },
    { CM_C(N,INF),   CM_C(N,N),     CM_C(N,N),     CM_C(N,N),     CM_C(N,N),     CM_C(N,NINF),   CM_C(N,N)    }
};

static const uint8_t cm_acosh_tbl[7][7][2] = {
    { CM_C(INF,NP34), CM_C(INF,NP),  CM_C(INF,NP),  CM_C(INF,P),   CM_C(INF,P),   CM_C(INF,P34),  CM_C(INF,N)  },
    { CM_C(INF,NP12), CM_U,          CM_U,          CM_U,          CM_U,          CM_C(INF,P12),  CM_C(N,N)    },
    { CM_C(INF,NP12), CM_U,          CM_U,          CM_U,          CM_U,          CM_C(INF,P12),  CM_C(N,P12)  },
    { CM_C(INF,NP12), CM_U,          CM_U,          CM_U,          CM_U,          CM_C(INF,P12),  CM_C(N,P12)  },
    { CM_C(INF,NP12), CM_U,          CM_U,          CM_U,          CM_U,          CM_C(INF,P12),  CM_C(N,N)    },
    { CM_C(INF,NP14), CM_C(INF,N0),  CM_C(INF,N0),  CM_C(INF,P0),  CM_C(INF,P0),  CM_C(INF,P14),  CM_C(INF,N)  },
    { CM_C(INF,N),    CM_C(N,N),     CM_C(N,N),     CM_C(N,N),     CM_C(N,N),     CM_C(INF,N),    CM_C(N,N)    }
};

static const uint8_t cm_asinh_tbl[7][7][2] = {
    { CM_C(NINF,NP14), CM_C(NINF,N0), CM_C(NINF,N0), CM_C(NINF,P0), CM_C(NINF,P0), CM_C(NINF,P14), CM_C(NINF,N) },
    { CM_C(NINF,NP12), CM_U,          CM_U,          CM_U,          CM_U,          CM_C(NINF,P12), CM_C(N,N)    },
    { CM_C(NINF,NP12), CM_U,          CM_U,          CM_U,          CM_U,          CM_C(NINF,P12), CM_C(N,N)    },
    { CM_C(INF,NP12),  CM_U,          CM_U,          CM_U,          CM_U,          CM_C(INF,P12),  CM_C(N,N)    },
    { CM_C(INF,NP12),  CM_U,          CM_U,          CM_U,          CM_U,          CM_C(INF,P12),  CM_C(N,N)    },
    { CM_C(INF,NP14),  CM_C(INF,N0),  CM_C(INF,N0),  CM_C(INF,P0),  CM_C(INF,P0),  CM_C(INF,P14),  CM_C(INF,N)  },
    { CM_C(INF,N),     CM_C(N,N),     CM_C(N,N0),    CM_C(N,P0),    CM_C(N,N),     CM_C(INF,N),    CM_C(N,N)    }
};

static const uint8_t cm_atanh_tbl[7][7][2] = {
    { CM_C(N0,NP12), CM_C(N0,NP12), CM_C(N0,NP12), CM_C(N0,P12), CM_C(N0,P12), CM_C(N0,P12), CM_C(N0,N) },
    { CM_C(N0,NP12), CM_U,          CM_U,          CM_U,         CM_U,         CM_C(N0,P12), CM_C(N,N)  },
    { CM_C(N0,NP12), CM_U,          CM_U,          CM_U,         CM_U,         CM_C(N0,P12), CM_C(N0,N) },
    { CM_C(P0,NP12), CM_U,          CM_U,          CM_U,         CM_U,         CM_C(P0,P12), CM_C(P0,N) },
    { CM_C(P0,NP12), CM_U,          CM_U,          CM_U,         CM_U,         CM_C(P0,P12), CM_C(N,N)  },
    { CM_C(P0,NP12), CM_C(P0,NP12), CM_C(P0,NP12), CM_C(P0,P12), CM_C(P0,P12), CM_C(P0,P12), CM_C(P0,N) },
    { CM_C(P0,NP12), CM_C(N,N),     CM_C(N,N),     CM_C(N,N),    CM_C(N,N),    CM_C(P0,P12), CM_C(N,N)  }
};

static const uint8_t cm_cosh_tbl[7][7][2] = {
    { CM_EDOM,   CM_TRIG,   CM_C(INF,P0), CM_C(INF,N0), CM_TRIG,   CM_EDOM,   CM_C(INF,N) },
    { CM_EDOM,   CM_U,      CM_U,         CM_U,         CM_U,      CM_EDOM,   CM_C(N,N)   },
    { CM_EDOM,   CM_U,      CM_U,         CM_U,         CM_U,      CM_EDOM,   CM_C(N,P0)  },
    { CM_EDOM,   CM_U,      CM_U,         CM_U,         CM_U,      CM_EDOM,   CM_C(N,P0)  },
    { CM_EDOM,   CM_U,      CM_U,         CM_U,         CM_U,      CM_EDOM,   CM_C(N,N)   },
    { CM_EDOM,   CM_TRIG,   CM_C(INF,N0), CM_C(INF,P0), CM_TRIG,   CM_EDOM,   CM_C(INF,N) },
    { CM_C(N,N), CM_C(N,N), CM_C(N,P0),   CM_C(N,P0),   CM_C(N,N), CM_C(N,N), CM_C(N,N)   }
};

static const uint8_t cm_exp_tbl[7][7][2] = {
    { CM_C(P0,P0), CM_TRIG,   CM_C(P0,N0),  CM_C(P0,P0),  CM_TRIG,   CM_C(P0,P0), CM_C(P0,P0) },
    { CM_EDOM,     CM_U,      CM_U,         CM_U,         CM_U,      CM_EDOM,     CM_C(N,N)   },
    { CM_EDOM,     CM_U,      CM_U,         CM_U,         CM_U,      CM_EDOM,     CM_C(N,N)   },
    { CM_EDOM,     CM_U,      CM_U,         CM_U,         CM_U,      CM_EDOM,     CM_C(N,N)   },
    { CM_EDOM,     CM_U,      CM_U,         CM_U,         CM_U,      CM_EDOM,     CM_C(N,N)   },
    { CM_EDOM,     CM_TRIG,   CM_C(INF,N0), CM_C(INF,P0), CM_TRIG,   CM_EDOM,     CM_C(INF,N) },
    { CM_C(N,N),   CM_C(N,N), CM_C(N,N0),   CM_C(N,P0),   CM_C(N,N), CM_C(N,N),   CM_C(N,N)   }
};

static const uint8_t cm_log_tbl[7][7][2] = {
    { CM_C(INF,NP34), CM_C(INF,NP), CM_C(INF,NP), CM_C(INF,P),  CM_C(INF,P),  CM_C(INF,P34), CM_C(INF,N) },
    { CM_C(INF,NP12), CM_U,         CM_U,         CM_U,         CM_U,         CM_C(INF,P12), CM_C(N,N)   },
    { CM_C(INF,NP12), CM_U,         CM_U,         CM_U,         CM_U,         CM_C(INF,P12), CM_C(N,N)   },
    { CM_C(INF,NP12), CM_U,         CM_U,         CM_U,         CM_U,         CM_C(INF,P12), CM_C(N,N)   },
    { CM_C(INF,NP12), CM_U,         CM_U,         CM_U,         CM_U,         CM_C(INF,P12), CM_C(N,N)   },
    { CM_C(INF,NP14), CM_C(INF,N0), CM_C(INF,N0), CM_C(INF,P0), CM_C(INF,P0), CM_C(INF,P14), CM_C(INF,N) },
    { CM_C(INF,N),    CM_C(N,N),    CM_C(N,N),    CM_C(N,N),    CM_C(N,N),    CM_C(INF,N),   CM_C(N,N)   }
};

static const uint8_t cm_sinh_tbl[7][7][2] = {
    { CM_EDOM,   CM_TRIG,   CM_C(NINF,N0), CM_C(NINF,P0), CM_TRIG,   CM_EDOM,   CM_C(INF,N) },
    { CM_EDOM,   CM_U,      CM_U,          CM_U,          CM_U,      CM_EDOM,   CM_C(N,N)   },
    { CM_EDOM,   CM_U,      CM_U,          CM_U,          CM_U,      CM_EDOM,   CM_C(P0,N)  },
    { CM_EDOM,   CM_U,      CM_U,          CM_U,          CM_U,      CM_EDOM,   CM_C(P0,N)  },
    { CM_EDOM,   CM_U,      CM_U,          CM_U,          CM_U,      CM_EDOM,   CM_C(N,N)   },
    { CM_EDOM,   CM_TRIG,   CM_C(INF,N0),  CM_C(INF,P0),  CM_TRIG,   CM_EDOM,   CM_C(INF,N) },
    { CM_C(N,N), CM_C(N,N), CM_C(N,N0),    CM_C(N,P0),    CM_C(N,N), CM_C(N,N), CM_C(N,N)   }
};

static const uint8_t cm_sqrt_tbl[7][7][2] = {
    { CM_C(INF,NINF), CM_C(P0,NINF), CM_C(P0,NINF), CM_C(P0,INF),  CM_C(P0,INF),  CM_C(INF,INF), CM_C(N,INF) },
    { CM_C(INF,NINF), CM_U,          CM_U,          CM_U,          CM_U,          CM_C(INF,INF), CM_C(N,N)   },
    { CM_C(INF,NINF), CM_U,          CM_U,          CM_U,          CM_U,          CM_C(INF,INF), CM_C(N,N)   },
    { CM_C(INF,NINF), CM_U,          CM_U,          CM_U,          CM_U,          CM_C(INF,INF), CM_C(N,N)   },
    { CM_C(INF,NINF), CM_U,          CM_U,          CM_U,          CM_U,          CM_C(INF,INF), CM_C(N,N)   },
    { CM_C(INF,NINF), CM_C(INF,N0),  CM_C(INF,N0),  CM_C(INF,P0),  CM_C(INF,P0),  CM_C(INF,INF), CM_C(INF,N) },
    { CM_C(INF,NINF), CM_C(N,N),     CM_C(N,N),     CM_C(N,N),     CM_C(N,N),     CM_C(INF,INF), CM_C(N,N)   }
};

static const uint8_t cm_tanh_tbl[7][7][2] = {
    { CM_C(N1,P0), CM_TRIG,   CM_C(N1,N0), CM_C(N1,P0), CM_TRIG,   CM_C(N1,P0), CM_C(N1,P0) },
    { CM_EDOM,     CM_U,      CM_U,        CM_U,        CM_U,      CM_EDOM,     CM_C(N,N)   },
    { CM_EDOM,     CM_U,      CM_U,        CM_U,        CM_U,      CM_EDOM,     CM_C(N0,N)  },
    { CM_EDOM,     CM_U,      CM_U,        CM_U,        CM_U,      CM_EDOM,     CM_C(P0,N)  },
    { CM_EDOM,     CM_U,      CM_U,        CM_U,        CM_U,      CM_EDOM,     CM_C(N,N)   },
    { CM_C(P1,P0), CM_TRIG,   CM_C(P1,N0), CM_C(P1,P0), CM_TRIG,   CM_C(P1,P0), CM_C(P1,P0) },
    { CM_C(N,N),   CM_C(N,N), CM_C(N,N0),  CM_C(N,P0),  CM_C(N,N), CM_C(N,N),   CM_C(N,N)   }
};

static const uint8_t cm_rect_tbl[7][7][2] = {
    { CM_EDOM,     CM_TRIG,   CM_C(NINF,P0), CM_C(NINF,N0), CM_TRIG,   CM_EDOM,     CM_C(INF,N) },
    { CM_EDOM,     CM_U,      CM_U,          CM_U,          CM_U,      CM_EDOM,     CM_C(N,N)   },
    { CM_C(P0,P0), CM_U,      CM_U,          CM_U,          CM_U,      CM_C(P0,P0), CM_C(P0,P0) },
    { CM_C(P0,P0), CM_U,      CM_U,          CM_U,          CM_U,      CM_C(P0,P0), CM_C(P0,P0) },
    { CM_EDOM,     CM_U,      CM_U,          CM_U,          CM_U,      CM_EDOM,     CM_C(N,N)   },
    { CM_EDOM,     CM_TRIG,   CM_C(INF,N0),  CM_C(INF,P0),  CM_TRIG,   CM_EDOM,     CM_C(INF,N) },
    { CM_C(N,N),   CM_C(N,N), CM_C(N,P0),    CM_C(N,P0),    CM_C(N,N), CM_C(N,N),   CM_C(N,N)   }
};

#undef CM_C
#undef CM_U
#undef CM_EDOM
#undef CM_TRIG

/* ======================= argument coercion (CPython PyFloat_AsDouble / PyComplex_AsCComplex) ======================= */

static double cm_as_double(rt_val v)
{
    if (rt_val_is_float(v)) return rt_val_flt(v);
    if (rt_val_is_int(v) || rt_val_is_bool(v)) return (double)rt_val_i48(v);
    if (rt_val_is_big(v)) return rt_big_to_double(v);
    if (rt_val_is_obj(v)) {
        if (rt_cls_ops) {
            rt_val p = rt_cls_ops->pl_self(v);
            if (rt_val_is_float(p)) return rt_val_flt(p);
            if (rt_val_is_int(p) || rt_val_is_bool(p)) return (double)rt_val_i48(p);
            if (rt_val_is_big(p)) return rt_big_to_double(p);
            if (rt_val_is_complex(p)) {
                rt_fail_fmt("TypeError", "must be real number, not %s", tag_name(v));
            }
        }
        rt_val r;
        if (rt_obj_special(v, "__float__", NULL, 0, &r)) {
            if (rt_val_is_float(r)) return rt_val_flt(r);
            if (rt_val_is_obj(r) && rt_cls_ops && rt_cls_ops->pl_unwrap_tag(&r, RT_T_FLOAT)) return rt_val_flt(r);
            rt_fail_fmt("TypeError", "%s.__float__() must return a float, not %s", tag_name(v), tag_name(r));
        }
        if (rt_obj_special(v, "__index__", NULL, 0, &r)) {
            if (rt_val_is_int(r) || rt_val_is_bool(r)) return (double)rt_val_i48(r);
            if (rt_val_is_big(r)) return rt_big_to_double(r);
            if (rt_val_is_obj(r) && rt_cls_ops && rt_cls_ops->pl_unwrap_tag(&r, RT_T_INT)) {
                return rt_val_is_big(r) ? rt_big_to_double(r) : (double)rt_val_i48(r);
            }
            rt_fail_fmt("TypeError", "%s.__index__() must return an int, not %s", tag_name(v), tag_name(r));
        }
    }
    rt_fail_fmt("TypeError", "must be real number, not %s", tag_name(v));
}

static rt_complex cm_as_complex(rt_val v)
{
    if (rt_val_is_complex(v)) return *rt_val_complex_ptr(v);
    if (rt_val_is_obj(v)) {
        if (rt_cls_ops) {
            rt_val p = rt_cls_ops->pl_self(v);
            if (rt_val_is_complex(p)) return *rt_val_complex_ptr(p);
            if (rt_val_is_float(p)) return (rt_complex){ rt_val_flt(p), 0.0 };
            if (rt_val_is_int(p) || rt_val_is_bool(p)) return (rt_complex){ (double)rt_val_i48(p), 0.0 };
            if (rt_val_is_big(p)) return (rt_complex){ rt_big_to_double(p), 0.0 };
        }
        rt_val r;
        if (rt_obj_special(v, "__complex__", NULL, 0, &r)) {
            if (rt_val_is_complex(r)) return *rt_val_complex_ptr(r);
            if (rt_val_is_obj(r) && rt_cls_ops) {
                rt_val p = rt_cls_ops->pl_self(r);
                if (rt_val_is_complex(p)) return *rt_val_complex_ptr(p);
            }
            rt_fail_fmt("TypeError", "%s.__complex__() must return a complex, not %s", tag_name(v), tag_name(r));
        }
    }
    return (rt_complex){ cm_as_double(v), 0.0 };
}

static _Noreturn void cm_math_error(void)
{
    if (errno == ERANGE) rt_fail("OverflowError", "math range error");
    if (errno == EDOM) rt_fail("ValueError", "math domain error");
    rt_fail("ValueError", strerror(errno));
}

/* ======================= core complex math functions (CPython Modules/cmathmodule.c) ======================= */

static rt_complex cm_c_quot(rt_complex a, rt_complex b)
{
    double abs_bre = fabs(b.re);
    double abs_bim = fabs(b.im);
    if (abs_bre >= abs_bim) {
        if (abs_bre == 0.0) {
            errno = EDOM;
            return (rt_complex){ 0.0, 0.0 };
        }
        double ratio = b.im / b.re;
        double denom = b.re + b.im * ratio;
        return (rt_complex){ (a.re + a.im * ratio) / denom, (a.im - a.re * ratio) / denom };
    }
    if (abs_bim > abs_bre) {
        double ratio = b.re / b.im;
        double denom = b.re * ratio + b.im;
        return (rt_complex){ (a.re * ratio + a.im) / denom, (a.im * ratio - a.re) / denom };
    }
    return (rt_complex){ (double)NAN, (double)NAN };
}

static rt_complex cm_c_sqrt(rt_complex z)
{
    if (!isfinite(z.re) || !isfinite(z.im)) {
        return cm_lookup(cm_sqrt_tbl, cm_classify(z.re), cm_classify(z.im));
    }
    if (z.re == 0.0 && z.im == 0.0) {
        return (rt_complex){ 0.0, z.im };
    }
    double ax = fabs(z.re);
    double ay = fabs(z.im);
    double s;
    if (ax < DBL_MIN && ay < DBL_MIN) {
        ax = ldexp(ax, CM_SQRT_SCALE_UP);
        s = ldexp(sqrt((ax + hypot(ax, ldexp(ay, CM_SQRT_SCALE_UP))) / 2.0), CM_SQRT_SCALE_DOWN);
    } else {
        ax /= 8.0;
        s = 2.0 * sqrt(ax + hypot(ax, ay / 8.0));
    }
    double d = ay / (2.0 * s);
    if (z.re >= 0.0) return (rt_complex){ s, copysign(d, z.im) };
    return (rt_complex){ d, copysign(s, z.im) };
}

static rt_complex cm_c_log(rt_complex z)
{
    if (!isfinite(z.re) || !isfinite(z.im)) {
        return cm_lookup(cm_log_tbl, cm_classify(z.re), cm_classify(z.im));
    }
    double ax = fabs(z.re);
    double ay = fabs(z.im);
    rt_complex r;
    if (ax > CM_LARGE_DOUBLE || ay > CM_LARGE_DOUBLE) {
        r.re = log(hypot(ax / 2.0, ay / 2.0)) + CM_LN2;
    } else if (ax < DBL_MIN && ay < DBL_MIN) {
        if (ax > 0.0 || ay > 0.0) {
            r.re = log(hypot(ldexp(ax, DBL_MANT_DIG), ldexp(ay, DBL_MANT_DIG))) - DBL_MANT_DIG * CM_LN2;
        } else {
            errno = EDOM;
            r.re = -(double)INFINITY;
            r.im = atan2(z.im, z.re);
            return r;
        }
    } else {
        double h = hypot(ax, ay);
        if (0.71 <= h && h <= 1.73) {
            double am = ax > ay ? ax : ay;
            double an = ax > ay ? ay : ax;
            r.re = log1p((am - 1.0) * (am + 1.0) + an * an) / 2.0;
        } else {
            r.re = log(h);
        }
    }
    r.im = atan2(z.im, z.re);
    return r;
}

static rt_complex cm_c_log10(rt_complex z)
{
    rt_complex r = cm_c_log(z);
    r.re /= CM_LN10;
    r.im /= CM_LN10;
    return r;
}

static rt_complex cm_c_exp(rt_complex z)
{
    if (!isfinite(z.re) || !isfinite(z.im)) {
        enum cm_st cx = cm_classify(z.re);
        enum cm_st cy = cm_classify(z.im);
        if (cm_exp_tbl[cx][cy][0] == CV_TRIG) {
            if (z.re > 0.0) {
                return (rt_complex){ copysign((double)INFINITY, cos(z.im)), copysign((double)INFINITY, sin(z.im)) };
            }
            return (rt_complex){ copysign(0.0, cos(z.im)), copysign(0.0, sin(z.im)) };
        }
        return cm_lookup(cm_exp_tbl, cx, cy);
    }
    rt_complex r;
    if (z.re > CM_LOG_LARGE_DOUBLE) {
        double l = exp(z.re - 1.0);
        r.re = (l * cos(z.im)) * CM_E;
        r.im = (l * sin(z.im)) * CM_E;
    } else {
        double l = exp(z.re);
        r.re = l * cos(z.im);
        r.im = l * sin(z.im);
    }
    errno = (isinf(r.re) || isinf(r.im)) ? ERANGE : 0;
    return r;
}

static rt_complex cm_c_cosh(rt_complex z)
{
    if (!isfinite(z.re) || !isfinite(z.im)) {
        enum cm_st cx = cm_classify(z.re);
        enum cm_st cy = cm_classify(z.im);
        if (cm_cosh_tbl[cx][cy][0] == CV_TRIG) {
            return (rt_complex){ copysign((double)INFINITY, cos(z.im)), copysign((double)INFINITY, sin(z.im) * z.re) };
        }
        return cm_lookup(cm_cosh_tbl, cx, cy);
    }
    rt_complex r;
    if (fabs(z.re) > CM_LOG_LARGE_DOUBLE) {
        double ch = cosh(fabs(z.re) - 1.0);
        double sh = sinh(fabs(z.re) - 1.0);
        r.re = (ch * cos(z.im)) * CM_E;
        r.im = (copysign(sh, z.re) * sin(z.im)) * CM_E;
    } else {
        r.re = cos(z.im) * cosh(z.re);
        r.im = sin(z.im) * sinh(z.re);
    }
    errno = (isinf(r.re) || isinf(r.im)) ? ERANGE : 0;
    return r;
}

static rt_complex cm_c_sinh(rt_complex z)
{
    if (!isfinite(z.re) || !isfinite(z.im)) {
        enum cm_st cx = cm_classify(z.re);
        enum cm_st cy = cm_classify(z.im);
        if (cm_sinh_tbl[cx][cy][0] == CV_TRIG) {
            return (rt_complex){ copysign((double)INFINITY, cos(z.im) * z.re), copysign((double)INFINITY, sin(z.im)) };
        }
        return cm_lookup(cm_sinh_tbl, cx, cy);
    }
    rt_complex r;
    if (fabs(z.re) > CM_LOG_LARGE_DOUBLE) {
        double ch = cosh(fabs(z.re) - 1.0);
        double sh = sinh(fabs(z.re) - 1.0);
        r.re = (copysign(sh, z.re) * cos(z.im)) * CM_E;
        r.im = (ch * sin(z.im)) * CM_E;
    } else {
        r.re = cos(z.im) * sinh(z.re);
        r.im = sin(z.im) * cosh(z.re);
    }
    errno = (isinf(r.re) || isinf(r.im)) ? ERANGE : 0;
    return r;
}

static rt_complex cm_c_tanh(rt_complex z)
{
    if (!isfinite(z.re) || !isfinite(z.im)) {
        enum cm_st cx = cm_classify(z.re);
        enum cm_st cy = cm_classify(z.im);
        if (cm_tanh_tbl[cx][cy][0] == CV_TRIG) {
            return (rt_complex){ copysign(1.0, z.re), copysign(0.0, sin(z.im) * cos(z.im)) };
        }
        return cm_lookup(cm_tanh_tbl, cx, cy);
    }
    rt_complex r;
    if (fabs(z.re) > CM_LOG_LARGE_DOUBLE) {
        r.re = copysign(1.0, z.re);
        r.im = 4.0 * sin(z.im) * cos(z.im) * exp(-2.0 * fabs(z.re));
    } else {
        double tx = tanh(z.re);
        double ty = tan(z.im);
        double cx = 1.0 / cosh(z.re);
        double txty = tx * ty;
        double denom = 1.0 + txty * txty;
        r.re = tx * (1.0 + ty * ty) / denom;
        r.im = ((ty / denom) * cx) * cx;
    }
    errno = 0;
    return r;
}

static rt_complex cm_c_acos(rt_complex z)
{
    if (!isfinite(z.re) || !isfinite(z.im)) {
        return cm_lookup(cm_acos_tbl, cm_classify(z.re), cm_classify(z.im));
    }
    rt_complex r;
    if (fabs(z.re) > CM_LARGE_DOUBLE || fabs(z.im) > CM_LARGE_DOUBLE) {
        r.re = atan2(fabs(z.im), z.re);
        r.im = copysign(log(hypot(z.re / 2.0, z.im / 2.0)) + CM_LN2 * 2.0, -z.im);
    } else {
        rt_complex s1 = cm_c_sqrt((rt_complex){ 1.0 - z.re, -z.im });
        rt_complex s2 = cm_c_sqrt((rt_complex){ 1.0 + z.re, z.im });
        r.re = 2.0 * atan2(s1.re, s2.re);
        r.im = asinh(s2.re * s1.im - s2.im * s1.re);
    }
    return r;
}

static rt_complex cm_c_acosh(rt_complex z)
{
    if (!isfinite(z.re) || !isfinite(z.im)) {
        return cm_lookup(cm_acosh_tbl, cm_classify(z.re), cm_classify(z.im));
    }
    rt_complex r;
    if (fabs(z.re) > CM_LARGE_DOUBLE || fabs(z.im) > CM_LARGE_DOUBLE) {
        r.re = log(hypot(z.re / 2.0, z.im / 2.0)) + CM_LN2 * 2.0;
        r.im = atan2(z.im, z.re);
    } else {
        rt_complex s1 = cm_c_sqrt((rt_complex){ z.re - 1.0, z.im });
        rt_complex s2 = cm_c_sqrt((rt_complex){ z.re + 1.0, z.im });
        r.re = asinh(s1.re * s2.re + s1.im * s2.im);
        r.im = 2.0 * atan2(s1.im, s2.re);
    }
    return r;
}

static rt_complex cm_c_asinh(rt_complex z)
{
    if (!isfinite(z.re) || !isfinite(z.im)) {
        return cm_lookup(cm_asinh_tbl, cm_classify(z.re), cm_classify(z.im));
    }
    rt_complex r;
    if (fabs(z.re) > CM_LARGE_DOUBLE || fabs(z.im) > CM_LARGE_DOUBLE) {
        r.re = copysign(log(hypot(z.re / 2.0, z.im / 2.0)) + CM_LN2 * 2.0, z.re);
        r.im = atan2(z.im, fabs(z.re));
    } else {
        rt_complex s1 = cm_c_sqrt((rt_complex){ 1.0 + z.im, -z.re });
        rt_complex s2 = cm_c_sqrt((rt_complex){ 1.0 - z.im, z.re });
        r.re = asinh(s1.re * s2.im - s2.re * s1.im);
        r.im = atan2(z.im, s1.re * s2.re - s1.im * s2.im);
    }
    return r;
}

static rt_complex cm_c_atanh(rt_complex z)
{
    if (!isfinite(z.re) || !isfinite(z.im)) {
        return cm_lookup(cm_atanh_tbl, cm_classify(z.re), cm_classify(z.im));
    }
    if (z.re < 0.0) {
        rt_complex r = cm_c_atanh((rt_complex){ -z.re, -z.im });
        return (rt_complex){ -r.re, -r.im };
    }
    double ay = fabs(z.im);
    rt_complex r;
    if (z.re > CM_SQRT_LARGE_DOUBLE || ay > CM_SQRT_LARGE_DOUBLE) {
        double h = hypot(z.re / 2.0, z.im / 2.0);
        r.re = z.re / 4.0 / h / h;
        r.im = -copysign(CM_PI_2, -z.im);
    } else if (z.re == 1.0 && ay < CM_SQRT_DBL_MIN) {
        if (ay == 0.0) {
            errno = EDOM;
            r.re = (double)INFINITY;
            r.im = z.im;
        } else {
            r.re = -log(sqrt(ay) / sqrt(hypot(ay, 2.0)));
            r.im = copysign(atan2(2.0, -ay) / 2.0, z.im);
        }
    } else {
        r.re = log1p(4.0 * z.re / ((1.0 - z.re) * (1.0 - z.re) + ay * ay)) / 4.0;
        r.im = -atan2(-2.0 * z.im, (1.0 - z.re) * (1.0 + z.re) - ay * ay) / 2.0;
    }
    if (!(z.re == 1.0 && ay == 0.0)) errno = 0;
    return r;
}

static rt_complex cm_c_asin(rt_complex z)
{
    rt_complex s = cm_c_asinh((rt_complex){ -z.im, z.re });
    return (rt_complex){ s.im, -s.re };
}

static rt_complex cm_c_atan(rt_complex z)
{
    rt_complex s = cm_c_atanh((rt_complex){ -z.im, z.re });
    return (rt_complex){ s.im, -s.re };
}

static rt_complex cm_c_sin(rt_complex z)
{
    rt_complex s = cm_c_sinh((rt_complex){ -z.im, z.re });
    return (rt_complex){ s.im, -s.re };
}

static rt_complex cm_c_cos(rt_complex z)
{
    return cm_c_cosh((rt_complex){ -z.im, z.re });
}

static rt_complex cm_c_tan(rt_complex z)
{
    rt_complex s = cm_c_tanh((rt_complex){ -z.im, z.re });
    return (rt_complex){ s.im, -s.re };
}

/* ======================= Python-callable wrappers ======================= */

static rt_val cm_unary(rt_val *a, int64_t n, const char *name, rt_complex (*fn)(rt_complex))
{
    if (n != 1) rt_fail_fmt("TypeError", "cmath.%s() takes exactly one argument (%lld given)", name, (long long)n);
    rt_complex z = cm_as_complex(a[0]);
    errno = 0;
    rt_complex r = fn(z);
    if (errno != 0) cm_math_error();
    return rt_val_complex(r.re, r.im);
}

static rt_val cm_acos(rt_val *a, int64_t n)  { return cm_unary(a, n, "acos",  cm_c_acos);  }
static rt_val cm_acosh(rt_val *a, int64_t n) { return cm_unary(a, n, "acosh", cm_c_acosh); }
static rt_val cm_asin(rt_val *a, int64_t n)  { return cm_unary(a, n, "asin",  cm_c_asin);  }
static rt_val cm_asinh(rt_val *a, int64_t n) { return cm_unary(a, n, "asinh", cm_c_asinh); }
static rt_val cm_atan(rt_val *a, int64_t n)  { return cm_unary(a, n, "atan",  cm_c_atan);  }
static rt_val cm_atanh(rt_val *a, int64_t n) { return cm_unary(a, n, "atanh", cm_c_atanh); }
static rt_val cm_cos(rt_val *a, int64_t n)   { return cm_unary(a, n, "cos",   cm_c_cos);   }
static rt_val cm_cosh(rt_val *a, int64_t n)  { return cm_unary(a, n, "cosh",  cm_c_cosh);  }
static rt_val cm_exp(rt_val *a, int64_t n)   { return cm_unary(a, n, "exp",   cm_c_exp);   }
static rt_val cm_log10(rt_val *a, int64_t n) { return cm_unary(a, n, "log10", cm_c_log10); }
static rt_val cm_sin(rt_val *a, int64_t n)   { return cm_unary(a, n, "sin",   cm_c_sin);   }
static rt_val cm_sinh(rt_val *a, int64_t n)  { return cm_unary(a, n, "sinh",  cm_c_sinh);  }
static rt_val cm_sqrt(rt_val *a, int64_t n)  { return cm_unary(a, n, "sqrt",  cm_c_sqrt);  }
static rt_val cm_tan(rt_val *a, int64_t n)   { return cm_unary(a, n, "tan",   cm_c_tan);   }
static rt_val cm_tanh(rt_val *a, int64_t n)  { return cm_unary(a, n, "tanh",  cm_c_tanh);  }

static rt_val cm_log(rt_val *a, int64_t n)
{
    if (n < 1) rt_fail_fmt("TypeError", "log expected at least 1 argument, got %lld", (long long)n);
    if (n > 2) rt_fail_fmt("TypeError", "log expected at most 2 arguments, got %lld", (long long)n);
    rt_complex x = cm_as_complex(a[0]);
    errno = 0;
    x = cm_c_log(x);
    if (n == 2) {
        rt_complex y = cm_as_complex(a[1]);
        errno = 0;
        y = cm_c_log(y);
        x = cm_c_quot(x, y);
    }
    if (errno != 0) cm_math_error();
    return rt_val_complex(x.re, x.im);
}

static rt_val cm_phase(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "cmath.phase() takes exactly one argument (%lld given)", (long long)n);
    rt_complex z = cm_as_complex(a[0]);
    return rt_val_float(atan2(z.im, z.re));
}

static rt_val cm_polar(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "cmath.polar() takes exactly one argument (%lld given)", (long long)n);
    rt_complex z = cm_as_complex(a[0]);
    double r;
    if (isinf(z.re) || isinf(z.im)) {
        r = (double)INFINITY;
    } else if (isnan(z.re) || isnan(z.im)) {
        r = (double)NAN;
    } else {
        r = hypot(z.re, z.im);
        if (isinf(r)) rt_fail("OverflowError", "math range error");
    }
    double phi = atan2(z.im, z.re);
    rt_tuple *t = rt_tuple_new(2);
    t->items[0] = rt_val_float(r);
    t->items[1] = rt_val_float(phi);
    return rt_val_tuple(t);
}

static rt_val cm_rect(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "rect expected 2 arguments, got %lld", (long long)n);
    double r_in = cm_as_double(a[0]);
    double phi = cm_as_double(a[1]);
    errno = 0;
    rt_complex z;
    if (!isfinite(r_in) || !isfinite(phi)) {
        enum cm_st cr = cm_classify(r_in);
        enum cm_st cp = cm_classify(phi);
        if (cm_rect_tbl[cr][cp][0] == CV_TRIG) {
            z.re = copysign((double)INFINITY, r_in * cos(phi));
            z.im = copysign((double)INFINITY, r_in * sin(phi));
        } else {
            z = cm_lookup(cm_rect_tbl, cr, cp);
        }
    } else {
        z.re = r_in * cos(phi);
        z.im = r_in * sin(phi);
    }
    if (errno != 0) cm_math_error();
    return rt_val_complex(z.re, z.im);
}

static rt_val cm_isfinite(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "cmath.isfinite() takes exactly one argument (%lld given)", (long long)n);
    rt_complex z = cm_as_complex(a[0]);
    return rt_val_bool(isfinite(z.re) && isfinite(z.im));
}

static rt_val cm_isinf(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "cmath.isinf() takes exactly one argument (%lld given)", (long long)n);
    rt_complex z = cm_as_complex(a[0]);
    return rt_val_bool(isinf(z.re) || isinf(z.im));
}

static rt_val cm_isnan(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "cmath.isnan() takes exactly one argument (%lld given)", (long long)n);
    rt_complex z = cm_as_complex(a[0]);
    return rt_val_bool(isnan(z.re) || isnan(z.im));
}

/* cmath.isclose(a, b, *, rel_tol=1e-09, abs_tol=0.0) */
static const char *const cm_isclose_names[4] = { "a", "b", "rel_tol", "abs_tol" };

static rt_val *cm_isclose_bind(const rt_func *fn, rt_val *pos, int64_t npos, const char *const *kn, rt_val *kv, int64_t nkw, int64_t *out_n)
{
    const char *name = fn->name;
    if (npos > 2) rt_fail_fmt("TypeError", "%s() takes exactly 2 positional arguments (%lld given)", name, (long long)npos);
    rt_val *full = rt_alloc(4 * sizeof(rt_val));
    int64_t used = 0;
    for (int i = 0; i < 4; i++) {
        full[i] = rt_val_none();
        full[i] = rt_val_dummy();
        if (i < npos) {
            full[i] = pos[i];
            continue;
        }
        for (int64_t j = 0; j < nkw; j++) {
            if (strcmp(kn[j], cm_isclose_names[i]) == 0) {
                full[i] = kv[j];
                used++;
                break;
            }
        }
        if (i < 2 && rt_val_is_dummy(full[i])) {
            rt_fail_fmt("TypeError", "%s() missing required argument '%s' (pos %d)", name, cm_isclose_names[i], i + 1);
        }
    }
    if (used < nkw) {
        for (int i = 0; i < npos; i++) {
            for (int64_t j = 0; j < nkw; j++) {
                if (strcmp(kn[j], cm_isclose_names[i]) == 0) {
                    rt_fail_fmt("TypeError", "argument for %s() given by name ('%s') and position (%d)", name, kn[j], i + 1);
                }
            }
        }
        for (int64_t j = 0; j < nkw; j++) {
            bool known = false;
            for (int i = 0; i < 4; i++) if (strcmp(kn[j], cm_isclose_names[i]) == 0) known = true;
            if (!known) rt_fail_fmt("TypeError", "%s() got an unexpected keyword argument '%s'", name, kn[j]);
        }
    }
    *out_n = 4;
    return full;
}

static rt_val cm_isclose(rt_val *a, int64_t n)
{
    (void)n;
    rt_complex za = cm_as_complex(a[0]);
    rt_complex zb = cm_as_complex(a[1]);
    double rel_tol = rt_val_is_dummy(a[2]) ? 1e-9 : cm_as_double(a[2]);
    double abs_tol = rt_val_is_dummy(a[3]) ? 0.0  : cm_as_double(a[3]);
    if (rel_tol < 0.0 || abs_tol < 0.0) {
        rt_fail("ValueError", "tolerances must be non-negative");
    }
    if (za.re == zb.re && za.im == zb.im) return rt_val_bool(1);
    if (isinf(za.re) || isinf(za.im) || isinf(zb.re) || isinf(zb.im)) return rt_val_bool(0);
    double diff = hypot(zb.re - za.re, zb.im - za.im);
    double abs_a = hypot(za.re, za.im);
    double abs_b = hypot(zb.re, zb.im);
    return rt_val_bool((diff <= fabs(rel_tol * abs_b)) || (diff <= fabs(rel_tol * abs_a)) || (diff <= abs_tol));
}

SYS_FUNC(cmf_acos,     cm_acos,     "cmath.acos");
SYS_FUNC(cmf_acosh,    cm_acosh,    "cmath.acosh");
SYS_FUNC(cmf_asin,     cm_asin,     "cmath.asin");
SYS_FUNC(cmf_asinh,    cm_asinh,    "cmath.asinh");
SYS_FUNC(cmf_atan,     cm_atan,     "cmath.atan");
SYS_FUNC(cmf_atanh,    cm_atanh,    "cmath.atanh");
SYS_FUNC(cmf_cos,      cm_cos,      "cmath.cos");
SYS_FUNC(cmf_cosh,     cm_cosh,     "cmath.cosh");
SYS_FUNC(cmf_exp,      cm_exp,      "cmath.exp");
SYS_FUNC(cmf_isfinite, cm_isfinite, "cmath.isfinite");
SYS_FUNC(cmf_isinf,    cm_isinf,    "cmath.isinf");
SYS_FUNC(cmf_isnan,    cm_isnan,    "cmath.isnan");
SYS_FUNC(cmf_log,      cm_log,      "cmath.log");
SYS_FUNC(cmf_log10,    cm_log10,    "cmath.log10");
SYS_FUNC(cmf_phase,    cm_phase,    "cmath.phase");
SYS_FUNC(cmf_polar,    cm_polar,    "cmath.polar");
SYS_FUNC(cmf_rect,     cm_rect,     "cmath.rect");
SYS_FUNC(cmf_sin,      cm_sin,      "cmath.sin");
SYS_FUNC(cmf_sinh,     cm_sinh,     "cmath.sinh");
SYS_FUNC(cmf_sqrt,     cm_sqrt,     "cmath.sqrt");
SYS_FUNC(cmf_tan,      cm_tan,      "cmath.tan");
SYS_FUNC(cmf_tanh,     cm_tanh,     "cmath.tanh");

static const uint8_t cm_isclose_kwdef[2] = { 1, 1 };
static const rt_sig cm_isclose_sig = { .nposonly = 0, .nkwonly = 2, .varargs = 0, .varkw = 0, .kwhasdef = cm_isclose_kwdef, .bind = cm_isclose_bind };
static rt_func cmf_isclose = { .fn = cm_isclose, .name = "isclose", .nparams = -1, .sig = &cm_isclose_sig };

static void nm_build_cmath(rt_obj *m)
{
    nm_set(m, "pi",       rt_val_float(CM_PI));
    nm_set(m, "e",        rt_val_float(CM_E));
    nm_set(m, "tau",      rt_val_float(CM_TAU));
    nm_set(m, "inf",      rt_val_float((double)INFINITY));
    nm_set(m, "infj",     rt_val_complex(0.0, (double)INFINITY));
    nm_set(m, "nan",      rt_val_float((double)NAN));
    nm_set(m, "nanj",     rt_val_complex(0.0, (double)NAN));
    nm_set(m, "acos",     sys_func_val(&cmf_acos));
    nm_set(m, "acosh",    sys_func_val(&cmf_acosh));
    nm_set(m, "asin",     sys_func_val(&cmf_asin));
    nm_set(m, "asinh",    sys_func_val(&cmf_asinh));
    nm_set(m, "atan",     sys_func_val(&cmf_atan));
    nm_set(m, "atanh",    sys_func_val(&cmf_atanh));
    nm_set(m, "cos",      sys_func_val(&cmf_cos));
    nm_set(m, "cosh",     sys_func_val(&cmf_cosh));
    nm_set(m, "exp",      sys_func_val(&cmf_exp));
    nm_set(m, "isclose",  sys_func_val(&cmf_isclose));
    nm_set(m, "isfinite", sys_func_val(&cmf_isfinite));
    nm_set(m, "isinf",    sys_func_val(&cmf_isinf));
    nm_set(m, "isnan",    sys_func_val(&cmf_isnan));
    nm_set(m, "log",      sys_func_val(&cmf_log));
    nm_set(m, "log10",    sys_func_val(&cmf_log10));
    nm_set(m, "phase",    sys_func_val(&cmf_phase));
    nm_set(m, "polar",    sys_func_val(&cmf_polar));
    nm_set(m, "rect",     sys_func_val(&cmf_rect));
    nm_set(m, "sin",      sys_func_val(&cmf_sin));
    nm_set(m, "sinh",     sys_func_val(&cmf_sinh));
    nm_set(m, "sqrt",     sys_func_val(&cmf_sqrt));
    nm_set(m, "tan",      sys_func_val(&cmf_tan));
    nm_set(m, "tanh",     sys_func_val(&cmf_tanh));
}

void rt_reg_mod_cmath(void) { rt_native_register("cmath", nm_build_cmath); }
