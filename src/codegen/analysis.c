/* What codegen works out about a function body before emitting it: the
 * int / float / maybe-typed slot analyses, how many
 * lowering temporaries it needs, the function-binding maps behind direct
 * calls, and whole-program signature inference. */
#include "internal.h"

typedef struct {
    ExprVisit fn;
    void *ctx;
} ExprWalk;
static void walk_own_exprs(const Stmt *s, void *walk) {
    const ExprWalk *w = walk;
    for_each_own_expr(s, w->fn, w->ctx);
}

/* Call fn on every expression the statements of b evaluate, nested blocks
 * included. fn sees the roots; it recurses into sub-expressions itself. */
static void walk_block_exprs(const Block *b, ExprVisit fn, void *ctx) {
    ExprWalk w = {fn, ctx};
    walk_stmts(b, walk_own_exprs, &w);
}

/* ----- integer specialization (opt >= 1) ----- */

/* Is this slot a local proven to hold only integers (declared as i64)? */
int slot_is_int(const CG *c, int slot) {
    if (!c->opt_int || !c->cur_is_int) return 0;
    if (slot < 0 || slot >= c->cur_n_locals) return 0;
    return c->cur_is_int[slot] || (c->fview && c->fview[slot] == FV_INT);
}

const Expr *int_range_quotient(const Expr *e) {
    if (e->kind != EXPR_BINOP || e->as.binop.op != BIN_DIV) return NULL;
    const Expr *k = e->as.binop.rhs;
    double v = k->kind == EXPR_INT ? (double)k->as.i_val : k->kind == EXPR_FLOAT ? k->as.f_val
                                                                                 : 0.0;
    return v >= 2.0 || v <= -2.0 ? e->as.binop.lhs : NULL; /* NaN compares false */
}

/* True iff `e` provably evaluates to a Lua integer and can be emitted as a
 * raw i64 via emit_int_expr. Conservative: only integer literals, i64 locals,
 * and integer-closed arithmetic over those. `/` and `^` are always float; `<<`
 * `>>` have non-trivial Lua semantics so are left to the generic path. */
int expr_is_int(CG *c, const Expr *e) {
    if (!c->opt_int) return 0;
    switch (e->kind) {
    case EXPR_INT: return 1;
    case EXPR_VAR:
        if (e->as.var.kind == VAR_UPVAL) return upval_is_ibox(c, e->as.var.idx);
        return e->as.var.kind == VAR_LOCAL && (slot_is_int(c, e->as.var.idx) || slot_is_ibox(c, e->as.var.idx));
    case EXPR_BINOP:
        switch (e->as.binop.op) {
        case BIN_ADD:
        case BIN_SUB:
        case BIN_MUL:
        case BIN_FDIV:
        case BIN_MOD:
        case BIN_BAND:
        case BIN_BOR:
        case BIN_BXOR:
            return expr_is_int(c, e->as.binop.lhs) && expr_is_int(c, e->as.binop.rhs);
        default: return 0;
        }
    case EXPR_UNOP:
        if (e->as.unop.op == UN_LEN) return layout_len_raw(c, e); /* no __len: the raw length */
        return (e->as.unop.op == UN_NEG || e->as.unop.op == UN_BNOT) && expr_is_int(c, e->as.unop.operand);
    case EXPR_CALL:
        if (math_call_type(c, e) == NT_INT) return 1;
        /* fall through */
    case EXPR_METHOD_CALL: {
        /* A direct call (or specialized clone) to an int-returning function
         * yields a raw i64. */
        const LuaFunc *K = direct_call_target(c, e);
        return K && direct_call_ret_ty(c, e, K) == NT_INT;
    }
    case EXPR_INDEX: /* an int field (note 26), or a speculated integer element */
        return layout_read(c, e, NULL, NULL) == LK_INT || (c->fview && spec_read(c, e) == FV_INT);
    default: return 0;
    }
}

/* Is this slot a local proven to hold only floats (declared as f64)? */
int slot_is_float(const CG *c, int slot) {
    if (!c->opt_int || slot < 0 || slot >= c->cur_n_locals) return 0;
    if (c->fview && c->fview[slot] == FV_FLOAT) return 1; /* a maybe-typed slot in a float version */
    return c->cur_is_float && c->cur_is_float[slot];
}

/* True iff `e` provably evaluates to a Lua float and can be emitted as a raw
 * f64 via emit_float_expr. `/` is always float; `+ - *` are float when at
 * least one operand is float and the other is numeric (int promotes). `// % ^`
 * are left to the generic path for now. */
int expr_is_float(CG *c, const Expr *e) {
    if (!c->opt_int) return 0;
    switch (e->kind) {
    case EXPR_FLOAT: return 1;
    case EXPR_VAR:
        return e->as.var.kind == VAR_LOCAL && slot_is_float(c, e->as.var.idx);
    case EXPR_BINOP: {
        const Expr *l = e->as.binop.lhs, *r = e->as.binop.rhs;
        int ln = expr_is_int(c, l) || expr_is_float(c, l);
        int rn = expr_is_int(c, r) || expr_is_float(c, r);
        switch (e->as.binop.op) {
        case BIN_DIV: return ln && rn; /* always float */
        case BIN_ADD:
        case BIN_SUB:
        case BIN_MUL:
            return ln && rn && (expr_is_float(c, l) || expr_is_float(c, r));
        default: return 0;
        }
    }
    case EXPR_UNOP:
        return e->as.unop.op == UN_NEG && expr_is_float(c, e->as.unop.operand);
    case EXPR_CALL:
        if (math_call_type(c, e) == NT_FLOAT) return 1;
        /* fall through */
    case EXPR_METHOD_CALL: {
        /* A direct call (or specialized clone) to a float-returning function
         * yields a raw f64. */
        const LuaFunc *K = direct_call_target(c, e);
        return K && direct_call_ret_ty(c, e, K) == NT_FLOAT;
    }
    case EXPR_INDEX: {
        /* a float field (note 26); in a float version, an int-or-float one
         * too (its counter says no table holds an integer there) */
        int k = layout_read(c, e, NULL, NULL);
        return k == LK_FLOAT || (k == LK_NUM && c->fview) || (c->fview && spec_read(c, e) == FV_FLOAT);
    }
    default: return 0;
    }
}

/* One run of a slot-typing analysis: out[] holds the slots still believed
 * to have the type; a kill rule that finds a store contradicting it drops
 * the slot, and the analysis reruns until nothing changes. */
typedef struct {
    CG *c;
    unsigned char *out;
    int changed;
    NumTy ty;     /* the int / float analysis: NT_INT or NT_FLOAT */
    SlotWhy *why; /* --explain: the first reason each slot was dropped (NULL: off) */
} SlotPass;

/* Drop `slot` because of the store at `line` (`value`: the stored expression,
 * for WHY_VALUE). */
static void slot_kill_why(SlotPass *p, int slot, WhyKind kind, int line, const Expr *value) {
    if (slot >= 0 && slot < p->c->cur_n_locals && p->out[slot]) {
        p->out[slot] = 0;
        p->changed = 1;
        if (p->why) p->why[slot] = (SlotWhy){.kind = kind, .line = line, .value = value};
    }
}

/* Why `local a, b = ...` doesn't store a single expression into name j. */
static WhyKind local_store_why(const Stmt *s, int j) {
    int nv = s->as.local.n_values;
    if (j < nv) return WHY_MULTI;
    return nv > 0 && is_multival_tail(s->as.local.values[nv - 1]) ? WHY_MULTI : WHY_NO_VALUE;
}

/* Lua 5.4+: integer init and step make a numeric for an integer loop,
 * whatever the limit is ($for_limit settles a non-integer limit at loop
 * entry). */
static int int_for_loop(CG *c, const Stmt *s) {
    const Expr *st = s->as.for_num.step;
    return expr_is_int(c, s->as.for_num.start) && (st == NULL || expr_is_int(c, st));
}

static int expr_has_ty(CG *c, const Expr *e, NumTy ty) {
    return ty == NT_INT ? expr_is_int(c, e) : expr_is_float(c, e);
}

/* Kill rules of the int and float analyses: a slot keeps the type only if
 * every store to it is a single expression of that type (a multi-value store
 * writes anyref). Never typed: a <close> variable, whose value flows into the
 * to-be-closed machinery ($tbc_push/$close_upto) as an anyref; generic-for
 * variables; local functions; and numeric-for control variables, except the
 * int one of an integer loop (there is no f64 for-loop). */
static void typed_kill_stmt(const Stmt *s, void *ctx) {
    SlotPass *p = ctx;
    CG *c = p->c;
    switch (s->kind) {
    case STMT_LOCAL: {
        int nn = s->as.local.n_names, nv = s->as.local.n_values;
        for (int j = 0; j < nn; j++) {
            int is_close = s->as.local.attribs && s->as.local.attribs[j] == 2;
            if (!is_close && nv == nn && expr_has_ty(c, s->as.local.values[j], p->ty)) continue;
            WhyKind why = is_close ? WHY_CLOSE : nv == nn ? WHY_VALUE
                                                          : local_store_why(s, j);
            slot_kill_why(p, s->as.local.local_idxs[j], why, s->line, why == WHY_VALUE ? s->as.local.values[j] : NULL);
        }
        break;
    }
    case STMT_ASSIGN: {
        int nt = s->as.assign.n_targets, nv = s->as.assign.n_values;
        for (int j = 0; j < nt; j++) {
            const AssignTarget *t = &s->as.assign.targets[j];
            if (t->kind != TGT_VAR || t->as.var.kind != VAR_LOCAL) continue;
            if (nt == 1 && nv == 1 && expr_has_ty(c, s->as.assign.values[0], p->ty)) continue;
            int single = nt == 1 && nv == 1;
            slot_kill_why(p, t->as.var.idx, single ? WHY_VALUE : WHY_MULTI, s->line,
                          single ? s->as.assign.values[0] : NULL);
        }
        break;
    }
    case STMT_FOR_NUM:
        if (p->ty != NT_INT || !int_for_loop(c, s)) slot_kill_why(p, s->as.for_num.local_idx, WHY_FOR_NUM, s->line, NULL);
        break;
    case STMT_FOR_GEN:
        for (int j = 0; j < s->as.for_gen.n_names; j++)
            slot_kill_why(p, s->as.for_gen.local_idxs[j], WHY_FOR_GEN, s->line, NULL);
        break;
    case STMT_LOCAL_FUNC: slot_kill_why(p, s->as.local_func.local_idx, WHY_LOCAL_FUNC, s->line, NULL); break;
    default: break;
    }
}

