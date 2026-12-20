/* canopy runtime: 4-way per-callsite inline caches (getattr/setattr/call_method/call_slot)
 * and globals() registry.
 * Plain ISO C11. Included by runtime/rt_obj.c after rt_call.inc. */

/* ---------- per-callsite inline cache slow / polymorphic / fill paths ---------- */
static const rt_field *mro_find_field(const rt_class *c, const rt_name *n)
{
    if (!(c->ready & RT_CLS_HAS_FIELDS)) return NULL;
    for (int32_t k = 0; k < c->nmro; k++) {
        const rt_class *m = c->mro[k];
        for (int32_t i = 0; i < m->nfields; i++) if (m->fields[i].id == n) return &m->fields[i];
    }
    return NULL;
}

static inline rt_val call_ic_dispatch(rt_val recv, const rt_class *c, const rt_call_ic_ent *e, rt_val *args, int64_t nargs)
{
    const rt_func *fn = e->fn;
    switch (e->kind) {
    case RT_CIC_DIRECT:
        if (nargs == 0 && fn->nparams == 1) return rt_func_dispatch(fn, &recv, 1);
        if (fn->nparams == nargs + 1) {
            rt_val sbuf[16];
            rt_val *av = nargs < 16 ? sbuf : rt_alloc((size_t)(nargs + 1) * sizeof(rt_val));
            av[0] = recv;
            for (int64_t i = 0; i < nargs; i++) av[i + 1] = args[i];
            return rt_func_dispatch(fn, av, nargs + 1);
        }
        /* fall through */
    case RT_CIC_FUNC: {
        if (nargs == 0) return call_func(fn, &recv, 1);
        rt_val sbuf[16];
        rt_val *av = nargs < 16 ? sbuf : rt_alloc((size_t)(nargs + 1) * sizeof(rt_val));
        av[0] = recv;
        for (int64_t i = 0; i < nargs; i++) av[i + 1] = args[i];
        return call_func(fn, av, nargs + 1);
    }
    case RT_CIC_NOBIND:
        return call_func(fn, args, nargs);
    case RT_CIC_CLASSMETHOD: {
        rt_val cv = rt_val_class((rt_class *)c);
        if (nargs == 0) return call_func(fn, &cv, 1);
        rt_val sbuf[16];
        rt_val *av = nargs < 16 ? sbuf : rt_alloc((size_t)(nargs + 1) * sizeof(rt_val));
        av[0] = cv;
        for (int64_t i = 0; i < nargs; i++) av[i + 1] = args[i];
        return call_func(fn, av, nargs + 1);
    }
    default:
        return rt_val_none();
    }
}

static inline uint64_t ic_ep_shape(uint32_t ep, uint32_t sh_id)
{
    return ((uint64_t)ep << 32) | (uint64_t)sh_id;
}

