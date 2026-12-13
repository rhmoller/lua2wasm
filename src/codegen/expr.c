/* Expression emission: literals, variables and assignment targets, operators
 * and comparisons, calls and tail calls, closures, table reads and
 * constructors, and the unboxed int / float expression trees. */
#include "internal.h"

/* ----- literal emission ----- */
static void emit_int_literal(CG *c, int64_t v, int depth) {
    emit_indent(c, depth);
    if (i31_fits(v)) {
        wat_appendf(c->w, "(ref.i31 (i32.const %lld))\n", (long long)v);
    } else {
        wat_appendf(c->w, "(struct.new $LuaInt (i64.const %lld))\n", (long long)v);
    }
}

static void emit_float_literal(CG *c, double v, int depth) {
    emit_linef(c, depth, "(struct.new $LuaFloat (f64.const %.17g))\n", v);
}

/* A fresh inline cache for a constant-key access site, as the expression
 * passing it (`(global.get $ic_N)`), or NULL when the specializer is off
 * (-O0 keeps the uncached setters/getters). */
const char *ic_new(CG *c, char *buf, size_t bufsz) {
    if (!c->opt_int) return NULL;
    snprintf(buf, bufsz, "(global.get $ic_%d)", c->n_ics++);
    return buf;
}

/* Emit a constant string as one folded line indented to `depth`. */
void emit_string_literal(CG *c, const char *bytes, size_t len, int depth) {
    char eb[160];
    emit_linef(c, depth, "%s\n", kstr_expr(c, bytes, len, eb, sizeof eb));
}

/* ----- variable read / write -----
 * VAR_UPVAL is only emitted inside user functions (parser guarantees this:
 * main has no upvalues to capture).
 */
/* Emit the constant-string key carrying the name of a global (one line, no
 * indentation). Used by every global read/write. */
void emit_global_key(CG *c, const char *name, size_t name_len) {
    char eb[160];
    wat_appendf(c->w, "%s\n", kstr_expr(c, name, name_len, eb, sizeof eb));
}

static void emit_global_read(CG *c, const char *name, size_t name_len, int depth) {
    emit_line(c, depth, "(call $tab_get (ref.as_non_null (global.get $g_globals))\n");
    emit_indent(c, depth + 1);
    emit_global_key(c, name, name_len);
    emit_line(c, depth, ")\n");
}

/* The $IBox of a variable held in one (analysis.c, "int boxes"), inline: the
 * local, or the closure's upvalue cast to it. */
void emit_ibox_ref(CG *c, VarKind kind, int idx) {
    if (kind == VAR_UPVAL)
        wat_appendf(c->w,
                    "(ref.cast (ref $IBox) (array.get $UpvalArr "
                    "(struct.get $LuaClosure $upvals (local.get $closure)) (i32.const %d)))",
                    idx);
    else wat_appendf(c->w, "(local.get $L%d)", idx);
}

static void emit_var_read(CG *c, VarKind kind, int idx, int depth) {
    switch (kind) {
    case VAR_LOCAL:
        if (slot_is_maybe(c, idx)) {
            emit_maybe_slot_box(c, idx, depth);
            break;
        }
        emit_indent(c, depth);
        if (slot_is_boxed(c, idx)) {
            wat_appendf(c->w, "(struct.get $Box $v (local.get $L%d))\n", idx);
        } else {
            wat_appendf(c->w, "(local.get $L%d)\n", idx);
        }
        break;
    case VAR_UPVAL:
        emit_linef(c, depth, "(struct.get $Box $v (array.get $UpvalArr "
                             "(struct.get $LuaClosure $upvals (local.get $closure)) "
                             "(i32.const %d)))\n",
                   idx);
        break;
    case VAR_BUILTIN: {
        /* Read via $g_globals so user reassignment is honoured. */
        const char *name = builtin_name(idx);
        emit_global_read(c, name, strlen(name), depth);
        break;
    }
    case VAR_GLOBAL: {
        const char *name = c->pr->globals.items[idx].name;
        size_t nl = c->pr->globals.items[idx].name_len;
        emit_global_read(c, name, nl, depth);
        break;
    }
    }
}

/* Emit code that pushes the (ref $Box) for the named binding (not its value).
 * Used for upvalue capture into a child closure. Globals and builtins don't
 * have boxes. Invariant: any local reached here must have been flagged
 * captured during name resolution, so it really is boxed at codegen time. */
static void emit_box_ref(CG *c, VarKind kind, int idx, int depth) {
    emit_indent(c, depth);
    switch (kind) {
    case VAR_LOCAL:
        if (!slot_is_boxed(c, idx)) {
            cg_error(c, "internal: emit_box_ref on unboxed local");
            return;
        }
        wat_appendf(c->w, "(local.get $L%d)\n", idx);
        break;
    case VAR_UPVAL:
        wat_appendf(c->w,
                    "(array.get $UpvalArr "
                    "(struct.get $LuaClosure $upvals (local.get $closure)) "
                    "(i32.const %d))\n",
                    idx);
        break;
    case VAR_BUILTIN:
    case VAR_GLOBAL:
        cg_error(c, "cannot take a box reference to a builtin/global");
        break;
    }
}

/* Whether a store target `t[k] = v` takes the inline array-part path: 1 for
 * an int-typed key, 2 for a maybe-typed local key, 0 otherwise. */
static int target_int_key(CG *c, const AssignTarget *t) {
    if (t->kind != TGT_INDEX) return 0;
    const Expr *k = t->as.index.key;
    if (k->kind == EXPR_STRING && k->as.s.len <= KSTR_MAX) return 0;
    if (k->kind == EXPR_VAR && k->as.var.kind == VAR_LOCAL && slot_is_maybe(c, k->as.var.idx)) return 2;
    return c->opt_int && expr_is_int(c, k) ? 1 : 0;
}

/* Open the "store to this target" expression. The caller must then emit the
 * value expression as a child, then call emit_target_close(). */
void emit_target_open(CG *c, const AssignTarget *t, int depth) {
    if (t->kind == TGT_VAR) {
        switch (t->as.var.kind) {
        case VAR_LOCAL:
            if (slot_is_ibox(c, t->as.var.idx)) {
                cg_error(c, "internal: int box in a generic store");
                return;
            }
            if (slot_is_maybe(c, t->as.var.idx)) {
                /* The analysis kills a maybe slot on every multi-value store
                 * path, so only single stores (emit_maybe_store) reach one. */
                cg_error(c, "internal: maybe-typed slot in a generic store");
                return;
            }
            if (slot_is_boxed(c, t->as.var.idx)) {
                emit_line(c, depth, "(struct.set $Box $v\n");
                emit_box_ref(c, VAR_LOCAL, t->as.var.idx, depth + 1);
            } else {
                emit_linef(c, depth, "(local.set $L%d\n", t->as.var.idx);
            }
            break;
        case VAR_UPVAL:
            if (upval_is_ibox(c, t->as.var.idx)) {
                cg_error(c, "internal: int box in a generic store");
                return;
            }
            emit_line(c, depth, "(struct.set $Box $v\n");
            emit_box_ref(c, t->as.var.kind, t->as.var.idx, depth + 1);
            break;
        case VAR_BUILTIN:
        case VAR_GLOBAL: {
            /* Assignment to any global (including a name that
             * happens to also be a builtin like `print`) routes
             * through $g_globals via $tab_set. */
            const char *name;
            size_t name_len;
            if (t->as.var.kind == VAR_BUILTIN) {
                name = builtin_name(t->as.var.idx);
                name_len = strlen(name);
            } else {
                name = c->pr->globals.items[t->as.var.idx].name;
                name_len = c->pr->globals.items[t->as.var.idx].name_len;
            }
            emit_line(c, depth, "(call $tab_set (ref.as_non_null (global.get $g_globals))\n");
            emit_indent(c, depth + 1);
            emit_global_key(c, name, name_len);
            break;
        }
        }
    } else if (t->as.index.key->kind == EXPR_STRING && t->as.index.key->as.s.len <= KSTR_MAX) {
        /* Constant string key: $lua_tabset_sk stores to the hash part directly
         * when there is no metatable, else dispatches __newindex; the
         * inline-cached $lua_tabset_ic first tries the site's cached slot. */
        char icb[48], lab[32];
        const char *ic = ic_new(c, icb, sizeof icb);
        const char *la = ic ? layout_access(c, LACC_WRITE, t->as.index.table, t->as.index.key->as.s.bytes,
                                            t->as.index.key->as.s.len, lab, sizeof lab)
                            : NULL;
        emit_indent(c, depth);
        if (ic) wat_appendf(c->w, "(call %s %s\n", la ? la : "$lua_tabset_ic", ic);
        else wat_append(c->w, "(call $lua_tabset_sk\n");
        emit_expr(c, t->as.index.table, depth + 1);
        emit_string_literal(c, t->as.index.key->as.s.bytes, t->as.index.key->as.s.len, depth + 1);
    } else if (target_int_key(c, t)) {
        /* Int-typed or maybe-typed key: the table (and an int key) go on the
         * stack, the caller emits the value, and emit_target_close stores
         * through the inline array-part path (arrays.c). */
        emit_expr(c, t->as.index.table, depth);
        if (target_int_key(c, t) == 1) emit_int_expr(c, t->as.index.key, depth);
    } else {
        /* User-code assignment goes through \$lua_tabset so __newindex
         * has a chance to fire. Table constructors emit \$tab_set
         * directly since freshly built tables have no metatable. */
        emit_line(c, depth, "(call $lua_tabset\n");
        emit_expr(c, t->as.index.table, depth + 1);
        emit_expr(c, t->as.index.key, depth + 1);
    }
}
/* Close an emit_target_open() expression (the same target). */
void emit_target_close(CG *c, const AssignTarget *t, int depth) {
    int ik = target_int_key(c, t);
    if (!ik) {
        emit_line(c, depth, ")\n");
        return;
    }
    MCell kc = ik == 2 ? mcell_slot(t->as.index.key->as.var.idx) : (MCell){0};
    emit_line(c, depth, "local.set $ix_v\n");
    if (ik == 1) emit_line(c, depth, "local.set $ix_k\n");
    emit_line(c, depth, "local.set $ix_t\n");
    emit_ix_set(c, "(local.get $ix_t)", ik == 1 ? (IxKey){.i = "(local.get $ix_k)"} : (IxKey){.cell = &kc},
                "(local.get $ix_v)", depth);
}

/* ----- binary / unary ops ----- */
const char *binop_helper(BinOp op) {
    switch (op) {
    case BIN_ADD: return "$lua_add";
    case BIN_SUB: return "$lua_sub";
    case BIN_MUL: return "$lua_mul";
    case BIN_DIV: return "$lua_div";
    case BIN_FDIV: return "$lua_fdiv";
    case BIN_MOD: return "$lua_mod";
    case BIN_POW: return "$lua_pow";
    case BIN_CONCAT: return "$lua_concat";
    case BIN_EQ: return "$lua_eq";
    case BIN_NEQ: return "$lua_neq";
    case BIN_LT: return "$lua_lt";
    case BIN_LE: return "$lua_le";
    case BIN_GT: return "$lua_gt";
    case BIN_GE: return "$lua_ge";
    case BIN_BAND: return "$lua_band";
    case BIN_BOR: return "$lua_bor";
    case BIN_BXOR: return "$lua_bxor";
    case BIN_SHL: return "$lua_shl";
    case BIN_SHR: return "$lua_shr";
    /* BIN_AND / BIN_OR are short-circuiting and handled in emit_binop
     * before reaching here; any other value is a codegen bug. */
    default: return NULL;
    }
}

/* ----- comparisons ----- */

int is_cmp_op(BinOp op) {
    switch (op) {
    case BIN_LT:
    case BIN_LE:
    case BIN_GT:
    case BIN_GE:
    case BIN_EQ:
    case BIN_NEQ: return 1;
    default: return 0;
    }
}

/* The spellings of comparison operator `op` (is_cmp_op). */
const CmpOp *cmp_op(BinOp op) {
    static const CmpOp LT = {"i64.lt_s", "f64.lt", "$int_lt_float", "$float_lt_int", 0};
    static const CmpOp LE = {"i64.le_s", "f64.le", "$int_le_float", "$float_le_int", 0};
    static const CmpOp GT = {"i64.gt_s", "f64.gt", "$int_gt_float", "$float_gt_int", 0};
    static const CmpOp GE = {"i64.ge_s", "f64.ge", "$int_ge_float", "$float_ge_int", 0};
    static const CmpOp EQ = {"i64.eq", "f64.eq", "$int_eq_float", "$float_eq_int", 0};
    static const CmpOp NE = {"i64.ne", "f64.ne", "$int_eq_float", "$float_eq_int", 1};
    switch (op) {
    case BIN_LT: return &LT;
    case BIN_LE: return &LE;
    case BIN_GT: return &GT;
    case BIN_GE: return &GE;
    case BIN_EQ: return &EQ;
    default: return &NE;
    }
}

/* An integer literal that converts to f64 exactly (|v| <= 2^53), so comparing
 * it with a float as two doubles gives Lua's exact int-vs-float answer. */
int expr_is_exact_f64_int_literal(const Expr *e) {
    const int64_t lim = (int64_t)1 << 53;
    return e->kind == EXPR_INT && e->as.i_val >= -lim && e->as.i_val <= lim;
}

/* The operand types of a comparison whose operands are both unboxed numbers
 * (CMP_NONE when they aren't). */
typedef enum { CMP_NONE,
               CMP_INT,
               CMP_FLOAT,
               CMP_INT_FLOAT,
               CMP_FLOAT_INT } CmpKind;

static CmpKind cmp_numeric_kind(CG *c, const Expr *e) {
    if (!c->opt_int || e->kind != EXPR_BINOP || !is_cmp_op(e->as.binop.op)) return CMP_NONE;
    const Expr *l = e->as.binop.lhs, *r = e->as.binop.rhs;
    if (expr_is_int(c, l) && expr_is_int(c, r)) return CMP_INT;
    if (expr_is_float(c, l) && expr_is_float(c, r)) return CMP_FLOAT;
    if (expr_is_int(c, l) && expr_is_float(c, r)) return CMP_INT_FLOAT;
    if (expr_is_float(c, l) && expr_is_int(c, r)) return CMP_FLOAT_INT;
    return CMP_NONE;
}

/* Emit a typed numeric comparison (cmp_numeric_kind != CMP_NONE) as a raw
 * i32. An int-vs-float one is an f64 compare when the integer is a literal
 * that converts exactly, else the exact mixed helper. */
static void emit_pc_msg(CG *c, const Expr *e, int depth);
static void emit_cmp_i32_in(CG *c, const Expr *e, int depth, CmpKind kind);

/* --check-proofs: the typed comparison through a helper that also asks the
 * runtime (proofs.c), spelled as emit_cmp_i32_in spells it inline. */
static void emit_cmp_i32_checked(CG *c, const Expr *e, int depth, CmpKind kind) {
    const CmpOp *op = cmp_op(e->as.binop.op);
    const Expr *l = e->as.binop.lhs, *r = e->as.binop.rhs;
    char name[48], native[160];
    const char *ta = "i64", *tb = "i64";
    const char *opname = binop_helper(e->as.binop.op) + 5;
    switch (kind) {
    case CMP_INT:
        snprintf(name, sizeof name, "$pc_cmp_ii_%s", opname);
        snprintf(native, sizeof native, "(%s (local.get $a) (local.get $b))", op->i64);
        break;
    case CMP_FLOAT:
        ta = tb = "f64";
        snprintf(name, sizeof name, "$pc_cmp_ff_%s", opname);
        snprintf(native, sizeof native, "(%s (local.get $a) (local.get $b))", op->f64);
        break;
    default: {
        int int_left = kind == CMP_INT_FLOAT;
        ta = int_left ? "i64" : "f64";
        tb = int_left ? "f64" : "i64";
        if (expr_is_exact_f64_int_literal(int_left ? l : r)) {
            snprintf(name, sizeof name, "$pc_cmp_%s_lit_%s", int_left ? "if" : "fi", opname);
            snprintf(native, sizeof native, int_left ? "(%s (f64.convert_i64_s (local.get $a)) (local.get $b))" : "(%s (local.get $a) (f64.convert_i64_s (local.get $b)))",
                     op->f64);
        } else {
            snprintf(name, sizeof name, "$pc_cmp_%s_%s", int_left ? "if" : "fi", opname);
            snprintf(native, sizeof native, "%s(call %s (local.get $a) (local.get $b))%s", op->negate ? "(i32.eqz " : "",
                     int_left ? op->int_float : op->float_int, op->negate ? ")" : "");
        }
    }
    }
    emit_linef(c, depth, "(call %s\n", pc_helper(c, name, ta, tb, "i32", native, binop_helper(e->as.binop.op)));
    if (strcmp(ta, "i64") == 0) emit_int_expr(c, l, depth + 1);
    else emit_num_as_f64(c, l, depth + 1);
    if (strcmp(tb, "i64") == 0) emit_int_expr(c, r, depth + 1);
    else emit_num_as_f64(c, r, depth + 1);
    emit_pc_msg(c, e, depth + 1);
    emit_line(c, depth, ")\n");
}

static void emit_cmp_i32(CG *c, const Expr *e, int depth, CmpKind kind) {
    ex_op(c, e, OPC_NATIVE);
    if (c->check) emit_cmp_i32_checked(c, e, depth, kind);
    else emit_cmp_i32_in(c, e, depth, kind);
}