/* Fill out[0..n_locals) with the integer-only slots of one function body.
 * Optimistic start (every non-param, non-captured slot is a candidate), then
 * fixpoint-remove any contradicted by an assignment. A non-NULL param_seed
 * (the typed direct entries $user_N_da/_da1) additionally seeds parameter slots
 * marked NT_INT, so an i64 parameter is unboxed in the body. During inference a
 * still-undetermined parameter (NT_UNSET) is *optimistically* seeded int so a
 * self-recursive call's argument (e.g. `n-1`) types as int instead of poisoning
 * the parameter to ANY before the external call sites are seen; emission only
 * ever passes finalized seeds (no NT_UNSET). */
void compute_int_slots(CG *c, const Block *body, int n_locals, int n_params,
                       const unsigned char *captured, unsigned char *out,
                       const NumTy *param_seed) {
    for (int i = 0; i < n_locals; i++) {
        if (captured && captured[i]) {
            out[i] = 0;
            continue;
        }
        out[i] = (i >= n_params) ||
                 (param_seed && (param_seed[i] == NT_INT || param_seed[i] == NT_UNSET));
    }
    const unsigned char *saved = c->cur_is_int;
    int saved_n = c->cur_n_locals;
    c->cur_is_int = out;
    c->cur_n_locals = n_locals;
    SlotPass p = {.c = c, .out = out, .changed = 1, .ty = NT_INT, .why = c->why_target};
    while (p.changed) {
        p.changed = 0;
        walk_stmts(body, typed_kill_stmt, &p);
    }
    c->cur_is_int = saved;
    c->cur_n_locals = saved_n;
}

/* Fill out[] with float-only slots. Run AFTER compute_int_slots (with the
 * final int bitmap live on c->cur_is_int, since expr_is_float consults
 * expr_is_int for mixed int/float operands). */
void compute_float_slots(CG *c, const Block *body, int n_locals, int n_params,
                         const unsigned char *captured, unsigned char *out,
                         const NumTy *param_seed) {
    for (int i = 0; i < n_locals; i++) {
        if ((captured && captured[i]) || (c->cur_is_int && c->cur_is_int[i])) {
            out[i] = 0;
            continue;
        }
        out[i] = (i >= n_params) || (param_seed && param_seed[i] == NT_FLOAT);
    }
    const unsigned char *saved = c->cur_is_float;
    int saved_n = c->cur_n_locals;
    c->cur_is_float = out;
    c->cur_n_locals = n_locals;
    SlotPass p = {.c = c, .out = out, .changed = 1, .ty = NT_FLOAT, .why = c->why_target};
    while (p.changed) {
        p.changed = 0;
        walk_stmts(body, typed_kill_stmt, &p);
    }
    c->cur_is_float = saved;
    c->cur_n_locals = saved_n;
}

/* ===== Maybe-typed numeric locals (docs/design/22-maybe-typed-locals.md) =====
 *
 * A local fed from opaque sources (table fields, calls, `x or 0`) can't be
 * proven int or float, but usually is one at runtime. Such a slot, when it is
 * also used in arithmetic or a comparison, is emitted as four wasm locals —
 * $Lt (tag: 0 boxed / 1 int / 2 float), $Li (i64), $Lf (f64), $L (anyref) —
 * classified once per store ($unbox_num) and consumed by a tag switch that
 * runs i64/f64 ops inline and falls back to the generic runtime helper (same
 * operands, same errors) for anything else. Boxing happens only where a real
 * Lua value is needed ($box_num). Nothing here changes what is computed, only
 * which path computes it; -O0 marks no slot maybe. */

int maybe_arith_op(BinOp op) {
    switch (op) {
    case BIN_ADD:
    case BIN_SUB:
    case BIN_MUL:
    case BIN_DIV:
    case BIN_FDIV:
    case BIN_MOD: return 1;
    default: return 0;
    }
}

int slot_is_maybe(const CG *c, int slot) {
    if (!c->opt_int || !c->cur_is_maybe) return 0;
    if (slot < 0 || slot >= c->cur_n_locals) return 0;
    return c->cur_is_maybe[slot] && !(c->fview && c->fview[slot]);
}

/* Could `e` evaluate to a number? Anything not statically of another type.
 * `and`/`or` count (the `t.n or 0` idiom); concatenation, comparisons, `not`
 * and non-numeric literals/constructors don't. */
static int expr_numeric_plausible(const Expr *e) {
    switch (e->kind) {
    case EXPR_INT:
    case EXPR_FLOAT:
    case EXPR_VAR:
    case EXPR_CALL:
    case EXPR_METHOD_CALL:
    case EXPR_INDEX:
    case EXPR_VARARG: return 1;
    case EXPR_BINOP:
        switch (e->as.binop.op) {
        case BIN_CONCAT:
        case BIN_EQ:
        case BIN_NEQ:
        case BIN_LT:
        case BIN_LE:
        case BIN_GT:
        case BIN_GE: return 0;
        default: return 1;
        }
    case EXPR_UNOP: return e->as.unop.op != UN_NOT;
    default: return 0;
    }
}

/* Operand classification for the lowering decision. "Opaque": a value the
 * runtime classifies rather than the compiler proves — a maybe slot, any
 * other untyped variable, a table read or a call; recursion goes through
 * arithmetic / comparison / unary-minus nodes. "Numeric evidence": something
 * that makes a number likely — a numeric literal, a provably typed
 * expression, a maybe slot, or an arithmetic node. */
static int expr_has_opaque(CG *c, const Expr *e) {
    switch (e->kind) {
    case EXPR_VAR:
        if (e->as.var.kind == VAR_LOCAL)
            return slot_is_maybe(c, e->as.var.idx) ||
                   (!slot_is_int(c, e->as.var.idx) && !slot_is_float(c, e->as.var.idx));
        return 1;
    case EXPR_INDEX:
    case EXPR_CALL:
    case EXPR_METHOD_CALL: return 1;
    case EXPR_BINOP:
        if (!maybe_arith_op(e->as.binop.op) && !is_cmp_op(e->as.binop.op)) return 0;
        return expr_has_opaque(c, e->as.binop.lhs) || expr_has_opaque(c, e->as.binop.rhs);
    case EXPR_UNOP:
        /* `#x` is a number the runtime produces (a table's border, a
         * string's length, or __len's result), unless no __len can run */
        if (e->as.unop.op == UN_LEN) return !layout_len_raw(c, e);
        return e->as.unop.op == UN_NEG && expr_has_opaque(c, e->as.unop.operand);
    default: return 0;
    }
}
static int expr_numeric_evidence(CG *c, const Expr *e) {
    switch (e->kind) {
    case EXPR_INT:
    case EXPR_FLOAT: return 1;
    case EXPR_VAR:
        return e->as.var.kind == VAR_LOCAL &&
               (slot_is_maybe(c, e->as.var.idx) || slot_is_int(c, e->as.var.idx) ||
                slot_is_float(c, e->as.var.idx));
    case EXPR_BINOP:
        if (maybe_arith_op(e->as.binop.op)) return 1;
        if (!is_cmp_op(e->as.binop.op)) return 0;
        return expr_numeric_evidence(c, e->as.binop.lhs) || expr_numeric_evidence(c, e->as.binop.rhs);
    case EXPR_UNOP: return e->as.unop.op == UN_NEG || e->as.unop.op == UN_LEN;
    case EXPR_INDEX:
        return e->as.index.key->kind != EXPR_STRING && layout_elems_dense(c, e->as.index.table) != 0;
    case EXPR_CALL: return expr_is_int(c, e) || expr_is_float(c, e);
    default: return 0;
    }
}

/* A tree is lowered by the maybe machinery iff it is an arithmetic binop or
 * a unary minus with an opaque operand, or a comparison with an opaque
 * operand AND numeric evidence on some side (so `x == nil` or `a == b` on
 * two unknowns keep the plain generic call instead of paying to classify).
 * (A bare operand answers per expr_has_opaque; callers ask about operator
 * nodes.) */
int expr_involves_maybe(CG *c, const Expr *e) {
    if (!c->opt_int || !c->cur_is_maybe) return 0;
    /* an operator with a proven metamethod has a table operand: no number
     * lowering applies (expr.c calls the handler directly) */
    if (layout_metamethod(c, e, NULL, NULL) >= 0) return 0;
    if (e->kind == EXPR_BINOP && is_cmp_op(e->as.binop.op))
        return expr_has_opaque(c, e) &&
               (expr_numeric_evidence(c, e->as.binop.lhs) || expr_numeric_evidence(c, e->as.binop.rhs));
    return expr_has_opaque(c, e);
}

/* --- numeric-use analysis: which slots are read inside an arithmetic,
 * comparison or unary-minus tree (through such nodes only) [use], or directly
 * as the key of a table read [key] — an integer key then reaches the array
 * part unboxed through $lua_index_mk / $lua_tabset_mk, and a non-number one
 * just stays boxed --- */