static rt_val rt_val_getattr_ic_mt(rt_val o, const rt_name *name, rt_attr_ic *ic)
{
    uint32_t ep = rt_mro_epoch_load();
    rt_atomic_u32 *seqp = rt_ic_seq_slot(ic);
    if (rt_val_is_class(o)) {
        rt_class *c = rt_val_class_ptr(o);
        uint64_t ckey = ic_ep_shape(ep, RT_SHAPE_ID_EMPTY);
        uint32_t s1 = (uint32_t)RT_ATOMIC_LOAD_ACQ(seqp);
        if (!(s1 & 1u)) {
            rt_attr_ic_ent snap[4];
            for (int k = 0; k < 4; k++) snap[k] = ic->e[k];
            RT_ATOMIC_FENCE_ACQ();
            if ((uint32_t)RT_ATOMIC_LOAD_RELAXED(seqp) == s1) {
                for (int k = 0; k < 4; k++) {
                    if (snap[k].cls == c && snap[k].ep_shape == ckey && snap[k].kind == RT_AIC_CLS_VAL)
                        return snap[k].val;
                }
            }
        }
        class_ready(c);
        rt_class *meta = cls_live ? cls_meta(c) : &rt_type_type;
        rt_val dummy, out;
        if ((meta == &rt_type_type || !mro_method(meta, rt_wk(RT_WK_GETATTRIBUTE), &dummy)) && class_find(c, name, &out)) {
            bool ok = false;
            if (!rt_val_is_obj(out)) ok = true;
            else {
                const rt_func *wf = descr_live ? descr_wrap_func(out, 3) : NULL;
                if (wf) { out = rt_val_func((rt_func *)wf); ok = true; }
                else if (!(descr_live && descr_kind(out) != 0) && !(cls_live && mro_method(rt_val_obj_ptr(out)->cls, rt_wk(RT_WK_GET), &dummy))) ok = true;
            }
            if (ok) {
                rt_ic_write_begin(ic);
                uint32_t cur_ep = rt_mro_epoch_load();
                int slot = (int)(ic->e[0].next & 3u);
                for (int k = 0; k < 4; k++) if ((uint32_t)(ic->e[k].ep_shape >> 32) != cur_ep) { slot = k; break; }
                ic->e[slot].cls = c;
                ic->e[slot].ep_shape = ic_ep_shape(cur_ep, RT_SHAPE_ID_EMPTY);
                ic->e[slot].kind = RT_AIC_CLS_VAL;
                ic->e[slot].val = out;
                ic->e[slot].offset = 0;
                ic->e[slot].present_offset = -1;
                ic->e[0].next = (uint8_t)((slot + 1) & 3);
                rt_gc_aic_dirty(ic);
                rt_ic_write_end(ic);
                return out;
            }
        }
        return rt_val_getattr(o, name);
    }
    if (!rt_val_is_obj(o)) return rt_val_getattr(o, name);
    rt_obj *ob = rt_val_obj_ptr(o);
    rt_class *c = ob->cls;
    rt_obj_lock(ob);
    rt_shape_bag *bag = (rt_shape_bag *)ob->extra;
    rt_shape *sh = bag ? bag->shape : NULL;
    uint32_t sh_id = sh ? sh->id : RT_SHAPE_ID_EMPTY;
    uint64_t key = ic_ep_shape(ep, sh_id);
    uint32_t s1 = (uint32_t)RT_ATOMIC_LOAD_ACQ(seqp);
    if (!(s1 & 1u)) {
        rt_attr_ic_ent snap[4];
        for (int k = 0; k < 4; k++) snap[k] = ic->e[k];
        RT_ATOMIC_FENCE_ACQ();
        if ((uint32_t)RT_ATOMIC_LOAD_RELAXED(seqp) == s1) {
            for (int k = 0; k < 4; k++) {
                const rt_attr_ic_ent *e = &snap[k];
                if (e->cls != c) continue;
                if (e->ep_shape == key) {
                    switch (e->kind) {
                    case RT_AIC_SHAPE_SLOT: { rt_val r = bag->slots[e->offset]; rt_obj_unlock(ob); return r; }
                    case RT_AIC_CLASS_VAL: rt_obj_unlock(ob); return e->val;
                    case RT_AIC_BOUND: rt_obj_unlock(ob); return rt_bound_new(o, e->val);
                    case RT_AIC_DICT_MODE: {
                        rt_dict *d = shape_bag_dict(bag);
                        rt_obj_unlock(ob);
                        rt_val out;
                        if (dict_lookup_name(d, name, &out)) return out;
                        return rt_val_getattr(o, name);
                    }
                    case RT_AIC_FIELD: {
                        if (e->present_offset < 0 || *((const uint8_t *)ob + e->present_offset) != 0) {
                            rt_val r = *(const rt_val *)((const char *)ob + e->offset);
                            rt_obj_unlock(ob);
                            return r;
                        }
                        rt_obj_unlock(ob);
                        return rt_val_getattr(o, name);
                    }
                    default: break;
                    }
                } else if ((uint32_t)(e->ep_shape >> 32) == ep) {
                    if (e->kind == RT_AIC_PROPERTY) { rt_obj_unlock(ob); return rt_func_dispatch(rt_val_func_ptr(e->val), &o, 1); }
                    if (e->kind == RT_AIC_PROPERTY_ENV) {
                        const rt_func *fn = rt_val_func_ptr(e->val);
                        rt_obj_unlock(ob);
                        rt_val av[2] = { fn->env, o };
                        return rt_func_dispatch(fn, av, 2);
                    }
                    if (e->kind == RT_AIC_PROPERTY_CALL) { rt_obj_unlock(ob); return call_func(rt_val_func_ptr(e->val), &o, 1); }
                }
            }
        }
    }
    rt_obj_unlock(ob);
    /* MT IC miss: populate safely without holding ob lock across MRO lookup */
    if (c != &rt_super_cls && name->wk != RT_WK_CLASS && name->wk != RT_WK_DICT) {
        class_ready(c);
        rt_val dummy;
        if (!cls_has_getattribute(c)) {
            uint8_t mres;
            rt_val mval;
            obj_mro_lookup(c, name, &mres, &mval);
            if (mres == MRO_RES_DATA_DESCR) {
                uint8_t pkind = RT_AIC_EMPTY;
                const rt_func *fget = descr_live ? descr_prop_fget_info(mval, &pkind) : NULL;
                if (fget && !cls_has_getattr(c)) {
                    rt_ic_write_begin(ic);
                    uint32_t cur_ep = rt_mro_epoch_load();
                    int slot = (int)(ic->e[0].next & 3u);
                    for (int k = 0; k < 4; k++) if ((uint32_t)(ic->e[k].ep_shape >> 32) != cur_ep) { slot = k; break; }
                    ic->e[slot].cls = c; ic->e[slot].ep_shape = ic_ep_shape(cur_ep, RT_SHAPE_ID_EMPTY);
                    ic->e[slot].kind = pkind; ic->e[slot].val = rt_val_func((rt_func *)fget);
                    ic->e[slot].offset = 0; ic->e[slot].present_offset = -1;
                    ic->e[0].next = (uint8_t)((slot + 1) & 3);
                    rt_gc_aic_dirty(ic);
                    rt_ic_write_end(ic);
                    if (pkind == RT_AIC_PROPERTY) return rt_func_dispatch(fget, &o, 1);
                    if (pkind == RT_AIC_PROPERTY_ENV) { rt_val av[2] = { fget->env, o }; return rt_func_dispatch(fget, av, 2); }
                    return call_func(fget, &o, 1);
                }
            } else {
                rt_obj_lock(ob);
                bag = (rt_shape_bag *)ob->extra;
                sh = bag ? bag->shape : NULL;
                sh_id = sh ? sh->id : RT_SHAPE_ID_EMPTY;
                if (sh_id == RT_SHAPE_ID_DICT) {
                    rt_dict *d = shape_bag_dict(bag);
                    rt_obj_unlock(ob);
                    rt_val out;
                    if (dict_lookup_name(d, name, &out)) {
                        rt_ic_write_begin(ic);
                        uint32_t cur_ep = rt_mro_epoch_load();
                        int slot = (int)(ic->e[0].next & 3u);
                        for (int k = 0; k < 4; k++) if ((uint32_t)(ic->e[k].ep_shape >> 32) != cur_ep) { slot = k; break; }
                        ic->e[slot].cls = c; ic->e[slot].ep_shape = ic_ep_shape(cur_ep, RT_SHAPE_ID_DICT);
                        ic->e[slot].kind = RT_AIC_DICT_MODE; ic->e[slot].val = rt_val_none();
                        ic->e[slot].offset = 0; ic->e[slot].present_offset = -1;
                        ic->e[0].next = (uint8_t)((slot + 1) & 3);
                        rt_gc_aic_dirty(ic);
                        rt_ic_write_end(ic);
                        return out;
                    }
                    return rt_val_getattr(o, name);
                }
                if (sh) {
                    int32_t sidx = rt_shape_find(sh, name);
                    if (sidx >= 0) {
                        rt_val r = bag->slots[sidx];
                        rt_obj_unlock(ob);
                        rt_ic_write_begin(ic);
                        uint32_t cur_ep = rt_mro_epoch_load();
                        int slot = (int)(ic->e[0].next & 3u);
                        for (int k = 0; k < 4; k++) if ((uint32_t)(ic->e[k].ep_shape >> 32) != cur_ep) { slot = k; break; }
                        ic->e[slot].cls = c; ic->e[slot].ep_shape = ic_ep_shape(cur_ep, sh_id);
                        ic->e[slot].kind = RT_AIC_SHAPE_SLOT; ic->e[slot].val = rt_val_none();
                        ic->e[slot].offset = (int16_t)sidx; ic->e[slot].present_offset = -1;
                        ic->e[0].next = (uint8_t)((slot + 1) & 3);
                        rt_gc_aic_dirty(ic);
                        rt_ic_write_end(ic);
                        return r;
                    }
                }
                rt_obj_unlock(ob);
                const rt_field *f = mro_find_field(c, name);
                if (f) {
                    if (f->offset <= INT16_MAX && f->present_offset <= INT16_MAX) {
                        rt_ic_write_begin(ic);
                        uint32_t cur_ep = rt_mro_epoch_load();
                        int slot = (int)(ic->e[0].next & 3u);
                        for (int k = 0; k < 4; k++) if ((uint32_t)(ic->e[k].ep_shape >> 32) != cur_ep) { slot = k; break; }
                        ic->e[slot].cls = c; ic->e[slot].ep_shape = ic_ep_shape(cur_ep, sh_id);
                        ic->e[slot].kind = RT_AIC_FIELD; ic->e[slot].offset = (int16_t)f->offset;
                        ic->e[slot].present_offset = (int16_t)f->present_offset; ic->e[slot].val = rt_val_none();
                        ic->e[0].next = (uint8_t)((slot + 1) & 3);
                        rt_gc_aic_dirty(ic);
                        rt_ic_write_end(ic);
                    }
                    rt_obj_lock(ob);
                    if (f->present_offset < 0 || *((const uint8_t *)ob + f->present_offset) != 0) {
                        rt_val r = *(const rt_val *)((const char *)ob + f->offset);
                        rt_obj_unlock(ob);
                        return r;
                    }
                    rt_obj_unlock(ob);
                } else if (mres == MRO_RES_MISS) {
                    /* fall through */
                } else if (rt_val_is_func(mval)) {
                    uint8_t knd = (rt_val_func_ptr(mval)->has_env & RT_FUNC_NOBIND) ? RT_AIC_CLASS_VAL : RT_AIC_BOUND;
                    rt_ic_write_begin(ic);
                    uint32_t cur_ep = rt_mro_epoch_load();
                    int slot = (int)(ic->e[0].next & 3u);
                    for (int k = 0; k < 4; k++) if ((uint32_t)(ic->e[k].ep_shape >> 32) != cur_ep) { slot = k; break; }
                    ic->e[slot].cls = c; ic->e[slot].ep_shape = ic_ep_shape(cur_ep, sh_id);
                    ic->e[slot].val = mval; ic->e[slot].offset = 0; ic->e[slot].present_offset = -1;
                    ic->e[slot].kind = knd;
                    ic->e[0].next = (uint8_t)((slot + 1) & 3);
                    rt_gc_aic_dirty(ic);
                    rt_ic_write_end(ic);
                    return (knd == RT_AIC_CLASS_VAL) ? mval : rt_bound_new(o, mval);
                } else if (!rt_val_is_obj(mval) || (!(descr_live && descr_kind(mval) != 0) && !(cls_live && mro_method(rt_val_obj_ptr(mval)->cls, rt_wk(RT_WK_GET), &dummy)))) {
                    rt_ic_write_begin(ic);
                    uint32_t cur_ep = rt_mro_epoch_load();
                    int slot = (int)(ic->e[0].next & 3u);
                    for (int k = 0; k < 4; k++) if ((uint32_t)(ic->e[k].ep_shape >> 32) != cur_ep) { slot = k; break; }
                    ic->e[slot].cls = c; ic->e[slot].ep_shape = ic_ep_shape(cur_ep, sh_id);
                    ic->e[slot].kind = RT_AIC_CLASS_VAL; ic->e[slot].val = mval;
                    ic->e[slot].offset = 0; ic->e[slot].present_offset = -1;
                    ic->e[0].next = (uint8_t)((slot + 1) & 3);
                    rt_gc_aic_dirty(ic);
                    rt_ic_write_end(ic);
                    return mval;
                }
            }
        }
    }
    return rt_val_getattr(o, name);
}

