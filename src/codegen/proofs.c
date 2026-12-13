/* --check-proofs (codegen.h): the compiled code checks, as it runs, what the
 * compiler proved about it, and traps with a message where a proof doesn't
 * hold — a bug in lua2wasm, never in the program.
 *
 * What is checked:
 *   - every typed arithmetic operator and comparison (i64 / f64, emitted
 *     inline) against the runtime helper the boxed fallback calls on the same
 *     operands: the value and its subtype must match;
 *   - every checked (maybe-typed) operator whose operands turn out to be
 *     numbers, the same way;
 *   - every read of a stdlib name the program can't replace (compute_frozen)
 *     against the lookup it stands for;
 *   - every function outlined as running at most once (compute_run_once):
 *     a second entry fails.
 * The typed operators go through helper functions generated here from the
 * same opcode tables the inline paths use (int_binop_native & co., expr.c),
 * so a helper computes exactly what the unchecked code computes;
 *   - every direct call: its closure must be the function it was compiled to
 *     reach (a closure's $fid is its function's index; a funcref has no
 *     identity test of its own);
 *   - every `#` proved raw: its operand must be a string or a table without
 *     a metatable;
 *   - every call or metamethod the unchecked code takes from a closure's
 *     global ($clo<f>, a function whose closure is made at most once): the
 *     lookup it skips must find that closure. */
#include "internal.h"

int codegen_check_proofs;

/* Has helper `name` been defined yet? (Defines it when not, as far as the
 * set goes; the caller appends the definition.) */
static int pc_once(CG *c, const char *name) {
    for (int i = 0; i < c->pc_n; i++)
        if (strcmp(c->pc_names[i], name) == 0) return 1;
    if (c->pc_n == c->pc_cap) {
        c->pc_cap = c->pc_cap ? c->pc_cap * 2 : 32;
        c->pc_names = xrealloc(c->pc_names, sizeof(char *) * (size_t)c->pc_cap);
    }
    size_t n = strlen(name) + 1;
    c->pc_names[c->pc_n] = xmalloc(n);
    memcpy(c->pc_names[c->pc_n++], name, n);
    return 0;
}

/* The constant string `s` as an expression (a hoisted global). */
static void pc_str(CG *c, const char *s, char *buf, size_t cap) {
    char kb[96];
    snprintf(buf, cap, "%s", kstr_expr(c, s, strlen(s), kb, sizeof kb));
}

const char *pc_msg(CG *c, int line, const char *what, char *buf, size_t cap) {
    char m[200];
    snprintf(m, sizeof m, "lua2wasm --check-proofs: %s:%d: %s gave ", c->src_name, line, what);
    pc_str(c, m, buf, cap);
    return buf;
}

/* The separator and tail of a check's message (see $proof_check). */
static void pc_sep_tail(CG *c, char *sep, size_t sc, char *tail, size_t tc) {
    pc_str(c, " inline, but the runtime gives ", sep, sc);
    pc_str(c, "\n", tail, tc);
}

static void pc_box(char *out, size_t cap, const char *ty, const char *v) {
    if (strcmp(ty, "i64") == 0) snprintf(out, cap, "(call $make_int %s)", v);
    else if (strcmp(ty, "f64") == 0) snprintf(out, cap, "(call $make_float %s)", v);
    else snprintf(out, cap, "(select (result anyref) (global.get $g_true) (global.get $g_false) %s)", v);
}

const char *pc_helper(CG *c, const char *name, const char *ta, const char *tb, const char *rt, const char *native,
                      const char *generic) {
    if (pc_once(c, name)) return name;
    char sep[96], tail[96], br[160], ba[96], bb[96];
    pc_sep_tail(c, sep, sizeof sep, tail, sizeof tail);
    pc_box(br, sizeof br, rt, "(local.get $r)");
    pc_box(ba, sizeof ba, ta, "(local.get $a)");
    if (tb) pc_box(bb, sizeof bb, tb, "(local.get $b)");
    WatBuilder *w = &c->pc_defs;
    wat_appendf(w, "  (func %s (param $a %s)", name, ta);
    if (tb) wat_appendf(w, " (param $b %s)", tb);
    wat_appendf(w, " (param $msg anyref) (result %s) (local $r %s)\n", rt, rt);
    wat_appendf(w, "    (local.set $r %s)\n", native);
    wat_appendf(w, "    (call $proof_check %s (call %s %s%s%s) (local.get $msg) %s %s)\n", br, generic, ba, tb ? " " : "",
                tb ? bb : "", sep, tail);
    wat_append(w, "    (local.get $r))\n");
    return name;
}