typedef struct {
    CG *c;
    unsigned char *use;
    unsigned char *key;
    int n;
} NumUse;
static void numuse_expr(const Expr *e, NumUse *u, int in_arith);
static void numuse_child(const Expr *e, NumUse *u) { numuse_expr(e, u, 0); }
static void numuse_expr(const Expr *e, NumUse *u, int in_arith) {
    if (!e) return;
    switch (e->kind) {
    case EXPR_VAR:
        if (in_arith && e->as.var.kind == VAR_LOCAL && e->as.var.idx >= 0 && e->as.var.idx < u->n)
            u->use[e->as.var.idx] = 1;
        return;
    case EXPR_BINOP:
        if (maybe_arith_op(e->as.binop.op) || is_cmp_op(e->as.binop.op)) {
            numuse_expr(e->as.binop.lhs, u, 1);
            numuse_expr(e->as.binop.rhs, u, 1);
        } else {
            numuse_child(e->as.binop.lhs, u);
            numuse_child(e->as.binop.rhs, u);
        }
        return;
    case EXPR_UNOP: numuse_expr(e->as.unop.operand, u, e->as.unop.op == UN_NEG); return;
    case EXPR_CALL:
        numuse_child(e->as.call.callee, u);
        for (size_t i = 0; i < e->as.call.nargs; i++) numuse_child(e->as.call.args[i], u);
        return;
    case EXPR_METHOD_CALL:
        numuse_child(e->as.method_call.recv, u);
        for (size_t i = 0; i < e->as.method_call.nargs; i++) numuse_child(e->as.method_call.args[i], u);
        return;
    case EXPR_INDEX:
        numuse_child(e->as.index.table, u);
        if (e->as.index.key->kind == EXPR_VAR && e->as.index.key->as.var.kind == VAR_LOCAL &&
            e->as.index.key->as.var.idx >= 0 && e->as.index.key->as.var.idx < u->n)
            u->key[e->as.index.key->as.var.idx] = 1;
        else numuse_child(e->as.index.key, u);
        return;
    case EXPR_TABLE: {
        int l = u->c ? layout_of_ctor(u->c, e) : -1;
        const LayoutDesc *d = l >= 0 ? layout_desc(u->c, l) : NULL;
        for (int i = 0; i < e->as.table_ctor.n_entries; i++) {
            const TableEntry *en = &e->as.table_ctor.entries[i];
            if (en->key) numuse_child(en->key, u);
            int num_field = 0;
            if (d && en->kind != TENT_POSITIONAL && en->key && en->key->kind == EXPR_STRING) {
                int s = layout_slot(d, en->key->as.s.bytes, en->key->as.s.len);
                if (s >= 0 && d->kind[s] != LK_ANY) num_field = 1;
            }
            numuse_expr(en->value, u, num_field);
        }
        return;
    }
    default: return;
    }
}
static void numuse_visit(const Expr *e, void *ctx) { numuse_expr(e, (NumUse *)ctx, 0); }

/* An expression whose evaluation has no side effects and reads no mutable
 * state that another operand's evaluation could change: literals, and
 * arithmetic / unary minus over literals and local variables. Used to decide
 * whether a left operand read in place must instead be copied before the
 * right operand runs. */
static int expr_side_effect_free(const Expr *e) {
    switch (e->kind) {
    case EXPR_INT:
    case EXPR_FLOAT:
    case EXPR_NIL:
    case EXPR_TRUE:
    case EXPR_FALSE:
    case EXPR_STRING: return 1;
    case EXPR_VAR: return e->as.var.kind == VAR_LOCAL;
    case EXPR_BINOP:
        return (maybe_arith_op(e->as.binop.op) || is_cmp_op(e->as.binop.op)) &&
               expr_side_effect_free(e->as.binop.lhs) && expr_side_effect_free(e->as.binop.rhs);
    case EXPR_UNOP: return e->as.unop.op == UN_NEG && expr_side_effect_free(e->as.unop.operand);
    default: return 0;
    }
}

/* If `e` can be an operand without a temporary — a numeric literal, a typed
 * local, or a maybe slot read in place — fill `out` and return 1. A variable
 * read is only used in place when the operand evaluated after it
 * (`other_after`, NULL if none) cannot modify it. */
int operand_immediate(CG *c, const Expr *e, const Expr *other_after, MCell *out) {
    switch (e->kind) {
    case EXPR_INT:
        if (out) *out = mcell_imm_int(e->as.i_val);
        return 1;
    case EXPR_FLOAT:
        if (out) *out = mcell_imm_float(e->as.f_val);
        return 1;
    case EXPR_VAR:
        if (e->as.var.kind != VAR_LOCAL) return 0;
        if (other_after && !expr_side_effect_free(other_after)) return 0;
        if (slot_is_int(c, e->as.var.idx)) {
            if (out) *out = mcell_typed_local(c, e->as.var.idx, 0);
            return 1;
        }
        if (slot_is_float(c, e->as.var.idx)) {
            if (out) *out = mcell_typed_local(c, e->as.var.idx, 1);
            return 1;
        }
        if (slot_is_maybe(c, e->as.var.idx)) {
            if (out) *out = mcell_slot(e->as.var.idx);
            return 1;
        }
        return 0;
    default: return 0;
    }
}

/* --- lowering temporaries: an upper bound on how many a body needs.
 * Lowering a binop takes a temporary per non-immediate operand above the
 * current depth and lowers each such operand above those; a unary minus
 * likewise; an opaque node's child lowered in a boxed context takes one for
 * its root. --- */
static int expr_temp_need(CG *c, const Expr *e) {
    if (!e) return 0;
    int m = 0, v;
    switch (e->kind) {
    case EXPR_BINOP: {
        const Expr *l = e->as.binop.lhs, *r = e->as.binop.rhs;
        int tl = !operand_immediate(c, l, r, NULL), tr = !operand_immediate(c, r, NULL, NULL);
        int nl = tl ? expr_temp_need(c, l) : 0, nr = tr ? expr_temp_need(c, r) : 0;
        return tl + tr + (nl > nr ? nl : nr);
    }
    case EXPR_UNOP: {
        const Expr *o = e->as.unop.operand;
        int t = !operand_immediate(c, o, NULL, NULL);
        return t + (t ? expr_temp_need(c, o) : 0);
    }
    case EXPR_CALL:
        m = 1 + expr_temp_need(c, e->as.call.callee);
        for (size_t i = 0; i < e->as.call.nargs; i++)
            if ((v = 2 + expr_temp_need(c, e->as.call.args[i])) > m) m = v; /* +1 callee cell for inline math */
        return m;
    case EXPR_METHOD_CALL:
        m = 1 + expr_temp_need(c, e->as.method_call.recv);
        for (size_t i = 0; i < e->as.method_call.nargs; i++)
            if ((v = 2 + expr_temp_need(c, e->as.method_call.args[i])) > m) m = v; /* +1: a cell argument */
        return m;
    case EXPR_INDEX:
        m = 1 + expr_temp_need(c, e->as.index.table);
        if ((v = 1 + expr_temp_need(c, e->as.index.key)) > m) m = v;
        return m;
    case EXPR_TABLE:
        for (int i = 0; i < e->as.table_ctor.n_entries; i++) {
            if (e->as.table_ctor.entries[i].key &&
                (v = 1 + expr_temp_need(c, e->as.table_ctor.entries[i].key)) > m)
                m = v;
            if ((v = 1 + expr_temp_need(c, e->as.table_ctor.entries[i].value)) > m) m = v;
        }
        return m;
    default: return 0;
    }
}
typedef struct {
    CG *c;
    int m;
} TempNeed;
static void temp_need_visit(const Expr *e, void *ctx) {
    TempNeed *t = (TempNeed *)ctx;
    int v = 1 + expr_temp_need(t->c, e);
    if (v > t->m) t->m = v;
}
/* emit_assign_multi_cells holds a table and a key cell per index target and a
 * value cell per value while it evaluates the next sub-expression above them. */
static int multi_assign_stmt_need(CG *c, const Stmt *s) {
    int v;
    switch (s->kind) {
    case STMT_ASSIGN: {
        int nt = s->as.assign.n_targets, nv = s->as.assign.n_values;
        if (nt < 2 || nv != nt) return 0;
        int live = nv, sub = 0;
        for (int i = 0; i < nt; i++) {
            const AssignTarget *t = &s->as.assign.targets[i];
            if (t->kind == TGT_VAR) continue;
            live += 2;
            if ((v = 1 + expr_temp_need(c, t->as.index.table)) > sub) sub = v;
            if ((v = 1 + expr_temp_need(c, t->as.index.key)) > sub) sub = v;
        }
        for (int i = 0; i < nv; i++)
            if ((v = 1 + expr_temp_need(c, s->as.assign.values[i])) > sub) sub = v;
        return live + sub;
    }
    default: return 0;
    }
}
static void multi_assign_need_visit(const Stmt *s, void *ctx) {
    TempNeed *t = ctx;
    int v = multi_assign_stmt_need(t->c, s);
    if (v > t->m) t->m = v;
}
int block_temp_need(CG *c, const Block *b) {
    TempNeed t = {.c = c, .m = 0};
    walk_block_exprs(b, temp_need_visit, &t);
    walk_stmts(b, multi_assign_need_visit, &t);
    return t.m + 3; /* + the table, key and value cells of an unboxed store */
}

/* A candidate used numerically only as a table key pays a classification on
 * every store, which is only worth it when the stored values are likely
 * numbers: a call result (`local k = key(x, y)`) is more often a string key,
 * so such a store disqualifies it; a table read (`local id = alive[i]`) or
 * arithmetic keeps it. */
static int key_store_ok(const CG *c, int slot, const Expr *v) {
    if (!c->maybe_key_only || slot < 0 || slot >= c->cur_n_locals || !c->maybe_key_only[slot]) return 1;
    return v->kind != EXPR_CALL && v->kind != EXPR_METHOD_CALL && v->kind != EXPR_VARARG;
}

/* --- kill rules: a candidate survives only if every store to it is a single
 * numeric-plausible value on a path emit_maybe_store handles. --- */
