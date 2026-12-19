/* canopy runtime: arbitrary-precision integers and Num operations. */
#include "rt_internal.h"

#define NUM_INTS(a, b) (rt_val_tag((a)) != RT_NUM_FLOAT &&rt_val_tag((b)) != RT_NUM_FLOAT)
static rt_pint num_p(rt_num a) { return rt_val_to_pint(a); }
static bool num_neg(rt_num a) { return rt_val_is_big(a) ? rt_val_big_ptr(a)->neg != 0 : rt_val_i48(a) < 0; }
static int rt_big_cmp_f(rt_val a, double f);

rt_num rt_num_add(rt_num a, rt_num b)
{
    if (NUM_INTS(a, b)) return rt_pint_to_val(rt_iadd(num_p(a), num_p(b)));
    return rt_num_float(rt_num_to_float(a) + rt_num_to_float(b));
}

rt_num rt_num_sub(rt_num a, rt_num b)
{
    if (NUM_INTS(a, b)) return rt_pint_to_val(rt_isub(num_p(a), num_p(b)));
    return rt_num_float(rt_num_to_float(a) - rt_num_to_float(b));
}

rt_num rt_num_mul(rt_num a, rt_num b)
{
    if (NUM_INTS(a, b)) return rt_pint_to_val(rt_imul(num_p(a), num_p(b)));
    return rt_num_float(rt_num_to_float(a) * rt_num_to_float(b));
}

rt_num rt_num_floordiv(rt_num a, rt_num b)
{
    if (NUM_INTS(a, b)) return rt_pint_to_val(rt_ifloordiv(num_p(a), num_p(b)));
    return rt_num_float(rt_floordiv_f(rt_num_to_float(a), rt_num_to_float(b)));
}

rt_num rt_num_mod(rt_num a, rt_num b)
{
    if (NUM_INTS(a, b)) return rt_pint_to_val(rt_imod(num_p(a), num_p(b)));
    return rt_num_float(rt_mod_f(rt_num_to_float(a), rt_num_to_float(b)));
}

rt_num rt_num_pow(rt_num a, rt_num b)
{
    if (NUM_INTS(a, b) && !num_neg(b)) return rt_pint_to_val(rt_ipow(num_p(a), num_p(b)));
    return rt_num_float(rt_pow_f(rt_num_to_float(a), rt_num_to_float(b)));
}

rt_float rt_num_truediv(rt_num a, rt_num b)
{
    if (NUM_INTS(a, b)) return rt_itruediv(num_p(a), num_p(b));
    return rt_truediv(rt_num_to_float(a), rt_num_to_float(b));
}

rt_num rt_num_neg(rt_num a) { return rt_val_tag(a) == RT_NUM_FLOAT ? rt_num_float(-rt_val_flt(a)) : rt_pint_to_val(rt_ineg(num_p(a))); }
rt_num rt_num_abs(rt_num a) { return rt_val_tag(a) == RT_NUM_FLOAT ? rt_num_float(fabs(rt_val_flt(a))) : rt_pint_to_val(rt_iabs(num_p(a))); }

static rt_pint num_bits(rt_num a, const char *op)
{
    if (rt_val_tag(a) == RT_NUM_FLOAT) {
        char msg[80];
        snprintf(msg, sizeof msg, "unsupported operand type(s) for %s: 'float'", op);
        rt_fail("TypeError", msg);
    }
    return num_p(a);
}

rt_num rt_num_and(rt_num a, rt_num b)
{
    rt_pint r = rt_iand(num_bits(a, "&"), num_bits(b, "&"));
    return rt_val_tag(a) == RT_NUM_BOOL && rt_val_tag(b) == RT_NUM_BOOL ? rt_num_bool(r.i != 0) : rt_pint_to_val(r);
}

rt_num rt_num_or(rt_num a, rt_num b)
{
    rt_pint r = rt_ior(num_bits(a, "|"), num_bits(b, "|"));
    return rt_val_tag(a) == RT_NUM_BOOL && rt_val_tag(b) == RT_NUM_BOOL ? rt_num_bool(r.i != 0) : rt_pint_to_val(r);
}

rt_num rt_num_xor(rt_num a, rt_num b)
{
    rt_pint r = rt_ixor(num_bits(a, "^"), num_bits(b, "^"));
    return rt_val_tag(a) == RT_NUM_BOOL && rt_val_tag(b) == RT_NUM_BOOL ? rt_num_bool(r.i != 0) : rt_pint_to_val(r);
}

rt_num rt_num_shl(rt_num a, rt_num b) { return rt_pint_to_val(rt_ishl(num_bits(a, "<<"), num_bits(b, "<<"))); }
rt_num rt_num_shr(rt_num a, rt_num b) { return rt_pint_to_val(rt_ishr(num_bits(a, ">>"), num_bits(b, ">>"))); }

int rt_num_cmp(rt_num a, rt_num b)
{
    if (rt_val_tag(a) != RT_NUM_FLOAT) {
        if (rt_val_tag(b) != RT_NUM_FLOAT) {
            if (!rt_val_is_big(a) && !rt_val_is_big(b)) return rt_val_i48(a) < rt_val_i48(b) ? -1 : rt_val_i48(a) > rt_val_i48(b) ? 1 : 0;
            return rt_big_cmp(a, b);
        }
        return rt_val_is_big(a) ? rt_big_cmp_f(a, rt_val_flt(b)) : rt_cmp_if(rt_val_i48(a), rt_val_flt(b));
    }
    if (rt_val_tag(b) != RT_NUM_FLOAT) {
        if (rt_val_is_big(b)) { int c = rt_big_cmp_f(b, rt_val_flt(a)); return c == 2 ? 2 : -c; }
        return rt_cmp_fi(rt_val_flt(a), rt_val_i48(b));
    }
    if (isnan(rt_val_flt(a)) || isnan(rt_val_flt(b))) return 2;
    return rt_val_flt(a) < rt_val_flt(b) ? -1 : rt_val_flt(a) > rt_val_flt(b) ? 1 : 0;
}

rt_str rt_num_to_str(rt_num a)
{
    return rt_val_tag(a) == RT_NUM_FLOAT ? rt_float_to_str(rt_val_flt(a)) : rt_val_tag(a) == RT_NUM_BOOL ? rt_bool_to_str(rt_val_i48(a) != 0) : rt_pint_to_str(rt_val_to_pint(a));
}

rt_int rt_num_to_int(rt_num a)
{
    if (rt_val_tag(a) == RT_NUM_FLOAT) return rt_float_to_int(rt_val_flt(a));
    rt_int i;
    if (rt_big_to_i64(a, &i)) return i;
    rt_big_index_fail(1);
}

#include "rt_big.inc"
