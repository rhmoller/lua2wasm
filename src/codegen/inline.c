/* Stage 4: AST-level AOT inlining for layout-table constructors, methods, and
 * metamethods (docs/design/29-stage4-sroa.md).
 *
 * Clones ParseResult into a private NodePool owned by codegen_module so the
 * caller's AST stays immutable. Runs after Round 1 layout_analyze (and after
 * --dump-layouts) and before Round 2 layout_analyze / infer_signatures. */
#include "internal.h"

/* ---------- AST cloning into a private NodePool ---------- */

typedef struct {
    NodePool *pool;
    LuaFunc **fn_map;
    size_t n_funcs;
} CloneCtx;

static Expr *clone_expr(CloneCtx *cl, const Expr *e);
static Stmt *clone_stmt(CloneCtx *cl, const Stmt *s);
static Block clone_block(CloneCtx *cl, const Block *b);

static Expr *clone_expr(CloneCtx *cl, const Expr *e) {
    if (!e) return NULL;
    Expr *r = expr_new(cl->pool, e->kind, e->line);
    *r = *e;
    switch (e->kind) {
    case EXPR_CALL:
        r->as.call.callee = clone_expr(cl, e->as.call.callee);
        if (e->as.call.nargs) {
            r->as.call.args = node_pool_alloc(cl->pool, sizeof(Expr *) * e->as.call.nargs);
            for (size_t i = 0; i < e->as.call.nargs; i++) r->as.call.args[i] = clone_expr(cl, e->as.call.args[i]);
        }
        break;
    case EXPR_METHOD_CALL:
        r->as.method_call.recv = clone_expr(cl, e->as.method_call.recv);
        if (e->as.method_call.nargs) {
            r->as.method_call.args = node_pool_alloc(cl->pool, sizeof(Expr *) * e->as.method_call.nargs);
            for (size_t i = 0; i < e->as.method_call.nargs; i++)
                r->as.method_call.args[i] = clone_expr(cl, e->as.method_call.args[i]);
        }
        break;
    case EXPR_BINOP:
        r->as.binop.lhs = clone_expr(cl, e->as.binop.lhs);
        r->as.binop.rhs = clone_expr(cl, e->as.binop.rhs);
        break;
    case EXPR_UNOP: r->as.unop.operand = clone_expr(cl, e->as.unop.operand); break;
    case EXPR_INDEX:
        r->as.index.table = clone_expr(cl, e->as.index.table);
        r->as.index.key = clone_expr(cl, e->as.index.key);
        break;
    case EXPR_TABLE:
        if (e->as.table_ctor.n_entries) {
            r->as.table_ctor.entries =
                node_pool_alloc(cl->pool, sizeof(TableEntry) * (size_t)e->as.table_ctor.n_entries);
            for (int i = 0; i < e->as.table_ctor.n_entries; i++) {
                r->as.table_ctor.entries[i].kind = e->as.table_ctor.entries[i].kind;
                r->as.table_ctor.entries[i].key = clone_expr(cl, e->as.table_ctor.entries[i].key);
                r->as.table_ctor.entries[i].value = clone_expr(cl, e->as.table_ctor.entries[i].value);
            }
        }
        break;
    case EXPR_FUNCTION:
        if (e->as.func_expr.func && (size_t)e->as.func_expr.func->func_idx < cl->n_funcs)
            r->as.func_expr.func = cl->fn_map[e->as.func_expr.func->func_idx];
        break;
    case EXPR_VARARG: r->as.vararg.tab = clone_expr(cl, e->as.vararg.tab); break;
    default: break;
    }
    return r;
}

static Stmt *clone_stmt(CloneCtx *cl, const Stmt *s) {
    if (!s) return NULL;
    Stmt *r = stmt_new(cl->pool, s->kind, s->line);
    *r = *s;
    switch (s->kind) {
    case STMT_LOCAL:
        if (s->as.local.n_names) {
            size_t nn = (size_t)s->as.local.n_names;
            r->as.local.local_idxs = node_pool_alloc(cl->pool, sizeof(int) * nn);
            memcpy(r->as.local.local_idxs, s->as.local.local_idxs, sizeof(int) * nn);
            if (s->as.local.attribs) {
                r->as.local.attribs = node_pool_alloc(cl->pool, sizeof(int) * nn);
                memcpy(r->as.local.attribs, s->as.local.attribs, sizeof(int) * nn);
            }
            if (s->as.local.names) {
                r->as.local.names = node_pool_alloc(cl->pool, sizeof(const char *) * nn);
                memcpy(r->as.local.names, s->as.local.names, sizeof(const char *) * nn);
            }
            if (s->as.local.name_lens) {
                r->as.local.name_lens = node_pool_alloc(cl->pool, sizeof(size_t) * nn);
                memcpy(r->as.local.name_lens, s->as.local.name_lens, sizeof(size_t) * nn);
            }
        }
        if (s->as.local.n_values) {
            r->as.local.values = node_pool_alloc(cl->pool, sizeof(Expr *) * (size_t)s->as.local.n_values);
            for (int i = 0; i < s->as.local.n_values; i++) r->as.local.values[i] = clone_expr(cl, s->as.local.values[i]);
        }
        break;
    case STMT_ASSIGN:
        if (s->as.assign.n_targets) {
            r->as.assign.targets = node_pool_alloc(cl->pool, sizeof(AssignTarget) * (size_t)s->as.assign.n_targets);
            for (int i = 0; i < s->as.assign.n_targets; i++) {
                r->as.assign.targets[i] = s->as.assign.targets[i];
                if (r->as.assign.targets[i].kind == TGT_INDEX) {
                    r->as.assign.targets[i].as.index.table = clone_expr(cl, s->as.assign.targets[i].as.index.table);
                    r->as.assign.targets[i].as.index.key = clone_expr(cl, s->as.assign.targets[i].as.index.key);
                }
            }
        }
        if (s->as.assign.n_values) {
            r->as.assign.values = node_pool_alloc(cl->pool, sizeof(Expr *) * (size_t)s->as.assign.n_values);
            for (int i = 0; i < s->as.assign.n_values; i++)
                r->as.assign.values[i] = clone_expr(cl, s->as.assign.values[i]);
        }
        break;
    case STMT_EXPR: r->as.expr_stmt.expr = clone_expr(cl, s->as.expr_stmt.expr); break;
    case STMT_IF:
        if (s->as.if_stmt.narms) {
            r->as.if_stmt.arms = node_pool_alloc(cl->pool, sizeof(IfArm) * s->as.if_stmt.narms);
            for (size_t i = 0; i < s->as.if_stmt.narms; i++) {
                r->as.if_stmt.arms[i].cond = clone_expr(cl, s->as.if_stmt.arms[i].cond);
                r->as.if_stmt.arms[i].body = clone_block(cl, &s->as.if_stmt.arms[i].body);
            }
        }
        if (s->as.if_stmt.has_else) r->as.if_stmt.else_body = clone_block(cl, &s->as.if_stmt.else_body);
        break;
    case STMT_WHILE:
        r->as.while_stmt.cond = clone_expr(cl, s->as.while_stmt.cond);
        r->as.while_stmt.body = clone_block(cl, &s->as.while_stmt.body);
        break;
    case STMT_DO: r->as.do_stmt.body = clone_block(cl, &s->as.do_stmt.body); break;
    case STMT_RETURN:
        if (s->as.return_stmt.n_values) {
            r->as.return_stmt.values = node_pool_alloc(cl->pool, sizeof(Expr *) * (size_t)s->as.return_stmt.n_values);
            for (int i = 0; i < s->as.return_stmt.n_values; i++)
                r->as.return_stmt.values[i] = clone_expr(cl, s->as.return_stmt.values[i]);
        }
        break;
    case STMT_LOCAL_FUNC:
        if (s->as.local_func.func && (size_t)s->as.local_func.func->func_idx < cl->n_funcs)
            r->as.local_func.func = cl->fn_map[s->as.local_func.func->func_idx];
        break;
    case STMT_FOR_NUM:
        r->as.for_num.start = clone_expr(cl, s->as.for_num.start);
        r->as.for_num.stop = clone_expr(cl, s->as.for_num.stop);
        r->as.for_num.step = clone_expr(cl, s->as.for_num.step);
        r->as.for_num.body = clone_block(cl, &s->as.for_num.body);
        break;
    case STMT_FOR_GEN:
        if (s->as.for_gen.n_names) {
            size_t nn = (size_t)s->as.for_gen.n_names;
            r->as.for_gen.local_idxs = node_pool_alloc(cl->pool, sizeof(int) * nn);
            memcpy(r->as.for_gen.local_idxs, s->as.for_gen.local_idxs, sizeof(int) * nn);
        }
        if (s->as.for_gen.n_exprs) {
            r->as.for_gen.exprs = node_pool_alloc(cl->pool, sizeof(Expr *) * (size_t)s->as.for_gen.n_exprs);
            for (int i = 0; i < s->as.for_gen.n_exprs; i++)
                r->as.for_gen.exprs[i] = clone_expr(cl, s->as.for_gen.exprs[i]);
        }
        r->as.for_gen.body = clone_block(cl, &s->as.for_gen.body);
        break;
    case STMT_REPEAT:
        r->as.repeat.body = clone_block(cl, &s->as.repeat.body);
        r->as.repeat.cond = clone_expr(cl, s->as.repeat.cond);
        break;
    case STMT_GLOBAL:
        if (s->as.global_decl.n_values) {
            r->as.global_decl.values = node_pool_alloc(cl->pool, sizeof(Expr *) * (size_t)s->as.global_decl.n_values);
            for (int i = 0; i < s->as.global_decl.n_values; i++)
                r->as.global_decl.values[i] = clone_expr(cl, s->as.global_decl.values[i]);
        }
        break;
    default: break;
    }
    return r;
}

static Block clone_block(CloneCtx *cl, const Block *b) {
    Block out = {.items = NULL, .count = b->count, .end_line = b->end_line};
    if (b->count) {
        out.items = node_pool_alloc(cl->pool, sizeof(Stmt *) * b->count);
        for (size_t i = 0; i < b->count; i++) out.items[i] = clone_stmt(cl, b->items[i]);
    }
    return out;
}

void ast_clone_program(const ParseResult *src, ParseResult *dst, NodePool *pool) {
    *dst = *src;
    size_t nf = src->funcs.count;
    LuaFunc **fmap = nf ? node_pool_alloc(pool, sizeof(LuaFunc *) * nf) : NULL;
    for (size_t i = 0; i < nf; i++) {
        const LuaFunc *sf = src->funcs.items[i];
        LuaFunc *df = func_new(pool, sf->func_idx, sf->line);
        *df = *sf;
        if (sf->n_upvalues) {
            df->upvalues = node_pool_alloc(pool, sizeof(UpvalueRef) * (size_t)sf->n_upvalues);
            memcpy(df->upvalues, sf->upvalues, sizeof(UpvalueRef) * (size_t)sf->n_upvalues);
        }
        if (sf->n_locals) {
            df->captured = node_pool_alloc(pool, (size_t)sf->n_locals);
            if (sf->captured) memcpy(df->captured, sf->captured, (size_t)sf->n_locals);
            else memset(df->captured, 0, (size_t)sf->n_locals);
            df->decls = node_pool_alloc(pool, sizeof(SlotDecl) * (size_t)sf->n_locals);
            if (sf->decls) memcpy(df->decls, sf->decls, sizeof(SlotDecl) * (size_t)sf->n_locals);
            else memset(df->decls, 0, sizeof(SlotDecl) * (size_t)sf->n_locals);
        }
        fmap[i] = df;
    }
    dst->funcs.items = fmap;
    dst->funcs.count = nf;
    if (src->main_n_locals) {
        dst->main_captured = node_pool_alloc(pool, (size_t)src->main_n_locals);
        if (src->main_captured) memcpy(dst->main_captured, src->main_captured, (size_t)src->main_n_locals);
        else memset(dst->main_captured, 0, (size_t)src->main_n_locals);
        dst->main_decls = node_pool_alloc(pool, sizeof(SlotDecl) * (size_t)src->main_n_locals);
        if (src->main_decls) memcpy(dst->main_decls, src->main_decls, sizeof(SlotDecl) * (size_t)src->main_n_locals);
        else memset(dst->main_decls, 0, sizeof(SlotDecl) * (size_t)src->main_n_locals);
    }
    CloneCtx cl = {pool, fmap, nf};
    dst->main_body = clone_block(&cl, &src->main_body);
    for (size_t i = 0; i < nf; i++) fmap[i]->body = clone_block(&cl, &src->funcs.items[i]->body);
}

/* ---------- Scope local / upvalue editing ---------- */

static int scope_add_local(ParseResult *pr, NodePool *pool, int fn_idx, const char *name, int line) {
    int *n_loc;
    unsigned char **cap;
    SlotDecl **decls;
    if (fn_idx < 0) {
        n_loc = &pr->main_n_locals;
        cap = &pr->main_captured;
        decls = &pr->main_decls;
    } else {
        LuaFunc *f = pr->funcs.items[fn_idx];
        n_loc = &f->n_locals;
        cap = &f->captured;
        decls = &f->decls;
    }
    int old_n = *n_loc;
    int new_n = old_n + 1;
    unsigned char *nc = node_pool_alloc(pool, (size_t)new_n);
    if (old_n && *cap) memcpy(nc, *cap, (size_t)old_n);
    nc[old_n] = 0;
    SlotDecl *nd = node_pool_alloc(pool, sizeof(SlotDecl) * (size_t)new_n);
    if (old_n && *decls) memcpy(nd, *decls, sizeof(SlotDecl) * (size_t)old_n);
    nd[old_n] = (SlotDecl){.name = name, .len = strlen(name), .line = line};
    *cap = nc;
    *decls = nd;
    *n_loc = new_n;
    return old_n;
}