static void maybe_kill_stmt(const Stmt *s, void *ctx) {
    SlotPass *p = ctx;
    CG *c = p->c;
    switch (s->kind) {
    case STMT_LOCAL: {
        int nn = s->as.local.n_names, nv = s->as.local.n_values;
        int last_call = nv > 0 && is_multival_tail(s->as.local.values[nv - 1]);
        int n_lead = last_call ? nv - 1 : nv;
        for (int j = 0; j < nn; j++) {
            int slot = s->as.local.local_idxs[j];
            if (s->as.local.attribs && s->as.local.attribs[j] == 2) {
                slot_kill_why(p, slot, WHY_CLOSE, s->line, NULL);
                continue;
            }
            /* A leading value, or a trailing call whose FIRST value lands on
             * exactly the last name (`local m = sqrt(x)`): a single store. */
            int single = j < n_lead || (last_call && j == nv - 1 && nn == nv);
            if (!single) {
                slot_kill_why(p, slot, local_store_why(s, j), s->line, NULL);
                continue;
            }
            const Expr *v = s->as.local.values[j];
            if (!key_store_ok(c, slot, v)) slot_kill_why(p, slot, WHY_KEY_CALL, s->line, v);
            else if (!expr_numeric_plausible(v)) slot_kill_why(p, slot, WHY_VALUE, s->line, v);
        }
        break;
    }
    case STMT_ASSIGN: {
        int nt = s->as.assign.n_targets, nv = s->as.assign.n_values;
        for (int j = 0; j < nt; j++) {
            AssignTarget *t = &s->as.assign.targets[j];
            if (t->kind != TGT_VAR || t->as.var.kind != VAR_LOCAL) continue;
            if (nt != 1 || nv != 1) {
                slot_kill_why(p, t->as.var.idx, WHY_MULTI, s->line, NULL);
                continue;
            }
            const Expr *v = s->as.assign.values[0];
            if (!key_store_ok(c, t->as.var.idx, v)) slot_kill_why(p, t->as.var.idx, WHY_KEY_CALL, s->line, v);
            else if (!expr_numeric_plausible(v)) slot_kill_why(p, t->as.var.idx, WHY_VALUE, s->line, v);
        }
        break;
    }
    case STMT_FOR_NUM: slot_kill_why(p, s->as.for_num.local_idx, WHY_FOR_NUM, s->line, NULL); break;
    case STMT_FOR_GEN:
        for (int j = 0; j < s->as.for_gen.n_names; j++)
            slot_kill_why(p, s->as.for_gen.local_idxs[j], WHY_FOR_GEN, s->line, NULL);
        break;
    case STMT_LOCAL_FUNC: slot_kill_why(p, s->as.local_func.local_idx, WHY_LOCAL_FUNC, s->line, NULL); break;
    default: break;
    }
}

/* Fill out[] with the maybe-typed slots of one body. Run AFTER the int and
 * float analyses (both bitmaps live on c). Candidates: non-parameter,
 * non-captured, not already typed, read at least once in a numeric position;
 * then the kill fixpoint over stores. */
typedef struct {
    unsigned char *use;
    int n, changed;
} NumUseProp;
static void numuse_prop_stmt(const Stmt *s, void *ctx) {
    NumUseProp *p = ctx;
    if (s->kind == STMT_LOCAL) {
        int nn = s->as.local.n_names, nv = s->as.local.n_values;
        for (int j = 0; j < nn && j < nv; j++) {
            int dst = s->as.local.local_idxs[j];
            const Expr *v = s->as.local.values[j];
            if (dst >= 0 && dst < p->n && p->use[dst] && v->kind == EXPR_VAR && v->as.var.kind == VAR_LOCAL &&
                v->as.var.idx >= 0 && v->as.var.idx < p->n && !p->use[v->as.var.idx]) {
                p->use[v->as.var.idx] = 1;
                p->changed = 1;
            }
        }
    } else if (s->kind == STMT_ASSIGN && s->as.assign.n_targets == s->as.assign.n_values) {
        for (int j = 0; j < s->as.assign.n_targets; j++) {
            const AssignTarget *t = &s->as.assign.targets[j];
            const Expr *v = s->as.assign.values[j];
            if (t->kind == TGT_VAR && t->as.var.kind == VAR_LOCAL && t->as.var.idx >= 0 && t->as.var.idx < p->n &&
                p->use[t->as.var.idx] && v->kind == EXPR_VAR && v->as.var.kind == VAR_LOCAL && v->as.var.idx >= 0 &&
                v->as.var.idx < p->n && !p->use[v->as.var.idx]) {
                p->use[v->as.var.idx] = 1;
                p->changed = 1;
            }
        }
    }
}

void compute_maybe_slots(CG *c, const Block *body, int n_locals, int n_params,
                         const unsigned char *captured, unsigned char *out) {
    NumUse u = {.c = c, .use = xcalloc(n_locals, 1), .key = xcalloc(n_locals, 1), .n = n_locals};
    walk_block_exprs(body, numuse_visit, &u);
    NumUseProp prop = {.use = u.use, .n = n_locals, .changed = 1};
    while (prop.changed) {
        prop.changed = 0;
        walk_stmts(body, numuse_prop_stmt, &prop);
    }
    /* Parameters are candidates too (classified at entry), but not on key use
     * alone: classifying on every call doesn't pay for a single unboxed key
     * (e.g. a sort comparator's `py[a] < py[b]`). A local's store is the
     * table read itself, which the cell reader classifies for free. */
    for (int i = 0; i < n_locals; i++) {
        out[i] = !(captured && captured[i]) &&
                 !(c->cur_is_int && c->cur_is_int[i]) && !(c->cur_is_float && c->cur_is_float[i]) &&
                 (u.use[i] || (u.key[i] && i >= n_params)) &&
                 !layout_never_number(c, c->cur_func_idx, i); /* a table operand: its metamethod */
    }
    for (int i = 0; i < n_locals; i++) u.key[i] = u.key[i] && !u.use[i];
    free(u.use);
    int saved_n = c->cur_n_locals;
    c->cur_n_locals = n_locals;
    c->maybe_key_only = u.key;
    SlotPass p = {.c = c, .out = out, .changed = 1, .why = c->why_target};
    while (p.changed) {
        p.changed = 0;
        walk_stmts(body, maybe_kill_stmt, &p);
    }
    c->maybe_key_only = NULL;
    free(u.key);
    c->cur_n_locals = saved_n;
}

/* Mark the local slots an assignment statement stores to. */
typedef struct {
    unsigned char *reassigned;
    int n;
} Reassigned;
static void mark_reassigned_visit(const Stmt *s, void *ctx) {
    Reassigned *r = ctx;
    if (s->kind != STMT_ASSIGN) return;
    for (int j = 0; j < s->as.assign.n_targets; j++) {
        const AssignTarget *t = &s->as.assign.targets[j];
        if (t->kind == TGT_VAR && t->as.var.kind == VAR_LOCAL && t->as.var.idx >= 0 && t->as.var.idx < r->n)
            r->reassigned[t->as.var.idx] = 1;
    }
}

/* ----- global function-binding maps (direct-call resolution) -----
 *
 * For every function (and main) record which LuaFunc each local slot and each
 * upvalue stably resolves to. A binding is stable iff the slot is never
 * reassigned — neither directly (an assignment to the local) nor through an
 * upvalue in any descendant closure. Captured slots are *kept* (unlike the old
 * per-body scan), so a self-recursive `local function f` — which captures itself
 * as an upvalue — is a direct-call target both inside its body (the upvalue) and
 * from its defining scope (the captured local). Reassignment via upvalue is what
 * the captured-exclusion used to guard against; we now check it precisely. */

typedef struct {
    const LuaFunc **slot_func;  /* [n_locals]  slot -> bound LuaFunc (or NULL) */
    unsigned char *reass_local; /* [n_locals]  slot assigned somewhere in body */
    unsigned char *reass_upval; /* [n_upvalues] upvalue assigned in body (or NULL) */
    int n_locals, n_upvalues;
} BindAccum;

static void bind_visit(const Stmt *s, void *ctx) {
    BindAccum *a = ctx;
    switch (s->kind) {
    case STMT_LOCAL_FUNC: {
        int sl = s->as.local_func.local_idx;
        if (sl >= 0 && sl < a->n_locals) a->slot_func[sl] = s->as.local_func.func;
        break;
    }
    case STMT_LOCAL:
        if (s->as.local.n_values == s->as.local.n_names)
            for (int j = 0; j < s->as.local.n_names; j++)
                if (s->as.local.values[j]->kind == EXPR_FUNCTION) {
                    int sl = s->as.local.local_idxs[j];
                    if (sl >= 0 && sl < a->n_locals)
                        a->slot_func[sl] = s->as.local.values[j]->as.func_expr.func;
                }
        break;
    case STMT_ASSIGN:
        for (int j = 0; j < s->as.assign.n_targets; j++) {
            AssignTarget *t = &s->as.assign.targets[j];
            if (t->kind != TGT_VAR) continue;
            if (t->as.var.kind == VAR_LOCAL && t->as.var.idx >= 0 && t->as.var.idx < a->n_locals)
                a->reass_local[t->as.var.idx] = 1;
            else if (t->as.var.kind == VAR_UPVAL && a->reass_upval && t->as.var.idx >= 0 && t->as.var.idx < a->n_upvalues)
                a->reass_upval[t->as.var.idx] = 1;
        }
        break;
    default: break; /* nested function literals are walked on their own row */
    }
}

/* The slot_func map (and its length) for a given enclosing scope; func_idx == -1
 * is the main chunk. */
static const LuaFunc **bind_slot_map(CG *c, int func_idx, int *n_out) {
    if (func_idx == -1) {
        *n_out = c->pr->main_n_locals;
        return c->main_slot_func;
    }
    if (func_idx < 0 || func_idx >= c->n_sigs) {
        *n_out = 0;
        return NULL;
    }
    *n_out = c->pr->funcs.items[func_idx]->n_locals;
    return c->bind_slot[func_idx];
}

/* Trace upvalue u of function func_idx back to the (scope, local-slot) where it
 * originates. *of == -1 means the main chunk; *of == -2 means unresolvable. */
void resolve_upval_origin(CG *c, int func_idx, int u, int *of, int *os) {
    const LuaFunc *F = c->pr->funcs.items[func_idx];
    if (!F->upvalues || u < 0 || u >= F->n_upvalues) {
        *of = -2;
        *os = -1;
        return;
    }
    UpvalueRef ref = F->upvalues[u];
    if (ref.src == UPVAL_FROM_LOCAL) {
        *of = F->parent_idx;
        *os = ref.idx;
    } else if (F->parent_idx >= 0) resolve_upval_origin(c, F->parent_idx, ref.idx, of, os);
    else {
        *of = -2;
        *os = -1;
    } /* main has no upvalues */
}

