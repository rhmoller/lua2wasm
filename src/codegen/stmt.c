/* Statement emission: stores and assignment, return, the loops, if, local and
 * global declarations, goto and labels (the dispatch lowering and its
 * pre-pass), and to-be-closed variables. */
#include "internal.h"

/* Fixed-size working-set caps. Each has an explicit overflow guard at its use
 * site that raises a codegen error (never silently truncates). */
#define MAX_BLOCK_LABELS 64  /* ::labels:: declared in one block */
#define MAX_DISPATCH_IDS 128 /* label-bearing blocks per function */

static void emit_close_upto(CG *c, int target, int line, int depth);
static void emit_block_stmts(CG *c, const Block *b, int depth);
static void emit_block(CG *c, const Block *b, int depth);

/* Push a loop's break target onto the fixed-size stack. Returns 0 (after
 * setting cg_error) if loop nesting exceeds the stack — callers `break` out
 * of the statement on failure so the depth stays balanced, instead of
 * silently writing past break_labels. */
static int push_break_label(CG *c, int label) {
    int cap = (int)(sizeof(c->break_labels) / sizeof(c->break_labels[0]));
    if (c->break_depth >= cap) {
        cg_error(c, "loop nesting too deep");
        return 0;
    }
    /* Record the live to-be-closed count at loop entry so `break` closes only
     * the <close> locals declared inside this loop. */
    c->break_close_count[c->break_depth] = c->close_count;
    c->break_labels[c->break_depth++] = label;
    return 1;
}

/* ----- goto/label pre-pass -----
 *
 * Walks the function body to:
 *   1. Assign each STMT_LABEL a unique id.
 *   2. Resolve each STMT_GOTO to a target label by lexical lookup
 *      through enclosing blocks; error if unresolved.
 *   3. Copy the target's block_dispatch_id / segment_idx onto the goto so
 *      emit can route it through the right block's br_table.
 *
 * Scope chain mirrors block nesting. For each block we keep an array of
 * the label stmts it declares, no AST pollution.
 */

/* One block's labels: the scope chain mirrors block nesting. */
typedef struct LabelAnalysisScope {
    Stmt *labels[MAX_BLOCK_LABELS]; /* up to MAX_BLOCK_LABELS labels per block */
    int n;
    struct LabelAnalysisScope *parent;
} LabelAnalysisScope;

/* Resolve a goto to its target label by walking the scope chain outward.
 * Returns the matching label stmt, or NULL on miss. */
static Stmt *la_lookup(LabelAnalysisScope *scope, const char *name, size_t len) {
    for (LabelAnalysisScope *s = scope; s; s = s->parent) {
        for (int i = 0; i < s->n; i++) {
            Stmt *lab = s->labels[i];
            if (lab->as.label.name_len == len &&
                memcmp(lab->as.label.name, name, len) == 0) {
                return lab;
            }
        }
    }
    return NULL;
}

static void la_block(CG *c, const Block *b, LabelAnalysisScope *parent);

static void la_recurse_stmt(CG *c, Stmt *s, LabelAnalysisScope *scope) {
    switch (s->kind) {
    case STMT_DO: la_block(c, &s->as.do_stmt.body, scope); break;
    case STMT_WHILE: la_block(c, &s->as.while_stmt.body, scope); break;
    case STMT_REPEAT: la_block(c, &s->as.repeat.body, scope); break;
    case STMT_FOR_NUM: la_block(c, &s->as.for_num.body, scope); break;
    case STMT_FOR_GEN: la_block(c, &s->as.for_gen.body, scope); break;
    case STMT_IF:
        for (size_t i = 0; i < s->as.if_stmt.narms; i++)
            la_block(c, &s->as.if_stmt.arms[i].body, scope);
        if (s->as.if_stmt.has_else)
            la_block(c, &s->as.if_stmt.else_body, scope);
        break;
    /* STMT_LOCAL_FUNC and inline function expressions start a fresh
     * label namespace; emit_user_function runs the pre-pass on those
     * separately when it descends. */
    default: break;
    }
}

static void la_block(CG *c, const Block *b, LabelAnalysisScope *parent) {
    LabelAnalysisScope scope = {.n = 0, .parent = parent};
    /* Pass 1: collect labels, dedup, assign ids. */
    for (size_t i = 0; i < b->count; i++) {
        Stmt *st = b->items[i];
        if (st->kind != STMT_LABEL) continue;
        if (scope.n >= MAX_BLOCK_LABELS) {
            cg_error(c, "too many labels in one block (limit 64)");
            return;
        }
        for (int j = 0; j < scope.n; j++) {
            Stmt *prev = scope.labels[j];
            if (prev->as.label.name_len == st->as.label.name_len &&
                memcmp(prev->as.label.name, st->as.label.name,
                       st->as.label.name_len) == 0) {
                char msg[128];
                int n = (int)(st->as.label.name_len < 80 ? st->as.label.name_len : 80);
                snprintf(msg, sizeof(msg),
                         "label '%.*s' already defined in this block",
                         n, st->as.label.name);
                cg_error(c, msg);
                return;
            }
        }
        st->as.label.id = c->next_label_id++;
        st->as.label.segment_idx = scope.n + 1; /* 1-based; segment 0 is "before any label" */
        scope.labels[scope.n] = st;
        scope.n++;
    }
    /* All labels in this block share the same dispatch-block id: by
     * convention the id of the first label declared in the block. */
    int block_dispatch_id = scope.n > 0 ? scope.labels[0]->as.label.id : -1;
    for (int i = 0; i < scope.n; i++) {
        scope.labels[i]->as.label.block_dispatch_id = block_dispatch_id;
    }
    /* Pass 2: resolve gotos in this block, recurse into nested blocks. */
    for (size_t i = 0; i < b->count; i++) {
        Stmt *st = b->items[i];
        if (st->kind == STMT_GOTO) {
            Stmt *lab = la_lookup(&scope, st->as.label.name, st->as.label.name_len);
            if (!lab) {
                char msg[128];
                int n = (int)(st->as.label.name_len < 80 ? st->as.label.name_len : 80);
                snprintf(msg, sizeof(msg),
                         "no visible label '%.*s' for goto", n, st->as.label.name);
                cg_error(c, msg);
                return;
            }
            st->as.label.block_dispatch_id = lab->as.label.block_dispatch_id;
            st->as.label.target_segment_idx = lab->as.label.segment_idx;
            /* The goto closes to-be-closed vars down to the target's depth
             * (stamped by la_close_bases, which runs before this pass). */
            st->as.label.close_base = lab->as.label.close_base;
        } else if (st->kind != STMT_LABEL) {
            la_recurse_stmt(c, st, &scope);
        }
    }
}

static int for_gen_has_closing(const Stmt *s);

/* Stamp every STMT_LABEL with the count of to-be-closed variables in scope at
 * that label (`running`), walking statements in source order. Runs before
 * la_block, which copies each label's base onto the gotos that target it.
 * Does not descend into nested function bodies (they get their own pass). */
static void la_close_bases(const Block *b, int running) {
    for (size_t i = 0; i < b->count; i++) {
        Stmt *s = b->items[i];
        switch (s->kind) {
        case STMT_LABEL:
            s->as.label.close_base = running;
            break;
        case STMT_LOCAL:
            if (s->as.local.attribs)
                for (int j = 0; j < s->as.local.n_names; j++)
                    if (s->as.local.attribs[j] == 2) running++;
            break;
        case STMT_DO: la_close_bases(&s->as.do_stmt.body, running); break;
        case STMT_WHILE: la_close_bases(&s->as.while_stmt.body, running); break;
        case STMT_REPEAT: la_close_bases(&s->as.repeat.body, running); break;
        case STMT_FOR_NUM: la_close_bases(&s->as.for_num.body, running); break;
        case STMT_FOR_GEN:
            /* The generic-for closing value is in scope for the loop body. */
            la_close_bases(&s->as.for_gen.body, running + for_gen_has_closing(s));
            break;
        case STMT_IF:
            for (size_t a = 0; a < s->as.if_stmt.narms; a++)
                la_close_bases(&s->as.if_stmt.arms[a].body, running);
            if (s->as.if_stmt.has_else)
                la_close_bases(&s->as.if_stmt.else_body, running);
            break;
        default: break;
        }
    }
}

/* ----- statement arms (split out of emit_stmt) ----- */

/* Whether a stored value is worth lowering into a cell, so that a float
 * result can go to a table's unboxed float storage: a provable float, an
 * arithmetic tree over an opaque operand, a maybe slot, or an inline math
 * call. A bare table read or ordinary call is a boxed value already — passing
 * it through the plain store is cheaper than classifying and re-boxing it. */
static const HoistArr *spec_hoist_of(const SpecLoop *sp, const Expr *tab) {
    if (!sp || !tab || tab->kind != EXPR_VAR) return NULL;
    for (int i = 0; i < sp->n_hoists; i++) {
        const HoistArr *h = &sp->hoists[i];
        if (h->active && h->vkind == tab->as.var.kind && h->vidx == tab->as.var.idx) return h;
    }
    return NULL;
}

static void emit_hoist_inval_alias(CG *c, const Expr *tab, const HoistArr *skip, int depth) {
    if (!c->spec) return;
    for (int i = 0; i < c->spec->n_hoists; i++) {
        const HoistArr *h = &c->spec->hoists[i];
        if (!h->active || h == skip) continue;
        if (layout_may_alias(c, tab, h->sample)) emit_linef(c, depth, "(local.set $hal%d (i32.const 0))\n", h->slot);
    }
}

static int store_value_lowers(CG *c, const Expr *v, int allow_int) {
    if (expr_is_float(c, v)) return 1;
    if (allow_int && expr_is_int(c, v)) return 1;
    switch (v->kind) {
    case EXPR_BINOP:
    case EXPR_UNOP: return expr_involves_maybe(c, v);
    case EXPR_VAR: return v->as.var.kind == VAR_LOCAL && slot_is_maybe(c, v->as.var.idx);
    case EXPR_INDEX: {
        const HoistArr *h = (allow_int && c->spec && expr_is_int(c, v->as.index.key))
                                ? spec_hoist_of(c->spec, v->as.index.table)
                                : NULL;
        return h && (h->akind == 1 || h->akind == 2);
    }
    case EXPR_CALL:
        return v->as.call.nargs == 1 && !is_multival_tail(v->as.call.args[0]) &&
               callee_math_kind(c, v->as.call.callee) != MB_NONE;
    default: return 0;
    }
}

/* Lower a store's value into cell `vc`: a provable float/int straight into
 * its unboxed part, anything else through the maybe lowering. */
static void emit_store_value_cell(CG *c, const Expr *v, MCell *vc, int depth) {
    if (expr_is_float(c, v)) {
        emit_linef(c, depth, "(local.set %s\n", vc->sf);
        emit_float_expr(c, v, depth + 1);
        emit_line(c, depth, ")\n");
        emit_set_tag(c, vc, TAG_FLOAT, depth);
        vc->static_tag = TAG_FLOAT;
    } else if (expr_is_int(c, v)) {
        emit_linef(c, depth, "(local.set %s\n", vc->si);
        emit_int_expr(c, v, depth + 1);
        emit_line(c, depth, ")\n");
        emit_set_tag(c, vc, TAG_INT, depth);
        vc->static_tag = TAG_INT;
    } else if (v->kind == EXPR_INDEX && c->spec && expr_is_int(c, v->as.index.key)) {
        const HoistArr *h = spec_hoist_of(c->spec, v->as.index.table);
        if (h && (h->akind == 1 || h->akind == 2)) {
            int flt = h->akind == 1;
            const char *aty = flt ? "$FArr" : "$I64Arr";
            const char *aloc = flt ? "$hfa" : "$hia";
            emit_line(c, depth, "(local.set $ix_k\n");
            emit_int_expr(c, v->as.index.key, depth + 1);
            emit_line(c, depth, ")\n");
            emit_linef(c, depth,
                       "(if (i64.lt_u (i64.sub (local.get $ix_k) (i64.const 1))"
                       " (i64.extend_i32_u (local.get $hal%d)))\n",
                       h->slot);
            emit_line(c, depth + 1, "(then\n");
            emit_line(c, depth + 2, "(local.set $ix_i (i32.wrap_i64 (i64.sub (local.get $ix_k) (i64.const 1))))\n");
            if (c->check) {
                char ab[32];
                snprintf(ab, sizeof ab, "(local.get %s%d)", aloc, h->slot);
                emit_line(c, depth + 2, "(local.set $ix_t\n");
                emit_expr(c, v->as.index.table, depth + 3);
                emit_line(c, depth + 2, ")\n");
                pc_hoist_check(c, h->akind, "(local.get $ix_t)", ab, "(local.get $ix_i)", v->line, depth + 2);
            }
            if (flt && h->no_ints && c->check) {
                emit_linef(c, depth + 2, "(local.set %s\n", vc->sf);
                pc_ftag_free_open(c, depth + 3);
                emit_linef(c, depth + 4, "(array.get $FArr (local.get %s%d) (local.get $ix_i))\n", aloc, h->slot);
                pc_ftag_free_close(c, v->line, depth + 3);
                emit_line(c, depth + 2, ")\n");
            } else {
                emit_linef(c, depth + 2, "(local.set %s (array.get %s (local.get %s%d) (local.get $ix_i)))\n",
                           flt ? vc->sf : vc->si, aty, aloc, h->slot);
            }
            emit_linef(c, depth + 2, "(local.set %s (i32.const %d))\n", vc->st, flt ? TAG_FLOAT : TAG_INT);
            if (flt && !h->no_ints) /* an integer tagged in the float part (note 31) */
                emit_linef(c, depth + 2,
                           "(if (f64.ne %s %s) (then (if (call $ftag_is %s)"
                           " (then (local.set %s (call $ftag_dec %s)) (local.set %s (i32.const %d))))))\n",
                           vc->f, vc->f, vc->f, vc->si, vc->f, vc->st, TAG_INT);
            emit_line(c, depth + 2, ")\n");
            emit_line(c, depth + 1, "(else\n");
            emit_line(c, depth + 2, "(call $lua_index_ik_cell\n");
            emit_expr(c, v->as.index.table, depth + 3);
            emit_linef(c, depth + 3, "(local.get $ix_k) (i32.const %d))\n", v->line);
            emit_linef(c, depth + 2, "local.set %s\n", vc->sb);
            emit_linef(c, depth + 2, "local.set %s\n", vc->sf);
            emit_linef(c, depth + 2, "local.set %s\n", vc->si);
            emit_linef(c, depth + 2, "local.set %s))\n", vc->st);
            return;
        }
        emit_maybe_lower(c, v, vc, depth);
    } else {
        emit_maybe_lower(c, v, vc, depth);
    }
}

/* How an index store's key is held: a constant string (the hoisted global
 * `kb`), an i64 (kc.i), a maybe cell (kc), or a boxed value (kc.b). */
typedef enum { SK_STR,
               SK_INT,
               SK_MAYBE,
               SK_ANY } StoreKey;

/* The store `tb[key] = value` with the table, key and value already
 * evaluated. A lowered value (vc a cell) that is a float goes to the unboxed
 * `_f` setter when the key allows it, else the value is boxed; a plain value
 * (`vb`, a boxed expression) takes the boxed setter. Every setter still
 * dispatches __newindex. */
static void emit_index_store_from(CG *c, const AssignTarget *tgt, const char *tb, StoreKey kkind, const char *kb,
                                  const MCell *kc, const MCell *vc, const char *vb, int append, int depth) {
    char box[256], icb[48], store[640];
    if (vc) snprintf(box, sizeof box, "(call $box_num %s %s %s %s)", vc->t, vc->i, vc->f, vc->b);
    else snprintf(box, sizeof box, "%s", vb);
    if (kkind == SK_INT || kkind == SK_MAYBE) { /* the array part written inline (arrays.c) */
        IxKey k = kkind == SK_INT ? (IxKey){.i = kc->i, .append = append} : (IxKey){.cell = kc, .append = append};
        int prom = layout_array_promote_float(c, tgt->as.index.table);
        const HoistArr *h = (c->spec && kkind == SK_INT && vc) ? spec_hoist_of(c->spec, tgt->as.index.table) : NULL;
        if (h && (h->akind == 1 || h->akind == 2)) {
            int flt = h->akind == 1;
            const char *aty = flt ? "$FArr" : "$I64Arr";
            const char *aloc = flt ? "$hfa" : "$hia";
            char ab[32];
            snprintf(ab, sizeof ab, "(local.get %s%d)", aloc, h->slot);
            const Expr *ke = tgt->as.index.key;
            int known_static = flt ? (vc->static_tag == TAG_FLOAT || (prom && vc->static_tag == TAG_INT))
                                   : (vc->static_tag == TAG_INT);
            if (known_static) {
                char fb[256];
                const char *val =
                    flt ? (vc->static_tag == TAG_FLOAT
                               ? vc->f
                               : pc_exact_f64_expr(c, vc->i, tgt->as.index.table->line, fb, sizeof fb))
                        : vc->i;
                if (h->min_alen > 0 && ke->kind == EXPR_INT && ke->as.i_val >= 1 && ke->as.i_val <= h->min_alen) {
                    char ib[32];
                    snprintf(ib, sizeof ib, "(i32.const %d)", (int)(ke->as.i_val - 1));
                    pc_hoist_check(c, h->akind, tb, ab, ib, ke->line, depth);
                    emit_linef(c, depth, "(array.set %s %s %s %s)\n", aty, ab, ib, val);
                    return;
                }
                if (h->counter_ok && ke->kind == EXPR_VAR && ke->as.var.kind == VAR_LOCAL &&
                    ke->as.var.idx == h->counter_slot) {
                    emit_linef(c, depth, "(local.set $ix_i (i32.wrap_i64 (i64.sub %s (i64.const 1))))\n", kc->i);
                    pc_hoist_check(c, h->akind, tb, ab, "(local.get $ix_i)", ke->line, depth);
                    emit_linef(c, depth, "(array.set %s %s (local.get $ix_i) %s)\n", aty, ab, val);
                    return;
                }
                emit_linef(c, depth,
                           "(if (i64.lt_u (i64.sub %s (i64.const 1)) (i64.extend_i32_u (local.get $hal%d)))\n", kc->i,
                           h->slot);
                emit_line(c, depth + 1, "(then\n");
                emit_linef(c, depth + 2, "(local.set $ix_i (i32.wrap_i64 (i64.sub %s (i64.const 1))))\n", kc->i);
                pc_hoist_check(c, h->akind, tb, ab, "(local.get $ix_i)", ke->line, depth + 2);
                emit_linef(c, depth + 2, "(array.set %s %s (local.get $ix_i) %s))\n", aty, ab, val);
                emit_linef(c, depth + 1, "(else (call %s %s %s %s) (local.set $hal%d (i32.const 0))\n",
                           flt ? "$lua_tabset_ik_f" : "$lua_tabset_ik_i", tb, kc->i, val, h->slot);
                emit_hoist_inval_alias(c, tgt->as.index.table, h, depth + 2);
                emit_line(c, depth + 1, "))\n");
                return;
            }
            if (flt) {
                /* A float, or an integer tagged in the float part (note 31);
                 * anything else leaves the hoisted part. */
                emit_linef(c, depth,
                           "(if (i64.lt_u (i64.sub %s (i64.const 1)) (i64.extend_i32_u (local.get $hal%d)))\n", kc->i,
                           h->slot);
                emit_line(c, depth + 1, "(then\n");
                emit_linef(c, depth + 2, "(local.set $ix_i (i32.wrap_i64 (i64.sub %s (i64.const 1))))\n", kc->i);
                pc_hoist_check(c, h->akind, tb, ab, "(local.get $ix_i)", ke->line, depth + 2);
                emit_linef(c, depth + 2, "(if (i32.eq %s (i32.const %d))\n", vc->t, TAG_FLOAT);
                emit_linef(c, depth + 3, "(then (array.set $FArr %s (local.get $ix_i) %s))\n", ab, vc->f);
                /* an integer is tagged, unless the loop's reads trust there is none */
                if (h->no_ints)
                    emit_linef(c, depth + 3, "(else (if (i32.const 0)\n");
                else
                    emit_linef(c, depth + 3, "(else (if (i32.and (i32.eq %s (i32.const %d)) (call $ftag_fits %s))\n",
                               vc->t, TAG_INT, vc->i);
                emit_linef(c, depth + 4,
                           "(then (struct.set $LuaTable $iarr (ref.cast (ref $LuaTable) %s) (global.get $g_ftag_mark))"
                           " (array.set $FArr %s (local.get $ix_i) (call $ftag_enc %s)))\n",
                           tb, ab, vc->i);
                emit_linef(c, depth + 4, "(else (call $lua_tabset_ik_miss %s %s %s) (local.set $hal%d (i32.const 0))\n",
                           tb, kc->i, box, h->slot);
                emit_hoist_inval_alias(c, tgt->as.index.table, h, depth + 5);
                emit_line(c, depth + 4, ")))))\n");
                emit_linef(c, depth + 1, "(else (call $lua_tabset_ik_miss %s %s %s) (local.set $hal%d (i32.const 0))\n",
                           tb, kc->i, box, h->slot);
                emit_hoist_inval_alias(c, tgt->as.index.table, h, depth + 2);
                emit_line(c, depth + 1, "))\n");
                return;
            }
            /* Dynamic lowered cell (e.g. q[i] = q[j] inside a swap loop) */
            emit_linef(c, depth,
                       "(if (i32.and (i32.eq %s (i32.const %d))"
                       " (i64.lt_u (i64.sub %s (i64.const 1)) (i64.extend_i32_u (local.get $hal%d))))\n",
                       vc->t, flt ? TAG_FLOAT : TAG_INT, kc->i, h->slot);
            emit_line(c, depth + 1, "(then\n");
            emit_linef(c, depth + 2, "(local.set $ix_i (i32.wrap_i64 (i64.sub %s (i64.const 1))))\n", kc->i);
            pc_hoist_check(c, h->akind, tb, ab, "(local.get $ix_i)", ke->line, depth + 2);
            emit_linef(c, depth + 2, "(array.set %s %s (local.get $ix_i) %s))\n", aty, ab, flt ? vc->f : vc->i);
            emit_linef(c, depth + 1, "(else (call $lua_tabset_ik_miss %s %s %s) (local.set $hal%d (i32.const 0))\n",
                       tb, kc->i, box, h->slot);
            emit_hoist_inval_alias(c, tgt->as.index.table, h, depth + 2);
            emit_line(c, depth + 1, "))\n");
            return;
        }
        if (h && h->akind == 4) {
            const Expr *ke = tgt->as.index.key;
            char tabb[32];
            snprintf(tabb, sizeof tabb, "(local.get $hta%d)", h->slot);
            if (vc->static_tag == TAG_INT) {
                emit_linef(c, depth,
                           "(if (i32.and (i64.lt_u (i64.sub %s (i64.const 1)) (i64.extend_i32_u (local.get $hal%d)))"
                           " (i64.le_u (i64.add %s (i64.const 1073741824)) (i64.const 2147483647)))\n",
                           kc->i, h->slot, vc->i);
                emit_line(c, depth + 1, "(then\n");
                emit_linef(c, depth + 2, "(local.set $ix_i (i32.wrap_i64 (i64.sub %s (i64.const 1))))\n", kc->i);
                pc_hoist_check(c, 4, tb, tabb, "(local.get $ix_i)", ke->line, depth + 2);
                emit_linef(c, depth + 2, "(if (ref.is_null (array.get $TArr %s (local.get $ix_i)))\n", tabb);
                emit_linef(c, depth + 3, "(then (call $lua_tabset_ik_i %s %s %s) (local.set $hal%d (i32.const 0)))\n",
                           tb, kc->i, vc->i, h->slot);
                emit_linef(c, depth + 3, "(else (array.set $TArr %s (local.get $ix_i) (ref.i31 (i32.wrap_i64 %s))))))\n",
                           tabb, vc->i);
                emit_linef(c, depth + 1, "(else (call $lua_tabset_ik_i %s %s %s) (local.set $hal%d (i32.const 0))))\n",
                           tb, kc->i, vc->i, h->slot);
                return;
            }
            emit_linef(c, depth,
                       "(if (i32.and (i32.eq %s (i32.const %d))"
                       " (i32.and (i64.lt_u (i64.sub %s (i64.const 1)) (i64.extend_i32_u (local.get $hal%d)))"
                       " (i64.le_u (i64.add %s (i64.const 1073741824)) (i64.const 2147483647))))\n",
                       vc->t, TAG_INT, kc->i, h->slot, vc->i);
            emit_line(c, depth + 1, "(then\n");
            emit_linef(c, depth + 2, "(local.set $ix_i (i32.wrap_i64 (i64.sub %s (i64.const 1))))\n", kc->i);
            pc_hoist_check(c, 4, tb, tabb, "(local.get $ix_i)", ke->line, depth + 2);
            emit_linef(c, depth + 2, "(if (ref.is_null (array.get $TArr %s (local.get $ix_i)))\n", tabb);
            emit_linef(c, depth + 3, "(then (call $lua_tabset_ik_miss %s %s %s) (local.set $hal%d (i32.const 0)))\n", tb,
                       kc->i, box, h->slot);
            emit_linef(c, depth + 3, "(else (array.set $TArr %s (local.get $ix_i) (ref.i31 (i32.wrap_i64 %s))))))\n",
                       tabb, vc->i);
            emit_linef(c, depth + 1, "(else (call $lua_tabset_ik_miss %s %s %s) (local.set $hal%d (i32.const 0))))\n",
                       tb, kc->i, box, h->slot);
            return;
        }
        if (vc && kkind == SK_INT && vc->static_tag == TAG_FLOAT) {
            emit_ix_set_f(c, tb, kc->i, vc->f, depth);
            emit_hoist_inval_alias(c, tgt->as.index.table, NULL, depth);
            return;
        }
        if (vc && kkind == SK_INT && vc->static_tag == TAG_INT) {
            if (prom) {
                char fb[256];
                emit_ix_set_f(c, tb, kc->i, pc_exact_f64_expr(c, vc->i, tgt->as.index.table->line, fb, sizeof fb),
                              depth);
            } else emit_ix_set_i(c, tb, kc->i, vc->i, depth);
            emit_hoist_inval_alias(c, tgt->as.index.table, NULL, depth);
            return;
        }
        int d = depth;
        if (vc) {
            if (kkind == SK_MAYBE)
                emit_linef(c, depth, "(if (i32.and (i32.eq %s (i32.const 2)) (i32.eq %s (i32.const 1)))\n", vc->t,
                           kc->t);
            else emit_linef(c, depth, "(if (i32.eq %s (i32.const 2))\n", vc->t);
            emit_line(c, depth + 1, "(then\n");
            emit_ix_set_f(c, tb, kc->i, vc->f, depth + 2);
            emit_line(c, depth + 1, ")\n");
            emit_line(c, depth + 1, "(else\n");
            if (kkind == SK_MAYBE)
                emit_linef(c, depth + 2, "(if (i32.and (i32.eq %s (i32.const 1)) (i32.eq %s (i32.const 1)))\n", vc->t,
                           kc->t);
            else emit_linef(c, depth + 2, "(if (i32.eq %s (i32.const 1))\n", vc->t);
            emit_line(c, depth + 3, "(then\n");
            if (prom) {
                char fb[256];
                emit_ix_set_f(c, tb, kc->i, pc_exact_f64_expr(c, vc->i, tgt->as.index.table->line, fb, sizeof fb),
                              depth + 4);
            } else emit_ix_set_i(c, tb, kc->i, vc->i, depth + 4);
            emit_line(c, depth + 3, ")\n");
            emit_line(c, depth + 3, "(else\n");
            d = depth + 4;
        }
        if (vc) emit_linef(c, d, "(local.set $ix_v %s)\n", box);
        emit_ix_set(c, tb, k, vc ? "(local.get $ix_v)" : vb, d);
        if (vc) emit_line(c, depth + 1, "))))\n");
        emit_hoist_inval_alias(c, tgt->as.index.table, NULL, depth);
        return;
    }
    /* a constant-key store goes through one inline cache for both forms; a
     * receiver that may be a layout table writes its field (layout.c) */
    const char *ic = kkind == SK_STR ? ic_new(c, icb, sizeof icb) : NULL;
    char lwb[32], lfb[32];
    const char *lw = NULL, *lf = NULL;
    if (ic) {
        const Expr *tab = tgt->as.index.table, *key = tgt->as.index.key;
        lw = layout_access(c, LACC_WRITE, tab, key->as.s.bytes, key->as.s.len, lwb, sizeof lwb);
        lf = layout_access(c, LACC_WRITE_F, tab, key->as.s.bytes, key->as.s.len, lfb, sizeof lfb);
    }
    switch (kkind) {
    case SK_STR:
        if (ic) snprintf(store, sizeof store, "(call %s %s %s %s %s)", lw ? lw : "$lua_tabset_ic", ic, tb, kb, box);
        else snprintf(store, sizeof store, "(call $lua_tabset_sk %s %s %s)", tb, kb, box);
        break;
    default: snprintf(store, sizeof store, "(call $lua_tabset %s %s %s)", tb, kc->b, box); break;
    }
    if (kkind == SK_ANY) {
        if (!vc) {
            emit_linef(c, depth, "%s\n", store);
        } else if (vc->static_tag == TAG_INT) {
            emit_linef(c, depth, "(call $lua_tabset_i %s %s %s)\n", tb, kc->b, vc->i);
        } else if (vc->static_tag == TAG_FLOAT) {
            emit_linef(c, depth, "(call $lua_tabset_f %s %s %s)\n", tb, kc->b, vc->f);
        } else {
            emit_linef(c, depth, "(if (i32.eq %s (i32.const 1))\n", vc->t);
            emit_linef(c, depth + 1, "(then (call $lua_tabset_i %s %s %s))\n", tb, kc->b, vc->i);
            emit_linef(c, depth + 1, "(else (if (i32.eq %s (i32.const 2))\n", vc->t);
            emit_linef(c, depth + 2, "(then (call $lua_tabset_f %s %s %s))\n", tb, kc->b, vc->f);
            emit_linef(c, depth + 2, "(else %s))))\n", store);
        }
        emit_hoist_inval_alias(c, tgt->as.index.table, NULL, depth);
        return;
    }
    if (!vc) {
        emit_linef(c, depth, "%s\n", store);
        return;
    }
    emit_linef(c, depth, "(if (i32.eq %s (i32.const 2))\n", vc->t);
    if (ic) emit_linef(c, depth + 1, "(then (call %s %s %s %s %s))\n", lf ? lf : "$lua_tabset_ic_f", ic, tb, kb, vc->f);
    else emit_linef(c, depth + 1, "(then (call $lua_tabset_sk_f %s %s %s))\n", tb, kb, vc->f);
    emit_linef(c, depth + 1, "(else %s))\n", store);
}