static void emit_cmp_i32_in(CG *c, const Expr *e, int depth, CmpKind kind) {
    const CmpOp *op = cmp_op(e->as.binop.op);
    const Expr *l = e->as.binop.lhs, *r = e->as.binop.rhs;
    if (kind == CMP_INT_FLOAT || kind == CMP_FLOAT_INT) {
        int int_left = kind == CMP_INT_FLOAT;
        if (expr_is_exact_f64_int_literal(int_left ? l : r)) {
            emit_linef(c, depth, "(%s\n", op->f64);
            emit_num_as_f64(c, l, depth + 1);
            emit_num_as_f64(c, r, depth + 1);
        } else {
            emit_linef(c, depth, "%s(call %s\n", op->negate ? "(i32.eqz " : "",
                       int_left ? op->int_float : op->float_int);
            if (int_left) {
                emit_int_expr(c, l, depth + 1);
                emit_float_expr(c, r, depth + 1);
            } else {
                emit_float_expr(c, l, depth + 1);
                emit_int_expr(c, r, depth + 1);
            }
            if (op->negate) emit_line(c, depth, ")\n");
        }
        emit_line(c, depth, ")\n");
        return;
    }
    emit_linef(c, depth, "(%s\n", kind == CMP_INT ? op->i64 : op->f64);
    if (kind == CMP_INT) {
        emit_int_expr(c, e->as.binop.lhs, depth + 1);
        emit_int_expr(c, e->as.binop.rhs, depth + 1);
    } else {
        emit_num_as_f64(c, e->as.binop.lhs, depth + 1);
        emit_num_as_f64(c, e->as.binop.rhs, depth + 1);
    }
    emit_line(c, depth, ")\n");
}

/* Emit `e` as an i32 truthiness (0/1). A numeric comparison becomes a direct
 * iXX/fXX compare, skipping the boxed boolean and $lua_truthy. */
/* `type(x) == "name"` (or ~=, either way round) with `type` the builtin
 * nothing replaces and one argument: the kind of name ($type_is), -2 for a
 * name no value has here (no threads or userdata), -1 when e isn't one.
 * *x is the argument. */
static int type_test_kind(CG *c, const Expr *e, const Expr **x) {
    if (e->kind != EXPR_BINOP || (e->as.binop.op != BIN_EQ && e->as.binop.op != BIN_NEQ)) return -1;
    const Expr *call = e->as.binop.lhs, *name = e->as.binop.rhs;
    if (call->kind == EXPR_STRING) {
        const Expr *t = call;
        call = name;
        name = t;
    }
    if (call->kind != EXPR_CALL || name->kind != EXPR_STRING || call->as.call.nargs != 1 ||
        is_multival_tail(call->as.call.args[0]))
        return -1;
    int b = frozen_builtin_of(c, call->as.call.callee);
    if (b < 0 || builtin_class(b) != BLT_TOPLEVEL || strcmp(builtin_name(b), "type") != 0) return -1;
    static const char *const NAMES[] = {"nil", "boolean", "number", "string", "table", "function"};
    *x = call->as.call.args[0];
    for (int k = 0; k < 6; k++)
        if (strlen(NAMES[k]) == name->as.s.len && memcmp(NAMES[k], name->as.s.bytes, name->as.s.len) == 0) return k;
    return -2;
}

/* `v == "literal"` / `~=` (either way round): the other operand, else NULL. */
static const Expr *eq_lit_operand(const Expr *e) {
    if (e->kind != EXPR_BINOP || (e->as.binop.op != BIN_EQ && e->as.binop.op != BIN_NEQ)) return NULL;
    const Expr *l = e->as.binop.lhs, *r = e->as.binop.rhs;
    if (r->kind == EXPR_STRING && r->as.s.len <= KSTR_MAX) return l;
    if (l->kind == EXPR_STRING && l->as.s.len <= KSTR_MAX) return r;
    return NULL;
}

/* Such a comparison as an i32: identity, else the bytes ($eq_lit_str). */
static int emit_eq_lit(CG *c, const Expr *e, int depth) {
    const Expr *v = eq_lit_operand(e);
    if (!v || !c->opt_int) return 0;
    const Expr *lit = v == e->as.binop.lhs ? e->as.binop.rhs : e->as.binop.lhs;
    int neq = e->as.binop.op == BIN_NEQ;
    char kb[160];
    if (neq) emit_line(c, depth, "(i32.eqz\n");
    emit_line(c, depth + neq, "(call $eq_lit_str\n");
    emit_expr(c, v, depth + neq + 1);
    emit_linef(c, depth + neq + 1, "%s)\n", kstr_expr(c, lit->as.s.bytes, lit->as.s.len, kb, sizeof kb));
    if (neq) emit_line(c, depth, ")\n");
    return 1;
}

/* Such a test as an i32 (1: true). */
static int emit_type_test(CG *c, const Expr *e, int depth) {
    const Expr *x;
    int k = type_test_kind(c, e, &x);
    if (k == -1) return 0;
    int neq = e->as.binop.op == BIN_NEQ;
    if (k == -2) { /* the argument is still evaluated */
        emit_line(c, depth, "(block (result i32)\n");
        emit_line(c, depth + 1, "(drop\n");
        emit_expr(c, x, depth + 2);
        emit_line(c, depth + 1, ")\n");
        emit_linef(c, depth + 1, "(i32.const %d))\n", neq);
        return 1;
    }
    if (neq) emit_line(c, depth, "(i32.eqz\n");
    emit_line(c, depth + neq, "(call $type_is\n");
    emit_expr(c, x, depth + neq + 1);
    emit_linef(c, depth + neq + 1, "(i32.const %d))\n", k);
    if (neq) emit_line(c, depth, ")\n");
    return 1;
}

void emit_truthy(CG *c, const Expr *e, int depth) {
    if (e->kind == EXPR_UNOP && e->as.unop.op == UN_NOT) {
        emit_line(c, depth, "(i32.eqz\n");
        emit_truthy(c, e->as.unop.operand, depth + 1);
        emit_line(c, depth, ")\n");
        return;
    }
    if (e->kind == EXPR_BINOP && (e->as.binop.op == BIN_AND || e->as.binop.op == BIN_OR)) {
        emit_line(c, depth, "(if (result i32)\n");
        emit_truthy(c, e->as.binop.lhs, depth + 1);
        if (e->as.binop.op == BIN_OR) {
            emit_line(c, depth + 1, "(then (i32.const 1))\n");
            emit_line(c, depth + 1, "(else\n");
            emit_truthy(c, e->as.binop.rhs, depth + 2);
            emit_line(c, depth + 1, "))\n");
        } else {
            emit_line(c, depth + 1, "(then\n");
            emit_truthy(c, e->as.binop.rhs, depth + 2);
            emit_line(c, depth + 1, ")\n");
            emit_line(c, depth + 1, "(else (i32.const 0)))\n");
        }
        return;
    }
    if (emit_type_test(c, e, depth)) return;
    if (emit_eq_lit(c, e, depth)) return;
    if (e->kind == EXPR_BINOP && is_cmp_op(e->as.binop.op) && expr_involves_maybe(c, e)) {
        emit_maybe_cmp_block(c, e, depth);
        return;
    }
    CmpKind k = cmp_numeric_kind(c, e);
    if (k) {
        emit_cmp_i32(c, e, depth, k);
        return;
    }
    if (c->opt_int && e->kind == EXPR_INDEX && frozen_builtin_of(c, e) < 0 &&
        !(e->as.index.key->kind == EXPR_STRING && e->as.index.key->as.s.len <= KSTR_MAX)) {
        const Expr *key = e->as.index.key;
        if (expr_is_int(c, key)) {
            ex_index(c, e, IDX_ARRAY);
            emit_line(c, depth, "(call $lua_index_ik_truthy\n");
            emit_expr(c, e->as.index.table, depth + 1);
            emit_int_expr(c, key, depth + 1);
            emit_linef(c, depth + 1, "(i32.const %d))\n", e->line);
            return;
        }
        if (!(key->kind == EXPR_VAR && key->as.var.kind == VAR_LOCAL && slot_is_maybe(c, key->as.var.idx))) {
            ex_index(c, e, IDX_KEY);
            emit_line(c, depth, "(call $lua_index_truthy\n");
            emit_expr(c, e->as.index.table, depth + 1);
            emit_expr(c, key, depth + 1);
            emit_linef(c, depth + 1, "(i32.const %d))\n", e->line);
            return;
        }
    }
    emit_expr(c, e, depth);
    emit_line(c, depth, "(call $lua_truthy)\n");
}

/* Concatenate `parts[0..k)` (already in source order): up to four at once
 * ($lua_concat / 3 / 4), a longer chain as its first three plus the rest. */
static void emit_concat_parts(CG *c, const Expr *const *parts, int k, int depth) {
    emit_line(c, depth, k == 2 ? "(call $lua_concat\n" : k == 3 ? "(call $lua_concat3\n"
                                                                : "(call $lua_concat4\n");
    int direct = k <= 4 ? k : 3;
    for (int i = 0; i < direct; i++) emit_expr(c, parts[i], depth + 1);
    if (k > 4) emit_concat_parts(c, parts + 3, k - 3, depth + 1);
    emit_line(c, depth, ")\n");
}

/* `a op b`, `-a` or `#a` whose metamethod the table-layout analysis pins
 * (layout.c, prove_metamethod): the operands are evaluated, in order, into
 * temporaries typed as the handler's parameters, then the handler is read
 * from the table operand's metatable (a present key, so a raw read: through
 * an inline cache) and called through its direct entry, counted against the
 * stack budget as the generic metamethod call is ($call_mm1, which pushes no
 * frame entry either). A unary operator passes its operand twice, as Lua
 * does. 0 (emitting nothing) when the handler's signature doesn't fit. */
static int closure_known(CG *c, const Expr *e, const LuaFunc *K);

static int metamethod_clone(CG *c, const LuaFunc *K, const Expr *const *ops, int n_ops, int unary) {
    const FuncSig *sg = target_sig(c, K);
    if (!sg || sg->n_clones == 0) return -1;
    for (int ci = 0; ci < sg->n_clones; ci++) {
        const FuncClone *cl = &sg->clones[ci];
        if (unary && K->n_params >= 2 && cl->param_ty[1] != NT_ANY) continue;
        int ok = 1;
        for (int i = 0; i < K->n_params && ok; i++) {
            NumTy pt = cl->param_ty[i];
            if (i >= n_ops) {
                if (pt != NT_ANY) ok = 0;
            } else if (pt == NT_INT) {
                if (!expr_is_int(c, ops[i])) ok = 0;
            } else if (pt == NT_FLOAT) {
                if (!expr_is_float(c, ops[i])) ok = 0;
            }
        }
        if (ok) return ci;
    }
    return -1;
}

static int emit_direct_metamethod(CG *c, const Expr *e, int depth) {
    int rhs = 0, nilable = 0;
    int f = layout_metamethod(c, e, &rhs, &nilable);
    if (f < 0) return 0;
    const LuaFunc *K = c->pr->funcs.items[f];
    const FuncSig *sg = target_sig(c, K);
    if (!sg || K->is_vararg) return 0;
    int unary = e->kind == EXPR_UNOP;
    const Expr *ops[2] = {unary ? e->as.unop.operand : e->as.binop.lhs, unary ? NULL : e->as.binop.rhs};
    int n_ops = unary ? 1 : 2;
    int ci = metamethod_clone(c, K, ops, n_ops, unary);
    const NumTy *sig_pt = ci >= 0 ? sg->clones[ci].param_ty : sg->param_ty;
    const unsigned char *cell = ci >= 0 ? sg->clones[ci].cell : sg->cell;
    NumTy ret_ty = ci >= 0 ? sg->clones[ci].ret_ty : sg->ret_ty;
    /* argument i's operand: a unary operator passes its one operand twice */
    NumTy pt[2] = {NT_ANY, NT_ANY};
    for (int i = 0; i < 2 && i < K->n_params; i++) pt[i] = sig_pt ? sig_pt[i] : NT_ANY;
    if (unary && pt[1] != NT_ANY) return 0;
    if (ci < 0) {
        for (int i = 0; i < n_ops; i++) {
            if (pt[i] == NT_INT && !expr_is_int(c, ops[i])) return 0;
            if (pt[i] == NT_FLOAT && !expr_is_int(c, ops[i]) && !expr_is_float(c, ops[i])) return 0;
        }
    }
    const char *event = unary ? (e->as.unop.op == UN_NEG ? "__unm" : "__len") : binop_event(e->as.binop.op);
    if (!unary || e->as.unop.op == UN_NEG) ex_op(c, e, OPC_GENERIC); /* as the generic path counts */
    int k = mt_alloc(c, 2);
    MCell t[2] = {mcell_tmp(k), mcell_tmp(k + 1)};
    for (int i = 0; i < n_ops; i++) {
        if (cell && i < K->n_params && cell[i]) { /* the operand as a cell (FuncSig.cell) */
            emit_line(c, depth, "(block\n");      /* one folded instruction: this may be an operand */
            emit_maybe_lower(c, ops[i], &t[i], depth + 1);
            emit_line(c, depth, ")\n");
            continue;
        }
        const char *dst = pt[i] == NT_INT ? t[i].si : pt[i] == NT_FLOAT ? t[i].sf
                                                                        : t[i].sb;
        emit_linef(c, depth, "(local.set %s\n", dst);
        if (pt[i] == NT_INT) emit_int_expr(c, ops[i], depth + 1);
        else if (pt[i] == NT_FLOAT) emit_num_as_f64(c, ops[i], depth + 1);
        else emit_expr(c, ops[i], depth + 1);
        emit_line(c, depth, ")\n");
    }
    const char *box = ret_ty == NT_INT ? "(call $make_int\n" : ret_ty == NT_FLOAT ? "(call $make_float\n"
                                                                                  : NULL;
    char icb[48], kb[160];
    const char *ic = ic_new(c, icb, sizeof icb);
    if (nilable) { /* a nil table operand: the generic operator (raises, or the other operand's handler) */
        emit_linef(c, depth, "(if (result anyref) (ref.is_null %s)\n", t[rhs].b);
        emit_linef(c, depth + 1, "(then (call %s", unary ? (e->as.unop.op == UN_NEG ? "$lua_neg" : "$lua_len") : binop_helper(e->as.binop.op));
        for (int i = 0; i < n_ops; i++) {
            if (cell && i < K->n_params && cell[i])
                wat_appendf(c->w, " (call $box_num %s %s %s %s)", t[i].t, t[i].i, t[i].f, t[i].b);
            else if (pt[i] == NT_INT) wat_appendf(c->w, " (call $make_int %s)", t[i].i);
            else if (pt[i] == NT_FLOAT) wat_appendf(c->w, " (call $make_float %s)", t[i].f);
            else wat_appendf(c->w, " %s", t[i].b);
        }
        wat_append(c->w, "))\n");
        emit_line(c, depth + 1, "(else\n");
        depth += 2;
    }
    emit_line(c, depth, "(block (result anyref)\n");
    if (box) emit_line(c, depth + 1, box);
    if (ci >= 0) emit_linef(c, depth + 1, "(call $user_%d_c%d_1\n", K->func_idx, ci);
    else emit_linef(c, depth + 1, "(call $user_%d_da1\n", K->func_idx);
    int known = c->clo_once && c->clo_once[K->func_idx]; /* the handler's one closure, in $clo<f> */
    if (known && !c->check) {
        emit_linef(c, depth + 2, "(ref.as_non_null (global.get $clo%d))\n", K->func_idx);
    } else {
        if (c->check) emit_line(c, depth + 2, "(call $pc_fid\n");
        if (c->check && known) emit_line(c, depth + 2, "(call $pc_clo\n");
        emit_linef(c, depth + 2, "(ref.cast (ref $LuaClosure) (call $lua_index_ic (struct.get $LuaTable $meta (ref.cast (ref $LuaTable) %s)) %s (i32.const %d) %s))\n",
                   t[rhs].b, kstr_expr(c, event, strlen(event), kb, sizeof kb), e->line, ic);
        if (c->check && known) pc_clo_close(c, e->line, K, depth + 2);
        if (c->check) pc_fid_close(c, e->line, K, depth + 2);
    }
    for (int i = 0; i < K->n_params; i++) {
        const MCell *a = i < 2 ? &t[unary ? 0 : i] : NULL;
        int is_cell = cell && cell[i];
        if (!a) emit_line(c, depth + 2, is_cell ? "(i32.const 0) (i64.const 0) (f64.const 0) (ref.null any)\n" : "(ref.null any)\n");
        else if (is_cell && (unary ? !(cell[0]) : 0)) /* the operand passed again, lowered boxed */
            emit_linef(c, depth + 2, "(call $unbox_num %s) %s\n", a->b, a->b);
        else if (is_cell) emit_linef(c, depth + 2, "%s %s %s %s\n", a->t, a->i, a->f, a->b);
        else emit_linef(c, depth + 2, "%s\n", pt[i] == NT_INT ? a->i : pt[i] == NT_FLOAT ? a->f
                                                                                         : a->b);
    }
    emit_linef(c, depth + 2, "(call $mm_stack_enter (i32.const %d)))\n", fn_frame_weight(c, K));
    if (box) emit_line(c, depth + 1, ")\n");
    emit_linef(c, depth + 1, "(call $mm_stack_leave (i32.const %d)))\n", fn_frame_weight(c, K));
    if (nilable) emit_line(c, depth - 2, "))\n");
    c->mt_depth = k;
    return 1;
}

