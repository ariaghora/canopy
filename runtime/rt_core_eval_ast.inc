/* canopy runtime: bidirectional conversion between rt_core_eval's EvNode AST and _ast.AST nodes.
 * Included by runtime/rt_core_eval.inc; plain ISO C11 only. */

static void ev_ast_set_loc(rt_val node, int line, int col, int end_line, int end_col)
{
    int lno = line > 0 ? line : 1;
    int coff = col > 0 ? col - 1 : 0;
    int elno = end_line > 0 ? end_line : lno;
    int ecoff = end_col > 0 ? end_col - 1 : coff;
    rt_ast_set_loc(node, lno, coff, elno, ecoff);
}

static void ev_ast_node_loc(rt_val node, const EvNode *n)
{
    ev_ast_set_loc(node, n->line, n->col, n->end_line, n->end_col);
}

static rt_val ev_ast_cstr(const char *s)
{
    return rt_val_str((rt_str){ s, (int64_t)strlen(s) });
}

static rt_val ev_ast_op_node(EvOp op)
{
    switch (op) {
    case EV_OP_ADD:      return rt_ast_node_new(RT_AST_ADD);
    case EV_OP_SUB:      return rt_ast_node_new(RT_AST_SUB);
    case EV_OP_MUL:      return rt_ast_node_new(RT_AST_MULT);
    case EV_OP_DIV:      return rt_ast_node_new(RT_AST_DIV);
    case EV_OP_FLOORDIV: return rt_ast_node_new(RT_AST_FLOOR_DIV);
    case EV_OP_MOD:      return rt_ast_node_new(RT_AST_MOD_OP);
    case EV_OP_POW:      return rt_ast_node_new(RT_AST_POW);
    case EV_OP_LSHIFT:   return rt_ast_node_new(RT_AST_LSHIFT);
    case EV_OP_RSHIFT:   return rt_ast_node_new(RT_AST_RSHIFT);
    case EV_OP_BITAND:   return rt_ast_node_new(RT_AST_BIT_AND);
    case EV_OP_BITOR:    return rt_ast_node_new(RT_AST_BIT_OR);
    case EV_OP_BITXOR:   return rt_ast_node_new(RT_AST_BIT_XOR);
    case EV_OP_MATMUL:   return rt_ast_node_new(RT_AST_MAT_MULT);
    case EV_OP_UPLUS:    return rt_ast_node_new(RT_AST_UADD);
    case EV_OP_UMINUS:   return rt_ast_node_new(RT_AST_USUB);
    case EV_OP_INVERT:   return rt_ast_node_new(RT_AST_INVERT);
    case EV_OP_NOT:      return rt_ast_node_new(RT_AST_NOT);
    case EV_OP_AND:      return rt_ast_node_new(RT_AST_AND);
    case EV_OP_OR:       return rt_ast_node_new(RT_AST_OR);
    case EV_OP_EQ:       return rt_ast_node_new(RT_AST_EQ);
    case EV_OP_NE:       return rt_ast_node_new(RT_AST_NOT_EQ);
    case EV_OP_LT:       return rt_ast_node_new(RT_AST_LT);
    case EV_OP_LE:       return rt_ast_node_new(RT_AST_LT_E);
    case EV_OP_GT:       return rt_ast_node_new(RT_AST_GT);
    case EV_OP_GE:       return rt_ast_node_new(RT_AST_GT_E);
    case EV_OP_IN:       return rt_ast_node_new(RT_AST_IN);
    case EV_OP_NOTIN:    return rt_ast_node_new(RT_AST_NOT_IN);
    case EV_OP_IS:       return rt_ast_node_new(RT_AST_IS);
    case EV_OP_ISNOT:    return rt_ast_node_new(RT_AST_IS_NOT);
    }
    return rt_ast_node_new(RT_AST_ADD);
}

static rt_val ev_expr_to_ast(EvNode *n, int ctx);
static rt_val ev_stmt_to_ast(EvNode *n);
static rt_list *ev_suite_to_ast_list(EvNode *suite);

static rt_val ev_arg_to_ast(const EvParam *p)
{
    rt_val a = rt_ast_node_new(RT_AST_ARG);
    rt_ast_set_field(a, "arg", ev_ast_cstr(p->name));
    if (p->ann) {
        rt_ast_set_field(a, "annotation", ev_expr_to_ast(p->ann, RT_AST_LOAD));
    }
    ev_ast_set_loc(a, p->line, p->col, p->end_line, p->end_col);
    return a;
}

static rt_val ev_params_to_ast(const EvParams *ps)
{
    rt_val args_node = rt_ast_node_new(RT_AST_ARGUMENTS);
    rt_list *posonly = rt_list_new();
    rt_list *pos = rt_list_new();
    rt_list *kwonly = rt_list_new();
    rt_list *kw_defaults = rt_list_new();
    rt_list *defaults = rt_list_new();
    rt_val vararg = rt_val_none();
    rt_val kwarg = rt_val_none();
    int has_vararg = 0, has_kwarg = 0;

    for (int i = 0; i < ps->len; i++) {
        const EvParam *p = &ps->items[i];
        rt_val av = ev_arg_to_ast(p);
        if (p->kind == 0) {
            rt_list_append(posonly, av);
            if (p->dflt) rt_list_append(defaults, ev_expr_to_ast(p->dflt, RT_AST_LOAD));
        } else if (p->kind == 1) {
            rt_list_append(pos, av);
            if (p->dflt) rt_list_append(defaults, ev_expr_to_ast(p->dflt, RT_AST_LOAD));
        } else if (p->kind == 2) {
            vararg = av;
            has_vararg = 1;
        } else if (p->kind == 3) {
            rt_list_append(kwonly, av);
            rt_list_append(kw_defaults, p->dflt ? ev_expr_to_ast(p->dflt, RT_AST_LOAD) : rt_val_none());
        } else if (p->kind == 4) {
            kwarg = av;
            has_kwarg = 1;
        }
    }

    rt_ast_set_field(args_node, "posonlyargs", rt_val_list(posonly));
    rt_ast_set_field(args_node, "args", rt_val_list(pos));
    if (has_vararg) rt_ast_set_field(args_node, "vararg", vararg);
    rt_ast_set_field(args_node, "kwonlyargs", rt_val_list(kwonly));
    rt_ast_set_field(args_node, "kw_defaults", rt_val_list(kw_defaults));
    if (has_kwarg) rt_ast_set_field(args_node, "kwarg", kwarg);
    rt_ast_set_field(args_node, "defaults", rt_val_list(defaults));
    return args_node;
}

static rt_list *ev_tparams_to_ast(const EvTypeParam *tps, int n)
{
    rt_list *out = rt_list_new();
    for (int i = 0; i < n; i++) {
        const EvTypeParam *tp = &tps[i];
        int cid = tp->kind == 1 ? RT_AST_TYPE_VAR_TUPLE : tp->kind == 2 ? RT_AST_PARAM_SPEC : RT_AST_TYPE_VAR;
        rt_val node = rt_ast_node_new(cid);
        rt_ast_set_field(node, "name", ev_ast_cstr(tp->name));
        if (tp->kind == 0 && tp->bound) {
            rt_ast_set_field(node, "bound", ev_expr_to_ast(tp->bound, RT_AST_LOAD));
        }
        if (tp->dflt) {
            rt_ast_set_field(node, "default_value", ev_expr_to_ast(tp->dflt, RT_AST_LOAD));
        }
        ev_ast_set_loc(node, tp->line, tp->col, tp->end_line, tp->end_col);
        rt_list_append(out, node);
    }
    return out;
}

static void ev_call_args_to_ast(const EvCallArg *cargs, int nargs, rt_list *args_out, rt_list *kw_out)
{
    for (int i = 0; i < nargs; i++) {
        const EvCallArg *ca = &cargs[i];
        if (ca->is_star) {
            rt_val st = rt_ast_node_new(RT_AST_STARRED);
            rt_ast_set_field(st, "value", ev_expr_to_ast(ca->val, RT_AST_LOAD));
            rt_ast_set_field(st, "ctx", rt_ast_node_new(RT_AST_LOAD));
            ev_ast_set_loc(st, ca->line, ca->col, ca->end_line, ca->end_col);
            rt_list_append(args_out, st);
        } else if (ca->is_dblstar || ca->kw != NULL) {
            rt_val kw = rt_ast_node_new(RT_AST_KEYWORD);
            if (ca->kw) rt_ast_set_field(kw, "arg", ev_ast_cstr(ca->kw));
            rt_ast_set_field(kw, "value", ev_expr_to_ast(ca->val, RT_AST_LOAD));
            ev_ast_set_loc(kw, ca->line, ca->col, ca->end_line, ca->end_col);
            rt_list_append(kw_out, kw);
        } else {
            rt_list_append(args_out, ev_expr_to_ast(ca->val, RT_AST_LOAD));
        }
    }
}

static rt_list *ev_comp_clauses_to_ast(const EvCompClause *cs, int n)
{
    rt_list *gens = rt_list_new();
    for (int i = 0; i < n; i++) {
        rt_val g = rt_ast_node_new(RT_AST_COMPREHENSION);
        rt_ast_set_field(g, "target", ev_expr_to_ast(cs[i].target, RT_AST_STORE));
        rt_ast_set_field(g, "iter", ev_expr_to_ast(cs[i].iter, RT_AST_LOAD));
        rt_list *ifs = rt_list_new();
        for (int j = 0; j < cs[i].nifs; j++) {
            rt_list_append(ifs, ev_expr_to_ast(cs[i].ifs[j], RT_AST_LOAD));
        }
        rt_ast_set_field(g, "ifs", rt_val_list(ifs));
        rt_ast_set_field(g, "is_async", rt_val_int(cs[i].is_async ? 1 : 0));
        rt_list_append(gens, g);
    }
    return gens;
}

static void ev_fstr_push_lit_ast(rt_list *vals, rt_str s, const EvNode *parent)
{
    if (s.len == 0) return;
    if (vals->len > 0) {
        rt_val last = rt_list_item(vals, vals->len - 1);
        if (rt_val_is_obj(last) && rt_val_obj_ptr(last)->cls == rt_ast_class(RT_AST_CONSTANT)) {
            rt_val lv;
            if (rt_obj_extra_get(rt_val_obj_ptr(last), rt_name_c("value"), &lv) && rt_val_is_str(lv)) {
                rt_str merged = rt_str_concat(*rt_val_str_ptr(lv), s);
                rt_ast_set_field(last, "value", rt_val_str(merged));
                return;
            }
        }
    }
    rt_val cn = rt_ast_node_new(RT_AST_CONSTANT);
    rt_ast_set_field(cn, "value", rt_val_str(s));
    ev_ast_node_loc(cn, parent);
    rt_list_append(vals, cn);
}