/* True iff `orig_fn` is `caller_fn` or a strict ancestor of `caller_fn`. */
static int can_reach_origin(const ParseResult *pr, int caller_fn, int orig_fn) {
    int f = caller_fn;
    while (1) {
        if (f == orig_fn) return 1;
        if (f < 0) return 0;
        f = pr->funcs.items[f]->parent_idx;
    }
}

/* Ensure function `fn_idx` captures `(orig_fn, orig_slot)` (where `orig_fn` is
 * a strict ancestor of `fn_idx`) and return its upvalue index in `fn_idx`. */
static int ensure_upval(ParseResult *pr, NodePool *pool, int fn_idx, int orig_fn, int orig_slot) {
    LuaFunc *f = pr->funcs.items[fn_idx];
    UpvalSource want_src;
    int want_idx;
    if (f->parent_idx == orig_fn) {
        want_src = UPVAL_FROM_LOCAL;
        want_idx = orig_slot;
        if (orig_fn < 0) {
            if (pr->main_captured && orig_slot < pr->main_n_locals) pr->main_captured[orig_slot] = 1;
        } else {
            LuaFunc *pf = pr->funcs.items[orig_fn];
            if (pf->captured && orig_slot < pf->n_locals) pf->captured[orig_slot] = 1;
        }
    } else {
        want_src = UPVAL_FROM_UPVAL;
        want_idx = ensure_upval(pr, pool, f->parent_idx, orig_fn, orig_slot);
    }
    for (int u = 0; u < f->n_upvalues; u++)
        if (f->upvalues[u].src == want_src && f->upvalues[u].idx == want_idx) return u;
    int old_n = f->n_upvalues;
    UpvalueRef *nu = node_pool_alloc(pool, sizeof(UpvalueRef) * (size_t)(old_n + 1));
    if (old_n) memcpy(nu, f->upvalues, sizeof(UpvalueRef) * (size_t)old_n);
    nu[old_n] = (UpvalueRef){.src = want_src, .idx = want_idx};
    f->upvalues = nu;
    f->n_upvalues = old_n + 1;
    return old_n;
}

/* ---------- Callee eligibility analysis ---------- */

typedef enum {
    RET_UNFIT = 0,
    RET_VOID,    /* no return statements at all */
    RET_SINGLE,  /* only return is the final stmt of body, 1 single-valued expr */
    RET_IF_ELSE, /* prefix + `if C then return e1 end; return e2` */
} RetShape;

typedef struct {
    int eligible;
    RetShape ret_shape;
    size_t if_pos;          /* for RET_IF_ELSE: index of the returning STMT_IF */
    int has_setmeta;        /* body contains frozen setmetatable({..}, mt) */
    int has_table;          /* body contains EXPR_TABLE */
    int has_call;           /* body contains EXPR_CALL or EXPR_METHOD_CALL */
    int first_indexes_self; /* first evaluated op indexes param 0 (nil-recv raises) */
    int stmts;
    unsigned char param_reassigned[8];
} CalleeInfo;

static int is_frozen_setmeta_expr(CG *c, const Expr *e) {
    if (!e || e->kind != EXPR_CALL || e->as.call.nargs != 2) return 0;
    int b = frozen_builtin_of(c, e->as.call.callee);
    return b >= 0 && builtin_class(b) == BLT_TOPLEVEL && strcmp(builtin_name(b), "setmetatable") == 0;
}

static int is_known_single_val(CG *c, const Expr *e) {
    if (!e) return 0;
    if (!is_multival_tail(e)) return 1;
    if (is_frozen_setmeta_expr(c, e)) return 1;
    if (e->kind == EXPR_CALL) {
        int b = layout_call_builtin(c, e);
        if (b < 0) b = frozen_builtin_of(c, e->as.call.callee);
        if (b >= 0 && builtin_class(b) == BLT_LIB_MATH && strcmp(builtin_name(b), "modf") != 0) return 1;
    }
    return 0;
}

typedef struct {
    CG *c;
    int fn_idx;
    int unfit;
    int stmts;
    int ret_count;
    int has_setmeta;
    int has_table;
    int has_call;
    unsigned char param_reassigned[8];
} CalleeScan;

static void callee_scan_expr(const Expr *e, void *ctx) {
    CalleeScan *s = ctx;
    if (s->unfit || !e) return;
    if (e->kind == EXPR_FUNCTION) {
        s->unfit = 1;
        return;
    }
    if (e->kind == EXPR_TABLE) s->has_table = 1;
    if (is_frozen_setmeta_expr(s->c, e) && e->as.call.args[0]->kind == EXPR_TABLE) s->has_setmeta = 1;
    if (e->kind == EXPR_CALL || e->kind == EXPR_METHOD_CALL) {
        s->has_call = 1;
        /* Reject error/pcall/xpcall/debug/load/require so tracebacks stay exact. */
        if (e->kind == EXPR_CALL) {
            int b = layout_call_builtin(s->c, e);
            if (b < 0) b = frozen_builtin_of(s->c, e->as.call.callee);
            if (b >= 0) {
                int cls = builtin_class(b);
                const char *bn = builtin_name(b);
                if (cls == BLT_LIB_DEBUG ||
                    (cls == BLT_TOPLEVEL &&
                     (strcmp(bn, "error") == 0 || strcmp(bn, "assert") == 0 || strcmp(bn, "pcall") == 0 ||
                      strcmp(bn, "xpcall") == 0 || strcmp(bn, "load") == 0 || strcmp(bn, "require") == 0))) {
                    s->unfit = 1;
                    return;
                }
            }
            if (e->as.call.callee->kind == EXPR_VAR && e->as.call.callee->as.var.kind == VAR_BUILTIN) {
                int bi = e->as.call.callee->as.var.idx;
                const char *bn = builtin_name(bi);
                if (strcmp(bn, "error") == 0 || strcmp(bn, "assert") == 0 || strcmp(bn, "pcall") == 0 ||
                    strcmp(bn, "xpcall") == 0 || strcmp(bn, "load") == 0 || strcmp(bn, "require") == 0) {
                    s->unfit = 1;
                    return;
                }
            }
        }
        /* Reject direct self-recursion. */
        int mn = 0;
        int tf = layout_call_target(s->c, e, &mn);
        if (tf == s->fn_idx) {
            s->unfit = 1;
            return;
        }
    }
    if (e->kind == EXPR_BINOP || (e->kind == EXPR_UNOP && e->as.unop.op == UN_NEG)) {
        if (layout_metamethod(s->c, e, NULL, NULL) == s->fn_idx) {
            s->unfit = 1;
            return;
        }
    }
    for_each_subexpr(e, callee_scan_expr, ctx);
}

static void callee_scan_stmt(const Stmt *st, void *ctx) {
    CalleeScan *s = ctx;
    if (s->unfit) return;
    s->stmts++;
    switch (st->kind) {
    case STMT_LOCAL:
        if (st->as.local.attribs) s->unfit = 1;
        break;
    case STMT_ASSIGN:
        for (int i = 0; i < st->as.assign.n_targets; i++) {
            const AssignTarget *t = &st->as.assign.targets[i];
            if (t->kind == TGT_VAR && t->as.var.kind == VAR_LOCAL && t->as.var.idx < 8)
                s->param_reassigned[t->as.var.idx] = 1;
        }
        break;
    case STMT_RETURN: s->ret_count++; break;
    case STMT_IF:
    case STMT_DO:
    case STMT_EXPR: break;
    default:
        /* Loops, goto, label, local_func, global: keep out of inlined callees. */
        s->unfit = 1;
        return;
    }
    for_each_own_expr(st, callee_scan_expr, ctx);
}

static int stmt_is_single_return(CG *c, const Stmt *s) {
    return s && s->kind == STMT_RETURN && s->as.return_stmt.n_values == 1 &&
           is_known_single_val(c, s->as.return_stmt.values[0]);
}

static int expr_first_indexes_self(CG *c, const Expr *e) {
    if (!e) return 0;
    switch (e->kind) {
    case EXPR_INDEX:
        if (e->as.index.table->kind == EXPR_VAR && e->as.index.table->as.var.kind == VAR_LOCAL &&
            e->as.index.table->as.var.idx == 0)
            return 1;
        return expr_first_indexes_self(c, e->as.index.table);
    case EXPR_BINOP: return expr_first_indexes_self(c, e->as.binop.lhs);
    case EXPR_UNOP: return expr_first_indexes_self(c, e->as.unop.operand);
    case EXPR_CALL:
        if (frozen_builtin_of(c, e->as.call.callee) >= 0 && e->as.call.nargs >= 1)
            return expr_first_indexes_self(c, e->as.call.args[0]);
        return 0;
    case EXPR_METHOD_CALL:
        if (e->as.method_call.recv->kind == EXPR_VAR && e->as.method_call.recv->as.var.kind == VAR_LOCAL &&
            e->as.method_call.recv->as.var.idx == 0)
            return 1;
        return expr_first_indexes_self(c, e->as.method_call.recv);
    default: return 0;
    }
}

static int body_first_indexes_self(CG *c, const Block *b) {
    if (!b || b->count == 0) return 0;
    const Stmt *s = b->items[0];
    switch (s->kind) {
    case STMT_RETURN: return s->as.return_stmt.n_values >= 1 && expr_first_indexes_self(c, s->as.return_stmt.values[0]);
    case STMT_LOCAL: return s->as.local.n_values >= 1 && expr_first_indexes_self(c, s->as.local.values[0]);
    case STMT_ASSIGN:
        if (s->as.assign.n_targets >= 1 && s->as.assign.targets[0].kind == TGT_INDEX) {
            const Expr *t = s->as.assign.targets[0].as.index.table;
            if (t->kind == EXPR_VAR && t->as.var.kind == VAR_LOCAL && t->as.var.idx == 0) return 1;
            return expr_first_indexes_self(c, t);
        }
        return s->as.assign.n_values >= 1 && expr_first_indexes_self(c, s->as.assign.values[0]);
    case STMT_IF: return s->as.if_stmt.narms >= 1 && expr_first_indexes_self(c, s->as.if_stmt.arms[0].cond);
    case STMT_EXPR: return expr_first_indexes_self(c, s->as.expr_stmt.expr);
    default: return 0;
    }
}

static CalleeInfo analyze_callee(CG *c, const LuaFunc *fn) {
    CalleeInfo ci = {0};
    if (fn->is_vararg || fn->n_params > 6) return ci;
    /* Check that no parameter is captured (no nested functions anyway). */
    for (int p = 0; p < fn->n_params; p++)
        if (fn->captured && fn->captured[p]) return ci;
    CalleeScan s = {.c = c, .fn_idx = fn->func_idx};
    walk_stmts(&fn->body, callee_scan_stmt, &s);
    if (s.unfit || s.stmts > 20) return ci;
    ci.has_setmeta = s.has_setmeta;
    ci.has_table = s.has_table;
    ci.has_call = s.has_call;
    ci.first_indexes_self = fn->n_params >= 1 && body_first_indexes_self(c, &fn->body);
    ci.stmts = s.stmts;
    memcpy(ci.param_reassigned, s.param_reassigned, sizeof ci.param_reassigned);
    if (s.ret_count == 0) {
        ci.eligible = 1;
        ci.ret_shape = RET_VOID;
        return ci;
    }
    const Block *b = &fn->body;
    if (s.ret_count == 1 && b->count >= 1 && stmt_is_single_return(c, b->items[b->count - 1])) {
        ci.eligible = 1;
        ci.ret_shape = RET_SINGLE;
        return ci;
    }
    if (s.ret_count == 2 && b->count >= 2 && stmt_is_single_return(c, b->items[b->count - 1])) {
        for (size_t ip = b->count - 1; ip-- > 0;) {
            const Stmt *ifs = b->items[ip];
            if (ifs->kind == STMT_IF && ifs->as.if_stmt.narms == 1 && !ifs->as.if_stmt.has_else) {
                const Block *tb = &ifs->as.if_stmt.arms[0].body;
                if (tb->count >= 1 && stmt_is_single_return(c, tb->items[tb->count - 1])) {
                    ci.eligible = 1;
                    ci.ret_shape = RET_IF_ELSE;
                    ci.if_pos = ip;
                    return ci;
                }
            }
        }
    }
    return ci;
}

/* ---------- Call-site resolution & trigger ---------- */

