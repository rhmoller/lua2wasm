/* --explain: a report of the operations, calls and global reads that the
 * specializer could not make fast, grouped by the line whose change would fix
 * them and ranked by how many run in loops (see codegen.h).
 *
 * The emitters call the ex_* hooks (internal.h) with what they actually
 * emitted, so the report describes the code as compiled, not a model of it.
 * A body is emitted once per wasm entry (generic, fast, typed direct), so a
 * site seen again in a more specialized entry replaces the first record: the
 * typed entry is the one direct calls run. For a site that took a slow path,
 * the hook works out why at once, while the body's analyses are live:
 * cause_of follows an operand back through locals (the first store that
 * dropped each from the int / float analyses, analysis.c's SlotWhy) to where
 * its type was lost — a table read, a call, a parameter, a store of a
 * non-number, or an integer store into a local that also holds floats. */
#include "internal.h"

ExplainOpts codegen_explain;

typedef enum {
    CAUSE_NONE = 0,
    /* why an operand isn't a proven number */
    CAUSE_MIXED,
    CAUSE_NIL_INIT,
    CAUSE_NON_NUMBER,
    CAUSE_MULTI,
    CAUSE_FOR_GEN,
    CAUSE_FLOAT_FOR,
    CAUSE_CAPTURED,
    CAUSE_UPVALUE,
    CAUSE_GLOBAL,
    CAUSE_PARAM_INDIRECT,
    CAUSE_PARAM_MIXED,
    CAUSE_RETURN,
    CAUSE_CALL_RESULT,
    CAUSE_TABLE_READ,
    CAUSE_FIELD_MIXED,
    CAUSE_LENGTH,
    CAUSE_VARARG,
    CAUSE_AND_OR,
    CAUSE_OPERATOR,
    /* why a call is indirect */
    CAUSE_CALLEE_GLOBAL,
    CAUSE_CALLEE_LIBRARY,
    CAUSE_CALLEE_FIELD,
    CAUSE_CALLEE_UPVALUE,
    CAUSE_CALLEE_ARITY,
    CAUSE_CALLEE_SPREAD,
    CAUSE_CALLEE_VARARG,
    CAUSE_CALLEE_ARGS,
    CAUSE_CALLEE_VALUE,
    CAUSE_UNKNOWN,
} CauseKind;

/* Per cause: its code in the report; whether the program can change
 * something about it (entries that can't come last); whether entries group
 * by name alone (a global's reads all over the file are one entry). */
static const struct {
    const char *code;
    int fixable;
    int by_name;
} CAUSES[] = {
    [CAUSE_NONE] = {"none", 0, 0},
    [CAUSE_MIXED] = {"mixed-number", 1, 0},
    [CAUSE_NIL_INIT] = {"nil-start", 1, 0},
    [CAUSE_NON_NUMBER] = {"non-number", 1, 0},
    [CAUSE_MULTI] = {"multiple-values", 1, 0},
    [CAUSE_FOR_GEN] = {"generic-for", 1, 0},
    [CAUSE_FLOAT_FOR] = {"float-for", 1, 0},
    [CAUSE_CAPTURED] = {"captured", 1, 0},
    [CAUSE_UPVALUE] = {"upvalue", 1, 0},
    [CAUSE_GLOBAL] = {"global", 1, 1},
    [CAUSE_PARAM_INDIRECT] = {"indirect-parameter", 1, 0},
    [CAUSE_PARAM_MIXED] = {"mixed-parameter", 1, 0},
    [CAUSE_RETURN] = {"mixed-return", 1, 0},
    [CAUSE_CALL_RESULT] = {"call-result", 0, 0},
    [CAUSE_TABLE_READ] = {"table-read", 0, 0},
    [CAUSE_FIELD_MIXED] = {"mixed-field", 1, 1},
    [CAUSE_LENGTH] = {"length", 0, 0},
    [CAUSE_VARARG] = {"vararg", 0, 0},
    [CAUSE_AND_OR] = {"and-or", 0, 0},
    [CAUSE_OPERATOR] = {"operator", 0, 0},
    [CAUSE_CALLEE_GLOBAL] = {"global-function", 1, 1},
    [CAUSE_CALLEE_LIBRARY] = {"library-call", 1, 1},
    [CAUSE_CALLEE_FIELD] = {"field-call", 0, 0},
    [CAUSE_CALLEE_UPVALUE] = {"upvalue-call", 0, 0},
    [CAUSE_CALLEE_ARITY] = {"argument-count", 1, 0},
    [CAUSE_CALLEE_SPREAD] = {"spread-arguments", 1, 0},
    [CAUSE_CALLEE_VARARG] = {"vararg-function", 0, 0},
    [CAUSE_CALLEE_ARGS] = {"argument-type", 1, 0},
    [CAUSE_CALLEE_VALUE] = {"unknown-callee", 0, 0},
    [CAUSE_UNKNOWN] = {"unknown", 0, 0},
};

typedef struct {
    CauseKind kind;
    int line;      /* the line to change (the entry's location) */
    int line2;     /* a second line: CAUSE_MIXED's float store */
    int n;         /* CAUSE_CALLEE_ARITY: the parameter count */
    char name[64]; /* the variable, field or callee it is about */
    char fn[64];   /* the function it is about (parameters, returns) */
    char via[64];  /* the local the value reaches the operation through */
} Cause;

typedef struct {
    const void *node; /* the Expr; the dedup key */
    unsigned char kind, cls, rank, in_loop;
    int line;
    int cid; /* the site's counter (count.c), or -1 */
    int n_cause;
    Cause cause[2];
} Site;

#define MAX_USES 6
typedef struct {
    Cause k;
    int checked, generic, calls, globals; /* sites by kind */
    int loops, other;                     /* in loops; with another cause too */
    uint64_t runs;                        /* --counts: how often its sites ran */
    int uses[MAX_USES], n_uses, more_uses;
} Entry;

struct Explain {
    Site *sites;
    int n, cap;
    int *index; /* open addressing: node -> site index + 1 */
    int index_cap;
    char (*fn_names)[64]; /* by func_idx */
    int n_fn;
    const void **in_loop; /* open addressing: the expressions a loop body evaluates */
    int in_loop_cap, in_loop_n;
    int ts_state, ts_removed, ts_total; /* tree-shaking (ex_tree_shake) */
    TreeShakeEscape ts_esc;
};

/* ----- small text helpers ----- */

static void copy_name(char *dst, size_t cap, const char *s, size_t len) {
    if (len >= cap) len = cap - 1;
    memcpy(dst, s, len);
    dst[len] = '\0';
}

/* A short spelling of a variable, field or callee for the report. */
static void expr_text(const CG *c, const Expr *e, char *out, size_t cap) {
    out[0] = '\0';
    switch (e->kind) {
    case EXPR_VAR:
        if (e->as.var.name) copy_name(out, cap, e->as.var.name, e->as.var.name_len);
        else if (e->as.var.kind == VAR_BUILTIN) snprintf(out, cap, "%s", builtin_name(e->as.var.idx));
        else if (e->as.var.kind == VAR_GLOBAL)
            copy_name(out, cap, c->pr->globals.items[e->as.var.idx].name, c->pr->globals.items[e->as.var.idx].name_len);
        return;
    case EXPR_INDEX: {
        char base[64];
        expr_text(c, e->as.index.table, base, sizeof base);
        const Expr *k = e->as.index.key;
        if (k->kind == EXPR_STRING)
            snprintf(out, cap, "%s.%.*s", base[0] ? base : "(...)", (int)(k->as.s.len < 40 ? k->as.s.len : 40),
                     k->as.s.bytes);
        else snprintf(out, cap, "%s[...]", base[0] ? base : "(...)");
        return;
    }
    case EXPR_METHOD_CALL: {
        char base[64];
        expr_text(c, e->as.method_call.recv, base, sizeof base);
        snprintf(out, cap, "%s:%.*s", base[0] ? base : "(...)",
                 (int)(e->as.method_call.method_len < 40 ? e->as.method_call.method_len : 40), e->as.method_call.method);
        return;
    }
    case EXPR_CALL: expr_text(c, e->as.call.callee, out, cap); return;
    default: return;
    }
}