rt_val rt_val_getattr_ic(rt_val o, const rt_name *name, rt_attr_ic *ic)
{
    if (rt_mt_is_active()) return rt_val_getattr_ic_mt(o, name, ic);
    uint32_t ep = (uint32_t)rt_mro_epoch;
    if (rt_val_is_class(o)) {
        rt_class *c = rt_val_class_ptr(o);
        uint64_t ckey = ic_ep_shape(ep, RT_SHAPE_ID_EMPTY);
        for (int k = 0; k < 4; k++) {
            const rt_attr_ic_ent *e = &ic->e[k];
            if (e->cls == c && e->ep_shape == ckey && e->kind == RT_AIC_CLS_VAL) return e->val;
        }
        class_ready(c);
        rt_class *meta = cls_live ? cls_meta(c) : &rt_type_type;
        rt_val dummy, out;
        if ((meta == &rt_type_type || !mro_method(meta, rt_wk(RT_WK_GETATTRIBUTE), &dummy)) && class_find(c, name, &out)) {
            bool ok = false;
            if (!rt_val_is_obj(out)) {
                ok = true;
            } else {
                const rt_func *wf = descr_live ? descr_wrap_func(out, 3) : NULL;
                if (wf) {
                    out = rt_val_func((rt_func *)wf);
                    ok = true;
                } else if (!(descr_live && descr_kind(out) != 0) && !(cls_live && mro_method(rt_val_obj_ptr(out)->cls, rt_wk(RT_WK_GET), &dummy))) {
                    ok = true;
                }
            }
            if (ok) {
                int slot = (int)(ic->e[0].next & 3u);
                for (int k = 0; k < 4; k++) if ((uint32_t)(ic->e[k].ep_shape >> 32) != ep) { slot = k; break; }
                ic->e[slot].cls = c;
                ic->e[slot].ep_shape = ic_ep_shape((uint32_t)rt_mro_epoch, RT_SHAPE_ID_EMPTY);
                ic->e[slot].kind = RT_AIC_CLS_VAL;
                ic->e[slot].val = out;
                ic->e[slot].offset = 0;
                ic->e[slot].present_offset = -1;
                ic->e[0].next = (uint8_t)((slot + 1) & 3);
                rt_gc_aic_dirty(ic);
                return out;
            }
        }
        return rt_val_getattr(o, name);
    }
    if (!rt_val_is_obj(o)) return rt_val_getattr(o, name);
    rt_obj *ob = rt_val_obj_ptr(o);
    rt_class *c = ob->cls;
    rt_shape_bag *bag = (rt_shape_bag *)ob->extra;
    rt_shape *sh = bag ? bag->shape : NULL;
    uint32_t sh_id = sh ? sh->id : RT_SHAPE_ID_EMPTY;
    uint64_t key = ic_ep_shape(ep, sh_id);
    /* Monomorphic fast path (slot 0) */
    {
        const rt_attr_ic_ent *e0 = &ic->e[0];
        if (e0->cls == c) {
            if (e0->ep_shape == key) {
                uint8_t k0 = e0->kind;
                if (k0 == RT_AIC_SHAPE_SLOT) return bag->slots[e0->offset];
                if (k0 == RT_AIC_CLASS_VAL) return e0->val;
                if (k0 == RT_AIC_BOUND) return rt_bound_new(o, e0->val);
                if (k0 == RT_AIC_DICT_MODE) {
                    rt_val out;
                    if (dict_lookup_name(shape_bag_dict(bag), name, &out)) return out;
                    return rt_val_getattr(o, name);
                }
                if (k0 == RT_AIC_FIELD) {
                    if (e0->present_offset < 0 || *((const uint8_t *)ob + e0->present_offset) != 0)
                        return *(const rt_val *)((const char *)ob + e0->offset);
                    return rt_val_getattr(o, name);
                }
            } else if ((uint32_t)(e0->ep_shape >> 32) == ep) {
                uint8_t k0 = e0->kind;
                if (k0 == RT_AIC_PROPERTY) return rt_func_dispatch(rt_val_func_ptr(e0->val), &o, 1);
                if (k0 == RT_AIC_PROPERTY_ENV) {
                    const rt_func *fn = rt_val_func_ptr(e0->val);
                    rt_val av[2] = { fn->env, o };
                    return rt_func_dispatch(fn, av, 2);
                }
                if (k0 == RT_AIC_PROPERTY_CALL) return call_func(rt_val_func_ptr(e0->val), &o, 1);
            }
        }
    }
    for (int k = 1; k < 4; k++) {
        const rt_attr_ic_ent *e = &ic->e[k];
        if (e->cls != c) continue;
        if (e->ep_shape == key) {
            switch (e->kind) {
            case RT_AIC_SHAPE_SLOT: return bag->slots[e->offset];
            case RT_AIC_CLASS_VAL: return e->val;
            case RT_AIC_BOUND: return rt_bound_new(o, e->val);
            case RT_AIC_DICT_MODE: {
                rt_val out;
                if (dict_lookup_name(shape_bag_dict(bag), name, &out)) return out;
                return rt_val_getattr(o, name);
            }
            case RT_AIC_FIELD:
                if (e->present_offset < 0 || *((const uint8_t *)ob + e->present_offset) != 0)
                    return *(const rt_val *)((const char *)ob + e->offset);
                return rt_val_getattr(o, name);
            default: break;
            }
        } else if ((uint32_t)(e->ep_shape >> 32) == ep) {
            if (e->kind == RT_AIC_PROPERTY) return rt_func_dispatch(rt_val_func_ptr(e->val), &o, 1);
            if (e->kind == RT_AIC_PROPERTY_ENV) {
                const rt_func *fn = rt_val_func_ptr(e->val);
                rt_val av[2] = { fn->env, o };
                return rt_func_dispatch(fn, av, 2);
            }
            if (e->kind == RT_AIC_PROPERTY_CALL) return call_func(rt_val_func_ptr(e->val), &o, 1);
        }
    }
    /* IC miss: populate if safe for (c, name) */
    if (c != &rt_super_cls && name->wk != RT_WK_CLASS && name->wk != RT_WK_DICT) {
        class_ready(c);
        rt_val dummy;
        if (!cls_has_getattribute(c)) {
            uint8_t mres;
            rt_val mval;
            obj_mro_lookup(c, name, &mres, &mval);
            int slot = (int)(ic->e[0].next & 3u);
            for (int k = 0; k < 4; k++) if ((uint32_t)(ic->e[k].ep_shape >> 32) != ep) { slot = k; break; }
            rt_attr_ic_ent *ne = &ic->e[slot];
            uint32_t cur_ep = (uint32_t)rt_mro_epoch;
            if (mres == MRO_RES_DATA_DESCR) {
                uint8_t pkind = RT_AIC_EMPTY;
                const rt_func *fget = descr_live ? descr_prop_fget_info(mval, &pkind) : NULL;
                if (fget && !cls_has_getattr(c)) {
                    ne->cls = c; ne->ep_shape = ic_ep_shape(cur_ep, RT_SHAPE_ID_EMPTY);
                    ne->kind = pkind; ne->val = rt_val_func((rt_func *)fget);
                    ne->offset = 0; ne->present_offset = -1;
                    ic->e[0].next = (uint8_t)((slot + 1) & 3);
                    rt_gc_aic_dirty(ic);
                    if (pkind == RT_AIC_PROPERTY) return rt_func_dispatch(fget, &o, 1);
                    if (pkind == RT_AIC_PROPERTY_ENV) {
                        rt_val av[2] = { fget->env, o };
                        return rt_func_dispatch(fget, av, 2);
                    }
                    return call_func(fget, &o, 1);
                }
            } else if (sh_id == RT_SHAPE_ID_DICT) {
                rt_val out;
                if (dict_lookup_name(shape_bag_dict(bag), name, &out)) {
                    ne->cls = c; ne->ep_shape = ic_ep_shape(cur_ep, RT_SHAPE_ID_DICT);
                    ne->kind = RT_AIC_DICT_MODE; ne->val = rt_val_none();
                    ne->offset = 0; ne->present_offset = -1;
                    ic->e[0].next = (uint8_t)((slot + 1) & 3);
                    rt_gc_aic_dirty(ic);
                    return out;
                }
            } else {
                if (sh) {
                    int32_t sidx = rt_shape_find(sh, name);
                    if (sidx >= 0) {
                        ne->cls = c; ne->ep_shape = ic_ep_shape(cur_ep, sh_id);
                        ne->kind = RT_AIC_SHAPE_SLOT;
                        ne->val = rt_val_none(); ne->offset = (int16_t)sidx; ne->present_offset = -1;
                        ic->e[0].next = (uint8_t)((slot + 1) & 3);
                        rt_gc_aic_dirty(ic);
                        return bag->slots[sidx];
                    }
                }
                const rt_field *f = mro_find_field(c, name);
                if (f) {
                    if (f->offset <= INT16_MAX && f->present_offset <= INT16_MAX) {
                        ne->cls = c; ne->ep_shape = ic_ep_shape(cur_ep, sh_id);
                        ne->kind = RT_AIC_FIELD; ne->offset = (int16_t)f->offset; ne->present_offset = (int16_t)f->present_offset;
                        ne->val = rt_val_none();
                        ic->e[0].next = (uint8_t)((slot + 1) & 3);
                        rt_gc_aic_dirty(ic);
                    }
                    if (f->present_offset < 0 || *((const uint8_t *)ob + f->present_offset) != 0)
                        return *(const rt_val *)((const char *)ob + f->offset);
                } else if (mres == MRO_RES_MISS) {
                    /* absent from both shape and MRO: fall through to __getattr__ / AttributeError */
                } else if (rt_val_is_func(mval)) {
                    ne->cls = c; ne->ep_shape = ic_ep_shape(cur_ep, sh_id);
                    ne->val = mval; ne->offset = 0; ne->present_offset = -1;
                    ne->kind = (rt_val_func_ptr(mval)->has_env & RT_FUNC_NOBIND) ? RT_AIC_CLASS_VAL : RT_AIC_BOUND;
                    ic->e[0].next = (uint8_t)((slot + 1) & 3);
                    rt_gc_aic_dirty(ic);
                    return (ne->kind == RT_AIC_CLASS_VAL) ? mval : rt_bound_new(o, mval);
                } else if (!rt_val_is_obj(mval) || (!(descr_live && descr_kind(mval) != 0) && !(cls_live && mro_method(rt_val_obj_ptr(mval)->cls, rt_wk(RT_WK_GET), &dummy)))) {
                    ne->cls = c; ne->ep_shape = ic_ep_shape(cur_ep, sh_id);
                    ne->kind = RT_AIC_CLASS_VAL; ne->val = mval; ne->offset = 0; ne->present_offset = -1;
                    ic->e[0].next = (uint8_t)((slot + 1) & 3);
                    rt_gc_aic_dirty(ic);
                    return mval;
                }
            }
        }
    }
    return rt_val_getattr(o, name);
}