static rt_val ev_fstr_spec_to_ast(EvNode *spec)
{
    if (!spec) return rt_val_none();
    if (spec->kind == EV_N_CONST) {
        rt_val js = rt_ast_node_new(RT_AST_JOINED_STR);
        rt_list *vs = rt_list_new();
        rt_val cn = rt_ast_node_new(RT_AST_CONSTANT);
        rt_ast_set_field(cn, "value", spec->u.constant);
        ev_ast_node_loc(cn, spec);
        rt_list_append(vs, cn);
        rt_ast_set_field(js, "values", rt_val_list(vs));
        ev_ast_node_loc(js, spec);
        return js;
    }
    return ev_expr_to_ast(spec, RT_AST_LOAD);
}

static void ev_boolop_collect(EvNode *n, EvOp op, rt_list *vals)
{
    if (n->kind == EV_N_BOOLOP && n->u.op.op == op && !n->paren) {
        ev_boolop_collect(n->u.op.a, op, vals);
        ev_boolop_collect(n->u.op.b, op, vals);
    } else {
        rt_list_append(vals, ev_expr_to_ast(n, RT_AST_LOAD));
    }
}

static rt_val ev_expr_to_ast(EvNode *n, int ctx)
{
    rt_val out;
    switch (n->kind) {
    case EV_N_CONST:
        out = rt_ast_node_new(RT_AST_CONSTANT);
        rt_ast_set_field(out, "value", n->u.constant);
        if (n->str_kind) rt_ast_set_field(out, "kind", ev_ast_cstr(n->str_kind));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_NAME:
        out = rt_ast_node_new(RT_AST_NAME);
        rt_ast_set_field(out, "id", ev_ast_cstr(n->u.name.id));
        rt_ast_set_field(out, "ctx", rt_ast_node_new(ctx));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_LIST:
    case EV_N_TUPLE: {
        out = rt_ast_node_new(n->kind == EV_N_LIST ? RT_AST_LIST : RT_AST_TUPLE);
        rt_list *elts = rt_list_new();
        for (int i = 0; i < n->u.seq.len; i++) {
            rt_list_append(elts, ev_expr_to_ast(n->u.seq.items[i], ctx));
        }
        rt_ast_set_field(out, "elts", rt_val_list(elts));
        rt_ast_set_field(out, "ctx", rt_ast_node_new(ctx));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_SET: {
        out = rt_ast_node_new(RT_AST_SET);
        rt_list *elts = rt_list_new();
        for (int i = 0; i < n->u.seq.len; i++) {
            rt_list_append(elts, ev_expr_to_ast(n->u.seq.items[i], RT_AST_LOAD));
        }
        rt_ast_set_field(out, "elts", rt_val_list(elts));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_DICT: {
        out = rt_ast_node_new(RT_AST_DICT);
        rt_list *keys = rt_list_new();
        rt_list *vals = rt_list_new();
        for (int i = 0; i < n->u.dict.len; i++) {
            rt_list_append(keys, n->u.dict.entries[i].key ? ev_expr_to_ast(n->u.dict.entries[i].key, RT_AST_LOAD) : rt_val_none());
            rt_list_append(vals, ev_expr_to_ast(n->u.dict.entries[i].val, RT_AST_LOAD));
        }
        rt_ast_set_field(out, "keys", rt_val_list(keys));
        rt_ast_set_field(out, "values", rt_val_list(vals));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_UNARY:
        out = rt_ast_node_new(RT_AST_UNARY_OP);
        rt_ast_set_field(out, "op", ev_ast_op_node(n->u.op.op));
        rt_ast_set_field(out, "operand", ev_expr_to_ast(n->u.op.a, RT_AST_LOAD));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_BINOP:
        out = rt_ast_node_new(RT_AST_BIN_OP);
        rt_ast_set_field(out, "left", ev_expr_to_ast(n->u.op.a, RT_AST_LOAD));
        rt_ast_set_field(out, "op", ev_ast_op_node(n->u.op.op));
        rt_ast_set_field(out, "right", ev_expr_to_ast(n->u.op.b, RT_AST_LOAD));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_BOOLOP: {
        out = rt_ast_node_new(RT_AST_BOOL_OP);
        rt_list *vals = rt_list_new();
        ev_boolop_collect(n->u.op.a, n->u.op.op, vals);
        ev_boolop_collect(n->u.op.b, n->u.op.op, vals);
        rt_ast_set_field(out, "op", ev_ast_op_node(n->u.op.op));
        rt_ast_set_field(out, "values", rt_val_list(vals));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_COMPARE: {
        out = rt_ast_node_new(RT_AST_COMPARE);
        rt_ast_set_field(out, "left", ev_expr_to_ast(n->u.cmp.left, RT_AST_LOAD));
        rt_list *ops = rt_list_new();
        rt_list *comps = rt_list_new();
        for (int i = 0; i < n->u.cmp.len; i++) {
            rt_list_append(ops, ev_ast_op_node(n->u.cmp.ops[i]));
            rt_list_append(comps, ev_expr_to_ast(n->u.cmp.comparators[i], RT_AST_LOAD));
        }
        rt_ast_set_field(out, "ops", rt_val_list(ops));
        rt_ast_set_field(out, "comparators", rt_val_list(comps));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_IFEXP:
        out = rt_ast_node_new(RT_AST_IF_EXP);
        rt_ast_set_field(out, "test", ev_expr_to_ast(n->u.ifexp.cond, RT_AST_LOAD));
        rt_ast_set_field(out, "body", ev_expr_to_ast(n->u.ifexp.body, RT_AST_LOAD));
        rt_ast_set_field(out, "orelse", ev_expr_to_ast(n->u.ifexp.orelse, RT_AST_LOAD));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_WALRUS:
        out = rt_ast_node_new(RT_AST_NAMED_EXPR);
        rt_ast_set_field(out, "target", ev_expr_to_ast(n->u.walrus.target, RT_AST_STORE));
        rt_ast_set_field(out, "value", ev_expr_to_ast(n->u.walrus.val, RT_AST_LOAD));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_ATTR:
        out = rt_ast_node_new(RT_AST_ATTRIBUTE);
        rt_ast_set_field(out, "value", ev_expr_to_ast(n->u.attr.obj, RT_AST_LOAD));
        rt_ast_set_field(out, "attr", ev_ast_cstr(n->u.attr.attr));
        rt_ast_set_field(out, "ctx", rt_ast_node_new(ctx));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_SUBSCRIPT:
        out = rt_ast_node_new(RT_AST_SUBSCRIPT);
        rt_ast_set_field(out, "value", ev_expr_to_ast(n->u.sub.obj, RT_AST_LOAD));
        rt_ast_set_field(out, "slice", ev_expr_to_ast(n->u.sub.idx, RT_AST_LOAD));
        rt_ast_set_field(out, "ctx", rt_ast_node_new(ctx));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_SLICE:
        out = rt_ast_node_new(RT_AST_SLICE);
        if (n->u.slice.lower) rt_ast_set_field(out, "lower", ev_expr_to_ast(n->u.slice.lower, RT_AST_LOAD));
        if (n->u.slice.upper) rt_ast_set_field(out, "upper", ev_expr_to_ast(n->u.slice.upper, RT_AST_LOAD));
        if (n->u.slice.step) rt_ast_set_field(out, "step", ev_expr_to_ast(n->u.slice.step, RT_AST_LOAD));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_CALL: {
        out = rt_ast_node_new(RT_AST_CALL);
        rt_ast_set_field(out, "func", ev_expr_to_ast(n->u.call.callee, RT_AST_LOAD));
        rt_list *args = rt_list_new();
        rt_list *kws = rt_list_new();
        ev_call_args_to_ast(n->u.call.args, n->u.call.nargs, args, kws);
        rt_ast_set_field(out, "args", rt_val_list(args));
        rt_ast_set_field(out, "keywords", rt_val_list(kws));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_STARRED:
        out = rt_ast_node_new(RT_AST_STARRED);
        rt_ast_set_field(out, "value", ev_expr_to_ast(n->u.op.a, ctx));
        rt_ast_set_field(out, "ctx", rt_ast_node_new(ctx));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_LAMBDA:
        out = rt_ast_node_new(RT_AST_LAMBDA);
        rt_ast_set_field(out, "args", ev_params_to_ast(&n->u.func.params));
        rt_ast_set_field(out, "body", ev_expr_to_ast(n->u.func.body, RT_AST_LOAD));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_JOINED_STR:
    case EV_N_TEMPLATE_STR: {
        int is_tpl = (n->kind == EV_N_TEMPLATE_STR);
        out = rt_ast_node_new(is_tpl ? RT_AST_TEMPLATE_STR : RT_AST_JOINED_STR);
        rt_list *vals = rt_list_new();
        for (int i = 0; i < n->u.fstr.len; i++) {
            const EvFStrPart *pt = &n->u.fstr.parts[i];
            if (!pt->is_expr) {
                ev_fstr_push_lit_ast(vals, pt->lit, n);
            } else {
                if (pt->debug_prefix && pt->debug_len > 0) {
                    ev_fstr_push_lit_ast(vals, (rt_str){ pt->debug_prefix, (int64_t)pt->debug_len }, n);
                }
                rt_val fv = rt_ast_node_new(is_tpl ? RT_AST_INTERPOLATION : RT_AST_FORMATTED_VALUE);
                rt_ast_set_field(fv, "value", ev_expr_to_ast(pt->expr, RT_AST_LOAD));
                if (is_tpl) {
                    rt_str raw = pt->raw_expr ? (rt_str){ pt->raw_expr, (int64_t)pt->raw_expr_len } : RT_STR("");
                    rt_ast_set_field(fv, "str", rt_val_str(raw));
                }
                rt_ast_set_field(fv, "conversion", rt_val_int(pt->conv ? pt->conv : -1));
                if (pt->spec) {
                    rt_ast_set_field(fv, "format_spec", ev_fstr_spec_to_ast(pt->spec));
                }
                ev_ast_node_loc(fv, n);
                rt_list_append(vals, fv);
            }
        }
        rt_ast_set_field(out, "values", rt_val_list(vals));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_LISTCOMP:
    case EV_N_SETCOMP:
    case EV_N_GENEXP: {
        int cid = n->kind == EV_N_LISTCOMP ? RT_AST_LIST_COMP :
                  n->kind == EV_N_SETCOMP ? RT_AST_SET_COMP : RT_AST_GENERATOR_EXP;
        out = rt_ast_node_new(cid);
        rt_ast_set_field(out, "elt", ev_expr_to_ast(n->u.comp.elt, RT_AST_LOAD));
        rt_ast_set_field(out, "generators", rt_val_list(ev_comp_clauses_to_ast(n->u.comp.clauses, n->u.comp.nclauses)));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_DICTCOMP:
        out = rt_ast_node_new(RT_AST_DICT_COMP);
        rt_ast_set_field(out, "key", ev_expr_to_ast(n->u.comp.elt, RT_AST_LOAD));
        if (n->u.comp.val) rt_ast_set_field(out, "value", ev_expr_to_ast(n->u.comp.val, RT_AST_LOAD));
        rt_ast_set_field(out, "generators", rt_val_list(ev_comp_clauses_to_ast(n->u.comp.clauses, n->u.comp.nclauses)));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_YIELD:
        out = rt_ast_node_new(RT_AST_YIELD);
        if (n->u.op.a) rt_ast_set_field(out, "value", ev_expr_to_ast(n->u.op.a, RT_AST_LOAD));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_YIELD_FROM:
        out = rt_ast_node_new(RT_AST_YIELD_FROM);
        rt_ast_set_field(out, "value", ev_expr_to_ast(n->u.op.a, RT_AST_LOAD));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_AWAIT:
        out = rt_ast_node_new(RT_AST_AWAIT);
        rt_ast_set_field(out, "value", ev_expr_to_ast(n->u.op.a, RT_AST_LOAD));
        ev_ast_node_loc(out, n);
        return out;

    default:
        out = rt_ast_node_new(RT_AST_CONSTANT);
        rt_ast_set_field(out, "value", rt_val_none());
        ev_ast_node_loc(out, n);
        return out;
    }
}

static rt_val ev_pat_key_expr(EvPattern *kp)
{
    if (kp->kind == EV_PAT_VALUE) {
        return ev_expr_to_ast(kp->u.val_expr, RT_AST_LOAD);
    }
    if (kp->kind == EV_PAT_LITERAL && kp->is_neg) {
        rt_val u = rt_ast_node_new(RT_AST_UNARY_OP);
        rt_val c = rt_ast_node_new(RT_AST_CONSTANT);
        rt_ast_set_field(c, "value", kp->orig_lit);
        ev_ast_set_loc(c, kp->line, kp->col, kp->end_line, kp->end_col);
        rt_ast_set_field(u, "op", rt_ast_node_new(RT_AST_USUB));
        rt_ast_set_field(u, "operand", c);
        ev_ast_set_loc(u, kp->line, kp->col, kp->end_line, kp->end_col);
        return u;
    }
    rt_val c = rt_ast_node_new(RT_AST_CONSTANT);
    rt_ast_set_field(c, "value", kp->u.lit);
    ev_ast_set_loc(c, kp->line, kp->col, kp->end_line, kp->end_col);
    return c;
}

static rt_val ev_pat_to_ast(EvPattern *p)
{
    rt_val out;
    switch (p->kind) {
    case EV_PAT_WILD:
        out = rt_ast_node_new(RT_AST_MATCH_AS);
        ev_ast_set_loc(out, p->line, p->col, p->end_line, p->end_col);
        return out;

    case EV_PAT_CAPTURE:
        out = rt_ast_node_new(RT_AST_MATCH_AS);
        rt_ast_set_field(out, "name", ev_ast_cstr(p->u.name_node->u.name.id));
        ev_ast_set_loc(out, p->line, p->col, p->end_line, p->end_col);
        return out;

    case EV_PAT_SINGLETON:
        out = rt_ast_node_new(RT_AST_MATCH_SINGLETON);
        rt_ast_set_field(out, "value", p->u.lit);
        ev_ast_set_loc(out, p->line, p->col, p->end_line, p->end_col);
        return out;

    case EV_PAT_LITERAL:
    case EV_PAT_VALUE:
        out = rt_ast_node_new(RT_AST_MATCH_VALUE);
        rt_ast_set_field(out, "value", ev_pat_key_expr(p));
        ev_ast_set_loc(out, p->line, p->col, p->end_line, p->end_col);
        return out;

    case EV_PAT_OR: {
        out = rt_ast_node_new(RT_AST_MATCH_OR);
        rt_list *ps = rt_list_new();
        for (int i = 0; i < p->u.orp.nalts; i++) {
            rt_list_append(ps, ev_pat_to_ast(p->u.orp.alts[i]));
        }
        rt_ast_set_field(out, "patterns", rt_val_list(ps));
        ev_ast_set_loc(out, p->line, p->col, p->end_line, p->end_col);
        return out;
    }

    case EV_PAT_AS:
        out = rt_ast_node_new(RT_AST_MATCH_AS);
        rt_ast_set_field(out, "pattern", ev_pat_to_ast(p->u.asp.inner));
        rt_ast_set_field(out, "name", ev_ast_cstr(p->u.asp.name_node->u.name.id));
        ev_ast_set_loc(out, p->line, p->col, p->end_line, p->end_col);
        return out;

    case EV_PAT_SEQ: {
        out = rt_ast_node_new(RT_AST_MATCH_SEQUENCE);
        rt_list *ps = rt_list_new();
        for (int i = 0; i < p->u.seq.nitems; i++) {
            if (i == p->u.seq.star_idx) {
                rt_val ms = rt_ast_node_new(RT_AST_MATCH_STAR);
                if (p->u.seq.star_name) {
                    rt_ast_set_field(ms, "name", ev_ast_cstr(p->u.seq.star_name->u.name.id));
                }
                ev_ast_set_loc(ms, p->u.seq.items[i]->line, p->u.seq.items[i]->col,
                               p->u.seq.items[i]->end_line, p->u.seq.items[i]->end_col);
                rt_list_append(ps, ms);
            } else {
                rt_list_append(ps, ev_pat_to_ast(p->u.seq.items[i]));
            }
        }
        rt_ast_set_field(out, "patterns", rt_val_list(ps));
        ev_ast_set_loc(out, p->line, p->col, p->end_line, p->end_col);
        return out;
    }

    case EV_PAT_MAPPING: {
        out = rt_ast_node_new(RT_AST_MATCH_MAPPING);
        rt_list *ks = rt_list_new();
        rt_list *vs = rt_list_new();
        for (int i = 0; i < p->u.map.npairs; i++) {
            rt_list_append(ks, ev_pat_key_expr(p->u.map.keys[i]));
            rt_list_append(vs, ev_pat_to_ast(p->u.map.vals[i]));
        }
        rt_ast_set_field(out, "keys", rt_val_list(ks));
        rt_ast_set_field(out, "patterns", rt_val_list(vs));
        if (p->u.map.rest_name) {
            rt_ast_set_field(out, "rest", ev_ast_cstr(p->u.map.rest_name->u.name.id));
        }
        ev_ast_set_loc(out, p->line, p->col, p->end_line, p->end_col);
        return out;
    }

    case EV_PAT_CLASS: {
        out = rt_ast_node_new(RT_AST_MATCH_CLASS);
        rt_ast_set_field(out, "cls", ev_expr_to_ast(p->u.cls.cls_expr, RT_AST_LOAD));
        rt_list *pos = rt_list_new();
        for (int i = 0; i < p->u.cls.npos; i++) {
            rt_list_append(pos, ev_pat_to_ast(p->u.cls.pos[i]));
        }
        rt_list *ka = rt_list_new();
        rt_list *kp = rt_list_new();
        for (int i = 0; i < p->u.cls.nkw; i++) {
            rt_list_append(ka, ev_ast_cstr(p->u.cls.kw_names[i]));
            rt_list_append(kp, ev_pat_to_ast(p->u.cls.kw_pats[i]));
        }
        rt_ast_set_field(out, "patterns", rt_val_list(pos));
        rt_ast_set_field(out, "kwd_attrs", rt_val_list(ka));
        rt_ast_set_field(out, "kwd_patterns", rt_val_list(kp));
        ev_ast_set_loc(out, p->line, p->col, p->end_line, p->end_col);
        return out;
    }
    }
    out = rt_ast_node_new(RT_AST_MATCH_AS);
    ev_ast_set_loc(out, p->line, p->col, p->end_line, p->end_col);
    return out;
}

static rt_list *ev_suite_to_ast_list(EvNode *suite)
{
    rt_list *out = rt_list_new();
    if (!suite) return out;
    if (suite->kind == EV_N_SUITE) {
        for (int i = 0; i < suite->u.seq.len; i++) {
            rt_list_append(out, ev_stmt_to_ast(suite->u.seq.items[i]));
        }
    } else {
        rt_list_append(out, ev_stmt_to_ast(suite));
    }
    return out;
}

static rt_val ev_stmt_to_ast(EvNode *n)
{
    rt_val out;
    switch (n->kind) {
    case EV_N_EXPR_STMT:
        out = rt_ast_node_new(RT_AST_EXPR_STMT);
        rt_ast_set_field(out, "value", ev_expr_to_ast(n->u.op.a, RT_AST_LOAD));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_ASSIGN: {
        out = rt_ast_node_new(RT_AST_ASSIGN);
        rt_list *tgs = rt_list_new();
        for (int i = 0; i < n->u.assign.ntargets; i++) {
            rt_list_append(tgs, ev_expr_to_ast(n->u.assign.targets[i], RT_AST_STORE));
        }
        rt_ast_set_field(out, "targets", rt_val_list(tgs));
        rt_ast_set_field(out, "value", ev_expr_to_ast(n->u.assign.val, RT_AST_LOAD));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_AUGASSIGN:
        out = rt_ast_node_new(RT_AST_AUG_ASSIGN);
        rt_ast_set_field(out, "target", ev_expr_to_ast(n->u.aug.target, RT_AST_STORE));
        rt_ast_set_field(out, "op", ev_ast_op_node(n->u.aug.op));
        rt_ast_set_field(out, "value", ev_expr_to_ast(n->u.aug.val, RT_AST_LOAD));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_ANNASSIGN:
        out = rt_ast_node_new(RT_AST_ANN_ASSIGN);
        rt_ast_set_field(out, "target", ev_expr_to_ast(n->u.ann.target, RT_AST_STORE));
        rt_ast_set_field(out, "annotation", ev_expr_to_ast(n->u.ann.ann, RT_AST_LOAD));
        if (n->u.ann.val) rt_ast_set_field(out, "value", ev_expr_to_ast(n->u.ann.val, RT_AST_LOAD));
        rt_ast_set_field(out, "simple", rt_val_int(n->u.ann.simple));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_DEL: {
        out = rt_ast_node_new(RT_AST_DELETE);
        rt_list *tgs = rt_list_new();
        for (int i = 0; i < n->u.seq.len; i++) {
            rt_list_append(tgs, ev_expr_to_ast(n->u.seq.items[i], RT_AST_DEL));
        }
        rt_ast_set_field(out, "targets", rt_val_list(tgs));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_PASS:
        out = rt_ast_node_new(RT_AST_PASS);
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_BREAK:
        out = rt_ast_node_new(RT_AST_BREAK);
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_CONTINUE:
        out = rt_ast_node_new(RT_AST_CONTINUE);
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_RETURN:
        out = rt_ast_node_new(RT_AST_RETURN);
        if (n->u.op.a) rt_ast_set_field(out, "value", ev_expr_to_ast(n->u.op.a, RT_AST_LOAD));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_RAISE:
        out = rt_ast_node_new(RT_AST_RAISE);
        if (n->u.op.a) rt_ast_set_field(out, "exc", ev_expr_to_ast(n->u.op.a, RT_AST_LOAD));
        if (n->u.op.b) rt_ast_set_field(out, "cause", ev_expr_to_ast(n->u.op.b, RT_AST_LOAD));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_ASSERT:
        out = rt_ast_node_new(RT_AST_ASSERT);
        rt_ast_set_field(out, "test", ev_expr_to_ast(n->u.op.a, RT_AST_LOAD));
        if (n->u.op.b) rt_ast_set_field(out, "msg", ev_expr_to_ast(n->u.op.b, RT_AST_LOAD));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_IF:
        out = rt_ast_node_new(RT_AST_IF);
        rt_ast_set_field(out, "test", ev_expr_to_ast(n->u.ifstmt.test, RT_AST_LOAD));
        rt_ast_set_field(out, "body", rt_val_list(ev_suite_to_ast_list(n->u.ifstmt.body)));
        rt_ast_set_field(out, "orelse", rt_val_list(ev_suite_to_ast_list(n->u.ifstmt.orelse)));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_WHILE:
        out = rt_ast_node_new(RT_AST_WHILE);
        rt_ast_set_field(out, "test", ev_expr_to_ast(n->u.ifstmt.test, RT_AST_LOAD));
        rt_ast_set_field(out, "body", rt_val_list(ev_suite_to_ast_list(n->u.ifstmt.body)));
        rt_ast_set_field(out, "orelse", rt_val_list(ev_suite_to_ast_list(n->u.ifstmt.orelse)));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_FOR:
    case EV_N_ASYNC_FOR:
        out = rt_ast_node_new(n->kind == EV_N_ASYNC_FOR ? RT_AST_ASYNC_FOR : RT_AST_FOR);
        rt_ast_set_field(out, "target", ev_expr_to_ast(n->u.forstmt.target, RT_AST_STORE));
        rt_ast_set_field(out, "iter", ev_expr_to_ast(n->u.forstmt.iter, RT_AST_LOAD));
        rt_ast_set_field(out, "body", rt_val_list(ev_suite_to_ast_list(n->u.forstmt.body)));
        rt_ast_set_field(out, "orelse", rt_val_list(ev_suite_to_ast_list(n->u.forstmt.orelse)));
        ev_ast_node_loc(out, n);
        return out;

    case EV_N_TRY: {
        out = rt_ast_node_new(n->u.trystmt.is_star ? RT_AST_TRY_STAR : RT_AST_TRY);
        rt_ast_set_field(out, "body", rt_val_list(ev_suite_to_ast_list(n->u.trystmt.body)));
        rt_list *hs = rt_list_new();
        for (int i = 0; i < n->u.trystmt.nhandlers; i++) {
            const EvHandler *h = &n->u.trystmt.handlers[i];
            rt_val eh = rt_ast_node_new(RT_AST_EXCEPT_HANDLER);
            if (h->type) rt_ast_set_field(eh, "type", ev_expr_to_ast(h->type, RT_AST_LOAD));
            if (h->name) rt_ast_set_field(eh, "name", ev_ast_cstr(h->name));
            rt_ast_set_field(eh, "body", rt_val_list(ev_suite_to_ast_list(h->body)));
            ev_ast_set_loc(eh, h->line, h->col, h->end_line, h->end_col);
            rt_list_append(hs, eh);
        }
        rt_ast_set_field(out, "handlers", rt_val_list(hs));
        rt_ast_set_field(out, "orelse", rt_val_list(ev_suite_to_ast_list(n->u.trystmt.orelse)));
        rt_ast_set_field(out, "finalbody", rt_val_list(ev_suite_to_ast_list(n->u.trystmt.finalbody)));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_WITH:
    case EV_N_ASYNC_WITH: {
        out = rt_ast_node_new(n->kind == EV_N_ASYNC_WITH ? RT_AST_ASYNC_WITH : RT_AST_WITH);
        rt_list *items = rt_list_new();
        for (int i = 0; i < n->u.withstmt.nitems; i++) {
            rt_val wi = rt_ast_node_new(RT_AST_WITHITEM);
            rt_ast_set_field(wi, "context_expr", ev_expr_to_ast(n->u.withstmt.items[i].ctx, RT_AST_LOAD));
            if (n->u.withstmt.items[i].target) {
                rt_ast_set_field(wi, "optional_vars", ev_expr_to_ast(n->u.withstmt.items[i].target, RT_AST_STORE));
            }
            rt_list_append(items, wi);
        }
        rt_ast_set_field(out, "items", rt_val_list(items));
        rt_ast_set_field(out, "body", rt_val_list(ev_suite_to_ast_list(n->u.withstmt.body)));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_GLOBAL:
    case EV_N_NONLOCAL: {
        out = rt_ast_node_new(n->kind == EV_N_GLOBAL ? RT_AST_GLOBAL : RT_AST_NONLOCAL);
        rt_list *ns = rt_list_new();
        for (int i = 0; i < n->u.names.len; i++) {
            rt_list_append(ns, ev_ast_cstr(n->u.names.names[i]));
        }
        rt_ast_set_field(out, "names", rt_val_list(ns));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_FUNCDEF: {
        out = rt_ast_node_new(n->u.func.is_async ? RT_AST_ASYNC_FUNCTION_DEF : RT_AST_FUNCTION_DEF);
        rt_ast_set_field(out, "name", ev_ast_cstr(n->u.func.name));
        rt_ast_set_field(out, "args", ev_params_to_ast(&n->u.func.params));
        rt_ast_set_field(out, "body", rt_val_list(ev_suite_to_ast_list(n->u.func.body)));
        rt_list *decos = rt_list_new();
        for (int i = 0; i < n->u.func.ndecos; i++) {
            rt_list_append(decos, ev_expr_to_ast(n->u.func.decos[i], RT_AST_LOAD));
        }
        rt_ast_set_field(out, "decorator_list", rt_val_list(decos));
        if (n->u.func.returns) {
            rt_ast_set_field(out, "returns", ev_expr_to_ast(n->u.func.returns, RT_AST_LOAD));
        }
        rt_ast_set_field(out, "type_params", rt_val_list(ev_tparams_to_ast(n->u.func.type_params, n->u.func.ntype_params)));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_CLASSDEF: {
        out = rt_ast_node_new(RT_AST_CLASS_DEF);
        rt_ast_set_field(out, "name", ev_ast_cstr(n->u.cls.name));
        rt_list *bases = rt_list_new();
        rt_list *kws = rt_list_new();
        ev_call_args_to_ast(n->u.cls.args, n->u.cls.nargs, bases, kws);
        rt_ast_set_field(out, "bases", rt_val_list(bases));
        rt_ast_set_field(out, "keywords", rt_val_list(kws));
        rt_ast_set_field(out, "body", rt_val_list(ev_suite_to_ast_list(n->u.cls.body)));
        rt_list *decos = rt_list_new();
        for (int i = 0; i < n->u.cls.ndecos; i++) {
            rt_list_append(decos, ev_expr_to_ast(n->u.cls.decos[i], RT_AST_LOAD));
        }
        rt_ast_set_field(out, "decorator_list", rt_val_list(decos));
        rt_ast_set_field(out, "type_params", rt_val_list(ev_tparams_to_ast(n->u.cls.type_params, n->u.cls.ntype_params)));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_IMPORT: {
        out = rt_ast_node_new(RT_AST_IMPORT);
        rt_list *ns = rt_list_new();
        for (int i = 0; i < n->u.imp.naliases; i++) {
            const EvAlias *al = &n->u.imp.aliases[i];
            rt_val a = rt_ast_node_new(RT_AST_ALIAS);
            rt_ast_set_field(a, "name", ev_ast_cstr(al->name));
            if (al->asname) rt_ast_set_field(a, "asname", ev_ast_cstr(al->asname));
            ev_ast_set_loc(a, al->line, al->col, al->end_line, al->end_col);
            rt_list_append(ns, a);
        }
        rt_ast_set_field(out, "names", rt_val_list(ns));
        rt_ast_set_field(out, "is_lazy", rt_val_int(n->u.imp.is_lazy));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_IMPORT_FROM: {
        out = rt_ast_node_new(RT_AST_IMPORT_FROM);
        if (n->u.imp.module) rt_ast_set_field(out, "module", ev_ast_cstr(n->u.imp.module));
        rt_list *ns = rt_list_new();
        if (n->u.imp.is_star) {
            rt_val a = rt_ast_node_new(RT_AST_ALIAS);
            rt_ast_set_field(a, "name", ev_ast_cstr("*"));
            ev_ast_node_loc(a, n);
            rt_list_append(ns, a);
        } else {
            for (int i = 0; i < n->u.imp.naliases; i++) {
                const EvAlias *al = &n->u.imp.aliases[i];
                rt_val a = rt_ast_node_new(RT_AST_ALIAS);
                rt_ast_set_field(a, "name", ev_ast_cstr(al->name));
                if (al->asname) rt_ast_set_field(a, "asname", ev_ast_cstr(al->asname));
                ev_ast_set_loc(a, al->line, al->col, al->end_line, al->end_col);
                rt_list_append(ns, a);
            }
        }
        rt_ast_set_field(out, "names", rt_val_list(ns));
        rt_ast_set_field(out, "level", rt_val_int(n->u.imp.level));
        rt_ast_set_field(out, "is_lazy", rt_val_int(n->u.imp.is_lazy));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_MATCH: {
        out = rt_ast_node_new(RT_AST_MATCH);
        rt_ast_set_field(out, "subject", ev_expr_to_ast(n->u.matchstmt.subject, RT_AST_LOAD));
        rt_list *cases = rt_list_new();
        for (int i = 0; i < n->u.matchstmt.ncases; i++) {
            const EvMatchCase *mc = &n->u.matchstmt.cases[i];
            rt_val c = rt_ast_node_new(RT_AST_MATCH_CASE);
            rt_ast_set_field(c, "pattern", ev_pat_to_ast(mc->pat));
            if (mc->guard) rt_ast_set_field(c, "guard", ev_expr_to_ast(mc->guard, RT_AST_LOAD));
            rt_ast_set_field(c, "body", rt_val_list(ev_suite_to_ast_list(mc->body)));
            rt_list_append(cases, c);
        }
        rt_ast_set_field(out, "cases", rt_val_list(cases));
        ev_ast_node_loc(out, n);
        return out;
    }

    case EV_N_TYPE_ALIAS:
        out = rt_ast_node_new(RT_AST_TYPE_ALIAS);
        rt_ast_set_field(out, "name", ev_expr_to_ast(n->u.typealias.name_node, RT_AST_STORE));
        rt_ast_set_field(out, "type_params", rt_val_list(ev_tparams_to_ast(n->u.typealias.type_params, n->u.typealias.ntype_params)));
        rt_ast_set_field(out, "value", ev_expr_to_ast(n->u.typealias.val, RT_AST_LOAD));
        ev_ast_node_loc(out, n);
        return out;

    default:
        out = rt_ast_node_new(RT_AST_PASS);
        ev_ast_node_loc(out, n);
        return out;
    }
}

static rt_val ev_root_to_ast(EvNode *root, int mode)
{
    rt_ast_init_types();
    if (mode == EV_MODE_EVAL) {
        rt_val m = rt_ast_node_new(RT_AST_EXPRESSION);
        rt_ast_set_field(m, "body", ev_expr_to_ast(root, RT_AST_LOAD));
        return m;
    }
    if (mode == EV_MODE_SINGLE) {
        rt_val m = rt_ast_node_new(RT_AST_INTERACTIVE);
        rt_ast_set_field(m, "body", rt_val_list(ev_suite_to_ast_list(root)));
        return m;
    }
    rt_val m = rt_ast_node_new(RT_AST_MODULE);
    rt_ast_set_field(m, "body", rt_val_list(ev_suite_to_ast_list(root)));
    rt_ast_set_field(m, "type_ignores", rt_val_list(rt_list_new()));
    return m;
}

/* =========================================================================
 * AST -> EvNode conversion for compile(ast_node, filename, mode)
 * ========================================================================= */

static int ev_ast_get_line(rt_val node)
{
    rt_val v = rt_val_getattr_default(node, rt_name_c("lineno"), rt_val_int(1));
    return (rt_val_is_int(v) && rt_val_i48(v) > 0) ? (int)rt_val_i48(v) : 1;
}

static const char *ev_ast_get_cstr_req(rt_val node, const char *attr)
{
    rt_val v = rt_val_getattr(node, rt_name_c(attr));
    if (!rt_val_is_str(v)) rt_fail_fmt("TypeError", "expected str for AST field '%s'", attr);
    return ev_strndup(rt_val_str_ptr(v)->p, (size_t)rt_val_str_ptr(v)->len);
}

static const char *ev_ast_get_cstr_opt(rt_val node, const char *attr)
{
    rt_val v = rt_val_getattr_default(node, rt_name_c(attr), rt_val_none());
    if (rt_val_is_none(v)) return NULL;
    if (!rt_val_is_str(v)) rt_fail_fmt("TypeError", "expected str or None for AST field '%s'", attr);
    return ev_strndup(rt_val_str_ptr(v)->p, (size_t)rt_val_str_ptr(v)->len);
}

static EvOp ev_ast_to_op(rt_val op)
{
    if (!rt_val_is_obj(op)) rt_fail("TypeError", "expected AST operator node");
    rt_class *c = rt_val_obj_ptr(op)->cls;
    if (c == rt_ast_class(RT_AST_ADD)) return EV_OP_ADD;
    if (c == rt_ast_class(RT_AST_SUB)) return EV_OP_SUB;
    if (c == rt_ast_class(RT_AST_MULT)) return EV_OP_MUL;
    if (c == rt_ast_class(RT_AST_DIV)) return EV_OP_DIV;
    if (c == rt_ast_class(RT_AST_FLOOR_DIV)) return EV_OP_FLOORDIV;
    if (c == rt_ast_class(RT_AST_MOD_OP)) return EV_OP_MOD;
    if (c == rt_ast_class(RT_AST_POW)) return EV_OP_POW;
    if (c == rt_ast_class(RT_AST_LSHIFT)) return EV_OP_LSHIFT;
    if (c == rt_ast_class(RT_AST_RSHIFT)) return EV_OP_RSHIFT;
    if (c == rt_ast_class(RT_AST_BIT_AND)) return EV_OP_BITAND;
    if (c == rt_ast_class(RT_AST_BIT_OR)) return EV_OP_BITOR;
    if (c == rt_ast_class(RT_AST_BIT_XOR)) return EV_OP_BITXOR;
    if (c == rt_ast_class(RT_AST_MAT_MULT)) return EV_OP_MATMUL;
    if (c == rt_ast_class(RT_AST_UADD)) return EV_OP_UPLUS;
    if (c == rt_ast_class(RT_AST_USUB)) return EV_OP_UMINUS;
    if (c == rt_ast_class(RT_AST_INVERT)) return EV_OP_INVERT;
    if (c == rt_ast_class(RT_AST_NOT)) return EV_OP_NOT;
    if (c == rt_ast_class(RT_AST_AND)) return EV_OP_AND;
    if (c == rt_ast_class(RT_AST_OR)) return EV_OP_OR;
    if (c == rt_ast_class(RT_AST_EQ)) return EV_OP_EQ;
    if (c == rt_ast_class(RT_AST_NOT_EQ)) return EV_OP_NE;
    if (c == rt_ast_class(RT_AST_LT)) return EV_OP_LT;
    if (c == rt_ast_class(RT_AST_LT_E)) return EV_OP_LE;
    if (c == rt_ast_class(RT_AST_GT)) return EV_OP_GT;
    if (c == rt_ast_class(RT_AST_GT_E)) return EV_OP_GE;
    if (c == rt_ast_class(RT_AST_IN)) return EV_OP_IN;
    if (c == rt_ast_class(RT_AST_NOT_IN)) return EV_OP_NOTIN;
    if (c == rt_ast_class(RT_AST_IS)) return EV_OP_IS;
    if (c == rt_ast_class(RT_AST_IS_NOT)) return EV_OP_ISNOT;
    rt_fail_fmt("TypeError", "unexpected AST operator node '%s'", c->name);
}

static EvNode *ev_ast_to_expr(rt_val v);
static EvNode *ev_ast_to_stmt(rt_val v);

static EvNode *ev_ast_list_to_suite(rt_val lst, int line)
{
    EvNode *su = ev_node(EV_N_SUITE, line);
    if (!rt_val_is_list(lst) || rt_val_list_ptr(lst)->len == 0) return su;
    int len = (int)rt_val_list_ptr(lst)->len;
    EvNode **items = (EvNode **)rt_alloc((size_t)len * sizeof(EvNode *));
    for (int i = 0; i < len; i++) {
        items[i] = ev_ast_to_stmt(rt_list_item(rt_val_list_ptr(lst), i));
    }
    su->u.seq.items = items;
    su->u.seq.len = len;
    return su;
}

static EvParams ev_ast_to_params(rt_val av)
{
    EvParams ps;
    memset(&ps, 0, sizeof ps);
    ps.varargs_idx = -1;
    ps.varkw_idx = -1;

    rt_val posonly = rt_val_getattr_default(av, rt_name_c("posonlyargs"), rt_val_none());
    rt_val args = rt_val_getattr_default(av, rt_name_c("args"), rt_val_none());
    rt_val vararg = rt_val_getattr_default(av, rt_name_c("vararg"), rt_val_none());
    rt_val kwonly = rt_val_getattr_default(av, rt_name_c("kwonlyargs"), rt_val_none());
    rt_val kw_defs = rt_val_getattr_default(av, rt_name_c("kw_defaults"), rt_val_none());
    rt_val kwarg = rt_val_getattr_default(av, rt_name_c("kwarg"), rt_val_none());
    rt_val defs = rt_val_getattr_default(av, rt_name_c("defaults"), rt_val_none());

    int npo = (rt_val_is_list(posonly)) ? (int)rt_val_list_ptr(posonly)->len : 0;
    int na = (rt_val_is_list(args)) ? (int)rt_val_list_ptr(args)->len : 0;
    int nko = (rt_val_is_list(kwonly)) ? (int)rt_val_list_ptr(kwonly)->len : 0;
    int ndef = (rt_val_is_list(defs)) ? (int)rt_val_list_ptr(defs)->len : 0;
    int nkdef = (rt_val_is_list(kw_defs)) ? (int)rt_val_list_ptr(kw_defs)->len : 0;
    int has_va = (!rt_val_is_none(vararg));
    int has_ka = (!rt_val_is_none(kwarg));

    int total = npo + na + has_va + nko + has_ka;
    if (total == 0) return ps;
    ps.items = (EvParam *)rt_alloc((size_t)total * sizeof(EvParam));
    memset(ps.items, 0, (size_t)total * sizeof(EvParam));

    int npos = npo + na;
    int def_start = npos - ndef;
    ps.nposonly = npo;
    ps.npos = npos;
    ps.nkwonly = nko;

    for (int i = 0; i < npo; i++) {
        rt_val a = rt_list_item(rt_val_list_ptr(posonly), i);
        ps.items[ps.len].name = ev_ast_get_cstr_req(a, "arg");
        ps.items[ps.len].kind = 0;
        if (i >= def_start && (i - def_start) < ndef) {
            ps.items[ps.len].dflt = ev_ast_to_expr(rt_list_item(rt_val_list_ptr(defs), i - def_start));
        }
        ps.len++;
    }
    for (int i = 0; i < na; i++) {
        rt_val a = rt_list_item(rt_val_list_ptr(args), i);
        int pi = npo + i;
        ps.items[ps.len].name = ev_ast_get_cstr_req(a, "arg");
        ps.items[ps.len].kind = 1;
        if (pi >= def_start && (pi - def_start) < ndef) {
            ps.items[ps.len].dflt = ev_ast_to_expr(rt_list_item(rt_val_list_ptr(defs), pi - def_start));
        }
        ps.len++;
    }
    if (has_va) {
        ps.varargs_idx = ps.len;
        ps.items[ps.len].name = ev_ast_get_cstr_req(vararg, "arg");
        ps.items[ps.len].kind = 2;
        ps.len++;
    }
    for (int i = 0; i < nko; i++) {
        rt_val a = rt_list_item(rt_val_list_ptr(kwonly), i);
        ps.items[ps.len].name = ev_ast_get_cstr_req(a, "arg");
        ps.items[ps.len].kind = 3;
        if (i < nkdef) {
            rt_val kd = rt_list_item(rt_val_list_ptr(kw_defs), i);
            if (!rt_val_is_none(kd)) ps.items[ps.len].dflt = ev_ast_to_expr(kd);
        }
        ps.len++;
    }
    if (has_ka) {
        ps.varkw_idx = ps.len;
        ps.items[ps.len].name = ev_ast_get_cstr_req(kwarg, "arg");
        ps.items[ps.len].kind = 4;
        ps.len++;
    }
    return ps;
}

static EvCallArg *ev_ast_to_call_args(rt_val args_v, rt_val kws_v, int *out_n)
{
    int na = (rt_val_is_list(args_v)) ? (int)rt_val_list_ptr(args_v)->len : 0;
    int nk = (rt_val_is_list(kws_v)) ? (int)rt_val_list_ptr(kws_v)->len : 0;
    int total = na + nk;
    *out_n = total;
    if (total == 0) return NULL;
    EvCallArg *out = (EvCallArg *)rt_alloc((size_t)total * sizeof(EvCallArg));
    memset(out, 0, (size_t)total * sizeof(EvCallArg));
    int idx = 0;
    for (int i = 0; i < na; i++) {
        rt_val it = rt_list_item(rt_val_list_ptr(args_v), i);
        if (rt_val_is_obj(it) && rt_val_obj_ptr(it)->cls == rt_ast_class(RT_AST_STARRED)) {
            out[idx].is_star = 1;
            out[idx].val = ev_ast_to_expr(rt_val_getattr(it, rt_name_c("value")));
        } else {
            out[idx].val = ev_ast_to_expr(it);
        }
        idx++;
    }
    for (int i = 0; i < nk; i++) {
        rt_val kw = rt_list_item(rt_val_list_ptr(kws_v), i);
        const char *kname = ev_ast_get_cstr_opt(kw, "arg");
        if (kname) {
            out[idx].kw = kname;
        } else {
            out[idx].is_dblstar = 1;
        }
        out[idx].val = ev_ast_to_expr(rt_val_getattr(kw, rt_name_c("value")));
        idx++;
    }
    return out;
}

static EvCompClause *ev_ast_to_comp_clauses(rt_val gens_v, int *out_n, int *out_async)
{
    int ng = (rt_val_is_list(gens_v)) ? (int)rt_val_list_ptr(gens_v)->len : 0;
    *out_n = ng;
    int any_async = 0;
    if (ng == 0) { *out_async = 0; return NULL; }
    EvCompClause *cs = (EvCompClause *)rt_alloc((size_t)ng * sizeof(EvCompClause));
    memset(cs, 0, (size_t)ng * sizeof(EvCompClause));
    for (int i = 0; i < ng; i++) {
        rt_val g = rt_list_item(rt_val_list_ptr(gens_v), i);
        cs[i].target = ev_ast_to_expr(rt_val_getattr(g, rt_name_c("target")));
        cs[i].iter = ev_ast_to_expr(rt_val_getattr(g, rt_name_c("iter")));
        rt_val ifs_v = rt_val_getattr_default(g, rt_name_c("ifs"), rt_val_none());
        if (rt_val_is_list(ifs_v) && rt_val_list_ptr(ifs_v)->len > 0) {
            int ni = (int)rt_val_list_ptr(ifs_v)->len;
            cs[i].ifs = (EvNode **)rt_alloc((size_t)ni * sizeof(EvNode *));
            cs[i].nifs = ni;
            for (int j = 0; j < ni; j++) cs[i].ifs[j] = ev_ast_to_expr(rt_list_item(rt_val_list_ptr(ifs_v), j));
        }
        rt_val ia = rt_val_getattr_default(g, rt_name_c("is_async"), rt_val_int(0));
        cs[i].is_async = (rt_val_is_int(ia) && rt_val_i48(ia) != 0) ? 1 : 0;
        if (cs[i].is_async) any_async = 1;
    }
    *out_async = any_async;
    return cs;
}

static EvNode *ev_ast_to_expr(rt_val v)
{
    if (!rt_ast_is_node(v)) rt_fail("TypeError", "expected AST expression node");
    rt_class *c = rt_val_obj_ptr(v)->cls;
    int line = ev_ast_get_line(v);

    if (c == rt_ast_class(RT_AST_CONSTANT)) {
        EvNode *n = ev_node(EV_N_CONST, line);
        n->u.constant = rt_val_getattr(v, rt_name_c("value"));
        return n;
    }
    if (c == rt_ast_class(RT_AST_NAME)) {
        return ev_name_node(ev_ast_get_cstr_req(v, "id"), line);
    }
    if (c == rt_ast_class(RT_AST_LIST) || c == rt_ast_class(RT_AST_TUPLE) || c == rt_ast_class(RT_AST_SET)) {
        EvNodeKind k = (c == rt_ast_class(RT_AST_LIST)) ? EV_N_LIST :
                       (c == rt_ast_class(RT_AST_TUPLE)) ? EV_N_TUPLE : EV_N_SET;
        EvNode *n = ev_node(k, line);
        rt_val elts = rt_val_getattr(v, rt_name_c("elts"));
        if (rt_val_is_list(elts) && rt_val_list_ptr(elts)->len > 0) {
            int len = (int)rt_val_list_ptr(elts)->len;
            n->u.seq.items = (EvNode **)rt_alloc((size_t)len * sizeof(EvNode *));
            n->u.seq.len = len;
            for (int i = 0; i < len; i++) n->u.seq.items[i] = ev_ast_to_expr(rt_list_item(rt_val_list_ptr(elts), i));
        }
        return n;
    }
    if (c == rt_ast_class(RT_AST_DICT)) {
        EvNode *n = ev_node(EV_N_DICT, line);
        rt_val ks = rt_val_getattr(v, rt_name_c("keys"));
        rt_val vs = rt_val_getattr(v, rt_name_c("values"));
        if (rt_val_is_list(ks) && rt_val_is_list(vs)) {
            int len = (int)rt_val_list_ptr(ks)->len;
            if (len > 0) {
                n->u.dict.entries = (EvDictEntry *)rt_alloc((size_t)len * sizeof(EvDictEntry));
                n->u.dict.len = len;
                for (int i = 0; i < len; i++) {
                    rt_val kv = rt_list_item(rt_val_list_ptr(ks), i);
                    n->u.dict.entries[i].key = (rt_val_is_none(kv)) ? NULL : ev_ast_to_expr(kv);
                    n->u.dict.entries[i].val = ev_ast_to_expr(rt_list_item(rt_val_list_ptr(vs), i));
                }
            }
        }
        return n;
    }
    if (c == rt_ast_class(RT_AST_UNARY_OP)) {
        EvNode *n = ev_node(EV_N_UNARY, line);
        n->u.op.op = ev_ast_to_op(rt_val_getattr(v, rt_name_c("op")));
        n->u.op.a = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("operand")));
        return n;
    }
    if (c == rt_ast_class(RT_AST_BIN_OP)) {
        EvNode *n = ev_node(EV_N_BINOP, line);
        n->u.op.op = ev_ast_to_op(rt_val_getattr(v, rt_name_c("op")));
        n->u.op.a = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("left")));
        n->u.op.b = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("right")));
        return n;
    }
    if (c == rt_ast_class(RT_AST_BOOL_OP)) {
        EvOp op = ev_ast_to_op(rt_val_getattr(v, rt_name_c("op")));
        rt_val vals = rt_val_getattr(v, rt_name_c("values"));
        if (!rt_val_is_list(vals) || rt_val_list_ptr(vals)->len < 2) rt_fail("ValueError", "BoolOp requires at least 2 values");
        EvNode *acc = ev_ast_to_expr(rt_list_item(rt_val_list_ptr(vals), 0));
        for (int64_t i = 1; i < rt_val_list_ptr(vals)->len; i++) {
            EvNode *n = ev_node(EV_N_BOOLOP, line);
            n->u.op.op = op;
            n->u.op.a = acc;
            n->u.op.b = ev_ast_to_expr(rt_list_item(rt_val_list_ptr(vals), i));
            acc = n;
        }
        return acc;
    }
    if (c == rt_ast_class(RT_AST_COMPARE)) {
        EvNode *n = ev_node(EV_N_COMPARE, line);
        n->u.cmp.left = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("left")));
        rt_val ops = rt_val_getattr(v, rt_name_c("ops"));
        rt_val comps = rt_val_getattr(v, rt_name_c("comparators"));
        int len = (rt_val_is_list(ops)) ? (int)rt_val_list_ptr(ops)->len : 0;
        n->u.cmp.ops = (EvOp *)rt_alloc_atomic((size_t)(len > 0 ? len : 1) * sizeof(EvOp));
        n->u.cmp.comparators = (EvNode **)rt_alloc((size_t)(len > 0 ? len : 1) * sizeof(EvNode *));
        n->u.cmp.len = len;
        for (int i = 0; i < len; i++) {
            n->u.cmp.ops[i] = ev_ast_to_op(rt_list_item(rt_val_list_ptr(ops), i));
            n->u.cmp.comparators[i] = ev_ast_to_expr(rt_list_item(rt_val_list_ptr(comps), i));
        }
        return n;
    }
    if (c == rt_ast_class(RT_AST_IF_EXP)) {
        EvNode *n = ev_node(EV_N_IFEXP, line);
        n->u.ifexp.cond = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("test")));
        n->u.ifexp.body = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("body")));
        n->u.ifexp.orelse = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("orelse")));
        return n;
    }
    if (c == rt_ast_class(RT_AST_NAMED_EXPR)) {
        EvNode *n = ev_node(EV_N_WALRUS, line);
        n->u.walrus.target = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("target")));
        n->u.walrus.val = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("value")));
        return n;
    }
    if (c == rt_ast_class(RT_AST_ATTRIBUTE)) {
        EvNode *n = ev_node(EV_N_ATTR, line);
        n->u.attr.obj = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("value")));
        n->u.attr.attr = ev_ast_get_cstr_req(v, "attr");
        return n;
    }
    if (c == rt_ast_class(RT_AST_SUBSCRIPT)) {
        EvNode *n = ev_node(EV_N_SUBSCRIPT, line);
        n->u.sub.obj = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("value")));
        n->u.sub.idx = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("slice")));
        return n;
    }
    if (c == rt_ast_class(RT_AST_SLICE)) {
        EvNode *n = ev_node(EV_N_SLICE, line);
        rt_val lo = rt_val_getattr_default(v, rt_name_c("lower"), rt_val_none());
        rt_val hi = rt_val_getattr_default(v, rt_name_c("upper"), rt_val_none());
        rt_val st = rt_val_getattr_default(v, rt_name_c("step"), rt_val_none());
        if (!rt_val_is_none(lo)) n->u.slice.lower = ev_ast_to_expr(lo);
        if (!rt_val_is_none(hi)) n->u.slice.upper = ev_ast_to_expr(hi);
        if (!rt_val_is_none(st)) n->u.slice.step = ev_ast_to_expr(st);
        return n;
    }
    if (c == rt_ast_class(RT_AST_CALL)) {
        EvNode *n = ev_node(EV_N_CALL, line);
        n->u.call.callee = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("func")));
        n->u.call.args = ev_ast_to_call_args(
            rt_val_getattr_default(v, rt_name_c("args"), rt_val_none()),
            rt_val_getattr_default(v, rt_name_c("keywords"), rt_val_none()),
            &n->u.call.nargs);
        return n;
    }
    if (c == rt_ast_class(RT_AST_STARRED)) {
        EvNode *n = ev_node(EV_N_STARRED, line);
        n->u.op.a = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("value")));
        return n;
    }
    if (c == rt_ast_class(RT_AST_LAMBDA)) {
        EvNode *n = ev_node(EV_N_LAMBDA, line);
        n->u.func.name = "<lambda>";
        n->u.func.params = ev_ast_to_params(rt_val_getattr(v, rt_name_c("args")));
        n->u.func.body = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("body")));
        n->u.func.is_lambda = 1;
        return n;
    }
    if (c == rt_ast_class(RT_AST_LIST_COMP) || c == rt_ast_class(RT_AST_SET_COMP) || c == rt_ast_class(RT_AST_GENERATOR_EXP)) {
        EvNodeKind k = (c == rt_ast_class(RT_AST_LIST_COMP)) ? EV_N_LISTCOMP :
                       (c == rt_ast_class(RT_AST_SET_COMP)) ? EV_N_SETCOMP : EV_N_GENEXP;
        EvNode *n = ev_node(k, line);
        n->u.comp.elt = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("elt")));
        n->u.comp.clauses = ev_ast_to_comp_clauses(rt_val_getattr(v, rt_name_c("generators")), &n->u.comp.nclauses, &n->u.comp.is_async);
        return n;
    }
    if (c == rt_ast_class(RT_AST_DICT_COMP)) {
        EvNode *n = ev_node(EV_N_DICTCOMP, line);
        n->u.comp.elt = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("key")));
        n->u.comp.val = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("value")));
        n->u.comp.clauses = ev_ast_to_comp_clauses(rt_val_getattr(v, rt_name_c("generators")), &n->u.comp.nclauses, &n->u.comp.is_async);
        return n;
    }
    if (c == rt_ast_class(RT_AST_YIELD)) {
        EvNode *n = ev_node(EV_N_YIELD, line);
        rt_val yv = rt_val_getattr_default(v, rt_name_c("value"), rt_val_none());
        if (!rt_val_is_none(yv)) n->u.op.a = ev_ast_to_expr(yv);
        return n;
    }
    if (c == rt_ast_class(RT_AST_YIELD_FROM)) {
        EvNode *n = ev_node(EV_N_YIELD_FROM, line);
        n->u.op.a = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("value")));
        return n;
    }
    if (c == rt_ast_class(RT_AST_AWAIT)) {
        EvNode *n = ev_node(EV_N_AWAIT, line);
        n->u.op.a = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("value")));
        return n;
    }
    if (c == rt_ast_class(RT_AST_JOINED_STR)) {
        EvNode *n = ev_node(EV_N_JOINED_STR, line);
        rt_val vs = rt_val_getattr(v, rt_name_c("values"));
        if (rt_val_is_list(vs) && rt_val_list_ptr(vs)->len > 0) {
            int len = (int)rt_val_list_ptr(vs)->len;
            EvFStrPart *ps = (EvFStrPart *)rt_alloc((size_t)len * sizeof(EvFStrPart));
            memset(ps, 0, (size_t)len * sizeof(EvFStrPart));
            for (int i = 0; i < len; i++) {
                rt_val it = rt_list_item(rt_val_list_ptr(vs), i);
                if (rt_val_is_obj(it) && rt_val_obj_ptr(it)->cls == rt_ast_class(RT_AST_CONSTANT)) {
                    rt_val cv = rt_val_getattr(it, rt_name_c("value"));
                    ps[i].is_expr = 0;
                    ps[i].lit = (rt_val_is_str(cv)) ? *rt_val_str_ptr(cv) : RT_STR("");
                } else if (rt_val_is_obj(it) && rt_val_obj_ptr(it)->cls == rt_ast_class(RT_AST_FORMATTED_VALUE)) {
                    ps[i].is_expr = 1;
                    ps[i].expr = ev_ast_to_expr(rt_val_getattr(it, rt_name_c("value")));
                    rt_val cv = rt_val_getattr_default(it, rt_name_c("conversion"), rt_val_int(-1));
                    ps[i].conv = (rt_val_is_int(cv) && rt_val_i48(cv) > 0) ? (int)rt_val_i48(cv) : 0;
                    rt_val sp = rt_val_getattr_default(it, rt_name_c("format_spec"), rt_val_none());
                    if (!rt_val_is_none(sp)) ps[i].spec = ev_ast_to_expr(sp);
                } else {
                    ps[i].is_expr = 1;
                    ps[i].expr = ev_ast_to_expr(it);
                }
            }
            n->u.fstr.parts = ps;
            n->u.fstr.len = len;
        }
        return n;
    }
    rt_fail_fmt("TypeError", "unsupported AST expression node '%s' in compile()", c->name);
}

