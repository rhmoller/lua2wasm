/* Internal interface of the code generator: the codegen context (CG), the types the
 * src/codegen/ modules share, and each module's entry points. */
#ifndef LUA2WASM_CODEGEN_INTERNAL_H
#define LUA2WASM_CODEGEN_INTERNAL_H

#include "../builtins.h"
#include "../codegen.h"
#include "../xalloc.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================
 * The code generator.
 *
 * Value representation: every Lua value is `anyref`.
 *   nil      -> (ref.null any)
 *   false    -> global $g_false   : (ref $LuaBool) struct{ i32 0 }
 *   true     -> global $g_true    : (ref $LuaBool) struct{ i32 1 }
 *   int      -> i31ref (small) | (struct.new $LuaInt i64) (overflow)
 *   float    -> (struct.new $LuaFloat f64)
 *   string   -> (struct.new $LuaString (array i8))
 *   function -> (ref $LuaClosure)
 *
 * Closure runtime:
 *   $Box       = struct { mut anyref v }     -- shared mutable cell
 *   $ArgArr    = array (mut anyref)
 *   $UpvalArr  = array (mut (ref $Box))
 *   $LuaFn     = func ((ref $LuaClosure) (ref $ArgArr)) -> (ref $ArgArr)
 *   $LuaFn1    = func ((ref $LuaClosure) anyref x4, i32 nargs) -> anyref
 *   $LuaClosure = struct { (ref $LuaFn) code, (ref $UpvalArr) upvals,
 *                          i32 weight, (ref $LuaFn1) fast }
 *
 * $code takes and returns argument arrays (any arity, all results); $fast is
 * the entry for single-result calls with at most FAST_MAX_ARGS arguments.
 *
 * Locals (and parameters) captured by an inner closure are stored in $Box
 * cells so the box can be shared and stay mutable; the parser's escape
 * analysis (LuaFunc.captured) flags which slots need boxing, and the rest
 * are emitted as plain wasm `anyref` slots (see slot_is_boxed).
 *
 * Each Lua function in source becomes a top-level wasm function named
 * `$user_N` (N = LuaFunc.func_idx). The implicit chunk becomes `$main`,
 * which has no closure/args parameters and no return value.
 * ============================================================ */

/* Nested loop break targets the codegen tracks. Exceeding it raises a codegen
 * error at the loop (never silently truncates); so do the per-block label and
 * per-function dispatch caps in stmt.c. */
#define MAX_BREAK_DEPTH 64

/* ----- constant strings (strings.c) ----- */

/* One slot of StrPool's run index. */
typedef struct {
    size_t hash;   /* FNV-1a of the run's bytes (run hashed at insert time) */
    size_t offset; /* its resolved offset in the byte array */
    size_t len;    /* its length, for collision verification */
    int used;      /* slot occupied */
} StrIdxSlot;

/* Interned bytes, deduplicated: a run already present anywhere in the pool,
 * even inside a longer one, resolves to its existing offset. */
typedef struct {
    char *bytes;
    size_t used;
    size_t cap;
    StrIdxSlot *idx;  /* open-addressing index; NULL until first insert */
    size_t idx_cap;   /* power-of-two capacity */
    size_t idx_count; /* occupied slots */
} StrPool;

/* An interned run: where its bytes sit in the pool. */
typedef struct {
    size_t offset;
    size_t len;
} StrRef;

/* ----- label-scope stack for goto / ::label:: -----
 *
 * Each block that declares one or more labels pushes a LabelScope while
 * we emit it. emit_stmt looks up `goto NAME` by walking the parent chain.
 *
 * The codegen runs a pre-pass that fills in
 * Stmt.as.label.{id,segment_idx,block_dispatch_id,target_segment_idx} so
 * emit_block can wrap each label-bearing block in a (loop $dispatch_BID)
 * and route gotos through a br_table on $next_BID. */
typedef struct LabelScope {
    Stmt **labels; /* pointers to STMT_LABEL nodes in this block */
    int n;
    int cur_idx; /* updated during walk: current stmt index */
    struct LabelScope *parent;
} LabelScope;

/* ----- whole-program numeric signatures (opt >= 1) -----
 * Parameter + return unboxing. In Lua 5.5 integer and float are distinct types
 * (3*3 == 9 but 3.0*3.0 == 9.0), so they are *incomparable*: a value seen as
 * both must stay boxed (NT_ANY) — unboxing it to one machine type would change
 * the result. The lattice is therefore NT_UNSET (top, "no evidence yet") above
 * the two incomparable concretes NT_INT / NT_FLOAT, above NT_ANY (bottom). */
typedef enum { NT_ANY = 0,
               NT_INT,
               NT_FLOAT,
               NT_UNSET } NumTy;
#define CLONE_MAX        4
#define CLONE_MAX_PARAMS 4

typedef struct {
    NumTy param_ty[CLONE_MAX_PARAMS];
    NumTy ret_ty;
    unsigned char cell[CLONE_MAX_PARAMS];
} FuncClone;

typedef struct {
    NumTy *param_ty; /* [n_params]; NULL when n_params == 0 */
    int n_params;
    NumTy ret_ty; /* single-value return type, NT_ANY if not monomorphic */
    int has_site; /* a direct-call site somewhere targets this function */
    /* [n_params] An NT_ANY parameter the direct entries take as a maybe
     * cell (tag i32, i64, f64, boxed anyref; tag 0: the boxed value), so a
     * number needn't be boxed to be passed: some direct site passes a number
     * or arithmetic, and the function computes with it or stores it into an
     * unboxed table field. While inferring: a candidate (not reassigned or
     * captured) that some site has passed a number. */
    unsigned char *cell;
    unsigned char *num_hint; /* inference only: a site passed a number or arithmetic */
    int n_clones;
    FuncClone clones[CLONE_MAX];
} FuncSig;

/* --explain: why a slot analysis dropped a local (the first store that
 * contradicted it). */