/* Build c->bind_slot / c->bind_upval / c->main_slot_func. */
void compute_func_bindings(CG *c, const ParseResult *pr) {
    int n = (int)pr->funcs.count;
    c->n_binds = n; /* free_func_bindings frees exactly this many rows */
    c->bind_slot = xcalloc(n, sizeof *c->bind_slot);
    c->bind_upval = xcalloc(n, sizeof *c->bind_upval);
    c->main_slot_func = xcalloc(pr->main_n_locals, sizeof(const LuaFunc *));
    unsigned char **reass_upval = xcalloc(n, sizeof *reass_upval);

    /* Pass 1: per-scope bindings; drop directly-reassigned local bindings. */
    {
        unsigned char *rl = xcalloc(pr->main_n_locals, 1);
        BindAccum a = {c->main_slot_func, rl, NULL, pr->main_n_locals, 0};
        walk_stmts(&pr->main_body, bind_visit, &a);
        for (int s = 0; s < pr->main_n_locals; s++)
            if (rl[s]) c->main_slot_func[s] = NULL;
        free(rl);
    }
    for (int f = 0; f < n; f++) {
        const LuaFunc *F = pr->funcs.items[f];
        c->bind_slot[f] = xcalloc(F->n_locals, sizeof(const LuaFunc *));
        c->bind_upval[f] = xcalloc(F->n_upvalues, sizeof(const LuaFunc *));
        reass_upval[f] = xcalloc(F->n_upvalues, 1);
        unsigned char *rl = xcalloc(F->n_locals, 1);
        BindAccum a = {c->bind_slot[f], rl, reass_upval[f], F->n_locals, F->n_upvalues};
        walk_stmts(&F->body, bind_visit, &a);
        for (int s = 0; s < F->n_locals; s++)
            if (rl[s]) c->bind_slot[f][s] = NULL;
        free(rl);
    }

    /* Pass 2: a slot reassigned through an upvalue in any descendant is unstable
     * at its origin too. */
    for (int f = 0; f < n; f++) {
        const LuaFunc *F = pr->funcs.items[f];
        for (int u = 0; u < F->n_upvalues; u++) {
            if (!reass_upval[f][u]) continue;
            int of, os;
            resolve_upval_origin(c, f, u, &of, &os);
            int nn;
            const LuaFunc **m = bind_slot_map(c, of, &nn);
            if (m && os >= 0 && os < nn) m[os] = NULL;
        }
    }

    /* Pass 3: resolve each upvalue to its (now-finalized) bound function. */
    for (int f = 0; f < n; f++) {
        const LuaFunc *F = pr->funcs.items[f];
        for (int u = 0; u < F->n_upvalues; u++) {
            int of, os;
            resolve_upval_origin(c, f, u, &of, &os);
            int nn;
            const LuaFunc **m = bind_slot_map(c, of, &nn);
            c->bind_upval[f][u] = (m && os >= 0 && os < nn) ? m[os] : NULL;
        }
        free(reass_upval[f]);
    }
    free(reass_upval);
}

void free_func_bindings(CG *c) {
    if (c->bind_slot)
        for (int i = 0; i < c->n_binds; i++) free((void *)c->bind_slot[i]);
    if (c->bind_upval)
        for (int i = 0; i < c->n_binds; i++) free((void *)c->bind_upval[i]);
    free(c->bind_slot);
    c->bind_slot = NULL;
    free(c->bind_upval);
    c->bind_upval = NULL;
    free(c->main_slot_func);
    c->main_slot_func = NULL;
    c->n_binds = 0;
}

/* ----- whole-program signature inference (param + return unboxing) -----
 *
 * A monotone fixpoint over all functions (and the main chunk). Each parameter
 * starts at NT_UNSET and is narrowed by meeting it with the argument type at
 * every direct-call site; each function's single-value return type is recomputed
 * from its body each round. The lattice only moves downward, so iteration
 * terminates. Reading not-yet-final values mid-fixpoint is sound for the same
 * reason the per-function int-slot fixpoint above is: contradictions propagate
 * and re-narrow on the next round.
 *
 * The inferred signature only types the dedicated $user_N_da/_da1 entries; a
 * call site uses them only when its arguments are typed-ok (direct_args_typed_ok),
 * otherwise it falls back to the fully generic path — so over-typing is never
 * unsound, just occasionally a missed fast path. */

static NumTy num_meet(NumTy a, NumTy b) {
    if (a == NT_UNSET) return b;
    if (b == NT_UNSET) return a;
    return a == b ? a : NT_ANY; /* INT vs FLOAT (or any disagreement) -> ANY */
}

/* Does every path through the block end in a `return`? Conservative: only the
 * trailing statement is examined (an if/else both of whose arms always return,
 * a do-block, or a literal return). */
static int block_always_returns(const Block *b);
static int stmt_always_returns(const Stmt *s) {
    switch (s->kind) {
    case STMT_RETURN: return 1;
    case STMT_DO: return block_always_returns(&s->as.do_stmt.body);
    case STMT_IF:
        if (!s->as.if_stmt.has_else) return 0;
        for (size_t a = 0; a < s->as.if_stmt.narms; a++)
            if (!block_always_returns(&s->as.if_stmt.arms[a].body)) return 0;
        return block_always_returns(&s->as.if_stmt.else_body);
    default: return 0;
    }
}
static int block_always_returns(const Block *b) {
    return b->count > 0 && stmt_always_returns(b->items[b->count - 1]);
}

/* Meet every return's value type into *acc (NT_UNSET is the identity). A return
 * that isn't a single numeric value, or that disagrees with another (int vs
 * float), folds *acc to NT_ANY. Skips nested functions. */
typedef struct {
    CG *c;
    NumTy acc;
} RetScan;
static void ret_scan_visit(const Stmt *s, void *ctx) {
    RetScan *r = ctx;
    if (s->kind != STMT_RETURN) return;
    r->acc = num_meet(r->acc, s->as.return_stmt.n_values == 1 ? expr_num_ty(r->c, s->as.return_stmt.values[0])
                                                              : NT_ANY);
}

/* Single-value return type of fn in the current context, or NT_ANY when the
 * function may fall through (return nil) or its returns aren't one shared
 * numeric type. */
static NumTy compute_ret_ty(CG *c, const LuaFunc *fn) {
    if (!block_always_returns(&fn->body)) return NT_ANY;
    RetScan r = {c, NT_UNSET};
    walk_stmts(&fn->body, ret_scan_visit, &r);
    return r.acc == NT_UNSET ? NT_ANY : r.acc; /* UNSET only if no returns at all */
}

/* Walk a body in the current context and, at each direct-call site, narrow the
 * callee's parameter types by meeting them with the argument types here. */
typedef struct {
    CG *c;
    int *changed;
} SiteInfer;
/* Meet each direct-call site's argument types into its callee's signature
 * (sub-expressions first: their calls are sites too). */
/* An argument that is a number or arithmetic: a cell parameter takes it
 * without boxing (FuncSig.cell). */
static int arg_is_numberish(CG *c, const Expr *a) {
    if (expr_num_ty(c, a) != NT_ANY) return 1;
    if (a->kind == EXPR_BINOP) return maybe_arith_op(a->as.binop.op);
    return a->kind == EXPR_UNOP && a->as.unop.op == UN_NEG;
}

static void infer_sites_visit(const Expr *e, void *ctx) {
    SiteInfer *si = ctx;
    for_each_subexpr(e, infer_sites_visit, si); /* function bodies: walked on their own row */
    if (e->kind == EXPR_BINOP || e->kind == EXPR_UNOP) {
        /* an operator whose metamethod is called directly (expr.c,
         * emit_direct_metamethod): its operands are the handler's arguments */
        int f = layout_metamethod(si->c, e, NULL, NULL);
        if (f < 0 || f >= si->c->n_sigs) return;
        FuncSig *sg = &si->c->sigs[f];
        sg->has_site = 1;
        const Expr *op[2] = {e->kind == EXPR_UNOP ? e->as.unop.operand : e->as.binop.lhs,
                             e->kind == EXPR_UNOP ? e->as.unop.operand : e->as.binop.rhs};
        for (int i = 0; i < 2 && i < sg->n_params; i++) {
            if (arg_is_numberish(si->c, op[i])) sg->num_hint[i] = 1;
            if (sg->param_ty[i] == NT_ANY) continue;
            NumTy nw = num_meet(sg->param_ty[i], expr_num_ty(si->c, op[i]));
            if (nw != sg->param_ty[i]) {
                sg->param_ty[i] = nw;
                *si->changed = 1;
            }
        }
        return;
    }
    if (e->kind != EXPR_CALL && e->kind != EXPR_METHOD_CALL) return;
    const LuaFunc *scmp = table_sort_cmp_target(si->c, e);
    if (scmp && scmp->func_idx >= 0 && scmp->func_idx < si->c->n_sigs) {
        FuncSig *sg = &si->c->sigs[scmp->func_idx];
        sg->has_site = 1;
        NumTy pt = (layout_elems_numeric(si->c, e->as.call.args[0]) == 2 && layout_fn_readonly(si->c, scmp)) ? NT_INT
                                                                                                             : NT_ANY;
        for (int i = 0; i < 2 && i < sg->n_params; i++) {
            if (sg->param_ty[i] == NT_ANY) continue;
            NumTy nw = num_meet(sg->param_ty[i], pt);
            if (nw != sg->param_ty[i]) {
                sg->param_ty[i] = nw;
                *si->changed = 1;
            }
        }
        return;
    }
    const LuaFunc *K = direct_call_target(si->c, e);
    if (!K || K->func_idx < 0 || K->func_idx >= si->c->n_sigs) return;
    FuncSig *sg = &si->c->sigs[K->func_idx];
    sg->has_site = 1;
    for (size_t i = 0; i < call_argc(e) && (int)i < sg->n_params; i++) {
        int receiver = e->kind == EXPR_METHOD_CALL && i == 0;
        if (!receiver && arg_is_numberish(si->c, call_arg(e, i))) sg->num_hint[i] = 1;
        if (sg->param_ty[i] == NT_ANY) continue;
        /* a method call passes its receiver as a Lua value */
        NumTy at = receiver ? NT_ANY : expr_num_ty(si->c, call_arg(e, i));
        NumTy nw = num_meet(sg->param_ty[i], at);
        if (nw != sg->param_ty[i]) {
            sg->param_ty[i] = nw;
            *si->changed = 1;
        }
    }
}
static void infer_sites_block(CG *c, const Block *b, int *changed) {
    walk_block_exprs(b, infer_sites_visit, &(SiteInfer){c, changed});
}

/* One fixpoint step for a single function/main body: rebuild its analysis
 * context from current signatures + the global binding maps, then narrow
 * callees' params and (for a real function) recompute its own return type.
 * func_idx == -1 is the main chunk. */