const char *binop_text(BinOp op) {
    static const char *const T[] = {
        [BIN_ADD] = "+",
        [BIN_SUB] = "-",
        [BIN_MUL] = "*",
        [BIN_DIV] = "/",
        [BIN_FDIV] = "//",
        [BIN_MOD] = "%",
        [BIN_POW] = "^",
        [BIN_BAND] = "&",
        [BIN_BOR] = "|",
        [BIN_BXOR] = "~",
        [BIN_SHL] = "<<",
        [BIN_SHR] = ">>",
        [BIN_CONCAT] = "..",
        [BIN_EQ] = "==",
        [BIN_NEQ] = "~=",
        [BIN_LT] = "<",
        [BIN_LE] = "<=",
        [BIN_GT] = ">",
        [BIN_GE] = ">=",
        [BIN_AND] = "and",
        [BIN_OR] = "or",
    };
    return T[op];
}

static const SlotDecl *slot_decl(const CG *c, int slot) {
    if (slot < 0 || slot >= c->cur_n_locals) return NULL;
    if (c->cur_func_idx < 0) return c->pr->main_decls ? &c->pr->main_decls[slot] : NULL;
    const LuaFunc *fn = c->pr->funcs.items[c->cur_func_idx];
    return fn->decls ? &fn->decls[slot] : NULL;
}

static void slot_name(const CG *c, int slot, const Expr *use, char *out, size_t cap) {
    const SlotDecl *d = slot_decl(c, slot);
    if (d && d->name) copy_name(out, cap, d->name, d->len);
    else if (use) expr_text(c, use, out, cap);
    else snprintf(out, cap, "?");
}

static const char *fn_name(const CG *c, int func_idx) {
    if (func_idx < 0 || func_idx >= c->ex->n_fn) return "the main chunk";
    return c->ex->fn_names[func_idx];
}

/* ----- function names: from the statements that bind them ----- */

typedef struct {
    CG *c;
    const SlotDecl *decls;
} NameWalk;

static void name_fn(CG *c, const Expr *v, const char *name) {
    if (!v || v->kind != EXPR_FUNCTION) return;
    int i = v->as.func_expr.func->func_idx;
    if (i >= 0 && i < c->ex->n_fn && name[0]) snprintf(c->ex->fn_names[i], 64, "%s", name);
}

static void name_visit(const Stmt *s, void *ctx) {
    NameWalk *nw = ctx;
    CG *c = nw->c;
    char nm[64];
    switch (s->kind) {
    case STMT_LOCAL_FUNC: {
        int i = s->as.local_func.func->func_idx;
        if (i >= 0 && i < c->ex->n_fn) copy_name(c->ex->fn_names[i], 64, s->as.local_func.name, s->as.local_func.name_len);
        break;
    }
    case STMT_LOCAL:
        for (int j = 0; j < s->as.local.n_values && j < s->as.local.n_names; j++) {
            const SlotDecl *d = nw->decls ? &nw->decls[s->as.local.local_idxs[j]] : NULL;
            if (d && d->name) {
                copy_name(nm, sizeof nm, d->name, d->len);
                name_fn(c, s->as.local.values[j], nm);
            }
        }
        break;
    case STMT_ASSIGN:
        for (int j = 0; j < s->as.assign.n_values && j < s->as.assign.n_targets; j++) {
            const AssignTarget *t = &s->as.assign.targets[j];
            nm[0] = '\0';
            if (t->kind == TGT_VAR) {
                if (t->as.var.kind == VAR_LOCAL && nw->decls && nw->decls[t->as.var.idx].name)
                    copy_name(nm, sizeof nm, nw->decls[t->as.var.idx].name, nw->decls[t->as.var.idx].len);
                else if (t->as.var.kind == VAR_GLOBAL)
                    copy_name(nm, sizeof nm, c->pr->globals.items[t->as.var.idx].name,
                              c->pr->globals.items[t->as.var.idx].name_len);
                else if (t->as.var.kind == VAR_BUILTIN) snprintf(nm, sizeof nm, "%s", builtin_name(t->as.var.idx));
            } else if (t->as.index.key->kind == EXPR_STRING) {
                char base[48];
                expr_text(c, t->as.index.table, base, sizeof base);
                const Expr *k = t->as.index.key;
                snprintf(nm, sizeof nm, "%s.%.*s", base[0] ? base : "(...)",
                         (int)(k->as.s.len < 40 ? k->as.s.len : 40), k->as.s.bytes);
            }
            name_fn(c, s->as.assign.values[j], nm);
        }
        break;
    default: break;
    }
}

/* ----- why an operand isn't a proven number ----- */

typedef struct {
    int seen[16]; /* local slots already followed (a store can read its own target) */
    int n_seen;
    int budget;   /* steps left */
    char via[64]; /* the first local followed */
} Trace;

static void cause_set(Cause *k, CauseKind kind, int line, const char *name) {
    memset(k, 0, sizeof *k);
    k->kind = kind;
    k->line = line;
    if (name) snprintf(k->name, sizeof k->name, "%s", name);
}

/* The numeric shape of `e` with reads of `self` as a wildcard: NT_INT /
 * NT_FLOAT when it is that kind of number whatever `self` holds, NT_UNSET
 * when it is only `self`, else NT_ANY. Tells an integer store into a float
 * accumulator (`local s = 0 ... s = s + x * 0.5`) from an opaque one. */
static NumTy shape(CG *c, const Expr *e, int self) {
    if (expr_is_int(c, e)) return NT_INT;
    if (expr_is_float(c, e)) return NT_FLOAT;
    switch (e->kind) {
    case EXPR_VAR: return e->as.var.kind == VAR_LOCAL && e->as.var.idx == self ? NT_UNSET : NT_ANY;
    case EXPR_UNOP: return e->as.unop.op == UN_NEG ? shape(c, e->as.unop.operand, self) : NT_ANY;
    case EXPR_BINOP: {
        NumTy a = shape(c, e->as.binop.lhs, self), b = shape(c, e->as.binop.rhs, self);
        if (a == NT_ANY || b == NT_ANY) return NT_ANY;
        switch (e->as.binop.op) {
        case BIN_DIV:
        case BIN_POW: return NT_FLOAT;
        case BIN_ADD:
        case BIN_SUB:
        case BIN_MUL:
        case BIN_MOD:
        case BIN_FDIV:
            if (a == NT_FLOAT || b == NT_FLOAT) return NT_FLOAT;
            return a == NT_INT || b == NT_INT ? NT_INT : NT_UNSET;
        default: return NT_ANY;
        }
    }
    default: return NT_ANY;
    }
}

static int cause_of(CG *c, const Expr *e, Cause *k, Trace *t);

/* What a slot analysis's drop reason (other than a plain value store) says. */
static int why_cause(const SlotWhy *w, const char *name, Cause *k) {
    switch (w->kind) {
    case WHY_NO_VALUE: cause_set(k, CAUSE_NIL_INIT, w->line, name); return 1;
    case WHY_MULTI: cause_set(k, CAUSE_MULTI, w->line, name); return 1;
    case WHY_FOR_GEN: cause_set(k, CAUSE_FOR_GEN, w->line, name); return 1;
    case WHY_FOR_NUM: cause_set(k, CAUSE_FLOAT_FOR, w->line, name); return 1;
    case WHY_CLOSE:
    case WHY_LOCAL_FUNC: cause_set(k, CAUSE_NON_NUMBER, w->line, name); return 1;
    default: return 0;
    }
}