typedef enum {
    WHY_NONE = 0,
    WHY_VALUE,      /* a single store of `value`, which isn't of the type */
    WHY_NO_VALUE,   /* `local x` with no value: it starts as nil */
    WHY_MULTI,      /* a store of several values, or of a call's results */
    WHY_CLOSE,      /* a <close> variable */
    WHY_FOR_GEN,    /* a variable of a generic for */
    WHY_FOR_NUM,    /* the control variable of a numeric for (not an integer loop) */
    WHY_LOCAL_FUNC, /* `local function` */
    WHY_KEY_CALL,   /* (maybe) a table-key-only local stored from a call */
} WhyKind;
typedef struct {
    WhyKind kind;
    int line;
    const Expr *value; /* WHY_VALUE / WHY_KEY_CALL: the stored expression */
} SlotWhy;

/* --explain: what one operation, call, global read or table read compiled
 * to (explain.c). */
enum { OPC_NATIVE,
       OPC_TESTED,
       OPC_GENERIC }; /* operators */
enum { CALL_DIRECT,
       CALL_INDIRECT }; /* calls */
enum { IDX_CONST,
       IDX_ARRAY,
       IDX_KEY }; /* table reads */
typedef struct Explain Explain;
typedef struct Counts Counts;
/* Tree-shaking (module.c): on (the program is globally closed), off (it can
 * reach builtins by name), or forced off-limits (--force-tree-shake). */
enum { TS_ON,
       TS_OFF,
       TS_FORCED };
typedef struct {
    int line; /* the first mention of _G / _ENV / load / require */
    char name[16];
    int count; /* how many there are */
} TreeShakeEscape;

/* The wasm functions one Lua function compiles to. */
typedef enum {
    ENTRY_GENERIC, /* $user_N: (closure, argument array) -> result array — the closure's $code */
    ENTRY_FAST,    /* $user_N_f: $LuaFn1 — up to FAST_MAX_ARGS arguments in registers, one result */
    ENTRY_DIRECT,  /* $user_N_da: typed arguments, result array (multi-value direct-call sites) */
    ENTRY_DIRECT1, /* $user_N_da1: typed arguments, one typed result (single-value sites) */
} FnEntry;