const char *pc_maybe_cmp(CG *c, BinOp op) {
    static char name[48];
    snprintf(name, sizeof name, "$pc_mcmp_%s", binop_helper(op) + 5);
    if (pc_once(c, name)) return name;
    char sep[96], tail[96];
    pc_sep_tail(c, sep, sizeof sep, tail, sizeof tail);
    wat_appendf(&c->pc_defs,
                "  (func %s (param $r i32) (param $a anyref) (param $b anyref) (param $msg anyref) (result i32)\n"
                "    (if (i32.and (i32.or (call $is_int (local.get $a)) (call $is_float (local.get $a)))\n"
                "                 (i32.or (call $is_int (local.get $b)) (call $is_float (local.get $b))))\n"
                "      (then (call $proof_check\n"
                "        (select (result anyref) (global.get $g_true) (global.get $g_false) (local.get $r))\n"
                "        (call %s (local.get $a) (local.get $b)) (local.get $msg) %s %s)))\n"
                "    (local.get $r))\n",
                name, binop_helper(op), sep, tail);
    return name;
}

void pc_maybe_pre(CG *c, const char *generic, const char *ta, const char *tb, const char *box_a, const char *box_b,
                  int depth) {
    if (tb) {
        emit_linef(c, depth, "(local.set $pc_g (if (result anyref) (i32.and (i32.ne %s (i32.const 0)) (i32.ne %s (i32.const 0)))\n",
                   ta, tb);
        emit_linef(c, depth + 1, "(then (call %s %s %s)) (else (ref.null any))))\n", generic, box_a, box_b);
    } else {
        emit_linef(c, depth, "(local.set $pc_g (if (result anyref) (i32.ne %s (i32.const 0))\n", ta);
        emit_linef(c, depth + 1, "(then (call %s %s)) (else (ref.null any))))\n", generic, box_a);
    }
}

void pc_maybe_post(CG *c, const char *box_d, int line, const char *what, int depth) {
    char msg[96], sep[96], tail[96];
    pc_msg(c, line, what, msg, sizeof msg);
    pc_sep_tail(c, sep, sizeof sep, tail, sizeof tail);
    emit_linef(c, depth, "(if (i32.eqz (ref.is_null (local.get $pc_g)))\n");
    emit_linef(c, depth + 1, "(then (call $proof_check %s (local.get $pc_g) %s %s %s)))\n", box_d, msg, sep, tail);
}

void pc_frozen_open(CG *c, int fb, int depth) {
    if (!pc_once(c, "$pc_frozen"))
        wat_append(&c->pc_defs,
                   "  (func $pc_frozen (param $g anyref) (param $real anyref) (param $msg anyref) (result anyref)\n"
                   "    (if (i32.eqz (ref.eq (ref.cast (ref null eq) (local.get $g)) "
                   "(ref.cast (ref null eq) (local.get $real))))\n"
                   "      (then (call $proof_failed (local.get $msg))))\n"
                   "    (local.get $g))\n");
    emit_line(c, depth, "(call $pc_frozen\n");
    emit_linef(c, depth + 1, "(global.get $g_%s)\n", builtin_func_name(fb) + 1);
}

void pc_frozen_close(CG *c, const Expr *e, int depth) {
    char m[200], kb[96];
    const char *name = e->kind == EXPR_VAR ? builtin_name(e->as.var.idx) : NULL;
    if (name) {
        snprintf(m, sizeof m,
                 "lua2wasm --check-proofs: %s:%d: `%s` was proven never replaced, but _G holds another value\n",
                 c->src_name, e->line, name);
    } else {
        const Expr *t = e->as.index.table, *k = e->as.index.key;
        snprintf(m, sizeof m,
                 "lua2wasm --check-proofs: %s:%d: `%.*s.%.*s` was proven never replaced, but its table holds "
                 "another value\n",
                 c->src_name, e->line, (int)t->as.var.name_len, t->as.var.name, (int)k->as.s.len, k->as.s.bytes);
    }
    emit_linef(c, depth + 1, "%s\n", kstr_expr(c, m, strlen(m), kb, sizeof kb));
    emit_line(c, depth, ")\n");
}