static EvNode *ev_ast_to_stmt(rt_val v)
{
    if (!rt_ast_is_node(v)) rt_fail("TypeError", "expected AST statement node");
    rt_class *c = rt_val_obj_ptr(v)->cls;
    int line = ev_ast_get_line(v);

    if (c == rt_ast_class(RT_AST_EXPR_STMT)) {
        EvNode *n = ev_node(EV_N_EXPR_STMT, line);
        n->u.op.a = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("value")));
        return n;
    }
    if (c == rt_ast_class(RT_AST_PASS)) return ev_node(EV_N_PASS, line);
    if (c == rt_ast_class(RT_AST_BREAK)) return ev_node(EV_N_BREAK, line);
    if (c == rt_ast_class(RT_AST_CONTINUE)) return ev_node(EV_N_CONTINUE, line);
    if (c == rt_ast_class(RT_AST_RETURN)) {
        EvNode *n = ev_node(EV_N_RETURN, line);
        rt_val rv = rt_val_getattr_default(v, rt_name_c("value"), rt_val_none());
        if (!rt_val_is_none(rv)) n->u.op.a = ev_ast_to_expr(rv);
        return n;
    }
    if (c == rt_ast_class(RT_AST_RAISE)) {
        EvNode *n = ev_node(EV_N_RAISE, line);
        rt_val ev = rt_val_getattr_default(v, rt_name_c("exc"), rt_val_none());
        rt_val cv = rt_val_getattr_default(v, rt_name_c("cause"), rt_val_none());
        if (!rt_val_is_none(ev)) n->u.op.a = ev_ast_to_expr(ev);
        if (!rt_val_is_none(cv)) n->u.op.b = ev_ast_to_expr(cv);
        return n;
    }
    if (c == rt_ast_class(RT_AST_ASSERT)) {
        EvNode *n = ev_node(EV_N_ASSERT, line);
        n->u.op.a = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("test")));
        rt_val mv = rt_val_getattr_default(v, rt_name_c("msg"), rt_val_none());
        if (!rt_val_is_none(mv)) n->u.op.b = ev_ast_to_expr(mv);
        return n;
    }
    if (c == rt_ast_class(RT_AST_ASSIGN)) {
        EvNode *n = ev_node(EV_N_ASSIGN, line);
        rt_val tgs = rt_val_getattr(v, rt_name_c("targets"));
        int nt = (rt_val_is_list(tgs)) ? (int)rt_val_list_ptr(tgs)->len : 0;
        n->u.assign.targets = (EvNode **)rt_alloc((size_t)(nt > 0 ? nt : 1) * sizeof(EvNode *));
        n->u.assign.ntargets = nt;
        for (int i = 0; i < nt; i++) n->u.assign.targets[i] = ev_ast_to_expr(rt_list_item(rt_val_list_ptr(tgs), i));
        n->u.assign.val = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("value")));
        return n;
    }
    if (c == rt_ast_class(RT_AST_AUG_ASSIGN)) {
        EvNode *n = ev_node(EV_N_AUGASSIGN, line);
        n->u.aug.target = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("target")));
        n->u.aug.op = ev_ast_to_op(rt_val_getattr(v, rt_name_c("op")));
        n->u.aug.val = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("value")));
        return n;
    }
    if (c == rt_ast_class(RT_AST_ANN_ASSIGN)) {
        EvNode *n = ev_node(EV_N_ANNASSIGN, line);
        n->u.ann.target = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("target")));
        n->u.ann.ann = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("annotation")));
        rt_val val = rt_val_getattr_default(v, rt_name_c("value"), rt_val_none());
        if (!rt_val_is_none(val)) n->u.ann.val = ev_ast_to_expr(val);
        return n;
    }
    if (c == rt_ast_class(RT_AST_DELETE)) {
        EvNode *n = ev_node(EV_N_DEL, line);
        rt_val tgs = rt_val_getattr(v, rt_name_c("targets"));
        int nt = (rt_val_is_list(tgs)) ? (int)rt_val_list_ptr(tgs)->len : 0;
        n->u.seq.items = (EvNode **)rt_alloc((size_t)(nt > 0 ? nt : 1) * sizeof(EvNode *));
        n->u.seq.len = nt;
        for (int i = 0; i < nt; i++) n->u.seq.items[i] = ev_ast_to_expr(rt_list_item(rt_val_list_ptr(tgs), i));
        return n;
    }
    if (c == rt_ast_class(RT_AST_IF) || c == rt_ast_class(RT_AST_WHILE)) {
        EvNode *n = ev_node(c == rt_ast_class(RT_AST_IF) ? EV_N_IF : EV_N_WHILE, line);
        n->u.ifstmt.test = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("test")));
        n->u.ifstmt.body = ev_ast_list_to_suite(rt_val_getattr(v, rt_name_c("body")), line);
        rt_val oe = rt_val_getattr_default(v, rt_name_c("orelse"), rt_val_none());
        if (rt_val_is_list(oe) && rt_val_list_ptr(oe)->len > 0) n->u.ifstmt.orelse = ev_ast_list_to_suite(oe, line);
        return n;
    }
    if (c == rt_ast_class(RT_AST_FOR) || c == rt_ast_class(RT_AST_ASYNC_FOR)) {
        EvNode *n = ev_node(c == rt_ast_class(RT_AST_ASYNC_FOR) ? EV_N_ASYNC_FOR : EV_N_FOR, line);
        n->u.forstmt.target = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("target")));
        n->u.forstmt.iter = ev_ast_to_expr(rt_val_getattr(v, rt_name_c("iter")));
        n->u.forstmt.body = ev_ast_list_to_suite(rt_val_getattr(v, rt_name_c("body")), line);
        rt_val oe = rt_val_getattr_default(v, rt_name_c("orelse"), rt_val_none());
        if (rt_val_is_list(oe) && rt_val_list_ptr(oe)->len > 0) n->u.forstmt.orelse = ev_ast_list_to_suite(oe, line);
        return n;
    }
    if (c == rt_ast_class(RT_AST_TRY)) {
        EvNode *n = ev_node(EV_N_TRY, line);
        n->u.trystmt.body = ev_ast_list_to_suite(rt_val_getattr(v, rt_name_c("body")), line);
        rt_val hs = rt_val_getattr_default(v, rt_name_c("handlers"), rt_val_none());
        if (rt_val_is_list(hs) && rt_val_list_ptr(hs)->len > 0) {
            int nh = (int)rt_val_list_ptr(hs)->len;
            n->u.trystmt.handlers = (EvHandler *)rt_alloc((size_t)nh * sizeof(EvHandler));
            memset(n->u.trystmt.handlers, 0, (size_t)nh * sizeof(EvHandler));
            n->u.trystmt.nhandlers = nh;
            for (int i = 0; i < nh; i++) {
                rt_val h = rt_list_item(rt_val_list_ptr(hs), i);
                rt_val ht = rt_val_getattr_default(h, rt_name_c("type"), rt_val_none());
                if (!rt_val_is_none(ht)) n->u.trystmt.handlers[i].type = ev_ast_to_expr(ht);
                const char *hn = ev_ast_get_cstr_opt(h, "name");
                n->u.trystmt.handlers[i].name = hn;
                if (hn) n->u.trystmt.handlers[i].name_node = ev_name_node(hn, ev_ast_get_line(h));
                n->u.trystmt.handlers[i].body = ev_ast_list_to_suite(rt_val_getattr(h, rt_name_c("body")), line);
            }
        }
        rt_val oe = rt_val_getattr_default(v, rt_name_c("orelse"), rt_val_none());
        if (rt_val_is_list(oe) && rt_val_list_ptr(oe)->len > 0) n->u.trystmt.orelse = ev_ast_list_to_suite(oe, line);
        rt_val fb = rt_val_getattr_default(v, rt_name_c("finalbody"), rt_val_none());
        if (rt_val_is_list(fb) && rt_val_list_ptr(fb)->len > 0) n->u.trystmt.finalbody = ev_ast_list_to_suite(fb, line);
        return n;
    }
    if (c == rt_ast_class(RT_AST_WITH) || c == rt_ast_class(RT_AST_ASYNC_WITH)) {
        EvNode *n = ev_node(c == rt_ast_class(RT_AST_ASYNC_WITH) ? EV_N_ASYNC_WITH : EV_N_WITH, line);
        rt_val items = rt_val_getattr(v, rt_name_c("items"));
        int ni = (rt_val_is_list(items)) ? (int)rt_val_list_ptr(items)->len : 0;
        n->u.withstmt.items = (EvWithItem *)rt_alloc((size_t)(ni > 0 ? ni : 1) * sizeof(EvWithItem));
        n->u.withstmt.nitems = ni;
        for (int i = 0; i < ni; i++) {
            rt_val wi = rt_list_item(rt_val_list_ptr(items), i);
            n->u.withstmt.items[i].ctx = ev_ast_to_expr(rt_val_getattr(wi, rt_name_c("context_expr")));
            rt_val ov = rt_val_getattr_default(wi, rt_name_c("optional_vars"), rt_val_none());
            n->u.withstmt.items[i].target = (!rt_val_is_none(ov)) ? ev_ast_to_expr(ov) : NULL;
        }
        n->u.withstmt.body = ev_ast_list_to_suite(rt_val_getattr(v, rt_name_c("body")), line);
        return n;
    }
    if (c == rt_ast_class(RT_AST_GLOBAL) || c == rt_ast_class(RT_AST_NONLOCAL)) {
        EvNode *n = ev_node(c == rt_ast_class(RT_AST_GLOBAL) ? EV_N_GLOBAL : EV_N_NONLOCAL, line);
        rt_val ns = rt_val_getattr(v, rt_name_c("names"));
        int len = (rt_val_is_list(ns)) ? (int)rt_val_list_ptr(ns)->len : 0;
        n->u.names.names = (const char **)rt_alloc((size_t)(len > 0 ? len : 1) * sizeof(const char *));
        n->u.names.len = len;
        for (int i = 0; i < len; i++) {
            rt_val it = rt_list_item(rt_val_list_ptr(ns), i);
            if (!rt_val_is_str(it)) rt_fail("TypeError", "expected str in global/nonlocal names");
            n->u.names.names[i] = ev_strndup(rt_val_str_ptr(it)->p, (size_t)rt_val_str_ptr(it)->len);
        }
        return n;
    }
    if (c == rt_ast_class(RT_AST_FUNCTION_DEF) || c == rt_ast_class(RT_AST_ASYNC_FUNCTION_DEF)) {
        EvNode *n = ev_node(EV_N_FUNCDEF, line);
        const char *fname = ev_ast_get_cstr_req(v, "name");
        n->u.func.name = fname;
        n->u.func.bind_node = ev_name_node(fname, line);
        n->u.func.params = ev_ast_to_params(rt_val_getattr(v, rt_name_c("args")));
        n->u.func.body = ev_ast_list_to_suite(rt_val_getattr(v, rt_name_c("body")), line);
        rt_val decos = rt_val_getattr_default(v, rt_name_c("decorator_list"), rt_val_none());
        if (rt_val_is_list(decos) && rt_val_list_ptr(decos)->len > 0) {
            int nd = (int)rt_val_list_ptr(decos)->len;
            n->u.func.decos = (EvNode **)rt_alloc((size_t)nd * sizeof(EvNode *));
            n->u.func.ndecos = nd;
            for (int i = 0; i < nd; i++) n->u.func.decos[i] = ev_ast_to_expr(rt_list_item(rt_val_list_ptr(decos), i));
        }
        n->u.func.is_async = (c == rt_ast_class(RT_AST_ASYNC_FUNCTION_DEF)) ? 1 : 0;
        return n;
    }
    if (c == rt_ast_class(RT_AST_CLASS_DEF)) {
        EvNode *n = ev_node(EV_N_CLASSDEF, line);
        const char *cname = ev_ast_get_cstr_req(v, "name");
        n->u.cls.name = cname;
        n->u.cls.bind_node = ev_name_node(cname, line);
        n->u.cls.args = ev_ast_to_call_args(
            rt_val_getattr_default(v, rt_name_c("bases"), rt_val_none()),
            rt_val_getattr_default(v, rt_name_c("keywords"), rt_val_none()),
            &n->u.cls.nargs);
        n->u.cls.body = ev_ast_list_to_suite(rt_val_getattr(v, rt_name_c("body")), line);
        rt_val decos = rt_val_getattr_default(v, rt_name_c("decorator_list"), rt_val_none());
        if (rt_val_is_list(decos) && rt_val_list_ptr(decos)->len > 0) {
            int nd = (int)rt_val_list_ptr(decos)->len;
            n->u.cls.decos = (EvNode **)rt_alloc((size_t)nd * sizeof(EvNode *));
            n->u.cls.ndecos = nd;
            for (int i = 0; i < nd; i++) n->u.cls.decos[i] = ev_ast_to_expr(rt_list_item(rt_val_list_ptr(decos), i));
        }
        return n;
    }
    if (c == rt_ast_class(RT_AST_IMPORT)) {
        EvNode *n = ev_node(EV_N_IMPORT, line);
        rt_val ns = rt_val_getattr(v, rt_name_c("names"));
        int na = (rt_val_is_list(ns)) ? (int)rt_val_list_ptr(ns)->len : 0;
        n->u.imp.aliases = (EvAlias *)rt_alloc((size_t)(na > 0 ? na : 1) * sizeof(EvAlias));
        memset(n->u.imp.aliases, 0, (size_t)(na > 0 ? na : 1) * sizeof(EvAlias));
        n->u.imp.naliases = na;
        for (int i = 0; i < na; i++) {
            rt_val al = rt_list_item(rt_val_list_ptr(ns), i);
            const char *nm = ev_ast_get_cstr_req(al, "name");
            const char *asnm = ev_ast_get_cstr_opt(al, "asname");
            const char *dot = strchr(nm, '.');
            const char *bind = asnm ? asnm : (dot ? ev_strndup(nm, (size_t)(dot - nm)) : nm);
            n->u.imp.aliases[i].name = nm;
            n->u.imp.aliases[i].asname = asnm;
            n->u.imp.aliases[i].bind_node = ev_name_node(bind, line);
        }
        return n;
    }
    if (c == rt_ast_class(RT_AST_IMPORT_FROM)) {
        EvNode *n = ev_node(EV_N_IMPORT_FROM, line);
        n->u.imp.module = ev_ast_get_cstr_opt(v, "module");
        rt_val lv = rt_val_getattr_default(v, rt_name_c("level"), rt_val_int(0));
        n->u.imp.level = (rt_val_is_int(lv)) ? (int)rt_val_i48(lv) : 0;
        rt_val ns = rt_val_getattr(v, rt_name_c("names"));
        int na = (rt_val_is_list(ns)) ? (int)rt_val_list_ptr(ns)->len : 0;
        if (na == 1) {
            rt_val al0 = rt_list_item(rt_val_list_ptr(ns), 0);
            const char *nm0 = ev_ast_get_cstr_req(al0, "name");
            if (strcmp(nm0, "*") == 0) {
                n->u.imp.is_star = 1;
                return n;
            }
        }
        n->u.imp.aliases = (EvAlias *)rt_alloc((size_t)(na > 0 ? na : 1) * sizeof(EvAlias));
        memset(n->u.imp.aliases, 0, (size_t)(na > 0 ? na : 1) * sizeof(EvAlias));
        n->u.imp.naliases = na;
        for (int i = 0; i < na; i++) {
            rt_val al = rt_list_item(rt_val_list_ptr(ns), i);
            const char *nm = ev_ast_get_cstr_req(al, "name");
            const char *asnm = ev_ast_get_cstr_opt(al, "asname");
            n->u.imp.aliases[i].name = nm;
            n->u.imp.aliases[i].asname = asnm;
            n->u.imp.aliases[i].bind_node = ev_name_node(asnm ? asnm : nm, line);
        }
        return n;
    }
    rt_fail_fmt("TypeError", "unsupported AST statement node '%s' in compile()", c->name);
}