/* ----- codegen context ----- */
typedef struct {
    WatBuilder *w;
    const ParseResult *pr; /* for VAR_GLOBAL name lookup */
    StrPool strs;
    /* Hoisted constant strings: every compile-time string literal or key of at
     * most KSTR_MAX bytes becomes one immutable module global
     * ($kstr_<offset>_<len>) carrying its bytes (array.new_fixed) and its
     * precomputed hash — allocated once at instantiation, not at every
     * evaluation, and the same object at every site that spells the same
     * literal (so table lookups hit on identity). `kstrs` dedups the bytes;
     * `kstr_list` records each distinct (offset,len) for the declarations
     * emitted at the module tail. Longer literals stay in $str_data. */
    StrPool kstrs;
    StrRef *kstr_list;
    size_t kstr_n, kstr_cap;
    /* Runtime function the stdlib bootstrap uses to install _G / library
     * entries: "$tab_bootstrap_set" (append-only, lets DCE drop the table
     * write path) when the program writes no tables of its own, else the
     * general "$tab_set". Chosen in codegen_module; see program_writes_table. */
    const char *tab_set_fn;
    int next_label;
    int in_main;                       /* 1 while emitting $main body, 0 inside user fn */
    int break_labels[MAX_BREAK_DEPTH]; /* break targets for nested while/for/repeat */
    int break_depth;
    /* To-be-closed (<close>) handling for the function being emitted. All
     * closing is data-driven through a per-activation $Tbc stack at runtime;
     * codegen only tracks how many to-be-closed vars are lexically in scope so
     * it can tell $close_upto a target depth. `close_count` is the live count
     * at the current emission point (== runtime $tbc.len, since Lua forbids
     * jumping into a to-be-closed scope). `break_close_count[d]` snapshots
     * close_count at loop d's entry, so `break` closes only the loop's own
     * vars. The function prologue allocates $tbc only when the body declares a
     * to-be-closed variable; emit_close_upto is reached only when count>0, so
     * $tbc is always present where used. */
    int close_count;
    int break_close_count[MAX_BREAK_DEPTH];
    int for_depth; /* nesting depth of numeric/generic for-loops;
                    * indexes per-level $for_* scratch locals so a
                    * nested loop can't clobber the enclosing loop's
                    * stop/step or iterator state */
    /* Escape-analysis context for the currently-emitted body: cur_captured[s]
     * != 0 means slot s must be heap-boxed (some descendant function captures
     * it); cur_captured[s] == 0 lets the slot be a plain wasm anyref. Set
     * before emitting either a user function body or the main chunk. */
    const unsigned char *cur_captured;
    int cur_n_locals;
    /* Integer/float specialization (on by default; -O0 disables). When on,
     * cur_is_int[s] != 0 marks a local slot proven to hold only integers; it
     * is declared as an unboxed i64 and integer arithmetic on it is emitted as
     * inline i64 ops, boxed to a Lua value only at use-site boundaries. */
    int opt_int;
    const unsigned char *cur_is_int;
    const unsigned char *cur_is_float; /* slots proven float-only -> unboxed f64 */
    /* Maybe-typed slots (docs/design/22-maybe-typed-locals.md): cur_is_maybe[s]
     * != 0 marks a local emitted as a (tag, i64, f64, anyref) quadruple that
     * speculates int/float with a boxed fallback. mt_depth is the number of
     * lowering temporaries in use at the current emission point; mt_max the
     * count declared for the function (a pre-pass upper bound). */
    const unsigned char *cur_is_maybe;
    /* During compute_maybe_slots: candidates whose only numeric use is as a
     * table key (see maybe_kill_stmt). */
    const unsigned char *maybe_key_only;
    int mt_depth;
    int mt_max;
    /* Direct calls: cur_func_slot[s] != NULL means local slot s is statically
     * bound to that LuaFunc (its row of bind_slot, below), so a call f(args) of
     * matching arity can skip the $ArgArr and invoke one of the function's
     * direct entries ($user_N_da / _da1). */
    const LuaFunc **cur_func_slot;
    FnEntry entry;     /* the entry whose body is being emitted (GENERIC for main) */
    int n_ctor_shapes; /* table-constructor sites with a cached shape ($cshape_N) */
    int n_ics;         /* constant-key access sites with an inline cache ($ic_N) */
    int n_mics;        /* method-call sites with an inline cache ($mic_N) */
    NumTy cur_ret_ty;  /* result type of the $user_N_da1 body being emitted */
    /* Whole-program inferred signatures, indexed by func_idx (opt_int only). */
    FuncSig *sigs;
    int n_sigs;
    /* Global direct-call binding maps (opt_int): which LuaFunc a local slot /
     * upvalue of each function statically (and stably) resolves to. Unlike the
     * per-body func-slot scan these include captured-but-never-reassigned
     * functions, so self-recursive `local function`s become direct-call targets.
     * bind_slot/bind_upval are indexed by func_idx; main's locals live in
     * main_slot_func (main has no upvalues). */
    const LuaFunc ***bind_slot;
    const LuaFunc ***bind_upval;
    const LuaFunc **main_slot_func;
    int n_binds;                    /* length of bind_slot/bind_upval, set by their allocator */
    int cur_func_idx;               /* func_idx of the body being emitted; -1 = main */
    const LuaFunc **cur_upval_func; /* upvalue->LuaFunc map for that body */
    int cur_n_params;
    /* goto/label state */
    int next_label_id;       /* fresh per function body */
    LabelScope *label_scope; /* innermost first */
    /* When set, the program observes no runtime state ($stdlib_init builds
     * nothing it can reach), so $main omits the `(call $stdlib_init)` and DCE
     * cascade-drops the runtime. Set from compute_live_set's needs_runtime. */
    int skip_runtime_init;
    /* The body being emitted (body_begin .. body_end). */
    const struct Body *cur_body;
    /* Run-once loop outlining (outline.c). While the function of an outlined
     * loop is emitted, ol_active is set and ol_loop is that loop: it resumes
     * and suspends, the loops inside it count down the chunk budget, and a
     * `return` hands its value to the caller. The finished functions wait in
     * ol_pending until the enclosing function is complete. */
    const Stmt *ol_loop;
    int ol_active;
    int ol_break_base; /* break_depth outside ol_loop */
    int ol_resumed;    /* ol_loop is a nested loop's resumed copy (whose children stay inline) */
    int n_outlined;    /* $ol_N functions so far */
    WatBuilder ol_pending;
    unsigned char *run_once; /* by func_idx: the function provably runs at most once */
    unsigned char *clo_once; /* by func_idx: at most one closure of it is ever made (compute_closure_once) */
    /* A restartable float version being emitted (stmt.c, SpecLoop): its
     * speculated element reads; NULL otherwise. for_resume: the next numeric
     * for continues from its counter's current value, its setup done. */
    struct SpecLoop *spec;
    int for_resume;
    /* for_setup: the next numeric for emits its setup only (counter, limit,
     * step); for_again: its back edge goes to $again_<for_again> instead
     * (one iteration, then the version's entry checks again). */
    int for_setup, for_again;
    int while_again;           /* the next while's back edge goes to $again_<while_again> (one iteration) */
    int n_spec_locals;         /* $svf<k> / $svi<k> declared in the current function (spec_caches) */
    int n_hoist_locals;        /* $hfa<k> / $hia<k> / $hal<k> declared in the current function */
    unsigned char *float_pure; /* by func_idx: fn_float_pure's answers (1 yes, 2 no, 3 in progress) */
    unsigned char *inlined_fn; /* by func_idx: 1 when ast_inline_pass inlined at least one call to it */
    /* Int boxes (analysis.c, compute_ibox): captured locals held in an $IBox,
     * by slot — ibox_fn[func_idx] for a function, ibox_main for the main
     * chunk. NULL until computed (signature inference runs without them). */
    unsigned char **ibox_fn;
    unsigned char *ibox_main;
    int n_ibox_fn;
    /* --explain (explain.c): the report being built (NULL: off); while a body's
     * analyses run, where they record why slots are dropped (why_target); and
     * the reasons for the body being emitted, per analysis. */
    Explain *ex;
    /* --count / --explain --counts (count.c): the counted sites (NULL: off). */
    Counts *cnt;
    /* Table layouts (layout.c), NULL before layout_analyze. */
    struct Layouts *lay;
    /* While a float version of a loop is emitted (stmt.c,
     * emit_float_version): by slot, the maybe-typed locals it treats as
     * floats; NULL otherwise. fv_abort: something in it couldn't be. */
    const unsigned char *fview;
    int fv_abort;
    int fv_for_depth;
    /* The version's first statement, `a = ...`, after which an integer `a`
     * it converted on entry is a float in Lua too ($fvc_<fv_conv_depth>
     * cleared); NULL when it converted none. */
    const Stmt *fv_conv_stmt;
    int fv_conv_depth;
    SlotWhy *why_target;
    const SlotWhy *cur_why_int, *cur_why_float, *cur_why_maybe;
    /* A forced tree-shake of a program that can reach builtins by name:
     * removed builtins get stubs that raise ($builtin_removed). */
    int stub_removed;
    /* Read-only stdlib names (module.c, compute_frozen): by global index, the
     * library tables nothing can store into; by builtin index, the top-level
     * builtins nothing reassigns. NULL: none (-O0, or not globally closed). */
    unsigned char *frozen_lib, *frozen_builtin;
    /* --check-proofs (proofs.c): on (1), or on with integer `+` deliberately
     * wrong inline (2, a test of the checks); the helpers it has generated
     * (names, definitions); the source name its messages give. */
    int check;
    int no_freeze; /* emitting the lookup a frozen read stands for */
    WatBuilder pc_defs;
    char **pc_names;
    int pc_n, pc_cap;
    const char *src_name;
    char err[256];
    int ok;
} CG;

/* A function body being compiled — one wasm entry of a Lua function, or the
 * main chunk (see body_begin in stmt.c). */