void pc_run_once(CG *c, const LuaFunc *fn) {
    char m[200], kb[96];
    snprintf(m, sizeof m, "lua2wasm --check-proofs: %s:%d: a function proven to run at most once ran again\n",
             c->src_name, fn->line);
    wat_appendf(c->w, "    (if (global.get $pc_once_%d) (then (call $proof_failed %s)))\n", fn->func_idx,
                kstr_expr(c, m, strlen(m), kb, sizeof kb));
    wat_appendf(c->w, "    (global.set $pc_once_%d (i32.const 1))\n", fn->func_idx);
    char g[32];
    snprintf(g, sizeof g, "$pc_once_%d", fn->func_idx);
    if (!pc_once(c, g)) wat_appendf(&c->pc_defs, "  (global %s (mut i32) (i32.const 0))\n", g);
}

void pc_finish(CG *c) {
    if (c->check) wat_append(c->w, wat_cstr(&c->pc_defs));
    wat_free(&c->pc_defs);
    for (int i = 0; i < c->pc_n; i++) free(c->pc_names[i]);
    free(c->pc_names);
}

/* `(call $pc_fid <closure>` ... the rest: the function the direct call was
 * compiled for, and the message if the closure is another's. */
void pc_fid_close(CG *c, int line, const LuaFunc *K, int depth) {
    if (!pc_once(c, "$pc_fid"))
        wat_append(&c->pc_defs, "  (func $pc_fid (param $f (ref $LuaClosure)) (param $want i32) (param $msg anyref)"
                                " (result (ref $LuaClosure))\n"
                                "    (if (i32.ne (struct.get $LuaClosure $fid (local.get $f)) (local.get $want))\n"
                                "      (then (call $proof_failed (local.get $msg))))\n"
                                "    (local.get $f))\n");
    char what[160], mb[160];
    snprintf(what, sizeof what, "lua2wasm --check-proofs: %s:%d: a direct call to the function at line %d reached another\n",
             c->src_name, line, K->line);
    pc_str(c, what, mb, sizeof mb);
    emit_linef(c, depth, "(i32.const %d) %s)\n", K->func_idx, mb);
}

/* `(call $pc_clo <closure>` ... the rest: the closure a pinned call or
 * metamethod looked up must be K's one closure, the one its $clo<K> keeps
 * (compute_closure_once, layout_call_raw), which the unchecked code uses. */
void pc_clo_close(CG *c, int line, const LuaFunc *K, int depth) {
    if (!pc_once(c, "$pc_clo"))
        wat_append(&c->pc_defs, "  (func $pc_clo (param $f (ref $LuaClosure)) (param $want (ref null $LuaClosure))"
                                " (param $msg anyref) (result (ref $LuaClosure))\n"
                                "    (if (i32.eqz (ref.eq (local.get $f) (local.get $want)))\n"
                                "      (then (call $proof_failed (local.get $msg))))\n"
                                "    (local.get $f))\n");
    char what[200], mb[200];
    snprintf(what, sizeof what,
             "lua2wasm --check-proofs: %s:%d: the function at line %d has another closure than the one kept\n",
             c->src_name, line, K->line);
    pc_str(c, what, mb, sizeof mb);
    emit_linef(c, depth, "(global.get $clo%d) %s)\n", K->func_idx, mb);
}

/* `(call $pc_spec_get <table> <key>` ... the rest: a speculated read past
 * its loop's boundary was checked there; it must still be a float in the
 * table's array part. */
void pc_spec_close(CG *c, int line, const char *fam, int ints, int depth) {
    char name[32];
    snprintf(name, sizeof name, "$pc_spec_%s_get", fam);
    if (!pc_once(c, name))
        wat_appendf(&c->pc_defs,
                    "  (func %s (param $t anyref) (param $k i64) (param $msg anyref) (result %s)\n"
                    "    (if (i32.eqz (call $spec_%s_valid (local.get $t) (local.get $k)))\n"
                    "      (then (call $proof_failed (local.get $msg))))\n"
                    "    (call $spec_%s_get (local.get $t) (local.get $k)))\n",
                    name, ints ? "i64" : "f64", fam, fam);
    char what[160], mb[160];
    snprintf(what, sizeof what, "lua2wasm --check-proofs: %s:%d: an element checked as %s is no longer one\n",
             c->src_name, line, ints ? "an integer" : "a float");
    pc_str(c, what, mb, sizeof mb);
    emit_linef(c, depth, "%s)\n", mb);
}