/* The cause of a value stored into a slot: what `v` itself is, with a
 * non-number reported at the store. */
static int store_cause(CG *c, const SlotWhy *w, const char *name, Cause *k, Trace *t) {
    int r = cause_of(c, w->value, k, t);
    if (r == 1 && k->kind == CAUSE_NON_NUMBER) {
        k->line = w->line;
        snprintf(k->name, sizeof k->name, "%s", name);
    }
    return r;
}

typedef struct {
    CG *c;
    int slot;
    NumTy want;
    int line;
} MixedFind;

static void find_mixed_visit(const Stmt *s, void *ctx) {
    MixedFind *m = ctx;
    if (m->line) return;
    if (s->kind == STMT_LOCAL) {
        int n = s->as.local.n_names, nv = s->as.local.n_values;
        for (int i = 0; i < n && i < nv; i++)
            if (s->as.local.local_idxs[i] == m->slot && shape(m->c, s->as.local.values[i], m->slot) == m->want)
                m->line = s->as.local.values[i]->line ? s->as.local.values[i]->line : s->line;
    } else if (s->kind == STMT_ASSIGN) {
        int n = s->as.assign.n_targets, nv = s->as.assign.n_values;
        for (int i = 0; i < n && i < nv; i++) {
            const AssignTarget *at = &s->as.assign.targets[i];
            if (at->kind == TGT_VAR && at->as.var.kind == VAR_LOCAL && at->as.var.idx == m->slot &&
                shape(m->c, s->as.assign.values[i], m->slot) == m->want)
                m->line = s->as.assign.values[i]->line ? s->as.assign.values[i]->line : s->line;
        }
    }
}

static int slot_cause(CG *c, int slot, const Expr *use, Cause *k, Trace *t) {
    for (int i = 0; i < t->n_seen; i++)
        if (t->seen[i] == slot) return -1;
    if (t->n_seen < (int)(sizeof t->seen / sizeof t->seen[0])) t->seen[t->n_seen++] = slot;
    char name[64];
    slot_name(c, slot, use, name, sizeof name);
    if (!t->via[0]) snprintf(t->via, sizeof t->via, "%s", name);
    const SlotDecl *d = slot_decl(c, slot);
    int decl_line = d ? d->line : use ? use->line
                                      : 0;
    if (slot_rep(c->cur_body, slot) == REP_BOX) {
        cause_set(k, CAUSE_CAPTURED, decl_line, name);
        return 1;
    }
    if (slot < c->cur_n_params) {
        int typed_entry = c->entry == ENTRY_DIRECT || c->entry == ENTRY_DIRECT1;
        cause_set(k, typed_entry ? CAUSE_PARAM_MIXED : CAUSE_PARAM_INDIRECT, decl_line, name);
        snprintf(k->fn, sizeof k->fn, "%s", fn_name(c, c->cur_func_idx));
        return 1;
    }
    const SlotWhy *wi = c->cur_why_int ? &c->cur_why_int[slot] : NULL;
    const SlotWhy *wf = c->cur_why_float ? &c->cur_why_float[slot] : NULL;
    if (!wi || wi->kind == WHY_NONE) {
        cause_set(k, CAUSE_UNKNOWN, use ? use->line : decl_line, name);
        return 1;
    }
    if (wi->kind != WHY_VALUE) return why_cause(wi, name, k);
    /* Both kinds of number stored: the int analysis dropped it at a float
     * store, the float one at an int store. */
    if (wf && wf->kind == WHY_VALUE && shape(c, wi->value, slot) == NT_FLOAT &&
        shape(c, wf->value, slot) == NT_INT) {
        cause_set(k, CAUSE_MIXED, wf->line, name);
        k->line2 = wi->line;
        return 1;
    }
    int r = store_cause(c, wi, name, k, t);
    if (r == 1) return 1;
    /* The int analysis's store only read the slot itself; the float one's may say more. */
    if (wf && wf->kind == WHY_VALUE && wf->value != wi->value) {
        int r2 = store_cause(c, wf, name, k, t);
        if (r2 == 1) return 1;
    } else if (wf && why_cause(wf, name, k)) {
        return 1;
    }
    if (r == -1) return -1;
    if (r == 0 && c->fview) {
        NumTy s1 = shape(c, wi->value, slot);
        if (s1 == NT_FLOAT || s1 == NT_INT) {
            const Block *body = c->cur_func_idx < 0 ? &c->pr->main_body : &c->pr->funcs.items[c->cur_func_idx]->body;
            MixedFind mf = {.c = c, .slot = slot, .want = s1 == NT_FLOAT ? NT_INT : NT_FLOAT};
            walk_stmts(body, find_mixed_visit, &mf);
            if (mf.line) {
                cause_set(k, CAUSE_MIXED, s1 == NT_FLOAT ? mf.line : wi->line, name);
                k->line2 = s1 == NT_FLOAT ? wi->line : mf.line;
                return 1;
            }
        }
    }
    cause_set(k, CAUSE_UNKNOWN, wi->line, name);
    return 1;
}

/* Why `e` isn't a proven int or float: 1 with the cause in *k, 0 when it is
 * one, -1 when the only thing found is a cycle back to a local being followed. */
static int cause_of(CG *c, const Expr *e, Cause *k, Trace *t) {
    if (expr_is_int(c, e) || expr_is_float(c, e)) return 0;
    char name[64];
    if (--t->budget < 0) {
        cause_set(k, CAUSE_UNKNOWN, e->line, NULL);
        return 1;
    }
    switch (e->kind) {
    case EXPR_INT:
    case EXPR_FLOAT: return 0;
    case EXPR_VAR:
        expr_text(c, e, name, sizeof name);
        switch (e->as.var.kind) {
        case VAR_LOCAL: return slot_cause(c, e->as.var.idx, e, k, t);
        case VAR_UPVAL: cause_set(k, CAUSE_UPVALUE, e->line, name); return 1;
        default: cause_set(k, CAUSE_GLOBAL, e->line, name); return 1;
        }
    case EXPR_INDEX: {
        int il, fl;
        if (layout_read_mixed(c, e, &il, &fl)) {
            /* a field of a layout table (note 26) given both kinds of number */
            const Expr *key = e->as.index.key;
            cause_set(k, CAUSE_FIELD_MIXED, il, "");
            copy_name(k->name, sizeof k->name, key->as.s.bytes, key->as.s.len);
            k->line2 = fl;
            return 1;
        }
        expr_text(c, e, name, sizeof name);
        cause_set(k, CAUSE_TABLE_READ, e->line, name);
        return 1;
    }
    case EXPR_CALL:
    case EXPR_METHOD_CALL: {
        const LuaFunc *K = direct_call_target(c, e);
        if (K && direct_args_typed_ok(c, e, K)) {
            cause_set(k, CAUSE_RETURN, K->line, NULL);
            snprintf(k->fn, sizeof k->fn, "%s", fn_name(c, K->func_idx));
            return 1;
        }
        expr_text(c, e, name, sizeof name);
        cause_set(k, CAUSE_CALL_RESULT, e->line, name);
        return 1;
    }
    case EXPR_VARARG: cause_set(k, CAUSE_VARARG, e->line, "..."); return 1;
    case EXPR_BINOP: {
        BinOp op = e->as.binop.op;
        if (op == BIN_AND || op == BIN_OR) {
            cause_set(k, CAUSE_AND_OR, e->line, binop_text(op));
            return 1;
        }
        if (op == BIN_CONCAT || is_cmp_op(op)) {
            cause_set(k, CAUSE_NON_NUMBER, e->line, NULL);
            return 1;
        }
        int r1 = cause_of(c, e->as.binop.lhs, k, t);
        if (r1 == 1) return 1;
        int r2 = cause_of(c, e->as.binop.rhs, k, t);
        if (r2 == 1) return 1;
        if (r1 == -1 || r2 == -1) return -1;
        cause_set(k, CAUSE_OPERATOR, e->line, binop_text(op));
        return 1;
    }
    case EXPR_UNOP:
        switch (e->as.unop.op) {
        case UN_LEN: cause_set(k, CAUSE_LENGTH, e->line, "#"); return 1;
        case UN_NOT: cause_set(k, CAUSE_NON_NUMBER, e->line, NULL); return 1;
        default: {
            int r = cause_of(c, e->as.unop.operand, k, t);
            if (r != 0) return r;
            cause_set(k, CAUSE_OPERATOR, e->line, e->as.unop.op == UN_NEG ? "-" : "~");
            return 1;
        }
        }
    default: cause_set(k, CAUSE_NON_NUMBER, e->line, NULL); return 1;
    }
}