typedef struct Body {
    const Block *body;
    int n_locals, n_params;
    const unsigned char *captured;            /* escape analysis: slots held in a $Box */
    int func_idx;                             /* -1 for the main chunk */
    const LuaFunc **func_slot, **upval_func;  /* direct-call binding maps */
    unsigned char *isint, *isfloat, *ismaybe; /* slot analyses (NULL at -O0) */
    const unsigned char *ibox;                /* captured slots held in an $IBox (NULL: none) */
    int n_close;                              /* to-be-closed locals */
    int is_vararg;
    int outline;                              /* runs once: its outermost loops become resumable functions (outline.c) */
    SlotWhy *why_int, *why_float, *why_maybe; /* --explain: why each slot was dropped (NULL: off) */
} Body;

/* How a body keeps local slot i: the wasm local(s) body_declare_locals gives it. */
typedef enum {
    REP_ANY,   /* $L<i> anyref */
    REP_BOX,   /* $L<i> (ref $Box): captured by a closure */
    REP_IBOX,  /* $L<i> (ref $IBox): captured, and only ever an integer */
    REP_I64,   /* $L<i> i64: integer-typed */
    REP_F64,   /* $L<i> f64: float-typed */
    REP_MAYBE, /* $L<i> anyref + $Lt<i> i32 + $Li<i> i64 + $Lf<i> f64 */
} SlotRep;
static inline SlotRep slot_rep(const Body *b, int i) {
    if (b->isint && b->isint[i]) return REP_I64;
    if (b->isfloat && b->isfloat[i]) return REP_F64;
    if (b->ismaybe && b->ismaybe[i]) return REP_MAYBE;
    if (b->ibox && b->ibox[i]) return REP_IBOX;
    if (b->captured && b->captured[i]) return REP_BOX;
    return REP_ANY;
}

/* What a captured slot holds until its declaration runs: the validator wants
 * a set before every get of a non-nullable local. */
static inline const char *box_placeholder(const Body *b, int i) {
    return slot_rep(b, i) == REP_IBOX ? "(struct.new $IBox (ref.null any) (i64.const 0))"
                                      : "(struct.new $Box (ref.null any))";
}

/* A cell is the four-part view of a maybe value used by the lowering: read
 * expressions for tag / i64 / f64 / boxed, plus the local names to write when
 * the cell is a destination (a slot or a temporary). An *immediate* cell has
 * no write targets: a numeric literal, or a provably typed local, appears in
 * the tag switch as constants / a plain local.get and costs no temporary. */
typedef struct {
    char t[48], i[48], f[48], b[48];     /* read expressions */
    char st[16], si[16], sf[16], sb[16]; /* write targets ("" for an immediate) */
    int static_tag;                      /* an immediate's tag; 0 when known only at run time */
} MCell;

/* A cell's tag: which part holds the value. The prelude's $unbox_num and
 * $box_num use the same encoding. */
enum { TAG_BOXED = 0, /* not a number: the anyref */
       TAG_INT = 1,
       TAG_FLOAT = 2 };

/* Longest constant string that is hoisted into a module global; longer
 * literals are allocated from $str_data at each evaluation. Bounded so an
 * array.new_fixed initializer never approaches engine operand limits. */
#define KSTR_MAX 256

/* Every spelling of one comparison operator: the native i64/f64 opcodes, and
 * the prelude helpers comparing an int with a float exactly — Lua compares
 * them exactly, which converting the integer to f64 does not preserve beyond
 * 2^53 — taking their operands in source order. `~=` has no helper of its
 * own: it negates the `==` one. */
typedef struct {
    const char *i64, *f64;
    const char *int_float, *float_int;
    int negate;
} CmpOp;

/* The math builtins a lowered tree can inline (maybe.c). */
typedef enum { MB_NONE = 0,
               MB_SQRT,
               MB_ABS,
               MB_FLOOR,
               MB_CEIL } MathBuiltin;

/* ----- helpers every module uses ----- */

static inline int stmt_is_loop(const Stmt *s) {
    return s->kind == STMT_WHILE || s->kind == STMT_REPEAT || s->kind == STMT_FOR_NUM || s->kind == STMT_FOR_GEN;
}

/* A float version's view of a maybe-typed slot (c->fview): held as an f64
 * ($Lf<n>, tag 2) or an i64 ($Li<n>, tag 1) while the version runs. */
enum { FV_NONE = 0,
       FV_FLOAT = 1,
       FV_INT = 2 };
/* The f64 local of a float-typed slot: its own ($L<n>), or in a float
 * version of a loop (fview) a maybe-typed slot's float part ($Lf<n>). */
static inline const char *float_slot_local(const CG *c, int slot) {
    return c->fview && c->fview[slot] == FV_FLOAT ? "$Lf" : "$L";
}
/* The local holding an int slot's i64: in a float version's view, a
 * maybe-typed slot's int part ($Li<n>). */
static inline const char *int_slot_local(const CG *c, int slot) {
    return c->fview && c->fview[slot] == FV_INT ? "$Li" : "$L";
}

/* True iff the local at this slot index must be allocated as a $Box. */
static inline int slot_is_boxed(const CG *c, int slot) {
    if (slot < 0 || slot >= c->cur_n_locals) return 1; /* defensive */
    return c->cur_captured ? c->cur_captured[slot] : 1;
}

static inline void cg_error(CG *c, const char *msg) {
    if (!c->ok) return;
    c->ok = 0;
    snprintf(c->err, sizeof(c->err), "codegen: %s", msg);
}

static inline void emit_indent(CG *c, int depth) {
    for (int i = 0; i < depth; i++) wat_append(c->w, "  ");
}

/* One line of WAT at `depth`: the indentation, then `text` (which carries
 * its own trailing newline, if any). */
static inline void emit_line(CG *c, int depth, const char *text) {
    emit_indent(c, depth);
    wat_append(c->w, text);
}

/* printf-style emit_line. */
[[gnu::format(printf, 3, 4)]] static inline void emit_linef(CG *c, int depth, const char *fmt, ...) {
    va_list ap;
    emit_indent(c, depth);
    va_start(ap, fmt);
    wat_vappendf(c->w, fmt, ap);
    va_end(ap);
}

