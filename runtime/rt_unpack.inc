/* Tuple unpacking (milestone 3). `a, b = x`, `a, *r, c = x`, `for i, v in it` compile to a call of rt_unpack followed by plain
 * assignments of the items. Error texts are CPython's (3.15): the "got N" part of "too many values" appears only for a list, a
 * tuple or a dict, whose size is known without iterating. */

/* rt_unpack_mode lives in rt_thread_state (rt.h). */

rt_list *rt_unpack(rt_val x, int64_t n, int64_t star)
{
    if (star < 0 && rt_val_is_tuple(x)) {
        const rt_tuple *t = rt_val_tuple_ptr(x);
        if (t->len < n) rt_fail_fmt("ValueError", "not enough values to unpack (expected %lld, got %lld)", (long long)n, (long long)t->len);
        if (t->len > n) rt_fail_fmt("ValueError", "too many values to unpack (expected %lld, got %lld)", (long long)n, (long long)t->len);
        rt_list *out = rt_list_new_cap(n > 0 ? n : 1);
        if (n > 0) { memcpy(out->u.v, t->items, (size_t)n * sizeof(rt_val)); out->len = n; }
        return out;
    }
    if (star < 0 && rt_val_is_list(x)) {
        const rt_list *l = rt_val_list_ptr(x);
        if (l->len < n) rt_fail_fmt("ValueError", "not enough values to unpack (expected %lld, got %lld)", (long long)n, (long long)l->len);
        if (l->len > n) rt_fail_fmt("ValueError", "too many values to unpack (expected %lld, got %lld)", (long long)n, (long long)l->len);
        rt_list *out = rt_list_new_cap(n > 0 ? n : 1);
        if (n > 0) {
            if (l->kind == RT_LIST_VAL) memcpy(out->u.v, l->u.v, (size_t)n * sizeof(rt_val));
            else for (int64_t k = 0; k < n; k++) out->u.v[k] = rt_val_int(l->u.i[k]);
            out->len = n;
        }
        return out;
    }
    rt_list *out = rt_list_new_cap(n > 0 ? n : 1);
    rt_unpack_mode = 1;
    rt_iter it = rt_val_iter(x);
    rt_unpack_mode = 0;
    rt_val v;
    if (star < 0) {
        int64_t k = 0;
        while (k < n && rt_iter_next(&it, &v)) { rt_list_append(out, v); k++; }
        if (k < n)
            rt_fail_fmt("ValueError", "not enough values to unpack (expected %lld, got %lld)", (long long)n, (long long)k);
        if (rt_iter_next(&it, &v)) {
            if (rt_val_is_list(x) || rt_val_is_tuple(x) || rt_val_is_dict(x)) {
                int64_t total = rt_val_is_list(x) ? rt_val_list_ptr(x)->len : rt_val_is_tuple(x) ? rt_val_tuple_ptr(x)->len : rt_val_dict_ptr(x)->len;
                rt_fail_fmt("ValueError", "too many values to unpack (expected %lld, got %lld)", (long long)n, (long long)total);
            }
            rt_fail_fmt("ValueError", "too many values to unpack (expected %lld)", (long long)n);
        }
        return out;
    }
    rt_list *all = rt_list_new();
    while (rt_iter_next(&it, &v)) rt_list_append(all, v);
    int64_t need = n - 1;
    if (all->len < need)
        rt_fail_fmt("ValueError", "not enough values to unpack (expected at least %lld, got %lld)", (long long)need, (long long)all->len);
    int64_t mid = all->len - need;
    int64_t after = n - 1 - star;
    for (int64_t i = 0; i < star; i++) rt_list_append(out, rt_list_item(all, i));
    rt_list_append(out, rt_val_list(rt_list_slice(all, true, star, true, star + mid, false, 1)));
    for (int64_t j = 0; j < after; j++) rt_list_append(out, rt_list_item(all, star + mid + j));
    return out;
}