/* One operand's cause, with the local it came through. */
static int operand_cause(CG *c, const Expr *e, Cause *k) {
    Trace t = {.budget = 32};
    int r = cause_of(c, e, k, &t);
    if (r == -1) {
        cause_set(k, CAUSE_UNKNOWN, e->line, t.via);
        r = 1;
    }
    if (r == 1 && t.via[0] && strcmp(t.via, k->name) != 0) snprintf(k->via, sizeof k->via, "%s", t.via);
    return r;
}

/* ----- why a call is indirect ----- */

static int global_named(const CG *c, const Expr *e, const char *const *names, size_t n) {
    if (e->kind != EXPR_VAR || e->as.var.kind != VAR_GLOBAL) return 0;
    const GlobalDecl *g = &c->pr->globals.items[e->as.var.idx];
    for (size_t i = 0; i < n; i++)
        if (g->name_len == strlen(names[i]) && memcmp(g->name, names[i], g->name_len) == 0) return 1;
    return 0;
}

/* A library table (`math.floor`'s `math`). */
static int is_library(const CG *c, const Expr *e) {
    static const char *const LIBS[] = {"math", "string", "table", "io", "os", "utf8", "debug", "coroutine"};
    return global_named(c, e, LIBS, sizeof LIBS / sizeof LIBS[0]);
}

/* A global of the program's own: neither a builtin nor one the runtime
 * predeclares (parse()'s list). */
static int user_global(const CG *c, const Expr *e) {
    static const char *const PRE[] = {"math", "string", "io", "table", "utf8", "debug",
                                      "package", "os", "coroutine", "_VERSION", "_G"};
    return e->kind == EXPR_VAR && e->as.var.kind == VAR_GLOBAL && !global_named(c, e, PRE, sizeof PRE / sizeof PRE[0]);
}

static void call_cause(CG *c, const Expr *e, Cause *k) {
    char name[64];
    expr_text(c, e, name, sizeof name);
    if (e->kind == EXPR_METHOD_CALL) {
        cause_set(k, CAUSE_CALLEE_FIELD, e->line, name);
        return;
    }
    const Expr *callee = e->as.call.callee;
    if (callee->kind == EXPR_INDEX) {
        cause_set(k, is_library(c, callee->as.index.table) ? CAUSE_CALLEE_LIBRARY : CAUSE_CALLEE_FIELD, e->line, name);
        return;
    }
    if (callee->kind != EXPR_VAR) {
        cause_set(k, CAUSE_CALLEE_VALUE, e->line, name);
        return;
    }
    const LuaFunc *K = NULL;
    int idx = callee->as.var.idx;
    switch (callee->as.var.kind) {
    case VAR_BUILTIN: cause_set(k, CAUSE_CALLEE_LIBRARY, e->line, name); return;
    case VAR_GLOBAL: cause_set(k, CAUSE_CALLEE_GLOBAL, e->line, name); return;
    case VAR_LOCAL:
        if (c->cur_func_slot && idx >= 0 && idx < c->cur_n_locals) K = c->cur_func_slot[idx];
        break;
    case VAR_UPVAL:
        if (c->cur_upval_func && idx >= 0) K = c->cur_upval_func[idx];
        if (K && K->func_idx != c->cur_func_idx) {
            cause_set(k, CAUSE_CALLEE_UPVALUE, e->line, name);
            return;
        }
        break;
    }
    if (!K) {
        cause_set(k, CAUSE_CALLEE_VALUE, e->line, name);
        return;
    }
    if (K->is_vararg) {
        cause_set(k, CAUSE_CALLEE_VARARG, e->line, name);
        return;
    }
    if ((int)e->as.call.nargs != K->n_params) {
        cause_set(k, CAUSE_CALLEE_ARITY, e->line, name);
        k->n = K->n_params;
        return;
    }
    if (e->as.call.nargs > 0 && is_multival_tail(e->as.call.args[e->as.call.nargs - 1])) {
        cause_set(k, CAUSE_CALLEE_SPREAD, e->line, name);
        return;
    }
    cause_set(k, CAUSE_CALLEE_ARGS, e->line, name);
}

/* ----- recording ----- */

static size_t ptr_hash(const void *p) {
    uintptr_t x = (uintptr_t)p;
    x ^= x >> 17;
    x *= 0xed5ad4bbu;
    x ^= x >> 11;
    return (size_t)x;
}

static void index_put(Explain *ex, const void *node, int site) {
    size_t m = (size_t)ex->index_cap - 1;
    for (size_t h = ptr_hash(node) & m;; h = (h + 1) & m)
        if (!ex->index[h]) {
            ex->index[h] = site + 1;
            return;
        }
}

/* The site record for `node`, or NULL when an entry at least as specialized
 * as the current one already recorded it. */
static Site *site_for(CG *c, const void *node) {
    if (c->cur_func_idx >= 0 && c->inlined_fn && c->inlined_fn[c->cur_func_idx] &&
        !layout_fn_reachable(c, c->cur_func_idx))
        return NULL;
    Explain *ex = c->ex;
    int rank = (int)c->entry;
    if (ex->index_cap) {
        size_t m = (size_t)ex->index_cap - 1;
        for (size_t h = ptr_hash(node) & m; ex->index[h]; h = (h + 1) & m) {
            Site *s = &ex->sites[ex->index[h] - 1];
            if (s->node != node) continue;
            if (s->rank >= rank) return NULL;
            memset(s, 0, sizeof *s);
            s->node = node;
            s->rank = (unsigned char)rank;
            return s;
        }
    }
    if (ex->n == ex->cap) {
        ex->cap = ex->cap ? ex->cap * 2 : 256;
        ex->sites = xrealloc(ex->sites, sizeof(Site) * (size_t)ex->cap);
    }
    if ((ex->n + 1) * 2 > ex->index_cap) {
        free(ex->index);
        ex->index_cap = ex->index_cap ? ex->index_cap * 2 : 512;
        ex->index = xcalloc((size_t)ex->index_cap, sizeof(int));
        for (int i = 0; i < ex->n; i++) index_put(ex, ex->sites[i].node, i);
    }
    Site *s = &ex->sites[ex->n];
    memset(s, 0, sizeof *s);
    s->node = node;
    s->rank = (unsigned char)rank;
    index_put(ex, node, ex->n++);
    return s;
}