static const LuaFunc *inline_target(CG *c, const ParseResult *pr, const CalleeInfo *infos, int caller_fn,
                                    const Expr *e, int *is_mm, int *unary_mm) {
    *is_mm = 0;
    *unary_mm = 0;
    const LuaFunc *K = NULL;
    if (e->kind == EXPR_BINOP || (e->kind == EXPR_UNOP && e->as.unop.op == UN_NEG)) {
        int rhs = 0, nilable = 0;
        int f = layout_metamethod(c, e, &rhs, &nilable);
        if (f < 0 || nilable || !c->clo_once || !c->clo_once[f]) return NULL;
        K = pr->funcs.items[f];
        if (K->func_idx == caller_fn || !infos[f].eligible) return NULL;
        if (e->kind == EXPR_UNOP && K->n_params > 2) return NULL;
        if (e->kind == EXPR_BINOP && K->n_params != 2) return NULL;
        *is_mm = 1;
        *unary_mm = e->kind == EXPR_UNOP;
    } else if (e->kind == EXPR_METHOD_CALL || e->kind == EXPR_CALL) {
        int maybe_nil = 0;
        int bound = 0;
        if (e->kind == EXPR_CALL && e->as.call.callee->kind == EXPR_VAR) {
            const Expr *cal = e->as.call.callee;
            if (cal->as.var.kind == VAR_LOCAL && c->cur_func_slot && cal->as.var.idx < c->cur_n_locals) {
                K = c->cur_func_slot[cal->as.var.idx];
                if (K) bound = 1;
            } else if (cal->as.var.kind == VAR_UPVAL && c->cur_upval_func) {
                K = c->cur_upval_func[cal->as.var.idx];
                if (K) bound = 1;
            }
        }
        if (!K) {
            int f = layout_call_target(c, e, &maybe_nil);
            if (f < 0 || maybe_nil || !layout_call_raw(c, e) || !c->clo_once || !c->clo_once[f]) return NULL;
            K = pr->funcs.items[f];
        }
        if (!K || K->func_idx == caller_fn || !infos[K->func_idx].eligible) return NULL;
        if (e->kind == EXPR_METHOD_CALL && !layout_expr_non_nil(c, e->as.method_call.recv) &&
            !infos[K->func_idx].first_indexes_self)
            return NULL;
        if ((int)call_argc(e) != K->n_params) return NULL;
        size_t na = call_argc(e), first = e->kind == EXPR_METHOD_CALL ? 1 : 0;
        if (na > first && is_multival_tail(call_arg(e, na - 1))) return NULL;
        /* Surgical trigger: only inline layout-table constructors / methods /
         * super-methods (keeps plain arithmetic helpers & non-metatable ctors
         * intact so V8 inlines them with zero Wasm code bloat). */
        const CalleeInfo *ci = &infos[K->func_idx];
        int trigger = 0;
        if (ci->has_setmeta) trigger = 1;
        else if (e->kind == EXPR_METHOD_CALL && layout_fn_uses_layout(c, K->func_idx)) trigger = 1;
        else if (e->kind == EXPR_CALL && K->n_params >= 1 && layout_expr_is_layout(c, call_arg(e, 0)) &&
                 layout_fn_uses_layout(c, K->func_idx))
            trigger = 1;
        else if (!ci->has_table && !ci->has_call && ci->stmts <= 4 && ci->ret_shape == RET_SINGLE &&
                 K->n_upvalues == 0)
            trigger = 1;
        (void)bound;
        if (!trigger) return NULL;
    } else {
        return NULL;
    }
    /* Every upvalue of K must be reachable from caller_fn. */
    for (int u = 0; u < K->n_upvalues; u++) {
        int of = -2, os = -1;
        resolve_upval_origin(c, K->func_idx, u, &of, &os);
        if (of < -1 || !can_reach_origin(pr, caller_fn, of)) return NULL;
    }
    return K;
}

/* ---------- Callee body cloning with local/upvalue remapping ---------- */

typedef struct {
    NodePool *pool;
    const int *lmap;         /* K's local -> caller local */
    const VarKind *ukind;    /* K's upval -> VAR_LOCAL or VAR_UPVAL */
    const int *uidx;         /* K's upval -> caller slot/upval */
    Expr *const *subst_expr; /* non-NULL: direct expression substitution for param i */
    int n_params;
    int n_locals;
    int n_upvals;
} Remap;

static Expr *remap_expr(const Remap *rm, const Expr *e);
static Stmt *remap_stmt(const Remap *rm, const Stmt *s);
static Block remap_block(const Remap *rm, const Block *b);

static Expr *remap_expr(const Remap *rm, const Expr *e) {
    if (!e) return NULL;
    if (e->kind == EXPR_VAR) {
        if (e->as.var.kind == VAR_LOCAL && e->as.var.idx < rm->n_locals) {
            if (rm->subst_expr && e->as.var.idx < rm->n_params && rm->subst_expr[e->as.var.idx]) {
                CloneCtx cl = {.pool = rm->pool};
                return clone_expr(&cl, rm->subst_expr[e->as.var.idx]);
            }
            Expr *r = expr_new(rm->pool, EXPR_VAR, e->line);
            *r = *e;
            r->as.var.idx = rm->lmap[e->as.var.idx];
            return r;
        }
        if (e->as.var.kind == VAR_UPVAL && e->as.var.idx < rm->n_upvals) {
            Expr *r = expr_new(rm->pool, EXPR_VAR, e->line);
            *r = *e;
            r->as.var.kind = rm->ukind[e->as.var.idx];
            r->as.var.idx = rm->uidx[e->as.var.idx];
            return r;
        }
        Expr *r = expr_new(rm->pool, EXPR_VAR, e->line);
        *r = *e;
        return r;
    }
    Expr *r = expr_new(rm->pool, e->kind, e->line);
    *r = *e;
    switch (e->kind) {
    case EXPR_CALL:
        r->as.call.callee = remap_expr(rm, e->as.call.callee);
        if (e->as.call.nargs) {
            r->as.call.args = node_pool_alloc(rm->pool, sizeof(Expr *) * e->as.call.nargs);
            for (size_t i = 0; i < e->as.call.nargs; i++) r->as.call.args[i] = remap_expr(rm, e->as.call.args[i]);
        }
        break;
    case EXPR_METHOD_CALL:
        r->as.method_call.recv = remap_expr(rm, e->as.method_call.recv);
        if (e->as.method_call.nargs) {
            r->as.method_call.args = node_pool_alloc(rm->pool, sizeof(Expr *) * e->as.method_call.nargs);
            for (size_t i = 0; i < e->as.method_call.nargs; i++)
                r->as.method_call.args[i] = remap_expr(rm, e->as.method_call.args[i]);
        }
        break;
    case EXPR_BINOP:
        r->as.binop.lhs = remap_expr(rm, e->as.binop.lhs);
        r->as.binop.rhs = remap_expr(rm, e->as.binop.rhs);
        break;
    case EXPR_UNOP: r->as.unop.operand = remap_expr(rm, e->as.unop.operand); break;
    case EXPR_INDEX:
        r->as.index.table = remap_expr(rm, e->as.index.table);
        r->as.index.key = remap_expr(rm, e->as.index.key);
        break;
    case EXPR_TABLE:
        if (e->as.table_ctor.n_entries) {
            r->as.table_ctor.entries =
                node_pool_alloc(rm->pool, sizeof(TableEntry) * (size_t)e->as.table_ctor.n_entries);
            for (int i = 0; i < e->as.table_ctor.n_entries; i++) {
                r->as.table_ctor.entries[i].kind = e->as.table_ctor.entries[i].kind;
                r->as.table_ctor.entries[i].key = remap_expr(rm, e->as.table_ctor.entries[i].key);
                r->as.table_ctor.entries[i].value = remap_expr(rm, e->as.table_ctor.entries[i].value);
            }
        }
        break;
    default: break;
    }
    return r;
}

static Stmt *remap_stmt(const Remap *rm, const Stmt *s) {
    Stmt *r = stmt_new(rm->pool, s->kind, s->line);
    *r = *s;
    switch (s->kind) {
    case STMT_LOCAL:
        if (s->as.local.n_names) {
            size_t nn = (size_t)s->as.local.n_names;
            r->as.local.local_idxs = node_pool_alloc(rm->pool, sizeof(int) * nn);
            for (int i = 0; i < s->as.local.n_names; i++) r->as.local.local_idxs[i] = rm->lmap[s->as.local.local_idxs[i]];
        }
        if (s->as.local.n_values) {
            r->as.local.values = node_pool_alloc(rm->pool, sizeof(Expr *) * (size_t)s->as.local.n_values);
            for (int i = 0; i < s->as.local.n_values; i++) r->as.local.values[i] = remap_expr(rm, s->as.local.values[i]);
        }
        break;
    case STMT_ASSIGN:
        if (s->as.assign.n_targets) {
            r->as.assign.targets = node_pool_alloc(rm->pool, sizeof(AssignTarget) * (size_t)s->as.assign.n_targets);
            for (int i = 0; i < s->as.assign.n_targets; i++) {
                AssignTarget t = s->as.assign.targets[i];
                if (t.kind == TGT_VAR) {
                    if (t.as.var.kind == VAR_LOCAL && t.as.var.idx < rm->n_locals) t.as.var.idx = rm->lmap[t.as.var.idx];
                    else if (t.as.var.kind == VAR_UPVAL && t.as.var.idx < rm->n_upvals) {
                        t.as.var.kind = rm->ukind[t.as.var.idx];
                        t.as.var.idx = rm->uidx[t.as.var.idx];
                    }
                } else {
                    t.as.index.table = remap_expr(rm, t.as.index.table);
                    t.as.index.key = remap_expr(rm, t.as.index.key);
                }
                r->as.assign.targets[i] = t;
            }
        }
        if (s->as.assign.n_values) {
            r->as.assign.values = node_pool_alloc(rm->pool, sizeof(Expr *) * (size_t)s->as.assign.n_values);
            for (int i = 0; i < s->as.assign.n_values; i++)
                r->as.assign.values[i] = remap_expr(rm, s->as.assign.values[i]);
        }
        break;
    case STMT_EXPR: r->as.expr_stmt.expr = remap_expr(rm, s->as.expr_stmt.expr); break;
    case STMT_IF:
        r->as.if_stmt.arms = node_pool_alloc(rm->pool, sizeof(IfArm) * s->as.if_stmt.narms);
        for (size_t i = 0; i < s->as.if_stmt.narms; i++) {
            r->as.if_stmt.arms[i].cond = remap_expr(rm, s->as.if_stmt.arms[i].cond);
            r->as.if_stmt.arms[i].body = remap_block(rm, &s->as.if_stmt.arms[i].body);
        }
        if (s->as.if_stmt.has_else) r->as.if_stmt.else_body = remap_block(rm, &s->as.if_stmt.else_body);
        break;
    case STMT_DO: r->as.do_stmt.body = remap_block(rm, &s->as.do_stmt.body); break;
    default: break;
    }
    return r;
}

static Block remap_block(const Remap *rm, const Block *b) {
    Block out = {.items = NULL, .count = b->count, .end_line = b->end_line};
    if (b->count) {
        out.items = node_pool_alloc(rm->pool, sizeof(Stmt *) * b->count);
        for (size_t i = 0; i < b->count; i++) out.items[i] = remap_stmt(rm, b->items[i]);
    }
    return out;
}

/* ---------- Statement list builder & AST constructors ---------- */

typedef struct {
    Stmt **items;
    size_t count, cap;
} StmtVec;

static void sv_push(StmtVec *v, Stmt *s) {
    if (v->count == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 8;
        v->items = xrealloc(v->items, sizeof(Stmt *) * v->cap);
    }
    v->items[v->count++] = s;
}

static Block sv_to_block(NodePool *pool, StmtVec *v, int end_line) {
    Block b = {.items = NULL, .count = v->count, .end_line = end_line};
    if (v->count) {
        b.items = node_pool_alloc(pool, sizeof(Stmt *) * v->count);
        memcpy(b.items, v->items, sizeof(Stmt *) * v->count);
    }
    free(v->items);
    v->items = NULL;
    v->count = v->cap = 0;
    return b;
}

static Expr *make_local_ref(NodePool *pool, int slot, const char *name, int line) {
    Expr *e = expr_new(pool, EXPR_VAR, line);
    e->as.var.kind = VAR_LOCAL;
    e->as.var.idx = slot;
    e->as.var.name = name;
    e->as.var.name_len = strlen(name);
    return e;
}

static Stmt *make_local_init(NodePool *pool, int slot, Expr *val, int line) {
    Stmt *s = stmt_new(pool, STMT_LOCAL, line);
    s->as.local.n_names = 1;
    s->as.local.local_idxs = node_pool_alloc(pool, sizeof(int));
    s->as.local.local_idxs[0] = slot;
    if (val) {
        s->as.local.n_values = 1;
        s->as.local.values = node_pool_alloc(pool, sizeof(Expr *));
        s->as.local.values[0] = val;
    }
    return s;
}

static Stmt *make_local_assign(NodePool *pool, int slot, Expr *val, int line) {
    Stmt *s = stmt_new(pool, STMT_ASSIGN, line);
    s->as.assign.n_targets = 1;
    s->as.assign.targets = node_pool_alloc(pool, sizeof(AssignTarget));
    s->as.assign.targets[0] = (AssignTarget){.kind = TGT_VAR, .as.var = {VAR_LOCAL, slot}};
    s->as.assign.n_values = 1;
    s->as.assign.values = node_pool_alloc(pool, sizeof(Expr *));
    s->as.assign.values[0] = val;
    return s;
}

/* ---------- Inlining context & rewriting ---------- */

typedef struct {
    CG *c;
    ParseResult *pr;
    NodePool *pool;
    const CalleeInfo *infos;
    int caller_fn;
    int inlined_count;
    int budget; /* max inlines in this caller */
} InlineCtx;

static int caller_is_captured(const InlineCtx *ic, int slot) {
    if (ic->caller_fn < 0) return ic->pr->main_captured && slot < ic->pr->main_n_locals && ic->pr->main_captured[slot];
    const LuaFunc *f = ic->pr->funcs.items[ic->caller_fn];
    return f->captured && slot < f->n_locals && f->captured[slot];
}

/* True iff `e` cannot be affected by a later inlined call and is free to read. */
static int is_hoist_pure(const InlineCtx *ic, const Expr *e) {
    if (frozen_builtin_of(ic->c, e) >= 0) return 1;
    switch (e->kind) {
    case EXPR_NIL:
    case EXPR_TRUE:
    case EXPR_FALSE:
    case EXPR_INT:
    case EXPR_FLOAT:
    case EXPR_STRING: return 1;
    case EXPR_VAR: return e->as.var.kind == VAR_LOCAL && !caller_is_captured(ic, e->as.var.idx);
    default: return 0;
    }
}