static void rt_val_setattr_ic_mt(rt_val o, const rt_name *name, rt_val v, rt_setattr_ic *ic)
{
    if (!rt_val_is_obj(o)) { rt_val_setattr(o, name, v); return; }
    rt_obj *ob = rt_val_obj_ptr(o);
    rt_class *c = ob->cls;
    uint32_t ep = rt_mro_epoch_load();
    rt_atomic_u32 *seqp = rt_ic_seq_slot(ic);
    rt_obj_lock(ob);
    rt_shape_bag *bag = (rt_shape_bag *)ob->extra;
    rt_shape *sh = bag ? bag->shape : NULL;
    uint32_t sh_id = sh ? sh->id : RT_SHAPE_ID_EMPTY;
    uint64_t key = ic_ep_shape(ep, sh_id);
    uint32_t s1 = (uint32_t)RT_ATOMIC_LOAD_ACQ(seqp);
    if (!(s1 & 1u)) {
        rt_setattr_ic_ent snap[4];
        for (int k = 0; k < 4; k++) snap[k] = ic->e[k];
        RT_ATOMIC_FENCE_ACQ();
        if ((uint32_t)RT_ATOMIC_LOAD_RELAXED(seqp) == s1) {
            for (int k = 0; k < 4; k++) {
                const rt_setattr_ic_ent *e = &snap[k];
                if (e->cls != c) continue;
                if (e->ep_shape == key) {
                    if (e->kind == RT_SIC_SHAPE_SET) {
                        bag->slots[e->offset] = v;
                        rt_gc_wb_val(bag, v);
                        rt_obj_unlock(ob);
                        return;
                    }
                    if (e->kind == RT_SIC_SHAPE_ADD) {
                        int32_t idx = e->offset;
                        if (bag && (int64_t)idx < bag->cap) {
                            bag->slots[idx] = v;
                            bag->shape = e->next_shape;
                            rt_gc_wb_val(bag, v);
                        } else {
                            rt_shape_bag_grow_put(ob, bag, e->next_shape, idx, v);
                        }
                        rt_obj_unlock(ob);
                        return;
                    }
                }
                if (e->kind == RT_SIC_FIELD && (uint32_t)(e->ep_shape >> 32) == ep) {
                    rt_val *fp = (rt_val *)((char *)ob + e->offset);
                    *fp = v;
                    if (e->present_offset >= 0) *((uint8_t *)ob + e->present_offset) = 1;
                    rt_gc_wb_val(fp, v);
                    rt_obj_unlock(ob);
                    return;
                }
            }
        }
    }
    rt_obj_unlock(ob);
    rt_val_setattr(o, name, v);
}

void rt_val_setattr_ic(rt_val o, const rt_name *name, rt_val v, rt_setattr_ic *ic)
{
    if (rt_mt_is_active()) { rt_val_setattr_ic_mt(o, name, v, ic); return; }
    if (!rt_val_is_obj(o)) { rt_val_setattr(o, name, v); return; }
    rt_obj *ob = rt_val_obj_ptr(o);
    rt_class *c = ob->cls;
    uint32_t ep = (uint32_t)rt_mro_epoch;
    rt_shape_bag *bag = (rt_shape_bag *)ob->extra;
    rt_shape *sh = bag ? bag->shape : NULL;
    uint32_t sh_id = sh ? sh->id : RT_SHAPE_ID_EMPTY;
    uint64_t key = ic_ep_shape(ep, sh_id);
    for (int k = 0; k < 4; k++) {
        const rt_setattr_ic_ent *e = &ic->e[k];
        if (e->cls != c) continue;
        if (e->ep_shape == key) {
            if (e->kind == RT_SIC_SHAPE_SET) {
                bag->slots[e->offset] = v;
                rt_gc_wb_val(bag, v);
                return;
            }
            if (e->kind == RT_SIC_SHAPE_ADD) {
                int32_t idx = e->offset;
                if (bag && (int64_t)idx < bag->cap) {
                    bag->slots[idx] = v;
                    bag->shape = e->next_shape;
                    rt_gc_wb_val(bag, v);
                    return;
                }
                rt_shape_bag_grow_put(ob, bag, e->next_shape, idx, v);
                return;
            }
        }
        if (e->kind == RT_SIC_FIELD && (uint32_t)(e->ep_shape >> 32) == ep) {
            rt_val *fp = (rt_val *)((char *)ob + e->offset);
            *fp = v;
            if (e->present_offset >= 0) *((uint8_t *)ob + e->present_offset) = 1;
            rt_gc_wb_val(fp, v);
            return;
        }
    }
    /* IC miss: check if cache-safe */
    if (ob != &ellipsis_obj && ob != &notimpl_obj && c != &rt_super_cls &&
        name->wk != RT_WK_CLASS && name->wk != RT_WK_DICT &&
        !(descr_live && descr_kind(o) != 0)) {
        class_ready(c);
        rt_val dummy;
        bool has_custom_sa = cls_live && cls_has_setattr(c);
        if (!has_custom_sa) {
            bool has_data_desc = false;
            rt_val d;
            if ((descr_live || cls_live) && class_find(c, name, &d)) {
                if (rt_val_is_obj(d) && ((descr_live && descr_kind(d) == 1) ||
                    (rt_cls_ops && rt_cls_ops->is_desc(d)) ||
                    (cls_live && mro_method(rt_val_obj_ptr(d)->cls, rt_wk(RT_WK_SET), &dummy)))) {
                    has_data_desc = true;
                }
            }
            if (!has_data_desc) {
                rt_field *f = rt_class_field(c, name);
                int slot = (int)(ic->e[0].next & 3u);
                for (int k = 0; k < 4; k++) if ((uint32_t)(ic->e[k].ep_shape >> 32) != ep) { slot = k; break; }
                uint32_t cur_ep = (uint32_t)rt_mro_epoch;
                if (f) {
                    if (f->offset <= INT16_MAX && f->present_offset <= INT16_MAX) {
                        ic->e[slot].cls = c;
                        ic->e[slot].ep_shape = ic_ep_shape(cur_ep, RT_SHAPE_ID_EMPTY);
                        ic->e[slot].next_shape = NULL;
                        ic->e[slot].kind = RT_SIC_FIELD;
                        ic->e[slot].offset = (int16_t)f->offset;
                        ic->e[slot].present_offset = (int16_t)f->present_offset;
                        ic->e[0].next = (uint8_t)((slot + 1) & 3);
                        rt_gc_sic_dirty(ic);
                    }
                    rt_val *fp = field_ref(ob, f);
                    *fp = v;
                    field_set_present(ob, f, 1);
                    rt_gc_wb_val(fp, v);
                    return;
                } else if (!(rt_cls_ops && rt_cls_ops->slots_deny(c, name))) {
                    if (sh_id != RT_SHAPE_ID_DICT && !(c->ready & RT_CLS_MODULE)) {
                        int32_t sidx = sh ? rt_shape_find(sh, name) : -1;
                        if (sidx >= 0) {
                            ic->e[slot].cls = c;
                            ic->e[slot].ep_shape = ic_ep_shape(cur_ep, sh_id);
                            ic->e[slot].next_shape = NULL;
                            ic->e[slot].kind = RT_SIC_SHAPE_SET;
                            ic->e[slot].offset = (int16_t)sidx;
                            ic->e[slot].present_offset = -1;
                            ic->e[0].next = (uint8_t)((slot + 1) & 3);
                            rt_gc_sic_dirty(ic);
                            bag->slots[sidx] = v;
                            rt_gc_wb_val(bag, v);
                            return;
                        }
                        rt_shape *next_sh = rt_shape_transition(sh ? sh : &rt_shape_root, name);
                        if (next_sh) {
                            int32_t nidx = next_sh->slot_idx;
                            ic->e[slot].cls = c;
                            ic->e[slot].ep_shape = ic_ep_shape(cur_ep, sh_id);
                            ic->e[slot].next_shape = next_sh;
                            ic->e[slot].kind = RT_SIC_SHAPE_ADD;
                            ic->e[slot].offset = (int16_t)nidx;
                            ic->e[slot].present_offset = -1;
                            ic->e[0].next = (uint8_t)((slot + 1) & 3);
                            rt_gc_sic_dirty(ic);
                            if (bag && (int64_t)nidx < bag->cap) {
                                bag->slots[nidx] = v;
                                bag->shape = next_sh;
                                rt_gc_wb_val(bag, v);
                                return;
                            }
                            rt_shape_bag_grow_put(ob, bag, next_sh, nidx, v);
                            return;
                        }
                    }
                    rt_obj_extra_put(ob, name, v);
                    return;
                }
            }
        }
    }
    rt_val_setattr(o, name, v);
}