static inline int i31_fits(int64_t v) {
    return v >= -(int64_t)0x40000000 && v < (int64_t)0x40000000;
}

/* ----- strings.c ----- */
StrRef strpool_add(StrPool *p, const char *bytes, size_t len);
void strpool_free(StrPool *p);
int32_t kstr_hash(const char *bytes, size_t len);
const char *kstr_expr(CG *c, const char *bytes, size_t len, char *buf, size_t bufsz);
void emit_global_const_str(CG *c, const char *glob, const char *s, size_t len);
void emit_kstr_globals(CG *c);
void emit_mkey_globals(CG *c);

/* ----- analysis.c ----- */
int slot_is_int(const CG *c, int slot);
int expr_is_int(CG *c, const Expr *e);
int slot_is_float(const CG *c, int slot);
int expr_is_float(CG *c, const Expr *e);
void compute_int_slots(CG *c, const Block *body, int n_locals, int n_params,
                       const unsigned char *captured, unsigned char *out,
                       const NumTy *param_seed);
void compute_float_slots(CG *c, const Block *body, int n_locals, int n_params,
                         const unsigned char *captured, unsigned char *out,
                         const NumTy *param_seed);
int maybe_arith_op(BinOp op);
int slot_is_maybe(const CG *c, int slot);
int expr_involves_maybe(CG *c, const Expr *e);
int operand_immediate(CG *c, const Expr *e, const Expr *other_after, MCell *out);
int block_temp_need(CG *c, const Block *b);
void compute_maybe_slots(CG *c, const Block *body, int n_locals, int n_params,
                         const unsigned char *captured, unsigned char *out);
void resolve_upval_origin(CG *c, int func_idx, int u, int *of, int *os);
void compute_func_bindings(CG *c, const ParseResult *pr);
void free_func_bindings(CG *c);
void infer_signatures(CG *c, const ParseResult *pr);
void free_signatures(CG *c);
const unsigned char *ibox_row(const CG *c, int func_idx);
int slot_is_ibox(const CG *c, int slot);
int upval_is_ibox(CG *c, int u);
int ibox_init(CG *c, const ParseResult *pr);
int ibox_settle(CG *c, const ParseResult *pr);
void free_ibox(CG *c);

/* ----- expr.c ----- */
const char *ic_new(CG *c, char *buf, size_t bufsz);
void emit_string_literal(CG *c, const char *bytes, size_t len, int depth);
void emit_global_key(CG *c, const char *name, size_t name_len);
void emit_target_open(CG *c, const AssignTarget *t, int depth);
void emit_target_close(CG *c, const AssignTarget *t, int depth);
void emit_ibox_ref(CG *c, VarKind kind, int idx);
const char *binop_helper(BinOp op);
const char *binop_text(BinOp op);
void int_binop_native(const CG *c, BinOp op, const char **iop, const char **fn);
int is_cmp_op(BinOp op);
const CmpOp *cmp_op(BinOp op);
int expr_is_exact_f64_int_literal(const Expr *e);
void emit_truthy(CG *c, const Expr *e, int depth);
int is_multival_tail(const Expr *e);
void emit_multival_array(CG *c, const Expr *e, int depth);
/* A call's arguments as its callee sees them: a method call's receiver is
 * argument 0. */
size_t call_argc(const Expr *e);
const Expr *call_arg(const Expr *e, size_t i);
const LuaFunc *direct_call_target(CG *c, const Expr *e);
/* Specialized table.sort(t, cmp) for statically known comparators (note 28). */
const LuaFunc *table_sort_cmp_target(CG *c, const Expr *e);
int emit_table_sort_call(CG *c, const Expr *e, int depth);
void tsort_emit_module(CG *c);
/* Fast string.byte(s, i) / s:byte(i) and compiled constant string.format (note 28). */
int is_str_byte_1(CG *c, const Expr *e);
void emit_str_byte_1_args(CG *c, const Expr *e, int depth);
void sfmt_emit_module(CG *c);
const FuncSig *target_sig(CG *c, const LuaFunc *K);
NumTy expr_num_ty(CG *c, const Expr *e);
int direct_args_typed_ok(CG *c, const Expr *e, const LuaFunc *K);
int direct_call_clone(CG *c, const Expr *e, const LuaFunc *K);
NumTy direct_call_ret_ty(CG *c, const Expr *e, const LuaFunc *K);
void emit_typed_direct_call1(CG *c, const Expr *e, const LuaFunc *K, int depth);
const char *da1_result_type(CG *c, const LuaFunc *K);
const char *da1_call_result_type(CG *c, const Expr *e, const LuaFunc *K);
int emit_direct_tail_call(CG *c, const Expr *e, const char *ret_type, int depth);
int fn_has_fast_entry(const CG *c, const LuaFunc *fn);
int fast_call_nargs(const CG *c, const Expr *e);
void emit_args_array(CG *c, Expr **args, size_t nargs, int depth);
void emit_call_array(CG *c, const Expr *e, int depth);
void emit_fast_call(CG *c, const Expr *e, int depth);
void emit_tail_call(CG *c, const Expr *e, int depth);
void emit_fast_tail_call(CG *c, const Expr *e, int depth);
void emit_function_expr(CG *c, const LuaFunc *fn, int depth);
void emit_int_expr(CG *c, const Expr *e, int depth);
void emit_num_as_f64(CG *c, const Expr *e, int depth);
void emit_float_expr(CG *c, const Expr *e, int depth);
void emit_expr(CG *c, const Expr *e, int depth);
void emit_args_at(CG *c, int idx, int depth);

/* ----- maybe.c ----- */
MCell mcell_slot(int s);
MCell mcell_tmp(int k);
MCell mcell_imm_int(int64_t v);
MCell mcell_imm_float(double v);
MCell mcell_typed_local(const CG *c, int slot, int is_float);
int mt_alloc(CG *c, int n);
void emit_set_tag(CG *c, const MCell *m, int tag, int depth);
void emit_maybe_slot_box(CG *c, int slot, int depth);
MathBuiltin callee_math_kind(CG *c, const Expr *callee);
/* A one-argument call of a math builtin with a typed-number argument: its
 * result type (NT_ANY when it isn't one), and its inline emission. */