/* Fold `type(param_i) == "number"` to false when actual arg_i is table-only. */
static int cond_is_false_type_number(CG *c, const Expr *cond, Expr *const *args, int n_args) {
    if (!cond || cond->kind != EXPR_BINOP || cond->as.binop.op != BIN_EQ) return 0;
    const Expr *l = cond->as.binop.lhs, *r = cond->as.binop.rhs;
    const Expr *call = NULL, *str = NULL;
    if (l->kind == EXPR_CALL && r->kind == EXPR_STRING) call = l, str = r;
    else if (r->kind == EXPR_CALL && l->kind == EXPR_STRING) call = r, str = l;
    else return 0;
    if (str->as.s.len != 6 || memcmp(str->as.s.bytes, "number", 6) != 0) return 0;
    if (call->as.call.nargs != 1) return 0;
    int b = frozen_builtin_of(c, call->as.call.callee);
    if (b < 0 || builtin_class(b) != BLT_TOPLEVEL || strcmp(builtin_name(b), "type") != 0) return 0;
    const Expr *arg = call->as.call.args[0];
    if (arg->kind != EXPR_VAR || arg->as.var.kind != VAR_LOCAL || arg->as.var.idx < 0 || arg->as.var.idx >= n_args)
        return 0;
    return layout_is_table_only(c, args[arg->as.var.idx]);
}

static int expr_will_inline(InlineCtx *ic, const Expr *e, int mv_tail);

static int expr_list_will_inline(InlineCtx *ic, Expr *const *list, size_t n, int last_mv_tail) {
    for (size_t i = 0; i < n; i++)
        if (expr_will_inline(ic, list[i], last_mv_tail && i + 1 == n)) return 1;
    return 0;
}

static int expr_will_inline(InlineCtx *ic, const Expr *e, int mv_tail) {
    if (!e || ic->budget <= 0) return 0;
    int is_mm = 0, unary_mm = 0;
    const LuaFunc *K = inline_target(ic->c, ic->pr, ic->infos, ic->caller_fn, e, &is_mm, &unary_mm);
    if (K && (!mv_tail || e->paren || ic->infos[K->func_idx].ret_shape != RET_VOID)) return 1;
    switch (e->kind) {
    case EXPR_BINOP:
        if (e->as.binop.op == BIN_AND || e->as.binop.op == BIN_OR)
            return expr_will_inline(ic, e->as.binop.lhs, 0); /* never hoist RHS of and/or */
        return expr_will_inline(ic, e->as.binop.lhs, 0) || expr_will_inline(ic, e->as.binop.rhs, 0);
    case EXPR_UNOP: return expr_will_inline(ic, e->as.unop.operand, 0);
    case EXPR_INDEX: return expr_will_inline(ic, e->as.index.table, 0) || expr_will_inline(ic, e->as.index.key, 0);
    case EXPR_CALL:
        return expr_will_inline(ic, e->as.call.callee, 0) ||
               expr_list_will_inline(ic, e->as.call.args, e->as.call.nargs, 1);
    case EXPR_METHOD_CALL:
        return expr_will_inline(ic, e->as.method_call.recv, 0) ||
               expr_list_will_inline(ic, e->as.method_call.args, e->as.method_call.nargs, 1);
    case EXPR_TABLE:
        for (int i = 0; i < e->as.table_ctor.n_entries; i++) {
            const TableEntry *en = &e->as.table_ctor.entries[i];
            if (en->key && expr_will_inline(ic, en->key, 0)) return 1;
            int mv = en->kind == TENT_POSITIONAL && i + 1 == e->as.table_ctor.n_entries;
            if (expr_will_inline(ic, en->value, mv)) return 1;
        }
        return 0;
    default: return 0;
    }
}

static Expr *bind_temp(InlineCtx *ic, Expr *e, StmtVec *pre) {
    if (is_hoist_pure(ic, e)) return e;
    int slot = scope_add_local(ic->pr, ic->pool, ic->caller_fn, "_in_t", e->line);
    sv_push(pre, make_local_init(ic->pool, slot, e, e->line));
    return make_local_ref(ic->pool, slot, "_in_t", e->line);
}

/* Inline `K` called with `args[0..nargs-1]` into `pre` (or in-place when
 * `pre == NULL`, only for single-return pure-arg substitution). `want_result`:
 * 0 = drop (statement), 1 = result ref (bound to a temp if needed),
 * 2 = direct result expr (for a sole RHS of `local x = ...` / `x = ...`).
 * When `target_slot >= 0` (only for `STMT_LOCAL` / `STMT_ASSIGN` of a single
 * local with `RET_IF_ELSE`), branches assign directly to `target_slot` and
 * `expand_inline` returns NULL to signal the statement was already emitted. */
static Expr *expand_inline(InlineCtx *ic, const LuaFunc *K, Expr **args, int nargs, int line, StmtVec *pre,
                           int want_result, int target_slot, int target_is_local) {
    const CalleeInfo *ci = &ic->infos[K->func_idx];
    VarKind ukind[64];
    int uidx[64];
    if (K->n_upvalues > 64) return NULL;
    for (int u = 0; u < K->n_upvalues; u++) {
        int of = -2, os = -1;
        resolve_upval_origin(ic->c, K->func_idx, u, &of, &os);
        if (of == ic->caller_fn) {
            ukind[u] = VAR_LOCAL;
            uidx[u] = os;
        } else {
            ukind[u] = VAR_UPVAL;
            uidx[u] = ensure_upval(ic->pr, ic->pool, ic->caller_fn, of, os);
        }
    }

    /* Fast path: single `return <expr>` with hoist-pure arguments (works even
     * in-place inside `and`/`or` RHS where pre == NULL!). */
    if (ci->ret_shape == RET_SINGLE && K->body.count == 1 && want_result) {
        int all_pure = 1;
        for (int i = 0; i < K->n_params; i++)
            if (i >= nargs || !is_hoist_pure(ic, args[i])) all_pure = 0;
        if (all_pure) {
            Remap rm = {.pool = ic->pool,
                        .ukind = ukind,
                        .uidx = uidx,
                        .subst_expr = args,
                        .n_params = K->n_params,
                        .n_locals = K->n_locals,
                        .n_upvals = K->n_upvalues};
            Expr *rv = remap_expr(&rm, K->body.items[0]->as.return_stmt.values[0]);
            if (ic->c->inlined_fn) ic->c->inlined_fn[K->func_idx] = 1;
            ic->inlined_count++;
            ic->budget--;
            return rv;
        }
    }
    if (!pre) return NULL;

    int lmap_stack[64];
    int *lmap = K->n_locals <= 64 ? lmap_stack : xmalloc(sizeof(int) * (size_t)K->n_locals);
    for (int p = 0; p < K->n_params; p++) {
        Expr *a = p < nargs ? args[p] : expr_new(ic->pool, EXPR_NIL, line);
        /* Direct parameter aliasing when arg is an uncaptured local and param
         * isn't reassigned in K: avoids redundant copies so SROA sees the
         * local directly. */
        if (a->kind == EXPR_VAR && a->as.var.kind == VAR_LOCAL && !caller_is_captured(ic, a->as.var.idx) &&
            !ci->param_reassigned[p]) {
            lmap[p] = a->as.var.idx;
        } else {
            const char *nm = (K->decls && K->decls[p].name) ? K->decls[p].name : "_in_p";
            int slot = scope_add_local(ic->pr, ic->pool, ic->caller_fn, nm, line);
            sv_push(pre, make_local_init(ic->pool, slot, a, line));
            lmap[p] = slot;
        }
    }
    for (int l = K->n_params; l < K->n_locals; l++) {
        const char *nm = (K->decls && K->decls[l].name) ? K->decls[l].name : "_in_l";
        lmap[l] = scope_add_local(ic->pr, ic->pool, ic->caller_fn, nm, line);
    }

    Remap rm = {.pool = ic->pool,
                .lmap = lmap,
                .ukind = ukind,
                .uidx = uidx,
                .n_params = K->n_params,
                .n_locals = K->n_locals,
                .n_upvals = K->n_upvalues};

    Expr *res_expr = NULL;
    const Block *b = &K->body;
    if (ci->ret_shape == RET_VOID) {
        for (size_t i = 0; i < b->count; i++) sv_push(pre, remap_stmt(&rm, b->items[i]));
        if (want_result) res_expr = expr_new(ic->pool, EXPR_NIL, line);
    } else if (ci->ret_shape == RET_SINGLE) {
        for (size_t i = 0; i + 1 < b->count; i++) sv_push(pre, remap_stmt(&rm, b->items[i]));
        Expr *rv = remap_expr(&rm, b->items[b->count - 1]->as.return_stmt.values[0]);
        if (want_result) {
            /* If returning a local of K directly (a fresh local slot or aliased
             * param), return it without a copy; likewise when the caller is
             * assigning the sole RHS (`want_result == 2`). */
            const Expr *orig_rv = b->items[b->count - 1]->as.return_stmt.values[0];
            if (want_result == 2 || (orig_rv->kind == EXPR_VAR && orig_rv->as.var.kind == VAR_LOCAL)) {
                res_expr = rv;
            } else {
                int rslot = scope_add_local(ic->pr, ic->pool, ic->caller_fn, "_in_r", line);
                sv_push(pre, make_local_init(ic->pool, rslot, rv, line));
                res_expr = make_local_ref(ic->pool, rslot, "_in_r", line);
            }
        } else {
            /* Statement context: preserve any side effects in rv. */
            if (!is_hoist_pure(ic, rv)) {
                int rslot = scope_add_local(ic->pr, ic->pool, ic->caller_fn, "_in_r", line);
                sv_push(pre, make_local_init(ic->pool, rslot, rv, line));
            }
        }
    } else if (ci->ret_shape == RET_IF_ELSE) {
        size_t ip = ci->if_pos;
        for (size_t i = 0; i < ip; i++) sv_push(pre, remap_stmt(&rm, b->items[i]));
        const Stmt *ifs = b->items[ip];
        const Block *tb = &ifs->as.if_stmt.arms[0].body;
        const Expr *e2_orig = b->items[b->count - 1]->as.return_stmt.values[0];
        if (cond_is_false_type_number(ic->c, ifs->as.if_stmt.arms[0].cond, args, nargs)) {
            /* Dead `type(table) == "number"` branch folded away! */
            for (size_t i = ip + 1; i + 1 < b->count; i++) sv_push(pre, remap_stmt(&rm, b->items[i]));
            Expr *rv = remap_expr(&rm, e2_orig);
            if (want_result == 2) {
                res_expr = rv;
            } else if (want_result) {
                int rslot = scope_add_local(ic->pr, ic->pool, ic->caller_fn, "_in_r", line);
                sv_push(pre, make_local_init(ic->pool, rslot, rv, line));
                res_expr = make_local_ref(ic->pool, rslot, "_in_r", line);
            } else if (!is_hoist_pure(ic, rv)) {
                int rslot = scope_add_local(ic->pr, ic->pool, ic->caller_fn, "_in_r", line);
                sv_push(pre, make_local_init(ic->pool, rslot, rv, line));
            }
        } else {
            int rslot = (want_result && target_slot >= 0) ? target_slot
                        : want_result                     ? scope_add_local(ic->pr, ic->pool, ic->caller_fn, "_in_r", line)
                                                          : -1;
            if (want_result && (target_slot < 0 || target_is_local))
                sv_push(pre, make_local_init(ic->pool, rslot, NULL, line));
            Stmt *new_if = stmt_new(ic->pool, STMT_IF, ifs->line);
            new_if->as.if_stmt.narms = 1;
            new_if->as.if_stmt.arms = node_pool_alloc(ic->pool, sizeof(IfArm));
            new_if->as.if_stmt.arms[0].cond = remap_expr(&rm, ifs->as.if_stmt.arms[0].cond);
            StmtVec tv = {0};
            for (size_t i = 0; i + 1 < tb->count; i++) sv_push(&tv, remap_stmt(&rm, tb->items[i]));
            Expr *rv1 = remap_expr(&rm, tb->items[tb->count - 1]->as.return_stmt.values[0]);
            if (want_result) sv_push(&tv, make_local_assign(ic->pool, rslot, rv1, ifs->line));
            else if (!is_hoist_pure(ic, rv1)) {
                int ds = scope_add_local(ic->pr, ic->pool, ic->caller_fn, "_in_r", ifs->line);
                sv_push(&tv, make_local_init(ic->pool, ds, rv1, ifs->line));
            }
            new_if->as.if_stmt.arms[0].body = sv_to_block(ic->pool, &tv, tb->end_line);
            StmtVec ev = {0};
            for (size_t i = ip + 1; i + 1 < b->count; i++) sv_push(&ev, remap_stmt(&rm, b->items[i]));
            Expr *rv2 = remap_expr(&rm, e2_orig);
            if (want_result) sv_push(&ev, make_local_assign(ic->pool, rslot, rv2, line));
            else if (!is_hoist_pure(ic, rv2)) {
                int ds = scope_add_local(ic->pr, ic->pool, ic->caller_fn, "_in_r", line);
                sv_push(&ev, make_local_init(ic->pool, ds, rv2, line));
            }
            new_if->as.if_stmt.has_else = 1;
            new_if->as.if_stmt.else_body = sv_to_block(ic->pool, &ev, b->end_line);
            sv_push(pre, new_if);
            if (want_result && target_slot < 0) res_expr = make_local_ref(ic->pool, rslot, "_in_r", line);
        }
    }

    if (lmap != lmap_stack) free(lmap);
    if (ic->c->inlined_fn) ic->c->inlined_fn[K->func_idx] = 1;
    ic->inlined_count++;
    ic->budget--;
    return res_expr;
}

static Expr *inline_expr_as(InlineCtx *ic, Expr *e, StmtVec *pre, int mv_tail, int want_result, int target_slot,
                            int target_is_local);
static Expr *inline_expr(InlineCtx *ic, Expr *e, StmtVec *pre, int mv_tail) {
    return inline_expr_as(ic, e, pre, mv_tail, 1, -1, 0);
}