static void emit_binop(CG *c, const Expr *e, int depth) {
    BinOp op = e->as.binop.op;
    if (op == BIN_AND || op == BIN_OR) {
        int label = c->next_label++;
        emit_linef(c, depth, "(block $sc_%d (result anyref)\n", label);

        emit_expr(c, e->as.binop.lhs, depth + 1);
        emit_line(c, depth + 1, "local.set $tmp_any\n");
        emit_line(c, depth + 1, "(call $lua_truthy (local.get $tmp_any))\n");
        emit_line(c, depth + 1, "(if (then\n");
        if (op == BIN_AND) {
            emit_expr(c, e->as.binop.rhs, depth + 2);
            emit_linef(c, depth + 2, "br $sc_%d\n", label);
            emit_line(c, depth + 1, "))\n");
            emit_line(c, depth + 1, "local.get $tmp_any\n");
        } else {
            emit_line(c, depth + 2, "local.get $tmp_any\n");
            emit_linef(c, depth + 2, "br $sc_%d\n", label);
            emit_line(c, depth + 1, "))\n");
            emit_expr(c, e->as.binop.rhs, depth + 1);
        }
        emit_line(c, depth, ")\n");
        return;
    }
    if (emit_direct_metamethod(c, e, depth)) return;
    if (expr_involves_maybe(c, e)) {
        if (is_cmp_op(op)) {
            emit_line(c, depth, "(select (result anyref)\n");
            emit_line(c, depth + 1, "(global.get $g_true)\n");
            emit_line(c, depth + 1, "(global.get $g_false)\n");
            emit_maybe_cmp_block(c, e, depth + 1);
            emit_line(c, depth, ")\n");
        } else {
            emit_maybe_boxed(c, e, depth);
        }
        return;
    }
    if (type_test_kind(c, e, &(const Expr *){NULL}) != -1 || (c->opt_int && eq_lit_operand(e))) {
        emit_line(c, depth, "(select (result anyref)\n");
        emit_line(c, depth + 1, "(global.get $g_true)\n");
        emit_line(c, depth + 1, "(global.get $g_false)\n");
        if (!emit_type_test(c, e, depth + 1)) emit_eq_lit(c, e, depth + 1);
        emit_line(c, depth, ")\n");
        return;
    }
    CmpKind ck = cmp_numeric_kind(c, e);
    if (ck) {
        /* Value context: materialize the i32 compare as a Lua boolean. */
        emit_line(c, depth, "(select (result anyref)\n");
        emit_line(c, depth + 1, "(global.get $g_true)\n");
        emit_line(c, depth + 1, "(global.get $g_false)\n");
        emit_cmp_i32(c, e, depth + 1, ck);
        emit_line(c, depth, ")\n");
        return;
    }
    if (op == BIN_CONCAT) {
        if (c->opt_int && e->as.binop.lhs->kind == EXPR_STRING && e->as.binop.lhs->as.s.len <= 100 &&
            expr_is_int(c, e->as.binop.rhs)) {
            emit_line(c, depth, "(call $str_concat_si\n");
            emit_string_literal(c, e->as.binop.lhs->as.s.bytes, e->as.binop.lhs->as.s.len, depth + 1);
            emit_int_expr(c, e->as.binop.rhs, depth + 1);
            emit_line(c, depth, ")\n");
            return;
        }
        /* `a .. b .. c ...` parses right-nested; flatten the unparenthesized
         * right spine so the whole chain is built in one allocation. (A
         * parenthesized `(a .. b) .. c` keeps its grouping: with __concat
         * the order of the pairwise calls is observable.) */
        const Expr *parts[64];
        int k = 0;
        const Expr *cur = e;
        while (cur->kind == EXPR_BINOP && cur->as.binop.op == BIN_CONCAT && (cur == e || !cur->paren) &&
               k < 63) {
            parts[k++] = cur->as.binop.lhs;
            cur = cur->as.binop.rhs;
        }
        parts[k++] = cur;
        emit_concat_parts(c, parts, k, depth);
        return;
    }
    const char *helper = binop_helper(op);
    if (!helper) {
        cg_error(c, "internal: unhandled binary operator");
        return;
    }
    /* --explain counts the numeric operators; `==` / `~=` on anything is not one. */
    if (op != BIN_EQ && op != BIN_NEQ) ex_op(c, e, OPC_GENERIC);
    emit_expr(c, e->as.binop.lhs, depth);
    emit_expr(c, e->as.binop.rhs, depth);
    emit_linef(c, depth, "(call %s)\n", helper);
}

static void emit_unop(CG *c, const Expr *e, int depth) {
    if (e->as.unop.op == UN_NEG && expr_involves_maybe(c, e)) {
        emit_maybe_boxed(c, e, depth);
        return;
    }
    if (emit_direct_metamethod(c, e, depth)) return;
    if (e->as.unop.op == UN_NEG || e->as.unop.op == UN_BNOT) ex_op(c, e, OPC_GENERIC);
    emit_expr(c, e->as.unop.operand, depth);
    emit_indent(c, depth);
    switch (e->as.unop.op) {
    case UN_NEG: wat_append(c->w, "(call $lua_neg)\n"); break;
    case UN_NOT: wat_append(c->w, "(call $lua_not)\n"); break;
    case UN_LEN: wat_append(c->w, "(call $lua_len)\n"); break;
    case UN_BNOT: wat_append(c->w, "(call $lua_bnot)\n"); break;
    }
}

/* ----- calls ----- */

/* An expression whose value in a multi-value position is a full $ArgArr
 * (call/method-call/vararg) rather than a single anyref. A named vararg
 * table's initializer is the one `...` that is a single value (the table). */
int is_multival_tail(const Expr *e) {
    if (e->paren) return 0; /* `(f())` is adjusted to a single value */
    return e->kind == EXPR_CALL ||
           e->kind == EXPR_METHOD_CALL ||
           (e->kind == EXPR_VARARG && !e->as.vararg.pack);
}
void emit_multival_array(CG *c, const Expr *e, int depth) {
    if (e->kind == EXPR_VARARG && e->as.vararg.tab) {
        /* `...` in a function with a named vararg table: t's values 1..t.n */
        emit_line(c, depth, "(call $vararg_values\n");
        emit_expr(c, e->as.vararg.tab, depth + 1);
        emit_linef(c, depth + 1, "(i32.const %d))\n", e->line);
        return;
    }
    if (e->kind == EXPR_VARARG) {
        emit_line(c, depth, "(local.get $varargs)\n");
        return;
    }
    emit_call_array(c, e, depth);
}

/* If `e` is a call whose callee statically (and stably) resolves to a known
 * LuaFunc, invoked with exactly its parameter count and no multi-value-splat
 * argument, return that LuaFunc: the call can go to the direct entry
 * $user_N_da/_da1 and skip building an $ArgArr. Otherwise NULL.
 *
 *   - VAR_LOCAL: a never-reassigned local function, *including a captured one*
 *     (so a self-recursive `local function fib` is reachable from its defining
 *     scope, which bootstraps the typed recursion below).
 *   - VAR_UPVAL: only *self-recursion* (the upvalue resolves to the function
 *     being emitted). This makes recursive `local function`s like fib direct
 *     without making cross-function upvalue calls direct — the latter would
 *     skip the callee's frame and degrade error()/traceback positions. */
size_t call_argc(const Expr *e) {
    return e->kind == EXPR_METHOD_CALL ? e->as.method_call.nargs + 1 : e->as.call.nargs;
}

const Expr *call_arg(const Expr *e, size_t i) {
    if (e->kind == EXPR_METHOD_CALL) return i == 0 ? e->as.method_call.recv : e->as.method_call.args[i - 1];
    return e->as.call.args[i];
}

/* The local / self-recursive binding of a call's callee (see below). */
static const LuaFunc *bound_target(CG *c, const Expr *e) {
    if (e->kind != EXPR_CALL) return NULL;
    const Expr *callee = e->as.call.callee;
    if (callee->kind != EXPR_VAR) return NULL;
    int idx = callee->as.var.idx;
    if (callee->as.var.kind == VAR_LOCAL) {
        if (c->cur_func_slot && idx >= 0 && idx < c->cur_n_locals) return c->cur_func_slot[idx];
    } else if (callee->as.var.kind == VAR_UPVAL) {
        if (c->cur_upval_func && idx >= 0) {
            const LuaFunc *K = c->cur_upval_func[idx];
            return K && K->func_idx == c->cur_func_idx ? K : NULL; /* self-recursion only */
        }
    }
    return NULL;
}

/* The callee a direct call reaches, when the table-layout analysis pins it
 * (layout.c, prove_call) rather than a binding: *maybe_nil when it may be
 * nil instead. */
static const LuaFunc *layout_target(CG *c, const Expr *e, int *maybe_nil) {
    int f = layout_call_target(c, e, maybe_nil);
    return f < 0 ? NULL : c->pr->funcs.items[f];
}

const LuaFunc *direct_call_target(CG *c, const Expr *e) {
    if (!c->opt_int || (e->kind != EXPR_CALL && e->kind != EXPR_METHOD_CALL)) return NULL;
    int maybe_nil;
    const LuaFunc *K = bound_target(c, e);
    if (!K) K = layout_target(c, e, &maybe_nil);
    if (!K || K->is_vararg || (int)call_argc(e) != K->n_params) return NULL;
    /* Only the final argument can expand to multiple values in Lua; earlier
     * arguments are always adjusted to 1 value (and a method receiver is 1). */
    size_t na = call_argc(e), first = e->kind == EXPR_METHOD_CALL ? 1 : 0;
    if (na > first && is_multival_tail(call_arg(e, na - 1))) return NULL;
    return K;
}

/* The inferred signature of a direct-call target, or NULL when unavailable. */
const FuncSig *target_sig(CG *c, const LuaFunc *K) {
    if (!K || !c->sigs || K->func_idx < 0 || K->func_idx >= c->n_sigs) return NULL;
    return &c->sigs[K->func_idx];
}

/* The numeric type of `e` in the current context (NT_INT/NT_FLOAT/NT_ANY). */
NumTy expr_num_ty(CG *c, const Expr *e) {
    if (expr_is_int(c, e)) return NT_INT;
    if (expr_is_float(c, e)) return NT_FLOAT;
    return NT_ANY;
}

/* Can a direct call to K reach its typed _da/_da1 entry from here? Each argument
 * must be emittable at its parameter's declared numeric type (an f64 param also
 * accepts an int arg, which is converted at the call). When K's params are all
 * NT_ANY this is always true, matching the original (untyped) direct-args path. */
int direct_args_typed_ok(CG *c, const Expr *e, const LuaFunc *K) {
    const FuncSig *sg = target_sig(c, K);
    if (!sg) return 0;
    for (size_t i = 0; i < call_argc(e); i++) {
        NumTy pt = sg->param_ty ? sg->param_ty[i] : NT_ANY;
        const Expr *a = call_arg(e, i);
        /* a method call's receiver is passed as the parked Lua value */
        if (e->kind == EXPR_METHOD_CALL && i == 0 && pt != NT_ANY) return 0;
        if (pt == NT_INT && !expr_is_int(c, a)) return 0;
        if (pt == NT_FLOAT && !expr_is_int(c, a) && !expr_is_float(c, a)) return 0;
    }
    return 1;
}

int direct_call_clone(CG *c, const Expr *e, const LuaFunc *K) {
    const FuncSig *sg = target_sig(c, K);
    if (!sg || sg->n_clones == 0) return -1;
    for (int ci = 0; ci < sg->n_clones; ci++) {
        const FuncClone *cl = &sg->clones[ci];
        int ok = 1;
        for (size_t i = 0; i < call_argc(e) && ok; i++) {
            NumTy pt = cl->param_ty[i];
            const Expr *a = call_arg(e, i);
            if (e->kind == EXPR_METHOD_CALL && i == 0 && pt != NT_ANY) ok = 0;
            else if (pt == NT_INT && !expr_is_int(c, a)) ok = 0;
            else if (pt == NT_FLOAT && !expr_is_float(c, a)) ok = 0;
        }
        if (ok) return ci;
    }
    return -1;
}

NumTy direct_call_ret_ty(CG *c, const Expr *e, const LuaFunc *K) {
    const FuncSig *sg = target_sig(c, K);
    if (!sg) return NT_ANY;
    int ci = direct_call_clone(c, e, K);
    if (ci >= 0) return sg->clones[ci].ret_ty;
    return direct_args_typed_ok(c, e, K) ? sg->ret_ty : NT_ANY;
}

/* `a` as a maybe cell, the four values a cell parameter takes (FuncSig.cell):
 * a typed number unboxed, a maybe-typed expression through its lowering,
 * anything else evaluated and classified ($unbox_num). `parked`: the value
 * is already in $tmp_any (a method call's receiver). */
static void emit_cell_arg(CG *c, const Expr *a, int parked, int depth) {
    if (parked) {
        emit_line(c, depth, "(call $unbox_num (local.get $tmp_any)) (local.get $tmp_any)\n");
        return;
    }
    if (expr_is_int(c, a)) {
        emit_line(c, depth, "(i32.const 1)\n");
        emit_int_expr(c, a, depth);
        emit_line(c, depth, "(f64.const 0) (ref.null any)\n");
        return;
    }
    if (expr_is_float(c, a)) {
        emit_line(c, depth, "(i32.const 2) (i64.const 0)\n");
        emit_float_expr(c, a, depth);
        emit_line(c, depth, "(ref.null any)\n");
        return;
    }
    int k = mt_alloc(c, 1);
    MCell cell = mcell_tmp(k);
    emit_line(c, depth, "(block (result i32 i64 f64 anyref)\n");
    if ((a->kind == EXPR_VAR && a->as.var.kind == VAR_LOCAL && slot_is_maybe(c, a->as.var.idx)) ||
        ((a->kind == EXPR_BINOP || a->kind == EXPR_UNOP) && expr_involves_maybe(c, a))) {
        emit_maybe_lower(c, a, &cell, depth + 1);
    } else {
        emit_linef(c, depth + 1, "(local.set %s\n", cell.sb);
        emit_expr(c, a, depth + 2);
        emit_line(c, depth + 1, ")\n");
        emit_linef(c, depth + 1, "(call $unbox_num %s)\n", cell.b);
        emit_linef(c, depth + 1, "local.set %s\n", cell.sf);
        emit_linef(c, depth + 1, "local.set %s\n", cell.si);
        emit_linef(c, depth + 1, "local.set %s\n", cell.st);
    }
    emit_linef(c, depth + 1, "%s %s %s %s)\n", cell.t, cell.i, cell.f, cell.b);
    c->mt_depth = k;
}

/* Emit each argument of a direct call at its parameter's declared numeric type:
 * a raw i64 for NT_INT, a raw f64 for NT_FLOAT, a cell for a cell parameter,
 * else a boxed anyref. */
static void emit_typed_args(CG *c, const Expr *e, const NumTy *param_ty, const unsigned char *cell, int depth) {
    for (size_t i = 0; i < call_argc(e); i++) {
        NumTy pt = param_ty ? param_ty[i] : NT_ANY;
        const Expr *a = call_arg(e, i);
        if (cell && cell[i]) emit_cell_arg(c, a, e->kind == EXPR_METHOD_CALL && i == 0, depth);
        else if (e->kind == EXPR_METHOD_CALL && i == 0) emit_line(c, depth, "(local.get $tmp_any)\n");
        else if (pt == NT_INT) emit_int_expr(c, a, depth);
        else if (pt == NT_FLOAT) emit_num_as_f64(c, a, depth);
        else emit_expr(c, a, depth);
    }
}

static void emit_park_receiver(CG *c, const Expr *e, int depth);
static void emit_callee(CG *c, const Expr *e, int depth);

/* A direct call to K's entry `entry` ($user_K_da or _da1): the closure (a
 * method call's receiver parked first, its method looked up), then the typed
 * arguments. A callee the analysis says may be nil raises as the generic call
 * would ($direct_callee); --check-proofs checks the closure is K's. */
/* The wasm result type of K's single-value entry $user_K_da1. */
const char *da1_result_type(CG *c, const LuaFunc *K) {
    const FuncSig *sg = target_sig(c, K);
    return sg->ret_ty == NT_INT ? "i64" : sg->ret_ty == NT_FLOAT ? "f64"
                                                                 : "anyref";
}

const char *da1_call_result_type(CG *c, const Expr *e, const LuaFunc *K) {
    NumTy r = direct_call_ret_ty(c, e, K);
    return r == NT_INT ? "i64" : r == NT_FLOAT ? "f64"
                                               : "anyref";
}

/* Emit a direct call; `tail`: as `return_call $user_K_da1` (a proper tail
 * call from a single-value entry whose result type is the callee's). */