/* `slot = e` for a local the analyses typed (int, float or maybe); returns 0,
 * emitting nothing, for an untyped slot. */
static int emit_typed_slot_store(CG *c, int slot, const Expr *e, int depth) {
    if (slot_is_int(c, slot)) {
        /* i64 slot: the analysis guarantees a matching single int value
         * (a float version's int view checks it: else it gives up) */
        int view = c->fview && c->fview[slot] == FV_INT;
        if (view && !expr_is_int(c, e)) {
            c->fv_abort = 1;
            return 1;
        }
        emit_linef(c, depth, "(local.set %s%d\n", int_slot_local(c, slot), slot);
        emit_int_expr(c, e, depth + 1);
        emit_line(c, depth, ")\n");
        if (view) emit_linef(c, depth, "(local.set $Lt%d (i32.const 1))\n", slot);
    } else if (slot_is_float(c, slot)) {
        if (!expr_is_float(c, e)) {
            /* a float version's slot given something that isn't a float (an
             * integer must stay one): give the version up (emit_float_version) */
            c->fv_abort = 1;
            return 1;
        }
        emit_linef(c, depth, "(local.set %s%d\n", float_slot_local(c, slot), slot);
        emit_float_expr(c, e, depth + 1);
        emit_line(c, depth, ")\n");
        if (c->fview && c->fview[slot] == FV_FLOAT) emit_linef(c, depth, "(local.set $Lt%d (i32.const 2))\n", slot);
    } else if (slot_is_maybe(c, slot)) {
        emit_maybe_store(c, slot, e, depth);
    } else {
        return 0;
    }
    return 1;
}

/* `x = e` for a variable held in an $IBox (the analysis proved `e` int-typed);
 * returns 0, emitting nothing, for any other variable. */
static int emit_ibox_store(CG *c, VarRef v, const Expr *e, int depth) {
    if (!(v.kind == VAR_LOCAL ? slot_is_ibox(c, v.idx) : v.kind == VAR_UPVAL && upval_is_ibox(c, v.idx))) return 0;
    emit_line(c, depth, "(struct.set $IBox $i ");
    emit_ibox_ref(c, v.kind, v.idx);
    wat_append(c->w, "\n");
    emit_int_expr(c, e, depth + 1);
    emit_line(c, depth, ")\n");
    return 1;
}

/* The declaration-time store of a local: a captured slot gets a fresh $Box
 * around the value (each declaration is a new variable), any other slot the
 * value itself. The value is emitted between open and close. */
static void emit_local_init_open(CG *c, int slot, int depth) {
    emit_linef(c, depth, slot_is_boxed(c, slot) ? "(local.set $L%d (struct.new $Box\n" : "(local.set $L%d\n", slot);
}
static void emit_local_init_close(CG *c, int slot, int depth) {
    emit_line(c, depth, slot_is_boxed(c, slot) ? "))\n" : ")\n");
}

/* A key spelled `#x + 1` (or `1 + #x`): the store is most likely an append. */
static int key_is_append(const Expr *k) {
    if (k->kind != EXPR_BINOP || k->as.binop.op != BIN_ADD) return 0;
    const Expr *l = k->as.binop.lhs, *r = k->as.binop.rhs;
    int llen = l->kind == EXPR_UNOP && l->as.unop.op == UN_LEN, rlen = r->kind == EXPR_UNOP && r->as.unop.op == UN_LEN;
    int lone = l->kind == EXPR_INT && l->as.i_val == 1, rone = r->kind == EXPR_INT && r->as.i_val == 1;
    return (llen && rone) || (lone && rlen);
}

/* `t[k] = v` where v is a lowered tree or a provably float expression and k
 * is a constant string, an int-typed expression or a maybe slot — or where k
 * is itself a lowered arithmetic tree (`t[#t + 1] = v`): evaluate the table
 * (Lua order: table, key, value), the key into a cell when lowered, the
 * value into a cell when it lowers, and store an f64 straight into the
 * table's unboxed float storage when the result is a float — no $LuaFloat
 * allocation — else the boxed store; an int key, or a lowered one that came
 * out an int, takes the inline array-part path. Returns 0 (nothing emitted)
 * when the shape doesn't qualify. */
static int emit_unboxed_index_store(CG *c, const AssignTarget *t, const Expr *v, int depth) {
    if (!c->opt_int || !c->cur_is_maybe) return 0;
    const Expr *key = t->as.index.key;
    int kstr = key->kind == EXPR_STRING && key->as.s.len <= KSTR_MAX;
    int kint = !kstr && expr_is_int(c, key);
    int kmaybe = !kstr && !kint && key->kind == EXPR_VAR && key->as.var.kind == VAR_LOCAL &&
                 slot_is_maybe(c, key->as.var.idx);
    int klow = !kstr && !kint && !kmaybe && key->kind == EXPR_BINOP && maybe_arith_op(key->as.binop.op) &&
               expr_involves_maybe(c, key);
    int kany = !(kstr || kint || kmaybe || klow);
    int lowers = store_value_lowers(c, v, kint || kmaybe || klow || kany);
    if (!lowers && !klow) return 0;
    int k = mt_alloc(c, 3);
    MCell tc = mcell_tmp(k), kl = mcell_tmp(k + 1), vc = mcell_tmp(k + 2);
    emit_linef(c, depth, "(local.set %s\n", tc.sb);
    emit_expr(c, t->as.index.table, depth + 1);
    emit_line(c, depth, ")\n");
    if (kint) { /* the key is evaluated once, before the value */
        emit_linef(c, depth, "(local.set %s\n", tc.si);
        emit_int_expr(c, key, depth + 1);
        emit_line(c, depth, ")\n");
    } else if (klow) {
        emit_maybe_lower(c, key, &kl, depth);
    } else if (kany) {
        emit_linef(c, depth, "(local.set %s\n", kl.sb);
        emit_expr(c, key, depth + 1);
        emit_line(c, depth, ")\n");
    }
    if (lowers) {
        emit_store_value_cell(c, v, &vc, depth);
    } else {
        emit_linef(c, depth, "(local.set %s\n", vc.sb);
        emit_expr(c, v, depth + 1);
        emit_line(c, depth, ")\n");
    }
    char kb[160] = "";
    if (kstr) kstr_expr(c, key->as.s.bytes, key->as.s.len, kb, sizeof kb);
    MCell kc = kmaybe ? mcell_slot(key->as.var.idx) : (klow || kany) ? kl
                                                                     : tc;
    emit_index_store_from(c, t, tc.b, kstr ? SK_STR : kint ? SK_INT
                                                  : kany   ? SK_ANY
                                                           : SK_MAYBE,
                          kb, &kc, lowers ? &vc : NULL, vc.b, klow && key_is_append(key), depth);
    c->mt_depth = k;
    return 1;
}

/* Multi-assignment `t1[k1], x, t2[k2] = v1, v2, v3` with one value per target,
 * through lowering temporaries instead of the $ArgArr path: every target's
 * table and key is evaluated (left to right) into a cell, then every value —
 * lowered when it can yield an unboxed float — and finally the stores run
 * right to left (so a repeated target keeps its leftmost value, as in
 * reference Lua). Keys are snapshotted, so `t[i], i = 1, 2` indexes with the
 * old i. Index stores take the same constant-string / int / maybe-key and
 * unboxed-float setters as a single store. Returns 0 when not applicable. */
static int emit_assign_multi_cells(CG *c, const Stmt *s, int depth) {
    int nt = s->as.assign.n_targets;
    if (!c->opt_int || nt < 2 || s->as.assign.n_values != nt) return 0;
    for (int i = 0; i < nt; i++) {
        const AssignTarget *t = &s->as.assign.targets[i];
        if (t->kind == TGT_VAR && t->as.var.kind == VAR_LOCAL && slot_is_maybe(c, t->as.var.idx)) return 0;
    }
    int k0 = c->mt_depth;
    /* per target: table, key and value cells, key kind, value lowered?, key string */
    struct {
        MCell t, k, v;
        StoreKey kkind;
        int lowered;
        char kb[160];
    } *g = xmalloc((size_t)nt * sizeof *g);
    for (int i = 0; i < nt; i++) {
        const AssignTarget *t = &s->as.assign.targets[i];
        g[i].kb[0] = '\0';
        if (t->kind == TGT_VAR) continue;
        const Expr *key = t->as.index.key;
        g[i].t = mcell_tmp(mt_alloc(c, 1));
        emit_linef(c, depth, "(local.set %s\n", g[i].t.sb);
        emit_expr(c, t->as.index.table, depth + 1);
        emit_line(c, depth, ")\n");
        if (key->kind == EXPR_STRING && key->as.s.len <= KSTR_MAX) {
            g[i].kkind = SK_STR;
            kstr_expr(c, key->as.s.bytes, key->as.s.len, g[i].kb, sizeof g[i].kb);
            continue;
        }
        g[i].k = mcell_tmp(mt_alloc(c, 1));
        if (expr_is_int(c, key)) {
            g[i].kkind = SK_INT;
            emit_linef(c, depth, "(local.set %s\n", g[i].k.si);
            emit_int_expr(c, key, depth + 1);
            emit_line(c, depth, ")\n");
        } else if (key->kind == EXPR_VAR && key->as.var.kind == VAR_LOCAL && slot_is_maybe(c, key->as.var.idx)) {
            g[i].kkind = SK_MAYBE;
            MCell ks = mcell_slot(key->as.var.idx);
            emit_linef(c, depth, "(local.set %s %s) (local.set %s %s) (local.set %s %s) (local.set %s %s)\n",
                       g[i].k.st, ks.t, g[i].k.si, ks.i, g[i].k.sf, ks.f, g[i].k.sb, ks.b);
        } else {
            g[i].kkind = SK_ANY;
            emit_linef(c, depth, "(local.set %s\n", g[i].k.sb);
            emit_expr(c, key, depth + 1);
            emit_line(c, depth, ")\n");
        }
    }
    for (int i = 0; i < nt; i++) {
        const Expr *v = s->as.assign.values[i];
        g[i].v = mcell_tmp(mt_alloc(c, 1));
        g[i].lowered = s->as.assign.targets[i].kind == TGT_INDEX &&
                       store_value_lowers(c, v, g[i].kkind == SK_INT || g[i].kkind == SK_MAYBE);
        if (g[i].lowered) {
            emit_store_value_cell(c, v, &g[i].v, depth);
        } else {
            emit_linef(c, depth, "(local.set %s\n", g[i].v.sb);
            emit_expr(c, v, depth + 1);
            emit_line(c, depth, ")\n");
        }
    }
    for (int i = nt - 1; i >= 0; i--) {
        const AssignTarget *t = &s->as.assign.targets[i];
        if (t->kind == TGT_VAR) {
            emit_target_open(c, t, depth);
            emit_linef(c, depth + 1, "%s\n", g[i].v.b);
            emit_target_close(c, t, depth);
        } else {
            emit_index_store_from(c, t, g[i].t.b, g[i].kkind, g[i].kb, &g[i].k, g[i].lowered ? &g[i].v : NULL,
                                  g[i].v.b, 0, depth);
        }
    }
    free(g);
    c->mt_depth = k0;
    return 1;
}

/* Is local `slot` a variable target of assignment `s`? Stores run right to
 * left, so such a target may change it before an index target's store. */
static int assign_sets_local(const Stmt *s, int slot) {
    for (int i = 0; i < s->as.assign.n_targets; i++) {
        const AssignTarget *t = &s->as.assign.targets[i];
        if (t->kind == TGT_VAR && t->as.var.kind == VAR_LOCAL && t->as.var.idx == slot) return 1;
    }
    return 0;
}

static void emit_assign(CG *c, const Stmt *s, int depth) {
    int n_targets = s->as.assign.n_targets;
    int n_values = s->as.assign.n_values;
    /* Fast path only for exactly one target and one value. With a longer
     * value list (`a = 5, g()`) the extra values must still be evaluated
     * left-to-right for their side effects; fall through to the general
     * path, which builds the full value array and stores target[0] from
     * it. */
    if (n_targets == 1 && n_values == 1) {
        AssignTarget *t = &s->as.assign.targets[0];
        if (t->kind == TGT_VAR && emit_ibox_store(c, t->as.var, s->as.assign.values[0], depth)) return;
        if (t->kind == TGT_VAR && t->as.var.kind == VAR_LOCAL &&
            emit_typed_slot_store(c, t->as.var.idx, s->as.assign.values[0], depth))
            return;
        if (t->kind == TGT_INDEX && emit_unboxed_index_store(c, t, s->as.assign.values[0], depth)) return;
        if (t->kind == TGT_INDEX && c->opt_int && s->as.assign.values[0]->kind == EXPR_NIL &&
            expr_is_int(c, t->as.index.key)) {
            emit_line(c, depth, "(call $lua_tabset_ik_nil\n");
            emit_expr(c, t->as.index.table, depth + 1);
            emit_int_expr(c, t->as.index.key, depth + 1);
            emit_line(c, depth, ")\n");
            emit_hoist_inval_alias(c, t->as.index.table, NULL, depth);
            return;
        }
        /* A lone call / `...` value supplies its first value (emit_expr takes
         * the call's single-value entry). */
        emit_target_open(c, t, depth);
        emit_expr(c, s->as.assign.values[0], depth + 1);
        emit_target_close(c, t, depth);
        if (t->kind == TGT_INDEX && t->as.index.key->kind != EXPR_STRING)
            emit_hoist_inval_alias(c, t->as.index.table, NULL, depth);
        return;
    }
    if (emit_assign_multi_cells(c, s, depth)) return;
    /* Multi-target. Lua evaluates every LHS table/key sub-expression
     * and every RHS value *before* any store, then stores right-to-
     * left (so a repeated target keeps its leftmost value, matching
     * reference). Concretely: `i, t[i] = i+1, 99` must capture t[i]'s
     * index before i is reassigned, and `g.a, g.b, g.a = 1, 2, 3`
     * must leave g.a == 1.
     *
     * Pre-evaluate index targets' table+key into parallel arrays
     * (left-to-right); plain var targets have a static address and
     * need no pre-eval, so we skip the arrays entirely when every
     * target is a variable. (last_call is only relevant to the
     * single-target branch above; the multi-target path always
     * builds the full $tmp_args array via emit_args_array.) */
    /* An index target whose table and key are non-captured locals (or the
     * key a literal) has a static address too: evaluating the values first
     * can't change it, and neither can an earlier store's __newindex (locals
     * are unreachable from metamethods unless captured) — unless one of those
     * locals is itself a target of this statement (`t[i], i = f()`). Such
     * targets store through emit_target_open like single stores — keeping the
     * int / maybe / constant-key fast paths (`q[i], q[j] = q[j], q[i]`). */
    int has_index = 0;
    for (int i = 0; i < n_targets; i++) {
        AssignTarget *t = &s->as.assign.targets[i];
        if (t->kind == TGT_VAR) continue;
        const Expr *tb = t->as.index.table, *k = t->as.index.key;
        int tb_static = tb->kind == EXPR_VAR && tb->as.var.kind == VAR_LOCAL && !slot_is_boxed(c, tb->as.var.idx) &&
                        !assign_sets_local(s, tb->as.var.idx);
        int k_static = k->kind == EXPR_INT || k->kind == EXPR_FLOAT || k->kind == EXPR_STRING ||
                       (k->kind == EXPR_VAR && k->as.var.kind == VAR_LOCAL && !slot_is_boxed(c, k->as.var.idx) &&
                        !assign_sets_local(s, k->as.var.idx));
        if (!(tb_static && k_static)) {
            has_index = 1;
            break;
        }
    }
    if (has_index) {
        emit_linef(c, depth, "(local.set $tmp_lhs_t (array.new $ArgArr (ref.null any) "
                             "(i32.const %d)))\n",
                   n_targets);
        emit_linef(c, depth, "(local.set $tmp_lhs_k (array.new $ArgArr (ref.null any) "
                             "(i32.const %d)))\n",
                   n_targets);
        for (int i = 0; i < n_targets; i++) {
            AssignTarget *t = &s->as.assign.targets[i];
            if (t->kind == TGT_VAR) continue;
            emit_linef(c, depth, "(array.set $ArgArr (ref.as_non_null (local.get $tmp_lhs_t)) "
                                 "(i32.const %d)\n",
                       i);
            emit_expr(c, t->as.index.table, depth + 1);
            emit_line(c, depth, ")\n");
            emit_linef(c, depth, "(array.set $ArgArr (ref.as_non_null (local.get $tmp_lhs_k)) "
                                 "(i32.const %d)\n",
                       i);
            emit_expr(c, t->as.index.key, depth + 1);
            emit_line(c, depth, ")\n");
        }
    }
    emit_line(c, depth, "(local.set $tmp_args\n");
    emit_args_array(c, s->as.assign.values, n_values, depth + 1);
    emit_line(c, depth, ")\n");
    for (int i = n_targets - 1; i >= 0; i--) {
        AssignTarget *t = &s->as.assign.targets[i];
        if (t->kind == TGT_VAR || !has_index) {
            emit_target_open(c, t, depth);
            emit_args_at(c, i, depth + 1);
            emit_target_close(c, t, depth);
            if (t->kind == TGT_INDEX && t->as.index.key->kind != EXPR_STRING)
                emit_hoist_inval_alias(c, t->as.index.table, NULL, depth);
        } else {
            /* index target: store via pre-evaluated table+key so
             * __newindex still fires (matches emit_target_open). */
            emit_line(c, depth, "(call $lua_tabset\n");
            emit_linef(c, depth + 1, "(array.get $ArgArr (ref.as_non_null (local.get $tmp_lhs_t)) "
                                     "(i32.const %d))\n",
                       i);
            emit_linef(c, depth + 1, "(array.get $ArgArr (ref.as_non_null (local.get $tmp_lhs_k)) "
                                     "(i32.const %d))\n",
                       i);
            emit_args_at(c, i, depth + 1);
            emit_line(c, depth, ")\n");
            if (t->as.index.key->kind != EXPR_STRING) emit_hoist_inval_alias(c, t->as.index.table, NULL, depth);
        }
    }
}

/* Does the body being emitted return exactly one value ($user_N_da1 or
 * $user_N_f) rather than a result array? */
static int entry_single_result(const CG *c) { return c->entry == ENTRY_DIRECT1 || c->entry == ENTRY_FAST; }

/* Evaluate values[from..n) for their side effects only. */
static void emit_values_dropped(CG *c, Expr **values, int from, int n, int depth) {
    for (int i = from; i < n; i++) {
        emit_expr(c, values[i], depth);
        emit_line(c, depth, "drop\n");
    }
}

/* The returned values in the shape the entry returns, left on the stack: one
 * value (raw i64/f64 for a numerically typed single-result entry; extra
 * values still evaluate, in order) or the result array. */
static void emit_return_values(CG *c, Expr **values, int n, int depth) {
    if (entry_single_result(c)) {
        if ((c->cur_ret_ty == NT_INT || c->cur_ret_ty == NT_FLOAT) && n == 1) {
            if (c->cur_ret_ty == NT_INT)
                emit_int_expr(c, values[0], depth);
            else
                emit_num_as_f64(c, values[0], depth);
        } else if (n == 0) {
            emit_line(c, depth, "(ref.null any)\n");
        } else {
            emit_expr(c, values[0], depth);
            emit_values_dropped(c, values, 1, n, depth);
        }
    } else if (n == 1 && is_multival_tail(values[0])) {
        /* A lone multi-value tail (a single call/vararg) returns its array as-is. */
        emit_multival_array(c, values[0], depth);
    } else {
        emit_args_array(c, values, n, depth);
    }
}

static void emit_return(CG *c, const Stmt *s, int depth) {
    Expr **values = s->as.return_stmt.values;
    int n_values = s->as.return_stmt.n_values;
    if (c->ol_active) {
        /* Inside an outlined loop's function: close what is open, park the
         * result in $ol_ret and leave with status RETURN; the caller returns
         * it (outline.c). Never a tail call — the callee runs before the
         * enclosing function returns, as it would after a close. */
        if (c->in_main) emit_values_dropped(c, values, 0, n_values, depth);
        else emit_return_values(c, values, n_values, depth);
        if (c->close_count > 0) emit_close_upto(c, 0, s->line, depth);
        if (!c->in_main) emit_line(c, depth, "(local.set $ol_ret)\n");
        emit_linef(c, depth, "(local.set $ol_status (i32.const %d))\n", OL_RETURN);
        emit_line(c, depth, "(br $ol_exit)\n");
        return;
    }
    if (c->in_main) {
        /* $main is exported with no result, so the chunk's return
         * value can't be surfaced to the host — but we still have
         * to evaluate the expressions so their side effects fire
         * (e.g. `return print("hi")`). Drop each result after
         * evaluation, close what is open, then exit. */
        emit_values_dropped(c, values, 0, n_values, depth);
        if (c->close_count > 0) emit_close_upto(c, 0, s->line, depth);
        emit_line(c, depth, "return\n");
        return;
    }
    if (c->close_count > 0) {
        /* Close-aware return: any to-be-closed local in scope must be closed
         * before the function returns. Evaluate the result onto the stack
         * first ($close_upto is stack-neutral, so it stays beneath), then
         * close the whole to-be-closed stack (down to 0), then return. A
         * `return f()` here is NOT a tail call — the locals must close after
         * f() returns. */
        emit_return_values(c, values, n_values, depth);
        emit_close_upto(c, 0, s->line, depth);
        emit_line(c, depth, "return\n");
        return;
    }
    if (c->entry == ENTRY_FAST && n_values == 1 && !values[0]->paren && fast_call_nargs(c, values[0]) >= 0) {
        /* A $user_N_f body's tail call that fits the fast entry stays a
         * proper tail call: to a direct callee's single-value entry when it
         * returns a Lua value too, else through the closure's fast entry;
         * wider ones fall to the single-value code below (an ordinary call
         * — the callee's generic body keeps its own tail calls proper, so
         * the stack stays bounded). */
        if (emit_direct_tail_call(c, values[0], "anyref", depth)) return;
        emit_fast_tail_call(c, values[0], depth);
        return;
    }
    if (entry_single_result(c)) {
        /* A direct call returning what this entry returns stays a proper
         * tail call (return_call to its single-value entry). */
        const char *rt = c->entry == ENTRY_FAST      ? "anyref"
                         : c->cur_ret_ty == NT_INT   ? "i64"
                         : c->cur_ret_ty == NT_FLOAT ? "f64"
                                                     : "anyref";
        if (n_values == 1 && emit_direct_tail_call(c, values[0], rt, depth)) return;
        /* Single-value-return entry ($user_N_da1): produce exactly one
         * value of the entry's result type. A numeric ret_ty was inferred
         * only when every return is a single numeric value, so emit it
         * raw (i64/f64). */
        if ((c->cur_ret_ty == NT_INT || c->cur_ret_ty == NT_FLOAT) && n_values == 1) {
            emit_line(c, depth, "(return\n");
            if (c->cur_ret_ty == NT_INT) emit_int_expr(c, values[0], depth + 1);
            else emit_num_as_f64(c, values[0], depth + 1);
            emit_line(c, depth, ")\n");
            return;
        }
        /* ret_ty == ANY: produce a single anyref. A non-vararg body never
         * uses `...`, so a lone multi-value tail here is a call, adjusted
         * to one by emit_expr. Extra return values still evaluate (side
         * effects), in order. */
        if (n_values == 0) {
            emit_line(c, depth, "(return (ref.null any))\n");
        } else if (n_values == 1) {
            emit_line(c, depth, "(return\n");
            emit_expr(c, values[0], depth + 1);
            emit_line(c, depth, ")\n");
        } else {
            emit_line(c, depth, "(local.set $tmp_any\n");
            emit_expr(c, values[0], depth + 1);
            emit_line(c, depth, ")\n");
            emit_values_dropped(c, values, 1, n_values, depth);
            emit_line(c, depth, "(return (local.get $tmp_any))\n");
        }
        return;
    }
    /* Tail-call optimization: exactly `return f(args)` or
     * `return obj:m(args)` (not parenthesized, which forces adjust-to-
     * one and so isn't a tail call). */
    if (n_values == 1 && !values[0]->paren && (values[0]->kind == EXPR_CALL || values[0]->kind == EXPR_METHOD_CALL)) {
        /* a direct callee's multi-value entry returns the result array too */
        if (emit_direct_tail_call(c, values[0], "(ref $ArgArr)", depth)) return;
        emit_tail_call(c, values[0], depth);
        return;
    }
    /* `return f(), x, ...` and similar: build the result array. */
    emit_return_values(c, values, n_values, depth);
    emit_line(c, depth, "return\n");
}