/* ----- what runs in loops: every expression a loop's body (or a while /
 * repeat condition) evaluates, lexically within its function; not a for
 * loop's bounds or iterator expressions, which run once. ----- */

static void in_loop_put(Explain *ex, const void *node) {
    if ((ex->in_loop_n + 1) * 2 > ex->in_loop_cap) {
        const void **old = ex->in_loop;
        int old_cap = ex->in_loop_cap;
        ex->in_loop_cap = old_cap ? old_cap * 2 : 1024;
        ex->in_loop = xcalloc((size_t)ex->in_loop_cap, sizeof(void *));
        ex->in_loop_n = 0;
        for (int i = 0; i < old_cap; i++)
            if (old[i]) in_loop_put(ex, old[i]);
        free(old);
    }
    size_t m = (size_t)ex->in_loop_cap - 1;
    for (size_t h = ptr_hash(node) & m;; h = (h + 1) & m) {
        if (ex->in_loop[h] == node) return;
        if (!ex->in_loop[h]) {
            ex->in_loop[h] = node;
            ex->in_loop_n++;
            return;
        }
    }
}

static int in_loop(const Explain *ex, const void *node) {
    if (!ex->in_loop_cap) return 0;
    size_t m = (size_t)ex->in_loop_cap - 1;
    for (size_t h = ptr_hash(node) & m; ex->in_loop[h]; h = (h + 1) & m)
        if (ex->in_loop[h] == node) return 1;
    return 0;
}

static void mark_expr(const Expr *e, void *ctx) {
    in_loop_put(ctx, e);
    for_each_subexpr(e, mark_expr, ctx);
}
static void mark_stmt(const Stmt *s, void *ctx) { for_each_own_expr(s, mark_expr, ctx); }
static void mark_loops(const Stmt *s, void *ctx) {
    switch (s->kind) {
    case STMT_WHILE:
        mark_expr(s->as.while_stmt.cond, ctx);
        walk_stmts(&s->as.while_stmt.body, mark_stmt, ctx);
        break;
    case STMT_REPEAT:
        mark_expr(s->as.repeat.cond, ctx);
        walk_stmts(&s->as.repeat.body, mark_stmt, ctx);
        break;
    case STMT_FOR_NUM: walk_stmts(&s->as.for_num.body, mark_stmt, ctx); break;
    case STMT_FOR_GEN: walk_stmts(&s->as.for_gen.body, mark_stmt, ctx); break;
    default: break;
    }
}

static Site *site_begin(CG *c, const Expr *e, int kind, int cls) {
    Site *s = site_for(c, e);
    if (!s) return NULL;
    s->kind = (unsigned char)kind;
    s->cls = (unsigned char)cls;
    s->line = e->line;
    s->in_loop = (unsigned char)in_loop(c->ex, e);
    s->cid = count_lookup(c, e);
    return s;
}

static void site_add_cause(Site *s, const Cause *k) {
    for (int i = 0; i < s->n_cause; i++)
        if (s->cause[i].kind == k->kind && s->cause[i].line == k->line && strcmp(s->cause[i].name, k->name) == 0)
            return;
    if (s->n_cause < 2) s->cause[s->n_cause++] = *k;
}

void ex_record_op(CG *c, const Expr *e, int cls) {
    Site *s = site_begin(c, e, SITE_OP, cls);
    if (!s || cls == OPC_NATIVE || !c->opt_int) return; /* -O0 analyses nothing: totals only */
    Cause k;
    if (e->kind == EXPR_BINOP) {
        if (operand_cause(c, e->as.binop.lhs, &k) == 1) site_add_cause(s, &k);
        if (operand_cause(c, e->as.binop.rhs, &k) == 1) site_add_cause(s, &k);
    } else if (e->kind == EXPR_UNOP && operand_cause(c, e->as.unop.operand, &k) == 1) {
        site_add_cause(s, &k);
    }
    if (!s->n_cause) {
        cause_set(&k, CAUSE_OPERATOR, e->line,
                  e->kind == EXPR_BINOP ? binop_text(e->as.binop.op) : e->as.unop.op == UN_NEG ? "-"
                                                                                               : "~");
        site_add_cause(s, &k);
    }
}

void ex_record_call(CG *c, const Expr *e, int cls) {
    Site *s = site_begin(c, e, SITE_CALL, cls);
    if (!s || cls == CALL_DIRECT || !c->opt_int) return;
    /* A builtin nothing can replace is called through its closure without a lookup. */
    if (e->kind == EXPR_CALL && frozen_builtin_of(c, e->as.call.callee) >= 0) return;
    Cause k;
    call_cause(c, e, &k);
    site_add_cause(s, &k);
}

void ex_record_index(CG *c, const Expr *e, int cls) { site_begin(c, e, SITE_INDEX, cls); }

/* A global's read. A program global is an entry of its own (with the
 * operations it feeds); a builtin or library table read is counted, and the
 * entry for the call it makes carries the advice. */
void ex_record_global(CG *c, const Expr *e) {
    Site *s = site_begin(c, e, SITE_GLOBAL, 0);
    if (!s || !user_global(c, e) || !c->opt_int) return;
    char name[64];
    expr_text(c, e, name, sizeof name);
    Cause k;
    cause_set(&k, CAUSE_GLOBAL, e->line, name);
    site_add_cause(s, &k);
}

void ex_tree_shake(CG *c, int state, const TreeShakeEscape *esc, int removed, int total) {
    c->ex->ts_state = state;
    c->ex->ts_esc = *esc;
    c->ex->ts_removed = removed;
    c->ex->ts_total = total;
}

/* The tree-shaking line: what it removed, or what keeps it from removing. */
static void tree_shake_text(const Explain *ex, char *out, size_t cap) {
    const TreeShakeEscape *e = &ex->ts_esc;
    char more[48] = "";
    if (e->count > 1) snprintf(more, sizeof more, " (and %d more)", e->count - 1);
    switch (ex->ts_state) {
    case TS_ON:
        snprintf(out, cap, "on: the program names every builtin it can reach, so %d of %d are left out",
                 ex->ts_removed, ex->ts_total);
        break;
    case TS_OFF:
        snprintf(out, cap,
                 "off: `%s` at line %d%s can reach builtins by name, so all %d are kept; "
                 "--force-tree-shake would leave out %d",
                 e->name, e->line, more, ex->ts_total, ex->ts_removed);
        break;
    default:
        snprintf(out, cap,
                 "forced: %d of %d builtins left out although `%s` at line %d%s can reach them by name; "
                 "calling a removed one raises an error that names it",
                 ex->ts_removed, ex->ts_total, e->name, e->line, more);
        break;
    }
}

void ex_begin(CG *c) {
    if (!codegen_explain.mode || !codegen_explain.out) return;
    c->ex = xcalloc(1, sizeof(Explain));
    c->ex->n_fn = (int)c->pr->funcs.count;
    c->ex->fn_names = xcalloc((size_t)c->ex->n_fn + 1, 64);
    for (int i = 0; i < c->ex->n_fn; i++)
        snprintf(c->ex->fn_names[i], 64, "the function at line %d", c->pr->funcs.items[i]->line);
    NameWalk nw = {.c = c, .decls = c->pr->main_decls};
    walk_stmts(&c->pr->main_body, name_visit, &nw);
    walk_stmts(&c->pr->main_body, mark_loops, c->ex);
    for (int i = 0; i < c->ex->n_fn; i++) {
        nw.decls = c->pr->funcs.items[i]->decls;
        walk_stmts(&c->pr->funcs.items[i]->body, name_visit, &nw);
        walk_stmts(&c->pr->funcs.items[i]->body, mark_loops, c->ex);
    }
}