static void emit_direct_call_as(CG *c, const Expr *e, const LuaFunc *K, const char *entry, int tail, int depth) {
    ex_call(c, e, CALL_DIRECT);
    const FuncSig *sg = target_sig(c, K);
    int ci = direct_call_clone(c, e, K);
    int is_da1 = strcmp(entry, "da1") == 0;
    const NumTy *param_ty = ci >= 0 ? sg->clones[ci].param_ty : (sg ? sg->param_ty : NULL);
    const unsigned char *cell = ci >= 0 ? sg->clones[ci].cell : (sg ? sg->cell : NULL);
    NumTy ret_ty = ci >= 0 ? sg->clones[ci].ret_ty : (sg ? sg->ret_ty : NT_ANY);
    char ename[32];
    if (ci >= 0) snprintf(ename, sizeof ename, is_da1 ? "c%d_1" : "c%d", ci);
    else snprintf(ename, sizeof ename, "%s", entry);
    int maybe_nil = 0;
    /* A call the layout analysis pinned keeps the call frame the generic path
     * pushes (the depth guard behind "stack overflow", and the positions
     * error(msg, 2) and tracebacks report): pushed after the arguments, as
     * $lua_call_any does, popped after the call; a tail call replaces the
     * top frame instead, as the generic tail call does. A bound local or
     * self-recursive call has always gone without (see direct_call_target). */
    /* (a function fn_float_pure admits can't observe its frame: it calls
     * nothing that inspects the stack and can't recurse) */
    int frame = !bound_target(c, e) && !fn_float_pure(c, K);
    if (frame) layout_target(c, e, &maybe_nil);
    if (e->kind == EXPR_METHOD_CALL) emit_park_receiver(c, e, depth);
    if (tail) {
        emit_linef(c, depth, "(return_call $user_%d_%s\n", K->func_idx, ename);
    } else if (frame) {
        const char *rt = !is_da1              ? "(ref $ArgArr)"
                         : ret_ty == NT_INT   ? "i64"
                         : ret_ty == NT_FLOAT ? "f64"
                                              : "anyref";
        emit_linef(c, depth, "(block (result %s)\n", rt);
        depth++;
    }
    if (!tail) emit_linef(c, depth, "(call $user_%d_%s\n", K->func_idx, ename);
    if (closure_known(c, e, K) && !c->check) {
        if (e->kind == EXPR_METHOD_CALL) {
            emit_line(c, depth + 1, "(if (result (ref $LuaClosure)) (ref.is_null (local.get $tmp_any))\n");
            emit_line(c, depth + 2, "(then (ref.cast (ref $LuaClosure)\n");
            emit_callee(c, e, depth + 3);
            emit_line(c, depth + 2, "))\n");
            emit_linef(c, depth + 2, "(else (ref.as_non_null (global.get $clo%d))))\n", K->func_idx);
        } else {
            emit_linef(c, depth + 1, "(ref.as_non_null (global.get $clo%d))\n", K->func_idx);
        }
    } else {
        if (c->check) emit_line(c, depth + 1, "(call $pc_fid\n");
        if (c->check && closure_known(c, e, K)) emit_line(c, depth + 1, "(call $pc_clo\n");
        emit_line(c, depth + 1, maybe_nil ? "(call $direct_callee\n" : "(ref.cast (ref $LuaClosure)\n");
        emit_callee(c, e, depth + 2);
        if (maybe_nil) emit_linef(c, depth + 2, "(i32.const %d)\n", e->line);
        emit_line(c, depth + 1, ")\n");
        if (c->check && closure_known(c, e, K)) pc_clo_close(c, e->line, K, depth + 1);
        if (c->check) pc_fid_close(c, e->line, K, depth + 1);
    }
    emit_typed_args(c, e, param_ty, cell, depth + 1);
    if (frame)
        emit_linef(c, depth + 1, "(call %s (i32.const %d) (i32.const %d))\n",
                   tail ? "$replace_top_call_frame" : "$push_call_frame", e->line, fn_frame_weight(c, K));
    emit_line(c, depth, ")\n");
    if (frame && !tail) emit_line(c, depth - 1, "(call $pop_call_frame))\n");
}
static void emit_direct_call(CG *c, const Expr *e, const LuaFunc *K, const char *entry, int depth) {
    emit_direct_call_as(c, e, K, entry, 0, depth);
}

/* `return f(args)` as a proper tail call to a direct callee's entry: from
 * an entry returning the result array (ret_type "(ref $ArgArr)"), to f's
 * $user_K_da; from a single-value entry, to f's $user_K_da1 when it returns
 * the same type. 0 (emitting nothing) when the call isn't direct or the
 * types differ. */
int emit_direct_tail_call(CG *c, const Expr *e, const char *ret_type, int depth) {
    if (e->paren || (e->kind != EXPR_CALL && e->kind != EXPR_METHOD_CALL)) return 0;
    const LuaFunc *K = direct_call_target(c, e);
    if (!K || !direct_args_typed_ok(c, e, K)) return 0;
    if (strcmp(ret_type, "(ref $ArgArr)") == 0) {
        emit_direct_call_as(c, e, K, "da", 1, depth);
        return 1;
    }
    if (strcmp(da1_call_result_type(c, e, K), ret_type) != 0) return 0;
    emit_direct_call_as(c, e, K, "da1", 1, depth);
    return 1;
}

/* Emit a direct call to K's single-value entry $user_K_da1 (closure + typed
 * args). The result lands as the entry's declared type: raw i64/f64 when K has a
 * numeric ret_ty, otherwise a single anyref. Callers ensure args are typed-ok. */
void emit_typed_direct_call1(CG *c, const Expr *e, const LuaFunc *K, int depth) {
    emit_direct_call(c, e, K, "da1", depth);
}

/* Single-result calls with at most this many arguments (a method call's
 * receiver included) use the closure's $fast entry ($LuaFn1). */
#define FAST_MAX_ARGS 4

/* Whether `fn` gets a $user_N_f body: the specializer is on and its named
 * parameters fit the fast entry's argument registers. Other closures use
 * $fast_adapter. */
int fn_has_fast_entry(const CG *c, const LuaFunc *fn) {
    return c->opt_int && fn->n_params <= FAST_MAX_ARGS;
}

/* A call's or method call's own argument list (a method call's receiver is
 * not part of it). */
static void call_arg_list(const Expr *e, Expr *const **args, size_t *n) {
    if (e->kind == EXPR_METHOD_CALL) {
        *args = e->as.method_call.args;
        *n = e->as.method_call.nargs;
    } else {
        *args = e->as.call.args;
        *n = e->as.call.nargs;
    }
}

/* The number of fast-entry arguments of a call or method call (the receiver
 * counts), or -1 when it can't use the fast entry: too many, or a trailing
 * multi-value argument whose length is only known at run time. */
int fast_call_nargs(const CG *c, const Expr *e) {
    if (!c->opt_int || (e->kind != EXPR_CALL && e->kind != EXPR_METHOD_CALL)) return -1;
    Expr *const *args;
    size_t na;
    call_arg_list(e, &args, &na);
    size_t n = na + (e->kind == EXPR_METHOD_CALL);
    if (n > FAST_MAX_ARGS) return -1;
    if (na > 0 && is_multival_tail(args[na - 1])) return -1;
    return (int)n;
}

/* Build a (ref $ArgArr) from a sequence of argument expressions, splicing
 * the trailing expression's full multi-value result if it is a call or `...`. */
void emit_args_array(CG *c, Expr **args, size_t nargs, int depth) {
    if (nargs == 0) {
        emit_line(c, depth, "(global.get $g_empty_args)\n");
        return;
    }
    int last_mv = is_multival_tail(args[nargs - 1]);
    if (!last_mv) {
        emit_linef(c, depth, "(array.new_fixed $ArgArr %zu\n", nargs);
        for (size_t i = 0; i < nargs; i++) emit_expr(c, args[i], depth + 1);
        emit_line(c, depth, ")\n");
        return;
    }
    size_t singles = nargs - 1;
    emit_line(c, depth, "(call $merge_args\n");
    if (singles == 0) {
        emit_line(c, depth + 1, "(global.get $g_empty_args)\n");
    } else {
        emit_linef(c, depth + 1, "(array.new_fixed $ArgArr %zu\n", singles);
        for (size_t i = 0; i < singles; i++) emit_expr(c, args[i], depth + 2);
        emit_line(c, depth + 1, ")\n");
    }
    emit_multival_array(c, args[nargs - 1], depth + 1);
    emit_line(c, depth, ")\n");
}

/* A method call `obj:m(...)` evaluates obj once, into $tmp_any, where the
 * method lookup and the argument list read it. Both read it before any
 * argument is evaluated, so an argument that is itself a method call may
 * reuse $tmp_any. */
static void emit_park_receiver(CG *c, const Expr *e, int depth) {
    emit_line(c, depth, "(local.set $tmp_any\n");
    emit_expr(c, e->as.method_call.recv, depth + 1);
    emit_line(c, depth, ")\n");
}

/* Look up `obj:m` via $lua_index_sk (constant string key; routes strings
 * through the string library). The receiver must already be parked in
 * $tmp_any. Emits, at `depth`:
 *   (call $lua_index_sk (local.get $tmp_any) <hoisted method name> (i32.const line))
 * Shared by the value and tail-call method forms. */
static void emit_method_lookup(CG *c, const char *method, size_t method_len, int line,
                               int depth) {
    emit_indent(c, depth);
    /* $lua_index_sk reads the key's precomputed hash, so it is only for hoisted
     * constants; a name too long to hoist takes the generic lookup. With the
     * specializer on, a hoisted name gets a method inline cache. */
    int mic = c->opt_int && method_len <= KSTR_MAX ? c->n_mics++ : -1;
    wat_append(c->w, mic >= 0                 ? "(call $lua_method_ic\n"
                     : method_len <= KSTR_MAX ? "(call $lua_index_sk\n"
                                              : "(call $lua_index\n");
    emit_line(c, depth + 1, "(local.get $tmp_any)\n");
    emit_string_literal(c, method, method_len, depth + 1);
    emit_linef(c, depth + 1, "(i32.const %d)\n", line);
    if (mic >= 0) {
        emit_linef(c, depth + 1, "(global.get $mic_%d)\n", mic);
    }
    emit_line(c, depth, ")\n");
}

/* The value a call calls: a call's callee expression, or a method call's
 * method looked up on the parked receiver. */
static void emit_callee(CG *c, const Expr *e, int depth) {
    if (e->kind == EXPR_METHOD_CALL)
        emit_method_lookup(c, e->as.method_call.method, e->as.method_call.method_len, e->line, depth);
    else emit_expr(c, e->as.call.callee, depth);
}

/* Emit the method-call argument array [recv] ++ method-args, at `depth`:
 *   (call $merge_args (array.new_fixed $ArgArr 1 (local.get $tmp_any)) <args>)
 * The receiver must already be parked in $tmp_any. Shared by the value and
 * tail-call method forms. */
static void emit_method_args_array(CG *c, const Expr *e, int depth) {
    size_t mna = e->as.method_call.nargs;
    int has_mv = mna > 0 && is_multival_tail(e->as.method_call.args[mna - 1]);
    if (!has_mv) {
        /* Fixed arity: build [recv, args...] in one array.new_fixed. The
         * receiver is read from $tmp_any first (operand order), so an argument
         * that is itself a method call may reuse $tmp_any safely. */
        emit_linef(c, depth, "(array.new_fixed $ArgArr %zu\n", mna + 1);
        emit_line(c, depth + 1, "(local.get $tmp_any)\n");
        for (size_t i = 0; i < mna; i++) emit_expr(c, e->as.method_call.args[i], depth + 1);
        emit_line(c, depth, ")\n");
        return;
    }
    emit_line(c, depth, "(call $merge_args\n");
    emit_line(c, depth + 1, "(array.new_fixed $ArgArr 1 (local.get $tmp_any))\n");
    emit_args_array(c, e->as.method_call.args, mna, depth + 1);
    emit_line(c, depth, ")\n");
}

/* A call's arguments as an $ArgArr (a method call's with its receiver first). */
static void emit_call_args_array(CG *c, const Expr *e, int depth) {
    if (e->kind == EXPR_METHOD_CALL) emit_method_args_array(c, e, depth);
    else emit_args_array(c, e->as.call.args, e->as.call.nargs, depth);
}

/* ----- specialized table.sort(t, cmp) for statically known comparators ----- */
typedef struct {
    int fid;
    int is_int; /* 1: AK_INT direct $I64Arr sort; 0: generic table with direct cmp */
    NumTy ret_ty;
} TSortSpec;
static TSortSpec *tsorts;
static int n_tsorts, cap_tsorts;

const LuaFunc *table_sort_cmp_target(CG *c, const Expr *e) {
    if (!c->opt_int || e->kind != EXPR_CALL || e->as.call.nargs != 2 || is_multival_tail(e->as.call.args[1]))
        return NULL;
    int b = frozen_builtin_of(c, e->as.call.callee);
    if (b < 0 || builtin_class(b) != BLT_LIB_TABLE || strcmp(builtin_name(b), "sort") != 0) return NULL;
    const Expr *arg1 = e->as.call.args[1];
    const LuaFunc *K = NULL;
    if (arg1->kind == EXPR_FUNCTION) K = arg1->as.func_expr.func;
    else if (arg1->kind == EXPR_VAR) {
        if (arg1->as.var.kind == VAR_LOCAL && c->cur_func_slot && arg1->as.var.idx < c->cur_n_locals)
            K = c->cur_func_slot[arg1->as.var.idx];
        else if (arg1->as.var.kind == VAR_UPVAL && c->cur_upval_func) K = c->cur_upval_func[arg1->as.var.idx];
    }
    if (!K || K->is_vararg || K->n_params != 2) return NULL;
    return K;
}

static int tsort_register(int fid, int is_int, NumTy ret_ty) {
    for (int i = 0; i < n_tsorts; i++)
        if (tsorts[i].fid == fid && tsorts[i].is_int == is_int) return i;
    if (n_tsorts == cap_tsorts) {
        cap_tsorts = cap_tsorts ? cap_tsorts * 2 : 8;
        tsorts = xrealloc(tsorts, sizeof(TSortSpec) * (size_t)cap_tsorts);
    }
    tsorts[n_tsorts] = (TSortSpec){fid, is_int, ret_ty};
    return n_tsorts++;
}

static int tsort_plan(CG *c, const Expr *e, const LuaFunc **out_K, int *out_int) {
    const LuaFunc *K = table_sort_cmp_target(c, e);
    if (!K) return 0;
    const FuncSig *sg = target_sig(c, K);
    if (!sg || !sg->has_site) return 0;
    int is_int = (sg->param_ty && sg->param_ty[0] == NT_INT && sg->param_ty[1] == NT_INT && layout_fn_readonly(c, K));
    int is_any = (!sg->param_ty || (sg->param_ty[0] == NT_ANY && sg->param_ty[1] == NT_ANY)) &&
                 (!sg->cell || (!sg->cell[0] && !sg->cell[1]));
    if (!is_int && !is_any) return 0;
    if (out_K) *out_K = K;
    if (out_int) *out_int = is_int;
    return 1;
}

int emit_table_sort_call(CG *c, const Expr *e, int depth) {
    const LuaFunc *K = NULL;
    int is_int = 0;
    if (!tsort_plan(c, e, &K, &is_int)) return 0;
    const FuncSig *sg = target_sig(c, K);
    /* Only bypass closure type-check when arg1 is a literal function expression
     * or a proven closure binding (bound via cur_func_slot/cur_upval_func). */
    tsort_register(K->func_idx, is_int, sg->ret_ty);
    ex_call(c, e, CALL_DIRECT);
    emit_linef(c, depth, "(call $tsort_%c_%d\n", is_int ? 'i' : 'a', K->func_idx);
    emit_expr(c, e->as.call.args[0], depth + 1);
    if (c->check) {
        emit_line(c, depth + 1, "(call $pc_fid\n");
        emit_line(c, depth + 2, "(ref.cast (ref $LuaClosure)\n");
        emit_expr(c, e->as.call.args[1], depth + 3);
        emit_line(c, depth + 2, ")\n");
        pc_fid_close(c, e->line, K, depth + 2);
    } else {
        emit_line(c, depth + 1, "(ref.cast (ref $LuaClosure)\n");
        emit_expr(c, e->as.call.args[1], depth + 2);
        emit_line(c, depth + 1, ")\n");
    }
    emit_line(c, depth, ")\n");
    return 1;
}

static void emit_tsort_cmp(WatBuilder *w, const TSortSpec *ts, const char *a, const char *b) {
    if (ts->ret_ty == NT_ANY)
        wat_appendf(w, "(call $lua_truthy (call $user_%d_da1 (local.get $cmp) %s %s))", ts->fid, a, b);
    else wat_appendf(w, "(block (result i32) (drop (call $user_%d_da1 (local.get $cmp) %s %s)) (i32.const 1))",
                     ts->fid, a, b);
}