/* `(br_if $brk_<label> (i64.<op> a b))`, leaving an integer for loop: `op` is
 * `asc` when the loop counts up and `desc` when it counts down; when the
 * step's sign is unknown at compile time (sign == 0) it is tested at run time. */
static void emit_int_for_exit(CG *c, int label, int sign, const char *step, const char *asc, const char *desc,
                              const char *a, const char *b, int depth) {
    if (sign)
        emit_linef(c, depth, "(br_if $brk_%d (i64.%s %s %s))\n", label, sign > 0 ? asc : desc, a, b);
    else
        emit_linef(c, depth,
                   "(if (i64.gt_s %s (i64.const 0)) (then (br_if $brk_%d (i64.%s %s %s))) "
                   "(else (br_if $brk_%d (i64.%s %s %s))))\n",
                   step, label, asc, a, b, label, desc, a, b);
}

/* The integer-specialized loop: control var + bounds are i64, the
 * counter is an unboxed i64 slot, no per-iteration boxing or
 * generic-helper calls. The analysis only marks the slot int when
 * start and step are integer and the var isn't captured; a limit that
 * isn't statically an integer is converted once by $for_limit. */
static void emit_for_num_int(CG *c, const Stmt *s, int label, int depth) {
    int slot = s->as.for_num.local_idx;
    int fd = c->for_depth;
    const Expr *st = s->as.for_num.step;
    int stop_int = expr_is_int(c, s->as.for_num.stop);
    char step_s[40];
    int sign; /* +1/-1 known at compile time; 0 = runtime */
    if (!st) {
        snprintf(step_s, sizeof step_s, "(i64.const 1)");
        sign = 1;
    } else if (st->kind == EXPR_INT && st->as.i_val != 0) {
        snprintf(step_s, sizeof step_s, "(i64.const %lld)", (long long)st->as.i_val);
        sign = st->as.i_val > 0 ? 1 : -1;
    } else {
        snprintf(step_s, sizeof step_s, "(local.get $ifor_step_%d)", fd);
        sign = 0;
    }
    char var[32], stop[40], next[40];
    snprintf(var, sizeof var, "(local.get $L%d)", slot);
    snprintf(stop, sizeof stop, "(local.get $ifor_stop_%d)", fd);
    snprintf(next, sizeof next, "(local.get $ifor_next_%d)", fd);
    /* resuming (a restartable version's generic loop): the counter, limit
     * and step are set already */
    int resume = c->for_resume, setup_only = c->for_setup, again = c->for_again;
    c->for_resume = c->for_setup = c->for_again = 0;
    if (resume) goto loop;
    ol_init_open(c, s, depth);
    emit_linef(c, depth, "(local.set $L%d\n", slot);
    emit_int_expr(c, s->as.for_num.start, depth + 1);
    emit_line(c, depth, ")\n");
    emit_indent(c, depth);
    if (stop_int) {
        wat_appendf(c->w, "(local.set $ifor_stop_%d\n", fd);
        emit_int_expr(c, s->as.for_num.stop, depth + 1);
    } else {
        wat_appendf(c->w, "(local.set $for_stop_%d\n", fd);
        emit_expr(c, s->as.for_num.stop, depth + 1);
    }
    emit_line(c, depth, ")\n");
    if (sign == 0) {
        emit_linef(c, depth, "(local.set $ifor_step_%d\n", fd);
        emit_int_expr(c, st, depth + 1);
        emit_line(c, depth, ")\n");
        emit_linef(c, depth, "(if (i64.eqz %s) (then (call $throw_lit_at %s (i32.const %d))))\n",
                   step_s, slab_ref("'for' step is zero"), s->line);
    }
    if (!stop_int) {
        emit_linef(c, depth, "(call $for_limit (local.get $for_stop_%d) (local.get $L%d) %s (i32.const %d))\n", fd,
                   slot, step_s, s->line);
        emit_linef(c, depth, "(local.set $for_skip_%d)\n", fd);
        emit_linef(c, depth, "(local.set $ifor_stop_%d)\n", fd);
    }
    ol_init_close(c, s, depth);
    if (setup_only) return;
loop:;
    /* Directly inside an outlined loop, a loop with more iterations to go
     * than the outlined function's budget continues in a function of its
     * own, resumed past this setup (outline.c, ol_nested_candidate). */
    int nested = !resume && codegen_loop_chunk > 0 && ol_nested_candidate(c, s);
    if (nested) {
        /* |stop - start| > the budget, unsigned: d + B > 2B */
        char skip[48] = "(i32.const 1)";
        if (!stop_int) snprintf(skip, sizeof skip, "(i32.eqz (local.get $for_skip_%d))", fd);
        emit_linef(c, depth, "(if (i32.and %s (i64.gt_u (i64.add (i64.sub %s %s) (i64.const %d)) (i64.const %lld)))\n",
                   skip, stop, var, codegen_loop_chunk, 2LL * codegen_loop_chunk);
        emit_line(c, depth + 1, "(then\n");
        if (!emit_outlined_resume(c, s, depth + 2)) cg_error(c, "internal: nested loop outlining failed");
        emit_line(c, depth + 1, ")\n");
        emit_line(c, depth + 1, "(else\n");
        depth += 2;
    }
    emit_linef(c, depth, "(block $brk_%d\n", label);
    if (!stop_int) {
        emit_linef(c, depth + 1, "(br_if $brk_%d (local.get $for_skip_%d))\n", label, fd);
    }
    emit_linef(c, depth + 1, "(loop $cont_%d\n", label);
    ol_loop_header(c, s, depth + 2);
    /* Exit when the counter has passed the limit. */
    emit_int_for_exit(c, label, sign, step_s, "gt_s", "lt_s", var, stop, depth + 2);
    c->for_depth++;
    emit_block(c, &s->as.for_num.body, depth + 2);
    c->for_depth--;
    emit_linef(c, depth + 2, "(local.set $ifor_next_%d (i64.add (local.get $L%d) %s))\n", fd, slot, step_s);
    /* Exit when the step wrapped past the integer range. */
    emit_int_for_exit(c, label, sign, step_s, "lt_s", "gt_s", next, var, depth + 2);
    emit_linef(c, depth + 2, "(local.set $L%d (local.get $ifor_next_%d))\n", slot, fd);
    if (again) emit_linef(c, depth + 2, "br $again_%d\n", again);
    else emit_linef(c, depth + 2, "br $cont_%d\n", label);
    emit_line(c, depth + 1, ")\n");
    emit_line(c, depth, ")\n");
    if (nested) emit_line(c, depth - 2, "))\n");
}

/* The generic loop over boxed control values: $for_prep settles the loop's
 * type at entry, the step goes through $lua_add with an overflow check. */
static void emit_for_num_boxed(CG *c, const Stmt *s, int label, int depth) {
    int slot = s->as.for_num.local_idx;
    int boxed = slot_is_boxed(c, slot);
    /* Per-nesting-level scratch so an inner for-loop can't clobber
     * this loop's stop/step. */
    int fd = c->for_depth;
    char f_stop[24], f_step[24], f_next[24], f_cur[24];
    snprintf(f_stop, sizeof f_stop, "$for_stop_%d", fd);
    snprintf(f_step, sizeof f_step, "$for_step_%d", fd);
    snprintf(f_next, sizeof f_next, "$for_next_%d", fd);
    snprintf(f_cur, sizeof f_cur, "$for_cur_%d", fd);
    /* The running counter lives in a scratch local; stash stop/step
     * alongside. When the control variable is captured (boxed), the
     * counter must stay separate from the user-visible $Box so that
     * each iteration can bind a FRESH box (Lua 5.4+: the loop
     * variable is a new local per iteration, so closures capture
     * distinct values). When it isn't captured the slot holds the
     * value directly and doubles as the counter. */
    ol_init_open(c, s, depth);
    emit_indent(c, depth);
    if (boxed) {
        wat_appendf(c->w, "(local.set %s\n", f_cur);
    } else {
        wat_appendf(c->w, "(local.set $L%d\n", slot);
    }
    emit_expr(c, s->as.for_num.start, depth + 1);
    emit_line(c, depth, ")\n");
    emit_linef(c, depth, "(local.set %s\n", f_stop);
    emit_expr(c, s->as.for_num.stop, depth + 1);
    emit_line(c, depth, ")\n");
    emit_linef(c, depth, "(local.set %s\n", f_step);
    if (s->as.for_num.step) {
        emit_expr(c, s->as.for_num.step, depth + 1);
    } else {
        emit_line(c, depth + 1, "(ref.i31 (i32.const 1))\n");
    }
    emit_line(c, depth, ")\n");
    /* $for_prep applies Lua's forprep: it settles the loop's type (integer
     * iff init and step are integers, else all three coerced to floats),
     * converts the limit, raises on a zero step or a non-numeric value, and
     * says whether the loop runs at all. counter_loc is the local that holds
     * the running value. */
    char counter_loc[24];
    if (boxed) snprintf(counter_loc, sizeof counter_loc, "%s", f_cur);
    else snprintf(counter_loc, sizeof counter_loc, "$L%d", slot);
    char f_skip[24];
    snprintf(f_skip, sizeof f_skip, "$for_skip_%d", fd);
    emit_linef(c, depth, "(call $for_prep (local.get %s) (local.get %s) (local.get %s) (i32.const %d))\n",
               counter_loc, f_stop, f_step, s->line);
    emit_linef(c, depth, "(local.set %s) (local.set %s) (local.set %s) (local.set %s)\n", f_skip, f_step, f_stop,
               counter_loc);
    ol_init_close(c, s, depth);
    char load_buf[80];
    snprintf(load_buf, sizeof(load_buf), "(local.get %s)", counter_loc);

    emit_linef(c, depth, "(block $brk_%d\n", label);
    emit_linef(c, depth + 1, "(br_if $brk_%d (local.get %s))\n", label, f_skip);
    emit_linef(c, depth + 1, "(loop $cont_%d\n", label);
    ol_loop_header(c, s, depth + 2);
    /* Fresh per-iteration binding for a captured control variable. */
    if (boxed) {
        emit_linef(c, depth + 2, "(local.set $L%d (struct.new $Box %s))\n", slot, load_buf);
    }
    /* body */
    c->for_depth++;
    emit_block(c, &s->as.for_num.body, depth + 2);
    c->for_depth--;
    /* i = i + step, but stop if the integer addition wrapped past the
     * representable range (Lua 5.4 numeric-for overflow semantics) —
     * otherwise `for i = maxinteger-2, maxinteger` would loop forever. */
    emit_linef(c, depth + 2, "(local.set %s (call $lua_add %s (local.get %s)))\n", f_next, load_buf, f_step);
    emit_linef(c, depth + 2, "(br_if $brk_%d (call $for_overflowed %s (local.get %s) (local.get %s)))\n", label, load_buf,
               f_step, f_next);
    emit_linef(c, depth + 2, "(local.set %s (local.get %s))\n", counter_loc, f_next);
    /* Continue while the new value is within the limit. The entry test was
     * $for_prep's, so only later iterations compare here (a NaN float bound
     * runs the body once, as in reference Lua). */
    emit_linef(c, depth + 2, "(if (call $for_step_positive (local.get %s))\n"
                             "%*s  (then (br_if $brk_%d (i32.eqz (call $num_le %s (local.get %s)))))\n"
                             "%*s  (else (br_if $brk_%d (i32.eqz (call $num_le (local.get %s) %s)))))\n",
               f_step, 2 * (depth + 2), "", label, load_buf, f_stop, 2 * (depth + 2), "", label, f_stop, load_buf);
    emit_linef(c, depth + 2, "br $cont_%d\n", label);
    emit_line(c, depth + 1, ")\n");
    emit_line(c, depth, ")\n");
}

static void emit_for_num_plain(CG *c, const Stmt *s, int depth) {
    int label = c->next_label++;
    if (!push_break_label(c, label)) return;
    if (slot_is_int(c, s->as.for_num.local_idx)) emit_for_num_int(c, s, label, depth);
    else emit_for_num_boxed(c, s, label, depth);
    c->break_depth--;
}

/* ----- float versions of loops (design note 26, "int-or-float fields") -----
 * A loop whose int-or-float values are floats at run time — the sun's
 * `x = 0` overwritten by the first step, an accumulator past its first
 * iteration — still runs tag-checked code, since the compiler can't know.
 * Such a loop gets a float version: the same loop with its maybe-typed
 * locals held as f64 (the "view", c->fview) and its int-or-float fields
 * read as floats. It runs when, at the loop's start, the counters of the
 * fields it touches say no table holds an integer there and its live-in
 * maybe-typed locals hold floats; else the loop runs as it always did.
 * Nothing in it can break that while it runs: the layout analysis checks no
 * user code runs in it (layout_float_loop), and it stores only floats into
 * those locals and fields (a store it can't type as a float gives the
 * version up, c->fv_abort). */
typedef struct {
    CG *c;
    unsigned char *ref;  /* maybe-typed slots the loop reads or writes */
    unsigned char *decl; /* slots declared inside it */
} FvScan;

static void fv_expr(const Expr *e, void *ctx) {
    FvScan *v = ctx;
    if (e->kind == EXPR_VAR && e->as.var.kind == VAR_LOCAL && slot_is_maybe(v->c, e->as.var.idx))
        v->ref[e->as.var.idx] = 1;
    for_each_subexpr(e, fv_expr, ctx);
}

static void fv_slot(FvScan *v, int slot, int declared) {
    if (slot < 0 || slot >= v->c->cur_n_locals) return;
    if (declared) v->decl[slot] = 1;
    if (slot_is_maybe(v->c, slot)) v->ref[slot] = 1;
}

static void fv_stmt(const Stmt *s, void *ctx) {
    FvScan *v = ctx;
    for_each_own_expr(s, fv_expr, ctx);
    switch (s->kind) {
    case STMT_LOCAL:
        for (int i = 0; i < s->as.local.n_names; i++) fv_slot(v, s->as.local.local_idxs[i], 1);
        break;
    case STMT_ASSIGN:
        for (int i = 0; i < s->as.assign.n_targets; i++) {
            const AssignTarget *t = &s->as.assign.targets[i];
            if (t->kind == TGT_VAR && t->as.var.kind == VAR_LOCAL) fv_slot(v, t->as.var.idx, 0);
        }
        break;
    case STMT_LOCAL_FUNC: fv_slot(v, s->as.local_func.local_idx, 1); break;
    case STMT_FOR_NUM: fv_slot(v, s->as.for_num.local_idx, 1); break;
    case STMT_FOR_GEN:
        for (int i = 0; i < s->as.for_gen.n_names; i++) fv_slot(v, s->as.for_gen.local_idxs[i], 1);
        break;
    default: break;
    }
}

/* The maybe-typed slots the loops nested in a loop's body use. */
static void fv_nested_loops(const Stmt *s, void *ctx) {
    if (s->kind == STMT_WHILE || s->kind == STMT_REPEAT || s->kind == STMT_FOR_NUM || s->kind == STMT_FOR_GEN) {
        fv_stmt(s, ctx);
        const Block *b = s->kind == STMT_WHILE     ? &s->as.while_stmt.body
                         : s->kind == STMT_REPEAT  ? &s->as.repeat.body
                         : s->kind == STMT_FOR_NUM ? &s->as.for_num.body
                                                   : &s->as.for_gen.body;
        walk_stmts(b, fv_stmt, ctx);
    }
}

/* Drop from the view a slot that some store in the loop gives a value that
 * isn't of its view's kind (an integer stays an integer, nil stays nil). */
typedef struct {
    CG *c;
    unsigned char *view;
    int dropped;
} FvKill;

static void fv_kill(FvKill *k, int slot, const Expr *value) {
    if (slot < 0 || slot >= k->c->cur_n_locals || !k->view[slot]) return;
    if (value && (k->view[slot] == FV_INT ? expr_is_int(k->c, value) : expr_is_float(k->c, value))) return;
    k->view[slot] = 0;
    k->dropped = 1;
}

static void fv_kill_stmt(const Stmt *s, void *ctx) {
    FvKill *k = ctx;
    switch (s->kind) {
    case STMT_LOCAL: {
        int n = s->as.local.n_names, nv = s->as.local.n_values;
        for (int i = 0; i < n; i++) fv_kill(k, s->as.local.local_idxs[i], nv == n ? s->as.local.values[i] : NULL);
        break;
    }
    case STMT_ASSIGN: {
        int n = s->as.assign.n_targets, nv = s->as.assign.n_values;
        for (int i = 0; i < n; i++) {
            const AssignTarget *t = &s->as.assign.targets[i];
            if (t->kind == TGT_VAR && t->as.var.kind == VAR_LOCAL)
                fv_kill(k, t->as.var.idx, nv == n ? s->as.assign.values[i] : NULL);
        }
        break;
    }
    case STMT_LOCAL_FUNC: fv_kill(k, s->as.local_func.local_idx, NULL); break;
    case STMT_FOR_NUM: fv_kill(k, s->as.for_num.local_idx, NULL); break;
    case STMT_FOR_GEN:
        for (int i = 0; i < s->as.for_gen.n_names; i++) fv_kill(k, s->as.for_gen.local_idxs[i], NULL);
        break;
    default: break;
    }
}

/* The body of a loop a float version is made of (numeric for, while, repeat). */
static const Block *fv_body(const Stmt *s) {
    return s->kind == STMT_WHILE    ? &s->as.while_stmt.body
           : s->kind == STMT_REPEAT ? &s->as.repeat.body
                                    : &s->as.for_num.body;
}

/* ----- restartable float versions: speculated element reads -----
 * A float version can also read array elements as floats: `bj[1]` where the
 * analysis says bj's elements are numbers (layout_elems_numeric), checked
 * at run time ($spec_f: a table, the index in its array part, a float
 * there). A failed check runs the iteration again in the generic version,
 * which then finishes the loop. That is sound only while nothing the
 * iteration did is visible: so every check comes before the body's first
 * statement with an effect (a store, an assignment to a local from outside
 * the loop, a call statement), the boundary. A read past it is checked at
 * the boundary instead (hoisted), when its table and index are variables
 * the rest of the iteration doesn't assign and it isn't in a nested loop:
 * past the boundary the version stores only floats into tables such reads
 * can be (spec_stores_ok) and runs no user code, so a checked element
 * stays a float until the iteration ends. */
/* A read to speculate on: its kind (FV_FLOAT when the elements may be
 * floats, FV_INT when only integers), else 0. */
static int spec_qualifies(CG *c, const Expr *e) {
    if (e->kind != EXPR_INDEX) return 0;
    const Expr *k = e->as.index.key;
    if (k->kind == EXPR_STRING || !expr_is_int(c, k)) return 0;
    if (layout_read(c, e, NULL, NULL) >= 0) return 0; /* a layout field */
    int n = layout_elems_numeric(c, e->as.index.table);
    return n == 1 ? FV_FLOAT : n == 2 ? FV_INT
                                      : 0;
}

typedef struct {
    const unsigned char *decl; /* slots declared inside the loop */
    int nl, effect;
} SpecEffect;
static void spec_effect_block(const Block *b, void *ctx);
static void spec_effect_stmt(const Stmt *s, SpecEffect *x) {
    switch (s->kind) {
    case STMT_ASSIGN:
        for (int i = 0; i < s->as.assign.n_targets; i++) {
            const AssignTarget *t = &s->as.assign.targets[i];
            int idx = t->as.var.idx;
            if (t->kind != TGT_VAR || t->as.var.kind != VAR_LOCAL || idx < 0 || idx >= x->nl || !x->decl[idx])
                x->effect = 1;
        }
        break;
    case STMT_LOCAL:
        if (s->as.local.attribs)
            for (int i = 0; i < s->as.local.n_names; i++)
                if (s->as.local.attribs[i] == 2) x->effect = 1;
        break;
    case STMT_EXPR:
    case STMT_GLOBAL:
    case STMT_GOTO:
    case STMT_LABEL: x->effect = 1; break;
    default: break;
    }
    for_each_nested_block(s, spec_effect_block, x);
}
static void spec_effect_block(const Block *b, void *ctx) {
    for (size_t i = 0; i < b->count; i++) spec_effect_stmt(b->items[i], ctx);
}

typedef struct {
    CG *c;
    SpecLoop *sp;
    int cap;
    unsigned char *late;       /* locals declared or assigned at or past the boundary */
    unsigned char *late_up;    /* upvalues assigned there */
    unsigned char *reassigned; /* locals assigned via STMT_ASSIGN anywhere in loop */
    const Expr **late_alias;   /* [nl]: RHS of non-reassigned `local s = <expr>` past boundary */
    int nl, n_up, after, loops;
    int seq;              /* the statement being scanned, in preorder */
    const Expr **lenient; /* float reads an integer element may also satisfy */
    int n_len, cap_len;
    int *uses;              /* [nl]: reads of each local in the loop */
    const Expr **init_read; /* [nl]: the float read `local v = t[k]` binds v to */
} SpecScan;

/* Does `e` read an element a float version could speculate on? */
static int spec_reads_in(CG *c, const Expr *e);
typedef struct {
    CG *c;
    int found;
} SpecFind;
static void spec_find(const Expr *e, void *ctx) {
    SpecFind *f = ctx;
    if (f->found) return;
    if (spec_qualifies(f->c, e)) f->found = 1;
    else for_each_subexpr(e, spec_find, ctx);
}
static int spec_reads_in(CG *c, const Expr *e) {
    SpecFind f = {c, 0};
    spec_find(e, &f);
    return f.found;
}
static void spec_late_stmt(const Stmt *s, void *ctx) {
    SpecScan *x = ctx;
    if (s->kind == STMT_ASSIGN)
        for (int i = 0; i < s->as.assign.n_targets; i++) {
            const AssignTarget *t = &s->as.assign.targets[i];
            if (t->kind != TGT_VAR) continue;
            if (t->as.var.kind == VAR_LOCAL && t->as.var.idx >= 0 && t->as.var.idx < x->nl) {
                x->late[t->as.var.idx] = 1;
                x->reassigned[t->as.var.idx] = 1;
            }
            if (t->as.var.kind == VAR_UPVAL && t->as.var.idx >= 0 && t->as.var.idx < x->n_up)
                x->late_up[t->as.var.idx] = 1;
        }
    if (s->kind == STMT_LOCAL) {
        for (int i = 0; i < s->as.local.n_names; i++)
            if (s->as.local.local_idxs[i] >= 0 && s->as.local.local_idxs[i] < x->nl) x->late[s->as.local.local_idxs[i]] = 1;
        if (s->as.local.n_names == 1 && s->as.local.n_values == 1 && !s->as.local.attribs) {
            int slot = s->as.local.local_idxs[0];
            if (slot >= 0 && slot < x->nl) x->late_alias[slot] = s->as.local.values[0];
        }
    }
}
/* A variable whose value at the boundary is still its value at the read. */
static int spec_steady(const SpecScan *x, const Expr *v) {
    if (v->kind == EXPR_INT) return 1;
    if (v->kind != EXPR_VAR) return 0;
    if (v->as.var.kind == VAR_LOCAL) return v->as.var.idx >= 0 && v->as.var.idx < x->nl && !x->late[v->as.var.idx];
    if (v->as.var.kind == VAR_UPVAL) return v->as.var.idx >= 0 && v->as.var.idx < x->n_up && !x->late_up[v->as.var.idx];
    return 0;
}
/* A float read is lenient when it is an operand of arithmetic that makes a
 * float of it anyway: `/` or `^`, or `+ - * % //` with a float other
 * operand that reads no such element itself (`a[1] - a[2]` on two
 * integers is integer arithmetic). An integer there converts exactly as
 * Lua would convert it ($spec_fl: |i| <= 2^53), so the check takes one. */
static void spec_lenient(SpecScan *x, const Expr *e) {
    if (e->kind != EXPR_BINOP) return;
    BinOp op = e->as.binop.op;
    int cmp = op == BIN_LT || op == BIN_LE || op == BIN_GT || op == BIN_GE || op == BIN_EQ || op == BIN_NEQ;
    if (!cmp && op != BIN_ADD && op != BIN_SUB && op != BIN_MUL && op != BIN_DIV && op != BIN_MOD && op != BIN_FDIV &&
        op != BIN_POW)
        return;
    const Expr *side[2] = {e->as.binop.lhs, e->as.binop.rhs};
    for (int i = 0; i < 2; i++) {
        const Expr *other = side[1 - i];
        int is_arr_f = spec_qualifies(x->c, side[i]) == FV_FLOAT;
        int is_fld_num = !is_arr_f && side[i]->kind == EXPR_INDEX && layout_read(x->c, side[i], NULL, NULL) == LK_NUM;
        if (!is_arr_f && !is_fld_num) {
            /* `local v = t[k]` read once, here (the inliner binds an operand
             * so to keep evaluation order): converting at the read is the
             * conversion this operator makes */
            const Expr *v = side[i];
            if (cmp || v->kind != EXPR_VAR || v->as.var.kind != VAR_LOCAL || v->as.var.idx < 0 ||
                v->as.var.idx >= x->nl)
                continue;
            int slot = v->as.var.idx;
            const Expr *r = x->init_read[slot];
            if (!r || x->uses[slot] != 1 || x->reassigned[slot] || (x->c->cur_captured && x->c->cur_captured[slot]))
                continue;
            if (!(op == BIN_DIV || op == BIN_POW || (expr_is_float(x->c, other) && !spec_reads_in(x->c, other))))
                continue;
            for (int k = 0; k < x->sp->n_reads; k++)
                if (x->sp->reads[k] == r && x->sp->kind[k] == FV_FLOAT && !x->sp->is_field[k]) x->sp->lenient[k] = 1;
            continue;
        }
        if (is_arr_f && cmp) continue;
        int ok = cmp || op == BIN_DIV || op == BIN_POW || (expr_is_float(x->c, other) && !spec_reads_in(x->c, other));
        if (!ok) continue;
        if (x->n_len == x->cap_len) {
            x->cap_len = x->cap_len ? x->cap_len * 2 : 16;
            x->lenient = xrealloc(x->lenient, sizeof(Expr *) * (size_t)x->cap_len);
        }
        x->lenient[x->n_len++] = side[i];
    }
}