NumTy math_call_type(CG *c, const Expr *e);
/* `x / k` for a constant k with |k| >= 2: the numerator x, else NULL. When x
 * is an integer the quotient is finite with |x / k| <= 2^62, so its floor and
 * ceiling are integers (math.floor(n / 2) is an integer, not int-or-float). */
const Expr *int_range_quotient(const Expr *e);
void emit_typed_math_call(CG *c, const Expr *e, int depth);
void emit_maybe_lower(CG *c, const Expr *e, const MCell *d, int depth);
void emit_maybe_store(CG *c, int slot, const Expr *e, int depth);
void emit_maybe_boxed(CG *c, const Expr *e, int depth);
void emit_maybe_cmp_block(CG *c, const Expr *e, int depth);

/* ----- stmt.c ----- */
void emit_stmt(CG *c, const Stmt *s, int depth);
Body function_body(const CG *c, const LuaFunc *fn);
void body_begin(CG *c, Body *b, const NumTy *param_seed);
void body_declare_locals(CG *c, const Body *b, int fast, int vararg);
void body_declare_locals_of(CG *c, const Body *b, const unsigned char *slots, int fast, int vararg);
void body_emit(CG *c, const Body *b);
void body_end(CG *c, Body *b);

/* ----- outline.c ----- */
/* What a call to an outlined loop's function reports. */
enum { OL_START = 0,     /* (passed in) the first call: run the loop's setup */
       OL_SUSPENDED = 1, /* the budget ran out: call again to carry on */
       OL_DONE = 2,      /* the loop finished (or broke out) */
       OL_RETURN = 3 };  /* a `return` inside it: return the value it handed back */
int body_runs_once(const CG *c, const Body *b);
void compute_run_once(CG *c, const ParseResult *pr, int closed);
void compute_closure_once(CG *c, const ParseResult *pr);
const char *ol_ret_type(const CG *c);
int emit_outlined_loop(CG *c, const Stmt *s, int depth);
int emit_outlined_fallback(CG *c, const Stmt *s, int reentry, int vl, void (*plain)(CG *, const Stmt *, int),
                           int depth);
int ol_nested_candidate(CG *c, const Stmt *s);
int emit_outlined_resume(CG *c, const Stmt *s, int depth);
void ol_loop_header(CG *c, const Stmt *s, int depth);
void ol_init_open(CG *c, const Stmt *s, int depth);
void ol_init_close(CG *c, const Stmt *s, int depth);
void ol_flush(CG *c);

/* ----- arrays.c ----- */
/* An integer key for the inline array-part paths: an i64 read (`i`), or a
 * maybe cell (`cell`) whose int tag the path checks first. */
typedef struct {
    const char *i;
    const MCell *cell;
    int append; /* spelled `#t + 1`: worth an inline append */
} IxKey;
void emit_ix_locals(WatBuilder *w);
int emit_ix_get_open(CG *c, int depth);
void emit_ix_get_close(CG *c, int n, const MCell *cell, int line, int depth);
void emit_ix_get_cell(CG *c, const MCell *cell, const MCell *d, int line, int depth);
void emit_ix_set(CG *c, const char *tb, IxKey k, const char *v, int depth);
void emit_ix_set_f(CG *c, const char *tb, const char *ki, const char *f, int depth);
void emit_ix_set_i(CG *c, const char *tb, const char *ki, const char *iv, int depth);
void emit_ix_ftag_cell(CG *c, const MCell *d, int n, int depth);
void emit_len_cell(CG *c, const MCell *d, int depth);

/* ----- explain.c ----- */
void ex_begin(CG *c);
void ex_finish(CG *c);
void ex_record_op(CG *c, const Expr *e, int cls);
void ex_record_call(CG *c, const Expr *e, int cls);
void ex_record_index(CG *c, const Expr *e, int cls);
void ex_record_global(CG *c, const Expr *e);
void ex_tree_shake(CG *c, int state, const TreeShakeEscape *esc, int removed, int total);

/* ----- layout.c ----- */
/* Table layouts (design note 26): the whole-program analysis, run at -O1 on
 * a globally closed program. A layout is a set of always-present constant
 * string keys, sorted (a key's index is its struct field, its "slot"), and
 * each field's kind. */
typedef enum { LK_INT,
               LK_FLOAT,
               LK_NUM, /* integer or float: an i64 payload and a kind */
               LK_ANY } LayoutKind;
typedef struct {
    int n;
    const char **key;
    size_t *len;
    LayoutKind *kind;
    int sealed; /* 1: slim $LuaRecord subtype (no $LuaTable header / hash / array / meta) */
} LayoutDesc;
void layout_analyze(CG *c, int closed, const TreeShakeEscape *esc);
void layout_dump(CG *c);
int layout_of_ctor(const CG *c, const Expr *ctor);      /* the constructor's layout, or -1 */
int layout_is_smap_ctor(const CG *c, const Expr *ctor); /* empty {} with computed string keys -> $tab_new_smap */
int layout_count(const CG *c);
const LayoutDesc *layout_desc(const CG *c, int l);
int layout_is_sealed(const CG *c, int l);
int layout_slot(const LayoutDesc *d, const char *key, size_t len);
/* A constant-key read whose receiver is always a table of one layout (or
 * nil): its field's kind (and the layout and slot), else -1. */
int layout_read(const CG *c, const Expr *e, int *lay, int *slot);
/* Such a read of an int-or-float field: where an integer and a float are
 * first stored into it (for --explain); 0 otherwise. */
int layout_read_mixed(const CG *c, const Expr *e, int *int_line, int *float_line);
/* A call or method call whose callee is always one user function (or nil,
 * when *maybe_nil): its index, else -1. */
int layout_call_target(const CG *c, const Expr *call, int *maybe_nil);
/* An operator (`a + b`, `-a`, `#a`, ...) whose metamethod is always one user
 * function: its index (and *table_rhs when the table operand, whose
 * metatable holds it, is the right one), else -1. */