/* `(call $pc_len_raw <operand>` ... the rest: the message if the operand of
 * a `#` proved raw (layout.c, prove_len) is neither a string nor a table
 * without a metatable. */
void pc_len_raw_close(CG *c, int line, int depth) {
    if (!pc_once(c, "$pc_len_raw"))
        wat_append(&c->pc_defs, "  (func $pc_len_raw (param $v anyref) (param $msg anyref) (result anyref)\n"
                                "    (if (ref.test (ref $LuaString) (local.get $v)) (then (return (local.get $v))))\n"
                                "    (if (ref.test (ref $LuaTable) (local.get $v))\n"
                                "      (then (if (ref.is_null (struct.get $LuaTable $meta\n"
                                "                   (ref.cast (ref $LuaTable) (local.get $v))))\n"
                                "              (then (return (local.get $v))))))\n"
                                "    (call $proof_failed (local.get $msg))\n"
                                "    (local.get $v))\n");
    char what[160], mb[160];
    snprintf(what, sizeof what,
             "lua2wasm --check-proofs: %s:%d: a `#` proved raw reached a value that may have __len\n", c->src_name,
             line);
    pc_str(c, what, mb, sizeof mb);
    emit_linef(c, depth, "%s)\n", mb);
}

/* `(call $pc_spec_<fam>_cached <table> <key> <cached>` ... the rest: a read
 * past its loop's boundary, fetched there into a local, must still be that
 * element, with that value. */
void pc_spec_cached_close(CG *c, int line, const char *fam, int ints, int depth) {
    char name[40];
    snprintf(name, sizeof name, "$pc_spec_%s_cached", fam);
    if (!pc_once(c, name)) {
        /* compared as bits: a NaN is still the same value */
        char now[96], want[64];
        snprintf(now, sizeof now, ints ? "(call $spec_%s_get (local.get $t) (local.get $k))" : "(i64.reinterpret_f64 (call $spec_%s_get (local.get $t) (local.get $k)))",
                 fam);
        snprintf(want, sizeof want, ints ? "(local.get $v)" : "(i64.reinterpret_f64 (local.get $v))");
        wat_appendf(&c->pc_defs,
                    "  (func %s (param $t anyref) (param $k i64) (param $v %s) (param $msg anyref) (result %s)\n"
                    "    (if (i32.eqz (call $spec_%s_valid (local.get $t) (local.get $k)))\n"
                    "      (then (call $proof_failed (local.get $msg))))\n"
                    "    (if (i64.ne %s %s)\n"
                    "      (then (call $proof_failed (local.get $msg))))\n"
                    "    (local.get $v))\n",
                    name, ints ? "i64" : "f64", ints ? "i64" : "f64", fam, now, want);
    }
    char what[160], mb[160];
    snprintf(what, sizeof what, "lua2wasm --check-proofs: %s:%d: an element fetched at its loop's boundary changed\n",
             c->src_name, line);
    pc_str(c, what, mb, sizeof mb);
    emit_linef(c, depth, "%s)\n", mb);
}

const char *pc_static_msg(CG *c, const char *text, char *buf, size_t cap) {
    pc_str(c, text, buf, cap);
    return buf;
}

static void pc_define_exact_f64(CG *c) {
    if (pc_once(c, "$pc_exact_f64")) return;
    wat_append(&c->pc_defs,
               "  (func $pc_exact_f64 (param $v i64) (param $msg anyref) (result f64)\n"
               "    (if (i64.gt_u (i64.add (local.get $v) (i64.const 9007199254740992)) (i64.const 18014398509481984))\n"
               "      (then (call $proof_failed (local.get $msg))))\n"
               "    (f64.convert_i64_s (local.get $v)))\n");
}

void pc_exact_f64_close(CG *c, int line, int depth) {
    pc_define_exact_f64(c);
    char what[160], mb[160];
    snprintf(what, sizeof what,
             "lua2wasm --check-proofs: %s:%d: an integer promoted to float exceeded 2^53\n", c->src_name, line);
    pc_str(c, what, mb, sizeof mb);
    emit_linef(c, depth, "%s)\n", mb);
}