typedef struct {
    CG *c;
    const SpecScan *scan;
    int ol, os, fl;
    int ok;
} SpecParentCheck;

static const Expr *spec_unwrap_alias(const SpecScan *x, const Expr *v) {
    for (int depth = 0; depth < 8 && v && v->kind == EXPR_VAR && v->as.var.kind == VAR_LOCAL; depth++) {
        int s = v->as.var.idx;
        if (s < 0 || s >= x->nl || x->reassigned[s] || !x->late_alias[s]) break;
        v = x->late_alias[s];
    }
    return v;
}

static void spec_parent_store_stmt(const Stmt *s, void *ctx) {
    SpecParentCheck *x = ctx;
    if (!x->ok || s->kind != STMT_ASSIGN) return;
    int n = s->as.assign.n_targets, single = s->as.assign.n_values == n;
    for (int i = 0; i < n && x->ok; i++) {
        const AssignTarget *t = &s->as.assign.targets[i];
        if (t->kind != TGT_INDEX) continue;
        const Expr *k = t->as.index.key;
        if (k->kind != EXPR_STRING) {
            x->ok = 0;
            return;
        }
        const LayoutDesc *d = layout_desc(x->c, x->ol);
        if (!d || layout_slot(d, k->as.s.bytes, k->as.s.len) != x->os) continue;
        const Expr *v = single ? spec_unwrap_alias(x->scan, s->as.assign.values[i]) : NULL;
        const Expr *ct = NULL;
        if (v && v->kind == EXPR_TABLE) ct = v;
        else if (v && v->kind == EXPR_CALL && v->as.call.nargs == 2 && v->as.call.args[0]->kind == EXPR_TABLE) {
            int b = frozen_builtin_of(x->c, v->as.call.callee);
            if (b >= 0 && builtin_class(b) == BLT_TOPLEVEL && strcmp(builtin_name(b), "setmetatable") == 0)
                ct = v->as.call.args[0];
        }
        if (!ct || layout_of_ctor(x->c, ct) != x->fl) x->ok = 0;
    }
}

static int spec_parent_stores_ok(const SpecScan *scan, int ol, int os, int fl) {
    SpecParentCheck x = {scan->c, scan, ol, os, fl, 1};
    walk_stmts(scan->sp->body, spec_parent_store_stmt, &x);
    return x.ok;
}

static void spec_push(SpecScan *x, const Expr *e, int kind, int hoist, int len, int is_field, const Expr *check_tab,
                      int flay, int fslot) {
    SpecLoop *sp = x->sp;
    if (sp->n_reads == x->cap) {
        x->cap = x->cap ? x->cap * 2 : 16;
        sp->reads = xrealloc(sp->reads, sizeof(Expr *) * (size_t)x->cap);
        sp->hoist = xrealloc(sp->hoist, (size_t)x->cap);
        sp->kind = xrealloc(sp->kind, (size_t)x->cap);
        sp->lenient = xrealloc(sp->lenient, (size_t)x->cap);
        sp->is_field = xrealloc(sp->is_field, (size_t)x->cap);
        sp->check_tab = xrealloc(sp->check_tab, sizeof(Expr *) * (size_t)x->cap);
        sp->flay = xrealloc(sp->flay, sizeof(int) * (size_t)x->cap);
        sp->fslot = xrealloc(sp->fslot, sizeof(int) * (size_t)x->cap);
        sp->seq = xrealloc(sp->seq, sizeof(int) * (size_t)x->cap);
    }
    sp->reads[sp->n_reads] = e;
    sp->hoist[sp->n_reads] = (unsigned char)hoist;
    sp->kind[sp->n_reads] = (unsigned char)kind;
    sp->lenient[sp->n_reads] = (unsigned char)len;
    sp->is_field[sp->n_reads] = (unsigned char)is_field;
    sp->check_tab[sp->n_reads] = check_tab;
    sp->flay[sp->n_reads] = flay;
    sp->fslot[sp->n_reads] = fslot;
    sp->seq[sp->n_reads] = x->seq;
    sp->n_reads++;
}

static const Expr *spec_resolve_hoist_tab(const SpecScan *x, const Expr *tab, int fl) {
    if (!tab) return NULL;
    if (spec_steady(x, tab)) return tab;
    if (tab->kind == EXPR_VAR && tab->as.var.kind == VAR_LOCAL && tab->as.var.idx >= 0 && tab->as.var.idx < x->nl &&
        !x->reassigned[tab->as.var.idx] && x->late_alias[tab->as.var.idx])
        return spec_resolve_hoist_tab(x, x->late_alias[tab->as.var.idx], fl);
    if (tab->kind == EXPR_INDEX) {
        int ol = -1, os = -1;
        if (layout_read(x->c, tab, &ol, &os) == LK_ANY && spec_steady(x, tab->as.index.table) &&
            spec_parent_stores_ok(x, ol, os, fl))
            return tab;
    }
    return NULL;
}

static void spec_expr(const Expr *e, void *ctx) {
    SpecScan *x = ctx;
    spec_lenient(x, e);
    int kind = spec_qualifies(x->c, e);
    if (kind && x->loops == 0) {
        int hoist = x->after;
        if (!hoist || (spec_steady(x, e->as.index.table) && spec_steady(x, e->as.index.key))) {
            int len = 0;
            for (int i = 0; i < x->n_len && !len; i++) len = x->lenient[i] == e;
            spec_push(x, e, kind, hoist, len, 0, NULL, -1, -1);
            if (hoist) return; /* its table and key are variables or constants */
        }
    } else if (e->kind == EXPR_INDEX) {
        int fl = -1, fs = -1;
        if (layout_read(x->c, e, &fl, &fs) == LK_NUM) {
            int hoist = x->after;
            int len = 0;
            for (int i = 0; i < x->n_len && !len; i++) len = x->lenient[i] == e;
            const Expr *ctab = NULL;
            if (!hoist) {
                spec_push(x, e, FV_FLOAT, 0, len, 1, NULL, fl, fs);
            } else if (x->loops == 0 && (ctab = spec_resolve_hoist_tab(x, e->as.index.table, fl)) != NULL) {
                spec_push(x, e, FV_FLOAT, 1, 0, 1, ctab, fl, fs);
                return;
            }
        }
    }
    for_each_subexpr(e, spec_expr, ctx);
}
static void spec_scan_block(const Block *b, void *ctx);
static void spec_scan_stmt(const Stmt *s, SpecScan *x) {
    int loop = s->kind == STMT_WHILE || s->kind == STMT_REPEAT || s->kind == STMT_FOR_NUM || s->kind == STMT_FOR_GEN;
    x->seq++;
    x->loops += loop;
    for_each_own_expr(s, spec_expr, x);
    if (s->kind == STMT_LOCAL && s->as.local.n_names == 1 && s->as.local.n_values == 1 && !s->as.local.attribs &&
        x->loops == 0) {
        int slot = s->as.local.local_idxs[0];
        if (slot >= 0 && slot < x->nl && spec_qualifies(x->c, s->as.local.values[0]) == FV_FLOAT)
            x->init_read[slot] = s->as.local.values[0];
    }
    for_each_nested_block(s, spec_scan_block, x);
    x->loops -= loop;
}
static void spec_scan_block(const Block *b, void *ctx) {
    for (size_t i = 0; i < b->count; i++) spec_scan_stmt(b->items[i], ctx);
}

static void spec_free(SpecLoop *sp) {
    free(sp->reads);
    free(sp->hoist);
    free(sp->kind);
    free(sp->lenient);
    free(sp->is_field);
    free(sp->check_tab);
    free(sp->flay);
    free(sp->fslot);
    free(sp->seq);
    free(sp->cache);
}

typedef struct {
    int *uses;
    int nl;
} SpecUses;
static void spec_use_expr(const Expr *e, void *ctx) {
    SpecUses *u = ctx;
    if (e->kind == EXPR_VAR && e->as.var.kind == VAR_LOCAL && e->as.var.idx >= 0 && e->as.var.idx < u->nl)
        u->uses[e->as.var.idx]++;
    for_each_subexpr(e, spec_use_expr, ctx);
}
static void spec_use_stmt(const Stmt *s, void *ctx) { for_each_own_expr(s, spec_use_expr, ctx); }

/* The speculated reads of loop `s` (a numeric for), into *sp; 0 when none. */
static int spec_build(CG *c, const Stmt *s, const unsigned char *decl, SpecLoop *sp) {
    const Block *body = fv_body(s);
    int nl = c->cur_n_locals;
    SpecEffect fx = {decl, nl, 0};
    size_t b = 0;
    for (; b < body->count; b++) {
        spec_effect_stmt(body->items[b], &fx);
        if (fx.effect) break;
    }
    *sp = (SpecLoop){.body = body, .boundary = b < body->count ? body->items[b] : NULL};
    SpecScan x = {.c = c,
                  .sp = sp,
                  .late = xcalloc((size_t)nl + 1, 1),
                  .reassigned = xcalloc((size_t)nl + 1, 1),
                  .late_alias = xcalloc((size_t)nl + 1, sizeof(Expr *)),
                  .uses = xcalloc((size_t)nl + 1, sizeof(int)),
                  .init_read = xcalloc((size_t)nl + 1, sizeof(Expr *)),
                  .nl = nl};
    walk_stmts(body, spec_use_stmt, &(SpecUses){x.uses, nl});
    x.n_up = c->cur_func_idx >= 0 ? c->pr->funcs.items[c->cur_func_idx]->n_upvalues : 0;
    x.late_up = xcalloc((size_t)x.n_up + 1, 1);
    for (size_t i = b; i < body->count; i++) /* the statement and those nested in it */
        walk_stmts(&(Block){.items = (Stmt **)&body->items[i], .count = 1}, spec_late_stmt, &x);
    for (size_t i = 0; i < body->count; i++) {
        x.after = i >= b;
        spec_scan_stmt(body->items[i], &x);
    }
    free(x.late);
    free(x.late_up);
    free(x.reassigned);
    free(x.late_alias);
    free(x.uses);
    free(x.init_read);
    free(x.lenient);
    if (!sp->n_reads) {
        spec_free(sp);
        return 0;
    }
    return 1;
}

/* No integer-key store in the loop can make a speculated read's element
 * anything but its kind before that read, in the same iteration (its
 * check may have run before the store, at the boundary): the store gives
 * a value of the read's kind (in the view), or goes into a table the read
 * can't be, or comes after the read. (Statements run in order: no goto;
 * a later iteration checks again.) */
typedef struct {
    CG *c;
    const SpecLoop *sp;
    int ok, seq;
} SpecStores;
static void spec_store_stmt(const Stmt *s, void *ctx) {
    SpecStores *x = ctx;
    x->seq++; /* the same preorder as spec_scan_stmt */
    if (s->kind != STMT_ASSIGN || !x->ok) return;
    int n = s->as.assign.n_targets, single = s->as.assign.n_values == n;
    for (int i = 0; i < n; i++) {
        const AssignTarget *t = &s->as.assign.targets[i];
        if (t->kind != TGT_INDEX || t->as.index.key->kind == EXPR_STRING) continue;
        const Expr *v = single ? s->as.assign.values[i] : NULL;
        int vk = v && expr_is_float(x->c, v) ? FV_FLOAT : v && expr_is_int(x->c, v) ? FV_INT
                                                                                    : FV_NONE;
        for (int r = 0; r < x->sp->n_reads && x->ok; r++)
            if (!x->sp->is_field[r] && x->sp->seq[r] > x->seq && vk != x->sp->kind[r] &&
                layout_may_alias(x->c, t->as.index.table, x->sp->reads[r]->as.index.table))
                x->ok = 0;
    }
}
static int spec_stores_ok(CG *c, const Stmt *s, const SpecLoop *sp) {
    SpecStores x = {c, sp, 1, 0};
    walk_stmts(fv_body(s), spec_store_stmt, &x);
    return x.ok;
}

/* A read past the boundary can be fetched by its check there, into a local,
 * when no store between them can write its element: none earlier in the
 * iteration into a table it can be at a key that can be its key (two
 * different integer constants can't). */
typedef struct {
    CG *c;
    SpecLoop *sp;
    int seq;
} SpecCache;
static int spec_same_key(const Expr *a, const Expr *b) {
    if (a->kind == EXPR_INT && b->kind == EXPR_INT) return a->as.i_val == b->as.i_val;
    return 1;
}
static void spec_cache_stmt(const Stmt *s, void *ctx) {
    SpecCache *x = ctx;
    x->seq++; /* the same preorder as spec_scan_stmt */
    if (s->kind != STMT_ASSIGN) return;
    for (int i = 0; i < s->as.assign.n_targets; i++) {
        const AssignTarget *t = &s->as.assign.targets[i];
        if (t->kind != TGT_INDEX) continue;
        for (int r = 0; r < x->sp->n_reads; r++) {
            const Expr *e = x->sp->reads[r];
            if (x->sp->cache[r] < 0 || x->sp->seq[r] <= x->seq) continue;
            if (t->as.index.key->kind != EXPR_STRING && spec_same_key(t->as.index.key, e->as.index.key) &&
                layout_may_alias(x->c, t->as.index.table, e->as.index.table))
                x->sp->cache[r] = -1;
        }
    }
}
static void spec_caches(CG *c, const Stmt *s, SpecLoop *sp, int cache_base) {
    sp->cache = xrealloc(sp->cache, sizeof(int) * (size_t)(sp->n_reads + 1));
    int k = cache_base;
    for (int r = 0; r < sp->n_reads; r++)
        sp->cache[r] = (!sp->is_field[r] && sp->hoist[r] && k < c->n_spec_locals) ? k++ : -1;
    sp->n_caches = k;
    SpecCache x = {c, sp, 0};
    walk_stmts(fv_body(s), spec_cache_stmt, &x);
}

/* The pool of cache locals a function declares: the most integer-key reads
 * one numeric for's body holds (an over-estimate of its hoisted reads). */
typedef struct {
    int n;
} SpecCount;
static void spec_count_expr(const Expr *e, void *ctx) {
    if (e->kind == EXPR_INDEX && e->as.index.key->kind != EXPR_STRING) ((SpecCount *)ctx)->n++;
    if (e->kind != EXPR_FUNCTION) for_each_subexpr(e, spec_count_expr, ctx);
}
static void spec_count_stmt(const Stmt *s, void *ctx) { for_each_own_expr(s, spec_count_expr, ctx); }
static void spec_pool_stmt(const Stmt *s, void *ctx) {
    if (s->kind != STMT_FOR_NUM && s->kind != STMT_WHILE && s->kind != STMT_REPEAT) return;
    SpecCount n = {0};
    walk_stmts(fv_body(s), spec_count_stmt, &n);
    int *m = ctx;
    if (n.n > *m) *m = n.n;
}
static int spec_pool(const Block *body) {
    int m = 0;
    walk_stmts(body, spec_pool_stmt, &m);
    return m > 32 ? 32 : m;
}

int spec_read(const CG *c, const Expr *e) {
    if (!c->spec || e->kind != EXPR_INDEX) return 0;
    for (int i = 0; i < c->spec->n_reads; i++)
        if (c->spec->reads[i] == e) return c->spec->kind[i];
    return 0;
}

/* The f64 of hoisted float part `arr` at `idx`: an integer tagged there
 * (design note 31) converts when `lenient` (the consumer makes a float of it
 * anyway), else fails the speculation. No check when the analysis proves
 * the part never holds an integer. */
static void emit_hoisted_fread(CG *c, const HoistArr *h, const char *arr, const char *idx, int lenient, int label,
                               int depth) {
    if (h->no_ints) {
        if (c->check) pc_ftag_free_open(c, depth);
        emit_linef(c, depth + c->check, "(array.get $FArr %s %s)\n", arr, idx);
        if (c->check) pc_ftag_free_close(c, h->sample->line, depth);
        return;
    }
    int n = c->next_label++;
    emit_linef(c, depth, "(block $fr%d (result f64)\n", n);
    emit_linef(c, depth + 1, "(local.set $ix_f (array.get $FArr %s %s))\n", arr, idx);
    emit_linef(c, depth + 1, "(drop (br_if $fr%d (local.get $ix_f) (f64.eq (local.get $ix_f) (local.get $ix_f))))\n",
               n);
    if (lenient) emit_line(c, depth + 1, "(call $fslot_num (local.get $ix_f)))\n");
    else emit_linef(c, depth + 1, "(br_if $sr_%d (call $ftag_is (local.get $ix_f))) (local.get $ix_f))\n", label);
}

/* Inline speculated array read into an f64 or i64, branching to $sr_<label>
 * on any failure (non-table, out of range, wrong kind). Evaluates table and
 * key onto the stack first so nested index expressions don't clobber $ix_*. */
static void emit_spec_probe(CG *c, const Expr *e, int ints, int lenient, int label, int depth) {
    const HoistArr *h = spec_hoist_of(c->spec, e->as.index.table);
    if (h && h->akind == (ints ? 2 : 1)) {
        const char *aty = ints ? "$I64Arr" : "$FArr";
        const char *aloc = ints ? "$hia" : "$hfa";
        const Expr *ke = e->as.index.key;
        char ab[32];
        snprintf(ab, sizeof ab, "(local.get %s%d)", aloc, h->slot);
        if (h->min_alen > 0 && ke->kind == EXPR_INT && ke->as.i_val >= 1 && ke->as.i_val <= h->min_alen) {
            char ib[32];
            snprintf(ib, sizeof ib, "(i32.const %d)", (int)(ke->as.i_val - 1));
            if (c->check) {
                emit_linef(c, depth, "(block (result %s)\n", ints ? "i64" : "f64");
                emit_line(c, depth + 1, "(local.set $ix_t\n");
                emit_expr(c, e->as.index.table, depth + 2);
                emit_line(c, depth + 1, ")\n");
                pc_hoist_check(c, h->akind, "(local.get $ix_t)", ab, ib, e->line, depth + 1);
                if (ints) emit_linef(c, depth + 1, "(array.get %s %s %s)\n", aty, ab, ib);
                else emit_hoisted_fread(c, h, ab, ib, lenient, label, depth + 1);
                emit_line(c, depth, ")\n");
            } else if (ints) {
                emit_linef(c, depth, "(array.get %s %s %s)\n", aty, ab, ib);
            } else {
                emit_hoisted_fread(c, h, ab, ib, lenient, label, depth);
            }
            return;
        }
        if (h->counter_ok && ke->kind == EXPR_VAR && ke->as.var.kind == VAR_LOCAL &&
            ke->as.var.idx == h->counter_slot) {
            if (c->check) {
                emit_linef(c, depth, "(block (result %s)\n", ints ? "i64" : "f64");
                emit_line(c, depth + 1, "(local.set $ix_t\n");
                emit_expr(c, e->as.index.table, depth + 2);
                emit_line(c, depth + 1, ")\n");
                emit_linef(c, depth + 1, "(local.set $ix_i (i32.wrap_i64 (i64.sub (local.get $L%d) (i64.const 1))))\n",
                           h->counter_slot);
                pc_hoist_check(c, h->akind, "(local.get $ix_t)", ab, "(local.get $ix_i)", e->line, depth + 1);
                if (ints) emit_linef(c, depth + 1, "(array.get %s %s (local.get $ix_i))\n", aty, ab);
                else emit_hoisted_fread(c, h, ab, "(local.get $ix_i)", lenient, label, depth + 1);
                emit_line(c, depth, ")\n");
            } else {
                char ib[96];
                snprintf(ib, sizeof ib, "(i32.wrap_i64 (i64.sub (local.get $L%d) (i64.const 1)))", h->counter_slot);
                if (ints) emit_linef(c, depth, "(array.get %s %s %s)\n", aty, ab, ib);
                else emit_hoisted_fread(c, h, ab, ib, lenient, label, depth);
            }
            return;
        }
        int n = c->next_label++;
        emit_linef(c, depth, "(block $spd%d (result %s)\n", n, ints ? "i64" : "f64");
        if (codegen_spec_fail > 0) emit_linef(c, depth + 1, "(br_if $sr_%d (call $spec_inject))\n", label);
        emit_int_expr(c, ke, depth + 1);
        emit_line(c, depth + 1, "local.set $ix_k\n");
        emit_linef(c, depth + 1,
                   "(br_if $sr_%d (i64.ge_u (i64.sub (local.get $ix_k) (i64.const 1))"
                   " (i64.extend_i32_u (local.get $hal%d))))\n",
                   label, h->slot);
        emit_line(c, depth + 1, "(local.set $ix_i (i32.wrap_i64 (i64.sub (local.get $ix_k) (i64.const 1))))\n");
        if (c->check) {
            emit_line(c, depth + 1, "(local.set $ix_t\n");
            emit_expr(c, e->as.index.table, depth + 2);
            emit_line(c, depth + 1, ")\n");
            pc_hoist_check(c, h->akind, "(local.get $ix_t)", ab, "(local.get $ix_i)", e->line, depth + 1);
        }
        if (ints) emit_linef(c, depth + 1, "(array.get %s %s (local.get $ix_i))\n", aty, ab);
        else emit_hoisted_fread(c, h, ab, "(local.get $ix_i)", lenient, label, depth + 1);
        emit_line(c, depth, ")\n");
        return;
    }
    if (h && ints && h->akind == 4) {
        const Expr *ke = e->as.index.key;
        int n = c->next_label++;
        char tabb[32], ib[64];
        snprintf(tabb, sizeof tabb, "(local.get $hta%d)", h->slot);
        emit_linef(c, depth, "(block $spd%d (result i64)\n", n);
        if (codegen_spec_fail > 0) emit_linef(c, depth + 1, "(br_if $sr_%d (call $spec_inject))\n", label);
        if (h->min_alen > 0 && ke->kind == EXPR_INT && ke->as.i_val >= 1 && ke->as.i_val <= h->min_alen) {
            snprintf(ib, sizeof ib, "(i32.const %d)", (int)(ke->as.i_val - 1));
        } else if (h->counter_ok && ke->kind == EXPR_VAR && ke->as.var.kind == VAR_LOCAL &&
                   ke->as.var.idx == h->counter_slot) {
            emit_linef(c, depth + 1, "(local.set $ix_i (i32.wrap_i64 (i64.sub (local.get $L%d) (i64.const 1))))\n",
                       h->counter_slot);
            snprintf(ib, sizeof ib, "(local.get $ix_i)");
        } else {
            emit_int_expr(c, ke, depth + 1);
            emit_line(c, depth + 1, "local.set $ix_k\n");
            emit_linef(c, depth + 1,
                       "(br_if $sr_%d (i64.ge_u (i64.sub (local.get $ix_k) (i64.const 1))"
                       " (i64.extend_i32_u (local.get $hal%d))))\n",
                       label, h->slot);
            emit_line(c, depth + 1, "(local.set $ix_i (i32.wrap_i64 (i64.sub (local.get $ix_k) (i64.const 1))))\n");
            snprintf(ib, sizeof ib, "(local.get $ix_i)");
        }
        if (c->check) {
            emit_line(c, depth + 1, "(local.set $ix_t\n");
            emit_expr(c, e->as.index.table, depth + 2);
            emit_line(c, depth + 1, ")\n");
            pc_hoist_check(c, h->akind, "(local.get $ix_t)", tabb, ib, e->line, depth + 1);
        }
        emit_linef(c, depth + 1, "(local.set $ix_v (array.get $TArr %s %s))\n", tabb, ib);
        emit_line(c, depth + 1, "(if (ref.test (ref i31) (local.get $ix_v))\n");
        emit_linef(c, depth + 2,
                   "(then (br $spd%d (i64.extend_i32_s (i31.get_s (ref.cast (ref i31) (local.get $ix_v)))))))\n", n);
        emit_line(c, depth + 1, "(if (ref.test (ref $LuaInt) (local.get $ix_v))\n");
        emit_linef(c, depth + 2, "(then (br $spd%d (struct.get $LuaInt $v (ref.cast (ref $LuaInt) (local.get $ix_v))))))\n",
                   n);
        emit_linef(c, depth + 1, "(br $sr_%d))\n", label);
        return;
    }
    int n = c->next_label++;
    emit_linef(c, depth, "(block $spd%d (result %s)\n", n, ints ? "i64" : "f64");
    if (codegen_spec_fail > 0) emit_linef(c, depth + 1, "(br_if $sr_%d (call $spec_inject))\n", label);
    emit_expr(c, e->as.index.table, depth + 1);
    emit_int_expr(c, e->as.index.key, depth + 1);
    emit_line(c, depth + 1, "local.set $ix_k\n");
    emit_line(c, depth + 1, "local.set $ix_t\n");
    emit_linef(c, depth + 1, "(br_if $sr_%d (i32.eqz (ref.test (ref $LuaTable) (local.get $ix_t))))\n", label);
    emit_line(c, depth + 1, "(local.set $ix_tt (ref.cast (ref $LuaTable) (local.get $ix_t)))\n");
    emit_linef(c, depth + 1,
               "(br_if $sr_%d (i64.ge_u (i64.sub (local.get $ix_k) (i64.const 1))"
               " (i64.extend_i32_u (struct.get $LuaTable $alen (local.get $ix_tt)))))\n",
               label);
    emit_line(c, depth + 1, "(local.set $ix_i (i32.wrap_i64 (i64.sub (local.get $ix_k) (i64.const 1))))\n");
    if (ints) {
        emit_line(c, depth + 1, "(if (i32.eq (struct.get $LuaTable $akind (local.get $ix_tt)) (i32.const 2))\n");
        emit_linef(c, depth + 2,
                   "(then (br $spd%d (array.get $I64Arr"
                   " (ref.as_non_null (struct.get $LuaTable $iarr (local.get $ix_tt))) (local.get $ix_i)))))\n",
                   n);
        /* an integer tagged in a float part (note 31) */
        emit_line(c, depth + 1, "(if (i32.eq (struct.get $LuaTable $akind (local.get $ix_tt)) (i32.const 1))\n");
        emit_line(c, depth + 2,
                  "(then (local.set $ix_f (array.get $FArr"
                  " (ref.as_non_null (struct.get $LuaTable $farr (local.get $ix_tt))) (local.get $ix_i)))\n");
        emit_linef(c, depth + 3, "(br_if $sr_%d (i32.eqz (call $ftag_is (local.get $ix_f))))\n", label);
        emit_linef(c, depth + 3, "(br $spd%d (call $ftag_dec (local.get $ix_f)))))\n", n);
        emit_linef(c, depth + 1, "(br_if $sr_%d (struct.get $LuaTable $akind (local.get $ix_tt)))\n", label);
        emit_line(c, depth + 1,
                  "(local.set $ix_v (array.get $TArr (ref.as_non_null (struct.get $LuaTable $arr (local.get $ix_tt)))"
                  " (local.get $ix_i)))\n");
        emit_line(c, depth + 1, "(if (ref.test (ref i31) (local.get $ix_v))\n");
        emit_linef(c, depth + 2,
                   "(then (br $spd%d (i64.extend_i32_s (i31.get_s (ref.cast (ref i31) (local.get $ix_v)))))))\n", n);
        emit_linef(c, depth + 1, "(br_if $sr_%d (i32.eqz (ref.test (ref $LuaInt) (local.get $ix_v))))\n", label);
        emit_line(c, depth + 1, "(struct.get $LuaInt $v (ref.cast (ref $LuaInt) (local.get $ix_v))))\n");
    } else {
        emit_line(c, depth + 1, "(if (i32.eq (struct.get $LuaTable $akind (local.get $ix_tt)) (i32.const 1))\n");
        emit_line(c, depth + 2,
                  "(then (local.set $ix_f (array.get $FArr"
                  " (ref.as_non_null (struct.get $LuaTable $farr (local.get $ix_tt))) (local.get $ix_i)))\n");
        emit_linef(c, depth + 3, "(drop (br_if $spd%d (local.get $ix_f) (f64.eq (local.get $ix_f) (local.get $ix_f))))\n",
                   n);
        if (lenient) emit_linef(c, depth + 3, "(br $spd%d (call $fslot_num (local.get $ix_f)))))\n", n);
        else
            emit_linef(c, depth + 3, "(br_if $sr_%d (call $ftag_is (local.get $ix_f))) (br $spd%d (local.get $ix_f))))\n",
                       label, n);
        if (lenient) {
            emit_line(c, depth + 1, "(if (i32.eq (struct.get $LuaTable $akind (local.get $ix_tt)) (i32.const 2))\n");
            emit_line(c, depth + 2,
                      "(then (local.set $ix_k (array.get $I64Arr"
                      " (ref.as_non_null (struct.get $LuaTable $iarr (local.get $ix_tt))) (local.get $ix_i)))\n");
            emit_linef(c, depth + 3,
                       "(br_if $sr_%d (i64.gt_u (i64.add (local.get $ix_k) (i64.const 9007199254740992))"
                       " (i64.const 18014398509481984)))\n",
                       label);
            emit_linef(c, depth + 3, "(br $spd%d (f64.convert_i64_s (local.get $ix_k)))))\n", n);
        }
        emit_linef(c, depth + 1, "(br_if $sr_%d (struct.get $LuaTable $akind (local.get $ix_tt)))\n", label);
        emit_line(c, depth + 1,
                  "(local.set $ix_v (array.get $TArr (ref.as_non_null (struct.get $LuaTable $arr (local.get $ix_tt)))"
                  " (local.get $ix_i)))\n");
        emit_line(c, depth + 1, "(if (ref.test (ref $FMark) (local.get $ix_v))\n");
        emit_linef(c, depth + 2,
                   "(then (br $spd%d (array.get $FArr"
                   " (ref.as_non_null (struct.get $LuaTable $farr (local.get $ix_tt))) (local.get $ix_i)))))\n",
                   n);
        if (lenient) {
            emit_line(c, depth + 1, "(if (ref.test (ref i31) (local.get $ix_v))\n");
            emit_linef(c, depth + 2,
                       "(then (br $spd%d (f64.convert_i32_s (i31.get_s (ref.cast (ref i31) (local.get $ix_v)))))))\n",
                       n);
            emit_line(c, depth + 1, "(call $spec_fl_slow (local.get $ix_t) (local.get $ix_k) (local.get $ix_v))\n");
            emit_line(c, depth + 1, "i32.eqz\n");
            emit_linef(c, depth + 1, "br_if $sr_%d)\n", label);
        } else {
            emit_linef(c, depth + 1, "(br_if $sr_%d (i32.eqz (call $spec_norm (local.get $ix_t) (local.get $ix_k))))\n",
                       label);
            emit_line(c, depth + 1,
                      "(array.get $FArr (ref.as_non_null (struct.get $LuaTable $farr (local.get $ix_tt)))"
                      " (local.get $ix_i)))\n");
        }
    }
}