/* ----- the report ----- */

/* What the entry says (why) and what to do about it (fix). */
static void cause_text(const Cause *k, char *why, size_t wc, char *fix, size_t fc) {
    const char *n = k->name, *f = k->fn;
    fix[0] = '\0';
    switch (k->kind) {
    case CAUSE_MIXED:
        snprintf(why, wc, "`%s` holds both integers (line %d) and floats (line %d)", n, k->line, k->line2);
        snprintf(fix, fc, "store a float at line %d (`0.0`, not `0`), or keep the two kinds in separate variables",
                 k->line);
        break;
    case CAUSE_NIL_INIT:
        snprintf(why, wc, "`%s` is declared without a value, so it starts as nil", n);
        snprintf(fix, fc, "give it a number where it is declared");
        break;
    case CAUSE_NON_NUMBER:
        if (n[0]) snprintf(why, wc, "`%s` is also given a value that isn't a number here", n);
        else snprintf(why, wc, "this value isn't a number");
        snprintf(fix, fc, "keep numbers and other values in separate variables");
        break;
    case CAUSE_MULTI:
        snprintf(why, wc, "`%s` is assigned as one of several values (a multiple assignment or a call's results)", n);
        snprintf(fix, fc, "assign it on its own: `local %s = f()` keeps the first result", n);
        break;
    case CAUSE_FOR_GEN:
        snprintf(why, wc, "`%s` is a variable of a generic `for`, which is never typed", n);
        snprintf(fix, fc, "over an array, `for i = 1, #t do local v = t[i] ... end` keeps the index an integer");
        break;
    case CAUSE_FLOAT_FOR:
        snprintf(why, wc, "`%s` controls a numeric `for` whose start or step isn't a proven integer", n);
        snprintf(fix, fc, "count with integers and compute the float from the counter");
        break;
    case CAUSE_CAPTURED:
        snprintf(why, wc, "`%s` is captured by a closure, so it lives in a heap cell", n);
        snprintf(fix, fc, "copy it into a local that no closure captures for the loop");
        break;
    case CAUSE_UPVALUE:
        snprintf(why, wc, "`%s` is a variable of an enclosing function, read through its cell", n);
        snprintf(fix, fc, "copy it into a local before the loop");
        break;
    case CAUSE_GLOBAL:
        snprintf(why, wc, "`%s` is a global variable, looked up by name in _G at each use", n);
        snprintf(fix, fc, "declare it `local`");
        break;
    case CAUSE_PARAM_INDIRECT:
        snprintf(why, wc, "`%s` is a parameter of %s, which is only called through its closure, so it isn't typed", n,
                 f);
        snprintf(fix, fc, "call %s directly, as a local function, with exactly its parameters", f);
        break;
    case CAUSE_PARAM_MIXED:
        snprintf(why, wc, "callers of %s pass `%s` values of different kinds, or non-numbers", f, n);
        snprintf(fix, fc, "pass the same kind of number from every call site");
        break;
    case CAUSE_RETURN:
        snprintf(why, wc, "the result of %s isn't typed: its `return`s don't all give one kind of number for the "
                          "arguments it gets",
                 f);
        snprintf(fix, fc, "pass it typed arguments, and return only integers or only floats from it");
        break;
    case CAUSE_CALL_RESULT:
        snprintf(why, wc, "the result of `%s(...)`, a call the compiler can't see into, is checked when used", n);
        snprintf(fix, fc, "nothing to change; a result that doesn't change can be computed before the loop");
        break;
    case CAUSE_FIELD_MIXED:
        snprintf(why, wc, "field `%s` holds both integers (line %d) and floats (line %d), so its type is checked when it is used",
                 n, k->line, k->line2);
        snprintf(fix, fc, "store a float at line %d (`0.0`, not `0`), so the field holds only floats", k->line);
        break;
    case CAUSE_TABLE_READ:
        snprintf(why, wc, "`%s` is read from a table, so its type is checked when it is used", n);
        snprintf(fix, fc, "nothing to change; a field that doesn't change can be read into a local before the loop");
        break;
    case CAUSE_LENGTH:
        snprintf(why, wc, "`#` can call a __len metamethod, so its result is checked");
        snprintf(fix, fc, "nothing to change");
        break;
    case CAUSE_VARARG:
        snprintf(why, wc, "a value from `...` is checked when it is used");
        snprintf(fix, fc, "nothing to change");
        break;
    case CAUSE_AND_OR:
        snprintf(why, wc, "`%s` gives one of its operands, so the result is checked", n);
        snprintf(fix, fc, "nothing to change");
        break;
    case CAUSE_OPERATOR:
        snprintf(why, wc, "`%s` has no inline path in lua2wasm for these operands", n);
        snprintf(fix, fc, "nothing to change in the program");
        break;
    case CAUSE_CALLEE_GLOBAL:
        snprintf(why, wc, "`%s` is a global function, looked up by name and called through its closure", n);
        snprintf(fix, fc, "declare it `local function %s`", n);
        break;
    case CAUSE_CALLEE_LIBRARY: {
        const char *dot = NULL;
        for (const char *q = n; *q; q++)
            if (*q == '.') dot = q;
        snprintf(why, wc,
                 "`%s` is a library function the program can change (it stores into the library, uses it as a "
                 "value, or reaches the stdlib by name), so it is looked up at each call",
                 n);
        snprintf(fix, fc, "copy it into a local before the loop to save the lookup: `local %s = %s`", dot ? dot + 1 : n,
                 n);
        break;
    }
    case CAUSE_CALLEE_FIELD:
        snprintf(why, wc, "`%s` is a function read from a table", n);
        snprintf(fix, fc, "nothing to change; a hot helper can be a local function called directly");
        break;
    case CAUSE_CALLEE_UPVALUE:
        snprintf(why, wc, "`%s` is a function of an enclosing scope, which is called through its closure", n);
        snprintf(fix, fc, "nothing to change");
        break;
    case CAUSE_CALLEE_ARITY:
        snprintf(why, wc, "`%s` takes %d parameter%s, and this call passes a different number", n, k->n,
                 k->n == 1 ? "" : "s");
        snprintf(fix, fc, "pass exactly %d argument%s (`nil` for a missing one)", k->n, k->n == 1 ? "" : "s");
        break;
    case CAUSE_CALLEE_SPREAD:
        snprintf(why, wc, "the last argument to `%s` is a call or `...`, whose results are all passed", n);
        snprintf(fix, fc, "wrap it in parentheses to pass one value: `f((g()))`");
        break;
    case CAUSE_CALLEE_VARARG:
        snprintf(why, wc, "`%s` takes `...`", n);
        snprintf(fix, fc, "nothing to change");
        break;
    case CAUSE_CALLEE_ARGS:
        snprintf(why, wc, "an argument isn't the kind of number `%s`'s parameter is compiled for", n);
        snprintf(fix, fc, "pass the same kind of number as its other call sites");
        break;
    case CAUSE_CALLEE_VALUE:
        snprintf(why, wc, "`%s` holds a function the compiler can't pin down (a parameter, or a reassigned local)",
                 n[0] ? n : "the callee");
        snprintf(fix, fc, "nothing to change");
        break;
    default:
        snprintf(why, wc, "no reason was recorded, which is a bug in lua2wasm's --explain");
        snprintf(fix, fc, "report it with this entry");
        break;
    }
}

static int same_entry(const Cause *a, const Cause *b) {
    if (a->kind != b->kind || strcmp(a->name, b->name) != 0) return 0;
    if (CAUSES[a->kind].by_name) return 1;
    return a->line == b->line && strcmp(a->fn, b->fn) == 0;
}