static void inline_expr_list(InlineCtx *ic, Expr **list, size_t n, StmtVec *pre, int last_mv_tail) {
    /* Find the rightmost element that will hoist; any earlier non-pure element
     * must be evaluated into a temp first so left-to-right order holds. */
    size_t last_hoist = 0;
    int any_hoist = 0;
    if (pre) {
        for (size_t i = 0; i < n; i++)
            if (expr_will_inline(ic, list[i], last_mv_tail && i + 1 == n)) {
                last_hoist = i;
                any_hoist = 1;
            }
    }
    for (size_t i = 0; i < n; i++) {
        list[i] = inline_expr(ic, list[i], pre, last_mv_tail && i + 1 == n);
        if (any_hoist && i < last_hoist) list[i] = bind_temp(ic, list[i], pre);
    }
}

static Expr *inline_expr_as(InlineCtx *ic, Expr *e, StmtVec *pre, int mv_tail, int want_result, int target_slot,
                            int target_is_local) {
    if (!e || ic->budget <= 0) return e;
    /* Check if this node itself is an inlinable call / metamethod BEFORE
     * mutating its children's pointers (layout maps are keyed by `e`). */
    int is_mm = 0, unary_mm = 0;
    const LuaFunc *K = inline_target(ic->c, ic->pr, ic->infos, ic->caller_fn, e, &is_mm, &unary_mm);
    if (K && mv_tail && !e->paren && ic->infos[K->func_idx].ret_shape == RET_VOID) K = NULL;

    /* First recursively inline inside subexpressions (bottom-up). */
    switch (e->kind) {
    case EXPR_BINOP:
        if (e->as.binop.op == BIN_AND || e->as.binop.op == BIN_OR) {
            e->as.binop.lhs = inline_expr(ic, e->as.binop.lhs, pre, 0);
            /* Never hoist out of short-circuited RHS; allow pure in-place subst. */
            e->as.binop.rhs = inline_expr(ic, e->as.binop.rhs, NULL, 0);
        } else {
            int rhs_h = pre && expr_will_inline(ic, e->as.binop.rhs, 0);
            e->as.binop.lhs = inline_expr(ic, e->as.binop.lhs, pre, 0);
            if (rhs_h) e->as.binop.lhs = bind_temp(ic, e->as.binop.lhs, pre);
            e->as.binop.rhs = inline_expr(ic, e->as.binop.rhs, pre, 0);
        }
        break;
    case EXPR_UNOP: e->as.unop.operand = inline_expr(ic, e->as.unop.operand, pre, 0); break;
    case EXPR_INDEX: {
        int key_h = pre && expr_will_inline(ic, e->as.index.key, 0);
        e->as.index.table = inline_expr(ic, e->as.index.table, pre, 0);
        if (key_h) e->as.index.table = bind_temp(ic, e->as.index.table, pre);
        e->as.index.key = inline_expr(ic, e->as.index.key, pre, 0);
        break;
    }
    case EXPR_CALL: {
        int args_h = pre && expr_list_will_inline(ic, e->as.call.args, e->as.call.nargs, 1);
        if (!K) {
            e->as.call.callee = inline_expr(ic, e->as.call.callee, pre, 0);
            if (args_h) e->as.call.callee = bind_temp(ic, e->as.call.callee, pre);
        }
        inline_expr_list(ic, e->as.call.args, e->as.call.nargs, pre, 1);
        break;
    }
    case EXPR_METHOD_CALL: {
        int args_h = pre && expr_list_will_inline(ic, e->as.method_call.args, e->as.method_call.nargs, 1);
        e->as.method_call.recv = inline_expr(ic, e->as.method_call.recv, pre, 0);
        if (args_h) e->as.method_call.recv = bind_temp(ic, e->as.method_call.recv, pre);
        inline_expr_list(ic, e->as.method_call.args, e->as.method_call.nargs, pre, 1);
        break;
    }
    case EXPR_TABLE: {
        int ne = e->as.table_ctor.n_entries;
        int last_h = -1;
        if (pre) {
            for (int i = 0; i < ne; i++) {
                const TableEntry *en = &e->as.table_ctor.entries[i];
                int mv = en->kind == TENT_POSITIONAL && i + 1 == ne;
                if ((en->key && expr_will_inline(ic, en->key, 0)) || expr_will_inline(ic, en->value, mv)) last_h = i;
            }
        }
        for (int i = 0; i < ne; i++) {
            TableEntry *en = &e->as.table_ctor.entries[i];
            int mv = en->kind == TENT_POSITIONAL && i + 1 == ne;
            int val_h = pre && expr_will_inline(ic, en->value, mv);
            if (en->key) {
                en->key = inline_expr(ic, en->key, pre, 0);
                if (val_h || i < last_h) en->key = bind_temp(ic, en->key, pre);
            }
            en->value = inline_expr(ic, en->value, pre, mv);
            if (i < last_h) en->value = bind_temp(ic, en->value, pre);
        }
        break;
    }
    default: break;
    }

    if (!K || ic->budget <= 0) return e;

    /* Collect actual arguments and expand K. */
    Expr *args[8];
    int nargs = 0;
    if (is_mm) {
        if (unary_mm) {
            args[0] = e->as.unop.operand;
            args[1] = e->as.unop.operand;
            nargs = K->n_params;
        } else {
            args[0] = e->as.binop.lhs;
            args[1] = e->as.binop.rhs;
            nargs = 2;
        }
    } else if (e->kind == EXPR_METHOD_CALL) {
        args[nargs++] = e->as.method_call.recv;
        for (size_t i = 0; i < e->as.method_call.nargs; i++) args[nargs++] = e->as.method_call.args[i];
    } else {
        for (size_t i = 0; i < e->as.call.nargs; i++) args[nargs++] = e->as.call.args[i];
    }
    Expr *rep = expand_inline(ic, K, args, nargs, e->line, pre, want_result, target_slot, target_is_local);
    if (target_slot >= 0 && !rep) return NULL;
    return rep ? rep : e;
}

static Block inline_block(InlineCtx *ic, const Block *b);
static int expr_mentions_local(const Expr *e, int slot);

static void inline_stmt(InlineCtx *ic, Stmt *s, StmtVec *out) {
    StmtVec pre = {0};
    switch (s->kind) {
    case STMT_LOCAL:
        if (s->as.local.n_names == 1 && s->as.local.n_values == 1 && !s->as.local.attribs) {
            int tslot = s->as.local.local_idxs[0];
            Expr *nv = inline_expr_as(ic, s->as.local.values[0], &pre, 0, 2, tslot, 1);
            for (size_t i = 0; i < pre.count; i++) sv_push(out, pre.items[i]);
            free(pre.items);
            if (nv) {
                s->as.local.values[0] = nv;
                sv_push(out, s);
            }
            return;
        }
        inline_expr_list(ic, s->as.local.values, (size_t)s->as.local.n_values, &pre, 1);
        for (size_t i = 0; i < pre.count; i++) sv_push(out, pre.items[i]);
        free(pre.items);
        sv_push(out, s);
        return;
    case STMT_ASSIGN: {
        int nt = s->as.assign.n_targets, nv = s->as.assign.n_values;
        if (nt == 1 && nv == 1 && s->as.assign.targets[0].kind == TGT_VAR) {
            int tslot = s->as.assign.targets[0].as.var.kind == VAR_LOCAL ? s->as.assign.targets[0].as.var.idx : -1;
            if (tslot >= 0 && expr_mentions_local(s->as.assign.values[0], tslot)) tslot = -1;
            Expr *rv = inline_expr_as(ic, s->as.assign.values[0], &pre, 0, 2, tslot, 0);
            for (size_t i = 0; i < pre.count; i++) sv_push(out, pre.items[i]);
            free(pre.items);
            if (rv) {
                s->as.assign.values[0] = rv;
                sv_push(out, s);
            }
            return;
        }
        if (nt == 1 && nv == 1 && s->as.assign.targets[0].kind == TGT_INDEX &&
            is_hoist_pure(ic, s->as.assign.targets[0].as.index.table) &&
            is_hoist_pure(ic, s->as.assign.targets[0].as.index.key)) {
            s->as.assign.values[0] = inline_expr_as(ic, s->as.assign.values[0], &pre, 0, 2, -1, 0);
            for (size_t i = 0; i < pre.count; i++) sv_push(out, pre.items[i]);
            free(pre.items);
            sv_push(out, s);
            return;
        }
        int val_h = expr_list_will_inline(ic, s->as.assign.values, (size_t)nv, 1);
        int last_th = -1;
        for (int i = 0; i < nt; i++) {
            AssignTarget *t = &s->as.assign.targets[i];
            if (t->kind == TGT_INDEX &&
                (expr_will_inline(ic, t->as.index.table, 0) || expr_will_inline(ic, t->as.index.key, 0)))
                last_th = i;
        }
        for (int i = 0; i < nt; i++) {
            AssignTarget *t = &s->as.assign.targets[i];
            if (t->kind != TGT_INDEX) continue;
            int kh = expr_will_inline(ic, t->as.index.key, 0);
            t->as.index.table = inline_expr(ic, t->as.index.table, &pre, 0);
            if (kh || val_h || i < last_th) t->as.index.table = bind_temp(ic, t->as.index.table, &pre);
            t->as.index.key = inline_expr(ic, t->as.index.key, &pre, 0);
            if (val_h || i < last_th) t->as.index.key = bind_temp(ic, t->as.index.key, &pre);
        }
        inline_expr_list(ic, s->as.assign.values, (size_t)nv, &pre, 1);
        for (size_t i = 0; i < pre.count; i++) sv_push(out, pre.items[i]);
        free(pre.items);
        sv_push(out, s);
        return;
    }
    case STMT_EXPR: {
        Expr *ce = s->as.expr_stmt.expr;
        int is_mm = 0, unary_mm = 0;
        const LuaFunc *K = inline_target(ic->c, ic->pr, ic->infos, ic->caller_fn, ce, &is_mm, &unary_mm);
        if (K && !is_mm && ic->budget > 0) {
            if (ce->kind == EXPR_METHOD_CALL) {
                int args_h = expr_list_will_inline(ic, ce->as.method_call.args, ce->as.method_call.nargs, 1);
                ce->as.method_call.recv = inline_expr(ic, ce->as.method_call.recv, &pre, 0);
                if (args_h) ce->as.method_call.recv = bind_temp(ic, ce->as.method_call.recv, &pre);
                inline_expr_list(ic, ce->as.method_call.args, ce->as.method_call.nargs, &pre, 1);
                Expr *args[8];
                int nargs = 0;
                args[nargs++] = ce->as.method_call.recv;
                for (size_t i = 0; i < ce->as.method_call.nargs; i++) args[nargs++] = ce->as.method_call.args[i];
                expand_inline(ic, K, args, nargs, ce->line, &pre, 0, -1, 0);
            } else {
                inline_expr_list(ic, ce->as.call.args, ce->as.call.nargs, &pre, 1);
                expand_inline(ic, K, ce->as.call.args, (int)ce->as.call.nargs, ce->line, &pre, 0, -1, 0);
            }
            for (size_t i = 0; i < pre.count; i++) sv_push(out, pre.items[i]);
            free(pre.items);
            return;
        }
        s->as.expr_stmt.expr = inline_expr(ic, ce, &pre, 0);
        for (size_t i = 0; i < pre.count; i++) sv_push(out, pre.items[i]);
        free(pre.items);
        sv_push(out, s);
        return;
    }
    case STMT_RETURN:
        if (s->as.return_stmt.n_values == 1)
            s->as.return_stmt.values[0] = inline_expr_as(ic, s->as.return_stmt.values[0], &pre, 1, 2, -1, 0);
        else inline_expr_list(ic, s->as.return_stmt.values, (size_t)s->as.return_stmt.n_values, &pre, 1);
        for (size_t i = 0; i < pre.count; i++) sv_push(out, pre.items[i]);
        free(pre.items);
        sv_push(out, s);
        return;
    case STMT_IF: {
        s->as.if_stmt.arms[0].cond = inline_expr(ic, s->as.if_stmt.arms[0].cond, &pre, 0);
        s->as.if_stmt.arms[0].body = inline_block(ic, &s->as.if_stmt.arms[0].body);
        /* If any elseif arm needs hoisting, nest it in else_body so its cond
         * still runs only when prior arms fail. */
        for (size_t i = 1; i < s->as.if_stmt.narms; i++) {
            if (expr_will_inline(ic, s->as.if_stmt.arms[i].cond, 0)) {
                Stmt *sub = stmt_new(ic->pool, STMT_IF, s->as.if_stmt.arms[i].cond->line);
                sub->as.if_stmt.narms = s->as.if_stmt.narms - i;
                sub->as.if_stmt.arms = &s->as.if_stmt.arms[i];
                sub->as.if_stmt.has_else = s->as.if_stmt.has_else;
                sub->as.if_stmt.else_body = s->as.if_stmt.else_body;
                s->as.if_stmt.narms = i;
                StmtVec eb = {0};
                inline_stmt(ic, sub, &eb);
                s->as.if_stmt.has_else = 1;
                s->as.if_stmt.else_body = sv_to_block(ic->pool, &eb, s->as.if_stmt.else_body.end_line);
                goto if_done;
            }
            s->as.if_stmt.arms[i].body = inline_block(ic, &s->as.if_stmt.arms[i].body);
        }
        if (s->as.if_stmt.has_else) s->as.if_stmt.else_body = inline_block(ic, &s->as.if_stmt.else_body);
    if_done:
        for (size_t i = 0; i < pre.count; i++) sv_push(out, pre.items[i]);
        free(pre.items);
        sv_push(out, s);
        return;
    }
    case STMT_WHILE:
        s->as.while_stmt.body = inline_block(ic, &s->as.while_stmt.body);
        sv_push(out, s);
        return;
    case STMT_REPEAT:
        s->as.repeat.body = inline_block(ic, &s->as.repeat.body);
        sv_push(out, s);
        return;
    case STMT_DO:
        s->as.do_stmt.body = inline_block(ic, &s->as.do_stmt.body);
        sv_push(out, s);
        return;
    case STMT_FOR_NUM: {
        int sh = expr_will_inline(ic, s->as.for_num.stop, 0) ||
                 (s->as.for_num.step && expr_will_inline(ic, s->as.for_num.step, 0));
        s->as.for_num.start = inline_expr(ic, s->as.for_num.start, &pre, 0);
        if (sh) s->as.for_num.start = bind_temp(ic, s->as.for_num.start, &pre);
        int sth = s->as.for_num.step && expr_will_inline(ic, s->as.for_num.step, 0);
        s->as.for_num.stop = inline_expr(ic, s->as.for_num.stop, &pre, 0);
        if (sth) s->as.for_num.stop = bind_temp(ic, s->as.for_num.stop, &pre);
        if (s->as.for_num.step) s->as.for_num.step = inline_expr(ic, s->as.for_num.step, &pre, 0);
        s->as.for_num.body = inline_block(ic, &s->as.for_num.body);
        for (size_t i = 0; i < pre.count; i++) sv_push(out, pre.items[i]);
        free(pre.items);
        sv_push(out, s);
        return;
    }
    case STMT_FOR_GEN:
        s->as.for_gen.body = inline_block(ic, &s->as.for_gen.body);
        sv_push(out, s);
        return;
    default: sv_push(out, s); return;
    }
}