int layout_metamethod(const CG *c, const Expr *e, int *table_rhs, int *nilable);
/* A method call layout_call_target pins to one function (never nil) whose
 * lookup runs no code: present keys and __index tables only, the receiver
 * never anything but those tables or nil (which raises). */
int layout_call_raw(const CG *c, const Expr *call);
/* Speculated element reads (stmt.c, restartable float versions): `t` is
 * always a table (or nil) whose array elements, per the analysis, are only
 * numbers (or nil): 1 floats among them, 2 integers only; else 0. */
int layout_elems_numeric(const CG *c, const Expr *t);
/* The numbers local `slot` of the current function may hold: 1 floats
 * among them, 2 integers only, 0 neither (a float version's view kind). */
int layout_local_num(const CG *c, int slot);
/* May `t1` and `t2` be the same table? (1 when the analysis can't tell.) */
int layout_may_alias(const CG *c, const Expr *t1, const Expr *t2);
enum { HOIST_MAX = 8 };
typedef struct {
    VarKind vkind;      /* VAR_LOCAL or VAR_UPVAL */
    int vidx;           /* local slot or upval index */
    int akind;          /* 1 = AK_FLOAT ($FArr), 2 = AK_INT ($I64Arr), 4 = AK_MIXED int ($TArr), 5 = read-only anyref ($TArr);
                           3 (mixed float) went with design note 31: such a part is dense float now */
    int per_iter;       /* 0 = hoisted at loop entry; 1 = hoisted at top-level STMT_LOCAL in body */
    const Stmt *decl;   /* for per_iter: the STMT_LOCAL binding vidx */
    const Expr *sample; /* representative VAR expr for layout_may_alias */
    int min_alen;       /* > 0 when all accesses use constant keys 1..min_alen */
    int counter_ok;     /* 1 when numeric for counter with const step and all keys == counter */
    int counter_slot;   /* counter local slot for counter_ok */
    int counter_sign;   /* +1 or -1 for counter_ok */
    int has_dyn_store;  /* 1 when a store uses dynamic bounds check + $hal=0 invalidation */
    int slot;           /* 0..HOIST_MAX-1 ($hfa/$hia/$hta/$hal index) */
    int active;         /* 1 once its hoist guard has been emitted */
    int inherited;      /* 1 when inherited from an enclosing SpecLoop */
    int no_ints;        /* akind 1: every site holds floats only, so no integer is tagged in
                           its float part and reads skip the check (design note 31) */
    int ftag_guard;     /* akind 1, per_iter: no_ints holds because the guard found the table's
                           tag flag clear; a store that would tag an integer takes the slow path */
} HoistArr;

/* A restartable float version's speculated element and LK_NUM field reads (stmt.c). */
typedef struct SpecLoop {
    const Expr **reads;      /* t[k] or t.f read as floats or integers (in the view) */
    unsigned char *hoist;    /* [n_reads]: past the boundary, checked at it */
    unsigned char *kind;     /* [n_reads]: FV_FLOAT or FV_INT */
    unsigned char *lenient;  /* [n_reads]: a float read taking an integer too (spec_expr) */
    unsigned char *is_field; /* [n_reads]: 1 for LK_NUM layout field read, 0 for array element */
    const Expr **check_tab;  /* [n_reads]: table expr to check at boundary when is_field && hoist */
    int *flay;               /* [n_reads]: layout index when is_field[i] */
    int *fslot;              /* [n_reads]: field slot when is_field[i] */
    int *cache;              /* [n_reads]: past the boundary, the $svf/$svi local its check
                              * fetched it into (spec_caches), or -1 */
    int *seq;                /* [n_reads]: the statement it is in (preorder) */
    int n_reads;
    int n_caches;
    HoistArr hoists[HOIST_MAX];
    int n_hoists;
    int counter_slot;     /* for STMT_FOR_NUM: counter local slot, else -1 */
    const Block *body;    /* the loop's body */
    const Stmt *boundary; /* its first statement with an effect (NULL: none) */
    int hoisted;          /* emitting past the boundary */
    int label;            /* $sr_<label>: a failed check's target */
} SpecLoop;
int spec_read(const CG *c, const Expr *e); /* its kind (FV_FLOAT / FV_INT), else 0 */
/* A function a float version of a loop may call (analysis.c). */
int fn_float_pure(CG *c, const LuaFunc *fn);
void emit_spec_read(CG *c, const Expr *e, int depth);
int emit_hoist_any_read(CG *c, const Expr *e, int depth);
const char *binop_event(BinOp op); /* "__add", ...; NULL for and / or */
/* `#x` that can't call __len (x always a string, or a table that never has
 * a metatable): its result is the raw length, an integer. */
int layout_len_raw(const CG *c, const Expr *e);
/* Unobservable int-to-float promotion for numeric arrays (design note 27). */
int layout_ctor_promote_float(const CG *c, const Expr *ctor);
int layout_array_promote_float(const CG *c, const Expr *tab);
/* Dense array eligibility of `t`'s elements (no nil/holes, unescaped):
 * 1 pure/promoted float, 2 pure int, 3 unpromoted mixed int+float, 0 else. */
int layout_elems_dense(const CG *c, const Expr *t);
/* `t`'s elements are floats (or nil) at every site it can be, with no
 * integer ever stored: its dense float part holds no tagged integer. */
int layout_elems_float_only(const CG *c, const Expr *t);
/* Local `slot` of function fn (-1: the main chunk) never holds a number or
 * a string, by the layout analysis: tables, functions, booleans, nil. */
int layout_never_number(const CG *c, int fn, int slot);
/* A call whose callee is always one builtin, read from a variable or a
 * library field (so the callee needs no evaluating): its index, else -1. */
int layout_call_builtin(const CG *c, const Expr *call);
/* Can a float version of `loop` run (layout.c, "float versions of loops")?
 * -1 when not; else how many int-or-float fields it reads or stores, into
 * nums (layout << 8 | slot), and the values it stores into them. */
int layout_float_loop(CG *c, const Stmt *loop, int *nums, int max_nums, const Expr **stores, int max_stores,
                      int *n_stores);