static void entry_use(Entry *en, int line) {
    for (int i = 0; i < en->n_uses; i++)
        if (en->uses[i] == line) return;
    if (en->n_uses < MAX_USES) en->uses[en->n_uses++] = line;
    else en->more_uses = 1;
}

static int entry_total(const Entry *e) { return e->checked + e->generic + e->calls + e->globals; }

/* Ranking: what runs in loops first, and within that what the program can
 * change; then the rest the same way. */
static int entry_group(const Entry *e) { return (e->loops ? 0 : 2) + (CAUSES[e->k.kind].fixable ? 0 : 1); }

/* With --counts, what ran most comes first. */
static int by_runs;

static int entry_cmp(const Entry *a, const Entry *b) {
    if (by_runs && a->runs != b->runs) return a->runs > b->runs ? -1 : 1;
    if (entry_group(a) != entry_group(b)) return entry_group(a) - entry_group(b);
    if (a->loops != b->loops) return b->loops - a->loops;
    if (entry_total(a) != entry_total(b)) return entry_total(b) - entry_total(a);
    if (a->k.line != b->k.line) return a->k.line - b->k.line;
    return (int)a->k.kind - (int)b->k.kind;
}

/* Stable merge sort of the entries (the freestanding build has no qsort). */
static void sort_entries(Entry *a, Entry *tmp, int n) {
    if (n < 2) return;
    int h = n / 2;
    sort_entries(a, tmp, h);
    sort_entries(a + h, tmp, n - h);
    int i = 0, j = h, k = 0;
    while (i < h && j < n) tmp[k++] = entry_cmp(&a[j], &a[i]) < 0 ? a[j++] : a[i++];
    while (i < h) tmp[k++] = a[i++];
    while (j < n) tmp[k++] = a[j++];
    memcpy(a, tmp, sizeof(Entry) * (size_t)n);
}

static void sort_ints(int *a, int n) {
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && a[j - 1] > a[j]; j--) {
            int t = a[j];
            a[j] = a[j - 1];
            a[j - 1] = t;
        }
}

static void json_str(WatBuilder *w, const char *s) {
    wat_append(w, "\"");
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') wat_appendf(w, "\\%c", ch);
        else if (ch < 0x20) wat_appendf(w, "\\u%04x", ch);
        else wat_appendf(w, "%c", ch);
    }
    wat_append(w, "\"");
}

static void plural(WatBuilder *w, int *first, int n, const char *what) {
    if (!n) return;
    wat_appendf(w, "%s%d %s%s", *first ? "" : ", ", n, what, n == 1 ? "" : "s");
    *first = 0;
}