static void infer_step_body(CG *c, const Block *body, int n_locals, int n_params,
                            const unsigned char *captured, const NumTy *param_seed,
                            const LuaFunc *fn, int func_idx, int *changed) {
    const unsigned char *p_int = c->cur_is_int, *p_float = c->cur_is_float;
    const LuaFunc **p_fs = c->cur_func_slot, **p_uv = c->cur_upval_func;
    int p_nl = c->cur_n_locals, p_np = c->cur_n_params, p_fi = c->cur_func_idx;

    unsigned char *isint = xcalloc(n_locals, 1);
    unsigned char *isfloat = xcalloc(n_locals, 1);
    int nn;
    c->cur_func_slot = bind_slot_map(c, func_idx, &nn);
    c->cur_upval_func = func_idx >= 0 ? c->bind_upval[func_idx] : NULL;
    c->cur_func_idx = func_idx;
    c->cur_n_locals = n_locals;
    c->cur_n_params = n_params;
    compute_int_slots(c, body, n_locals, n_params, captured, isint, param_seed);
    c->cur_is_int = isint;
    compute_float_slots(c, body, n_locals, n_params, captured, isfloat, param_seed);
    c->cur_is_float = isfloat;

    infer_sites_block(c, body, changed);
    if (fn) {
        NumTy r = compute_ret_ty(c, fn);
        if (r != c->sigs[fn->func_idx].ret_ty) {
            c->sigs[fn->func_idx].ret_ty = r;
            *changed = 1;
        }
    }

    c->cur_is_int = p_int;
    c->cur_is_float = p_float;
    c->cur_func_slot = p_fs;
    c->cur_upval_func = p_uv;
    c->cur_n_locals = p_nl;
    c->cur_n_params = p_np;
    c->cur_func_idx = p_fi;
    free(isint);
    free(isfloat);
}

/* Allocate and infer c->sigs for every user function. */
/* The starting signatures: results optimistic (narrowing downward), params
 * unset (narrowed by sites), except a parameter that is reassigned or
 * captured, and every parameter of a function no direct call reaches
 * (generic[i]: it runs only through its generic entries, where parameters
 * are Lua values, so the call sites inside it pass values of any kind). */
static void init_signatures(CG *c, const ParseResult *pr, const unsigned char *generic) {
    for (int i = 0; i < c->n_sigs; i++) {
        const LuaFunc *fn = pr->funcs.items[i];
        FuncSig *sg = &c->sigs[i];
        sg->n_params = fn->n_params;
        sg->ret_ty = NT_INT;
        sg->has_site = 0;
        free(sg->param_ty);
        free(sg->cell);
        free(sg->num_hint);
        sg->param_ty = fn->n_params ? xcalloc(fn->n_params, sizeof(NumTy)) : NULL;
        sg->cell = xcalloc((size_t)fn->n_params + 1, 1);
        sg->num_hint = xcalloc((size_t)fn->n_params + 1, 1);
        int nl = fn->n_locals;
        unsigned char *reassigned = xcalloc(nl, 1);
        walk_stmts(&fn->body, mark_reassigned_visit, &(Reassigned){reassigned, nl});
        for (int p = 0; p < fn->n_params; p++) {
            int pinned = (generic && generic[i]) || reassigned[p] || (fn->captured && fn->captured[p]);
            sg->param_ty[p] = pinned ? NT_ANY : NT_UNSET;
            sg->cell[p] = !reassigned[p] && !(fn->captured && fn->captured[p]); /* a candidate */
        }
        free(reassigned);
    }
}

/* Does fn compute with parameter p (an operand of arithmetic or a
 * comparison) or store it into an unboxed field of a table it constructs? */
typedef struct {
    CG *c;
    int p, hit;
} FieldUse;
static void field_use_visit(const Expr *e, void *ctx) {
    FieldUse *u = ctx;
    if (u->hit) return;
    for_each_subexpr(e, field_use_visit, ctx);
    if (e->kind != EXPR_TABLE) return;
    int l = layout_of_ctor(u->c, e);
    if (l < 0) return;
    const LayoutDesc *d = layout_desc(u->c, l);
    for (int i = 0; i < e->as.table_ctor.n_entries; i++) {
        const TableEntry *en = &e->as.table_ctor.entries[i];
        const Expr *v = en->value;
        if (en->kind != TENT_KEY_EXPR || en->key->kind != EXPR_STRING || v->kind != EXPR_VAR ||
            v->as.var.kind != VAR_LOCAL || v->as.var.idx != u->p)
            continue;
        int s = layout_slot(d, en->key->as.s.bytes, en->key->as.s.len);
        if (s >= 0 && d->kind[s] != LK_ANY) u->hit = 1;
    }
}
static int param_num_use(CG *c, const LuaFunc *fn, int p) {
    NumUse u = {.use = xcalloc((size_t)fn->n_locals + 1, 1), .key = xcalloc((size_t)fn->n_locals + 1, 1), .n = fn->n_locals};
    walk_block_exprs(&fn->body, numuse_visit, &u);
    int hit = u.use[p];
    free(u.use);
    free(u.key);
    if (hit) return 1;
    FieldUse f = {c, p, 0};
    walk_block_exprs(&fn->body, field_use_visit, &f);
    return f.hit;
}

static void infer_fixpoint(CG *c, const ParseResult *pr) {
    int changed = 1;
    while (changed) {
        changed = 0;
        for (int i = 0; i < c->n_sigs; i++) {
            const LuaFunc *fn = pr->funcs.items[i];
            infer_step_body(c, &fn->body, fn->n_locals, fn->n_params, fn->captured,
                            c->sigs[i].param_ty, fn, i, &changed);
        }
        infer_step_body(c, &pr->main_body, pr->main_n_locals, 0, pr->main_captured,
                        NULL, NULL, -1, &changed);
    }
}

/* --- Numeric direct-entry cloning (design note 28) ---
 * For a small non-vararg function with mixed numeric parameters across direct
 * call sites (e.g. frand, Vec:scale, Vec.__mul), collect up to CLONE_MAX
 * concrete numeric parameter tuples and infer each clone's return type. */
typedef struct {
    int stmts;
    int has_fn;
} CloneSize;
static void clone_expr_visit(const Expr *e, void *ctx) {
    CloneSize *cs = ctx;
    if (e->kind == EXPR_FUNCTION) cs->has_fn = 1;
    else for_each_subexpr(e, clone_expr_visit, ctx);
}
static void clone_stmt_visit(const Stmt *s, void *ctx) {
    CloneSize *cs = ctx;
    cs->stmts++;
    if (s->kind == STMT_LOCAL_FUNC) cs->has_fn = 1;
    for_each_own_expr(s, clone_expr_visit, ctx);
}
static int fn_clone_eligible(const LuaFunc *fn) {
    if (fn->is_vararg || fn->n_params < 1 || fn->n_params > CLONE_MAX_PARAMS) return 0;
    CloneSize cs = {0, 0};
    walk_stmts(&fn->body, clone_stmt_visit, &cs);
    return !cs.has_fn && cs.stmts <= 12;
}

typedef struct {
    CG *c;
    const unsigned char *eligible;
    unsigned char (*pinned)[CLONE_MAX_PARAMS];
    int *added;
} CloneCollect;

static void clone_add_cand(CloneCollect *cc, int f, const NumTy *cand) {
    FuncSig *sg = &cc->c->sigs[f];
    if (sg->n_clones >= CLONE_MAX) return;
    int stricter = 0;
    for (int i = 0; i < sg->n_params; i++)
        if (sg->param_ty[i] == NT_ANY && cand[i] != NT_ANY) stricter = 1;
    if (!stricter) return;
    for (int k = 0; k < sg->n_clones; k++) {
        int same = 1;
        for (int i = 0; i < sg->n_params; i++)
            if (sg->clones[k].param_ty[i] != cand[i]) same = 0;
        if (same) return;
    }
    FuncClone *cl = &sg->clones[sg->n_clones++];
    memset(cl, 0, sizeof *cl);
    cl->ret_ty = NT_ANY;
    for (int i = 0; i < sg->n_params; i++) {
        cl->param_ty[i] = cand[i];
        cl->cell[i] = cand[i] == NT_ANY ? sg->cell[i] : 0;
    }
    *cc->added = 1;
}

static void clone_collect_visit(const Expr *e, void *ctx) {
    CloneCollect *cc = ctx;
    for_each_subexpr(e, clone_collect_visit, cc);
    if (e->kind == EXPR_BINOP || e->kind == EXPR_UNOP) {
        int f = layout_metamethod(cc->c, e, NULL, NULL);
        if (f < 0 || f >= cc->c->n_sigs || !cc->eligible[f]) return;
        const FuncSig *sg = &cc->c->sigs[f];
        int unary = e->kind == EXPR_UNOP;
        const Expr *op[2] = {unary ? e->as.unop.operand : e->as.binop.lhs,
                             unary ? e->as.unop.operand : e->as.binop.rhs};
        NumTy cand[CLONE_MAX_PARAMS] = {0};
        for (int i = 0; i < sg->n_params; i++) {
            if (sg->param_ty[i] != NT_ANY) cand[i] = sg->param_ty[i];
            else if (cc->pinned[f][i] || i >= 2 || (unary && i == 1)) cand[i] = NT_ANY;
            else cand[i] = expr_num_ty(cc->c, op[i]);
        }
        clone_add_cand(cc, f, cand);
        return;
    }
    if (e->kind != EXPR_CALL && e->kind != EXPR_METHOD_CALL) return;
    const LuaFunc *K = direct_call_target(cc->c, e);
    if (!K || K->func_idx < 0 || K->func_idx >= cc->c->n_sigs || !cc->eligible[K->func_idx]) return;
    int f = K->func_idx;
    const FuncSig *sg = &cc->c->sigs[f];
    NumTy cand[CLONE_MAX_PARAMS] = {0};
    for (int i = 0; i < sg->n_params; i++) {
        int receiver = e->kind == EXPR_METHOD_CALL && i == 0;
        if (sg->param_ty[i] != NT_ANY) cand[i] = sg->param_ty[i];
        else if (cc->pinned[f][i] || receiver) cand[i] = NT_ANY;
        else cand[i] = expr_num_ty(cc->c, call_arg(e, (size_t)i));
    }
    clone_add_cand(cc, f, cand);
}