static Block inline_block(InlineCtx *ic, const Block *b) {
    StmtVec out = {0};
    for (size_t i = 0; i < b->count; i++) inline_stmt(ic, b->items[i], &out);
    return sv_to_block(ic->pool, &out, b->end_line);
}

/* ---------- Subclass dead-metatable folding ----------
 * After inlining `Base.new` into `Sub.new`:
 *   local e = setmetatable({...}, Base)
 *   e.k1 = v1; e.k2 = v2
 *   return setmetatable(e, Sub)
 * When Base and Sub are both plain tables (no __newindex / __metatable) and `e`
 * is never read before `return setmetatable(e, Sub)`, replace Base with Sub at
 * birth and return `e` directly so `Sub` gets a monomorphic layout and `born_meta`. */

typedef struct {
    int slot;
    int hit;
} LocalMention;
static void mention_visit(const Expr *e, void *ctx) {
    LocalMention *m = ctx;
    if (m->hit || !e) return;
    if (e->kind == EXPR_VAR && e->as.var.kind == VAR_LOCAL && e->as.var.idx == m->slot) {
        m->hit = 1;
        return;
    }
    for_each_subexpr(e, mention_visit, ctx);
}
static int expr_mentions_local(const Expr *e, int slot) {
    LocalMention m = {slot, 0};
    mention_visit(e, &m);
    return m.hit;
}

static int is_ctor_pure(CG *c, const ParseResult *pr, int fn_idx, const Expr *e) {
    if (!e) return 1;
    switch (e->kind) {
    case EXPR_NIL:
    case EXPR_TRUE:
    case EXPR_FALSE:
    case EXPR_INT:
    case EXPR_FLOAT:
    case EXPR_STRING: return 1;
    case EXPR_VAR:
        if (e->as.var.kind != VAR_LOCAL) return 0;
        if (fn_idx >= 0) return !pr->funcs.items[fn_idx]->captured || !pr->funcs.items[fn_idx]->captured[e->as.var.idx];
        return !pr->main_captured || !pr->main_captured[e->as.var.idx];
    case EXPR_TABLE:
        for (int i = 0; i < e->as.table_ctor.n_entries; i++) {
            const TableEntry *en = &e->as.table_ctor.entries[i];
            if (en->kind == TENT_POSITIONAL || !en->key || en->key->kind != EXPR_STRING) return 0;
            if (!is_ctor_pure(c, pr, fn_idx, en->value)) return 0;
        }
        return 1;
    case EXPR_CALL:
        if (is_frozen_setmeta_expr(c, e) && e->as.call.args[0]->kind == EXPR_TABLE &&
            e->as.call.args[1]->kind == EXPR_VAR &&
            (e->as.call.args[1]->as.var.kind == VAR_LOCAL || e->as.call.args[1]->as.var.kind == VAR_UPVAL) &&
            layout_meta_plain(c, e->as.call.args[1]))
            return is_ctor_pure(c, pr, fn_idx, e->as.call.args[0]);
        return 0;
    default: return 0;
    }
}

static int fold_subclass_meta(CG *c, const ParseResult *pr, NodePool *pool, Block *b, int fn_idx) {
    if (b->count < 2) return 0;
    const Stmt *ret = b->items[b->count - 1];
    if (ret->kind != STMT_RETURN || ret->as.return_stmt.n_values != 1) return 0;
    Expr *rval = ret->as.return_stmt.values[0];
    if (!is_frozen_setmeta_expr(c, rval)) return 0;
    Expr *arg0 = rval->as.call.args[0], *sub_mt = rval->as.call.args[1];
    if (arg0->kind != EXPR_VAR || arg0->as.var.kind != VAR_LOCAL) return 0;
    int eslot = arg0->as.var.idx;
    if (fn_idx >= 0 && pr->funcs.items[fn_idx]->captured && pr->funcs.items[fn_idx]->captured[eslot]) return 0;
    if (fn_idx < 0 && pr->main_captured && pr->main_captured[eslot]) return 0;
    if (sub_mt->kind != EXPR_VAR || (sub_mt->as.var.kind != VAR_LOCAL && sub_mt->as.var.kind != VAR_UPVAL)) return 0;
    if (!layout_meta_plain(c, sub_mt)) return 0;

    /* Find `local e = setmetatable({...}, Base)` immediately before field-init
     * assignments `e.<str> = <expr>` (no intervening reads of `e`). */
    size_t def_i = b->count;
    int can_merge = 1, seen_local = 0;
    for (size_t i = b->count - 1; i-- > 0;) {
        const Stmt *st = b->items[i];
        if (st->kind == STMT_LOCAL && st->as.local.n_names == 1 && st->as.local.n_values == 1 &&
            st->as.local.local_idxs[0] == eslot) {
            Expr *init = st->as.local.values[0];
            if (is_frozen_setmeta_expr(c, init) && init->as.call.args[0]->kind == EXPR_TABLE &&
                layout_meta_plain(c, init->as.call.args[1]))
                def_i = i;
            break;
        }
        /* Only allow assignments `e.<const_str> = <expr without e>` or pure
         * temporary locals that don't mention `e` or mutate `sub_mt`. */
        if (st->kind == STMT_ASSIGN) {
            if (seen_local) can_merge = 0;
            int ok = 1;
            for (int t = 0; t < st->as.assign.n_targets; t++) {
                const AssignTarget *at = &st->as.assign.targets[t];
                if (at->kind == TGT_INDEX && at->as.index.table->kind == EXPR_VAR &&
                    at->as.index.table->as.var.kind == VAR_LOCAL && at->as.index.table->as.var.idx == eslot &&
                    at->as.index.key->kind == EXPR_STRING)
                    continue;
                ok = 0;
                break;
            }
            for (int v = 0; v < st->as.assign.n_values && ok; v++)
                if (expr_mentions_local(st->as.assign.values[v], eslot)) ok = 0;
            if (!ok) return 0;
            if (st->as.assign.n_targets != st->as.assign.n_values) can_merge = 0;
            else
                for (int v = 0; v < st->as.assign.n_values; v++)
                    if (st->as.assign.values[v]->kind == EXPR_NIL ||
                        (st->as.assign.n_targets > 1 && v + 1 == st->as.assign.n_values &&
                         is_multival_tail(st->as.assign.values[v])))
                        can_merge = 0;
        } else if (st->kind == STMT_LOCAL) {
            seen_local = 1;
            if (st->as.local.attribs) can_merge = 0;
            for (int v = 0; v < st->as.local.n_values; v++)
                if (expr_mentions_local(st->as.local.values[v], eslot)) return 0;
        } else {
            return 0;
        }
    }
    if (def_i >= b->count) return 0;
    Expr *init = b->items[def_i]->as.local.values[0];
    Expr *tab = init->as.call.args[0];
    init->as.call.args[1] = sub_mt;
    ret->as.return_stmt.values[0] = arg0;

    /* If all original constructor entries are pure, merge post-ctor `e.k = v`
     * field initializers directly into `{...}` (moving intervening temp locals
     * ahead of the ctor) so subclass fields like `cooldown` / `ttl` join the
     * layout and overwritten pure base fields (e.g. `vel = vec(0, 0)`) vanish. */
    if (can_merge && is_ctor_pure(c, pr, fn_idx, tab)) {
        TableEntry entries[32];
        int ne = tab->as.table_ctor.n_entries;
        if (ne <= 30) {
            memcpy(entries, tab->as.table_ctor.entries, sizeof(TableEntry) * (size_t)ne);
            int overflow = 0;
            for (size_t i = def_i + 1; i + 1 < b->count && !overflow; i++) {
                const Stmt *st = b->items[i];
                if (st->kind != STMT_ASSIGN) continue;
                for (int t = 0; t < st->as.assign.n_targets; t++) {
                    Expr *k = st->as.assign.targets[t].as.index.key;
                    Expr *v = st->as.assign.values[t];
                    /* Remove earlier pure entry with the same key (preserves order). */
                    for (int j = 0; j < ne; j++) {
                        if (entries[j].key->as.s.len == k->as.s.len &&
                            memcmp(entries[j].key->as.s.bytes, k->as.s.bytes, k->as.s.len) == 0) {
                            memmove(&entries[j], &entries[j + 1], sizeof(TableEntry) * (size_t)(ne - 1 - j));
                            ne--;
                            break;
                        }
                    }
                    if (ne >= 30) {
                        overflow = 1;
                        break;
                    }
                    entries[ne++] = (TableEntry){.kind = TENT_KEY_EXPR, .key = k, .value = v};
                }
            }
            if (!overflow) {
                tab->as.table_ctor.entries = node_pool_alloc(pool, sizeof(TableEntry) * (size_t)ne);
                memcpy(tab->as.table_ctor.entries, entries, sizeof(TableEntry) * (size_t)ne);
                tab->as.table_ctor.n_entries = ne;
                StmtVec nv = {0};
                for (size_t i = 0; i < def_i; i++) sv_push(&nv, b->items[i]);
                for (size_t i = def_i + 1; i + 1 < b->count; i++)
                    if (b->items[i]->kind == STMT_LOCAL) sv_push(&nv, b->items[i]);
                sv_push(&nv, b->items[def_i]);
                sv_push(&nv, b->items[b->count - 1]);
                *b = sv_to_block(pool, &nv, b->end_line);
            }
        }
    }
    return 1;
}

/* ---------- Public pass entry ---------- */

int ast_inline_pass(CG *c, ParseResult *pr, NodePool *pool) {
    size_t nf = pr->funcs.count;
    if (nf && !c->inlined_fn) c->inlined_fn = xcalloc(nf, 1);
    int total = 0;
    /* Run subclass dead-metatable folding first on the already-analyzed AST
     * so newly inlined upvalues are present in c->lay. */
    for (size_t i = 0; i < nf; i++) {
        c->cur_func_idx = (int)i;
        total += fold_subclass_meta(c, pr, pool, &pr->funcs.items[i]->body, (int)i);
    }
    CalleeInfo *infos = nf ? xcalloc(nf, sizeof *infos) : NULL;
    int any_eligible = 0;
    for (size_t i = 0; i < nf; i++) {
        c->cur_func_idx = (int)i;
        infos[i] = analyze_callee(c, pr->funcs.items[i]);
        if (infos[i].eligible) any_eligible = 1;
    }
    if (any_eligible) {
        /* Inline into user functions first (bottom-up), then into main. */
        for (size_t i = 0; i < nf; i++) {
            LuaFunc *fn = pr->funcs.items[i];
            c->cur_func_idx = (int)i;
            c->cur_n_locals = fn->n_locals;
            c->cur_n_params = fn->n_params;
            c->cur_func_slot = c->bind_slot ? c->bind_slot[i] : NULL;
            c->cur_upval_func = c->bind_upval ? c->bind_upval[i] : NULL;
            InlineCtx ic = {.c = c, .pr = pr, .pool = pool, .infos = infos, .caller_fn = (int)i, .budget = 48};
            fn->body = inline_block(&ic, &fn->body);
            total += ic.inlined_count;
        }
        {
            c->cur_func_idx = -1;
            c->cur_n_locals = pr->main_n_locals;
            c->cur_n_params = 0;
            c->cur_func_slot = c->main_slot_func;
            c->cur_upval_func = NULL;
            InlineCtx ic = {.c = c, .pr = pr, .pool = pool, .infos = infos, .caller_fn = -1, .budget = 96};
            pr->main_body = inline_block(&ic, &pr->main_body);
            total += ic.inlined_count;
        }
    }
    c->cur_func_idx = -1;
    c->cur_func_slot = NULL;
    c->cur_upval_func = NULL;
    free(infos);
    return total;
}

/* ---------- Step 4.2: Intra-procedural Scalar Replacement (SROA) ----------
 * Replaces non-escaping local tables constructed by `{k1=e1, ...}` or
 * `setmetatable({k1=e1, ...}, mt)` (including reassigned loop accumulators and
 * definite-init `if/else` results) with raw scalar locals `v__k1 .. v__kn`. */

#define SROA_MAX_FIELDS 8

typedef struct {
    int bad;
    int n_defs;
    int has_read;
    int n_keys;
    const char *key[SROA_MAX_FIELDS];
    size_t klen[SROA_MAX_FIELDS];
    int field_slot[SROA_MAX_FIELDS];
} SroaSlot;