/* Per-parameter 0-hop or 1-hop LK_NUM field check for emit_float_func:
 * checks param.<inner_f> (outer_l < 0) or (param.<outer_f>).<inner_f> (outer_l >= 0). */
typedef struct {
    int param;
    int outer_l, outer_f;
    int inner_l, inner_f;
} ParamCheck;

/* Same for a straight-line function body reading LK_NUM fields.
 * param_checks[] holds 0-hop/1-hop checks on unmodified parameters (checked via
 * each object's own $k bit, immune to GC'd int-initialized instances);
 * global_nums[] holds any others. */
int layout_float_func(CG *c, const Block *body, int *global_nums, int max_global, ParamCheck *param_checks,
                      int max_pchecks, int *n_pchecks, const Expr **stores, int max_stores, int *n_stores);
/* Emit such a read of an int or float field as a raw i64 / f64. */
void emit_layout_read_typed(CG *c, const Expr *e, int depth);
/* True if user function `fn` cannot write to any table or call user code. */
int layout_fn_readonly(const CG *c, const LuaFunc *fn);
int layout_is_table_only(const CG *c, const Expr *e);
int layout_expr_is_layout(const CG *c, const Expr *e);
int layout_fn_uses_layout(const CG *c, int fn_idx);
int layout_fn_reachable(const CG *c, int fn_idx);
int layout_meta_plain(const CG *c, const Expr *mt);
int layout_expr_non_nil(const CG *c, const Expr *e);
/* Stage 4 AST optimization passes (inline.c): clone into a private NodePool,
 * inline small layout-table constructors/methods/metamethods, and scalar-replace
 * non-escaping table locals. */
void ast_clone_program(const ParseResult *src, ParseResult *dst, NodePool *pool);
int ast_inline_pass(CG *c, ParseResult *pr, NodePool *pool);
int ast_sroa_pass(CG *c, ParseResult *pr, NodePool *pool);
void layout_free(CG *c);
void emit_layout_ctor(CG *c, const Expr *e, int l, int depth);
/* A constant-key access whose receiver may be a layout table: the function to
 * call instead of the inline-cached prelude entry of the same signature
 * ($lua_index_ic, $lua_index_ic_cell, $lua_tabset_ic, $lua_tabset_ic_f), or
 * NULL to call the entry. */
typedef enum { LACC_READ,
               LACC_READ_CELL,
               LACC_WRITE,
               LACC_WRITE_F } LayoutAccess;
const char *layout_access(CG *c, LayoutAccess form, const Expr *tab, const char *key, size_t len, char *buf,
                          size_t cap);
void layout_emit_module(CG *c);

/* ----- count.c ----- */
/* Site kinds, shared by explain.c's records and count.c's fingerprint. */
enum { SITE_OP,
       SITE_CALL,
       SITE_INDEX,
       SITE_GLOBAL };
void count_begin(CG *c);
void count_site(CG *c, const Expr *e, int kind);
int count_lookup(const CG *c, const void *node);
int count_n(const CG *c);
uint32_t count_sig(const CG *c);
void count_emit_module(CG *c);
void count_finish(CG *c);

/* The hooks the emitters call where a site is emitted: --count instruments it
 * (before the record, so the record can find its counter), --explain records it. */
static inline void ex_op(CG *c, const Expr *e, int cls) {
    if (c->cnt) count_site(c, e, SITE_OP);
    if (c->ex) ex_record_op(c, e, cls);
}
static inline void ex_call(CG *c, const Expr *e, int cls) {
    if (c->cnt) count_site(c, e, SITE_CALL);
    if (c->ex) ex_record_call(c, e, cls);
}
static inline void ex_index(CG *c, const Expr *e, int cls) {
    if (c->cnt) count_site(c, e, SITE_INDEX);
    if (c->ex) ex_record_index(c, e, cls);
}
static inline void ex_global(CG *c, const Expr *e) {
    if (c->cnt) count_site(c, e, SITE_GLOBAL);
    if (c->ex) ex_record_global(c, e);
}

/* ----- proofs.c ----- */
const char *pc_msg(CG *c, int line, const char *what, char *buf, size_t cap);
/* --check-proofs: the arguments closing a (call $pc_fid <closure>) that checks
 * a direct call's closure is K's. */
void pc_fid_close(CG *c, int line, const LuaFunc *K, int depth);
void pc_len_raw_close(CG *c, int line, int depth);
void pc_clo_close(CG *c, int line, const LuaFunc *K, int depth);
void pc_spec_close(CG *c, int line, const char *fam, int ints, int depth);
void pc_spec_cached_close(CG *c, int line, const char *fam, int ints, int depth);
void pc_exact_f64_close(CG *c, int line, int depth);
void pc_ftag_free_open(CG *c, int depth);
void pc_ftag_free_close(CG *c, int line, int depth);
const char *pc_exact_f64_expr(CG *c, const char *i64_expr, int line, char *buf, size_t cap);
void pc_hoist_check(CG *c, int akind, const char *tab_expr, const char *arr_local, const char *idx_i32, int line,
                    int depth);
/* A fixed --check-proofs message, as a string constant expression. */
const char *pc_static_msg(CG *c, const char *text, char *buf, size_t cap);
const char *pc_helper(CG *c, const char *name, const char *ta, const char *tb, const char *rt, const char *native,
                      const char *generic);
const char *pc_maybe_cmp(CG *c, BinOp op);
void pc_maybe_pre(CG *c, const char *generic, const char *ta, const char *tb, const char *box_a, const char *box_b,
                  int depth);
void pc_maybe_post(CG *c, const char *box_d, int line, const char *what, int depth);
void pc_frozen_open(CG *c, int fb, int depth);
void pc_frozen_close(CG *c, const Expr *e, int depth);
void pc_run_once(CG *c, const LuaFunc *fn);
void pc_finish(CG *c);

/* ----- module.c ----- */
const char *slab_ref(const char *text);
int frozen_builtin_of(const CG *c, const Expr *e);
int fn_frame_weight(CG *c, const LuaFunc *fn);

#endif