void tsort_emit_module(CG *c) {
    WatBuilder *w = c->w;
    for (int i = 0; i < n_tsorts; i++) {
        const TSortSpec *ts = &tsorts[i];
        int f = ts->fid;
        if (ts->is_int) {
            wat_appendf(w,
                        "  (func $tpart_i_%d (param $a (ref $I64Arr)) (param $lo i32) (param $up i32)"
                        " (param $cmp (ref $LuaClosure)) (result i32)\n"
                        "    (local $i i32) (local $j i32) (local $upm1 i32) (local $pivot i64) (local $ai i64)"
                        " (local $aj i64)\n"
                        "    (local.set $upm1 (i32.sub (local.get $up) (i32.const 1)))\n"
                        "    (local.set $pivot (array.get $I64Arr (local.get $a) (local.get $upm1)))\n"
                        "    (local.set $i (local.get $lo))\n"
                        "    (local.set $j (local.get $upm1))\n"
                        "    (block $done (loop $main\n"
                        "      (block $iscan (loop $iloop\n"
                        "        (local.set $i (i32.add (local.get $i) (i32.const 1)))\n"
                        "        (local.set $ai (array.get $I64Arr (local.get $a) (local.get $i)))\n"
                        "        (br_if $iscan (i32.eqz ",
                        f);
            emit_tsort_cmp(w, ts, "(local.get $ai)", "(local.get $pivot)");
            wat_append(w, "))\n"
                          "        (if (i32.eq (local.get $i) (local.get $upm1))\n"
                          "          (then (call $throw_lit (i32.const 1044) (i32.const 34))))\n"
                          "        (br $iloop)))\n"
                          "      (block $jscan (loop $jloop\n"
                          "        (local.set $j (i32.sub (local.get $j) (i32.const 1)))\n"
                          "        (local.set $aj (array.get $I64Arr (local.get $a) (local.get $j)))\n"
                          "        (br_if $jscan (i32.eqz ");
            emit_tsort_cmp(w, ts, "(local.get $pivot)", "(local.get $aj)");
            wat_appendf(w,
                        "))\n"
                        "        (if (i32.lt_s (local.get $j) (local.get $i))\n"
                        "          (then (call $throw_lit (i32.const 1044) (i32.const 34))))\n"
                        "        (br $jloop)))\n"
                        "      (br_if $done (i32.ge_s (local.get $i) (local.get $j)))\n"
                        "      (array.set $I64Arr (local.get $a) (local.get $i) (local.get $aj))\n"
                        "      (array.set $I64Arr (local.get $a) (local.get $j) (local.get $ai))\n"
                        "      (br $main)))\n"
                        "    (array.set $I64Arr (local.get $a) (local.get $upm1)"
                        " (array.get $I64Arr (local.get $a) (local.get $i)))\n"
                        "    (array.set $I64Arr (local.get $a) (local.get $i) (local.get $pivot))\n"
                        "    (local.get $i))\n"
                        "  (func $tqsort_i_%d (param $a (ref $I64Arr)) (param $lo i32) (param $hi i32)"
                        " (param $cmp (ref $LuaClosure))\n"
                        "    (local $up i32) (local $p i32) (local $pi i32) (local $alo i64) (local $aup i64)"
                        " (local $ap i64)\n"
                        "    (local.set $up (local.get $hi))\n"
                        "    (block $exit (loop $top\n"
                        "      (br_if $exit (i32.ge_s (local.get $lo) (local.get $up)))\n"
                        "      (local.set $alo (array.get $I64Arr (local.get $a) (local.get $lo)))\n"
                        "      (local.set $aup (array.get $I64Arr (local.get $a) (local.get $up)))\n"
                        "      (if ",
                        f);
            emit_tsort_cmp(w, ts, "(local.get $aup)", "(local.get $alo)");
            wat_append(w,
                       " (then\n"
                       "        (array.set $I64Arr (local.get $a) (local.get $lo) (local.get $aup))\n"
                       "        (array.set $I64Arr (local.get $a) (local.get $up) (local.get $alo))))\n"
                       "      (br_if $exit (i32.eq (i32.sub (local.get $up) (local.get $lo)) (i32.const 1)))\n"
                       "      (local.set $p (i32.shr_s (i32.add (local.get $lo) (local.get $up)) (i32.const 1)))\n"
                       "      (local.set $ap (array.get $I64Arr (local.get $a) (local.get $p)))\n"
                       "      (local.set $alo (array.get $I64Arr (local.get $a) (local.get $lo)))\n"
                       "      (if ");
            emit_tsort_cmp(w, ts, "(local.get $ap)", "(local.get $alo)");
            wat_append(w, " (then\n"
                          "        (array.set $I64Arr (local.get $a) (local.get $p) (local.get $alo))\n"
                          "        (array.set $I64Arr (local.get $a) (local.get $lo) (local.get $ap)))\n"
                          "        (else\n"
                          "          (local.set $aup (array.get $I64Arr (local.get $a) (local.get $up)))\n"
                          "          (if ");
            emit_tsort_cmp(w, ts, "(local.get $aup)", "(local.get $ap)");
            wat_appendf(w,
                        " (then\n"
                        "            (array.set $I64Arr (local.get $a) (local.get $p) (local.get $aup))\n"
                        "            (array.set $I64Arr (local.get $a) (local.get $up) (local.get $ap))))))\n"
                        "      (br_if $exit (i32.eq (i32.sub (local.get $up) (local.get $lo)) (i32.const 2)))\n"
                        "      (local.set $ap (array.get $I64Arr (local.get $a) (local.get $p)))\n"
                        "      (array.set $I64Arr (local.get $a) (local.get $p)"
                        " (array.get $I64Arr (local.get $a) (i32.sub (local.get $up) (i32.const 1))))\n"
                        "      (array.set $I64Arr (local.get $a) (i32.sub (local.get $up) (i32.const 1)) (local.get $ap))\n"
                        "      (local.set $pi (call $tpart_i_%d (local.get $a) (local.get $lo) (local.get $up)"
                        " (local.get $cmp)))\n"
                        "      (if (i32.lt_s (i32.sub (local.get $pi) (local.get $lo))"
                        " (i32.sub (local.get $up) (local.get $pi)))\n"
                        "        (then (call $tqsort_i_%d (local.get $a) (local.get $lo)"
                        " (i32.sub (local.get $pi) (i32.const 1)) (local.get $cmp))\n"
                        "              (local.set $lo (i32.add (local.get $pi) (i32.const 1))))\n"
                        "        (else (call $tqsort_i_%d (local.get $a) (i32.add (local.get $pi) (i32.const 1))"
                        " (local.get $up) (local.get $cmp))\n"
                        "              (local.set $up (i32.sub (local.get $pi) (i32.const 1)))))\n"
                        "      (br $top))))\n"
                        "  (func $tsort_i_%d (param $tv anyref) (param $cmp (ref $LuaClosure))\n"
                        "    (local $t (ref $LuaTable)) (local $n i32) (local $ia (ref null $I64Arr))\n"
                        "    (local.set $t (call $arg_table (local.get $tv)))\n"
                        "    (local.set $n (call $tab_len (local.get $t)))\n"
                        "    (if (i32.le_s (local.get $n) (i32.const 1)) (then (return)))\n"
                        "    (if (i32.and (i32.eq (struct.get $LuaTable $akind (local.get $t)) (i32.const 2))\n"
                        "                 (i32.eq (struct.get $LuaTable $alen (local.get $t)) (local.get $n)))\n"
                        "      (then (call $tqsort_i_%d (ref.as_non_null (struct.get $LuaTable $iarr (local.get $t)))\n"
                        "              (i32.const 0) (i32.sub (local.get $n) (i32.const 1)) (local.get $cmp))\n"
                        "            (return)))\n"
                        "    (local.set $ia (call $arr_ints_snapshot (local.get $t) (local.get $n)))\n"
                        "    (if (i32.eqz (ref.is_null (local.get $ia)))\n"
                        "      (then (call $tqsort_i_%d (ref.as_non_null (local.get $ia))\n"
                        "              (i32.const 0) (i32.sub (local.get $n) (i32.const 1)) (local.get $cmp))\n"
                        "            (call $arr_ints_restore (local.get $t) (ref.as_non_null (local.get $ia)) (local.get $n))\n"
                        "            (return)))\n"
                        "    (call $qsort (local.get $t) (i32.const 1) (local.get $n) (local.get $cmp)))\n",
                        f, f, f, f, f, f);
        } else {
            wat_appendf(w,
                        "  (func $tpart_a_%d (param $t (ref $LuaTable)) (param $lo i32) (param $up i32)"
                        " (param $cmp (ref $LuaClosure)) (result i32)\n"
                        "    (local $i i32) (local $j i32) (local $upm1 i32) (local $pivot anyref)"
                        " (local $ai anyref) (local $aj anyref)\n"
                        "    (local.set $upm1 (i32.sub (local.get $up) (i32.const 1)))\n"
                        "    (local.set $pivot (call $tab_get_arr_idx (local.get $t) (local.get $upm1)))\n"
                        "    (local.set $i (local.get $lo))\n"
                        "    (local.set $j (local.get $upm1))\n"
                        "    (block $done (loop $main\n"
                        "      (block $iscan (loop $iloop\n"
                        "        (local.set $i (i32.add (local.get $i) (i32.const 1)))\n"
                        "        (local.set $ai (call $tab_get_arr_idx (local.get $t) (local.get $i)))\n"
                        "        (br_if $iscan (i32.eqz ",
                        f);
            emit_tsort_cmp(w, ts, "(local.get $ai)", "(local.get $pivot)");
            wat_append(w, "))\n"
                          "        (if (i32.eq (local.get $i) (local.get $upm1))\n"
                          "          (then (call $throw_lit (i32.const 1044) (i32.const 34))))\n"
                          "        (br $iloop)))\n"
                          "      (block $jscan (loop $jloop\n"
                          "        (local.set $j (i32.sub (local.get $j) (i32.const 1)))\n"
                          "        (local.set $aj (call $tab_get_arr_idx (local.get $t) (local.get $j)))\n"
                          "        (br_if $jscan (i32.eqz ");
            emit_tsort_cmp(w, ts, "(local.get $pivot)", "(local.get $aj)");
            wat_appendf(w,
                        "))\n"
                        "        (if (i32.lt_s (local.get $j) (local.get $i))\n"
                        "          (then (call $throw_lit (i32.const 1044) (i32.const 34))))\n"
                        "        (br $jloop)))\n"
                        "      (br_if $done (i32.ge_s (local.get $i) (local.get $j)))\n"
                        "      (call $tab_set_arr_idx (local.get $t) (local.get $i) (local.get $aj))\n"
                        "      (call $tab_set_arr_idx (local.get $t) (local.get $j) (local.get $ai))\n"
                        "      (br $main)))\n"
                        "    (call $tab_set_arr_idx (local.get $t) (local.get $upm1)"
                        " (call $tab_get_arr_idx (local.get $t) (local.get $i)))\n"
                        "    (call $tab_set_arr_idx (local.get $t) (local.get $i) (local.get $pivot))\n"
                        "    (local.get $i))\n"
                        "  (func $tqsort_a_%d (param $t (ref $LuaTable)) (param $lo i32) (param $hi i32)"
                        " (param $cmp (ref $LuaClosure))\n"
                        "    (local $up i32) (local $p i32) (local $pi i32) (local $alo anyref)"
                        " (local $aup anyref) (local $ap anyref)\n"
                        "    (local.set $up (local.get $hi))\n"
                        "    (block $exit (loop $top\n"
                        "      (br_if $exit (i32.ge_s (local.get $lo) (local.get $up)))\n"
                        "      (local.set $alo (call $tab_get_arr_idx (local.get $t) (local.get $lo)))\n"
                        "      (local.set $aup (call $tab_get_arr_idx (local.get $t) (local.get $up)))\n"
                        "      (if ",
                        f);
            emit_tsort_cmp(w, ts, "(local.get $aup)", "(local.get $alo)");
            wat_append(w,
                       " (then\n"
                       "        (call $tab_set_arr_idx (local.get $t) (local.get $lo) (local.get $aup))\n"
                       "        (call $tab_set_arr_idx (local.get $t) (local.get $up) (local.get $alo))))\n"
                       "      (br_if $exit (i32.eq (i32.sub (local.get $up) (local.get $lo)) (i32.const 1)))\n"
                       "      (local.set $p (i32.shr_s (i32.add (local.get $lo) (local.get $up)) (i32.const 1)))\n"
                       "      (local.set $ap (call $tab_get_arr_idx (local.get $t) (local.get $p)))\n"
                       "      (local.set $alo (call $tab_get_arr_idx (local.get $t) (local.get $lo)))\n"
                       "      (if ");
            emit_tsort_cmp(w, ts, "(local.get $ap)", "(local.get $alo)");
            wat_append(w, " (then\n"
                          "        (call $tab_set_arr_idx (local.get $t) (local.get $p) (local.get $alo))\n"
                          "        (call $tab_set_arr_idx (local.get $t) (local.get $lo) (local.get $ap)))\n"
                          "        (else\n"
                          "          (local.set $aup (call $tab_get_arr_idx (local.get $t) (local.get $up)))\n"
                          "          (if ");
            emit_tsort_cmp(w, ts, "(local.get $aup)", "(local.get $ap)");
            wat_appendf(w,
                        " (then\n"
                        "            (call $tab_set_arr_idx (local.get $t) (local.get $p) (local.get $aup))\n"
                        "            (call $tab_set_arr_idx (local.get $t) (local.get $up) (local.get $ap))))))\n"
                        "      (br_if $exit (i32.eq (i32.sub (local.get $up) (local.get $lo)) (i32.const 2)))\n"
                        "      (local.set $ap (call $tab_get_arr_idx (local.get $t) (local.get $p)))\n"
                        "      (call $tab_set_arr_idx (local.get $t) (local.get $p)"
                        " (call $tab_get_arr_idx (local.get $t) (i32.sub (local.get $up) (i32.const 1))))\n"
                        "      (call $tab_set_arr_idx (local.get $t) (i32.sub (local.get $up) (i32.const 1))"
                        " (local.get $ap))\n"
                        "      (local.set $pi (call $tpart_a_%d (local.get $t) (local.get $lo) (local.get $up)"
                        " (local.get $cmp)))\n"
                        "      (if (i32.lt_s (i32.sub (local.get $pi) (local.get $lo))"
                        " (i32.sub (local.get $up) (local.get $pi)))\n"
                        "        (then (call $tqsort_a_%d (local.get $t) (local.get $lo)"
                        " (i32.sub (local.get $pi) (i32.const 1)) (local.get $cmp))\n"
                        "              (local.set $lo (i32.add (local.get $pi) (i32.const 1))))\n"
                        "        (else (call $tqsort_a_%d (local.get $t) (i32.add (local.get $pi) (i32.const 1))"
                        " (local.get $up) (local.get $cmp))\n"
                        "              (local.set $up (i32.sub (local.get $pi) (i32.const 1)))))\n"
                        "      (br $top))))\n"
                        "  (func $tsort_a_%d (param $tv anyref) (param $cmp (ref $LuaClosure))\n"
                        "    (local $t (ref $LuaTable)) (local $n i32)\n"
                        "    (local.set $t (call $arg_table (local.get $tv)))\n"
                        "    (local.set $n (call $tab_len (local.get $t)))\n"
                        "    (if (i32.gt_s (local.get $n) (i32.const 1))\n"
                        "      (then (call $tqsort_a_%d (local.get $t) (i32.const 1) (local.get $n)"
                        " (local.get $cmp)))))\n",
                        f, f, f, f, f);
        }
    }
    free(tsorts);
    tsorts = NULL;
    n_tsorts = cap_tsorts = 0;
}

static int is_setmeta_new(CG *c, const Expr *e);
static void emit_setmeta_new(CG *c, const Expr *e, int depth);

/* ----- fast string.byte(s [, i]) / s:byte([i]) ----- */

int is_str_byte_1(CG *c, const Expr *e) {
    if (!c->opt_int || (e->kind != EXPR_CALL && e->kind != EXPR_METHOD_CALL)) return 0;
    int b = layout_call_builtin(c, e);
    if (b < 0 && e->kind == EXPR_CALL) b = frozen_builtin_of(c, e->as.call.callee);
    if (b < 0 || builtin_class(b) != BLT_LIB_STRING || strcmp(builtin_name(b), "byte") != 0) return 0;
    size_t na = call_argc(e);
    if (na < 1 || na > 2) return 0;
    if (e->kind == EXPR_METHOD_CALL) {
        if (na == 2 && is_multival_tail(e->as.method_call.args[0])) return 0;
    } else {
        if (is_multival_tail(e->as.call.args[na - 1])) return 0;
    }
    if (na == 2 && !expr_is_int(c, call_arg(e, 1))) return 0;
    return 1;
}

void emit_str_byte_1_args(CG *c, const Expr *e, int depth) {
    emit_expr(c, call_arg(e, 0), depth);
    if (call_argc(e) == 2) emit_int_expr(c, call_arg(e, 1), depth);
    else emit_line(c, depth, "(i64.const 1)\n");
}

/* ----- compile-time specialized string.format(const_fmt, ...) ----- */

#define SFMT_MAX_PARTS 32
#define SFMT_MAX_ARGS  16

typedef struct {
    int is_lit;
    const char *bytes;
    size_t len;
    int conv;
    int flags;
    int width;
    int wnd;
    int prec;
    int arg_idx;
} SFmtPart;

typedef struct {
    int n_parts;
    int n_args;
    NumTy arg_ty[SFMT_MAX_ARGS];
    SFmtPart parts[SFMT_MAX_PARTS];
} SFmtSpec;

static SFmtSpec *sfmts;
static int n_sfmts, cap_sfmts;

static int sfmt_allowed_flags(int conv) {
    switch (conv) {
    case 'd':
    case 'i': return 23;
    case 'u': return 17;
    case 'o':
    case 'x':
    case 'X': return 25;
    case 'c':
    case 'p':
    case 's': return 1;
    case 'f':
    case 'e':
    case 'E':
    case 'g':
    case 'G':
    case 'a':
    case 'A': return 31;
    case 'q': return 0;
    default: return -1;
    }
}