const char *pc_exact_f64_expr(CG *c, const char *i64_expr, int line, char *buf, size_t cap) {
    if (!c->check) {
        snprintf(buf, cap, "(f64.convert_i64_s %s)", i64_expr);
        return buf;
    }
    pc_define_exact_f64(c);
    char what[160], mb[160];
    snprintf(what, sizeof what,
             "lua2wasm --check-proofs: %s:%d: an integer promoted to float exceeded 2^53\n", c->src_name, line);
    pc_str(c, what, mb, sizeof mb);
    snprintf(buf, cap, "(call $pc_exact_f64 %s %s)", i64_expr, mb);
    return buf;
}

/* A float read that skips the tag check (design note 31: a table the layout
 * analysis proves holds floats only, or a per-iteration hoist whose guard
 * found its tag flag clear) reads no tagged integer. Wraps the read; the
 * caller closes the call with `)`. */
void pc_ftag_free_open(CG *c, int depth) {
    if (!pc_once(c, "$pc_ftag_free"))
        wat_append(&c->pc_defs, "  (func $pc_ftag_free (param $f f64) (param $msg anyref) (result f64)\n"
                                "    (if (call $ftag_is (local.get $f)) (then (call $proof_failed (local.get $msg))))\n"
                                "    (local.get $f))\n");
    emit_line(c, depth, "(call $pc_ftag_free\n");
}
void pc_ftag_free_close(CG *c, int line, int depth) {
    char what[160], mb[160];
    snprintf(what, sizeof what, "lua2wasm --check-proofs: %s:%d: a float read that skips the tag check read an integer\n",
             c->src_name, line);
    pc_str(c, what, mb, sizeof mb);
    emit_linef(c, depth, "%s)\n", mb);
}

void pc_hoist_check(CG *c, int akind, const char *tab_expr, const char *arr_local, const char *idx_i32, int line,
                    int depth) {
    if (!c->check) return;
    const char *name = akind == 1 ? "$pc_hoist_f" : akind == 2 ? "$pc_hoist_i"
                                                               : "$pc_hoist_mi";
    if (!pc_once(c, name)) {
        if (akind == 1 || akind == 2) {
            const char *aty = akind == 1 ? "$FArr" : "$I64Arr";
            const char *fld = akind == 1 ? "$farr" : "$iarr";
            wat_appendf(&c->pc_defs,
                        "  (func %s (param $tv anyref) (param $a (ref null %s)) (param $i i32) (param $msg anyref)\n"
                        "    (local $t (ref $LuaTable))\n"
                        "    (if (i32.eqz (ref.test (ref $LuaTable) (local.get $tv)))\n"
                        "      (then (call $proof_failed (local.get $msg))))\n"
                        "    (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))\n"
                        "    (if (i32.ne (struct.get $LuaTable $akind (local.get $t)) (i32.const %d))\n"
                        "      (then (call $proof_failed (local.get $msg))))\n"
                        "    (if (i32.eqz (ref.eq (struct.get $LuaTable %s (local.get $t)) (local.get $a)))\n"
                        "      (then (call $proof_failed (local.get $msg))))\n"
                        "    (if (i32.ge_u (local.get $i) (struct.get $LuaTable $alen (local.get $t)))\n"
                        "      (then (call $proof_failed (local.get $msg)))))\n",
                        name, aty, akind, fld);
        } else {
            wat_appendf(&c->pc_defs,
                        "  (func %s (param $tv anyref) (param $a (ref null $TArr)) (param $i i32) (param $msg anyref)\n"
                        "    (local $t (ref $LuaTable))\n"
                        "    (if (i32.eqz (ref.test (ref $LuaTable) (local.get $tv)))\n"
                        "      (then (call $proof_failed (local.get $msg))))\n"
                        "    (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))\n"
                        "    (if (struct.get $LuaTable $akind (local.get $t))\n"
                        "      (then (call $proof_failed (local.get $msg))))\n"
                        "    (if (i32.eqz (ref.eq (struct.get $LuaTable $arr (local.get $t)) (local.get $a)))\n"
                        "      (then (call $proof_failed (local.get $msg))))\n"
                        "    (if (i32.ge_u (local.get $i) (struct.get $LuaTable $alen (local.get $t)))\n"
                        "      (then (call $proof_failed (local.get $msg)))))\n",
                        name);
        }
    }
    char what[160], mb[160];
    snprintf(what, sizeof what, "lua2wasm --check-proofs: %s:%d: hoisted dense array invariant violated\n", c->src_name,
             line);
    pc_str(c, what, mb, sizeof mb);
    emit_linef(c, depth, "(call %s %s %s %s %s)\n", name, tab_expr, arr_local, idx_i32, mb);
}