static rt_val rt_val_call_method_ic_mt(rt_val recv, const rt_name *nm, rt_val *args, int64_t nargs, rt_call_ic *ic)
{
    uint32_t ep = rt_mro_epoch_load();
    rt_atomic_u32 *seqp = rt_ic_seq_slot(ic);
    if (rt_val_is_class(recv)) {
        rt_class *c = rt_val_class_ptr(recv);
        uint64_t ckey = ic_ep_shape(ep, RT_SHAPE_ID_EMPTY);
        uint32_t s1 = (uint32_t)RT_ATOMIC_LOAD_ACQ(seqp);
        if (!(s1 & 1u)) {
            rt_call_ic_ent snap[4];
            for (int k = 0; k < 4; k++) snap[k] = ic->e[k];
            RT_ATOMIC_FENCE_ACQ();
            if ((uint32_t)RT_ATOMIC_LOAD_RELAXED(seqp) == s1) {
                for (int k = 0; k < 4; k++) {
                    const rt_call_ic_ent *e = &snap[k];
                    if (e->cls != c || e->ep_shape != ckey) continue;
                    if (e->kind == RT_CIC_CLS_NOBIND) return call_func(e->fn, args, nargs);
                    if (e->kind == RT_CIC_CLS_CLASSMETHOD) {
                        if (nargs == 0) return call_func(e->fn, &recv, 1);
                        rt_val sbuf[16];
                        rt_val *av = nargs < 16 ? sbuf : rt_alloc((size_t)(nargs + 1) * sizeof(rt_val));
                        av[0] = recv;
                        for (int64_t i = 0; i < nargs; i++) av[i + 1] = args[i];
                        return call_func(e->fn, av, nargs + 1);
                    }
                }
            }
        }
        class_ready(c);
        rt_class *meta = cls_live ? cls_meta(c) : &rt_type_type;
        rt_val dummy, mval;
        if ((meta == &rt_type_type || !mro_method(meta, rt_wk(RT_WK_GETATTRIBUTE), &dummy)) && class_find(c, nm, &mval)) {
            uint8_t kind = RT_CIC_EMPTY;
            const rt_func *fn = NULL;
            if (rt_val_is_func(mval)) { kind = RT_CIC_CLS_NOBIND; fn = rt_val_func_ptr(mval); }
            else if (descr_live && rt_val_is_obj(mval)) {
                const rt_func *wf = descr_wrap_func(mval, 2);
                if (wf) { kind = RT_CIC_CLS_CLASSMETHOD; fn = wf; }
                else if ((wf = descr_wrap_func(mval, 3)) != NULL) { kind = RT_CIC_CLS_NOBIND; fn = wf; }
            }
            if (kind != RT_CIC_EMPTY) {
                rt_ic_write_begin(ic);
                uint32_t cur_ep = rt_mro_epoch_load();
                int slot = (int)(ic->e[0].next & 3u);
                for (int k = 0; k < 4; k++) if ((uint32_t)(ic->e[k].ep_shape >> 32) != cur_ep) { slot = k; break; }
                ic->e[slot].cls = c; ic->e[slot].ep_shape = ic_ep_shape(cur_ep, RT_SHAPE_ID_EMPTY);
                ic->e[slot].fn = fn; ic->e[slot].slot_idx = 0; ic->e[slot].kind = kind;
                ic->e[0].next = (uint8_t)((slot + 1) & 3);
                rt_gc_cic_dirty(ic);
                rt_ic_write_end(ic);
                if (kind == RT_CIC_CLS_NOBIND) return call_func(fn, args, nargs);
                if (nargs == 0) return call_func(fn, &recv, 1);
                rt_val sbuf[16];
                rt_val *av = nargs < 16 ? sbuf : rt_alloc((size_t)(nargs + 1) * sizeof(rt_val));
                av[0] = recv;
                for (int64_t i = 0; i < nargs; i++) av[i + 1] = args[i];
                return call_func(fn, av, nargs + 1);
            }
        }
        return rt_obj_call_method(recv, nm, args, nargs);
    }
    if (!rt_val_is_obj(recv)) return rt_val_call_method_nm(recv, nm, args, nargs);
    rt_obj *ob = rt_val_obj_ptr(recv);
    rt_class *c = ob->cls;
    rt_obj_lock(ob);
    rt_shape_bag *bag = (rt_shape_bag *)ob->extra;
    rt_shape *sh = bag ? bag->shape : NULL;
    uint32_t sh_id = sh ? sh->id : RT_SHAPE_ID_EMPTY;
    uint64_t key = ic_ep_shape(ep, sh_id);
    uint32_t s1 = (uint32_t)RT_ATOMIC_LOAD_ACQ(seqp);
    if (!(s1 & 1u)) {
        rt_call_ic_ent snap[4];
        for (int k = 0; k < 4; k++) snap[k] = ic->e[k];
        RT_ATOMIC_FENCE_ACQ();
        if ((uint32_t)RT_ATOMIC_LOAD_RELAXED(seqp) == s1) {
            for (int k = 0; k < 4; k++) {
                const rt_call_ic_ent *e = &snap[k];
                if (e->cls != c || e->ep_shape != key || e->kind >= RT_CIC_CLS_NOBIND) continue;
                if (e->kind == RT_CIC_SHAPE_SLOT) {
                    rt_val fnv = bag->slots[e->slot_idx];
                    rt_obj_unlock(ob);
                    return rt_val_call(fnv, args, nargs);
                }
                rt_obj_unlock(ob);
                return call_ic_dispatch(recv, c, e, args, nargs);
            }
        }
    }
    rt_obj_unlock(ob);
    if (c != &rt_super_cls && nm->wk != RT_WK_CLASS && nm->wk != RT_WK_DICT && sh_id != RT_SHAPE_ID_DICT) {
        class_ready(c);
        if (!cls_has_getattribute(c)) {
            uint8_t mres;
            rt_val mval;
            obj_mro_lookup(c, nm, &mres, &mval);
            if (mres != MRO_RES_DATA_DESCR) {
                rt_obj_lock(ob);
                bag = (rt_shape_bag *)ob->extra;
                sh = bag ? bag->shape : NULL;
                sh_id = sh ? sh->id : RT_SHAPE_ID_EMPTY;
                if (sh && sh_id != RT_SHAPE_ID_DICT) {
                    int32_t sidx = rt_shape_find(sh, nm);
                    if (sidx >= 0) {
                        rt_val fnv = bag->slots[sidx];
                        rt_obj_unlock(ob);
                        rt_ic_write_begin(ic);
                        uint32_t cur_ep = rt_mro_epoch_load();
                        int slot = (int)(ic->e[0].next & 3u);
                        for (int k = 0; k < 4; k++) if ((uint32_t)(ic->e[k].ep_shape >> 32) != cur_ep) { slot = k; break; }
                        ic->e[slot].cls = c; ic->e[slot].ep_shape = ic_ep_shape(cur_ep, sh_id);
                        ic->e[slot].fn = NULL; ic->e[slot].slot_idx = (int16_t)sidx; ic->e[slot].kind = RT_CIC_SHAPE_SLOT;
                        ic->e[0].next = (uint8_t)((slot + 1) & 3);
                        rt_gc_cic_dirty(ic);
                        rt_ic_write_end(ic);
                        return rt_val_call(fnv, args, nargs);
                    }
                }
                rt_obj_unlock(ob);
                if (mres == MRO_RES_NONDATA && !mro_find_field(c, nm) && sh_id != RT_SHAPE_ID_DICT) {
                    uint8_t kind = RT_CIC_EMPTY;
                    const rt_func *fn = NULL;
                    if (rt_val_is_func(mval)) {
                        fn = rt_val_func_ptr(mval);
                        if (fn->has_env & RT_FUNC_NOBIND) kind = RT_CIC_NOBIND;
                        else if (!fn->sig && !(fn->has_env & 1) && !(fn->co_flags & 0x100) && fn->nparams >= 1) kind = RT_CIC_DIRECT;
                        else kind = RT_CIC_FUNC;
                    } else if (descr_live && rt_val_is_obj(mval)) {
                        const rt_func *wf = descr_wrap_func(mval, 2);
                        if (wf) { kind = RT_CIC_CLASSMETHOD; fn = wf; }
                        else if ((wf = descr_wrap_func(mval, 3)) != NULL) { kind = RT_CIC_NOBIND; fn = wf; }
                    }
                    if (kind != RT_CIC_EMPTY) {
                        rt_call_ic_ent local_ent;
                        rt_ic_write_begin(ic);
                        uint32_t cur_ep = rt_mro_epoch_load();
                        int slot = (int)(ic->e[0].next & 3u);
                        for (int k = 0; k < 4; k++) if ((uint32_t)(ic->e[k].ep_shape >> 32) != cur_ep) { slot = k; break; }
                        ic->e[slot].cls = c; ic->e[slot].ep_shape = ic_ep_shape(cur_ep, sh_id);
                        ic->e[slot].fn = fn; ic->e[slot].slot_idx = 0; ic->e[slot].kind = kind;
                        ic->e[0].next = (uint8_t)((slot + 1) & 3);
                        local_ent = ic->e[slot];
                        rt_gc_cic_dirty(ic);
                        rt_ic_write_end(ic);
                        return call_ic_dispatch(recv, c, &local_ent, args, nargs);
                    }
                }
            }
        }
    }
    return rt_obj_call_method(recv, nm, args, nargs);
}