static void emit_spec_field_check(CG *c, const Expr *tab, int flay, int fslot, int label, int depth) {
    if (codegen_spec_fail > 0) emit_linef(c, depth, "(br_if $sr_%d (call $spec_inject))\n", label);
    int ol = -1, os = -1;
    if (tab->kind == EXPR_INDEX && layout_read(c, tab, &ol, &os) == LK_ANY) {
        emit_line(c, depth, "(local.set $ix_t\n");
        emit_expr(c, tab->as.index.table, depth + 1);
        emit_line(c, depth, ")\n");
        emit_linef(c, depth, "(br_if $sr_%d (i32.eqz (ref.test (ref $Lay%d) (local.get $ix_t))))\n", label, ol);
        emit_linef(c, depth, "(local.set $ix_t (struct.get $Lay%d $f%d (ref.cast (ref $Lay%d) (local.get $ix_t))))\n",
                   ol, os, ol);
    } else {
        emit_line(c, depth, "(local.set $ix_t\n");
        emit_expr(c, tab, depth + 1);
        emit_line(c, depth, ")\n");
    }
    emit_linef(c, depth, "(br_if $sr_%d (i32.eqz (ref.test (ref $Lay%d) (local.get $ix_t))))\n", label, flay);
    emit_linef(c, depth,
               "(br_if $sr_%d (i32.eqz (struct.get $Lay%d $k%d (ref.cast (ref $Lay%d) (local.get $ix_t)))))\n", label,
               flay, fslot, flay);
}

void emit_spec_read(CG *c, const Expr *e, int depth) {
    SpecLoop *sp = c->spec;
    int i = 0;
    while (sp->reads[i] != e) i++;
    if (sp->is_field[i]) {
        if (sp->hoist[i] && sp->hoisted) {
            emit_layout_read_typed(c, e, depth);
            return;
        }
        int flay = sp->flay[i], fslot = sp->fslot[i];
        ex_index(c, e, IDX_CONST);
        emit_line(c, depth, "(block (result f64)\n");
        if (sp->lenient[i]) {
            if (codegen_spec_fail > 0) emit_linef(c, depth + 1, "(br_if $sr_%d (call $spec_inject))\n", sp->label);
            emit_line(c, depth + 1, "(local.set $ix_t\n");
            emit_expr(c, e->as.index.table, depth + 2);
            emit_line(c, depth + 1, ")\n");
            emit_linef(c, depth + 1, "(br_if $sr_%d (i32.eqz (ref.test (ref $Lay%d) (local.get $ix_t))))\n", sp->label,
                       flay);
            emit_linef(c, depth + 1, "(if (result f64) (struct.get $Lay%d $k%d (ref.cast (ref $Lay%d) (local.get $ix_t)))\n",
                       flay, fslot, flay);
            emit_linef(c, depth + 2, "(then (f64.reinterpret_i64 (struct.get $Lay%d $f%d (ref.cast (ref $Lay%d) (local.get $ix_t)))))\n",
                       flay, fslot, flay);
            emit_linef(c, depth + 2, "(else (local.set $ix_k (struct.get $Lay%d $f%d (ref.cast (ref $Lay%d) (local.get $ix_t))))\n",
                       flay, fslot, flay);
            emit_linef(c, depth + 3,
                       "(br_if $sr_%d (i64.gt_u (i64.add (local.get $ix_k) (i64.const 9007199254740992))"
                       " (i64.const 18014398509481984)))\n",
                       sp->label);
            emit_line(c, depth + 3, "(f64.convert_i64_s (local.get $ix_k)))))\n");
        } else {
            emit_spec_field_check(c, e->as.index.table, flay, fslot, sp->label, depth + 1);
            emit_linef(c, depth + 1, "(f64.reinterpret_i64 (struct.get $Lay%d $f%d (ref.cast (ref $Lay%d) (local.get $ix_t)))))\n",
                       flay, fslot, flay);
        }
        return;
    }
    int ints = sp->kind[i] == FV_INT;
    const char *fam = ints ? "i" : sp->lenient[i] ? "fl"
                                                  : "f";    /* $spec_<fam>... */
    if (sp->hoist[i] && sp->hoisted && sp->cache[i] >= 0) { /* fetched there */
        if (c->check) {                                     /* still that element? */
            emit_linef(c, depth, "(call $pc_spec_%s_cached\n", fam);
            emit_expr(c, e->as.index.table, depth + 1);
            emit_int_expr(c, e->as.index.key, depth + 1);
            emit_linef(c, depth + 1, "(local.get $sv%s%d)\n", ints ? "i" : "f", sp->cache[i]);
            pc_spec_cached_close(c, e->line, fam, ints, depth + 1);
        } else {
            emit_linef(c, depth, "(local.get $sv%s%d)\n", ints ? "i" : "f", sp->cache[i]);
        }
        return;
    }
    if (sp->hoist[i] && sp->hoisted) { /* checked at the boundary */
        if (c->check) emit_linef(c, depth, "(call $pc_spec_%s_get\n", fam);
        else emit_linef(c, depth, "(call $spec_%s_get\n", fam);
        emit_expr(c, e->as.index.table, depth + 1);
        emit_int_expr(c, e->as.index.key, depth + 1);
        if (c->check) pc_spec_close(c, e->line, fam, ints, depth + 1);
        else emit_line(c, depth, ")\n");
        return;
    }
    emit_spec_probe(c, e, ints, sp->lenient[i], sp->label, depth);
}

int emit_hoist_any_read(CG *c, const Expr *e, int depth) {
    if (!c->spec || e->kind != EXPR_INDEX) return 0;
    const HoistArr *h = spec_hoist_of(c->spec, e->as.index.table);
    if (!h || h->akind != 5) return 0;
    int n = c->next_label++;
    char tabb[32];
    snprintf(tabb, sizeof tabb, "(local.get $hta%d)", h->slot);
    emit_linef(c, depth, "(block $hd%d (result anyref)\n", n);
    emit_int_expr(c, e->as.index.key, depth + 1);
    emit_line(c, depth + 1, "local.set $ix_k\n");
    emit_linef(c, depth + 1,
               "(if (i64.lt_u (i64.sub (local.get $ix_k) (i64.const 1)) (i64.extend_i32_u (local.get $hal%d)))\n",
               h->slot);
    emit_line(c, depth + 2, "(then\n");
    emit_line(c, depth + 3, "(local.set $ix_i (i32.wrap_i64 (i64.sub (local.get $ix_k) (i64.const 1))))\n");
    if (c->check) {
        emit_line(c, depth + 3, "(local.set $ix_t\n");
        emit_expr(c, e->as.index.table, depth + 4);
        emit_line(c, depth + 3, ")\n");
        pc_hoist_check(c, 5, "(local.get $ix_t)", tabb, "(local.get $ix_i)", e->line, depth + 3);
    }
    emit_linef(c, depth + 3, "(local.set $ix_v (array.get $TArr %s (local.get $ix_i)))\n", tabb);
    emit_line(c, depth + 3, "(if (i32.eqz (i32.or (ref.is_null (local.get $ix_v)) (ref.test (ref $FMark) (local.get $ix_v))))\n");
    emit_linef(c, depth + 4, "(then (br $hd%d (local.get $ix_v))))))\n", n);
    emit_line(c, depth + 1, "(call $lua_index_ik\n");
    emit_expr(c, e->as.index.table, depth + 2);
    emit_linef(c, depth + 2, "(local.get $ix_k) (i32.const %d)))\n", e->line);
    return 1;
}

static int spec_same_tab(const CG *c, const Expr *a, const Expr *b) {
    if (a == b) return 1;
    if (!a || !b || a->kind != b->kind) return 0;
    if (a->kind == EXPR_VAR) return a->as.var.kind == b->as.var.kind && a->as.var.idx == b->as.var.idx;
    if (a->kind == EXPR_INDEX) {
        int al, as, bl, bs;
        return spec_same_tab(c, a->as.index.table, b->as.index.table) && layout_read(c, a, &al, &as) == LK_ANY &&
               layout_read(c, b, &bl, &bs) == LK_ANY && al == bl && as == bs;
    }
    return 0;
}

/* At the boundary: check every read past it (fetching it, when cached). */
static void emit_spec_boundary(CG *c, int depth) {
    SpecLoop *sp = c->spec;
    for (int i = 0; i < sp->n_reads; i++) {
        if (!sp->hoist[i]) continue;
        if (sp->is_field[i]) {
            const Expr *ct = sp->check_tab[i] ? sp->check_tab[i] : sp->reads[i]->as.index.table;
            int dup = 0;
            for (int j = 0; j < i && !dup; j++)
                if (sp->hoist[j] && sp->is_field[j] && sp->flay[j] == sp->flay[i] && sp->fslot[j] == sp->fslot[i]) {
                    const Expr *pt = sp->check_tab[j] ? sp->check_tab[j] : sp->reads[j]->as.index.table;
                    dup = spec_same_tab(c, pt, ct);
                }
            if (!dup) emit_spec_field_check(c, ct, sp->flay[i], sp->fslot[i], sp->label, depth);
            continue;
        }
        const char *fam = sp->kind[i] == FV_INT ? "i" : sp->lenient[i] ? "fl"
                                                                       : "f";
        if (sp->cache[i] >= 0) {
            int ints = sp->kind[i] == FV_INT;
            emit_linef(c, depth, "(local.set $sv%s%d\n", ints ? "i" : "f", sp->cache[i]);
            emit_spec_probe(c, sp->reads[i], ints, sp->lenient[i], sp->label, depth + 1);
            emit_line(c, depth, ")\n");
            continue;
        }
        emit_linef(c, depth, "(br_if $sr_%d (i32.eqz (call $spec_%s_ok\n", sp->label, fam);
        emit_expr(c, sp->reads[i]->as.index.table, depth + 1);
        emit_int_expr(c, sp->reads[i]->as.index.key, depth + 1);
        emit_line(c, depth, ")))\n");
    }
    sp->hoisted = 1;
}

/* ----- loop-invariant & per-iteration dense-array hoisting (note 27) ----- */
typedef struct {
    VarKind vkind;
    int vidx;
    int akind; /* 1 float, 2 int, -1 conflict */
    int dense; /* layout_elems_dense: 1 pure/prom float, 2 pure int, 3 unprom mixed */
    int per_iter;
    const Stmt *decl;
    const Expr *sample;
    int count;
    int reads;
    int stores;
    int all_const;
    int max_const;
    int all_counter;
    int has_dyn_store;
    int alive;
} HoistCand;

typedef struct {
    CG *c;
    HoistCand *cs;
    int n;
    int cap;
    int counter_slot;
    int step_sign;
} HoistScan;

static int hc_find(HoistScan *hs, VarKind vk, int vi) {
    for (int i = 0; i < hs->n; i++)
        if (hs->cs[i].vkind == vk && hs->cs[i].vidx == vi) return i;
    return -1;
}

static void hc_add(HoistScan *hs, const Expr *tab, int akind) {
    if (!tab || tab->kind != EXPR_VAR) return;
    VarKind vk = tab->as.var.kind;
    int vi = tab->as.var.idx;
    if (vk != VAR_LOCAL && vk != VAR_UPVAL) return;
    if (vk == VAR_LOCAL && (slot_is_int(hs->c, vi) || slot_is_float(hs->c, vi) || slot_is_maybe(hs->c, vi))) return;
    int d = layout_elems_dense(hs->c, tab);
    if (akind == 5) {
        if (d != 0) return;
        if (hc_find(hs, vk, vi) >= 0) return;
    } else {
        if (akind == 1 ? (d != 1 && d != 3) : (d != 2 && d != 4)) return;
        int i = hc_find(hs, vk, vi);
        if (i >= 0) {
            if (hs->cs[i].akind != akind) hs->cs[i].akind = -1;
            return;
        }
    }
    if (hs->n == hs->cap) {
        hs->cap = hs->cap ? hs->cap * 2 : 16;
        hs->cs = xrealloc(hs->cs, sizeof(HoistCand) * (size_t)hs->cap);
    }
    hs->cs[hs->n++] = (HoistCand){
        .vkind = vk, .vidx = vi, .akind = akind, .dense = d, .sample = tab, .all_const = 1, .all_counter = 1, .alive = 1};
}

static void hc_collect_any_expr(const Expr *e, void *ctx) {
    HoistScan *hs = ctx;
    if (e->kind == EXPR_INDEX && e->as.index.key->kind != EXPR_STRING && expr_is_int(hs->c, e->as.index.key))
        hc_add(hs, e->as.index.table, 5);
    if (e->kind != EXPR_FUNCTION) for_each_subexpr(e, hc_collect_any_expr, ctx);
}
static void hc_collect_any_stmt(const Stmt *s, void *ctx) { for_each_own_expr(s, hc_collect_any_expr, ctx); }

static void hc_collect_stores(const Stmt *s, void *ctx) {
    HoistScan *hs = ctx;
    if (s->kind != STMT_ASSIGN) return;
    int n = s->as.assign.n_targets;
    for (int i = 0; i < n; i++) {
        const AssignTarget *t = &s->as.assign.targets[i];
        if (t->kind != TGT_INDEX || t->as.index.key->kind == EXPR_STRING) continue;
        if (!expr_is_int(hs->c, t->as.index.key)) continue;
        int single = i < s->as.assign.n_values &&
                     !(i + 1 == s->as.assign.n_values && is_multival_tail(s->as.assign.values[i]));
        if (!single) continue;
        const Expr *v = s->as.assign.values[i];
        if (expr_is_float(hs->c, v) || (layout_array_promote_float(hs->c, t->as.index.table) && expr_is_int(hs->c, v)))
            hc_add(hs, t->as.index.table, 1);
        else if (expr_is_int(hs->c, v)) hc_add(hs, t->as.index.table, 2);
    }
}

static void hc_kill_assigned(const Stmt *s, void *ctx) {
    HoistScan *hs = ctx;
    if (s->kind != STMT_ASSIGN) return;
    for (int i = 0; i < s->as.assign.n_targets; i++) {
        const AssignTarget *t = &s->as.assign.targets[i];
        if (t->kind != TGT_VAR) continue;
        int k = hc_find(hs, t->as.var.kind, t->as.var.idx);
        if (k >= 0) hs->cs[k].alive = 0;
    }
}

typedef struct {
    HoistScan *hs;
    int in_nested;
} HoistCheckCtx;

static void hc_check_stores_block(const Block *b, void *ctx);
static void hc_check_stores_stmt(const Stmt *s, HoistCheckCtx *hc) {
    HoistScan *hs = hc->hs;
    if (s->kind == STMT_ASSIGN) {
        int n = s->as.assign.n_targets;
        for (int i = 0; i < n; i++) {
            const AssignTarget *t = &s->as.assign.targets[i];
            if (t->kind != TGT_INDEX || t->as.index.key->kind == EXPR_STRING) continue;
            const Expr *u = t->as.index.table, *k = t->as.index.key;
            int single = i < s->as.assign.n_values &&
                         !(i + 1 == s->as.assign.n_values && is_multival_tail(s->as.assign.values[i]));
            const Expr *v = single ? s->as.assign.values[i] : NULL;
            int hu = (u->kind == EXPR_VAR) ? hc_find(hs, u->as.var.kind, u->as.var.idx) : -1;
            if (hu >= 0 && !hs->cs[hu].alive) hu = -1;
            for (int ci = 0; ci < hs->n; ci++) {
                HoistCand *h = &hs->cs[ci];
                if (!h->alive) continue;
                if (!layout_may_alias(hs->c, u, h->sample)) continue;
                if (h->akind == 5) {
                    h->alive = 0;
                    continue;
                }
                if (hu != ci) {
                    /* An aliasing store inside a nested loop (e.g. bj[4] = ... in
                     * nbody_arr) keeps an AK_FLOAT hoist alive with dynamic $hal
                     * checks: the nested loop's fast path preserves AK_FLOAT, and
                     * any non-hoisted / OOB / fallback path invalidates $hal = 0. */
                    if (hc->in_nested && h->akind == 1) h->has_dyn_store = 1;
                    else h->alive = 0;
                    continue;
                }
                if (!expr_is_int(hs->c, k) || !v) {
                    h->alive = 0;
                    continue;
                }
                int ok = 0;
                if (h->akind == 1)
                    ok = expr_is_float(hs->c, v) || (layout_array_promote_float(hs->c, u) && expr_is_int(hs->c, v)) ||
                         (h->dense == 3 && store_value_lowers(hs->c, v, 1));
                else if (h->akind == 2) {
                    if (expr_is_int(hs->c, v)) ok = 1;
                    else if (v->kind == EXPR_INDEX && expr_is_int(hs->c, v->as.index.key) &&
                             v->as.index.table->kind == EXPR_VAR) {
                        int h2 = hc_find(hs, v->as.index.table->as.var.kind, v->as.index.table->as.var.idx);
                        if (h2 >= 0 && hs->cs[h2].alive && hs->cs[h2].akind == 2) ok = 1;
                    }
                }
                if (!ok) h->alive = 0;
            }
        }
    }
    int is_loop = s->kind == STMT_WHILE || s->kind == STMT_REPEAT || s->kind == STMT_FOR_NUM || s->kind == STMT_FOR_GEN;
    int prev = hc->in_nested;
    if (is_loop) hc->in_nested = 1;
    for_each_nested_block(s, hc_check_stores_block, hc);
    hc->in_nested = prev;
}
static void hc_check_stores_block(const Block *b, void *ctx) {
    for (size_t i = 0; i < b->count; i++) hc_check_stores_stmt(b->items[i], ctx);
}

static void hc_note_access(HoistScan *hs, const Expr *tab, const Expr *key, int is_store, const Expr *val) {
    if (!tab || tab->kind != EXPR_VAR || key->kind == EXPR_STRING) return;
    int ci = hc_find(hs, tab->as.var.kind, tab->as.var.idx);
    if (ci < 0 || !hs->cs[ci].alive) return;
    HoistCand *h = &hs->cs[ci];
    h->count++;
    if (is_store) h->stores++;
    else h->reads++;
    int is_const = key->kind == EXPR_INT && key->as.i_val >= 1 && key->as.i_val <= 1024;
    int is_cnt = hs->counter_slot >= 0 && hs->step_sign != 0 && !h->per_iter && key->kind == EXPR_VAR &&
                 key->as.var.kind == VAR_LOCAL && key->as.var.idx == hs->counter_slot;
    if (is_const) {
        if ((int)key->as.i_val > h->max_const) h->max_const = (int)key->as.i_val;
    } else h->all_const = 0;
    if (!is_cnt) h->all_counter = 0;
    if (is_store) {
        int val_static = h->akind == 1
                             ? (val && (expr_is_float(hs->c, val) ||
                                        (layout_array_promote_float(hs->c, tab) && expr_is_int(hs->c, val))))
                             : (val && expr_is_int(hs->c, val));
        if ((!is_const && !is_cnt) || !val_static) h->has_dyn_store = 1;
    }
}

static void hc_scan_expr(const Expr *e, void *ctx) {
    HoistScan *hs = ctx;
    if (e->kind == EXPR_INDEX) hc_note_access(hs, e->as.index.table, e->as.index.key, 0, NULL);
    if (e->kind != EXPR_FUNCTION) for_each_subexpr(e, hc_scan_expr, ctx);
}

static void hc_scan_stmt(const Stmt *s, void *ctx) {
    HoistScan *hs = ctx;
    if (s->kind == STMT_ASSIGN) {
        for (int i = 0; i < s->as.assign.n_targets; i++) {
            const AssignTarget *t = &s->as.assign.targets[i];
            if (t->kind == TGT_INDEX) {
                int single = i < s->as.assign.n_values &&
                             !(i + 1 == s->as.assign.n_values && is_multival_tail(s->as.assign.values[i]));
                hc_note_access(hs, t->as.index.table, t->as.index.key, 1, single ? s->as.assign.values[i] : NULL);
            }
        }
    }
    for_each_own_expr(s, hc_scan_expr, ctx);
}