static int sroa_expr_non_nil(CG *c, const Expr *e) {
    if (!e) return 0;
    switch (e->kind) {
    case EXPR_INT:
    case EXPR_FLOAT:
    case EXPR_TRUE:
    case EXPR_FALSE:
    case EXPR_STRING:
    case EXPR_TABLE:
    case EXPR_FUNCTION: return 1;
    case EXPR_UNOP: return 1; /* -x, not x, #x, ~x always return non-nil or throw */
    case EXPR_BINOP:
        if (e->as.binop.op == BIN_AND || e->as.binop.op == BIN_OR)
            return sroa_expr_non_nil(c, e->as.binop.lhs) && sroa_expr_non_nil(c, e->as.binop.rhs);
        return 1; /* arithmetic, bitwise, compare, concat always return non-nil or throw */
    case EXPR_CALL:
        if (is_frozen_setmeta_expr(c, e)) return 1;
        break;
    default: break;
    }
    return layout_expr_non_nil(c, e);
}

/* If `e` is a valid SROA table constructor (`{k1=e1,...}` or frozen
 * `setmetatable({k1=e1,...}, mt)` with side-effect-free table-only `mt` and
 * non-nil values), return the underlying EXPR_TABLE; else NULL. */
static const Expr *sroa_ctor(CG *c, const Expr *e) {
    if (!e) return NULL;
    const Expr *tbl = NULL;
    if (e->kind == EXPR_TABLE) {
        tbl = e;
    } else if (is_frozen_setmeta_expr(c, e)) {
        const Expr *a0 = e->as.call.args[0], *mt = e->as.call.args[1];
        if (a0->kind != EXPR_TABLE) return NULL;
        if (mt->kind != EXPR_VAR || (mt->as.var.kind != VAR_LOCAL && mt->as.var.kind != VAR_UPVAL)) return NULL;
        if (!layout_is_table_only(c, mt)) return NULL;
        tbl = a0;
    } else {
        return NULL;
    }
    int ne = tbl->as.table_ctor.n_entries;
    if (ne < 1 || ne > SROA_MAX_FIELDS) return NULL;
    for (int i = 0; i < ne; i++) {
        const TableEntry *en = &tbl->as.table_ctor.entries[i];
        if (en->kind != TENT_KEY_EXPR || !en->key || en->key->kind != EXPR_STRING) return NULL;
        for (int j = 0; j < i; j++) {
            const Expr *kj = tbl->as.table_ctor.entries[j].key;
            if (kj->as.s.len == en->key->as.s.len && memcmp(kj->as.s.bytes, en->key->as.s.bytes, kj->as.s.len) == 0)
                return NULL;
        }
        if (!sroa_expr_non_nil(c, en->value)) return NULL;
    }
    return tbl;
}

static int sroa_find_key(const SroaSlot *sl, const char *k, size_t len) {
    for (int i = 0; i < sl->n_keys; i++)
        if (sl->klen[i] == len && memcmp(sl->key[i], k, len) == 0) return i;
    return -1;
}

static int sroa_record_ctor(SroaSlot *sl, const Expr *tbl) {
    int ne = tbl->as.table_ctor.n_entries;
    if (sl->n_defs == 0) {
        sl->n_keys = ne;
        for (int i = 0; i < ne; i++) {
            sl->key[i] = tbl->as.table_ctor.entries[i].key->as.s.bytes;
            sl->klen[i] = tbl->as.table_ctor.entries[i].key->as.s.len;
        }
    } else {
        if (sl->n_keys != ne) return 0;
        for (int i = 0; i < ne; i++) {
            const Expr *ek = tbl->as.table_ctor.entries[i].key;
            if (sroa_find_key(sl, ek->as.s.bytes, ek->as.s.len) < 0) return 0;
        }
    }
    sl->n_defs++;
    return 1;
}

typedef struct {
    CG *c;
    SroaSlot *slots;
    int n_locals;
} SroaScan;

static void sroa_scan_expr(SroaScan *sc, const Expr *e);
static void sroa_scan_block(SroaScan *sc, const Block *b);

static void sroa_scan_expr(SroaScan *sc, const Expr *e) {
    if (!e) return;
    if (e->kind == EXPR_INDEX && e->as.index.table->kind == EXPR_VAR && e->as.index.table->as.var.kind == VAR_LOCAL &&
        e->as.index.key->kind == EXPR_STRING) {
        int s = e->as.index.table->as.var.idx;
        if (s >= 0 && s < sc->n_locals) {
            sc->slots[s].has_read = 1;
            return; /* field read verified against key set after scan */
        }
    }
    if (e->kind == EXPR_VAR && e->as.var.kind == VAR_LOCAL) {
        int s = e->as.var.idx;
        if (s >= 0 && s < sc->n_locals) sc->slots[s].bad = 1; /* bare escape! */
        return;
    }
    switch (e->kind) {
    case EXPR_CALL:
        sroa_scan_expr(sc, e->as.call.callee);
        for (size_t i = 0; i < e->as.call.nargs; i++) sroa_scan_expr(sc, e->as.call.args[i]);
        break;
    case EXPR_METHOD_CALL:
        sroa_scan_expr(sc, e->as.method_call.recv);
        for (size_t i = 0; i < e->as.method_call.nargs; i++) sroa_scan_expr(sc, e->as.method_call.args[i]);
        break;
    case EXPR_BINOP:
        sroa_scan_expr(sc, e->as.binop.lhs);
        sroa_scan_expr(sc, e->as.binop.rhs);
        break;
    case EXPR_UNOP: sroa_scan_expr(sc, e->as.unop.operand); break;
    case EXPR_INDEX:
        sroa_scan_expr(sc, e->as.index.table);
        sroa_scan_expr(sc, e->as.index.key);
        break;
    case EXPR_TABLE:
        for (int i = 0; i < e->as.table_ctor.n_entries; i++) {
            sroa_scan_expr(sc, e->as.table_ctor.entries[i].key);
            sroa_scan_expr(sc, e->as.table_ctor.entries[i].value);
        }
        break;
    case EXPR_VARARG: sroa_scan_expr(sc, e->as.vararg.tab); break;
    default: break;
    }
}

/* Check if `ifs` definitely initializes `slot` with a ctor in every branch
 * without mentioning `slot` beforehand. */
static int if_def_inits_slot(CG *c, const Stmt *ifs, int slot) {
    if (!ifs || ifs->kind != STMT_IF || !ifs->as.if_stmt.has_else) return 0;
    for (size_t i = 0; i < ifs->as.if_stmt.narms; i++) {
        if (expr_mentions_local(ifs->as.if_stmt.arms[i].cond, slot)) return 0;
        const Block *ab = &ifs->as.if_stmt.arms[i].body;
        if (ab->count == 0) return 0;
        for (size_t j = 0; j + 1 < ab->count; j++) {
            const Stmt *st = ab->items[j];
            if (st->kind == STMT_LOCAL) {
                for (int v = 0; v < st->as.local.n_values; v++)
                    if (expr_mentions_local(st->as.local.values[v], slot)) return 0;
            } else {
                return 0;
            }
        }
        const Stmt *last = ab->items[ab->count - 1];
        if (last->kind != STMT_ASSIGN || last->as.assign.n_targets != 1 || last->as.assign.n_values != 1 ||
            last->as.assign.targets[0].kind != TGT_VAR || last->as.assign.targets[0].as.var.kind != VAR_LOCAL ||
            last->as.assign.targets[0].as.var.idx != slot || !sroa_ctor(c, last->as.assign.values[0]) ||
            expr_mentions_local(last->as.assign.values[0], slot))
            return 0;
    }
    const Block *eb = &ifs->as.if_stmt.else_body;
    if (eb->count == 0) return 0;
    for (size_t j = 0; j + 1 < eb->count; j++) {
        const Stmt *st = eb->items[j];
        if (st->kind == STMT_LOCAL) {
            for (int v = 0; v < st->as.local.n_values; v++)
                if (expr_mentions_local(st->as.local.values[v], slot)) return 0;
        } else {
            return 0;
        }
    }
    const Stmt *last = eb->items[eb->count - 1];
    return last->kind == STMT_ASSIGN && last->as.assign.n_targets == 1 && last->as.assign.n_values == 1 &&
           last->as.assign.targets[0].kind == TGT_VAR && last->as.assign.targets[0].as.var.kind == VAR_LOCAL &&
           last->as.assign.targets[0].as.var.idx == slot && sroa_ctor(c, last->as.assign.values[0]) != NULL &&
           !expr_mentions_local(last->as.assign.values[0], slot);
}

static void sroa_scan_ctor_vals(SroaScan *sc, const Expr *tbl) {
    for (int i = 0; i < tbl->as.table_ctor.n_entries; i++) sroa_scan_expr(sc, tbl->as.table_ctor.entries[i].value);
}

static void sroa_scan_block(SroaScan *sc, const Block *b) {
    for (size_t i = 0; i < b->count; i++) {
        const Stmt *s = b->items[i];
        switch (s->kind) {
        case STMT_LOCAL:
            if (s->as.local.n_names == 1 && !s->as.local.attribs) {
                int sl = s->as.local.local_idxs[0];
                if (s->as.local.n_values == 1) {
                    const Expr *tbl = sroa_ctor(sc->c, s->as.local.values[0]);
                    if (tbl && !sc->slots[sl].bad && sroa_record_ctor(&sc->slots[sl], tbl)) {
                        sroa_scan_ctor_vals(sc, tbl);
                        break;
                    }
                    sc->slots[sl].bad = 1;
                    sroa_scan_expr(sc, s->as.local.values[0]);
                    break;
                }
                if (s->as.local.n_values == 0 && i + 1 < b->count && if_def_inits_slot(sc->c, b->items[i + 1], sl))
                    break;
                sc->slots[sl].bad = 1;
                break;
            }
            for (int j = 0; j < s->as.local.n_names; j++) sc->slots[s->as.local.local_idxs[j]].bad = 1;
            for (int j = 0; j < s->as.local.n_values; j++) sroa_scan_expr(sc, s->as.local.values[j]);
            break;
        case STMT_ASSIGN: {
            int nt = s->as.assign.n_targets, nv = s->as.assign.n_values;
            if (nt == 1 && nv == 1 && s->as.assign.targets[0].kind == TGT_VAR &&
                s->as.assign.targets[0].as.var.kind == VAR_LOCAL) {
                int sl = s->as.assign.targets[0].as.var.idx;
                const Expr *tbl = sroa_ctor(sc->c, s->as.assign.values[0]);
                if (tbl && !sc->slots[sl].bad && sroa_record_ctor(&sc->slots[sl], tbl)) {
                    sroa_scan_ctor_vals(sc, tbl);
                    break;
                }
                sc->slots[sl].bad = 1;
                sroa_scan_expr(sc, s->as.assign.values[0]);
                break;
            }
            int exact_vals = nt == nv && (nv == 0 || !is_multival_tail(s->as.assign.values[nv - 1]));
            for (int j = 0; j < nt; j++) {
                const AssignTarget *at = &s->as.assign.targets[j];
                if (at->kind == TGT_VAR) {
                    if (at->as.var.kind == VAR_LOCAL) sc->slots[at->as.var.idx].bad = 1;
                } else if (at->as.index.table->kind == EXPR_VAR && at->as.index.table->as.var.kind == VAR_LOCAL &&
                           at->as.index.key->kind == EXPR_STRING && exact_vals &&
                           sroa_expr_non_nil(sc->c, s->as.assign.values[j])) {
                    /* Field write verified against key set in pass 2. */
                } else {
                    sroa_scan_expr(sc, at->as.index.table);
                    sroa_scan_expr(sc, at->as.index.key);
                }
            }
            for (int j = 0; j < nv; j++) sroa_scan_expr(sc, s->as.assign.values[j]);
            break;
        }
        case STMT_EXPR: sroa_scan_expr(sc, s->as.expr_stmt.expr); break;
        case STMT_RETURN:
            for (int j = 0; j < s->as.return_stmt.n_values; j++) sroa_scan_expr(sc, s->as.return_stmt.values[j]);
            break;
        case STMT_IF:
            for (size_t j = 0; j < s->as.if_stmt.narms; j++) {
                sroa_scan_expr(sc, s->as.if_stmt.arms[j].cond);
                sroa_scan_block(sc, &s->as.if_stmt.arms[j].body);
            }
            if (s->as.if_stmt.has_else) sroa_scan_block(sc, &s->as.if_stmt.else_body);
            break;
        case STMT_WHILE:
            sroa_scan_expr(sc, s->as.while_stmt.cond);
            sroa_scan_block(sc, &s->as.while_stmt.body);
            break;
        case STMT_REPEAT:
            sroa_scan_block(sc, &s->as.repeat.body);
            sroa_scan_expr(sc, s->as.repeat.cond);
            break;
        case STMT_DO: sroa_scan_block(sc, &s->as.do_stmt.body); break;
        case STMT_FOR_NUM:
            sc->slots[s->as.for_num.local_idx].bad = 1;
            sroa_scan_expr(sc, s->as.for_num.start);
            sroa_scan_expr(sc, s->as.for_num.stop);
            sroa_scan_expr(sc, s->as.for_num.step);
            sroa_scan_block(sc, &s->as.for_num.body);
            break;
        case STMT_FOR_GEN:
            for (int j = 0; j < s->as.for_gen.n_names; j++) sc->slots[s->as.for_gen.local_idxs[j]].bad = 1;
            for (int j = 0; j < s->as.for_gen.n_exprs; j++) sroa_scan_expr(sc, s->as.for_gen.exprs[j]);
            sroa_scan_block(sc, &s->as.for_gen.body);
            break;
        case STMT_LOCAL_FUNC: sc->slots[s->as.local_func.local_idx].bad = 1; break;
        case STMT_GLOBAL:
            for (int j = 0; j < s->as.global_decl.n_values; j++) sroa_scan_expr(sc, s->as.global_decl.values[j]);
            break;
        default: break;
        }
    }
}