rt_val rt_val_call_method_ic(rt_val recv, const rt_name *nm, rt_val *args, int64_t nargs, rt_call_ic *ic)
{
    if (rt_mt_is_active()) return rt_val_call_method_ic_mt(recv, nm, args, nargs, ic);
    uint32_t ep = (uint32_t)rt_mro_epoch;
    if (rt_val_is_class(recv)) {
        rt_class *c = rt_val_class_ptr(recv);
        uint64_t ckey = ic_ep_shape(ep, RT_SHAPE_ID_EMPTY);
        for (int k = 0; k < 4; k++) {
            const rt_call_ic_ent *e = &ic->e[k];
            if (e->cls != c || e->ep_shape != ckey) continue;
            if (e->kind == RT_CIC_CLS_NOBIND) return call_func(e->fn, args, nargs);
            if (e->kind == RT_CIC_CLS_CLASSMETHOD) {
                if (nargs == 0) return call_func(e->fn, &recv, 1);
                rt_val sbuf[16];
                rt_val *av = nargs < 16 ? sbuf : rt_alloc((size_t)(nargs + 1) * sizeof(rt_val));
                av[0] = recv;
                for (int64_t i = 0; i < nargs; i++) av[i + 1] = args[i];
                return call_func(e->fn, av, nargs + 1);
            }
        }
        class_ready(c);
        rt_class *meta = cls_live ? cls_meta(c) : &rt_type_type;
        rt_val dummy, mval;
        if ((meta == &rt_type_type || !mro_method(meta, rt_wk(RT_WK_GETATTRIBUTE), &dummy)) && class_find(c, nm, &mval)) {
            uint8_t kind = RT_CIC_EMPTY;
            const rt_func *fn = NULL;
            if (rt_val_is_func(mval)) { kind = RT_CIC_CLS_NOBIND; fn = rt_val_func_ptr(mval); }
            else if (descr_live && rt_val_is_obj(mval)) {
                const rt_func *wf = descr_wrap_func(mval, 2);
                if (wf) { kind = RT_CIC_CLS_CLASSMETHOD; fn = wf; }
                else if ((wf = descr_wrap_func(mval, 3)) != NULL) { kind = RT_CIC_CLS_NOBIND; fn = wf; }
            }
            if (kind != RT_CIC_EMPTY) {
                int slot = (int)(ic->e[0].next & 3u);
                for (int k = 0; k < 4; k++) if ((uint32_t)(ic->e[k].ep_shape >> 32) != ep) { slot = k; break; }
                ic->e[slot].cls = c;
                ic->e[slot].ep_shape = ic_ep_shape((uint32_t)rt_mro_epoch, RT_SHAPE_ID_EMPTY);
                ic->e[slot].fn = fn;
                ic->e[slot].slot_idx = 0;
                ic->e[slot].kind = kind;
                ic->e[0].next = (uint8_t)((slot + 1) & 3);
                rt_gc_cic_dirty(ic);
                if (kind == RT_CIC_CLS_NOBIND) return call_func(fn, args, nargs);
                if (nargs == 0) return call_func(fn, &recv, 1);
                rt_val sbuf[16];
                rt_val *av = nargs < 16 ? sbuf : rt_alloc((size_t)(nargs + 1) * sizeof(rt_val));
                av[0] = recv;
                for (int64_t i = 0; i < nargs; i++) av[i + 1] = args[i];
                return call_func(fn, av, nargs + 1);
            }
        }
        return rt_obj_call_method(recv, nm, args, nargs);
    }
    if (!rt_val_is_obj(recv)) return rt_val_call_method_nm(recv, nm, args, nargs);
    rt_obj *ob = rt_val_obj_ptr(recv);
    rt_class *c = ob->cls;
    rt_shape_bag *bag = (rt_shape_bag *)ob->extra;
    rt_shape *sh = bag ? bag->shape : NULL;
    uint32_t sh_id = sh ? sh->id : RT_SHAPE_ID_EMPTY;
    uint64_t key = ic_ep_shape(ep, sh_id);
    /* Monomorphic fast path (slot 0) */
    {
        const rt_call_ic_ent *e0 = &ic->e[0];
        if (e0->cls == c && e0->ep_shape == key && e0->kind < RT_CIC_CLS_NOBIND) {
            if (e0->kind == RT_CIC_SHAPE_SLOT) return rt_val_call(bag->slots[e0->slot_idx], args, nargs);
            return call_ic_dispatch(recv, c, e0, args, nargs);
        }
    }
    for (int k = 1; k < 4; k++) {
        const rt_call_ic_ent *e = &ic->e[k];
        if (e->cls != c || e->ep_shape != key || e->kind >= RT_CIC_CLS_NOBIND) continue;
        if (e->kind == RT_CIC_SHAPE_SLOT) return rt_val_call(bag->slots[e->slot_idx], args, nargs);
        return call_ic_dispatch(recv, c, e, args, nargs);
    }
    /* IC miss: populate if safe for (c, nm) */
    if (c != &rt_super_cls && nm->wk != RT_WK_CLASS && nm->wk != RT_WK_DICT && sh_id != RT_SHAPE_ID_DICT) {
        class_ready(c);
        if (!cls_has_getattribute(c)) {
            uint8_t mres;
            rt_val mval;
            obj_mro_lookup(c, nm, &mres, &mval);
            if (mres != MRO_RES_DATA_DESCR) {
                if (sh) {
                    int32_t sidx = rt_shape_find(sh, nm);
                    if (sidx >= 0) {
                        int slot = (int)(ic->e[0].next & 3u);
                        for (int k = 0; k < 4; k++) if ((uint32_t)(ic->e[k].ep_shape >> 32) != ep) { slot = k; break; }
                        ic->e[slot].cls = c;
                        ic->e[slot].ep_shape = ic_ep_shape((uint32_t)rt_mro_epoch, sh_id);
                        ic->e[slot].fn = NULL;
                        ic->e[slot].slot_idx = (int16_t)sidx;
                        ic->e[slot].kind = RT_CIC_SHAPE_SLOT;
                        ic->e[0].next = (uint8_t)((slot + 1) & 3);
                        rt_gc_cic_dirty(ic);
                        return rt_val_call(bag->slots[sidx], args, nargs);
                    }
                }
                if (mres == MRO_RES_NONDATA && !mro_find_field(c, nm)) {
                    uint8_t kind = RT_CIC_EMPTY;
                    const rt_func *fn = NULL;
                    if (rt_val_is_func(mval)) {
                        fn = rt_val_func_ptr(mval);
                        if (fn->has_env & RT_FUNC_NOBIND) kind = RT_CIC_NOBIND;
                        else if (!fn->sig && !(fn->has_env & 1) && !(fn->co_flags & 0x100) && fn->nparams >= 1) kind = RT_CIC_DIRECT;
                        else kind = RT_CIC_FUNC;
                    } else if (descr_live && rt_val_is_obj(mval)) {
                        const rt_func *wf = descr_wrap_func(mval, 2);
                        if (wf) { kind = RT_CIC_CLASSMETHOD; fn = wf; }
                        else if ((wf = descr_wrap_func(mval, 3)) != NULL) { kind = RT_CIC_NOBIND; fn = wf; }
                    }
                    if (kind != RT_CIC_EMPTY) {
                        int slot = (int)(ic->e[0].next & 3u);
                        for (int k = 0; k < 4; k++) if ((uint32_t)(ic->e[k].ep_shape >> 32) != ep) { slot = k; break; }
                        ic->e[slot].cls = c;
                        ic->e[slot].ep_shape = ic_ep_shape((uint32_t)rt_mro_epoch, sh_id);
                        ic->e[slot].fn = fn;
                        ic->e[slot].slot_idx = 0;
                        ic->e[slot].kind = kind;
                        ic->e[0].next = (uint8_t)((slot + 1) & 3);
                        rt_gc_cic_dirty(ic);
                        return call_ic_dispatch(recv, c, &ic->e[slot], args, nargs);
                    }
                }
            }
        }
    }
    return rt_obj_call_method(recv, nm, args, nargs);
}