static void spec_build_hoists(CG *c, const Stmt *loop, const unsigned char *decl, SpecLoop *sp,
                              const SpecLoop *prev_sp) {
    sp->n_hoists = 0;
    sp->counter_slot = loop->kind == STMT_FOR_NUM ? loop->as.for_num.local_idx : -1;
    int next_slot = 0;
    if (prev_sp) {
        for (int i = 0; i < prev_sp->n_hoists && sp->n_hoists < HOIST_MAX; i++) {
            if (prev_sp->hoists[i].slot + 1 > next_slot) next_slot = prev_sp->hoists[i].slot + 1;
            if (!prev_sp->hoists[i].active) continue;
            HoistArr ha = prev_sp->hoists[i];
            ha.inherited = 1;
            sp->hoists[sp->n_hoists++] = ha;
        }
    }
    if (c->n_hoist_locals <= next_slot) return;
    int step_sign = 0;
    if (loop->kind == STMT_FOR_NUM) {
        const Expr *st = loop->as.for_num.step;
        step_sign = !st ? 1 : (st->kind == EXPR_INT && st->as.i_val > 0) ? 1
                          : (st->kind == EXPR_INT && st->as.i_val < 0)   ? -1
                                                                         : 0;
    }
    HoistScan hs = {.c = c, .counter_slot = sp->counter_slot, .step_sign = step_sign};
    for (int r = 0; r < sp->n_reads; r++)
        hc_add(&hs, sp->reads[r]->as.index.table, sp->kind[r] == FV_INT ? 2 : 1);
    const Block *body = fv_body(loop);
    walk_stmts(body, hc_collect_stores, &hs);
    walk_stmts(body, hc_collect_any_stmt, &hs);
    if (!hs.n) return;
    walk_stmts(body, hc_kill_assigned, &hs);
    for (int i = 0; i < hs.n; i++) {
        HoistCand *h = &hs.cs[i];
        if (!h->alive || h->akind < 0) {
            h->alive = 0;
            continue;
        }
        if (spec_hoist_of(sp, h->sample)) {
            h->alive = 0;
            continue;
        }
        if (h->vkind == VAR_LOCAL && decl[h->vidx]) {
            if (h->akind == 5) {
                h->alive = 0;
                continue;
            }
            const Stmt *found = NULL;
            for (size_t si = 0; si < body->count; si++) {
                const Stmt *st = body->items[si];
                if (st == sp->boundary) break;
                if (st->kind == STMT_LOCAL && !st->as.local.attribs) {
                    for (int k = 0; k < st->as.local.n_names; k++)
                        if (st->as.local.local_idxs[k] == h->vidx) found = st;
                }
            }
            if (!found) h->alive = 0;
            else {
                h->per_iter = 1;
                h->decl = found;
            }
        }
    }
    /* Fixpoint stability check against all non-string table stores */
    for (int pass = 0; pass < hs.n; pass++) {
        int before = 0, after = 0;
        for (int i = 0; i < hs.n; i++) before += hs.cs[i].alive;
        HoistCheckCtx hcc = {.hs = &hs, .in_nested = 0};
        hc_check_stores_block(body, &hcc);
        for (int i = 0; i < hs.n; i++) after += hs.cs[i].alive;
        if (after == before) break;
    }
    walk_stmts(body, hc_scan_stmt, &hs);
    int limit = c->n_hoist_locals < HOIST_MAX ? c->n_hoist_locals : HOIST_MAX;
    for (int i = 0; i < hs.n && sp->n_hoists < HOIST_MAX && next_slot < limit; i++) {
        HoistCand *h = &hs.cs[i];
        if (!h->alive || h->count == 0) continue;
        if (h->per_iter && h->count < 2) continue;
        HoistArr ha = {
            .vkind = h->vkind,
            .vidx = h->vidx,
            .akind = h->akind,
            .per_iter = h->per_iter,
            .decl = h->decl,
            .sample = h->sample,
            .has_dyn_store = h->has_dyn_store,
            .slot = next_slot,
            .active = !h->per_iter,
        };
        if (!h->has_dyn_store) {
            if (h->all_const && h->max_const > 0) ha.min_alen = h->max_const;
            else if (h->all_counter && hs.counter_slot >= 0 && hs.step_sign != 0 && !h->per_iter) {
                ha.counter_ok = 1;
                ha.counter_slot = hs.counter_slot;
                ha.counter_sign = hs.step_sign;
            }
        }
        /* Write-only tables without static bounds (e.g. append-only stacks) don't pay off */
        if (h->reads == 0 && !ha.counter_ok && !ha.min_alen) continue;
        if (h->akind == 5) {
            if (h->stores > 0 || h->per_iter) continue;
            ha.min_alen = 0;
            ha.counter_ok = 0;
        }
        /* Unpromoted mixed int+float tables hoist as AK_FLOAT too: their
         * integers live tagged in the float part (design note 31). A store
         * that doesn't fit leaves the float part, so with stores every
         * access checks the hoisted bound. Int-only tables with nil stores
         * hoist as AK_MIXED ($hta, akind 4). */
        if (h->dense == 3 && !h->per_iter && !(h->stores == 0 && ha.counter_ok)) {
            ha.akind = 1;
            if (h->stores > 0) {
                ha.has_dyn_store = 1;
                ha.min_alen = 0;
                ha.counter_ok = 0;
            }
        } else if (h->dense == 4) {
            ha.akind = 4;
            if (h->stores > 0) {
                ha.has_dyn_store = 1;
                ha.min_alen = 0;
                ha.counter_ok = 0;
            }
        }
        if (ha.akind == 1) {
            ha.no_ints = layout_elems_float_only(c, h->sample);
            /* rehoisted every iteration: one check of the table's flag
             * beats one per element read */
            if (!ha.no_ints && ha.per_iter) ha.no_ints = ha.ftag_guard = 1;
        }
        next_slot++;
        sp->hoists[sp->n_hoists++] = ha;
    }
    free(hs.cs);
}

/* Every read of local `slot` in `e` is an operand that arithmetic converts
 * to a float anyway: of `/` or `^`, or of `+ - * % //` with a float other
 * operand (comparisons compare an integer exactly, so they don't count). */
typedef struct {
    CG *c;
    int slot, ok;
} ConvScan;
static int conv_is_slot(const Expr *e, int slot) {
    return e->kind == EXPR_VAR && e->as.var.kind == VAR_LOCAL && e->as.var.idx == slot;
}
/* A speculated read that converts an integer element because its other
 * operand is a float: when that operand is the converted local, both were
 * integers and Lua adds them as integers. */
static int conv_lenient_read(const CG *c, const Expr *e) {
    const SpecLoop *sp = c->spec;
    for (int i = 0; sp && i < sp->n_reads; i++)
        if (sp->reads[i] == e && sp->lenient[i]) return 1;
    return 0;
}
static void conv_scan(const Expr *e, void *ctx) {
    ConvScan *x = ctx;
    if (!x->ok) return;
    if (conv_is_slot(e, x->slot)) {
        x->ok = 0;
        return;
    }
    if (e->kind == EXPR_BINOP) {
        BinOp op = e->as.binop.op;
        const Expr *l = e->as.binop.lhs, *r = e->as.binop.rhs;
        int arith = op == BIN_ADD || op == BIN_SUB || op == BIN_MUL || op == BIN_MOD || op == BIN_FDIV;
        int any = op == BIN_DIV || op == BIN_POW;
        if (conv_is_slot(l, x->slot) || conv_is_slot(r, x->slot)) {
            const Expr *other = conv_is_slot(l, x->slot) ? r : l;
            if (conv_is_slot(other, x->slot) || conv_lenient_read(x->c, other) ||
                !(any || (arith && expr_is_float(x->c, other)))) {
                x->ok = 0;
                return;
            }
            conv_scan(other, ctx);
            return;
        }
    }
    for_each_subexpr(e, conv_scan, ctx);
}
/* The live-in float-view local an integer may enter the version of loop `s`
 * as: its body starts `a = <expr>` reading `a` only where arithmetic makes
 * a float of it, so converting on entry is the conversion Lua makes; -1 if
 * none. Its first statement is *first. */
static int fv_conv_slot(CG *c, const Stmt *s, const unsigned char *view, const unsigned char *decl,
                        const unsigned char *prev_fview, const Stmt **first) {
    const Block *body = fv_body(s);
    if (!body->count) return -1;
    const Stmt *f = body->items[0];
    if (f->kind != STMT_ASSIGN || f->as.assign.n_targets != 1 || f->as.assign.n_values != 1) return -1;
    const AssignTarget *t = &f->as.assign.targets[0];
    if (t->kind != TGT_VAR || t->as.var.kind != VAR_LOCAL) return -1;
    int slot = t->as.var.idx;
    if (slot < 0 || slot >= c->cur_n_locals || view[slot] != FV_FLOAT || decl[slot] || (prev_fview && prev_fview[slot]))
        return -1;
    if (c->cur_captured && c->cur_captured[slot]) return -1;
    ConvScan x = {c, slot, 1};
    conv_scan(f->as.assign.values[0], &x);
    if (!x.ok) return -1;
    *first = f;
    return slot;
}

static void emit_hoist_guard(CG *c, const HoistArr *h, int label, int counter_slot, int depth) {
    if (h->akind == 5) {
        emit_linef(c, depth, "(local.set $hal%d (i32.const 0))\n", h->slot);
        emit_line(c, depth, "(local.set $ix_t\n");
        emit_expr(c, h->sample, depth + 1);
        emit_line(c, depth, ")\n");
        emit_line(c, depth, "(if (ref.test (ref $LuaTable) (local.get $ix_t))\n");
        emit_line(c, depth + 1, "(then (local.set $ix_tt (ref.cast (ref $LuaTable) (local.get $ix_t)))\n");
        emit_line(c, depth + 2,
                  "(if (i32.and (i32.eqz (struct.get $LuaTable $akind (local.get $ix_tt)))"
                  " (i32.eqz (ref.is_null (struct.get $LuaTable $arr (local.get $ix_tt)))))\n");
        emit_linef(c, depth + 3,
                   "(then (local.set $hta%d (ref.as_non_null (struct.get $LuaTable $arr (local.get $ix_tt))))\n",
                   h->slot);
        emit_linef(c, depth + 4, "(local.set $hal%d (struct.get $LuaTable $alen (local.get $ix_tt)))))))\n", h->slot);
        return;
    }
    if (codegen_spec_fail > 0) emit_linef(c, depth, "(br_if $sr_%d (call $spec_inject))\n", label);
    emit_line(c, depth, "(local.set $ix_t\n");
    emit_expr(c, h->sample, depth + 1);
    emit_line(c, depth, ")\n");
    emit_linef(c, depth, "(br_if $sr_%d (i32.eqz (ref.test (ref $LuaTable) (local.get $ix_t))))\n", label);
    emit_line(c, depth, "(local.set $ix_tt (ref.cast (ref $LuaTable) (local.get $ix_t)))\n");
    if (h->akind == 1) {
        emit_line(c, depth, "(if (i32.ne (struct.get $LuaTable $akind (local.get $ix_tt)) (i32.const 1))\n");
        emit_linef(c, depth + 1,
                   "(then (br_if $sr_%d (i32.eqz (call $tab_try_promote_f (ref.as_non_null (local.get $ix_tt)))))))\n",
                   label);
        if (h->ftag_guard) {
            emit_line(c, depth, "(if (i32.eqz (ref.is_null (struct.get $LuaTable $iarr (local.get $ix_tt))))\n");
            emit_linef(c, depth + 1,
                       "(then (br_if $sr_%d (i32.eqz (call $tab_ftag_clear (ref.as_non_null (local.get $ix_tt)))))))\n",
                       label);
        }
        emit_linef(c, depth, "(local.set $hfa%d (ref.as_non_null (struct.get $LuaTable $farr (local.get $ix_tt))))\n",
                   h->slot);
    } else if (h->akind == 2) {
        emit_linef(c, depth, "(br_if $sr_%d (i32.ne (struct.get $LuaTable $akind (local.get $ix_tt)) (i32.const 2)))\n",
                   label);
        emit_linef(c, depth, "(local.set $hia%d (ref.as_non_null (struct.get $LuaTable $iarr (local.get $ix_tt))))\n",
                   h->slot);
    } else {
        emit_line(c, depth, "(if (i32.eq (struct.get $LuaTable $akind (local.get $ix_tt)) (i32.const 2))\n");
        emit_line(c, depth + 1, "(then (call $arr_demote_to_mixed (ref.as_non_null (local.get $ix_tt)))))\n");
        emit_linef(c, depth, "(br_if $sr_%d (struct.get $LuaTable $akind (local.get $ix_tt)))\n", label);
        emit_linef(c, depth, "(br_if $sr_%d (ref.is_null (struct.get $LuaTable $arr (local.get $ix_tt))))\n", label);
        emit_linef(c, depth, "(local.set $hta%d (ref.as_non_null (struct.get $LuaTable $arr (local.get $ix_tt))))\n",
                   h->slot);
    }
    emit_linef(c, depth, "(local.set $hal%d (struct.get $LuaTable $alen (local.get $ix_tt)))\n", h->slot);
    if (h->min_alen > 0)
        emit_linef(c, depth, "(br_if $sr_%d (i32.lt_u (local.get $hal%d) (i32.const %d)))\n", label, h->slot,
                   h->min_alen);
    if (h->counter_ok) {
        if (h->counter_sign > 0)
            emit_linef(c, depth,
                       "(br_if $sr_%d (i32.or (i64.lt_s (local.get $L%d) (i64.const 1))"
                       " (i64.gt_s (local.get $ifor_stop_%d) (i64.extend_i32_u (local.get $hal%d)))))\n",
                       label, counter_slot, c->for_depth, h->slot);
        else
            emit_linef(c, depth,
                       "(br_if $sr_%d (i32.or (i64.lt_s (local.get $ifor_stop_%d) (i64.const 1))"
                       " (i64.gt_s (local.get $L%d) (i64.extend_i32_u (local.get $hal%d)))))\n",
                       label, c->for_depth, counter_slot, h->slot);
    }
}

enum { FV_MAX = 64 };
/* A restartable version runs a loop's iterations generically after this
 * many of its speculated reads have failed (each one costs its iteration's
 * work done so far). */
enum { SPEC_RESTARTS = 8 };

/* Does `sp` speculate every LK_NUM read of `(lay, slot)` in `s`? If so, the
 * loop entry need not check the whole-program global `$lnum<lay>_<slot>`. */
typedef struct {
    CG *c;
    const SpecLoop *sp;
    int lay, slot, uncovered;
} SpecCover;
static void spec_cover_expr(const Expr *e, void *ctx) {
    SpecCover *x = ctx;
    if (x->uncovered) return;
    if (e->kind == EXPR_INDEX) {
        int fl = -1, fs = -1;
        if (layout_read(x->c, e, &fl, &fs) == LK_NUM && fl == x->lay && fs == x->slot) {
            int found = 0;
            for (int r = 0; r < x->sp->n_reads && !found; r++)
                found = x->sp->is_field[r] && x->sp->reads[r] == e;
            if (!found) {
                x->uncovered = 1;
                return;
            }
        }
    }
    if (e->kind != EXPR_FUNCTION) for_each_subexpr(e, spec_cover_expr, ctx);
}
static void spec_cover_stmt(const Stmt *s, void *ctx) { for_each_own_expr(s, spec_cover_expr, ctx); }
static int spec_covers_num(CG *c, const Stmt *loop, const SpecLoop *sp, int lay, int slot) {
    SpecCover x = {c, sp, lay, slot, 0};
    spec_cover_stmt(loop, &x);
    if (!x.uncovered) walk_stmts(fv_body(loop), spec_cover_stmt, &x);
    if (!x.uncovered && loop->kind == STMT_REPEAT) spec_cover_expr(loop->as.repeat.cond, &x);
    return !x.uncovered;
}

/* Emit loop `s` with a float version in front of it, through `plain` (the
 * loop's ordinary emitter); 0, emitting nothing, when it doesn't get one. */
static int emit_float_version(CG *c, const Stmt *s, int depth, void (*plain)(CG *, const Stmt *, int)) {
    if (!c->opt_int || !c->cur_is_maybe) return 0;
    if (c->fview && c->for_depth <= c->fv_for_depth) return 0;
    /* inside an outlined loop's function: a loop nested in it, which isn't
     * outlined in turn (the outlined loop resumes; its copies can't) */
    if (c->ol_active && (s == c->ol_loop || (codegen_loop_chunk > 0 && ol_nested_candidate(c, s)))) return 0;
    const unsigned char *prev_fview = c->fview;
    SpecLoop *prev_spec = c->spec;
    int prev_fv_fd = c->fv_for_depth;
    int prev_fv_abort = c->fv_abort;
    int nums[FV_MAX], n_stores = 0;
    const Expr *stores[FV_MAX];
    int n = layout_float_loop(c, s, nums, FV_MAX, stores, FV_MAX, &n_stores);
    if (n < 0) return 0;
    int nl = c->cur_n_locals;
    unsigned char *ref = xcalloc((size_t)nl + 1, 1), *decl = xcalloc((size_t)nl + 1, 1);
    FvScan sc = {c, ref, decl};
    fv_stmt(s, &sc);
    walk_stmts(fv_body(s), fv_stmt, &sc);
    unsigned char *refs = xcalloc((size_t)nl + 1, 1);
    memcpy(refs, ref, (size_t)nl);
    SpecLoop sp = {0};
    int can_spec = s->kind == STMT_WHILE || s->kind == STMT_REPEAT ||
                   (s->kind == STMT_FOR_NUM && slot_is_int(c, s->as.for_num.local_idx) &&
                    !(codegen_loop_chunk > 0 && ol_nested_candidate(c, s)));
    int spec = 0;
    unsigned char *view = ref;
    for (int i = 0; i < nl; i++)
        view[i] = (prev_fview && prev_fview[i]) ? prev_fview[i]
                  : refs[i]                     ? (layout_local_num(c, i) == 2 ? FV_INT : FV_FLOAT)
                                                : FV_NONE;
    for (int pass = 0; pass < 8; pass++) {
        c->fview = view;
        if (spec) spec_free(&sp);
        spec = can_spec && spec_build(c, s, decl, &sp);
        c->spec = spec ? &sp : NULL;
        FvKill k = {c, view, 1};
        while (k.dropped) {
            k.dropped = 0;
            fv_kill_stmt(s, &k);
            walk_stmts(fv_body(s), fv_kill_stmt, &k);
        }
        int keys = 1;
        for (int r = 0; spec && r < sp.n_reads; r++)
            if (!sp.is_field[r]) keys &= expr_is_int(c, sp.reads[r]->as.index.key);
        if (!keys) continue; /* a key the view dropped: find them again */
        if (!spec || spec_stores_ok(c, s, &sp)) break;
        /* without them, from the start */
        spec_free(&sp);
        spec = can_spec = 0;
        for (int i = 0; i < nl; i++)
            view[i] = (prev_fview && prev_fview[i]) ? prev_fview[i]
                      : refs[i]                     ? (layout_local_num(c, i) == 2 ? FV_INT : FV_FLOAT)
                                                    : FV_NONE;
        c->spec = NULL;
        FvKill k2 = {c, view, 1};
        while (k2.dropped) {
            k2.dropped = 0;
            fv_kill_stmt(s, &k2);
            walk_stmts(fv_body(s), fv_kill_stmt, &k2);
        }
        break;
    }
    if (spec) { /* still unsettled after the passes: no speculation */
        int keys = 1;
        for (int r = 0; r < sp.n_reads; r++)
            if (!sp.is_field[r]) keys &= expr_is_int(c, sp.reads[r]->as.index.key);
        if (!keys) {
            spec_free(&sp);
            c->fview = prev_fview;
            c->spec = prev_spec;
            free(refs);
            free(ref);
            free(decl);
            return 0;
        }
    }
    int weak = 0;
    if (s->kind != STMT_FOR_NUM) {
        /* A while/repeat does not increment for_depth so nested while/repeat
         * loops cannot nest their own float versions inside it. */
        unsigned char *nested = xcalloc((size_t)nl + 1, 1);
        FvScan nsc = {c, nested, xcalloc((size_t)nl + 1, 1)};
        for (size_t i = 0; i < fv_body(s)->count; i++)
            walk_stmts(&(Block){.items = (Stmt **)&fv_body(s)->items[i], .count = 1}, fv_nested_loops, &nsc);
        for (int i = 0; i < nl; i++) weak |= nested[i] && refs[i] && !view[i];
        free(nested);
        free(nsc.decl);
    }
    free(refs);
    int any = 0, ok = !weak;
    for (int i = 0; i < nl; i++) {
        if (prev_fview && prev_fview[i] && view[i] != prev_fview[i]) ok = 0;
        if (view[i] && (!prev_fview || !prev_fview[i])) any = 1;
    }
    for (int i = 0; i < n_stores && ok; i++) ok = expr_is_float(c, stores[i]);
    c->fview = prev_fview;
    c->spec = prev_spec;
    if (spec) {
        /* Drop global $lnum checks for any (lay, slot) whose reads in this
         * loop are all covered by per-iteration $k checks in `sp`. */
        int keep = 0;
        for (int i = 0; i < n; i++)
            if (!spec_covers_num(c, s, &sp, nums[i] >> 8, nums[i] & 255)) nums[keep++] = nums[i];
        n = keep;
    }
    if (!ok || (!any && (prev_fview || (n == 0 && !spec)))) {
        if (spec) spec_free(&sp);
        free(ref);
        free(decl);
        return 0;
    }
    /* The version, into a scratch buffer: anything it can't type as a
     * float gives it up. */
    WatBuilder scratch, *w = c->w;
    wat_init(&scratch);
    c->w = &scratch;
    c->fview = view;
    c->fv_abort = 0;
    c->fv_for_depth = c->for_depth;
    /* a numeric for with an integer counter (and no nested outlining) sets
     * up once and can switch versions between iterations (reentry) */
    int reentry = s->kind == STMT_WHILE || s->kind == STMT_REPEAT ||
                  (s->kind == STMT_FOR_NUM && slot_is_int(c, s->as.for_num.local_idx) &&
                   !(codegen_loop_chunk > 0 && ol_nested_candidate(c, s)));
    int is_for = s->kind == STMT_FOR_NUM;
    int vl = c->next_label++;
    if (spec) {
        sp.label = vl;
        sp.hoisted = 0;
        spec_caches(c, s, &sp, prev_spec ? prev_spec->n_caches : 0);
        c->spec = &sp;
        spec_build_hoists(c, s, decl, &sp, prev_spec);
    } else {
        c->spec = prev_spec;
    }
    const Stmt *conv_first = NULL;
    int conv = reentry ? fv_conv_slot(c, s, view, decl, prev_fview, &conv_first) : -1;
    const Stmt *prev_conv_stmt = c->fv_conv_stmt;
    int prev_conv_depth = c->fv_conv_depth;
    if (conv >= 0) {
        c->fv_conv_stmt = conv_first;
        c->fv_conv_depth = c->for_depth;
    }
    c->for_resume = reentry && is_for; /* a while has no setup to skip */
    plain(c, s, depth + (reentry ? 6 : 2));
    c->fv_conv_stmt = prev_conv_stmt;
    c->fv_conv_depth = prev_conv_depth;
    int aborted = c->fv_abort || !c->ok;
    c->fview = prev_fview;
    c->spec = prev_spec;
    c->fv_for_depth = prev_fv_fd;
    c->fv_abort = prev_fv_abort;
    c->w = w;
    if (aborted) {
        wat_free(&scratch);
        if (spec) spec_free(&sp);
        free(ref);
        free(decl);
        return 0;
    }
    if (reentry) {
        if (is_for) {
            c->for_setup = 1;
            plain(c, s, depth);
        }
        if (spec) emit_linef(c, depth, "(local.set $for_rs_%d (i32.const 0))\n", c->for_depth);
        emit_linef(c, depth, "(block $sv_%d\n", vl);
        emit_linef(c, depth + 1, "(loop $again_%d\n", vl);
        emit_linef(c, depth + 2, "(block $gen_%d\n", vl);
        emit_linef(c, depth + 3, "(block $sr_%d\n", vl);
        depth += 4;
    }
    if (conv >= 0) emit_linef(c, depth, "(local.set $fvc_%d (i32.const 0))\n", c->for_depth);
    emit_line(c, depth, "(if (i32.and\n");
    emit_indent(c, depth + 1);
    /* no field holds an integer: (i32.or c1 (i32.or c2 ... 0)) is 0 */
    wat_append(c->w, "(i32.eqz");
    for (int i = 0; i < n; i++) wat_appendf(c->w, " (i32.or (global.get $lnum%d_%d)", nums[i] >> 8, nums[i] & 255);
    wat_append(c->w, " (i32.const 0)");
    for (int i = 0; i < n; i++) wat_append(c->w, ")");
    wat_append(c->w, ")\n");
    /* and every live-in maybe-typed local of the view holds its kind */
    emit_indent(c, depth + 1);
    int n_tags = 0;
    for (int i = 0; i < nl; i++)
        if (view[i] && !decl[i] && (!prev_fview || !prev_fview[i])) {
            if (i == conv) /* an integer too: converted below */
                wat_appendf(c->w, "(i32.and (i32.lt_u (i32.sub (local.get $Lt%d) (i32.const 1)) (i32.const 2)) ", i);
            else
                wat_appendf(c->w, "(i32.and (i32.eq (local.get $Lt%d) (i32.const %d)) ", i, view[i] == FV_INT ? 1 : 2);
            n_tags++;
        }
    if (spec) {
        wat_appendf(c->w, "(i32.and (i32.lt_u (local.get $for_rs_%d) (i32.const %d)) ", c->for_depth, SPEC_RESTARTS);
        n_tags++;
    }
    wat_append(c->w, "(i32.const 1)");
    for (int i = 0; i < n_tags; i++) wat_append(c->w, ")");
    wat_append(c->w, ")\n");
    emit_line(c, depth + 1, "(then\n");
    if (conv >= 0) {
        emit_linef(c, depth + 2, "(if (i32.eq (local.get $Lt%d) (i32.const 1))\n", conv);
        emit_linef(c, depth + 3,
                   "(then (local.set $fvc_%d (i32.const 1)) (local.set $Lf%d (f64.convert_i64_s (local.get $Li%d)))"
                   " (local.set $Lt%d (i32.const 2))))\n",
                   c->for_depth, conv, conv, conv);
    }
    if (spec) {
        for (int i = 0; i < sp.n_hoists; i++)
            if (!sp.hoists[i].per_iter && !sp.hoists[i].inherited)
                emit_hoist_guard(c, &sp.hoists[i], vl, sp.counter_slot, depth + 2);
    }
    wat_append(c->w, wat_cstr(&scratch));
    /* no iteration got as far as assigning it: still an integer */
    if (conv >= 0)
        emit_linef(c, depth + 2, "(if (local.get $fvc_%d) (then (local.set $Lt%d (i32.const 1))))\n", c->for_depth,
                   conv);
    if (reentry) emit_linef(c, depth + 2, "(br $sv_%d)\n", vl);
    emit_line(c, depth + 1, ")\n");
    if (reentry) {
        emit_line(c, depth, ")\n");
        emit_linef(c, depth, "(br $gen_%d)\n", vl);
        emit_line(c, depth - 1, ")\n"); /* $sr: count the restart */
        if (spec)
            emit_linef(c, depth - 1, "(local.set $for_rs_%d (i32.add (local.get $for_rs_%d) (i32.const 1)))\n",
                       c->for_depth, c->for_depth);
        emit_line(c, depth - 2, ")\n"); /* $gen: one generic iteration, then the checks again */
        if (conv >= 0)                  /* left before assigning it: still an integer */
            emit_linef(c, depth - 2, "(if (local.get $fvc_%d) (then (local.set $Lt%d (i32.const 1))))\n", c->for_depth,
                       conv);
        if (prev_spec) {
            for (int i = 0; i < prev_spec->n_hoists; i++)
                if (prev_spec->hoists[i].active && prev_spec->hoists[i].has_dyn_store)
                    emit_linef(c, depth - 2, "(local.set $hal%d (i32.const 0))\n", prev_spec->hoists[i].slot);
        }
        c->fview = NULL;
        c->spec = NULL;
        int outlined = emit_outlined_fallback(c, s, 1, vl, plain, depth - 2);
        c->fview = prev_fview;
        c->spec = prev_spec;
        if (!outlined) {
            if (is_for) {
                c->for_resume = 1;
                c->for_again = vl;
            } else {
                c->while_again = vl;
            }
            plain(c, s, depth - 2);
            emit_linef(c, depth - 2, "(br $sv_%d)\n", vl);
        }
        emit_line(c, depth - 3, ")\n"); /* $again */
        emit_line(c, depth - 4, ")\n"); /* $sv */
    } else {
        emit_line(c, depth + 1, "(else\n");
        if (prev_spec) {
            for (int i = 0; i < prev_spec->n_hoists; i++)
                if (prev_spec->hoists[i].active && prev_spec->hoists[i].has_dyn_store)
                    emit_linef(c, depth + 2, "(local.set $hal%d (i32.const 0))\n", prev_spec->hoists[i].slot);
        }
        c->fview = NULL;
        c->spec = NULL;
        int outlined = emit_outlined_fallback(c, s, 0, vl, plain, depth + 2);
        c->fview = prev_fview;
        c->spec = prev_spec;
        if (!outlined) plain(c, s, depth + 2);
        emit_line(c, depth + 1, "))\n");
    }
    if (spec) spec_free(&sp);
    wat_free(&scratch);
    free(ref);
    free(decl);
    return 1;
}

static void emit_for_num(CG *c, const Stmt *s, int depth) {
    if (emit_float_version(c, s, depth, emit_for_num_plain)) return;
    emit_for_num_plain(c, s, depth);
}