static int sfmt_is_int_conv(int conv) {
    return conv == 'd' || conv == 'i' || conv == 'u' || conv == 'o' || conv == 'x' || conv == 'X' || conv == 'c';
}

static int sfmt_is_float_conv(int conv) {
    return conv == 'f' || conv == 'e' || conv == 'E' || conv == 'g' || conv == 'G' || conv == 'a' || conv == 'A';
}

static int sfmt_parse(const char *s, size_t len, SFmtSpec *out) {
    memset(out, 0, sizeof *out);
    size_t i = 0;
    while (i < len) {
        if (s[i] != '%') {
            size_t j = i + 1;
            while (j < len && s[j] != '%') j++;
            if (out->n_parts >= SFMT_MAX_PARTS) return 0;
            out->parts[out->n_parts++] = (SFmtPart){.is_lit = 1, .bytes = s + i, .len = j - i};
            i = j;
            continue;
        }
        size_t j = i + 1;
        if (j >= len) return 0;
        if (s[j] == '%') {
            if (out->n_parts >= SFMT_MAX_PARTS) return 0;
            out->parts[out->n_parts++] = (SFmtPart){.is_lit = 1, .bytes = s + j, .len = 1};
            i = j + 1;
            continue;
        }
        int flags = 0;
        while (j < len) {
            unsigned char b = (unsigned char)s[j];
            if (b == '-') flags |= 1;
            else if (b == '+') flags |= 2;
            else if (b == ' ') flags |= 4;
            else if (b == '#') flags |= 8;
            else if (b == '0') flags |= 16;
            else break;
            j++;
        }
        int width = 0, wnd = 0;
        while (j < len && (unsigned char)s[j] >= '0' && (unsigned char)s[j] <= '9') {
            width = width * 10 + (s[j] - '0');
            wnd++;
            j++;
        }
        if (wnd > 2) return 0;
        int prec = -1;
        if (j < len && s[j] == '.') {
            j++;
            prec = 0;
            int nd = 0;
            while (j < len && (unsigned char)s[j] >= '0' && (unsigned char)s[j] <= '9') {
                prec = prec * 10 + (s[j] - '0');
                nd++;
                j++;
            }
            if (nd > 2) return 0;
        }
        if (j >= len) return 0;
        int conv = (unsigned char)s[j++];
        int allowed = sfmt_allowed_flags(conv);
        if (allowed < 0 || (flags & ~allowed) != 0) return 0;
        if (conv == 'q' && (wnd > 0 || prec >= 0)) return 0;
        if ((conv == 'c' || conv == 'p') && prec >= 0) return 0;
        if (out->n_args >= SFMT_MAX_ARGS || out->n_parts >= SFMT_MAX_PARTS) return 0;
        out->parts[out->n_parts++] = (SFmtPart){.is_lit = 0,
                                                .conv = conv,
                                                .flags = flags,
                                                .width = width,
                                                .wnd = wnd,
                                                .prec = prec,
                                                .arg_idx = out->n_args++};
        i = j;
    }
    return 1;
}

static int sfmt_spec_eq(const SFmtSpec *a, const SFmtSpec *b) {
    if (a->n_parts != b->n_parts || a->n_args != b->n_args) return 0;
    for (int i = 0; i < a->n_args; i++)
        if (a->arg_ty[i] != b->arg_ty[i]) return 0;
    for (int i = 0; i < a->n_parts; i++) {
        const SFmtPart *pa = &a->parts[i], *pb = &b->parts[i];
        if (pa->is_lit != pb->is_lit) return 0;
        if (pa->is_lit) {
            if (pa->len != pb->len || (pa->len && memcmp(pa->bytes, pb->bytes, pa->len) != 0)) return 0;
        } else {
            if (pa->conv != pb->conv || pa->flags != pb->flags || pa->width != pb->width || pa->wnd != pb->wnd ||
                pa->prec != pb->prec || pa->arg_idx != pb->arg_idx)
                return 0;
        }
    }
    return 1;
}

static int sfmt_register(const SFmtSpec *sp) {
    for (int i = 0; i < n_sfmts; i++)
        if (sfmt_spec_eq(&sfmts[i], sp)) return i;
    if (n_sfmts == cap_sfmts) {
        cap_sfmts = cap_sfmts ? cap_sfmts * 2 : 8;
        sfmts = xrealloc(sfmts, sizeof(SFmtSpec) * (size_t)cap_sfmts);
    }
    sfmts[n_sfmts] = *sp;
    return n_sfmts++;
}

static int sfmt_plan(CG *c, const Expr *e, SFmtSpec *out) {
    if (!c->opt_int || e->kind != EXPR_CALL || e->as.call.nargs < 1) return 0;
    size_t na = e->as.call.nargs;
    if (is_multival_tail(e->as.call.args[na - 1])) return 0;
    int b = layout_call_builtin(c, e);
    if (b < 0) b = frozen_builtin_of(c, e->as.call.callee);
    if (b < 0 || builtin_class(b) != BLT_LIB_STRING || strcmp(builtin_name(b), "format") != 0) return 0;
    const Expr *fmt = e->as.call.args[0];
    if (fmt->kind != EXPR_STRING) return 0;
    if (!sfmt_parse(fmt->as.s.bytes, fmt->as.s.len, out)) return 0;
    if (na - 1 != (size_t)out->n_args) return 0;
    for (int i = 0; i < out->n_parts; i++) {
        const SFmtPart *p = &out->parts[i];
        if (p->is_lit) continue;
        const Expr *arg = e->as.call.args[p->arg_idx + 1];
        if (sfmt_is_int_conv(p->conv)) out->arg_ty[p->arg_idx] = expr_is_int(c, arg) ? NT_INT : NT_ANY;
        else if (sfmt_is_float_conv(p->conv))
            out->arg_ty[p->arg_idx] = (expr_is_float(c, arg) || expr_is_int(c, arg)) ? NT_FLOAT : NT_ANY;
        else out->arg_ty[p->arg_idx] = NT_ANY;
    }
    return 1;
}

static int emit_const_string_format(CG *c, const Expr *e, int depth) {
    SFmtSpec sp;
    if (!sfmt_plan(c, e, &sp)) return 0;
    int id = sfmt_register(&sp);
    ex_call(c, e, CALL_DIRECT);
    emit_linef(c, depth, "(call $sfmt_%d\n", id);
    for (int k = 0; k < sp.n_args; k++) {
        const Expr *arg = e->as.call.args[k + 1];
        if (sp.arg_ty[k] == NT_INT) emit_int_expr(c, arg, depth + 1);
        else if (sp.arg_ty[k] == NT_FLOAT) emit_num_as_f64(c, arg, depth + 1);
        else emit_expr(c, arg, depth + 1);
    }
    emit_line(c, depth, ")\n");
    return 1;
}

void sfmt_emit_module(CG *c) {
    WatBuilder *w = c->w;
    for (int id = 0; id < n_sfmts; id++) {
        const SFmtSpec *sp = &sfmts[id];
        int has_p = 0;
        for (int i = 0; i < sp->n_parts; i++)
            if (!sp->parts[i].is_lit && sp->parts[i].conv == 'p') has_p = 1;
        wat_appendf(w, "  (func $sfmt_%d", id);
        for (int k = 0; k < sp->n_args; k++) {
            const char *ty = sp->arg_ty[k] == NT_INT ? "i64" : sp->arg_ty[k] == NT_FLOAT ? "f64"
                                                                                         : "anyref";
            wat_appendf(w, " (param $a%d %s)", k, ty);
        }
        wat_append(w, " (result anyref)\n    (local $bld (ref $Builder))");
        if (has_p) wat_append(w, " (local $s (ref $LuaArr))");
        wat_append(w, "\n    (local.set $bld (call $builder_take))\n");
        for (int i = 0; i < sp->n_parts; i++) {
            const SFmtPart *p = &sp->parts[i];
            if (p->is_lit) {
                if (p->len == 1) {
                    wat_appendf(w, "    (call $builder_append_byte (local.get $bld) (i32.const %u))\n",
                                (unsigned char)p->bytes[0]);
                } else {
                    char eb[160];
                    wat_appendf(w,
                                "    (call $builder_append (local.get $bld)"
                                " (ref.as_non_null (struct.get $LuaString $bytes %s))"
                                " (i32.const 0) (i32.const %zu))\n",
                                kstr_expr(c, p->bytes, p->len, eb, sizeof eb), p->len);
                }
                continue;
            }
            int k = p->arg_idx;
            char val[64];
            if (sfmt_is_int_conv(p->conv)) {
                if (sp->arg_ty[k] == NT_INT) snprintf(val, sizeof val, "(local.get $a%d)", k);
                else snprintf(val, sizeof val, "(call $as_int_co (local.get $a%d))", k);
            } else if (sfmt_is_float_conv(p->conv)) {
                if (sp->arg_ty[k] == NT_FLOAT) snprintf(val, sizeof val, "(local.get $a%d)", k);
                else snprintf(val, sizeof val, "(call $as_float_co (local.get $a%d))", k);
            } else {
                snprintf(val, sizeof val, "(local.get $a%d)", k);
            }
            switch (p->conv) {
            case 'd':
            case 'i':
                wat_appendf(w,
                            "    (call $fmt_int (local.get $bld) %s (i32.const 1) (i32.const 10) (i32.const 0)"
                            " (i32.const %d) (i32.const %d) (i32.const %d))\n",
                            val, p->flags, p->width, p->prec);
                break;
            case 'u':
                wat_appendf(w,
                            "    (call $fmt_int (local.get $bld) %s (i32.const 0) (i32.const 10) (i32.const 0)"
                            " (i32.const %d) (i32.const %d) (i32.const %d))\n",
                            val, p->flags, p->width, p->prec);
                break;
            case 'o':
                wat_appendf(w,
                            "    (call $fmt_int (local.get $bld) %s (i32.const 0) (i32.const 8) (i32.const 0)"
                            " (i32.const %d) (i32.const %d) (i32.const %d))\n",
                            val, p->flags, p->width, p->prec);
                break;
            case 'x':
            case 'X':
                wat_appendf(w,
                            "    (call $fmt_int (local.get $bld) %s (i32.const 0) (i32.const 16) (i32.const %d)"
                            " (i32.const %d) (i32.const %d) (i32.const %d))\n",
                            val, p->conv == 'X' ? 1 : 0, p->flags, p->width, p->prec);
                break;
            case 'c':
                wat_appendf(w, "    (call $fmt_char (local.get $bld) %s (i32.const %d) (i32.const %d))\n", val,
                            p->flags, p->width);
                break;
            case 'f':
            case 'e':
            case 'E':
            case 'g':
            case 'G':
            case 'a':
            case 'A':
                wat_appendf(w,
                            "    (call $fmt_f64 (local.get $bld) %s (i32.const %d)"
                            " (i32.const %d) (i32.const %d) (i32.const %d))\n",
                            val, p->conv, p->flags, p->width, p->prec);
                break;
            case 's':
                if (p->flags == 0 && p->wnd == 0 && p->prec < 0)
                    wat_appendf(w, "    (call $fmt_str_plain (local.get $bld) %s)\n", val);
                else
                    wat_appendf(w,
                                "    (call $fmt_str_mod (local.get $bld) %s (i32.const %d) (i32.const %d)"
                                " (i32.const %d))\n",
                                val, p->flags, p->width, p->prec);
                break;
            case 'q': wat_appendf(w, "    (call $fmt_quote (local.get $bld) %s)\n", val); break;
            case 'p':
                wat_appendf(w,
                            "    (local.set $s (call $str_bytes (call $fmt_ptr %s)))\n"
                            "    (call $fmt_pad_str (local.get $bld) (local.get $s) (array.len (local.get $s))"
                            " (i32.const %d) (i32.const %d))\n",
                            val, p->flags, p->width);
                break;
            default: break;
            }
        }
        wat_append(w, "    (call $builder_give (local.get $bld)))\n");
    }
    free(sfmts);
    sfmts = NULL;
    n_sfmts = cap_sfmts = 0;
}

/* A call returning (ref $ArgArr) — the full multi-value result. */
void emit_call_array(CG *c, const Expr *e, int depth) {
    if (is_setmeta_new(c, e)) {
        emit_line(c, depth, "(array.new_fixed $ArgArr 1\n");
        emit_setmeta_new(c, e, depth + 1);
        emit_line(c, depth, ")\n");
        return;
    }
    if (tsort_plan(c, e, NULL, NULL)) {
        emit_line(c, depth, "(block (result (ref $ArgArr))\n");
        emit_table_sort_call(c, e, depth + 1);
        emit_line(c, depth + 1, "(global.get $g_empty_args))\n");
        return;
    }
    {
        SFmtSpec sp;
        if (sfmt_plan(c, e, &sp)) {
            emit_line(c, depth, "(array.new_fixed $ArgArr 1\n");
            emit_const_string_format(c, e, depth + 1);
            emit_line(c, depth, ")\n");
            return;
        }
    }
    const LuaFunc *dt = direct_call_target(c, e);
    if (dt && direct_args_typed_ok(c, e, dt)) {
        /* Direct-args call: pass the closure + (typed) args to $user_N_da,
         * no $ArgArr allocation. Returns the result array like $lua_call_any.
         * (Frame push/pop is skipped — a known function needs no __call walk;
         * error positions inside it fall back to the caller's frame, matching
         * the project's "error position not tracked" stance.) */
        emit_direct_call(c, e, dt, "da", depth);
        return;
    }
    ex_call(c, e, CALL_INDIRECT);
    if (e->kind == EXPR_METHOD_CALL) emit_park_receiver(c, e, depth);
    emit_line(c, depth, "(call $lua_call_any\n");
    emit_callee(c, e, depth + 1);
    emit_call_args_array(c, e, depth + 1);
    emit_linef(c, depth + 1, "(i32.const %d)\n", e->line);
    emit_line(c, depth, ")\n");
}

/* A single-result call through $lua_call1 (the callee's $fast entry): the
 * callee, then the arguments in order — a method call's receiver first —
 * nil-padded to four, plus the count. Callers check fast_call_nargs first. */
void emit_fast_call(CG *c, const Expr *e, int depth) {
    int n = fast_call_nargs(c, e);
    Expr *const *args;
    size_t na;
    call_arg_list(e, &args, &na);
    ex_call(c, e, CALL_INDIRECT);
    if (e->kind == EXPR_METHOD_CALL) emit_park_receiver(c, e, depth);
    emit_line(c, depth, "(call $lua_call1\n");
    emit_callee(c, e, depth + 1);
    if (e->kind == EXPR_METHOD_CALL) emit_line(c, depth + 1, "(local.get $tmp_any)\n");
    for (size_t i = 0; i < na; i++) emit_expr(c, args[i], depth + 1);
    for (int i = n; i < FAST_MAX_ARGS; i++) emit_line(c, depth + 1, "(ref.null any)\n");
    emit_linef(c, depth + 1, "(i32.const %d) (i32.const %d)\n", n, e->line);
    emit_line(c, depth, ")\n");
}

/* setmetatable(<a table constructor>, mt) with the builtin nothing replaces:
 * built and given its metatable inline ($setmeta_new), with no call. */
static int is_setmeta_new(CG *c, const Expr *e) {
    if (!c->opt_int || e->kind != EXPR_CALL || e->as.call.nargs != 2 || e->as.call.args[0]->kind != EXPR_TABLE ||
        is_multival_tail(e->as.call.args[1]))
        return 0;
    int b = frozen_builtin_of(c, e->as.call.callee);
    return b >= 0 && builtin_class(b) == BLT_TOPLEVEL && strcmp(builtin_name(b), "setmetatable") == 0;
}
static void emit_setmeta_new(CG *c, const Expr *e, int depth) {
    ex_call(c, e, CALL_DIRECT);
    int lay = layout_of_ctor(c, e->as.call.args[0]);
    if (lay >= 0 && layout_is_sealed(c, lay)) {
        const Expr *mt = e->as.call.args[1];
        if (mt->kind == EXPR_VAR || mt->kind == EXPR_NIL) {
            emit_expr(c, e->as.call.args[0], depth);
            return;
        }
        emit_line(c, depth, "(block (result anyref)\n");
        emit_expr(c, e->as.call.args[0], depth + 1);
        emit_line(c, depth + 1, "(drop\n");
        emit_expr(c, mt, depth + 2);
        emit_line(c, depth + 1, ")\n");
        emit_line(c, depth, ")\n");
        return;
    }
    emit_line(c, depth, "(call $setmeta_new\n");
    emit_expr(c, e->as.call.args[0], depth + 1);
    emit_expr(c, e->as.call.args[1], depth + 1);
    emit_line(c, depth, ")\n");
}

/* A call in single-value context: the direct single-result entry, the fast
 * entry, or the full call with its first result taken. */