rt_val rt_obj_call_slot(rt_obj *o, rt_slot *s, rt_val *args, int64_t nargs)
{
    class_ready(o->cls);
    if (s->set && !o->extra && !s->shadow && o->cls->nmro <= 1) return call_self(s->fn, rt_val_obj(o), args, nargs);
    return rt_obj_call_method(rt_val_obj(o), s->id, args, nargs);
}


/* ---------- globals() ---------- */

typedef struct { const rt_name *name; rt_val *slot; uint8_t *bound; rt_gc_mod_roots *mod; uint8_t is_class; } gent;
static gent *g_tab;
static int64_t g_cap, g_used;

static gent *g_find(const rt_name *n)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_lock_acquire(&rt_name_lock);
    if (!g_cap) { if (mt) rt_lock_release(&rt_name_lock); return NULL; }
    uint64_t mask = (uint64_t)g_cap - 1, i = ntab_hash(n) & mask;
    for (;;) {
        gent *e = &g_tab[i];
        if (!e->name) { if (mt) rt_lock_release(&rt_name_lock); return NULL; }
        if (e->name == n) { if (mt) rt_lock_release(&rt_name_lock); return e; }
        i = (i + 1) & mask;
    }
}

static gent *g_add(const rt_name *n, rt_val *slot, uint8_t *bound)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_lock_acquire(&rt_name_lock);
    gent *e = g_find(n);
    if (!e) {
        if ((g_used + 1) * 3 > g_cap * 2) {
            int64_t ncap = g_cap ? g_cap * 2 : 64;
            gent *nt = rt_alloc_kind((size_t)ncap * sizeof *nt, RT_GCK_IMMUTABLE);
            for (int64_t k = 0; k < g_cap; k++) {
                if (!g_tab[k].name) continue;
                uint64_t mask = (uint64_t)ncap - 1, j = ntab_hash(g_tab[k].name) & mask;
                while (nt[j].name) j = (j + 1) & mask;
                nt[j] = g_tab[k];
            }
            g_tab = nt;
            g_cap = ncap;
        }
        uint64_t mask = (uint64_t)g_cap - 1, j = ntab_hash(n) & mask;
        while (g_tab[j].name) j = (j + 1) & mask;
        e = &g_tab[j];
        e->name = n;
        g_used++;
    }
    e->slot = slot;
    e->bound = bound;
    rt_gc_wb(e);
    if (mt) rt_lock_release(&rt_name_lock);
    return e;
}

static bool g_is_bound(const gent *g) { return g && (!g->bound || *g->bound); }

void rt_globals_register(const char *name, rt_val *slot, uint8_t *bound) { g_add(rt_name_c(name), slot, bound); }

void rt_globals_register_mod(const char *name, rt_val *slot, uint8_t *bound, rt_gc_mod_roots *mod)
{
    gent *e = g_add(rt_name_c(name), slot, bound);
    e->mod = mod;
}

/* A class is a global from its class statement on. globals()['C'] reads it; replacing it is not supported (the program's own uses of C are static). */
void rt_globals_register_class(const char *name, rt_class *c)
{
    rt_val *slot = rt_alloc_kind(sizeof *slot, RT_GCK_VALS);
    *slot = rt_val_class(c);
    g_add(rt_name_c(name), slot, NULL)->is_class = 1;
}

/* The module attributes of a script that globals() also holds. 1: *out is set, 2: CPython has it but canopy cannot (an abort), 0: no. */
static int g_module_attr(rt_str name, rt_val *out)
{
    static const char *const unsupported[] = { "__doc__", "__file__", "__loader__", "__builtins__", NULL };   /* __cached__ is no key of a script's globals(): KeyError */
    if (name.len == 8 && memcmp(name.p, "__name__", 8) == 0) { *out = cstr_val("__main__"); return 1; }
    if (name.len == 11 && memcmp(name.p, "__package__", 11) == 0) { *out = rt_val_none(); return 1; }
    if (name.len == 8 && memcmp(name.p, "__spec__", 8) == 0) { *out = rt_val_none(); return 1; }
    for (int i = 0; unsupported[i]; i++) {
        size_t n = strlen(unsupported[i]);
        if ((size_t)name.len == n && memcmp(name.p, unsupported[i], n) == 0) return 2;
    }
    return 0;
}

static _Noreturn void g_module_attr_fail(rt_str name)
{
    rt_fail_fmt("NotImplementedError", "globals()['%.*s'] (a module attribute of the script) is not supported", (int)name.len, name.p);
}

/* Keys that are not str live in a plain dict: CPython's globals() accepts any hashable key (globals()[1] = 5 works). */
static rt_dict *g_extra;

static void obj_roots_init(void)
{
    if (obj_roots_done) return;
    obj_roots_done = true;
    rt_gc_add_root(&name_tab, sizeof name_tab);
    rt_gc_add_root(&ntab_dscratch, sizeof ntab_dscratch);
    rt_gc_add_root(&cls_created, sizeof cls_created);
    rt_gc_add_root(&sg_hint_cls, sizeof sg_hint_cls);
    rt_gc_add_root(&sg_hint_recv, sizeof sg_hint_recv);
    rt_gc_add_root(&fattrs, sizeof fattrs);
    rt_gc_add_root(&g_tab, sizeof g_tab);
    rt_gc_add_root(&g_extra, sizeof g_extra);
    rt_gc_enable_static_class_dirty_tracking();
    rt_gc_add_sweep_hook(mro_cache_gc_clear);
    rt_attr_err_suffix_hook = sg_fallback_suffix;
    rt_wk_init();
}