static void emit_for_gen(CG *c, const Stmt *s, int depth) {
    /* Generic for: `for v1[, v2, ...] in iter [, state [, init]] do body end`.
     * Evaluate the expr_list into ($for_iter_any, $for_state, $for_k),
     * then loop: call iter(state, k); if first result is nil, break;
     * otherwise bind v1..vN to results, set k = result[0]. */
    int label = c->next_label++;
    if (!push_break_label(c, label)) return;
    /* Per-nesting-level iterator state so an inner for-loop can't
     * clobber this loop's iterator/state/control key. ($tmp_args is
     * recomputed each iteration, so it stays function-shared.) */
    int fd = c->for_depth;
    char f_iter[24], f_state[24], f_k[24];
    snprintf(f_iter, sizeof f_iter, "$for_iter_%d", fd);
    snprintf(f_state, sizeof f_state, "$for_state_%d", fd);
    snprintf(f_k, sizeof f_k, "$for_k_%d", fd);
    char f_v[24], f_mode[24], f_pos[24];
    snprintf(f_v, sizeof f_v, "$for_v_%d", fd);
    snprintf(f_mode, sizeof f_mode, "$for_mode_%d", fd);
    snprintf(f_pos, sizeof f_pos, "$for_pos_%d", fd);
    int n_exprs = s->as.for_gen.n_exprs;
    int n_names = s->as.for_gen.n_names;
    /* One or two variables over ipairs / pairs step in place, without
     * calling the iterator (see $for_gen_mode); any other iterator goes
     * through the call protocol. */
    int stepped = n_names <= 2;
    ol_init_open(c, s, depth);
    emit_line(c, depth, "(local.set $tmp_args\n");
    emit_args_array(c, s->as.for_gen.exprs, n_exprs, depth + 1);
    emit_line(c, depth, ")\n");
    /* iter = args[0]; state = args[1]; k = args[2]. */
    emit_linef(c, depth, "(local.set %s "
                         "(call $args_at (ref.as_non_null (local.get $tmp_args)) (i32.const 0)))\n",
               f_iter);
    emit_linef(c, depth, "(local.set %s "
                         "(call $args_at (ref.as_non_null (local.get $tmp_args)) (i32.const 1)))\n",
               f_state);
    emit_linef(c, depth, "(local.set %s "
                         "(call $args_at (ref.as_non_null (local.get $tmp_args)) (i32.const 2)))\n",
               f_k);
    /* The explist's 4th value is a to-be-closed "closing" value (Lua §3.3.5):
     * validate+push it now (after push_break_label recorded the pre-closing
     * depth, so `break` closes it too); close it when the loop exits. nil/false
     * (e.g. the common pairs/ipairs case) are accepted and never closed. */
    int for_close = for_gen_has_closing(s);
    int pre_close_base = c->close_count;
    if (for_close) {
        char kb[160];
        emit_linef(c, depth, "(call $tbc_push (ref.as_non_null (local.get $tbc)) "
                             "(call $args_at (ref.as_non_null (local.get $tmp_args)) "
                             "(i32.const 3)) %s (i32.const %d))\n",
                   kstr_expr(c, "(for state)", 11, kb, sizeof kb), s->line);
        c->close_count++;
    }

    /* Pre-allocate boxes (or just nil-init the local) per loop var. */
    for (int i = 0; i < s->as.for_gen.n_names; i++) {
        int li = s->as.for_gen.local_idxs[i];
        emit_indent(c, depth);
        if (slot_is_boxed(c, li)) {
            wat_appendf(c->w,
                        "(local.set $L%d (struct.new $Box (ref.null any)))\n", li);
        } else {
            wat_appendf(c->w, "(local.set $L%d (ref.null any))\n", li);
        }
    }

    if (stepped) {
        emit_linef(c, depth, "(call $for_gen_mode (local.get %s) (local.get %s) (local.get %s))\n", f_iter, f_state,
                   f_k);
        emit_linef(c, depth, "local.set %s\n", f_pos);
        emit_linef(c, depth, "local.set %s\n", f_mode);
    }
    ol_init_close(c, s, depth);

    emit_linef(c, depth, "(block $brk_%d\n", label);
    emit_linef(c, depth + 1, "(loop $cont_%d\n", label);
    ol_loop_header(c, s, depth + 2);
    int d = depth + 2;
    if (stepped) {
        /* ipairs: the next index and t[i], probed inline; nil ends the loop */
        emit_linef(c, d, "(if (i32.eq (local.get %s) (i32.const 1))\n", f_mode);
        emit_line(c, d + 1, "(then\n");
        emit_linef(c, d + 2, "(local.set %s (i64.add (local.get %s) (i64.const 1)))\n", f_pos, f_pos);
        emit_linef(c, d + 2, "(local.set %s\n", f_v);
        if (c->opt_int) {
            int n = emit_ix_get_open(c, d + 3);
            emit_linef(c, d + 4, "(local.get %s) (local.get %s)\n", f_state, f_pos);
            emit_ix_get_close(c, n, NULL, s->line, d + 3);
        } else {
            emit_linef(c, d + 3, "(call $lua_index_ik (local.get %s) (local.get %s) (i32.const %d))\n", f_state, f_pos,
                       s->line);
        }
        emit_line(c, d + 2, ")\n");
        emit_linef(c, d + 2, "(br_if $brk_%d (ref.is_null (local.get %s)))\n", label, f_v);
        emit_linef(c, d + 2, "(local.set %s (call $make_int (local.get %s))))\n", f_k, f_pos);
        /* next: the entry at the carried position */
        emit_linef(c, d + 1, "(else (if (i32.eq (local.get %s) (i32.const 2))\n", f_mode);
        emit_line(c, d + 2, "(then\n");
        emit_linef(c, d + 3, "(call $next_step (ref.cast (ref $LuaTable) (local.get %s)) (local.get %s))\n", f_state,
                   f_pos);
        emit_linef(c, d + 3, "local.set %s\n", f_v);
        emit_linef(c, d + 3, "local.set %s\n", f_k);
        emit_linef(c, d + 3, "local.set %s\n", f_pos);
        emit_linef(c, d + 3, "(br_if $brk_%d (ref.is_null (local.get %s))))\n", label, f_k);
        emit_line(c, d + 2, "(else\n");
        d += 3;
    }
    if (n_names == 1) {
        /* One variable: the iterator's first result, through its fast entry. */
        emit_linef(c, d, "(local.set %s (call $lua_call1 (local.get %s) (local.get %s) (local.get %s)"
                         " (ref.null any) (ref.null any) (i32.const 2) (i32.const %d)))\n",
                   f_k, f_iter, f_state, f_k, s->line);
        emit_linef(c, d, "(br_if $brk_%d (ref.is_null (local.get %s)))\n", label, f_k);
    } else {
        /* Call iter(state, k). The iterator can be any callable (a closure,
         * or a table with __call) — go through $lua_call_any so a wrong type
         * produces a typed error instead of a trap. */
        emit_line(c, d, "(local.set $tmp_args\n");
        emit_line(c, d + 1, "(call $lua_call_any\n");
        emit_linef(c, d + 2, "(local.get %s)\n", f_iter);
        emit_linef(c, d + 2, "(array.new_fixed $ArgArr 2 (local.get %s) (local.get %s))\n", f_state, f_k);
        emit_linef(c, d + 2, "(i32.const %d)\n", s->line);
        emit_line(c, d + 1, ")\n");
        emit_line(c, d, ")\n");
        /* k = results[0]; nil ends the loop */
        emit_linef(c, d, "(local.set %s (call $args_at (ref.as_non_null (local.get $tmp_args)) (i32.const 0)))\n",
                   f_k);
        emit_linef(c, d, "(br_if $brk_%d (ref.is_null (local.get %s)))\n", label, f_k);
        if (stepped)
            emit_linef(c, d, "(local.set %s (call $args_at (ref.as_non_null (local.get $tmp_args)) (i32.const 1)))\n",
                       f_v);
    }
    if (stepped) emit_line(c, depth + 2, "))))\n"); /* else, if, else, if */
    /* Bind loop vars from results. A captured var gets a FRESH $Box
     * each iteration so closures over it see distinct values
     * (Lua 5.4+ semantics), rather than sharing one mutated cell. */
    for (int i = 0; i < n_names; i++) {
        int li = s->as.for_gen.local_idxs[i];
        char src[96];
        if (i == 0) snprintf(src, sizeof src, "(local.get %s)", f_k);
        else if (stepped) snprintf(src, sizeof src, "(local.get %s)", f_v);
        else snprintf(src, sizeof src, "(call $args_at (ref.as_non_null (local.get $tmp_args)) (i32.const %d))", i);
        if (slot_is_boxed(c, li)) emit_linef(c, depth + 2, "(local.set $L%d (struct.new $Box %s))\n", li, src);
        else emit_linef(c, depth + 2, "(local.set $L%d %s)\n", li, src);
    }
    /* body */
    c->for_depth++;
    emit_block(c, &s->as.for_gen.body, depth + 2);
    c->for_depth--;
    emit_linef(c, depth + 2, "br $cont_%d\n", label);
    emit_line(c, depth + 1, ")\n");
    emit_line(c, depth, ")\n");
    /* Loop exited normally (iterator returned nil) — close the closing value.
     * break already closed it (down to pre_close_base) before branching here,
     * so this is a no-op on that path; an error/goto exit closed it via $tbc. */
    if (for_close) {
        emit_close_upto(c, pre_close_base, s->as.for_gen.end_line, depth);
        c->close_count = pre_close_base;
    }
    c->break_depth--;
}

/* ----- statements ----- */
/* `local n1, n2, ... = v1, v2, ...`: the values evaluated left to right and
 * stored by slot type, a trailing call / `...` spread over the names left
 * after the leading values, missing values nil; then each <close> name is
 * registered with the to-be-closed stack. */
static void emit_local_stmt(CG *c, const Stmt *s, int depth) {
    int n_names = s->as.local.n_names;
    int n_values = s->as.local.n_values;
    /* A trailing call / `...` only spreads when names remain after it;
     * otherwise only its first value (or none) is used, so it is a
     * single value like the rest (`local x = f()` takes the call's
     * single-value entry). */
    int last_call = (n_values > 0 && n_names > n_values &&
                     is_multival_tail(s->as.local.values[n_values - 1]));
    /* Count of leading single-valued source expressions: everything but
     * a trailing multivalue tail. Lua evaluates the value list strictly
     * left-to-right, so these are emitted *before* the trailing tail. */
    int n_lead = last_call ? n_values - 1 : n_values;
    /* 1. Leading single values, in source order. A value with a matching
     *    name is assigned to its slot; an excess value is still evaluated
     *    for its side effects (e.g. an __index trigger) and dropped. */
    for (int i = 0; i < n_lead; i++) {
        if (i >= n_names) {
            emit_expr(c, s->as.local.values[i], depth);
            emit_line(c, depth, "drop\n");
            continue;
        }
        int slot = s->as.local.local_idxs[i];
        if (slot_is_ibox(c, slot)) { /* a fresh int box per declaration */
            emit_linef(c, depth, "(local.set $L%d (struct.new $IBox (ref.null any)\n", slot);
            emit_int_expr(c, s->as.local.values[i], depth + 1);
            emit_line(c, depth, "))\n");
            continue;
        }
        if (emit_typed_slot_store(c, slot, s->as.local.values[i], depth)) continue;
        emit_local_init_open(c, slot, depth);
        emit_expr(c, s->as.local.values[i], depth + 1);
        emit_local_init_close(c, slot, depth);
    }
    /* 2. Trailing multivalue tail, evaluated *after* the leading values
     *    and spread across the remaining names (and evaluated even when
     *    no name consumes it). Spread slots are never int/float-
     *    specialized (the analysis only specializes single literal/int
     *    initializers), so the boxed/anyref path covers them. */
    if (last_call) {
        emit_line(c, depth, "(local.set $tmp_args\n");
        emit_multival_array(c, s->as.local.values[n_values - 1], depth + 1);
        emit_line(c, depth, ")\n");
        for (int i = n_lead; i < n_names; i++) {
            int slot = s->as.local.local_idxs[i];
            emit_local_init_open(c, slot, depth);
            emit_args_at(c, i - n_lead, depth + 1);
            emit_local_init_close(c, slot, depth);
        }
    } else {
        /* 3. No trailing tail: names past the value list get nil. */
        for (int i = n_lead; i < n_names; i++) {
            int slot = s->as.local.local_idxs[i];
            int boxed = slot_is_boxed(c, slot);
            emit_linef(c, depth, boxed ? "(local.set $L%d (struct.new $Box (ref.null "
                                         "any)))\n"
                                       : "(local.set $L%d (ref.null any))\n",
                       slot);
        }
    }
    /* <close> declarations: push each onto the per-activation to-be-closed
     * stack. $tbc_push validates closability at the declaration (matching
     * reference Lua: a truthy value with no __close is rejected here, not
     * at scope exit; nil/false are accepted and never closed). close_count
     * tracks the live depth for the enclosing block / break / goto / return
     * close targets. */
    if (s->as.local.attribs) {
        for (int i = 0; i < n_names; i++) {
            if (s->as.local.attribs[i] != 2) continue;
            int slot = s->as.local.local_idxs[i];
            char kb[160];
            const char *name = kstr_expr(c, s->as.local.names[i], s->as.local.name_lens[i], kb, sizeof kb);
            emit_indent(c, depth);
            if (slot_is_boxed(c, slot))
                wat_appendf(c->w,
                            "(call $tbc_push (ref.as_non_null (local.get $tbc)) "
                            "(struct.get $Box $v (local.get $L%d)) %s (i32.const %d))\n",
                            slot, name, s->line);
            else
                wat_appendf(c->w,
                            "(call $tbc_push (ref.as_non_null (local.get $tbc)) "
                            "(local.get $L%d) %s (i32.const %d))\n",
                            slot, name, s->line);
            c->close_count++;
        }
    }
}

/* A call as a statement: its results are dropped, so a direct call takes
 * the single-value entry and a dynamic one the fast entry when they apply;
 * otherwise get the result array and drop it. */
static void emit_call_stmt(CG *c, const Stmt *s, int depth) {
    const Expr *ce = s->as.expr_stmt.expr;
    if (emit_table_sort_call(c, ce, depth)) return;
    const LuaFunc *dt = direct_call_target(c, ce);
    if (dt && direct_args_typed_ok(c, ce, dt)) emit_typed_direct_call1(c, ce, dt, depth);
    else if (fast_call_nargs(c, ce) >= 0) emit_fast_call(c, ce, depth);
    else emit_call_array(c, ce, depth);
    emit_line(c, depth, "drop\n");
}

static void emit_while_plain(CG *c, const Stmt *s, int depth) {
    int again = c->while_again; /* one iteration, then the version's checks (emit_float_version) */
    c->while_again = 0;
    int label = c->next_label++;
    if (!push_break_label(c, label)) return;
    emit_linef(c, depth, "(block $brk_%d\n", label);
    emit_linef(c, depth + 1, "(loop $cont_%d\n", label);
    ol_loop_header(c, s, depth + 2);
    emit_truthy(c, s->as.while_stmt.cond, depth + 2);
    emit_line(c, depth + 2, "i32.eqz\n");
    emit_linef(c, depth + 2, "br_if $brk_%d\n", label);
    emit_block(c, &s->as.while_stmt.body, depth + 2);
    if (again) emit_linef(c, depth + 2, "br $again_%d\n", again);
    else emit_linef(c, depth + 2, "br $cont_%d\n", label);
    emit_line(c, depth + 1, ")\n");
    emit_line(c, depth, ")\n");
    c->break_depth--;
}

static void emit_while(CG *c, const Stmt *s, int depth) {
    if (emit_float_version(c, s, depth, emit_while_plain)) return;
    emit_while_plain(c, s, depth);
}

static void emit_repeat_plain(CG *c, const Stmt *s, int depth) {
    int again = c->while_again; /* one iteration, then the version's checks (emit_float_version) */
    c->while_again = 0;
    int label = c->next_label++;
    if (!push_break_label(c, label)) return;
    emit_linef(c, depth, "(block $brk_%d\n", label);
    emit_linef(c, depth + 1, "(loop $cont_%d\n", label);
    ol_loop_header(c, s, depth + 2);
    /* A <close> var declared in the body stays in scope for the until
     * condition and is closed AFTER it (Lua §3.3.5). Emit the body
     * statements directly (emit_block would close at the body's end),
     * evaluate the condition, then close the body's to-be-closed vars.
     * $close_upto is a stack-neutral folded call, so it can sit between the
     * condition's i32 result and the br_if that consumes it. */
    int rbase = c->close_count;
    emit_block_stmts(c, &s->as.repeat.body, depth + 2);
    emit_truthy(c, s->as.repeat.cond, depth + 2);
    emit_line(c, depth + 2, "i32.eqz\n");
    if (c->close_count > rbase)
        emit_close_upto(c, rbase, s->as.repeat.body.end_line, depth + 2);
    c->close_count = rbase;
    if (again) emit_linef(c, depth + 2, "br_if $again_%d\n", again);
    else emit_linef(c, depth + 2, "br_if $cont_%d\n", label);
    emit_line(c, depth + 1, ")\n");
    emit_line(c, depth, ")\n");
    c->break_depth--;
}

static void emit_repeat(CG *c, const Stmt *s, int depth) {
    if (emit_float_version(c, s, depth, emit_repeat_plain)) return;
    emit_repeat_plain(c, s, depth);
}

static void emit_break(CG *c, const Stmt *s, int depth) {
    if (c->break_depth == 0) {
        cg_error(c, "break outside loop");
        return;
    }
    int label = c->break_labels[c->break_depth - 1];
    /* Close to-be-closed locals declared inside this loop before leaving. */
    int base = c->break_close_count[c->break_depth - 1];
    if (c->close_count > base) emit_close_upto(c, base, s->line, depth);
    emit_linef(c, depth, "br $brk_%d\n", label);
}

static void emit_goto(CG *c, const Stmt *s, int depth) {
    /* Dispatch lowering: set the target block's $next, then re-enter
     * its dispatch loop. The local and label are function-scoped, so
     * this works from inside arbitrarily nested blocks/loops. Before
     * leaving, close any to-be-closed vars whose scope the jump exits
     * (down to the count live at the target label). */
    if (c->close_count > s->as.label.close_base)
        emit_close_upto(c, s->as.label.close_base, s->line, depth);
    emit_linef(c, depth, "(local.set $next_%d (i32.const %d))\n",
               s->as.label.block_dispatch_id, s->as.label.target_segment_idx);
    emit_linef(c, depth, "(br $dispatch_%d)\n", s->as.label.block_dispatch_id);
}

/* `global n1, ... = v1, ...`: like `local`, but each name is a field of
 * $g_globals. */
static void emit_global_decl(CG *c, const Stmt *s, int depth) {
    /* `global a, b = e1, e2` (and `global function f`) initializes globals,
     * as in reference Lua: every value is evaluated first (left to right),
     * then each name, right to left, is checked — $global_init raises
     * "global 'a' already defined" when it already holds a value — and
     * stored. A declaration without values only declares. */
    int n_names = s->as.global_decl.n_names;
    int n_values = s->as.global_decl.n_values;
    if (n_values == 0) return;
    emit_line(c, depth, "(local.set $tmp_args\n");
    emit_args_array(c, s->as.global_decl.values, n_values, depth + 1);
    emit_line(c, depth, ")\n");
    for (int i = n_names - 1; i >= 0; i--) {
        const GlobalDecl *g = &c->pr->globals.items[s->as.global_decl.global_idxs[i]];
        emit_line(c, depth, "(call $global_init\n");
        emit_indent(c, depth + 1);
        emit_global_key(c, g->name, g->name_len);
        emit_args_at(c, i, depth + 1);
        emit_linef(c, depth + 1, "(i32.const %d))\n", s->line);
    }
}

static void emit_if(CG *c, const Stmt *s, int depth) {
    int label = c->next_label++;
    emit_linef(c, depth, "(block $if_end_%d\n", label);
    for (size_t i = 0; i < s->as.if_stmt.narms; i++) {
        IfArm *a = &s->as.if_stmt.arms[i];
        emit_truthy(c, a->cond, depth + 1);
        emit_line(c, depth + 1, "(if (then\n");
        emit_block(c, &a->body, depth + 2);
        emit_linef(c, depth + 2, "br $if_end_%d\n", label);
        emit_line(c, depth + 1, "))\n");
    }
    if (s->as.if_stmt.has_else) {
        emit_block(c, &s->as.if_stmt.else_body, depth + 1);
    }
    emit_line(c, depth, ")\n");
}

static void emit_local_func(CG *c, const Stmt *s, int depth) {
    int slot = s->as.local_func.local_idx;
    int boxed = slot_is_boxed(c, slot);
    /* If the slot is captured (e.g. by the closure itself for
     * recursion), pre-allocate the box with nil so the function body
     * can see its own slot; then store the closure into the box.
     * If not captured, simply build the closure and store it. */
    if (boxed) {
        emit_linef(c, depth, "(local.set $L%d (struct.new $Box (ref.null any)))\n", slot);
        emit_line(c, depth, "(struct.set $Box $v\n");
        emit_linef(c, depth + 1, "(local.get $L%d)\n", slot);
        emit_function_expr(c, s->as.local_func.func, depth + 1);
        emit_line(c, depth, ")\n");
    } else {
        emit_linef(c, depth, "(local.set $L%d\n", slot);
        emit_function_expr(c, s->as.local_func.func, depth + 1);
        emit_line(c, depth, ")\n");
    }
}

void emit_stmt(CG *c, const Stmt *s, int depth) {
    if (!c->ok) return;
    if (stmt_is_loop(s) && emit_outlined_loop(c, s, depth)) return;
    switch (s->kind) {
    case STMT_LOCAL: emit_local_stmt(c, s, depth); break;
    case STMT_ASSIGN:
        emit_assign(c, s, depth);
        if (s == c->fv_conv_stmt) emit_linef(c, depth, "(local.set $fvc_%d (i32.const 0))\n", c->fv_conv_depth);
        break;
    case STMT_EXPR: emit_call_stmt(c, s, depth); break;
    case STMT_DO: emit_block(c, &s->as.do_stmt.body, depth); break;
    case STMT_RETURN: emit_return(c, s, depth); break;
    case STMT_WHILE: emit_while(c, s, depth); break;
    case STMT_REPEAT: emit_repeat(c, s, depth); break;
    case STMT_BREAK: emit_break(c, s, depth); break;
    case STMT_GOTO: emit_goto(c, s, depth); break;
    case STMT_LABEL: break; /* its wrappers come from emit_block; no code at its position */
    case STMT_FOR_NUM: emit_for_num(c, s, depth); break;
    case STMT_FOR_GEN: emit_for_gen(c, s, depth); break;
    case STMT_GLOBAL: emit_global_decl(c, s, depth); break;
    case STMT_IF: emit_if(c, s, depth); break;
    case STMT_LOCAL_FUNC: emit_local_func(c, s, depth); break;
    }
}

/* Count <close> declarations at this block level (not in nested blocks). */
static int count_block_close(const Block *b) {
    int n = 0;
    for (size_t i = 0; i < b->count; i++) {
        const Stmt *s = b->items[i];
        if (s->kind != STMT_LOCAL || !s->as.local.attribs) continue;
        for (int j = 0; j < s->as.local.n_names; j++)
            if (s->as.local.attribs[j] == 2) n++;
    }
    return n;
}

/* A generic-for's iterator explist yields a 4th "closing" value that is
 * to-be-closed (Lua §3.3.5). It is present only when the explist can produce a
 * 4th value: an explicit 4th expression, or a trailing call/vararg that might
 * expand to one. */
static int for_gen_has_closing(const Stmt *s) {
    int n = s->as.for_gen.n_exprs;
    if (n >= 4) return 1;
    return n >= 1 && is_multival_tail(s->as.for_gen.exprs[n - 1]);
}

/* Count every to-be-closed slot reachable in this function's body (each <close>
 * declaration, plus each generic-for closing value), NOT descending into nested
 * function bodies. An upper bound on the simultaneously live count, used to
 * pre-size the $tbc backing array. */
static void count_close_in(const Block *b, void *ctx) {
    int *n = ctx;
    *n += count_block_close(b);
    for (size_t i = 0; i < b->count; i++) {
        if (b->items[i]->kind == STMT_FOR_GEN) *n += for_gen_has_closing(b->items[i]);
        for_each_nested_block(b->items[i], count_close_in, ctx);
    }
}
static int count_fn_close(const Block *b) {
    int n = 0;
    count_close_in(b, &n);
    return n;
}

/* Emit a structured exit's close of the to-be-closed stack down to `target`
 * (no error object). `line` is where the scope is left: an error calling a
 * __close is reported there. */
static void emit_close_upto(CG *c, int target, int line, int depth) {
    emit_linef(c, depth, "(call $close_upto (ref.as_non_null (local.get $tbc)) "
                         "(i32.const %d) (ref.null any) (i32.const %d))\n",
               target, line);
}

/* The locals and prologue a function/main body needs for <close> support:
 * the per-activation $tbc stack and snapshots of call_depth and stack_cost at
 * entry (so the error catch can run __close at the right depth, below the
 * stack budget even when unwinding a stack overflow). Only emitted when the
 * body actually declares a to-be-closed variable. */
static void emit_tbc_locals(WatBuilder *w, int has_close) {
    if (!has_close) return;
    wat_append(w, "    (local $tbc (ref null $Tbc))\n");
    wat_append(w, "    (local $close_depth i32)\n");
    wat_append(w, "    (local $close_cost i32)\n");
}

static void emit_tbc_init(WatBuilder *w, int n_total) {
    wat_appendf(w, "    (local.set $tbc (struct.new $Tbc (array.new $ArgArr "
                   "(ref.null any) (i32.const %d)) (i32.const 0)))\n",
                n_total);
    wat_append(w, "    (local.set $close_depth (global.get $call_depth))\n");
    wat_append(w, "    (local.set $close_cost (global.get $stack_cost))\n");
}

/* Emit a function/main body. With to-be-closed vars, wrap it in one
 * function-level error catch: structured exits (return/break/goto/fall-through)
 * drain the $tbc stack themselves; an error unwind lands here, restores the
 * entry depth and stack cost, closes whatever is still open with the error
 * object, and rethrows (via $close_upto, which always throws when given an
 * error; $raised never makes one null). */
/* Function-level $lnum == 0 fast path for small straight-line functions
 * reading LK_NUM layout fields (design note 28). */