static void clone_collect_body(CG *c, const Block *body, int n_locals, int n_params, const unsigned char *captured,
                               const NumTy *param_seed, int func_idx, CloneCollect *cc) {
    const unsigned char *p_int = c->cur_is_int, *p_float = c->cur_is_float;
    const LuaFunc **p_fs = c->cur_func_slot, **p_uv = c->cur_upval_func;
    int p_nl = c->cur_n_locals, p_np = c->cur_n_params, p_fi = c->cur_func_idx;
    unsigned char *isint = xcalloc(n_locals ? n_locals : 1, 1);
    unsigned char *isfloat = xcalloc(n_locals ? n_locals : 1, 1);
    int nn;
    c->cur_func_slot = bind_slot_map(c, func_idx, &nn);
    c->cur_upval_func = func_idx >= 0 ? c->bind_upval[func_idx] : NULL;
    c->cur_func_idx = func_idx;
    c->cur_n_locals = n_locals;
    c->cur_n_params = n_params;
    compute_int_slots(c, body, n_locals, n_params, captured, isint, param_seed);
    c->cur_is_int = isint;
    compute_float_slots(c, body, n_locals, n_params, captured, isfloat, param_seed);
    c->cur_is_float = isfloat;
    walk_block_exprs(body, clone_collect_visit, cc);
    c->cur_is_int = p_int;
    c->cur_is_float = p_float;
    c->cur_func_slot = p_fs;
    c->cur_upval_func = p_uv;
    c->cur_n_locals = p_nl;
    c->cur_n_params = p_np;
    c->cur_func_idx = p_fi;
    free(isint);
    free(isfloat);
}

static NumTy clone_compute_ret(CG *c, const LuaFunc *fn, const NumTy *param_seed) {
    const unsigned char *p_int = c->cur_is_int, *p_float = c->cur_is_float;
    const LuaFunc **p_fs = c->cur_func_slot, **p_uv = c->cur_upval_func;
    int p_nl = c->cur_n_locals, p_np = c->cur_n_params, p_fi = c->cur_func_idx;
    unsigned char *isint = xcalloc(fn->n_locals ? fn->n_locals : 1, 1);
    unsigned char *isfloat = xcalloc(fn->n_locals ? fn->n_locals : 1, 1);
    int nn;
    c->cur_func_slot = bind_slot_map(c, fn->func_idx, &nn);
    c->cur_upval_func = c->bind_upval[fn->func_idx];
    c->cur_func_idx = fn->func_idx;
    c->cur_n_locals = fn->n_locals;
    c->cur_n_params = fn->n_params;
    compute_int_slots(c, &fn->body, fn->n_locals, fn->n_params, fn->captured, isint, param_seed);
    c->cur_is_int = isint;
    compute_float_slots(c, &fn->body, fn->n_locals, fn->n_params, fn->captured, isfloat, param_seed);
    c->cur_is_float = isfloat;
    NumTy r = compute_ret_ty(c, fn);
    c->cur_is_int = p_int;
    c->cur_is_float = p_float;
    c->cur_func_slot = p_fs;
    c->cur_upval_func = p_uv;
    c->cur_n_locals = p_nl;
    c->cur_n_params = p_np;
    c->cur_func_idx = p_fi;
    free(isint);
    free(isfloat);
    return r;
}

static void infer_clones(CG *c, const ParseResult *pr) {
    int n = c->n_sigs;
    if (n <= 0) return;
    unsigned char *eligible = xcalloc((size_t)n, 1);
    unsigned char (*pinned)[CLONE_MAX_PARAMS] = xcalloc((size_t)n, sizeof *pinned);
    int any = 0;
    for (int f = 0; f < n; f++) {
        FuncSig *sg = &c->sigs[f];
        const LuaFunc *fn = pr->funcs.items[f];
        if (!sg->has_site || !fn_clone_eligible(fn)) continue;
        unsigned char *reassigned = xcalloc(fn->n_locals ? fn->n_locals : 1, 1);
        walk_stmts(&fn->body, mark_reassigned_visit, &(Reassigned){reassigned, fn->n_locals});
        int has_mixed = 0;
        for (int p = 0; p < fn->n_params; p++) {
            pinned[f][p] = reassigned[p] || (fn->captured && fn->captured[p]);
            if (!pinned[f][p] && sg->param_ty[p] == NT_ANY) has_mixed = 1;
        }
        free(reassigned);
        if (has_mixed) {
            eligible[f] = 1;
            any = 1;
        }
    }
    if (!any) {
        free(eligible);
        free(pinned);
        return;
    }
    for (int outer = 0; outer < 2; outer++) {
        int added = 0;
        CloneCollect cc = {c, eligible, pinned, &added};
        clone_collect_body(c, &pr->main_body, pr->main_n_locals, 0, pr->main_captured, NULL, -1, &cc);
        for (int f = 0; f < n; f++) {
            const LuaFunc *fn = pr->funcs.items[f];
            clone_collect_body(c, &fn->body, fn->n_locals, fn->n_params, fn->captured,
                               c->sigs[f].has_site ? c->sigs[f].param_ty : NULL, f, &cc);
            for (int k = 0; k < c->sigs[f].n_clones; k++)
                clone_collect_body(c, &fn->body, fn->n_locals, fn->n_params, fn->captured,
                                   c->sigs[f].clones[k].param_ty, f, &cc);
        }
        int ret_changed = 0;
        for (int round = 0; round < 4; round++) {
            int ch = 0;
            for (int f = 0; f < n; f++) {
                FuncSig *sg = &c->sigs[f];
                const LuaFunc *fn = pr->funcs.items[f];
                for (int k = 0; k < sg->n_clones; k++) {
                    NumTy r = clone_compute_ret(c, fn, sg->clones[k].param_ty);
                    if (r != sg->clones[k].ret_ty) {
                        sg->clones[k].ret_ty = r;
                        ch = 1;
                        ret_changed = 1;
                    }
                }
            }
            if (!ch) break;
        }
        if (!added && !ret_changed) break;
    }
    free(eligible);
    free(pinned);
}

void infer_signatures(CG *c, const ParseResult *pr) {
    int n = (int)pr->funcs.count;
    c->n_sigs = n;
    c->sigs = xcalloc(n, sizeof *c->sigs);
    /* Which functions direct calls reach doesn't depend on the signatures:
     * a first fixpoint finds them, and a second runs with the others'
     * parameters as values of any kind. */
    init_signatures(c, pr, NULL);
    infer_fixpoint(c, pr);
    unsigned char *generic = xcalloc((size_t)n + 1, 1);
    for (int i = 0; i < n; i++) generic[i] = !c->sigs[i].has_site;
    init_signatures(c, pr, generic);
    infer_fixpoint(c, pr);
    free(generic);

    /* Finalize: a parameter with no narrowing evidence (NT_UNSET) becomes ANY,
     * and a function nothing direct-calls keeps its (dead) entries fully boxed —
     * matching the pre-unboxing output and avoiding stray unreachable entries. */
    for (int i = 0; i < n; i++) {
        FuncSig *sg = &c->sigs[i];
        if (!sg->has_site) {
            for (int p = 0; p < sg->n_params; p++) sg->param_ty[p] = NT_ANY;
            sg->ret_ty = NT_ANY;
        } else {
            for (int p = 0; p < sg->n_params; p++)
                if (sg->param_ty[p] == NT_UNSET) sg->param_ty[p] = NT_ANY;
        }
        const LuaFunc *fn = pr->funcs.items[i];
        for (int p = 0; p < sg->n_params; p++)
            sg->cell[p] = sg->cell[p] && sg->has_site && sg->param_ty[p] == NT_ANY && sg->num_hint[p] &&
                          param_num_use(c, fn, p);
    }
    infer_clones(c, pr);
}

void free_signatures(CG *c) {
    if (!c->sigs) return;
    for (int i = 0; i < c->n_sigs; i++) {
        free(c->sigs[i].param_ty);
        free(c->sigs[i].cell);
        free(c->sigs[i].num_hint);
    }
    free(c->sigs);
    c->sigs = NULL;
    c->n_sigs = 0;
}

/* ===== Int boxes =====
 * A local a closure captures lives in a $Box shared with the closure, so the
 * slot analyses above leave it boxed, and an integer from 2^30 up costs a
 * $LuaInt at every store (an RNG seed, a hash, a counter). A captured local
 * that only ever holds integers — declared by `local x = <int>`, and every
 * store to it, in its own function or a closure's, one int-typed value —
 * gets an $IBox instead: a $Box with an i64 the code reads and writes raw.
 *
 * Which stores are int-typed depends on the slot typing of the function
 * they are in, which depends on the int boxes it reads, so candidates (every
 * captured non-parameter local) are dropped until none is (ibox_settle). A
 * body is emitted with boxed parameters (its generic and fast entries) and,
 * when it has direct calls, with its signature's: the stores must be
 * int-typed under both. The signatures in turn are inferred reading the int
 * boxes (`return seed` returns an i64), so codegen_module alternates the two
 * until settling drops nothing: then the boxes hold under the signatures
 * inferred from them. */

static int fn_n_locals(const CG *c, int func_idx) {
    return func_idx == -1 ? c->pr->main_n_locals : c->pr->funcs.items[func_idx]->n_locals;
}

static unsigned char *ibox_row_mut(const CG *c, int func_idx) {
    if (func_idx == -1) return c->ibox_main;
    if (!c->ibox_fn || func_idx < 0 || func_idx >= c->n_ibox_fn) return NULL;
    return c->ibox_fn[func_idx];
}
const unsigned char *ibox_row(const CG *c, int func_idx) { return ibox_row_mut(c, func_idx); }

int slot_is_ibox(const CG *c, int slot) {
    const unsigned char *r = ibox_row(c, c->cur_func_idx);
    return r && slot >= 0 && slot < fn_n_locals(c, c->cur_func_idx) && r[slot];
}

int upval_is_ibox(CG *c, int u) {
    if (!c->ibox_fn || c->cur_func_idx < 0) return 0;
    int of, os;
    resolve_upval_origin(c, c->cur_func_idx, u, &of, &os);
    if (of < -1) return 0;
    const unsigned char *r = ibox_row(c, of);
    return r && os >= 0 && os < fn_n_locals(c, of) && r[os];
}

typedef struct {
    CG *c;
    int *changed;
} IboxPass;