static void ex_report(CG *c) {
    Explain *ex = c->ex;
    WatBuilder *w = codegen_explain.out;
    const char *path = codegen_explain.path ? codegen_explain.path : "input";
    int json = codegen_explain.mode == EXPLAIN_JSON;

    /* --counts: only from a --count build of the same program and flags. */
    const uint64_t *cn = codegen_explain.counts;
    if (cn && (codegen_explain.n_counts != count_n(c) || codegen_explain.counts_sig != count_sig(c))) {
        snprintf(c->err, sizeof c->err,
                 "--counts: the counts are from a different build (%d sites, fingerprint %08x; "
                 "this one has %d, %08x): compile with --count and the same flags, and run it again",
                 codegen_explain.n_counts, (unsigned)codegen_explain.counts_sig, count_n(c), (unsigned)count_sig(c));
        c->ok = 0;
        return;
    }
    by_runs = cn != NULL;

    /* Totals: sites, and with --counts how often they ran. */
    int ops[3] = {0}, calls[2] = {0}, idx[3] = {0}, globals = 0, globals_loop = 0;
    uint64_t r_ops[3] = {0}, r_calls[2] = {0}, r_idx[3] = {0}, r_globals = 0, r_all = 0;
    for (int i = 0; i < ex->n; i++) {
        const Site *s = &ex->sites[i];
        uint64_t r = cn && s->cid >= 0 ? cn[s->cid] : 0;
        r_all += r;
        switch (s->kind) {
        case SITE_OP:
            ops[s->cls]++;
            r_ops[s->cls] += r;
            break;
        case SITE_CALL:
            calls[s->cls]++;
            r_calls[s->cls] += r;
            break;
        case SITE_INDEX:
            idx[s->cls]++;
            r_idx[s->cls] += r;
            break;
        case SITE_GLOBAL:
            globals++;
            globals_loop += s->in_loop;
            r_globals += r;
            break;
        }
    }

    /* Entries: one per cause, holding every slow site it explains. */
    Entry *en = xcalloc((size_t)ex->n * 2 + 1, sizeof(Entry));
    int n_en = 0;
    for (int i = 0; i < ex->n; i++) {
        const Site *s = &ex->sites[i];
        for (int j = 0; j < s->n_cause; j++) {
            const Cause *k = &s->cause[j];
            int e = 0;
            while (e < n_en && !same_entry(&en[e].k, k)) e++;
            if (e == n_en) {
                en[n_en].k = *k;
                n_en++;
            } else if (CAUSES[k->kind].by_name && k->line < en[e].k.line) {
                en[e].k.line = k->line;
            }
            Entry *x = &en[e];
            if (s->kind == SITE_OP) {
                if (s->cls == OPC_TESTED) x->checked++;
                else x->generic++;
            } else if (s->kind == SITE_CALL) {
                x->calls++;
            } else {
                x->globals++;
            }
            x->loops += s->in_loop;
            x->other += s->n_cause > 1;
            if (cn && s->cid >= 0) x->runs += cn[s->cid];
            entry_use(x, s->line);
        }
    }
    /* Advice about hoisting a lookup out of a loop says nothing outside one.
     * With --counts, what never ran is left out and what ran is kept. */
    int kept = 0, cold = 0;
    for (int i = 0; i < n_en; i++) {
        int keep = cn ? en[i].runs > 0 : en[i].loops || en[i].k.kind != CAUSE_CALLEE_LIBRARY;
        if (keep) en[kept++] = en[i];
        else cold += cn != NULL;
    }
    n_en = kept;
    Entry *tmp = xcalloc((size_t)n_en + 1, sizeof(Entry));
    sort_entries(en, tmp, n_en);
    free(tmp);

    int shown = json ? n_en : (n_en < 20 ? n_en : 20);
    if (!json) {
        wat_appendf(w, "lua2wasm --explain: %s\n", path);
        if (cn) wat_appendf(w, "ranked by --counts: %llu runs of %d sites\n", (unsigned long long)r_all, ex->n);
        if (!c->opt_int) wat_append(w, "note: -O0 specializes nothing, so only the totals are reported\n");
        else if (!n_en) wat_append(w, "nothing to report\n");
    }
    for (int i = 0; i < shown; i++) {
        Entry *x = &en[i];
        char why[384], fix[256];
        cause_text(&x->k, why, sizeof why, fix, sizeof fix);
        sort_ints(x->uses, x->n_uses);
        if (json) {
            wat_appendf(w, "{\"rank\":%d,\"cause\":\"%s\",\"file\":", i + 1, CAUSES[x->k.kind].code);
            json_str(w, path);
            wat_appendf(w, ",\"line\":%d,\"name\":", x->k.line);
            json_str(w, x->k.name);
            wat_append(w, ",\"via\":");
            json_str(w, x->k.via);
            wat_append(w, ",\"why\":");
            json_str(w, why);
            wat_append(w, ",\"fix\":");
            json_str(w, fix);
            wat_appendf(w,
                        ",\"fixable\":%s,\"checked\":%d,\"generic\":%d,\"calls\":%d,\"globals\":%d,\"in_loops\":%d,"
                        "\"other_cause\":%d,\"uses\":[",
                        CAUSES[x->k.kind].fixable ? "true" : "false", x->checked, x->generic, x->calls, x->globals,
                        x->loops, x->other);
            for (int u = 0; u < x->n_uses; u++) wat_appendf(w, "%s%d", u ? "," : "", x->uses[u]);
            wat_append(w, "]");
            if (cn) wat_appendf(w, ",\"runs\":%llu", (unsigned long long)x->runs);
            wat_append(w, "}\n");
            continue;
        }
        wat_appendf(w, "%s:%d: %d. %s: %s\n", path, x->k.line, i + 1, CAUSES[x->k.kind].code, why);
        wat_append(w, "    ");
        int first = 1;
        plural(w, &first, x->checked, "checked operation");
        plural(w, &first, x->generic, "generic operation");
        plural(w, &first, x->calls, "indirect call");
        plural(w, &first, x->globals, "global lookup");
        int total = entry_total(x);
        if (x->loops == total) wat_appendf(w, ", %s in loops", total == 1 ? "it runs" : "all");
        else if (x->loops) wat_appendf(w, ", %d in loops", x->loops);
        else wat_append(w, ", none in loops");
        if (x->other) wat_appendf(w, "; %d also %s another cause", x->other, x->other == 1 ? "has" : "have");
        if (cn == NULL) {
        } else if (x->runs == 1) {
            wat_append(w, "\n    ran once");
        } else {
            wat_appendf(w, "\n    ran %llu times, %.1f%% of all counted runs", (unsigned long long)x->runs,
                        100.0 * (double)x->runs / (double)r_all);
        }
        wat_append(w, "\n    at line");
        wat_append(w, x->n_uses > 1 ? "s " : " ");
        for (int u = 0; u < x->n_uses; u++) wat_appendf(w, "%s%d", u ? ", " : "", x->uses[u]);
        if (x->more_uses) wat_append(w, ", ...");
        if (x->k.via[0]) wat_appendf(w, ", through `%s`", x->k.via);
        wat_appendf(w, "\n    fix: %s\n", fix);
    }
    if (!json && n_en > shown) wat_appendf(w, "... and %d more (--explain=json lists them all)\n", n_en - shown);
    if (!json && cold) wat_appendf(w, "%d more never ran\n", cold);

    int n_ops = ops[0] + ops[1] + ops[2], n_calls = calls[0] + calls[1];
    if (json) {
        wat_appendf(w,
                    "{\"summary\":{\"operations\":{\"typed\":%d,\"checked\":%d,\"generic\":%d},"
                    "\"calls\":{\"direct\":%d,\"indirect\":%d},"
                    "\"table_reads\":{\"constant_key\":%d,\"integer_key\":%d,\"computed_key\":%d},"
                    "\"global_lookups\":{\"total\":%d,\"in_loops\":%d},",
                    ops[OPC_NATIVE], ops[OPC_TESTED], ops[OPC_GENERIC], calls[CALL_DIRECT], calls[CALL_INDIRECT],
                    idx[IDX_CONST], idx[IDX_ARRAY], idx[IDX_KEY], globals, globals_loop);
        static const char *const TS[] = {"on", "off", "forced"};
        if (cn)
            wat_appendf(w,
                        "\"runs\":{\"operations\":{\"typed\":%llu,\"checked\":%llu,\"generic\":%llu},"
                        "\"calls\":{\"direct\":%llu,\"indirect\":%llu},"
                        "\"table_reads\":{\"constant_key\":%llu,\"integer_key\":%llu,\"computed_key\":%llu},"
                        "\"global_lookups\":%llu,\"never_ran\":%d},",
                        (unsigned long long)r_ops[OPC_NATIVE], (unsigned long long)r_ops[OPC_TESTED],
                        (unsigned long long)r_ops[OPC_GENERIC], (unsigned long long)r_calls[CALL_DIRECT],
                        (unsigned long long)r_calls[CALL_INDIRECT], (unsigned long long)r_idx[IDX_CONST],
                        (unsigned long long)r_idx[IDX_ARRAY], (unsigned long long)r_idx[IDX_KEY],
                        (unsigned long long)r_globals, cold);
        wat_appendf(w, "\"tree_shaking\":{\"state\":\"%s\",\"removed\":%d,\"builtins\":%d", TS[ex->ts_state],
                    ex->ts_removed, ex->ts_total);
        if (ex->ts_state != TS_ON) {
            wat_append(w, ",\"blocked_by\":");
            json_str(w, ex->ts_esc.name);
            wat_appendf(w, ",\"line\":%d,\"mentions\":%d", ex->ts_esc.line, ex->ts_esc.count);
        }
        wat_append(w, "}}}\n");
    } else {
        wat_append(w, "\n");
        if (n_ops)
            wat_appendf(w, "operations: %.1f%% typed (%d typed, %d checked, %d generic)\n",
                        100.0 * ops[OPC_NATIVE] / n_ops, ops[OPC_NATIVE], ops[OPC_TESTED], ops[OPC_GENERIC]);
        if (n_calls)
            wat_appendf(w, "calls: %.1f%% direct (%d direct, %d indirect)\n", 100.0 * calls[CALL_DIRECT] / n_calls,
                        calls[CALL_DIRECT], calls[CALL_INDIRECT]);
        if (idx[0] + idx[1] + idx[2])
            wat_appendf(w, "table reads: %d by constant key, %d by integer key, %d by computed key\n", idx[IDX_CONST],
                        idx[IDX_ARRAY], idx[IDX_KEY]);
        if (globals) wat_appendf(w, "global lookups: %d, %d in loops\n", globals, globals_loop);
        if (cn) {
            uint64_t n_rops = r_ops[0] + r_ops[1] + r_ops[2], n_rcalls = r_calls[0] + r_calls[1];
            if (n_rops)
                wat_appendf(w, "operations run: %.1f%% typed (%llu typed, %llu checked, %llu generic)\n",
                            100.0 * (double)r_ops[OPC_NATIVE] / (double)n_rops, (unsigned long long)r_ops[OPC_NATIVE],
                            (unsigned long long)r_ops[OPC_TESTED], (unsigned long long)r_ops[OPC_GENERIC]);
            if (n_rcalls)
                wat_appendf(w, "calls run: %.1f%% direct (%llu direct, %llu indirect)\n",
                            100.0 * (double)r_calls[CALL_DIRECT] / (double)n_rcalls,
                            (unsigned long long)r_calls[CALL_DIRECT], (unsigned long long)r_calls[CALL_INDIRECT]);
            if (r_idx[0] + r_idx[1] + r_idx[2])
                wat_appendf(w, "table reads run: %llu by constant key, %llu by integer key, %llu by computed key\n",
                            (unsigned long long)r_idx[IDX_CONST], (unsigned long long)r_idx[IDX_ARRAY],
                            (unsigned long long)r_idx[IDX_KEY]);
            if (r_globals) wat_appendf(w, "global lookups run: %llu\n", (unsigned long long)r_globals);
        }
        char ts[320];
        tree_shake_text(ex, ts, sizeof ts);
        wat_appendf(w, "tree-shaking: %s\n", ts);
    }
    free(en);
}

/* Write the report (when the module compiled) and free what it was built from. */
void ex_finish(CG *c) {
    Explain *ex = c->ex;
    if (!ex) return;
    if (c->ok) ex_report(c);
    free(ex->sites);
    free(ex->index);
    free(ex->fn_names);
    free(ex->in_loop);
    free(ex);
    c->ex = NULL;
}