static int emit_float_func(CG *c, const Block *body, int depth) {
    if (!c->opt_int || c->fview || !c->cur_is_maybe || c->cur_func_idx < 0 || c->ol_active) return 0;
    /* For larger inlined bodies (> 8 stmts), only specialize the hot direct1
     * entry so the cold generic/fast entries stay compact and serve as the
     * outlined fallback without duplicating the body 4x. */
    if (body->count > 8 && c->entry != ENTRY_DIRECT1) return 0;
    int nums[FV_MAX], n_pchecks = 0, n_stores = 0;
    ParamCheck pchecks[FV_MAX];
    const Expr *stores[FV_MAX];
    int n = layout_float_func(c, body, nums, FV_MAX, pchecks, FV_MAX, &n_pchecks, stores, FV_MAX, &n_stores);
    if (n < 0) return 0;
    int nl = c->cur_n_locals;
    unsigned char *ref = xcalloc((size_t)nl + 1, 1), *decl = xcalloc((size_t)nl + 1, 1);
    FvScan sc = {c, ref, decl};
    walk_stmts(body, fv_stmt, &sc);
    unsigned char *view = ref;
    for (int i = 0; i < nl; i++) view[i] = ref[i] ? (layout_local_num(c, i) == 2 ? FV_INT : FV_FLOAT) : FV_NONE;
    c->fview = view;
    FvKill k = {c, view, 1};
    while (k.dropped) {
        k.dropped = 0;
        walk_stmts(body, fv_kill_stmt, &k);
    }
    int ok = 1;
    for (int i = 0; i < n_stores && ok; i++) ok = expr_is_float(c, stores[i]);
    if (!ok) {
        c->fview = NULL;
        free(ref);
        free(decl);
        return 0;
    }
    WatBuilder scratch, *w = c->w;
    wat_init(&scratch);
    c->w = &scratch;
    c->fv_abort = 0;
    emit_block(c, body, depth + 2);
    c->fview = NULL;
    c->w = w;
    if (c->fv_abort || !c->ok) {
        c->fv_abort = 0;
        wat_free(&scratch);
        free(ref);
        free(decl);
        return 0;
    }
    int can_delegate = c->entry == ENTRY_DIRECT1 && c->cur_ret_ty == NT_ANY && c->cur_n_params <= 4 &&
                       c->cur_body && c->cur_body->n_close == 0 && !c->cur_body->is_vararg;
    emit_line(c, depth, "(if (i32.and\n");
    emit_indent(c, depth + 1);
    wat_append(c->w, "(i32.eqz");
    for (int i = 0; i < n; i++) wat_appendf(c->w, " (i32.or (global.get $lnum%d_%d)", nums[i] >> 8, nums[i] & 255);
    wat_append(c->w, " (i32.const 0)");
    for (int i = 0; i < n; i++) wat_append(c->w, ")");
    wat_append(c->w, ")\n");
    emit_indent(c, depth + 1);
    int n_and = 0;
    for (int i = 0; i < n_pchecks; i++) {
        ParamCheck pc = pchecks[i];
        if (pc.outer_l < 0) {
            wat_appendf(c->w,
                        "(i32.and (if (result i32) (ref.test (ref $Lay%d) (local.get $L%d))"
                        " (then (struct.get $Lay%d $k%d (ref.cast (ref $Lay%d) (local.get $L%d))))"
                        " (else (i32.const 0))) ",
                        pc.inner_l, pc.param, pc.inner_l, pc.inner_f, pc.inner_l, pc.param);
        } else {
            wat_appendf(
                c->w,
                "(i32.and (if (result i32) (ref.test (ref $Lay%d) (local.get $L%d))"
                " (then (if (result i32) (ref.test (ref $Lay%d) (struct.get $Lay%d $f%d (ref.cast (ref $Lay%d) (local.get $L%d))))"
                " (then (struct.get $Lay%d $k%d (ref.cast (ref $Lay%d) (struct.get $Lay%d $f%d (ref.cast (ref $Lay%d) (local.get $L%d))))))"
                " (else (i32.const 0))))"
                " (else (i32.const 0))) ",
                pc.outer_l, pc.param, pc.inner_l, pc.outer_l, pc.outer_f, pc.outer_l, pc.param, pc.inner_l, pc.inner_f,
                pc.inner_l, pc.outer_l, pc.outer_f, pc.outer_l, pc.param);
        }
        n_and++;
    }
    for (int i = 0; i < nl; i++)
        if (view[i] && !decl[i]) {
            wat_appendf(c->w, "(i32.and (i32.eq (local.get $Lt%d) (i32.const %d)) ", i, view[i] == FV_INT ? 1 : 2);
            n_and++;
        }
    wat_append(c->w, "(i32.const 1)");
    for (int i = 0; i < n_and; i++) wat_append(c->w, ")");
    wat_append(c->w, ")\n");
    emit_line(c, depth + 1, "(then\n");
    wat_append(c->w, wat_cstr(&scratch));
    emit_line(c, depth + 1, ")\n");
    emit_line(c, depth + 1, "(else\n");
    if (can_delegate) {
        emit_linef(c, depth + 2, "(return (call $user_%d_f (local.get $closure)", c->cur_func_idx);
        for (int i = 0; i < 4; i++) {
            if (i >= c->cur_n_params) wat_append(c->w, " (ref.null any)");
            else if (slot_is_int(c, i)) wat_appendf(c->w, " (call $make_int (local.get $L%d))", i);
            else if (slot_is_float(c, i)) wat_appendf(c->w, " (struct.new $LuaFloat (local.get $L%d))", i);
            else if (slot_is_maybe(c, i))
                wat_appendf(c->w, " (call $box_num (local.get $Lt%d) (local.get $Li%d) (local.get $Lf%d) (local.get $L%d))",
                            i, i, i, i);
            else if (slot_is_ibox(c, i))
                wat_appendf(c->w, " (call $make_int (struct.get $IBox $i (local.get $L%d)))", i);
            else if (slot_is_boxed(c, i)) wat_appendf(c->w, " (struct.get $Box $v (local.get $L%d))", i);
            else wat_appendf(c->w, " (local.get $L%d)", i);
        }
        wat_appendf(c->w, " (i32.const %d)))\n", c->cur_n_params);
    } else {
        emit_block(c, body, depth + 2);
    }
    emit_line(c, depth + 1, "))\n");
    wat_free(&scratch);
    free(ref);
    free(decl);
    return 1;
}

static void emit_close_body(CG *c, const Block *body, int has_close, int depth) {
    c->close_count = 0;
    if (!has_close) {
        if (!emit_float_func(c, body, depth)) emit_block(c, body, depth);
        return;
    }
    int L = c->next_label++;
    emit_linef(c, depth, "(block $fnclose_done_%d\n", L);
    emit_linef(c, depth + 1, "(block $fnclose_catch_%d (result anyref)\n", L);
    emit_linef(c, depth + 2, "(try_table (catch $LuaError $fnclose_catch_%d)\n", L);
    emit_block(c, body, depth + 3);
    emit_line(c, depth + 2, ")\n"); /* try_table */
    emit_linef(c, depth + 2, "(br $fnclose_done_%d)\n", L);
    emit_line(c, depth + 1, ")\n"); /* fnclose_catch: caught error value on stack */
    emit_line(c, depth + 1, "(local.set $tmp_any)\n");
    emit_line(c, depth + 1, "(global.set $call_depth (local.get $close_depth))\n");
    emit_line(c, depth + 1, "(global.set $stack_cost (local.get $close_cost))\n");
    emit_line(c, depth + 1, "(call $close_upto (ref.as_non_null (local.get $tbc)) "
                            "(i32.const 0) (local.get $tmp_any) (i32.const 0))\n");
    emit_line(c, depth + 1, "(unreachable)\n");
    emit_line(c, depth, ")\n"); /* fnclose_done */
}

/* Emit a goto-able block as a dispatch table:
 *
 *   (block $exit_BID
 *     (loop  $dispatch_BID
 *       (block $seg_BID_N
 *         …
 *         (block $seg_BID_1
 *           (block $seg_BID_0
 *             (br_table $seg_BID_0 $seg_BID_1 … $seg_BID_N $exit_BID
 *                       (local.get $next_BID))
 *           )
 *           <segment 0 body>
 *           (local.set $next_BID 1) (br $dispatch_BID)
 *         )
 *         <segment 1 body>
 *         (local.set $next_BID 2) (br $dispatch_BID)
 *       )
 *       …
 *       <segment N body>
 *       (br $exit_BID)
 *     )
 *   )
 *
 * Where BID is the block's dispatch id (= id of the first label declared
 * in it). Segments are: segment 0 = the stmts before the first label;
 * segment k (1..N) = the stmts at label k (after the label itself). A
 * goto to a label in this block becomes
 *     (local.set $next_BID K) (br $dispatch_BID)
 * — and the same shape works for jumps OUT of nested blocks because the
 * $next_BID local is function-scoped and $dispatch_BID is just a label
 * br can traverse through.
 *
 * This handles every label graph including interleaved forward+backward
 * scopes (the original cross-label-overlap case the old nested-blocks
 * lowering had to bail out on). */
/* Emit a block's statements (label dispatch and all), WITHOUT any <close>
 * handling — emit_block wraps this with the scope push/close calls. */
static void emit_block_stmts(CG *c, const Block *b, int depth) {
    /* Fast path: no labels in this block, no wrappers needed. */
    int has_labels = 0;
    for (size_t i = 0; i < b->count; i++) {
        if (b->items[i]->kind == STMT_LABEL) {
            has_labels = 1;
            break;
        }
    }
    if (!has_labels) {
        for (size_t i = 0; i < b->count; i++) {
            if (c->spec && b == c->spec->body && b->items[i] == c->spec->boundary) emit_spec_boundary(c, depth);
            emit_stmt(c, b->items[i], depth);
            if (c->spec && b == c->spec->body) {
                for (int hi = 0; hi < c->spec->n_hoists; hi++) {
                    HoistArr *h = &c->spec->hoists[hi];
                    if (h->per_iter && !h->inherited && h->decl == b->items[i]) {
                        emit_hoist_guard(c, h, c->spec->label, c->spec->counter_slot, depth);
                        h->active = 1;
                    }
                }
            }
        }
        return;
    }

    /* Compute segment boundaries: seg_start[k] = index of the first stmt
     * in segment k (k = 0..N). Segment 0 starts at 0; segment k>=1 starts
     * at the position AFTER the k-th label statement. */
    int seg_start[MAX_BLOCK_LABELS + 1]; /* one slot per label + sentinel */
    int N = 0;
    int bid = -1;
    seg_start[0] = 0;
    for (size_t i = 0; i < b->count; i++) {
        Stmt *st = b->items[i];
        if (st->kind != STMT_LABEL) continue;
        if (N == 0) bid = st->as.label.block_dispatch_id;
        N++;
        if (N >= MAX_BLOCK_LABELS) {
            cg_error(c, "too many labels in one block (limit 64)");
            return;
        }
        seg_start[N] = (int)i + 1;
    }
    int seg_end_N = (int)b->count; /* end of segment N */

    /* Reset the dispatch state on entry: $next_BID is a function-scoped
     * local, so a previous entry (e.g. a previous iteration of an
     * enclosing for-loop) would otherwise leave us pointing at the wrong
     * segment. */
    emit_linef(c, depth, "(local.set $next_%d (i32.const 0))\n", bid);
    /* Outer (block $exit_BID) — natural fall-through and gotos exit here. */
    emit_linef(c, depth, "(block $exit_%d\n", bid);
    /* Dispatch loop — backward jumps go through here. */
    emit_linef(c, depth + 1, "(loop $dispatch_%d\n", bid);

    /* Open N+1 nested (block $seg_BID_k …) from outermost (k=N) to innermost (k=0). */
    for (int k = N; k >= 0; k--) {
        emit_linef(c, depth + 2 + (N - k), "(block $seg_%d_%d\n", bid, k);
    }
    /* Innermost: the br_table. Targets in order: seg_0, seg_1, …, seg_N, exit. */
    emit_line(c, depth + 3 + N, "(br_table");
    for (int k = 0; k <= N; k++) wat_appendf(c->w, " $seg_%d_%d", bid, k);
    wat_appendf(c->w, " $exit_%d (local.get $next_%d))\n", bid, bid);
    /* Close the innermost block ($seg_BID_0). */
    emit_line(c, depth + 2 + N, ")\n");

    /* Emit segment 0..N bodies. After each segment's closing paren of its
     * own (block) wrapper, we are at depth = depth + 2 + (N-k) — i.e. for
     * segment k we sit "between" the close of $seg_BID_k and the close of
     * $seg_BID_{k+1}. */
    for (int k = 0; k <= N; k++) {
        int body_depth = depth + 2 + (N - k);
        int start = seg_start[k];
        int end = (k < N) ? seg_start[k + 1] - 1 /* skip the label stmt */
                          : seg_end_N;
        for (int i = start; i < end; i++) {
            Stmt *st = b->items[i];
            if (st->kind == STMT_LABEL) continue; /* labels are markers, not code */
            emit_stmt(c, st, body_depth);
        }
        if (k < N) {
            /* Fall through to segment k+1 by re-entering the dispatch. */
            emit_linef(c, body_depth, "(local.set $next_%d (i32.const %d))\n", bid, k + 1);
            emit_linef(c, body_depth, "(br $dispatch_%d)\n", bid);
            /* Close the surrounding $seg_BID_{k+1} block now that this
             * segment's body is complete. */
            emit_line(c, body_depth - 1, ")\n");
        } else {
            /* Last segment: natural exit from the dispatched block. */
            emit_linef(c, body_depth, "(br $exit_%d)\n", bid);
        }
    }
    /* Close the loop and outer block. */
    emit_line(c, depth + 1, ")\n");
    emit_line(c, depth, ")\n");
}

/* Emit a block, applying <close> semantics. A block with no to-be-closed
 * locals is just its statements. Otherwise its <close> declarations push onto
 * the per-activation $tbc stack as they execute (STMT_LOCAL), and on normal
 * fall-through we close the block's own vars (down to the count that was live
 * on entry). Errors, returns, breaks and gotos are closed by those exit paths
 * directly via $close_upto — all draining the same stack, so each var is
 * closed exactly once. */
static void emit_block(CG *c, const Block *b, int depth) {
    if (count_block_close(b) == 0) {
        emit_block_stmts(c, b, depth);
        return;
    }
    int base = c->close_count;
    emit_block_stmts(c, b, depth);
    /* STMT_LOCAL bumped close_count for each <close> it emitted; close them. */
    if (c->close_count > base) emit_close_upto(c, base, b->end_line, depth);
    c->close_count = base;
}

/* Walk a block body collecting dispatch ids of every block-with-labels.
 * Output is the set of distinct ids (no duplicates because each block's
 * dispatch id is uniquely the id of its first label). On overflow this raises
 * a codegen error rather than dropping ids — a dropped id would leave its
 * $next_<id> local undeclared, producing invalid WAT. */
typedef struct {
    CG *c;
    int *out, *n, cap;
} DispatchIds;
static void collect_dispatch_ids_in(const Block *b, void *ctx) {
    DispatchIds *d = ctx;
    /* Find the first label in this block (if any) — its id is the dispatch id. */
    for (size_t i = 0; i < b->count; i++) {
        const Stmt *st = b->items[i];
        if (st->kind == STMT_LABEL) {
            if (*d->n >= d->cap) {
                cg_error(d->c, "too many label-bearing blocks in one function");
                return;
            }
            d->out[(*d->n)++] = st->as.label.block_dispatch_id;
            break;
        }
    }
    for (size_t i = 0; i < b->count && d->c->ok; i++) for_each_nested_block(b->items[i], collect_dispatch_ids_in, d);
}
static void collect_dispatch_ids(CG *c, const Block *b, int *out, int *n, int cap) {
    collect_dispatch_ids_in(b, &(DispatchIds){c, out, n, cap});
}

/* Deepest nesting of numeric/generic for-loops in a block. Each for-loop
 * adds one level; other compound statements pass their inner depth through
 * unchanged (only for-loops own $for_* scratch). The result sizes the
 * per-level scratch declarations in the function prologue. */
static void max_for_nesting_in(const Block *b, void *ctx);
static int max_for_nesting(const Block *b) {
    int best = 0;
    if (!b) return 0;
    for (size_t i = 0; i < b->count; i++) {
        const Stmt *s = b->items[i];
        int d = 0;
        for_each_nested_block(s, max_for_nesting_in, &d);
        if (s->kind == STMT_FOR_NUM || s->kind == STMT_FOR_GEN) d++;
        if (d > best) best = d;
    }
    return best;
}
static void max_for_nesting_in(const Block *b, void *ctx) {
    int *d = ctx, v = max_for_nesting(b);
    if (v > *d) *d = v;
}

static void note_for_gen(const Stmt *s, void *ctx) {
    if (s->kind == STMT_FOR_GEN) *(int *)ctx = 1;
}

/* Emit the per-level $for_* scratch locals for a function body (a generic
 * for's stepping state only when the body has one). */
static void emit_for_scratch_locals(WatBuilder *w, const Block *body) {
    int levels = max_for_nesting(body), gen = 0;
    walk_stmts(body, note_for_gen, &gen);
    for (int d = 0; d < levels; d++) {
        wat_appendf(w,
                    "    (local $for_stop_%d anyref) (local $for_step_%d anyref)"
                    " (local $for_next_%d anyref) (local $for_cur_%d anyref)"
                    " (local $for_skip_%d i32)\n",
                    d, d, d, d, d);
        wat_appendf(w,
                    "    (local $for_iter_%d anyref) (local $for_state_%d anyref)"
                    " (local $for_k_%d anyref)\n",
                    d, d, d);
        if (gen)
            wat_appendf(w, "    (local $for_v_%d anyref) (local $for_mode_%d i32) (local $for_pos_%d i64)\n", d, d, d);
    }
}

/* ----- function bodies -----
 * Each wasm entry of a Lua function, and $main, compiles a body the same way:
 * analyse it, declare its locals, bind the parameters (or, in $main, set up
 * the runtime), give every captured local a placeholder box, then emit the
 * statements. */

Body function_body(const CG *c, const LuaFunc *fn) {
    return (Body){
        .body = &fn->body,
        .n_locals = fn->n_locals,
        .n_params = fn->n_params,
        .captured = fn->captured,
        .func_idx = fn->func_idx,
        .func_slot = c->bind_slot ? c->bind_slot[fn->func_idx] : NULL,
        .upval_func = c->bind_upval ? c->bind_upval[fn->func_idx] : NULL,
        .is_vararg = fn->is_vararg,
    };
}

/* Make `b` the current body: run the slot analyses (seeding typed parameters
 * from `param_seed`), size the lowering temporaries, and run the goto/label
 * pre-pass, which assigns the dispatch ids body_declare_locals declares. */
void body_begin(CG *c, Body *b, const NumTy *param_seed) {
    c->cur_captured = b->captured;
    c->cur_n_locals = b->n_locals;
    c->cur_n_params = b->n_params;
    c->cur_func_idx = b->func_idx;
    c->cur_func_slot = b->func_slot;
    c->cur_upval_func = b->upval_func;
    c->cur_is_int = c->cur_is_float = c->cur_is_maybe = NULL;
    c->cur_why_int = c->cur_why_float = c->cur_why_maybe = NULL;
    b->isint = b->isfloat = b->ismaybe = NULL;
    b->why_int = b->why_float = b->why_maybe = NULL;
    b->ibox = ibox_row(c, b->func_idx);
    if (c->opt_int) {
        /* The analyses recognize direct calls (expr_is_int on EXPR_CALL needs
         * the binding maps, set just above), so a slot assigned the result of
         * an int-returning call is itself typed int. */
        size_t n = (size_t)b->n_locals;
        if (c->ex) {
            b->why_int = xcalloc(n + 1, sizeof(SlotWhy));
            b->why_float = xcalloc(n + 1, sizeof(SlotWhy));
            b->why_maybe = xcalloc(n + 1, sizeof(SlotWhy));
        }
        b->isint = xcalloc(n, 1);
        c->why_target = b->why_int;
        compute_int_slots(c, b->body, b->n_locals, b->n_params, b->captured, b->isint, param_seed);
        c->cur_is_int = b->isint;
        b->isfloat = xcalloc(n, 1);
        c->why_target = b->why_float;
        compute_float_slots(c, b->body, b->n_locals, b->n_params, b->captured, b->isfloat, param_seed);
        c->cur_is_float = b->isfloat;
        b->ismaybe = xcalloc(n, 1);
        c->why_target = b->why_maybe;
        compute_maybe_slots(c, b->body, b->n_locals, b->n_params, b->captured, b->ismaybe);
        c->why_target = NULL;
        c->cur_is_maybe = b->ismaybe;
        c->cur_why_int = b->why_int;
        c->cur_why_float = b->why_float;
        c->cur_why_maybe = b->why_maybe;
    }
    c->mt_depth = 0;
    /* Lowering also fires on opaque operands with no maybe slot in sight, so
     * the temporaries are sized whenever the specializer is on. */
    c->mt_max = c->opt_int ? block_temp_need(c, b->body) : 0;
    c->next_label_id = 0;
    la_close_bases(b->body, 0);
    la_block(c, b->body, NULL);
    b->n_close = count_fn_close(b->body);
    b->outline = body_runs_once(c, b);
    c->cur_body = b;
}

/* Declare the body's wasm locals: one per slot (typed, maybe-typed, boxed or
 * plain), the lowering temporaries, the call and assignment scratch, the fast
 * entry's argument registers, the to-be-closed and for-loop bookkeeping, the
 * vararg array, and one dispatch index per label-bearing block. */
void body_declare_locals_of(CG *c, const Body *b, const unsigned char *slots, int fast, int vararg) {
    WatBuilder *w = c->w;
    for (int i = 0; i < b->n_locals; i++) {
        if (slots && !slots[i]) continue;
        switch (slot_rep(b, i)) {
        case REP_I64: wat_appendf(w, "    (local $L%d i64)\n", i); break;
        case REP_F64: wat_appendf(w, "    (local $L%d f64)\n", i); break;
        case REP_MAYBE:
            wat_appendf(w, "    (local $L%d anyref) (local $Lt%d i32) (local $Li%d i64) (local $Lf%d f64)\n",
                        i, i, i, i);
            break;
        case REP_BOX: wat_appendf(w, "    (local $L%d (ref $Box))\n", i); break;
        case REP_IBOX: wat_appendf(w, "    (local $L%d (ref $IBox))\n", i); break;
        case REP_ANY: wat_appendf(w, "    (local $L%d anyref)\n", i); break;
        }
    }
    for (int k = 0; k < c->mt_max; k++)
        wat_appendf(w, "    (local $mt%d anyref) (local $mg%d i32) (local $mi%d i64) (local $mf%d f64)\n",
                    k, k, k, k);
    if (c->check) wat_append(w, "    (local $pc_g anyref)\n");
    wat_append(w, "    (local $tmp_any anyref)\n"
                  "    (local $tmp_args (ref null $ArgArr))\n"
                  "    (local $tmp_clo (ref null $LuaClosure))\n"
                  "    (local $tmp_callee anyref)\n"
                  "    (local $tmp_tab (ref null $LuaTable))\n"
                  "    (local $tmp_lhs_t (ref null $ArgArr))\n"
                  "    (local $tmp_lhs_k (ref null $ArgArr))\n");
    if (c->opt_int) emit_ix_locals(w);
    if (fast) wat_append(w, "    (local $ta0 anyref) (local $ta1 anyref) (local $ta2 anyref) (local $ta3 anyref)\n");
    emit_tbc_locals(w, b->n_close > 0);
    emit_for_scratch_locals(w, b->body);
    c->n_spec_locals = c->opt_int ? spec_pool(b->body) : 0;
    for (int k = 0; k < c->n_spec_locals; k++) wat_appendf(w, "    (local $svf%d f64) (local $svi%d i64)\n", k, k);
    c->n_hoist_locals = c->n_spec_locals < HOIST_MAX ? c->n_spec_locals : HOIST_MAX;
    for (int k = 0; k < c->n_hoist_locals; k++)
        wat_appendf(w,
                    "    (local $hfa%d (ref null $FArr)) (local $hia%d (ref null $I64Arr))"
                    " (local $hta%d (ref null $TArr)) (local $hal%d i32)\n",
                    k, k, k, k);
    if (c->opt_int) {
        int lv = max_for_nesting(b->body);
        for (int d = 0; d < lv; d++)
            wat_appendf(w, "    (local $ifor_stop_%d i64) (local $ifor_step_%d i64)"
                           " (local $ifor_next_%d i64)\n",
                        d, d, d);
        /* a restartable version's restart count, by the for loops around it
         * (a while inside lv of them uses $for_rs_<lv>) */
        for (int d = 0; d <= lv; d++) wat_appendf(w, "    (local $for_rs_%d i32) (local $fvc_%d i32)\n", d, d);
    }
    /* Non-null: the prologue always writes $varargs before first use. */
    if (vararg) wat_append(w, "    (local $varargs (ref $ArgArr))\n");
    /* One i32 per dispatch block, which STMT_GOTO sets and emit_block's
     * br_table reads. Default zero: the first dispatch lands in segment 0. */
    int bids[MAX_DISPATCH_IDS];
    int n = 0;
    collect_dispatch_ids(c, b->body, bids, &n, MAX_DISPATCH_IDS);
    for (int i = 0; i < n; i++) wat_appendf(w, "    (local $next_%d i32)\n", bids[i]);
}

void body_declare_locals(CG *c, const Body *b, int fast, int vararg) {
    body_declare_locals_of(c, b, NULL, fast, vararg);
    /* The caller's side of an outlined loop: its status, and what a `return`
     * inside it hands back. */
    if (b->outline || c->opt_int) {
        const char *rt = ol_ret_type(c);
        wat_append(c->w, "    (local $olc_st i32)\n");
        if (rt) wat_appendf(c->w, "    (local $olc_ret %s)\n", rt);
    }
}

/* Box the captured locals, set up the to-be-closed bookkeeping and emit the
 * statements (after the parameters are bound). */
void body_emit(CG *c, const Body *b) {
    /* Initialise every captured local that isn't a parameter to a
     * placeholder $Box. Lua semantics guarantees a local's declaration
     * runs before any reference, but with dispatch-table goto lowering
     * the wasm validator can't always prove that statically. A placeholder
     * keeps the slot non-null; the real `local x = …` statement replaces
     * the box, and any closure captured at that point holds the fresh
     * one — no observable difference from the old eager-only-on-decl scheme. */
    for (int i = b->n_params; i < b->n_locals; i++)
        if (b->captured && b->captured[i]) wat_appendf(c->w, "    (local.set $L%d %s)\n", i, box_placeholder(b, i));
    if (b->n_close > 0) emit_tbc_init(c->w, b->n_close);
    if (c->ok) emit_close_body(c, b->body, b->n_close > 0, 2);
}

void body_end(CG *c, Body *b) {
    free(b->isint);
    free(b->isfloat);
    free(b->ismaybe);
    free(b->why_int);
    free(b->why_float);
    free(b->why_maybe);
    c->cur_is_int = c->cur_is_float = c->cur_is_maybe = NULL;
    c->cur_why_int = c->cur_why_float = c->cur_why_maybe = NULL;
    c->cur_captured = NULL;
    c->cur_n_locals = c->cur_n_params = 0;
    c->cur_func_idx = -1;
    c->cur_func_slot = c->cur_upval_func = NULL;
    c->mt_max = c->mt_depth = 0;
    c->cur_body = NULL;
}