static void ibox_drop(IboxPass *p, int func_idx, int slot) {
    unsigned char *r = ibox_row_mut(p->c, func_idx);
    if (r && slot >= 0 && slot < fn_n_locals(p->c, func_idx) && r[slot]) {
        r[slot] = 0;
        *p->changed = 1;
    }
}
static void ibox_drop_var(IboxPass *p, VarRef v) {
    if (v.kind == VAR_LOCAL) {
        ibox_drop(p, p->c->cur_func_idx, v.idx);
    } else if (v.kind == VAR_UPVAL && p->c->cur_func_idx >= 0) {
        int of, os;
        resolve_upval_origin(p->c, p->c->cur_func_idx, v.idx, &of, &os);
        if (of >= -1) ibox_drop(p, of, os);
    }
}

/* Drop the candidates a statement stores something other than one int into
 * (or declares other than by `local`). */
static void ibox_check_stmt(const Stmt *s, void *ctx) {
    IboxPass *p = ctx;
    CG *c = p->c;
    int fi = c->cur_func_idx;
    switch (s->kind) {
    case STMT_LOCAL: {
        int nn = s->as.local.n_names, nv = s->as.local.n_values;
        int last_call = nv > 0 && nn > nv && is_multival_tail(s->as.local.values[nv - 1]);
        int n_lead = last_call ? nv - 1 : nv;
        for (int i = 0; i < nn; i++) {
            int slot = s->as.local.local_idxs[i];
            if (!slot_is_ibox(c, slot)) continue;
            if (i >= n_lead || (s->as.local.attribs && s->as.local.attribs[i] == 2) ||
                !expr_is_int(c, s->as.local.values[i]))
                ibox_drop(p, fi, slot);
        }
        break;
    }
    case STMT_ASSIGN: {
        const AssignTarget *t = s->as.assign.targets;
        if (s->as.assign.n_targets == 1 && s->as.assign.n_values == 1) {
            if (t->kind == TGT_VAR && !expr_is_int(c, s->as.assign.values[0])) ibox_drop_var(p, t->as.var);
            break;
        }
        for (int i = 0; i < s->as.assign.n_targets; i++)
            if (t[i].kind == TGT_VAR) ibox_drop_var(p, t[i].as.var);
        break;
    }
    case STMT_LOCAL_FUNC: ibox_drop(p, fi, s->as.local_func.local_idx); break;
    case STMT_FOR_NUM: ibox_drop(p, fi, s->as.for_num.local_idx); break;
    case STMT_FOR_GEN:
        for (int i = 0; i < s->as.for_gen.n_names; i++) ibox_drop(p, fi, s->as.for_gen.local_idxs[i]);
        break;
    default: break;
    }
}

/* Check one body's stores with its slots typed from `param_seed`. */
static void ibox_check_body(CG *c, const Block *body, int n_locals, int n_params, const unsigned char *captured,
                            const NumTy *param_seed, int func_idx, int *changed) {
    const unsigned char *p_int = c->cur_is_int, *p_float = c->cur_is_float;
    const LuaFunc **p_fs = c->cur_func_slot, **p_uv = c->cur_upval_func;
    int p_nl = c->cur_n_locals, p_np = c->cur_n_params, p_fi = c->cur_func_idx;
    unsigned char *isint = xcalloc(n_locals ? n_locals : 1, 1);
    unsigned char *isfloat = xcalloc(n_locals ? n_locals : 1, 1);
    int nn;
    c->cur_func_slot = bind_slot_map(c, func_idx, &nn);
    c->cur_upval_func = func_idx >= 0 ? c->bind_upval[func_idx] : NULL;
    c->cur_func_idx = func_idx;
    c->cur_n_locals = n_locals;
    c->cur_n_params = n_params;
    compute_int_slots(c, body, n_locals, n_params, captured, isint, param_seed);
    c->cur_is_int = isint;
    compute_float_slots(c, body, n_locals, n_params, captured, isfloat, param_seed);
    c->cur_is_float = isfloat;
    walk_stmts(body, ibox_check_stmt, &(IboxPass){c, changed});
    c->cur_is_int = p_int;
    c->cur_is_float = p_float;
    c->cur_func_slot = p_fs;
    c->cur_upval_func = p_uv;
    c->cur_n_locals = p_nl;
    c->cur_n_params = p_np;
    c->cur_func_idx = p_fi;
    free(isint);
    free(isfloat);
}

/* Make every captured non-parameter local a candidate; returns 0 (and
 * leaves int boxes off) when there is none. */
int ibox_init(CG *c, const ParseResult *pr) {
    if (!c->opt_int) return 0;
    int n = (int)pr->funcs.count, any = 0;
    c->n_ibox_fn = n;
    c->ibox_fn = xcalloc(n ? n : 1, sizeof *c->ibox_fn);
    c->ibox_main = xcalloc(pr->main_n_locals ? pr->main_n_locals : 1, 1);
    for (int i = 0; i < pr->main_n_locals; i++)
        if (pr->main_captured && pr->main_captured[i]) c->ibox_main[i] = 1, any = 1;
    for (int f = 0; f < n; f++) {
        const LuaFunc *fn = pr->funcs.items[f];
        c->ibox_fn[f] = xcalloc(fn->n_locals ? fn->n_locals : 1, 1);
        for (int i = fn->n_params; i < fn->n_locals; i++)
            if (fn->captured && fn->captured[i]) c->ibox_fn[f][i] = 1, any = 1;
    }
    if (!any) free_ibox(c);
    return any;
}

/* Drop the candidates whose stores aren't all int-typed under the current
 * signatures, to a fixpoint; returns whether any was dropped. */
int ibox_settle(CG *c, const ParseResult *pr) {
    int n = (int)pr->funcs.count, dropped = 0, changed = 1;
    while (changed) {
        changed = 0;
        ibox_check_body(c, &pr->main_body, pr->main_n_locals, 0, pr->main_captured, NULL, -1, &changed);
        for (int f = 0; f < n; f++) {
            const LuaFunc *fn = pr->funcs.items[f];
            ibox_check_body(c, &fn->body, fn->n_locals, fn->n_params, fn->captured, NULL, f, &changed);
            if (c->sigs && c->sigs[f].has_site) {
                ibox_check_body(c, &fn->body, fn->n_locals, fn->n_params, fn->captured, c->sigs[f].param_ty, f,
                                &changed);
                for (int k = 0; k < c->sigs[f].n_clones; k++)
                    ibox_check_body(c, &fn->body, fn->n_locals, fn->n_params, fn->captured,
                                    c->sigs[f].clones[k].param_ty, f, &changed);
            }
        }
        dropped |= changed;
    }
    return dropped;
}

void free_ibox(CG *c) {
    if (c->ibox_fn)
        for (int f = 0; f < c->n_ibox_fn; f++) free(c->ibox_fn[f]);
    free(c->ibox_fn);
    free(c->ibox_main);
    c->ibox_fn = NULL;
    c->ibox_main = NULL;
    c->n_ibox_fn = 0;
}

/* ===== Functions a float version of a loop may call =====
 * layout_float_loop admits a call when it can't run user code or change
 * anything visible: every parameter a typed number (so its operators can't
 * reach a metamethod), and a body of locals, number literals, arithmetic,
 * comparisons and control flow, calling only math builtins and other such
 * functions. No table access, globals, strings, concatenation or `#`; an
 * upvalue only as a callee. (Errors it raises, it raises in either
 * version, at the same point.) */
typedef struct {
    CG *c;
    int pure;
} PureScan;
static void pure_expr(const Expr *e, void *ctx);
static void pure_stmt(const Stmt *s, void *ctx) {
    PureScan *p = ctx;
    switch (s->kind) {
    case STMT_LOCAL:
        if (s->as.local.attribs) p->pure = 0;
        break;
    case STMT_ASSIGN:
        for (int i = 0; i < s->as.assign.n_targets; i++)
            if (s->as.assign.targets[i].kind != TGT_VAR || s->as.assign.targets[i].as.var.kind != VAR_LOCAL) p->pure = 0;
        break;
    case STMT_IF:
    case STMT_WHILE:
    case STMT_REPEAT:
    case STMT_FOR_NUM:
    case STMT_DO:
    case STMT_RETURN:
    case STMT_BREAK: break;
    default: p->pure = 0; break;
    }
    if (p->pure) for_each_own_expr(s, pure_expr, ctx);
}
static void pure_expr(const Expr *e, void *ctx) {
    PureScan *p = ctx;
    if (!p->pure) return;
    switch (e->kind) {
    case EXPR_INT:
    case EXPR_FLOAT:
    case EXPR_TRUE:
    case EXPR_FALSE:
    case EXPR_NIL: return;
    case EXPR_VAR:
        if (e->as.var.kind != VAR_LOCAL) p->pure = 0;
        return;
    case EXPR_BINOP:
        if (e->as.binop.op == BIN_CONCAT) p->pure = 0;
        break;
    case EXPR_UNOP:
        if (e->as.unop.op == UN_LEN) p->pure = 0;
        break;
    case EXPR_CALL: {
        if (callee_math_kind(p->c, e->as.call.callee) == MB_NONE) {
            int maybe_nil = 1, f = layout_call_target(p->c, e, &maybe_nil);
            if (f < 0 || maybe_nil || !fn_float_pure(p->c, p->c->pr->funcs.items[f])) {
                p->pure = 0;
                return;
            }
        }
        for (size_t i = 0; i < e->as.call.nargs; i++) pure_expr(e->as.call.args[i], ctx);
        return; /* the callee: a variable read */
    }
    default: p->pure = 0; return;
    }
    for_each_subexpr(e, pure_expr, ctx);
}
int fn_float_pure(CG *c, const LuaFunc *fn) {
    int f = fn->func_idx;
    if (f < 0 || f >= c->n_sigs || fn->is_vararg) return 0;
    if (!c->float_pure) c->float_pure = xcalloc((size_t)c->n_sigs + 1, 1);
    if (c->float_pure[f]) return c->float_pure[f] == 1; /* 3 (in progress): recursion, not pure */
    const FuncSig *sg = &c->sigs[f];
    int ok = sg->has_site;
    for (int p = 0; ok && p < sg->n_params; p++) ok = sg->param_ty[p] == NT_INT || sg->param_ty[p] == NT_FLOAT;
    if (!ok) {
        c->float_pure[f] = 2;
        return 0;
    }
    c->float_pure[f] = 3;
    PureScan p = {c, 1};
    walk_stmts(&fn->body, pure_stmt, &p);
    c->float_pure[f] = p.pure ? 1 : 2;
    return p.pure;
}