/* Second verification pass: disqualify any candidate whose field read/write
 * references a key NOT in its constructor key set. */
static void sroa_verify_expr(const Expr *e, void *ctx) {
    SroaScan *sc = ctx;
    if (!e) return;
    if (e->kind == EXPR_INDEX && e->as.index.table->kind == EXPR_VAR && e->as.index.table->as.var.kind == VAR_LOCAL &&
        e->as.index.key->kind == EXPR_STRING) {
        int s = e->as.index.table->as.var.idx;
        if (s >= 0 && s < sc->n_locals && !sc->slots[s].bad && sc->slots[s].n_defs > 0) {
            if (sroa_find_key(&sc->slots[s], e->as.index.key->as.s.bytes, e->as.index.key->as.s.len) < 0)
                sc->slots[s].bad = 1;
            return;
        }
    }
    for_each_subexpr(e, sroa_verify_expr, ctx);
}
static void sroa_verify_stmt(const Stmt *s, void *ctx) {
    SroaScan *sc = ctx;
    if (s->kind == STMT_ASSIGN) {
        for (int j = 0; j < s->as.assign.n_targets; j++) {
            const AssignTarget *at = &s->as.assign.targets[j];
            if (at->kind == TGT_INDEX && at->as.index.table->kind == EXPR_VAR &&
                at->as.index.table->as.var.kind == VAR_LOCAL && at->as.index.key->kind == EXPR_STRING) {
                int sl = at->as.index.table->as.var.idx;
                if (sl >= 0 && sl < sc->n_locals && !sc->slots[sl].bad && sc->slots[sl].n_defs > 0) {
                    if (sroa_find_key(&sc->slots[sl], at->as.index.key->as.s.bytes, at->as.index.key->as.s.len) < 0)
                        sc->slots[sl].bad = 1;
                }
            }
        }
    }
    for_each_own_expr(s, sroa_verify_expr, sc);
}

/* Rewrite expressions and statements for all surviving SROA candidates. */
typedef struct {
    NodePool *pool;
    const SroaSlot *slots;
    int n_orig;
} SroaRw;

static Expr *sroa_rw_expr(const SroaRw *rw, Expr *e);
static void sroa_rw_block(const SroaRw *rw, Block *b);

static Expr *sroa_rw_expr(const SroaRw *rw, Expr *e) {
    if (!e) return NULL;
    if (e->kind == EXPR_INDEX && e->as.index.table->kind == EXPR_VAR && e->as.index.table->as.var.kind == VAR_LOCAL &&
        e->as.index.key->kind == EXPR_STRING) {
        int s = e->as.index.table->as.var.idx;
        if (s >= 0 && s < rw->n_orig && !rw->slots[s].bad && rw->slots[s].n_defs > 0 && rw->slots[s].has_read) {
            int k = sroa_find_key(&rw->slots[s], e->as.index.key->as.s.bytes, e->as.index.key->as.s.len);
            if (k >= 0) return make_local_ref(rw->pool, rw->slots[s].field_slot[k], "_sr", e->line);
        }
    }
    switch (e->kind) {
    case EXPR_CALL:
        e->as.call.callee = sroa_rw_expr(rw, e->as.call.callee);
        for (size_t i = 0; i < e->as.call.nargs; i++) e->as.call.args[i] = sroa_rw_expr(rw, e->as.call.args[i]);
        break;
    case EXPR_METHOD_CALL:
        e->as.method_call.recv = sroa_rw_expr(rw, e->as.method_call.recv);
        for (size_t i = 0; i < e->as.method_call.nargs; i++)
            e->as.method_call.args[i] = sroa_rw_expr(rw, e->as.method_call.args[i]);
        break;
    case EXPR_BINOP:
        e->as.binop.lhs = sroa_rw_expr(rw, e->as.binop.lhs);
        e->as.binop.rhs = sroa_rw_expr(rw, e->as.binop.rhs);
        break;
    case EXPR_UNOP: e->as.unop.operand = sroa_rw_expr(rw, e->as.unop.operand); break;
    case EXPR_INDEX:
        e->as.index.table = sroa_rw_expr(rw, e->as.index.table);
        e->as.index.key = sroa_rw_expr(rw, e->as.index.key);
        break;
    case EXPR_TABLE:
        for (int i = 0; i < e->as.table_ctor.n_entries; i++) {
            e->as.table_ctor.entries[i].key = sroa_rw_expr(rw, e->as.table_ctor.entries[i].key);
            e->as.table_ctor.entries[i].value = sroa_rw_expr(rw, e->as.table_ctor.entries[i].value);
        }
        break;
    case EXPR_VARARG: e->as.vararg.tab = sroa_rw_expr(rw, e->as.vararg.tab); break;
    default: break;
    }
    return e;
}

static void sroa_rw_block(const SroaRw *rw, Block *b) {
    for (size_t i = 0; i < b->count; i++) {
        Stmt *s = b->items[i];
        switch (s->kind) {
        case STMT_LOCAL:
            if (s->as.local.n_names == 1) {
                int sl = s->as.local.local_idxs[0];
                if (sl >= 0 && sl < rw->n_orig && !rw->slots[sl].bad && rw->slots[sl].n_defs > 0 &&
                    rw->slots[sl].has_read) {
                    const SroaSlot *ss = &rw->slots[sl];
                    int nk = ss->n_keys;
                    s->as.local.n_names = nk;
                    s->as.local.local_idxs = node_pool_alloc(rw->pool, sizeof(int) * (size_t)nk);
                    if (s->as.local.n_values == 1) {
                        Expr *v = s->as.local.values[0];
                        Expr *tbl = v->kind == EXPR_TABLE ? v : v->as.call.args[0];
                        s->as.local.n_values = nk;
                        s->as.local.values = node_pool_alloc(rw->pool, sizeof(Expr *) * (size_t)nk);
                        for (int j = 0; j < nk; j++) {
                            const TableEntry *en = &tbl->as.table_ctor.entries[j];
                            int k = sroa_find_key(ss, en->key->as.s.bytes, en->key->as.s.len);
                            s->as.local.local_idxs[j] = ss->field_slot[k];
                            Expr *ev = sroa_rw_expr(rw, en->value);
                            if (j + 1 == nk && is_multival_tail(ev)) ev->paren = 1;
                            s->as.local.values[j] = ev;
                        }
                    } else {
                        for (int j = 0; j < nk; j++) s->as.local.local_idxs[j] = ss->field_slot[j];
                    }
                    break;
                }
            }
            for (int j = 0; j < s->as.local.n_values; j++) s->as.local.values[j] = sroa_rw_expr(rw, s->as.local.values[j]);
            break;
        case STMT_ASSIGN:
            if (s->as.assign.n_targets == 1 && s->as.assign.n_values == 1 &&
                s->as.assign.targets[0].kind == TGT_VAR && s->as.assign.targets[0].as.var.kind == VAR_LOCAL) {
                int sl = s->as.assign.targets[0].as.var.idx;
                if (sl >= 0 && sl < rw->n_orig && !rw->slots[sl].bad && rw->slots[sl].n_defs > 0 &&
                    rw->slots[sl].has_read) {
                    const SroaSlot *ss = &rw->slots[sl];
                    int nk = ss->n_keys;
                    Expr *v = s->as.assign.values[0];
                    Expr *tbl = v->kind == EXPR_TABLE ? v : v->as.call.args[0];
                    s->as.assign.n_targets = nk;
                    s->as.assign.n_values = nk;
                    s->as.assign.targets = node_pool_alloc(rw->pool, sizeof(AssignTarget) * (size_t)nk);
                    s->as.assign.values = node_pool_alloc(rw->pool, sizeof(Expr *) * (size_t)nk);
                    for (int j = 0; j < nk; j++) {
                        const TableEntry *en = &tbl->as.table_ctor.entries[j];
                        int k = sroa_find_key(ss, en->key->as.s.bytes, en->key->as.s.len);
                        s->as.assign.targets[j] = (AssignTarget){.kind = TGT_VAR, .as.var = {VAR_LOCAL, ss->field_slot[k]}};
                        Expr *ev = sroa_rw_expr(rw, en->value);
                        if (j + 1 == nk && is_multival_tail(ev)) ev->paren = 1;
                        s->as.assign.values[j] = ev;
                    }
                    break;
                }
            }
            for (int j = 0; j < s->as.assign.n_targets; j++) {
                AssignTarget *at = &s->as.assign.targets[j];
                if (at->kind == TGT_INDEX && at->as.index.table->kind == EXPR_VAR &&
                    at->as.index.table->as.var.kind == VAR_LOCAL && at->as.index.key->kind == EXPR_STRING) {
                    int sl = at->as.index.table->as.var.idx;
                    if (sl >= 0 && sl < rw->n_orig && !rw->slots[sl].bad && rw->slots[sl].n_defs > 0 &&
                        rw->slots[sl].has_read) {
                        int k = sroa_find_key(&rw->slots[sl], at->as.index.key->as.s.bytes, at->as.index.key->as.s.len);
                        if (k >= 0) {
                            *at = (AssignTarget){.kind = TGT_VAR, .as.var = {VAR_LOCAL, rw->slots[sl].field_slot[k]}};
                            continue;
                        }
                    }
                }
                if (at->kind == TGT_INDEX) {
                    at->as.index.table = sroa_rw_expr(rw, at->as.index.table);
                    at->as.index.key = sroa_rw_expr(rw, at->as.index.key);
                }
            }
            for (int j = 0; j < s->as.assign.n_values; j++)
                s->as.assign.values[j] = sroa_rw_expr(rw, s->as.assign.values[j]);
            break;
        case STMT_EXPR: s->as.expr_stmt.expr = sroa_rw_expr(rw, s->as.expr_stmt.expr); break;
        case STMT_RETURN:
            for (int j = 0; j < s->as.return_stmt.n_values; j++)
                s->as.return_stmt.values[j] = sroa_rw_expr(rw, s->as.return_stmt.values[j]);
            break;
        case STMT_IF:
            for (size_t j = 0; j < s->as.if_stmt.narms; j++) {
                s->as.if_stmt.arms[j].cond = sroa_rw_expr(rw, s->as.if_stmt.arms[j].cond);
                sroa_rw_block(rw, &s->as.if_stmt.arms[j].body);
            }
            if (s->as.if_stmt.has_else) sroa_rw_block(rw, &s->as.if_stmt.else_body);
            break;
        case STMT_WHILE:
            s->as.while_stmt.cond = sroa_rw_expr(rw, s->as.while_stmt.cond);
            sroa_rw_block(rw, &s->as.while_stmt.body);
            break;
        case STMT_REPEAT:
            sroa_rw_block(rw, &s->as.repeat.body);
            s->as.repeat.cond = sroa_rw_expr(rw, s->as.repeat.cond);
            break;
        case STMT_DO: sroa_rw_block(rw, &s->as.do_stmt.body); break;
        case STMT_FOR_NUM:
            s->as.for_num.start = sroa_rw_expr(rw, s->as.for_num.start);
            s->as.for_num.stop = sroa_rw_expr(rw, s->as.for_num.stop);
            s->as.for_num.step = sroa_rw_expr(rw, s->as.for_num.step);
            sroa_rw_block(rw, &s->as.for_num.body);
            break;
        case STMT_FOR_GEN:
            for (int j = 0; j < s->as.for_gen.n_exprs; j++)
                s->as.for_gen.exprs[j] = sroa_rw_expr(rw, s->as.for_gen.exprs[j]);
            sroa_rw_block(rw, &s->as.for_gen.body);
            break;
        case STMT_GLOBAL:
            for (int j = 0; j < s->as.global_decl.n_values; j++)
                s->as.global_decl.values[j] = sroa_rw_expr(rw, s->as.global_decl.values[j]);
            break;
        default: break;
        }
    }
}

static int sroa_scope(CG *c, ParseResult *pr, NodePool *pool, int fn_idx, Block *body) {
    int n_loc = fn_idx < 0 ? pr->main_n_locals : pr->funcs.items[fn_idx]->n_locals;
    int n_par = fn_idx < 0 ? 0 : pr->funcs.items[fn_idx]->n_params;
    const unsigned char *cap = fn_idx < 0 ? pr->main_captured : pr->funcs.items[fn_idx]->captured;
    if (n_loc <= n_par) return 0;
    c->cur_func_idx = fn_idx;
    SroaSlot *slots = xcalloc((size_t)n_loc, sizeof *slots);
    for (int i = 0; i < n_loc; i++)
        if (i < n_par || (cap && cap[i])) slots[i].bad = 1;
    SroaScan sc = {c, slots, n_loc};
    sroa_scan_block(&sc, body);
    walk_stmts(body, sroa_verify_stmt, &sc);
    int replaced = 0;
    for (int i = 0; i < n_loc; i++) {
        if (slots[i].bad || slots[i].n_defs == 0 || !slots[i].has_read) continue;
        int line = (fn_idx < 0 ? (pr->main_decls ? pr->main_decls[i].line : 0)
                               : (pr->funcs.items[fn_idx]->decls ? pr->funcs.items[fn_idx]->decls[i].line : 0));
        for (int k = 0; k < slots[i].n_keys; k++)
            slots[i].field_slot[k] = scope_add_local(pr, pool, fn_idx, "_sr", line);
        replaced++;
    }
    if (replaced) {
        SroaRw rw = {pool, slots, n_loc};
        sroa_rw_block(&rw, body);
    }
    free(slots);
    return replaced;
}

int ast_sroa_pass(CG *c, ParseResult *pr, NodePool *pool) {
    int total = 0;
    for (size_t i = 0; i < pr->funcs.count; i++) total += sroa_scope(c, pr, pool, (int)i, &pr->funcs.items[i]->body);
    total += sroa_scope(c, pr, pool, -1, &pr->main_body);
    c->cur_func_idx = -1;
    return total;
}