static void rt_obj_run_finalizer(rt_obj *o)
{
    rt_val saved_cur_exc = rt_cur_exc;
    rt_val saved_handled = rt_handled;
    const char *saved_stack_what = rt_stack_what;
    bool saved_aug_on = rt_aug_on;
    rt_val saved_aug_a = rt_aug_a;
    rt_val saved_aug_b = rt_aug_b;
    rt_val *saved_sort_keys = sort_keys;
    rt_val *saved_sort_keys_next = sort_keys_next;
    rt_aug_on = false;
    sort_keys = NULL;
    sort_keys_next = NULL;
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        rt_val ignored;
        obj_dunder_nm(rt_val_obj(o), rt_wk(RT_WK_DEL), NULL, 0, &ignored);
        rt_try_pop(&t);
    } else {
        (void)rt_try_caught(&t);
    }
    rt_cur_exc = saved_cur_exc;
    rt_handled = saved_handled;
    rt_stack_what = saved_stack_what;
    rt_aug_on = saved_aug_on;
    rt_aug_a = saved_aug_a;
    rt_aug_b = saved_aug_b;
    sort_keys = saved_sort_keys;
    sort_keys_next = saved_sort_keys_next;
}

static rt_dict *g_live_dict;

rt_val rt_globals_get(rt_str name)
{
    gent *g = g_find(rt_name_intern(name));
    if (g_is_bound(g)) return *g->slot;
    if (g_live_dict) {
        rt_val out;
        if (rt_dict_lookup(g_live_dict, rt_val_str(name), &out)) return out;
    }
    rt_fail_fmt("NameError", "name '%.*s' is not defined", (int)name.len, name.p);
}

void rt_globals_set(rt_str name, rt_val v)
{
    rt_val attr;
    if (g_module_attr(name, &attr)) g_module_attr_fail(name);
    const rt_name *n = rt_name_intern(name);
    gent *g = g_find(n);
    if (g && g->is_class) rt_fail("NotImplementedError", "replacing a class through globals() is not supported");
    if (!g) {
        rt_val *slot = rt_alloc_kind(sizeof *slot, RT_GCK_VALS);
        g = g_add(n, slot, NULL);
    }
    *g->slot = v;
    if (g->bound) *g->bound = 1;
    if (g->mod) rt_gc_mod_dirty_val(g->mod, v);
    else rt_gc_wb_val(g->slot, v);
    if (g_live_dict) rt_dict_set(g_live_dict, rt_val_str(name), v);
}

rt_bool rt_globals_has(rt_str name)
{
    if (g_is_bound(g_find(rt_name_intern(name)))) return true;
    if (g_live_dict && rt_dict_has(g_live_dict, rt_val_str(name))) return true;
    return false;
}

static _Noreturn void globals_key_error(rt_val key)
{
    if (!g_extra) g_extra = rt_dict_new();
    (void)rt_dict_has(g_extra, key);                          /* an unhashable key is a TypeError first, with the text of a dict lookup */
    rt_fail_key(key);
}

void rt_globals_del(rt_str name)
{
    bool removed = false;
    gent *g = g_find(rt_name_intern(name));
    if (g_is_bound(g)) {
        if (!g->bound) {
            g->bound = rt_alloc_atomic(1);
            rt_gc_wb(g);
        }
        *g->bound = 0;
        removed = true;
    }
    if (g_live_dict && rt_dict_has(g_live_dict, rt_val_str(name))) {
        rt_dict_delete(g_live_dict, rt_val_str(name));
        removed = true;
    }
    if (!removed) globals_key_error(rt_val_str(name));
}

rt_val rt_globals_getitem(rt_val key)
{
    if (!rt_val_is_str(key)) {
        rt_val out;
        if (g_extra && rt_dict_lookup(g_extra, key, &out)) return out;
        if (g_live_dict && rt_dict_lookup(g_live_dict, key, &out)) return out;
        globals_key_error(key);
    }
    gent *g = g_find(rt_name_intern(*rt_val_str_ptr(key)));
    if (g_is_bound(g)) return *g->slot;
    if (g_live_dict) {
        rt_val out;
        if (rt_dict_lookup(g_live_dict, key, &out)) return out;
    }
    rt_val attr;
    int m = g_module_attr(*rt_val_str_ptr(key), &attr);
    if (m == 1) return attr;
    if (m == 2) g_module_attr_fail(*rt_val_str_ptr(key));
    globals_key_error(key);
}

void rt_globals_setitem(rt_val key, rt_val v)
{
    if (!rt_val_is_str(key)) {
        if (!g_extra) g_extra = rt_dict_new();
        rt_dict_set(g_extra, key, v);
        if (g_live_dict) rt_dict_set(g_live_dict, key, v);
        return;
    }
    rt_globals_set(*rt_val_str_ptr(key), v);
}

rt_bool rt_globals_contains(rt_val key)
{
    if (!rt_val_is_str(key)) {
        if (!g_extra) g_extra = rt_dict_new();
        if (rt_dict_has(g_extra, key)) return true;           /* an unhashable key raises the text of a dict lookup */
        return g_live_dict && rt_dict_has(g_live_dict, key);
    }
    if (rt_globals_has(*rt_val_str_ptr(key))) return true;
    rt_val attr;
    int m = g_module_attr(*rt_val_str_ptr(key), &attr);
    if (m == 2) g_module_attr_fail(*rt_val_str_ptr(key));
    return m == 1;
}

void rt_globals_delitem(rt_val key)
{
    if (!rt_val_is_str(key)) {
        rt_val out;
        bool removed = false;
        if (g_extra && rt_dict_lookup(g_extra, key, &out)) {
            rt_dict_delete(g_extra, key);
            removed = true;
        }
        if (g_live_dict && rt_dict_lookup(g_live_dict, key, &out)) {
            rt_dict_delete(g_live_dict, key);
            removed = true;
        }
        if (!removed) globals_key_error(key);
        return;
    }
    rt_globals_del(*rt_val_str_ptr(key));
}

rt_dict *rt_globals_dict(void)
{
    if (!g_live_dict) {
        g_live_dict = rt_dict_new();
        rt_gc_add_root(&g_live_dict, sizeof g_live_dict);
        rt_dict_set(g_live_dict, cstr_val("__name__"), cstr_val("__main__"));
        rt_dict_set(g_live_dict, cstr_val("__package__"), rt_val_none());
        rt_dict_set(g_live_dict, cstr_val("__spec__"), rt_val_none());
    }
    rt_dict *d = g_live_dict;
    for (int64_t i = 0; i < g_cap; i++) {
        if (!g_tab[i].name || !g_is_bound(&g_tab[i])) continue;
        rt_dict_set(d, rt_val_str(g_tab[i].name->s), *g_tab[i].slot);
    }
    if (g_extra) {
        for (int64_t i = 0; i < g_extra->nent; i++) {
            const rt_dict_entry *e = &g_extra->ent[i];
            if (rt_val_is_dummy(e->key)) continue;
            rt_dict_set(d, e->key, e->value);
        }
    }
    return d;
}

rt_val rt_match_args(rt_val cls, rt_val npos_v)
{
    int64_t npos = rt_val_as_int(npos_v);
    if (!rt_val_is_class(cls)) rt_fail("TypeError", "called match pattern must be a type");
    rt_class *c = rt_val_class_ptr(cls);
    if (c == &rt_type_bool || c == &rt_type_bytearray || c == &rt_type_bytes || c == &rt_type_complex ||
        c == &rt_type_dict || c == &rt_type_float || c == &rt_type_frozenset || c == &rt_type_int ||
        c == &rt_type_list || c == &rt_type_set || c == &rt_type_str || c == &rt_type_tuple) {
        if (npos > 1) {
            rt_fail_fmt("TypeError", "%s() accepts 1 positional sub-pattern (%lld given)", c->name, (long long)npos);
        }
        return rt_val_none();
    }
    rt_val empty = rt_val_tuple(rt_tuple_new(0));
    rt_val ma = rt_val_getattr_default(cls, rt_name_c("__match_args__"), empty);
    if (!rt_val_is_tuple(ma)) {
        rt_fail_fmt("TypeError", "%s.__match_args__ must be a tuple (got %s)", c->name, tag_name(ma));
    }
    if (rt_val_tuple_ptr(ma)->len < npos) {
        rt_fail_fmt("TypeError", "%s() accepts %lld positional sub-pattern%s (%lld given)",
                    c->name, (long long)rt_val_tuple_ptr(ma)->len, rt_val_tuple_ptr(ma)->len == 1 ? "" : "s", (long long)npos);
    }
    for (int64_t i = 0; i < npos; i++) {
        if (!rt_val_is_str(rt_val_tuple_ptr(ma)->items[i])) {
            rt_fail_fmt("TypeError", "%s.__match_args__[%lld] must be a str (got %s)",
                        c->name, (long long)i, tag_name(rt_val_tuple_ptr(ma)->items[i]));
        }
    }
    return ma;
}