static void emit_call(CG *c, const Expr *e, int depth) {
    if (is_setmeta_new(c, e)) {
        emit_setmeta_new(c, e, depth);
        return;
    }
    if (tsort_plan(c, e, NULL, NULL)) {
        emit_line(c, depth, "(block (result anyref)\n");
        emit_table_sort_call(c, e, depth + 1);
        emit_line(c, depth + 1, "(ref.null any))\n");
        return;
    }
    if (is_str_byte_1(c, e)) {
        ex_call(c, e, CALL_DIRECT);
        emit_line(c, depth, "(call $str_byte_1_val\n");
        emit_str_byte_1_args(c, e, depth + 1);
        emit_line(c, depth, ")\n");
        return;
    }
    if (emit_const_string_format(c, e, depth)) return;
    const LuaFunc *dt = direct_call_target(c, e);
    if (dt && direct_args_typed_ok(c, e, dt)) {
        /* Single-value direct call: invoke the $user_N_da1 entry, which returns
         * one value directly — no $ArgArr and no $args_first. A numeric-returning
         * call is routed through emit_int/float_expr upstream (expr_is_int/float),
         * so when we get here ret_ty is ANY and $user_N_da1 yields one anyref. */
        emit_typed_direct_call1(c, e, dt, depth);
        return;
    }
    if (fast_call_nargs(c, e) >= 0) {
        emit_fast_call(c, e, depth);
        return;
    }
    emit_line(c, depth, "(call $args_first\n");
    emit_call_array(c, e, depth + 1);
    emit_line(c, depth, ")\n");
}

/* ----- tail calls -----
 * `return f(args)` / `return obj:m(args)` lowers to a return_call_ref, so
 * deep recursion doesn't grow the wasm call stack. */

/* Evaluate a tail call's callee into $tmp_callee — not $tmp_any, which a
 * method call among the arguments reuses for its receiver while the
 * arguments are evaluated. */
static void emit_tail_callee(CG *c, const Expr *e, int depth) {
    if (e->kind == EXPR_METHOD_CALL) emit_park_receiver(c, e, depth);
    emit_line(c, depth, "(local.set $tmp_callee\n");
    emit_callee(c, e, depth + 1);
    emit_line(c, depth, ")\n");
}

/* The end of a tail call whose callee is in $tmp_callee. A closure takes over
 * the caller's frame — its line becomes this call site's, so error() and
 * tracebacks see it — and is entered with `entry_call`, a return_call_ref.
 * Anything else (a __call table, a non-callable) takes `slow_call`, an
 * ordinary call that walks __call or raises: losing TCO for a metamethod hop
 * is fine. */
static void emit_tail_dispatch(CG *c, int line, const char *entry_call, const char *slow_call, int depth) {
    emit_line(c, depth, "(if (ref.test (ref $LuaClosure) (local.get $tmp_callee))\n");
    emit_line(c, depth + 1, "(then\n");
    emit_line(c, depth + 2, "(local.set $tmp_clo (ref.cast (ref $LuaClosure) (local.get $tmp_callee)))\n");
    emit_linef(c, depth + 2,
               "(call $replace_top_call_frame (i32.const %d) "
               "(struct.get $LuaClosure $weight (ref.as_non_null (local.get $tmp_clo))))\n",
               line);
    emit_linef(c, depth + 2, "%s))\n", entry_call);
    emit_linef(c, depth, "(return %s)\n", slow_call);
}

/* A tail call through the callee's $code: the arguments as an array. */
void emit_tail_call(CG *c, const Expr *e, int depth) {
    if (is_setmeta_new(c, e)) { /* a builtin's call: no stack to keep flat */
        emit_line(c, depth, "(return (array.new_fixed $ArgArr 1\n");
        emit_setmeta_new(c, e, depth + 1);
        emit_line(c, depth, "))\n");
        return;
    }
    {
        SFmtSpec sp;
        if (sfmt_plan(c, e, &sp)) {
            emit_line(c, depth, "(return (array.new_fixed $ArgArr 1\n");
            emit_const_string_format(c, e, depth + 1);
            emit_line(c, depth, "))\n");
            return;
        }
    }
    ex_call(c, e, CALL_INDIRECT);
    emit_tail_callee(c, e, depth);
    emit_line(c, depth, "(local.set $tmp_args\n");
    emit_call_args_array(c, e, depth + 1);
    emit_line(c, depth, ")\n");
    char slow[160];
    snprintf(slow, sizeof slow,
             "(call $lua_call_any (local.get $tmp_callee) (ref.as_non_null (local.get $tmp_args)) (i32.const %d))",
             e->line);
    emit_tail_dispatch(c, e->line,
                       "(return_call_ref $LuaFn (ref.as_non_null (local.get $tmp_clo)) "
                       "(ref.as_non_null (local.get $tmp_args)) "
                       "(struct.get $LuaClosure $code (ref.as_non_null (local.get $tmp_clo))))",
                       slow, depth);
}

/* A tail call inside a $user_N_f body that fits the fast entry: through the
 * callee's $fast, the arguments evaluated in order into $ta0..$ta3 (a method
 * call's receiver first). */
void emit_fast_tail_call(CG *c, const Expr *e, int depth) {
    {
        SFmtSpec sp;
        if (sfmt_plan(c, e, &sp)) {
            emit_line(c, depth, "(return\n");
            emit_const_string_format(c, e, depth + 1);
            emit_line(c, depth, ")\n");
            return;
        }
    }
    int n = fast_call_nargs(c, e), k = 0;
    Expr *const *args;
    size_t na;
    call_arg_list(e, &args, &na);
    ex_call(c, e, CALL_INDIRECT);
    emit_tail_callee(c, e, depth);
    if (e->kind == EXPR_METHOD_CALL) emit_line(c, depth, "(local.set $ta0 (local.get $tmp_any))\n"), k = 1;
    for (size_t i = 0; i < na; i++, k++) {
        emit_linef(c, depth, "(local.set $ta%d\n", k);
        emit_expr(c, args[i], depth + 1);
        emit_line(c, depth, ")\n");
    }
    char regs[160], entry[384], slow[256];
    int off = 0;
    for (int i = 0; i < FAST_MAX_ARGS; i++)
        off += snprintf(regs + off, sizeof regs - (size_t)off, i < n ? " (local.get $ta%d)" : " (ref.null any)", i);
    snprintf(entry, sizeof entry,
             "(return_call_ref $LuaFn1 (ref.as_non_null (local.get $tmp_clo))%s (i32.const %d) "
             "(struct.get $LuaClosure $fast (ref.as_non_null (local.get $tmp_clo))))",
             regs, n);
    snprintf(slow, sizeof slow, "(call $lua_call1 (local.get $tmp_callee)%s (i32.const %d) (i32.const %d))", regs, n,
             e->line);
    emit_tail_dispatch(c, e->line, entry, slow, depth);
}

/* ----- function expression: build a closure -----
 * The upvalue array collects the parent's boxes per the function's
 * upvalue table.
 */
void emit_function_expr(CG *c, const LuaFunc *fn, int depth) {
    int once = c->clo_once && c->clo_once[fn->func_idx]; /* kept in $clo<f> (compute_closure_once) */
    if (once) {
        emit_line(c, depth, "(block (result (ref $LuaClosure))\n");
        emit_linef(c, depth + 1, "(global.set $clo%d\n", fn->func_idx);
        depth += 2;
    }
    emit_line(c, depth, "(struct.new $LuaClosure\n");
    emit_linef(c, depth + 1, "(ref.func $user_%d)\n", fn->func_idx);
    if (fn->n_upvalues == 0) {
        emit_line(c, depth + 1, "(global.get $g_empty_upvals)\n");
    } else {
        emit_linef(c, depth + 1, "(array.new_fixed $UpvalArr %d\n", fn->n_upvalues);
        for (int i = 0; i < fn->n_upvalues; i++) {
            UpvalueRef *u = &fn->upvalues[i];
            VarKind k = (u->src == UPVAL_FROM_LOCAL) ? VAR_LOCAL : VAR_UPVAL;
            emit_box_ref(c, k, u->idx, depth + 2);
        }
        emit_line(c, depth + 1, ")\n");
    }
    emit_linef(c, depth + 1, "(i32.const %d)\n", fn_frame_weight(c, fn));
    emit_indent(c, depth + 1);
    if (fn_has_fast_entry(c, fn)) wat_appendf(c->w, "(ref.func $user_%d_f)\n", fn->func_idx);
    else wat_append(c->w, "(ref.func $fast_adapter)\n");
    emit_linef(c, depth + 1, "(i32.const %d)\n", fn->func_idx);
    emit_line(c, depth, ")\n");
    if (once) {
        emit_line(c, depth - 1, ")\n");
        emit_linef(c, depth - 1, "(ref.as_non_null (global.get $clo%d)))\n", fn->func_idx);
    }
}

/* A pinned call's callee, K's one closure, when finding it runs no code:
 * from $clo<K> rather than through the lookup (--check-proofs: the lookup,
 * checked against it). The lookup still runs for a nil receiver, to raise. */
static int closure_known(CG *c, const Expr *e, const LuaFunc *K) {
    return (e->kind == EXPR_METHOD_CALL || e->kind == EXPR_CALL) && c->clo_once && c->clo_once[K->func_idx] &&
           layout_call_raw(c, e);
}

/* ----- table operations ----- */
static void emit_index_expr(CG *c, const Expr *e, int depth) {
    int fb = c->no_freeze ? -1 : frozen_builtin_of(c, e);
    if (fb >= 0 && c->check) { /* the closure, checked against the lookup */
        pc_frozen_open(c, fb, depth);
        c->no_freeze = 1;
        emit_index_expr(c, e, depth + 1);
        c->no_freeze = 0;
        pc_frozen_close(c, e, depth);
        return;
    }
    if (fb >= 0) { /* `math.floor` of a library table nothing stores into: the closure */
        emit_linef(c, depth, "(global.get $g_%s)\n", builtin_func_name(fb) + 1);
        return;
    }
    /* `t[k]`. Use the runtime $lua_index helper instead of an inline
     * (ref.cast (ref $LuaTable) …) so that strings transparently route
     * through the string library and other-typed receivers throw a
     * Lua-shaped error with a source line. For an int-typed key, the
     * array part is probed inline (arrays.c) with the raw i64. */
    if (e->as.index.key->kind == EXPR_STRING && e->as.index.key->as.s.len <= KSTR_MAX) {
        /* `t.name` / `t["lit"]`: the hoisted key global goes straight to the
         * hash part (strings never live in the array part), through the
         * site's inline cache when the specializer is on. */
        ex_index(c, e, IDX_CONST);
        char icb[48], lab[32];
        const char *ic = ic_new(c, icb, sizeof icb);
        const char *la = ic ? layout_access(c, LACC_READ, e->as.index.table, e->as.index.key->as.s.bytes,
                                            e->as.index.key->as.s.len, lab, sizeof lab)
                            : NULL;
        if (la) emit_linef(c, depth, "(call %s\n", la);
        else emit_line(c, depth, ic ? "(call $lua_index_ic\n" : "(call $lua_index_sk\n");
        emit_expr(c, e->as.index.table, depth + 1);
        emit_string_literal(c, e->as.index.key->as.s.bytes, e->as.index.key->as.s.len, depth + 1);
        emit_linef(c, depth + 1, "(i32.const %d)%s%s\n", e->line, ic ? " " : "", ic ? ic : "");
        emit_line(c, depth, ")\n");
        return;
    }
    if (e->as.index.key->kind == EXPR_VAR && e->as.index.key->as.var.kind == VAR_LOCAL &&
        slot_is_maybe(c, e->as.index.key->as.var.idx)) {
        /* Maybe-typed key: the cell goes over unboxed; an int probes the
         * array part inline, anything else boxes on the slow path. */
        ex_index(c, e, IDX_ARRAY);
        MCell k = mcell_slot(e->as.index.key->as.var.idx);
        int n = emit_ix_get_open(c, depth);
        emit_expr(c, e->as.index.table, depth + 1);
        emit_ix_get_close(c, n, &k, e->line, depth);
        return;
    }
    if (c->opt_int && expr_is_int(c, e->as.index.key)) {
        ex_index(c, e, IDX_ARRAY);
        if (emit_hoist_any_read(c, e, depth)) return;
        int n = emit_ix_get_open(c, depth);
        emit_expr(c, e->as.index.table, depth + 1);
        emit_int_expr(c, e->as.index.key, depth + 1);
        emit_ix_get_close(c, n, NULL, e->line, depth);
        return;
    }
    ex_index(c, e, IDX_KEY);
    emit_line(c, depth, "(call $lua_index\n");
    emit_expr(c, e->as.index.table, depth + 1);
    emit_expr(c, e->as.index.key, depth + 1);
    emit_linef(c, depth + 1, "(i32.const %d)\n", e->line);
    emit_line(c, depth, ")\n");
}

/* Largest record a constructor builds on a cached shape; matches the
 * runtime's $shape_share_max (a table with more keys is a dictionary). */
#define CTOR_SHAPE_MAX 32

/* The number of `name = v` fields of a constructor that can be built on a
 * cached shape: every non-positional key a hoistable constant string, all
 * distinct, at most CTOR_SHAPE_MAX of them. 0 when there are none or the
 * constructor doesn't qualify (computed keys keep the incremental path). */
static int ctor_shape_fields(const CG *c, const Expr *e) {
    if (!c->opt_int) return 0;
    int n = e->as.table_ctor.n_entries, k = 0;
    for (int i = 0; i < n; i++) {
        const TableEntry *ent = &e->as.table_ctor.entries[i];
        if (ent->kind == TENT_POSITIONAL) continue;
        if (ent->key->kind != EXPR_STRING || ent->key->as.s.len > KSTR_MAX) return 0;
        for (int j = 0; j < i; j++) {
            const TableEntry *o = &e->as.table_ctor.entries[j];
            if (o->kind != TENT_POSITIONAL && o->key->as.s.len == ent->key->as.s.len &&
                memcmp(o->key->as.s.bytes, ent->key->as.s.bytes, ent->key->as.s.len) == 0)
                return 0;
        }
        k++;
    }
    return k <= CTOR_SHAPE_MAX ? k : 0;
}

/* Largest list constructor `{v1, ..., vn}` built from one array.new_fixed. */
#define CTOR_LIST_MAX 1000

/* A constructor of positional values only, none of them a multi-value tail. */
static int ctor_is_list(const Expr *e) {
    int n = e->as.table_ctor.n_entries;
    if (n == 0 || n > CTOR_LIST_MAX) return 0;
    for (int i = 0; i < n; i++)
        if (e->as.table_ctor.entries[i].kind != TENT_POSITIONAL) return 0;
    return !is_multival_tail(e->as.table_ctor.entries[n - 1].value);
}