static EvCode *ev_compile_from_ast(rt_val ast_node, const char *filename, int mode)
{
    rt_gc_imm_begin();
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        rt_class *c = rt_val_obj_ptr(ast_node)->cls;
        EvNode *root = NULL;
        if (mode == EV_MODE_EVAL) {
            if (c != rt_ast_class(RT_AST_EXPRESSION)) {
                rt_fail_fmt("TypeError", "expected Expression node, got %s", c->name);
            }
            root = ev_ast_to_expr(rt_val_getattr(ast_node, rt_name_c("body")));
        } else if (mode == EV_MODE_SINGLE) {
            if (c != rt_ast_class(RT_AST_INTERACTIVE)) {
                rt_fail_fmt("TypeError", "expected Interactive node, got %s", c->name);
            }
            root = ev_ast_list_to_suite(rt_val_getattr(ast_node, rt_name_c("body")), 1);
        } else {
            if (c != rt_ast_class(RT_AST_MODULE)) {
                rt_fail_fmt("TypeError", "expected Module node, got %s", c->name);
            }
            root = ev_ast_list_to_suite(rt_val_getattr(ast_node, rt_name_c("body")), 1);
        }

        EvScope *mod_scope = ev_scope_new(EV_SCOPE_MODULE, NULL, filename, "<module>", "<module>");
        ev_scope_collect(mod_scope, root);
        ev_scope_finalize_locals(mod_scope, 0, 1);
        ev_scope_resolve(mod_scope, root, 0);

        rt_class_ready_inline(&rt_type_code);
        EvCode *code = (EvCode *)rt_alloc_kind(sizeof *code, RT_GCK_IMMUTABLE);
        code->hdr.cls = &rt_type_code;
        code->filename = ev_strdup(filename);
        code->name = "<module>";
        code->qualname = "<module>";
        code->mode = mode;
        code->firstlineno = 1;
        code->root = root;
        code->scope = mod_scope;
        rt_try_pop(&t);
        rt_gc_imm_end();
        return code;
    } else {
        rt_val exc = rt_try_caught(&t);
        rt_gc_imm_end();
        rt_raise_again(exc);
    }
}