static void emit_table_ctor(CG *c, const Expr *e, int depth) {
    int n = e->as.table_ctor.n_entries;
    int lay = layout_of_ctor(c, e);
    if (lay >= 0) {
        /* A record the layout analysis gave a struct type (design note 26). */
        emit_layout_ctor(c, e, lay, depth);
        return;
    }
    if (ctor_is_list(e)) {
        /* `{v1, ..., vn}`: pure-float, float-promoted, or pure-int lists start dense; others in $TArr. */
        if (c->opt_int) {
            int prom = layout_ctor_promote_float(c, e);
            int all_f = 1, all_i = 1, all_num = 1;
            for (int i = 0; i < n && (all_f || all_i || all_num); i++) {
                const Expr *v = e->as.table_ctor.entries[i].value;
                int f = expr_is_float(c, v), iv = expr_is_int(c, v);
                all_f &= f;
                all_i &= iv;
                all_num &= f || iv;
            }
            if (all_f || (prom && all_num)) {
                emit_line(c, depth, "(call $tab_new_farr\n");
                emit_linef(c, depth + 1, "(array.new_fixed $FArr %d\n", n);
                for (int i = 0; i < n; i++) {
                    const Expr *v = e->as.table_ctor.entries[i].value;
                    if (expr_is_float(c, v)) {
                        emit_float_expr(c, v, depth + 2);
                    } else if (c->check) {
                        emit_line(c, depth + 2, "(call $pc_exact_f64\n");
                        emit_int_expr(c, v, depth + 3);
                        pc_exact_f64_close(c, v->line, depth + 3);
                    } else {
                        emit_line(c, depth + 2, "(f64.convert_i64_s\n");
                        emit_int_expr(c, v, depth + 3);
                        emit_line(c, depth + 2, ")\n");
                    }
                }
                emit_line(c, depth + 1, "))\n");
                return;
            }
            if (all_i) {
                emit_line(c, depth, "(call $tab_new_iarr\n");
                emit_linef(c, depth + 1, "(array.new_fixed $I64Arr %d\n", n);
                for (int i = 0; i < n; i++) emit_int_expr(c, e->as.table_ctor.entries[i].value, depth + 2);
                emit_line(c, depth + 1, "))\n");
                return;
            }
        }
        emit_line(c, depth, "(call $tab_new_arr\n");
        emit_linef(c, depth + 1, "(array.new_fixed $TArr %d\n", n);
        for (int i = 0; i < n; i++) emit_expr(c, e->as.table_ctor.entries[i].value, depth + 2);
        emit_line(c, depth + 1, "))\n");
        return;
    }
    /* Wrap in a block so the constructor appears as a single folded
     * expression from outside (works inside array.new_fixed arg lists,
     * function calls, etc.) but uses stack-form internally to keep the
     * in-progress table on the operand stack across entries. */
    emit_line(c, depth, "(block (result anyref)\n");
    int nshape = ctor_shape_fields(c, e);
    if (nshape > 0) {
        /* Its fields' final layout is known: start from the site's cached
         * shape (built on first use) and fill values in by position. */
        int site = c->n_ctor_shapes++;
        emit_linef(c, depth + 1, "(if (ref.is_null (global.get $cshape_%d))\n", site);
        emit_linef(c, depth + 2, "(then (global.set $cshape_%d (call $shape_for_keys (array.new_fixed $TArr %d", site,
                   nshape);
        for (int i = 0; i < n; i++) {
            const TableEntry *ent = &e->as.table_ctor.entries[i];
            if (ent->kind == TENT_POSITIONAL) continue;
            char eb[160];
            wat_appendf(c->w, " %s", kstr_expr(c, ent->key->as.s.bytes, ent->key->as.s.len, eb, sizeof eb));
        }
        wat_append(c->w, ")))))\n");
        emit_linef(c, depth + 1, "(call $tab_new_shaped (ref.as_non_null (global.get $cshape_%d)))\n", site);
    } else if (n == 0 && c->opt_int && layout_is_smap_ctor(c, e)) {
        emit_line(c, depth + 1, "(call $tab_new_smap)\n");
    } else {
        emit_line(c, depth + 1, "(call $tab_new)\n");
    }
    int field_pos = 0;
    int pos_idx = 1;
    /* If the final entry is positional AND a multi-value tail (call/vararg),
     * we splice all of its values rather than just taking the first. */
    int splice_last = (n > 0 &&
                       e->as.table_ctor.entries[n - 1].kind == TENT_POSITIONAL &&
                       is_multival_tail(e->as.table_ctor.entries[n - 1].value));
    int last_normal = splice_last ? n - 1 : n;
    for (int i = 0; i < last_normal; i++) {
        TableEntry *ent = &e->as.table_ctor.entries[i];
        emit_line(c, depth + 1, "local.tee $tmp_tab\n");
        emit_line(c, depth + 1, "(ref.as_non_null (local.get $tmp_tab))\n");
        if (ent->kind == TENT_POSITIONAL) {
            /* Raw integer key: straight to the array part, no key boxing. */
            emit_linef(c, depth + 1, "(i64.const %d)\n", pos_idx++);
            emit_expr(c, ent->value, depth + 1);
            emit_line(c, depth + 1, "call $tab_set_ik\n");
            continue;
        }
        if (nshape > 0) {
            /* A field of a shaped constructor: its value goes to its position. */
            int vfloat = expr_is_float(c, ent->value);
            emit_linef(c, depth + 1, "(i32.const %d)\n", field_pos++);
            if (vfloat) emit_float_expr(c, ent->value, depth + 1);
            else emit_expr(c, ent->value, depth + 1);
            emit_line(c, depth + 1, vfloat ? "call $tab_put_pos_f\n" : "call $tab_put_pos\n");
            continue;
        }
        if (ent->key->kind == EXPR_STRING && ent->key->as.s.len <= KSTR_MAX) {
            /* `{name = v}`: hoisted key global + its precomputed hash, straight
             * into the hash part (a fresh table has no metatable). A provably
             * float value goes into the unboxed float storage. */
            char eb[160];
            int vfloat = c->opt_int && expr_is_float(c, ent->value);
            emit_linef(c, depth + 1, "%s\n",
                       kstr_expr(c, ent->key->as.s.bytes, ent->key->as.s.len, eb, sizeof eb));
            emit_linef(c, depth + 1, "(i32.const %d)\n",
                       (int)kstr_hash(ent->key->as.s.bytes, ent->key->as.s.len));
            if (vfloat) emit_float_expr(c, ent->value, depth + 1);
            else emit_expr(c, ent->value, depth + 1);
            emit_line(c, depth + 1, vfloat ? "call $tab_set_f_hash_str\n" : "call $tab_set_hash_str\n");
            continue;
        }
        emit_expr(c, ent->key, depth + 1);
        emit_expr(c, ent->value, depth + 1);
        emit_line(c, depth + 1, "call $tab_set\n");
    }
    if (splice_last) {
        /* (call $tab_append_args (local.tee $tmp_tab) (i32.const pos_idx) <args>) */
        emit_line(c, depth + 1, "local.tee $tmp_tab\n");
        emit_line(c, depth + 1, "(call $tab_append_args\n");
        emit_line(c, depth + 2, "(ref.as_non_null (local.get $tmp_tab))\n");
        emit_linef(c, depth + 2, "(i32.const %d)\n", pos_idx);
        emit_multival_array(c, e->as.table_ctor.entries[n - 1].value, depth + 2);
        emit_line(c, depth + 1, ")\n");
    }
    emit_line(c, depth, ")\n");
}

/* ----- unboxed int / float expression trees ----- */

/* The inline spelling of an integer binop: an i64 opcode (*iop) or a prelude
 * function (*fn). Shared with the --check-proofs helpers (proofs.c), which
 * compute what the inline code computes; --check-proofs=selftest makes `+`
 * wrong here, so a test can watch the check fire. */
void int_binop_native(const CG *c, BinOp op, const char **iop, const char **fn) {
    *iop = *fn = NULL;
    switch (op) {
    case BIN_ADD: *iop = c->check == 2 ? "i64.sub" : "i64.add"; break;
    case BIN_SUB: *iop = "i64.sub"; break;
    case BIN_MUL: *iop = "i64.mul"; break;
    case BIN_BAND: *iop = "i64.and"; break;
    case BIN_BOR: *iop = "i64.or"; break;
    case BIN_BXOR: *iop = "i64.xor"; break;
    case BIN_FDIV: *fn = "$idiv_floor"; break;
    case BIN_MOD: *fn = "$imod_floor"; break;
    default: break;
    }
}

/* The --check-proofs helper of an integer binop (proofs.c). */
static const char *pc_int_binop(CG *c, BinOp op, char *buf, size_t cap) {
    const char *iop, *fn;
    int_binop_native(c, op, &iop, &fn);
    char native[96];
    if (fn) snprintf(native, sizeof native, "(call %s (local.get $a) (local.get $b))", fn);
    else snprintf(native, sizeof native, "(%s (local.get $a) (local.get $b))", iop);
    snprintf(buf, cap, "$pc_int_%s", binop_helper(op) + 5);
    return pc_helper(c, buf, "i64", "i64", "i64", native, binop_helper(op));
}

/* The message argument of a --check-proofs helper call for operator e. */
static void emit_pc_msg(CG *c, const Expr *e, int depth) {
    char what[16], buf[96];
    snprintf(what, sizeof what, "`%s`",
             e->kind == EXPR_BINOP ? binop_text(e->as.binop.op) : e->as.unop.op == UN_NEG ? "-"
                                                                                          : "~");
    emit_linef(c, depth, "%s\n", pc_msg(c, e->line, what, buf, sizeof buf));
}

/* Emit `e` (which must satisfy expr_is_int) as a raw i64 on the wasm stack. */
void emit_int_expr(CG *c, const Expr *e, int depth) {
    if (!c->ok) return;
    switch (e->kind) {
    case EXPR_INT:
        emit_linef(c, depth, "(i64.const %lld)\n", (long long)e->as.i_val);
        return;
    case EXPR_INDEX: /* an int field of a layout table (note 26), or a speculated element */
        if (spec_read(c, e)) emit_spec_read(c, e, depth);
        else emit_layout_read_typed(c, e, depth);
        return;
    case EXPR_VAR:
        if (e->as.var.kind == VAR_UPVAL || slot_is_ibox(c, e->as.var.idx)) {
            emit_line(c, depth, "(struct.get $IBox $i ");
            emit_ibox_ref(c, e->as.var.kind, e->as.var.idx);
            wat_append(c->w, ")\n");
        } else {
            emit_linef(c, depth, "(local.get %s%d)\n", int_slot_local(c, e->as.var.idx), e->as.var.idx);
        }
        return;
    case EXPR_UNOP:
        if (e->as.unop.op == UN_LEN) { /* no __len (layout_len_raw): the raw length */
            emit_line(c, depth, "(call $len_raw\n");
            if (c->check) emit_line(c, depth + 1, "(call $pc_len_raw\n");
            emit_expr(c, e->as.unop.operand, depth + 1 + c->check);
            if (c->check) pc_len_raw_close(c, e->line, depth + 2);
            emit_line(c, depth, ")\n");
            return;
        }
        ex_op(c, e, OPC_NATIVE);
        if (c->check) {
            int neg = e->as.unop.op == UN_NEG;
            emit_linef(c, depth, "(call %s\n",
                       pc_helper(c, neg ? "$pc_int_neg" : "$pc_int_bnot", "i64", NULL, "i64",
                                 neg ? "(i64.sub (i64.const 0) (local.get $a))" : "(i64.xor (i64.const -1) (local.get $a))",
                                 neg ? "$lua_neg" : "$lua_bnot"));
            emit_int_expr(c, e->as.unop.operand, depth + 1);
            emit_pc_msg(c, e, depth + 1);
            emit_line(c, depth, ")\n");
            return;
        }
        if (e->as.unop.op == UN_NEG) {
            emit_line(c, depth, "(i64.sub (i64.const 0)\n");
            emit_int_expr(c, e->as.unop.operand, depth + 1);
            emit_line(c, depth, ")\n");
        } else { /* UN_BNOT */
            emit_line(c, depth, "(i64.xor (i64.const -1)\n");
            emit_int_expr(c, e->as.unop.operand, depth + 1);
            emit_line(c, depth, ")\n");
        }
        return;
    case EXPR_BINOP: {
        ex_op(c, e, OPC_NATIVE);
        const char *op = NULL, *fn = NULL;
        int_binop_native(c, e->as.binop.op, &op, &fn);
        emit_indent(c, depth);
        char hb[64];
        const char *checked = c->check ? pc_int_binop(c, e->as.binop.op, hb, sizeof hb) : NULL;
        if (checked) wat_appendf(c->w, "(call %s\n", checked);
        else if (fn) wat_appendf(c->w, "(call %s\n", fn);
        else wat_appendf(c->w, "(%s\n", op);
        emit_int_expr(c, e->as.binop.lhs, depth + 1);
        emit_int_expr(c, e->as.binop.rhs, depth + 1);
        if (checked) emit_pc_msg(c, e, depth + 1);
        emit_line(c, depth, ")\n");
        return;
    }
    case EXPR_CALL:
    case EXPR_METHOD_CALL:
        /* Guarded by expr_is_int: a typed math call, or a direct call to an
         * int-returning function. */
        if (math_call_type(c, e) == NT_INT) emit_typed_math_call(c, e, depth);
        else emit_typed_direct_call1(c, e, direct_call_target(c, e), depth);
        return;
    default:
        cg_error(c, "emit_int_expr on non-integer expression");
    }
}

/* Emit a numeric (int- or float-typed) expression as a raw f64, converting an
 * integer operand with f64.convert_i64_s. */
void emit_num_as_f64(CG *c, const Expr *e, int depth) {
    if (expr_is_float(c, e)) {
        emit_float_expr(c, e, depth);
        return;
    }
    /* must be integer-typed (the only other case expr_is_float admits) */
    emit_line(c, depth, "(f64.convert_i64_s\n");
    emit_int_expr(c, e, depth + 1);
    emit_line(c, depth, ")\n");
}

/* Emit `e` (which must satisfy expr_is_float) as a raw f64 on the wasm stack. */
void emit_float_expr(CG *c, const Expr *e, int depth) {
    if (!c->ok) return;
    switch (e->kind) {
    case EXPR_FLOAT:
        emit_linef(c, depth, "(f64.const %.17g)\n", e->as.f_val);
        return;
    case EXPR_INDEX: /* a float field of a layout table (note 26), or a speculated element */
        if (spec_read(c, e)) emit_spec_read(c, e, depth);
        else emit_layout_read_typed(c, e, depth);
        return;
    case EXPR_VAR:
        emit_linef(c, depth, "(local.get %s%d)\n", float_slot_local(c, e->as.var.idx), e->as.var.idx);
        return;
    case EXPR_UNOP: /* UN_NEG */
        ex_op(c, e, OPC_NATIVE);
        if (c->check)
            emit_linef(c, depth, "(call %s\n",
                       pc_helper(c, "$pc_flt_neg", "f64", NULL, "f64", "(f64.neg (local.get $a))", "$lua_neg"));
        else emit_line(c, depth, "(f64.neg\n");
        emit_num_as_f64(c, e->as.unop.operand, depth + 1);
        if (c->check) emit_pc_msg(c, e, depth + 1);
        emit_line(c, depth, ")\n");
        return;
    case EXPR_BINOP: {
        ex_op(c, e, OPC_NATIVE);
        const char *op = "f64.add";
        switch (e->as.binop.op) {
        case BIN_ADD: op = "f64.add"; break;
        case BIN_SUB: op = "f64.sub"; break;
        case BIN_MUL: op = "f64.mul"; break;
        case BIN_DIV: op = "f64.div"; break;
        default: break;
        }
        if (c->check) {
            char name[48], native[96];
            snprintf(name, sizeof name, "$pc_flt_%s", binop_helper(e->as.binop.op) + 5);
            snprintf(native, sizeof native, "(%s (local.get $a) (local.get $b))", op);
            emit_linef(c, depth, "(call %s\n",
                       pc_helper(c, name, "f64", "f64", "f64", native, binop_helper(e->as.binop.op)));
        } else {
            emit_linef(c, depth, "(%s\n", op);
        }
        emit_num_as_f64(c, e->as.binop.lhs, depth + 1);
        emit_num_as_f64(c, e->as.binop.rhs, depth + 1);
        if (c->check) emit_pc_msg(c, e, depth + 1);
        emit_line(c, depth, ")\n");
        return;
    }
    case EXPR_CALL:
    case EXPR_METHOD_CALL:
        /* Guarded by expr_is_float: a typed math call, or a direct call to a
         * float-returning function. */
        if (math_call_type(c, e) == NT_FLOAT) emit_typed_math_call(c, e, depth);
        else emit_typed_direct_call1(c, e, direct_call_target(c, e), depth);
        return;
    default:
        cg_error(c, "emit_float_expr on non-float expression");
    }
}

/* ----- main expression dispatch ----- */
void emit_expr(CG *c, const Expr *e, int depth) {
    if (!c->ok) return;
    /* Integer-specialized value used in a Lua-value (anyref) context: emit the
     * unboxed i64 and box it. EXPR_INT keeps its existing path. */
    if (c->opt_int && e->kind != EXPR_INT && expr_is_int(c, e)) {
        emit_line(c, depth, "(call $make_int\n");
        emit_int_expr(c, e, depth + 1);
        emit_line(c, depth, ")\n");
        return;
    }
    if (c->opt_int && e->kind != EXPR_FLOAT && expr_is_float(c, e)) {
        emit_line(c, depth, "(call $make_float\n");
        emit_float_expr(c, e, depth + 1);
        emit_line(c, depth, ")\n");
        return;
    }
    switch (e->kind) {
    case EXPR_NIL:
        emit_line(c, depth, "(ref.null any)\n");
        break;
    case EXPR_TRUE:
        emit_line(c, depth, "(global.get $g_true)\n");
        break;
    case EXPR_FALSE:
        emit_line(c, depth, "(global.get $g_false)\n");
        break;
    case EXPR_INT: emit_int_literal(c, e->as.i_val, depth); break;
    case EXPR_FLOAT: emit_float_literal(c, e->as.f_val, depth); break;
    case EXPR_STRING: emit_string_literal(c, e->as.s.bytes, e->as.s.len, depth); break;
    case EXPR_VAR: {
        int fb = frozen_builtin_of(c, e);
        if (fb >= 0 && c->check) { /* the closure, checked against the lookup */
            pc_frozen_open(c, fb, depth);
            emit_var_read(c, e->as.var.kind, e->as.var.idx, depth + 1);
            pc_frozen_close(c, e, depth);
            break;
        }
        if (fb >= 0) { /* a builtin nothing reassigns: its closure */
            emit_linef(c, depth, "(global.get $g_%s)\n", builtin_func_name(fb) + 1);
            break;
        }
        if (e->as.var.kind == VAR_GLOBAL || e->as.var.kind == VAR_BUILTIN) ex_global(c, e);
        emit_var_read(c, e->as.var.kind, e->as.var.idx, depth);
        break;
    }
    case EXPR_CALL: emit_call(c, e, depth); break;
    case EXPR_BINOP: emit_binop(c, e, depth); break;
    case EXPR_UNOP: emit_unop(c, e, depth); break;
    case EXPR_FUNCTION: emit_function_expr(c, e->as.func_expr.func, depth); break;
    case EXPR_INDEX: emit_index_expr(c, e, depth); break;
    case EXPR_TABLE: emit_table_ctor(c, e, depth); break;
    case EXPR_METHOD_CALL: emit_call(c, e, depth); break;
    case EXPR_VARARG:
        if (e->as.vararg.pack) {
            emit_line(c, depth, "(call $vararg_table (local.get $varargs))\n");
        } else if (e->as.vararg.tab) {
            emit_line(c, depth, "(call $vararg_first\n");
            emit_expr(c, e->as.vararg.tab, depth + 1);
            emit_linef(c, depth + 1, "(i32.const %d))\n", e->line);
        } else {
            emit_line(c, depth, "(call $args_first (local.get $varargs))\n");
        }
        break;
    }
}

/* Emit `(call $args_at (ref.as_non_null (local.get $tmp_args)) (i32.const idx))`
 * as a standalone indented line — the i-th value of the call/vararg result
 * currently parked in $tmp_args. */
void emit_args_at(CG *c, int idx, int depth) {
    emit_linef(c, depth, "(call $args_at (ref.as_non_null (local.get $tmp_args)) (i32.const %d))\n",
               idx);
}
