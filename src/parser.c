#include "parser.h"
#include "builtins.h"
#include "xalloc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================
 * Function frames + scope analysis.
 *
 * A Parser maintains a stack of FuncFrames. Frame 0 is the implicit
 * top-level "chunk" function; nested `function`s push new frames.
 *
 * Each frame tracks:
 *   - its locals (visible only inside the frame; a block-mark/rewind
 *     mechanism lets per-block locals fall out of scope at `end`),
 *   - its upvalues: references to outer-frame locals or upvalues.
 *
 * When a name is looked up and resolves to a local in an outer frame,
 * each intermediate frame (between owner and current) registers an
 * upvalue, so closures only ever capture their *immediate* parent's
 * locals/upvalues. This matches Lua semantics.
 * ============================================================ */

#define MAX_LOCALS_PER_FN 256
#define MAX_UPVALS_PER_FN 64
#define MAX_FRAME_DEPTH   32
#define MAX_FUNCS         256
#define MAX_GLOBALS       256

/* ------------------------------------------------------------------
 * Growable scratch buffer for parsing item lists (call args, table entries,
 * assignment targets, etc.). Replaces the old fixed `T buf[MAX_LIST]` /
 * `TableEntry buf[MAX_TABLE_ENTRIES]` stack arrays, which both capped list
 * lengths artificially and (the 24 KB table-entry array especially) risked
 * blowing the C stack on deeply nested constructors. Elements are appended to
 * a heap block grown with xrealloc, then copied once into the node pool.
 * ------------------------------------------------------------------ */
typedef struct {
    void *data;
    size_t count;
    size_t cap;  /* in elements */
    size_t elem; /* element size in bytes */
} ItemBuf;

static void ib_init(ItemBuf *b, size_t elem) {
    b->data = NULL;
    b->count = 0;
    b->cap = 0;
    b->elem = elem;
}
/* Return a pointer to a fresh, zeroed slot at the end of the buffer. */
static void *ib_push(ItemBuf *b) {
    if (b->count == b->cap) {
        b->cap = b->cap ? b->cap * 2 : 8;
        b->data = xrealloc(b->data, b->cap * b->elem);
    }
    void *slot = (char *)b->data + b->count * b->elem;
    memset(slot, 0, b->elem);
    b->count++;
    return slot;
}
/* Copy all elements into a pool-allocated array (at least one element so the
 * pointer is never NULL) and release the scratch block. */
static void *ib_finish(ItemBuf *b, NodePool *pool) {
    size_t n = b->count ? b->count : 1;
    void *out = node_pool_alloc(pool, n * b->elem);
    if (b->count) memcpy(out, b->data, b->count * b->elem);
    free(b->data);
    b->data = NULL;
    return out;
}
static void ib_free(ItemBuf *b) {
    free(b->data);
    b->data = NULL;
}

/* One active declaration of a frame, in declaration order: a local, or a
 * Lua 5.5 global declaration, which is lexically scoped the same way. */
typedef enum {
    DECL_LOCAL,
    DECL_GLOBAL,     /* `global NAME` */
    DECL_GLOBAL_ALL, /* `global *` (no name) */
} DeclKind;
typedef struct {
    const char *name;
    size_t name_len;
    int slot;               /* wasm local index inside this function (-1: a global) */
    int attrib;             /* 0 = none, 1 = <const>, 2 = <close> (milestone 23) */
    DeclKind kind;          /* zero-initialized: a local */
    const Expr *const_init; /* a <const> local's single initializer (for load's chunk text) */
} LocalSlot;

/* A label still visible, and a forward goto not yet matched to one, with the
 * number of declarations active at each (reference Lua's nactvar). */
typedef struct {
    const char *name;
    size_t name_len;
    int nactvar;
} LabelRec;
typedef struct {
    const char *name;
    size_t name_len;
    int line;
    int nactvar;
    int resolved;
} GotoRec;

typedef struct {
    LocalSlot locals[MAX_LOCALS_PER_FN];
    int local_count; /* current count (block-rewindable) */
    int next_slot;   /* monotonic: never reused (see note on finding 2 in
                      * frame_rewind for why slots are not reclaimed) */
    UpvalueRef upvalues[MAX_UPVALS_PER_FN];
    int n_upvalues;
    int is_vararg; /* `...` is bound in this frame's scope */
    /* A named vararg table (`...t`): its slot (-1: none) and name. */
    int vararg_slot;
    const char *vararg_name;
    size_t vararg_name_len;
    /* Per slot, [0, next_slot), grown as slots are declared: slots are never
     * reused, so sibling blocks can declare any number of them although at
     * most MAX_LOCALS_PER_FN are in scope at once. The buffers stay with the
     * frame from one function to the next and are freed with the parser.
     *   captured[s] == 1 iff slot s is referenced as an upvalue by some
     *   descendant function (escape analysis; set during name resolution,
     *   consumed when the LuaFunc is finalised);
     *   decls[s]: its name and declaration line, for diagnostics such as
     *   --explain. */
    unsigned char *captured;
    SlotDecl *decls;
    int slot_cap;
    /* The function of a chunk given to load: names resolve as at the top of
     * a chunk of its own, never to the enclosing function's locals. */
    int barrier;
} FuncFrame;

typedef struct {
    const TokenList *toks;
    size_t pos;
    NodePool *pool;

    FuncFrame frames[MAX_FRAME_DEPTH];
    int frame_depth; /* index of innermost frame; 0 = top-level */

    LuaFunc *funcs[MAX_FUNCS];
    int n_funcs;
    int cur_fn; /* func_idx being parsed; -1 = main chunk */

    GlobalDecl globals[MAX_GLOBALS];
    int n_globals;

    /* goto scope checking: the visible labels and pending forward gotos
     * (LabelRec / GotoRec); the current function's first entries, and the
     * current block's first pending goto and active-declaration count. */
    ItemBuf labels;
    ItemBuf gotos;
    size_t fn_labels, fn_gotos;
    size_t blk_gotos;
    int blk_nactvar;

    /* load() of a chunk the compiler can read (static_load): each call site
     * and the expression that replaces it, applied once the whole program is
     * parsed (apply_static_loads); and the lexed chunks, which the AST points
     * into. next_barrier marks the next function frame as a chunk's. */
    ItemBuf loads;  /* StaticLoad */
    ItemBuf chunks; /* LoadedChunk * */
    int next_barrier;

    char error[256];
    int ok;
} Parser;

static int globals_lookup(Parser *p, const char *name, size_t name_len) {
    for (int i = 0; i < p->n_globals; i++) {
        if (p->globals[i].name_len == name_len &&
            memcmp(p->globals[i].name, name, name_len) == 0) return i;
    }
    return -1;
}
static int globals_declare(Parser *p, const char *name, size_t name_len) {
    int existing = globals_lookup(p, name, name_len);
    if (existing >= 0) return existing;
    if (p->n_globals >= MAX_GLOBALS) return -1;
    p->globals[p->n_globals] = (GlobalDecl){.name = name, .name_len = name_len};
    return p->n_globals++;
}

static FuncFrame *cur_frame(Parser *p) { return &p->frames[p->frame_depth]; }

static const Token *peek(Parser *p) { return &p->toks->items[p->pos]; }
static const Token *peek_at(Parser *p, size_t off) {
    size_t i = p->pos + off;
    if (i >= p->toks->count) i = p->toks->count - 1;
    return &p->toks->items[i];
}
static const Token *advance(Parser *p) { return &p->toks->items[p->pos++]; }
/* The line of the last token consumed (reference Lua's `lastline`). */
static int last_line(Parser *p) { return p->pos ? p->toks->items[p->pos - 1].line : peek(p)->line; }

/* Record the first error, at `line` (set_error: the current token's). */
static void set_error_at(Parser *p, int line, const char *msg) {
    if (!p->ok) return;
    snprintf(p->error, sizeof(p->error), "line %d: %s", line, msg);
    p->ok = 0;
}
static void set_error(Parser *p, const char *msg) { set_error_at(p, peek(p)->line, msg); }

static int match(Parser *p, TokKind k) {
    if (peek(p)->kind == k) {
        advance(p);
        return 1;
    }
    return 0;
}
static int expect(Parser *p, TokKind k, const char *what) {
    if (match(p, k)) return 1;
    char buf[160];
    snprintf(buf, sizeof(buf), "expected %s, got %s", what, tok_kind_name(peek(p)->kind));
    set_error(p, buf);
    return 0;
}

/* ----- frame operations ----- */

static void frame_init(FuncFrame *f) {
    f->barrier = 0;
    f->local_count = 0;
    f->next_slot = 0;
    f->n_upvalues = 0;
    f->is_vararg = 0;
    f->vararg_slot = -1;
    if (f->slot_cap) memset(f->captured, 0, (size_t)f->slot_cap);
}

static void frame_free(FuncFrame *f) {
    free(f->captured);
    free(f->decls);
    f->captured = NULL;
    f->decls = NULL;
    f->slot_cap = 0;
}

static int frame_mark(FuncFrame *f) { return f->local_count; }

/* Rewind to a block-entry mark: the locals declared since `mark` fall out of
 * scope (name visibility is reset). Their wasm slot numbers are deliberately
 * NOT reclaimed for sibling blocks. Reclaiming them (a high-water-mark scheme)
 * would shrink n_locals and the parallel codegen bitmaps, but it is unsound
 * under the direct-call optimization (opt >= 1): codegen's
 * compute_func_bindings builds a slot -> bound-LuaFunc map that assumes each
 * slot maps to at most one function across the whole body. Two sibling
 * `local f = function...` blocks reusing one slot would collide in that map and
 * silently bind one call to the wrong function. (Captured-upvalue aliasing is
 * NOT the problem — each `local` decl emits a fresh $Box — but the func-binding
 * map is, and it lives in codegen, which this front-end change can't fix.) */
static void frame_rewind(FuncFrame *f, int mark) { f->local_count = mark; }

static int frame_declare(FuncFrame *f, const char *name, size_t name_len, int line) {
    if (f->local_count >= MAX_LOCALS_PER_FN) return -1;
    int slot = f->next_slot++;
    if (slot >= f->slot_cap) {
        int cap = f->slot_cap ? f->slot_cap * 2 : 64;
        f->captured = xrealloc(f->captured, (size_t)cap);
        memset(f->captured + f->slot_cap, 0, (size_t)(cap - f->slot_cap));
        f->decls = xrealloc(f->decls, sizeof(SlotDecl) * (size_t)cap);
        f->slot_cap = cap;
    }
    f->decls[slot] = (SlotDecl){.name = name, .len = name_len, .line = line};
    f->locals[f->local_count++] = (LocalSlot){
        .name = name, .name_len = name_len, .slot = slot, .attrib = 0};
    return slot;
}

/* A frame's slot declarations, [0, n), as a pool array. */
static SlotDecl *copy_decls(NodePool *pool, const FuncFrame *f, int n) {
    SlotDecl *d = node_pool_alloc(pool, sizeof(SlotDecl) * (size_t)n);
    memcpy(d, f->decls, sizeof(SlotDecl) * (size_t)n);
    return d;
}

/* Declare a global name (NULL: the collective `global *`) in the current
 * scope. It takes no wasm slot, but until the scope ends it shadows outer
 * declarations of the name and decides how free names resolve. */
static int frame_declare_global(FuncFrame *f, const char *name, size_t name_len, int attrib) {
    if (f->local_count >= MAX_LOCALS_PER_FN) return -1;
    f->locals[f->local_count++] = (LocalSlot){.name = name,
                                              .name_len = name_len,
                                              .slot = -1,
                                              .attrib = attrib,
                                              .kind = name ? DECL_GLOBAL : DECL_GLOBAL_ALL};
    return 0;
}

/* Mark the most recently declared local as <const> (read-only). Lua 5.5
 * makes for-loop control variables const (the numeric control var, and the
 * first variable of a generic for); the assignment parser then rejects
 * writes to them just like an explicit `local x <const>`. */
static void frame_mark_last_const(FuncFrame *f) {
    if (f->local_count > 0) f->locals[f->local_count - 1].attrib = 1;
}

/* Look up the most recent local declaration by slot index, returning its
 * attribute (0 = none, 1 = const, 2 = close). Returns -1 if not found.
 *
 * (Finding 9: this is a linear scan run once per assignment LHS target. We
 * keep it rather than threading the attribute through resolve_name onto the
 * resolved AssignTarget: that would mean plumbing the attrib through the whole
 * cross-frame resolution path for a check that only ever runs on a statement's
 * 1-3 assignment targets over a small locals array. Not worth the churn.) */
static int frame_local_attrib_by_slot(const FuncFrame *f, int slot) {
    for (int i = f->local_count - 1; i >= 0; i--) {
        if (f->locals[i].slot == slot) return f->locals[i].attrib;
    }
    return -1;
}

/* True if a VAR_UPVAL target (an upvalue of the innermost frame) ultimately
 * captures a <const> local. Walks the upvalue chain up through enclosing
 * frames (UPVAL_FROM_UPVAL) to the originating UPVAL_FROM_LOCAL and checks
 * that local's attribute — so writing a captured const is rejected at any
 * nesting depth, matching reference Lua. */
static int upval_is_const(const Parser *p, int upval_idx) {
    int fi = p->frame_depth;
    int uv = upval_idx;
    while (fi > 0 && uv >= 0 && uv < p->frames[fi].n_upvalues) {
        UpvalueRef ref = p->frames[fi].upvalues[uv];
        if (ref.src == UPVAL_FROM_LOCAL)
            return frame_local_attrib_by_slot(&p->frames[fi - 1], ref.idx) == 1;
        fi--;
        uv = ref.idx;
    }
    return 0;
}

/* How a name that no declaration resolves (a free name) is treated, as the
 * search passes global declarations on its way out: the innermost `global *`
 * in scope decides (read-write, or read-only for `global<const> *`); without
 * one, any `global NAME` in scope voids the chunk's implicit `global *`, so
 * the name must be declared. */
typedef struct {
    enum { ALL_NONE,
           ALL_RW,
           ALL_CONST } collective; /* the innermost `global *` passed */
    int voided;                    /* a `global NAME` declaration is in scope */
} FreeNames;

/* Reference Lua's searchvar over one frame, innermost declaration first: the
 * local or `global` declaration of the name, or NULL. Global declarations
 * passed on the way update `fn`. */
static const LocalSlot *frame_search(const FuncFrame *f, const char *name, size_t name_len, FreeNames *fn) {
    for (int i = f->local_count - 1; i >= 0; i--) {
        const LocalSlot *d = &f->locals[i];
        if (d->kind == DECL_GLOBAL_ALL) {
            if (fn->collective == ALL_NONE) fn->collective = d->attrib == 1 ? ALL_CONST : ALL_RW;
            continue;
        }
        if (d->name_len == name_len && memcmp(d->name, name, name_len) == 0) return d;
        if (d->kind == DECL_GLOBAL) fn->voided = 1;
    }
    return NULL;
}

/* Leave a scope: its declarations go out of sight, and a pending goto inside
 * it now stands where the scope began (reference Lua's solvegotos). */
static void scope_rewind(Parser *p, int mark) {
    frame_rewind(cur_frame(p), mark);
    GotoRec *g = p->gotos.data;
    for (size_t i = p->fn_gotos; i < p->gotos.count; i++)
        if (g[i].nactvar > mark) g[i].nactvar = mark;
}

/* Register (or find existing) upvalue in the given frame. Returns upvalue idx. */
static int frame_add_upvalue(FuncFrame *f, UpvalSource src, int idx) {
    for (int i = 0; i < f->n_upvalues; i++) {
        if (f->upvalues[i].src == src && f->upvalues[i].idx == idx) return i;
    }
    if (f->n_upvalues >= MAX_UPVALS_PER_FN) return -1;
    f->upvalues[f->n_upvalues] = (UpvalueRef){.src = src, .idx = idx};
    return f->n_upvalues++;
}

/* ----- name resolution -----
 * Returns:
 *   kind = VAR_LOCAL with out_idx = slot in innermost frame
 *   kind = VAR_UPVAL with out_idx = upvalue index in innermost frame
 *   kind = VAR_GLOBAL / VAR_BUILTIN for a global name
 * or returns 0 on failure. *ro is set for a read-only global (declared
 * <const>, or free under `global<const> *`).
 *
 * Side effect: adds upvalues to intermediate frames as needed.
 */

/* The globals-table index of `name`, declaring it on first use (the same
 * index every reference to the name resolves to). */
static int global_index(Parser *p, const char *name, size_t name_len) {
    int g = globals_lookup(p, name, name_len);
    if (g < 0) g = globals_declare(p, name, name_len);
    if (g < 0) set_error(p, "too many globals");
    return g;
}

/* A global name: builtins first, then declared globals, then — matching
 * stock Lua's global-by-default behaviour — auto-declare any other name as a
 * fresh global, so reading an undeclared name yields nil and a bare
 * `x = 42` works without a `global x`. */
static int resolve_global(Parser *p, const char *name, size_t name_len, VarKind *out_kind, int *out_idx) {
    int b = lookup_builtin(name, name_len);
    if (b >= 0) {
        *out_kind = VAR_BUILTIN;
        *out_idx = b;
        return 1;
    }
    int g = global_index(p, name, name_len);
    if (g < 0) return 0;
    *out_kind = VAR_GLOBAL;
    *out_idx = g;
    return 1;
}

static int resolve_in_frame(Parser *p, int frame_idx, const char *name, size_t name_len, FreeNames *fn,
                            int *ro, VarKind *out_kind, int *out_idx) {
    FuncFrame *f = &p->frames[frame_idx];
    const LocalSlot *d = frame_search(f, name, name_len, fn);
    if (d && d->kind == DECL_LOCAL) {
        *out_kind = VAR_LOCAL;
        *out_idx = d->slot;
        return 1;
    }
    if (d) { /* a `global NAME` declaration */
        *ro = d->attrib == 1;
        return resolve_global(p, name, name_len, out_kind, out_idx);
    }
    if (frame_idx == 0 || f->barrier) {
        /* A free name: global by the chunk's implicit `global *`, unless a
         * global declaration in scope voids it. _ENV is never free (in
         * reference Lua it is the chunk's upvalue). */
        int env = name_len == 4 && memcmp(name, "_ENV", 4) == 0;
        if (!env && fn->collective == ALL_NONE && fn->voided) {
            char buf[160];
            snprintf(buf, sizeof(buf), "variable '%.*s' not declared", (int)name_len, name);
            set_error(p, buf);
            return 0;
        }
        *ro = !env && fn->collective == ALL_CONST;
        return resolve_global(p, name, name_len, out_kind, out_idx);
    }
    /* recurse into parent */
    VarKind parent_kind;
    int parent_idx;
    if (!resolve_in_frame(p, frame_idx - 1, name, name_len, fn, ro, &parent_kind, &parent_idx)) {
        return 0;
    }
    if (parent_kind == VAR_BUILTIN || parent_kind == VAR_GLOBAL) {
        /* Globals are visible everywhere — propagate without making an upvalue. */
        *out_kind = parent_kind;
        *out_idx = parent_idx;
        return 1;
    }
    UpvalSource src = (parent_kind == VAR_LOCAL) ? UPVAL_FROM_LOCAL : UPVAL_FROM_UPVAL;
    if (src == UPVAL_FROM_LOCAL) {
        /* The parent's local is reached as an upvalue from here — flag it
         * so codegen will box it. Transitive captures (UPVAL_FROM_UPVAL)
         * propagate via the original parent's already-set flag. */
        p->frames[frame_idx - 1].captured[parent_idx] = 1;
    }
    int upval_idx = frame_add_upvalue(f, src, parent_idx);
    if (upval_idx < 0) {
        set_error(p, "too many upvalues");
        return 0;
    }
    *out_kind = VAR_UPVAL;
    *out_idx = upval_idx;
    return 1;
}

static int resolve_name(Parser *p, const char *name, size_t name_len, VarKind *out_kind, int *out_idx,
                        int *ro) {
    FreeNames fn = {.collective = ALL_NONE};
    *ro = 0;
    return resolve_in_frame(p, p->frame_depth, name, name_len, &fn, ro, out_kind, out_idx);
}

/* ============================================================
 * Expression parsing (Pratt). Returns NULL on error.
 * Operator precedence table mirrors Lua 5.5 §3.4.8:
 *   or
 *   and
 *   <  >  <=  >=  ~=  ==
 *   |
 *   ~        (binary xor)
 *   &
 *   <<  >>
 *   ..
 *   +  -
 *   *  /  //  %
 *   unary (- not # ~)
 *   ^        (right-assoc, higher than unary)
 * ============================================================ */

#define PREC_NONE   0
#define PREC_OR     1
#define PREC_AND    2
#define PREC_CMP    3
#define PREC_BOR    4
#define PREC_BXOR   5
#define PREC_BAND   6
#define PREC_SHIFT  7
#define PREC_CONCAT 8
#define PREC_ADD    9
#define PREC_MUL    10
#define PREC_UNARY  11
#define PREC_POW    12

static int prec_of(TokKind k) {
    switch (k) {
    case TOK_KW_OR: return PREC_OR;
    case TOK_KW_AND: return PREC_AND;
    case TOK_EQ:
    case TOK_NEQ:
    case TOK_LT:
    case TOK_LE:
    case TOK_GT:
    case TOK_GE: return PREC_CMP;
    case TOK_PIPE: return PREC_BOR;
    case TOK_TILDE: return PREC_BXOR;
    case TOK_AMP: return PREC_BAND;
    case TOK_SHL:
    case TOK_SHR: return PREC_SHIFT;
    case TOK_CONCAT: return PREC_CONCAT;
    case TOK_PLUS:
    case TOK_MINUS: return PREC_ADD;
    case TOK_STAR:
    case TOK_SLASH:
    case TOK_DSLASH:
    case TOK_PERCENT: return PREC_MUL;
    case TOK_CARET: return PREC_POW;
    default: return PREC_NONE;
    }
}

static BinOp binop_of(TokKind k) {
    switch (k) {
    case TOK_PLUS: return BIN_ADD;
    case TOK_MINUS: return BIN_SUB;
    case TOK_STAR: return BIN_MUL;
    case TOK_SLASH: return BIN_DIV;
    case TOK_DSLASH: return BIN_FDIV;
    case TOK_PERCENT: return BIN_MOD;
    case TOK_CARET: return BIN_POW;
    case TOK_AMP: return BIN_BAND;
    case TOK_PIPE: return BIN_BOR;
    case TOK_TILDE: return BIN_BXOR;
    case TOK_SHL: return BIN_SHL;
    case TOK_SHR: return BIN_SHR;
    case TOK_CONCAT: return BIN_CONCAT;
    case TOK_EQ: return BIN_EQ;
    case TOK_NEQ: return BIN_NEQ;
    case TOK_LT: return BIN_LT;
    case TOK_LE: return BIN_LE;
    case TOK_GT: return BIN_GT;
    case TOK_GE: return BIN_GE;
    case TOK_KW_AND: return BIN_AND;
    case TOK_KW_OR: return BIN_OR;
    default:
        /* Unreachable: parse_prec only calls binop_of after prec_of(k)
         * confirmed k is a binary operator. Don't mask a bug by silently
         * folding an unexpected kind to BIN_ADD. */
        __builtin_unreachable();
    }
}

static Expr *parse_expr(Parser *p);
static Expr *parse_prec(Parser *p, int min_prec);
static LuaFunc *parse_function_body(Parser *p, int line);
static LuaFunc *parse_function_body_ex(Parser *p, int line, int with_self);
static Stmt *parse_function_stmt(Parser *p);

/* Build `base[name]` — an EXPR_INDEX with a string-literal key — for the
 * `.field`/`:method` dotted-path sugar shared by the prefix-chain parser and
 * the `function a.b.c:d()` definition parser. */
static Expr *make_index(NodePool *pool, Expr *base, const Token *name) {
    Expr *key = expr_new(pool, EXPR_STRING, name->line);
    key->as.s.bytes = name->start;
    key->as.s.len = name->len;
    Expr *idx = expr_new(pool, EXPR_INDEX, name->line);
    idx->as.index.table = base;
    idx->as.index.key = key;
    return idx;
}

static Expr *parse_primary(Parser *p) {
    const Token *t = peek(p);
    int line = t->line;
    switch (t->kind) {
    case TOK_KW_NIL: advance(p); return expr_new(p->pool, EXPR_NIL, line);
    case TOK_KW_TRUE: advance(p); return expr_new(p->pool, EXPR_TRUE, line);
    case TOK_KW_FALSE: advance(p); return expr_new(p->pool, EXPR_FALSE, line);
    case TOK_INT: {
        advance(p);
        Expr *e = expr_new(p->pool, EXPR_INT, line);
        e->as.i_val = t->i_val;
        return e;
    }
    case TOK_FLOAT: {
        advance(p);
        Expr *e = expr_new(p->pool, EXPR_FLOAT, line);
        e->as.f_val = t->f_val;
        return e;
    }
    case TOK_STRING: {
        advance(p);
        Expr *e = expr_new(p->pool, EXPR_STRING, line);
        e->as.s.bytes = t->str_buf;
        e->as.s.len = t->str_len;
        return e;
    }
    case TOK_IDENT: {
        advance(p);
        Expr *e = expr_new(p->pool, EXPR_VAR, line);
        e->as.var.name = t->start;
        e->as.var.name_len = t->len;
        VarKind kind;
        int idx, ro;
        if (!resolve_name(p, t->start, t->len, &kind, &idx, &ro)) {
            char buf[160];
            snprintf(buf, sizeof(buf),
                     "undefined variable `%.*s`",
                     (int)t->len, t->start);
            set_error(p, buf);
            return NULL;
        }
        e->as.var.kind = kind;
        e->as.var.idx = idx;
        e->as.var.ro = ro;
        return e;
    }
    case TOK_LPAREN: {
        advance(p);
        Expr *inner = parse_expr(p);
        if (!p->ok) return NULL;
        expect(p, TOK_RPAREN, ")");
        if (!p->ok) return NULL;
        /* Parentheses adjust a multi-value expression to one value. */
        inner->paren = 1;
        return inner;
    }
    case TOK_ELLIPSIS: {
        advance(p);
        FuncFrame *f = cur_frame(p);
        if (!f->is_vararg) {
            set_error(p, "cannot use `...` outside a vararg function");
            return NULL;
        }
        Expr *e = expr_new(p->pool, EXPR_VARARG, line);
        e->as.vararg.tab = NULL;
        e->as.vararg.pack = 0;
        if (f->vararg_slot >= 0) {
            /* `...` reads the named vararg table, by slot: a later local of
             * the same name does not change what it means. */
            Expr *t = expr_new(p->pool, EXPR_VAR, line);
            t->as.var.name = f->vararg_name;
            t->as.var.name_len = f->vararg_name_len;
            t->as.var.kind = VAR_LOCAL;
            t->as.var.idx = f->vararg_slot;
            t->as.var.ro = 0;
            e->as.vararg.tab = t;
        }
        return e;
    }
    case TOK_KW_FUNCTION: {
        advance(p);
        LuaFunc *fn = parse_function_body(p, line);
        if (!p->ok) return NULL;
        Expr *e = expr_new(p->pool, EXPR_FUNCTION, line);
        e->as.func_expr.func = fn;
        return e;
    }
    case TOK_LBRACE: {
        advance(p); /* { */
        ItemBuf buf;
        ib_init(&buf, sizeof(TableEntry));
        while (peek(p)->kind != TOK_RBRACE && peek(p)->kind != TOK_EOF) {
            TableEntry *ent = ib_push(&buf);
            if (peek(p)->kind == TOK_LBRACKET) {
                advance(p);
                Expr *k = parse_expr(p);
                if (!p->ok) {
                    ib_free(&buf);
                    return NULL;
                }
                expect(p, TOK_RBRACKET, "]");
                expect(p, TOK_ASSIGN, "=");
                Expr *v = parse_expr(p);
                if (!p->ok) {
                    ib_free(&buf);
                    return NULL;
                }
                ent->kind = TENT_KEY_EXPR;
                ent->key = k;
                ent->value = v;
            } else if (peek(p)->kind == TOK_IDENT &&
                       peek_at(p, 1)->kind == TOK_ASSIGN) {
                const Token *nm = advance(p);
                advance(p); /* = */
                Expr *v = parse_expr(p);
                if (!p->ok) {
                    ib_free(&buf);
                    return NULL;
                }
                Expr *k = expr_new(p->pool, EXPR_STRING, nm->line);
                k->as.s.bytes = nm->start;
                k->as.s.len = nm->len;
                ent->kind = TENT_KEY_EXPR;
                ent->key = k;
                ent->value = v;
            } else {
                Expr *v = parse_expr(p);
                if (!p->ok) {
                    ib_free(&buf);
                    return NULL;
                }
                ent->kind = TENT_POSITIONAL;
                ent->key = NULL;
                ent->value = v;
            }
            if (!match(p, TOK_COMMA) && !match(p, TOK_SEMI)) break;
        }
        expect(p, TOK_RBRACE, "}");
        Expr *e = expr_new(p->pool, EXPR_TABLE, line);
        e->as.table_ctor.n_entries = (int)buf.count;
        e->as.table_ctor.entries = ib_finish(&buf, p->pool);
        return e;
    }
    default:
        set_error(p, "expected expression");
        return NULL;
    }
}

/* ----- load() of a chunk the compiler can read -----
 * `load(s)` where s is known at compile time — a string literal, `..` of
 * such strings and integer literals, or a <const> local holding one — is
 * compiled like any other code: the chunk is parsed as `function(...) <s>
 * end` in a frame of its own (the barrier: it sees globals, not the caller's
 * locals, as in reference Lua). A chunk that doesn't parse becomes a call
 * returning (nil, message), and so does a mode that excludes text. Nothing
 * else is (an env argument, a reader function, a string known only at run
 * time): those keep the runtime load, which has no compiler. The call is
 * replaced only once the whole program is parsed and nothing in it can
 * replace `load` itself (apply_static_loads). */
typedef struct {
    Expr *call;
    Expr *repl;
} StaticLoad;
typedef struct {
    char *src;
    TokenList toks;
} LoadedChunk;

typedef struct {
    char *b;
    size_t n, cap;
} SBuf;
static void sb_add(SBuf *sb, const char *s, size_t n) {
    if (sb->n + n + 1 > sb->cap) {
        sb->cap = (sb->n + n + 1) * 2;
        sb->b = xrealloc(sb->b, sb->cap);
    }
    memcpy(sb->b + sb->n, s, n);
    sb->n += n;
    sb->b[sb->n] = '\0';
}

/* A <const> local of the current function with a single initializer. */
static const Expr *const_local_init(const Parser *p, int slot) {
    const FuncFrame *f = &p->frames[p->frame_depth];
    for (int i = f->local_count - 1; i >= 0; i--)
        if (f->locals[i].kind == DECL_LOCAL && f->locals[i].slot == slot)
            return f->locals[i].attrib == 1 ? f->locals[i].const_init : NULL;
    return NULL;
}

/* Append the compile-time string value of e; 0 when it has none. */
static int fold_string(const Parser *p, const Expr *e, SBuf *sb, int depth) {
    if (depth > 64) return 0;
    switch (e->kind) {
    case EXPR_STRING: sb_add(sb, e->as.s.bytes, e->as.s.len); return 1;
    case EXPR_INT: {
        char nb[32];
        int n = snprintf(nb, sizeof nb, "%lld", (long long)e->as.i_val);
        sb_add(sb, nb, (size_t)n);
        return 1;
    }
    case EXPR_BINOP:
        return e->as.binop.op == BIN_CONCAT && fold_string(p, e->as.binop.lhs, sb, depth + 1) &&
               fold_string(p, e->as.binop.rhs, sb, depth + 1);
    case EXPR_VAR: {
        if (e->as.var.kind != VAR_LOCAL) return 0;
        const Expr *init = const_local_init(p, e->as.var.idx);
        return init && fold_string(p, init, sb, depth + 1);
    }
    default: return 0;
    }
}

static int is_const_or_nil(const Expr *e) { return e->kind == EXPR_STRING || e->kind == EXPR_NIL; }

/* Parse `text` as one expression in a frame of its own; NULL with *err set
 * (lexer or parser message) when it doesn't parse to the end. */
static Expr *parse_detached(Parser *p, const char *text, size_t len, char *err, size_t errcap) {
    /* Each chunk on its own, so the parser can point at its tokens while a
     * load inside it adds another. */
    LoadedChunk *ch = xcalloc(1, sizeof(LoadedChunk));
    *(LoadedChunk **)ib_push(&p->chunks) = ch;
    ch->src = xmalloc(len + 1);
    memcpy(ch->src, text, len);
    ch->src[len] = '\0';
    ch->toks = lex(ch->src);
    if (!ch->toks.ok) {
        snprintf(err, errcap, "%s", ch->toks.err);
        return NULL;
    }
    /* What a failed parse must not leave behind. */
    const TokenList *toks = p->toks;
    size_t pos = p->pos;
    int n_funcs = p->n_funcs, frame_depth = p->frame_depth, cur_fn = p->cur_fn;
    size_t labels = p->labels.count, gotos = p->gotos.count, fn_labels = p->fn_labels, fn_gotos = p->fn_gotos,
           blk_gotos = p->blk_gotos;
    int blk_nactvar = p->blk_nactvar;
    p->toks = &ch->toks;
    p->pos = 0;
    p->next_barrier = 1;
    Expr *e = parse_expr(p);
    if (p->ok && peek(p)->kind != TOK_EOF) set_error(p, "'<eof>' expected");
    if (!p->ok) {
        snprintf(err, errcap, "%s", p->error);
        p->ok = 1;
        p->error[0] = '\0';
        p->n_funcs = n_funcs;
        e = NULL;
    }
    p->next_barrier = 0;
    p->frame_depth = frame_depth;
    p->cur_fn = cur_fn;
    p->labels.count = labels;
    p->gotos.count = gotos;
    p->fn_labels = fn_labels;
    p->fn_gotos = fn_gotos;
    p->blk_gotos = blk_gotos;
    p->blk_nactvar = blk_nactvar;
    p->toks = toks;
    p->pos = pos;
    return e;
}

/* `[string "first line..."]:N: msg`, from our "line N: msg". */
static void load_error_msg(const char *chunk, size_t clen, const char *err, char *out, size_t cap) {
    size_t n = 0;
    while (n < clen && chunk[n] != '\n' && chunk[n] != '\r') n++;
    int cut = n > 40 || n < clen;
    if (n > 40) n = 37;
    int line = 1;
    const char *msg = err;
    if (strncmp(err, "line ", 5) == 0 && err[5] >= '0' && err[5] <= '9') {
        line = 0;
        for (msg = err + 5; *msg >= '0' && *msg <= '9'; msg++) line = line * 10 + (*msg - '0');
        if (msg[0] == ':' && msg[1] == ' ') msg += 2;
    }
    snprintf(out, cap, "[string \"%.*s%s\"]:%d: %s", (int)n, chunk, cut ? "..." : "", line, msg);
}

/* A Lua string literal of `s`, for a generated chunk. */
static void sb_quote(SBuf *sb, const char *s) {
    sb_add(sb, "\"", 1);
    for (; *s; s++) {
        char esc[8];
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') snprintf(esc, sizeof esc, "\\%c", ch);
        else if (ch < 0x20 || ch >= 0x7f) snprintf(esc, sizeof esc, "\\%03u", ch);
        else snprintf(esc, sizeof esc, "%c", ch);
        sb_add(sb, esc, strlen(esc));
    }
    sb_add(sb, "\"", 1);
}

static void static_load(Parser *p, Expr *call) {
    const Expr *callee = call->as.call.callee;
    size_t na = call->as.call.nargs;
    if (callee->kind != EXPR_VAR || callee->as.var.kind != VAR_BUILTIN || callee->as.var.name_len != 4 ||
        memcmp(callee->as.var.name, "load", 4) != 0 || na < 1 || na > 3)
        return;
    Expr **a = call->as.call.args;
    if ((na > 1 && !is_const_or_nil(a[1])) || (na > 2 && !is_const_or_nil(a[2]))) return;
    SBuf chunk = {0};
    if (!fold_string(p, a[0], &chunk, 0)) {
        free(chunk.b);
        return;
    }
    char err[300] = "";
    Expr *repl = NULL;
    int text_mode = 1;
    if (na > 2 && a[2]->kind == EXPR_STRING) {
        text_mode = 0;
        for (size_t i = 0; i < a[2]->as.s.len; i++) text_mode |= a[2]->as.s.bytes[i] == 't';
    }
    if (!text_mode) {
        snprintf(err, sizeof err, "attempt to load a text chunk (mode is '%.*s')", (int)a[2]->as.s.len,
                 a[2]->as.s.bytes);
    } else {
        SBuf text = {0};
        sb_add(&text, "function(...) ", 14);
        sb_add(&text, chunk.n ? chunk.b : "", chunk.n);
        sb_add(&text, "\nend", 4);
        char perr[256];
        repl = parse_detached(p, text.b, text.n, perr, sizeof perr);
        if (!repl) load_error_msg(chunk.n ? chunk.b : "", chunk.n, perr, err, sizeof err);
        free(text.b);
    }
    free(chunk.b);
    if (!repl) {
        SBuf text = {0};
        sb_add(&text, "(function() return nil, ", 24);
        sb_quote(&text, err);
        sb_add(&text, " end)()", 7);
        char perr[256];
        repl = parse_detached(p, text.b, text.n, perr, sizeof perr);
        free(text.b);
        if (!repl) return; /* cannot happen: the text above always parses */
    }
    *(StaticLoad *)ib_push(&p->loads) = (StaticLoad){.call = call, .repl = repl};
}

/* Can the program make `load` something else? Assigning it, declaring it
 * global, or reaching the environment by a name the compiler can't read
 * (`_G[k] = v`, `_G.load = f`, `rawset(_G, ...)`). Then the calls keep the
 * runtime load. Reads and writes of `_G.name` for other names are fine. */
typedef struct {
    const Parser *p;
    int open;
} LoadCheck;
static int names_env(const Expr *e) {
    return e->kind == EXPR_VAR && e->as.var.kind != VAR_LOCAL && e->as.var.kind != VAR_UPVAL &&
           ((e->as.var.name_len == 2 && memcmp(e->as.var.name, "_G", 2) == 0) ||
            (e->as.var.name_len == 4 && memcmp(e->as.var.name, "_ENV", 4) == 0));
}
static int env_field(const Expr *table, const Expr *key) {
    return names_env(table) && key->kind == EXPR_STRING && !(key->as.s.len == 4 && memcmp(key->as.s.bytes, "load", 4) == 0);
}
static void load_check_expr(const Expr *e, void *ctx) {
    LoadCheck *lc = ctx;
    if (e->kind == EXPR_INDEX && env_field(e->as.index.table, e->as.index.key)) return;
    if (names_env(e)) lc->open = 1;
    for_each_subexpr(e, load_check_expr, ctx);
}
static void load_check_stmt(const Stmt *s, void *ctx) {
    LoadCheck *lc = ctx;
    if (s->kind == STMT_ASSIGN) {
        for (int i = 0; i < s->as.assign.n_targets; i++) {
            const AssignTarget *t = &s->as.assign.targets[i];
            if (t->kind == TGT_VAR && t->as.var.kind == VAR_BUILTIN &&
                strcmp(builtin_name(t->as.var.idx), "load") == 0)
                lc->open = 1;
            if (t->kind == TGT_VAR && t->as.var.kind == VAR_GLOBAL) {
                const GlobalDecl *g = &lc->p->globals[t->as.var.idx];
                if (g->name_len == 4 && memcmp(g->name, "load", 4) == 0) lc->open = 1;
            }
            if (t->kind == TGT_INDEX) {
                if (env_field(t->as.index.table, t->as.index.key)) continue; /* `_G.x = v` */
                load_check_expr(t->as.index.table, ctx);
                load_check_expr(t->as.index.key, ctx);
            }
        }
        for (int i = 0; i < s->as.assign.n_values; i++) load_check_expr(s->as.assign.values[i], ctx);
        return;
    }
    if (s->kind == STMT_GLOBAL)
        for (int i = 0; i < s->as.global_decl.n_names; i++) {
            const GlobalDecl *g = &lc->p->globals[s->as.global_decl.global_idxs[i]];
            if (g->name_len == 4 && memcmp(g->name, "load", 4) == 0) lc->open = 1;
        }
    for_each_own_expr(s, load_check_expr, ctx);
}

static void apply_static_loads(Parser *p, const Block *main) {
    if (!p->loads.count) return;
    LoadCheck lc = {.p = p};
    walk_stmts(main, load_check_stmt, &lc);
    for (int i = 0; i < p->n_funcs && !lc.open; i++) walk_stmts(&p->funcs[i]->body, load_check_stmt, &lc);
    if (lc.open) return;
    StaticLoad *ls = p->loads.data;
    for (size_t i = 0; i < p->loads.count; i++) {
        int paren = ls[i].call->paren, line = ls[i].call->line;
        *ls[i].call = *ls[i].repl;
        ls[i].call->paren |= paren;
        ls[i].call->line = line;
    }
}

/* primary + postfix (call/dot/bracket) chain — used in expressions AND
 * for assignment-target parsing. */
static Expr *parse_prefix_chain(Parser *p) {
    Expr *e = parse_primary(p);
    if (!p->ok) return NULL;
    while (1) {
        TokKind k = peek(p)->kind;
        if (k == TOK_LPAREN) {
            int call_line = peek(p)->line;
            advance(p);
            ItemBuf args;
            ib_init(&args, sizeof(Expr *));
            if (peek(p)->kind != TOK_RPAREN) {
                do {
                    Expr *a = parse_expr(p);
                    if (!p->ok) {
                        ib_free(&args);
                        return NULL;
                    }
                    *(Expr **)ib_push(&args) = a;
                } while (match(p, TOK_COMMA));
            }
            expect(p, TOK_RPAREN, ")");
            Expr *call = expr_new(p->pool, EXPR_CALL, call_line);
            call->as.call.callee = e;
            call->as.call.nargs = args.count;
            call->as.call.args = ib_finish(&args, p->pool);
            static_load(p, call);
            if (!p->ok) return NULL;
            e = call;
        } else if (k == TOK_DOT) {
            advance(p);
            if (peek(p)->kind != TOK_IDENT) {
                set_error(p, "expected field name after '.'");
                return NULL;
            }
            e = make_index(p->pool, e, advance(p));
        } else if (k == TOK_LBRACKET) {
            int line = peek(p)->line;
            advance(p);
            Expr *key = parse_expr(p);
            if (!p->ok) return NULL;
            expect(p, TOK_RBRACKET, "]");
            Expr *idx = expr_new(p->pool, EXPR_INDEX, line);
            idx->as.index.table = e;
            idx->as.index.key = key;
            e = idx;
        } else if (k == TOK_STRING || k == TOK_LBRACE) {
            /* Paren-less single-arg call: `f "x"` or `f{k=1}` — only one
             * argument. The arg is either the immediate string literal or a
             * table constructor parsed as a primary. */
            int call_line = peek(p)->line;
            Expr *arg;
            if (k == TOK_STRING) {
                const Token *t = advance(p);
                arg = expr_new(p->pool, EXPR_STRING, t->line);
                arg->as.s.bytes = t->str_buf;
                arg->as.s.len = t->str_len;
            } else {
                arg = parse_primary(p);
                if (!p->ok) return NULL;
            }
            Expr *call = expr_new(p->pool, EXPR_CALL, call_line);
            call->as.call.callee = e;
            call->as.call.nargs = 1;
            call->as.call.args = node_pool_alloc(p->pool, sizeof(Expr *));
            call->as.call.args[0] = arg;
            static_load(p, call);
            if (!p->ok) return NULL;
            e = call;
        } else if (k == TOK_COLON) {
            /* method call: recv:name(args) | recv:name "str" | recv:name {tbl} */
            int line = peek(p)->line;
            advance(p); /* : */
            if (peek(p)->kind != TOK_IDENT) {
                set_error(p, "expected method name after ':'");
                return NULL;
            }
            const Token *nm = advance(p);
            ItemBuf args;
            ib_init(&args, sizeof(Expr *));
            TokKind ak = peek(p)->kind;
            if (ak == TOK_STRING) {
                const Token *st = advance(p);
                Expr *arg = expr_new(p->pool, EXPR_STRING, st->line);
                arg->as.s.bytes = st->str_buf;
                arg->as.s.len = st->str_len;
                *(Expr **)ib_push(&args) = arg;
            } else if (ak == TOK_LBRACE) {
                Expr *arg = parse_primary(p);
                if (!p->ok) {
                    ib_free(&args);
                    return NULL;
                }
                *(Expr **)ib_push(&args) = arg;
            } else {
                expect(p, TOK_LPAREN, "(");
                if (peek(p)->kind != TOK_RPAREN) {
                    do {
                        Expr *a = parse_expr(p);
                        if (!p->ok) {
                            ib_free(&args);
                            return NULL;
                        }
                        *(Expr **)ib_push(&args) = a;
                    } while (match(p, TOK_COMMA));
                }
                expect(p, TOK_RPAREN, ")");
            }
            Expr *mc = expr_new(p->pool, EXPR_METHOD_CALL, line);
            mc->as.method_call.recv = e;
            mc->as.method_call.method = nm->start;
            mc->as.method_call.method_len = nm->len;
            mc->as.method_call.nargs = args.count;
            mc->as.method_call.args = ib_finish(&args, p->pool);
            e = mc;
        } else break;
    }
    return e;
}

static Expr *parse_unary(Parser *p) {
    const Token *t = peek(p);
    int line = t->line;
    UnOp op;
    if (t->kind == TOK_MINUS) op = UN_NEG;
    else if (t->kind == TOK_KW_NOT) op = UN_NOT;
    else if (t->kind == TOK_HASH) op = UN_LEN;
    else if (t->kind == TOK_TILDE) op = UN_BNOT;
    else return parse_prefix_chain(p);
    advance(p);
    Expr *operand = parse_prec(p, PREC_UNARY);
    if (!p->ok) return NULL;
    Expr *e = expr_new(p->pool, EXPR_UNOP, line);
    e->as.unop.op = op;
    e->as.unop.operand = operand;
    return e;
}

static Expr *parse_prec(Parser *p, int min_prec) {
    Expr *lhs = parse_unary(p);
    if (!p->ok) return NULL;
    while (1) {
        TokKind k = peek(p)->kind;
        int prec = prec_of(k);
        if (prec < min_prec) break;
        int line = peek(p)->line;
        advance(p);
        int next_min = (k == TOK_CONCAT || k == TOK_CARET) ? prec : prec + 1;
        Expr *rhs = parse_prec(p, next_min);
        if (!p->ok) return NULL;
        Expr *n = expr_new(p->pool, EXPR_BINOP, line);
        n->as.binop.op = binop_of(k);
        n->as.binop.lhs = lhs;
        n->as.binop.rhs = rhs;
        lhs = n;
    }
    return lhs;
}

static Expr *parse_expr(Parser *p) { return parse_prec(p, PREC_OR); }

/* ============================================================ */

/* Parse statements until one of `stops` (or EOF, always implicit) is the next
 * token. Most callers stop on a single keyword; if/elseif arms stop on any of
 * {else, elseif, end}. */
static void parse_block(Parser *p, Block *out, const TokKind *stops, int n_stops);
/* Convenience wrapper for the common single-stop case. */
static void parse_block1(Parser *p, Block *out, TokKind stop) {
    parse_block(p, out, &stop, 1);
}

static int is_block_end(TokKind k, const TokKind *stops, int n_stops) {
    if (k == TOK_EOF) return 1;
    for (int i = 0; i < n_stops; i++)
        if (k == stops[i]) return 1;
    return 0;
}

/* Parse a `<attr>` after seeing the leading TOK_LT. Consumes `< name >`,
 * validates `name` against the recognised set {const, close}, and returns the
 * attribute code (1 = const, 2 = close). On any malformed/unknown attribute it
 * sets the parser error and returns -1. Used by both `local` (which acts on the
 * code) and `global` (which validates but does not yet enforce). */
static int parse_attribute(Parser *p) {
    advance(p); /* < */
    if (peek(p)->kind != TOK_IDENT) {
        set_error(p, "expected attribute name after '<'");
        return -1;
    }
    const Token *a = advance(p);
    int attrib;
    if (a->len == 5 && memcmp(a->start, "const", 5) == 0)
        attrib = 1;
    else if (a->len == 5 && memcmp(a->start, "close", 5) == 0)
        attrib = 2;
    else {
        set_error(p, "unknown attribute");
        return -1;
    }
    if (!match(p, TOK_GT)) {
        set_error(p, "expected '>' after attribute");
        return -1;
    }
    return attrib;
}

static Stmt *parse_local(Parser *p) {
    int line = peek(p)->line;
    advance(p); /* local */

    /* local function name(...) ... end */
    if (peek(p)->kind == TOK_KW_FUNCTION) {
        advance(p); /* function */
        if (peek(p)->kind != TOK_IDENT) {
            set_error(p, "expected function name");
            return NULL;
        }
        const Token *name = advance(p);
        /* Declare the name in the current scope BEFORE parsing the body, so
         * the body can recursively reference itself. */
        int slot = frame_declare(cur_frame(p), name->start, name->len, name->line);
        if (slot < 0) {
            set_error(p, "too many locals");
            return NULL;
        }
        LuaFunc *fn = parse_function_body(p, line);
        if (!p->ok) return NULL;
        Stmt *s = stmt_new(p->pool, STMT_LOCAL_FUNC, line);
        s->as.local_func.name = name->start;
        s->as.local_func.name_len = name->len;
        s->as.local_func.local_idx = slot;
        s->as.local_func.func = fn;
        return s;
    }

    /* local [<attr>] name[<attr>] [, name[<attr>], ...] [= expr, ...]
     * Attributes (Lua 5.4+): <const> rejects later assignment at compile
     * time; <close> registers the value for __close on scope exit.
     * Lua 5.5 added the prefix form `local <attr> n1, n2` to apply the
     * same attribute to every name (per-name attribute still wins). */
    int default_attrib = 0;
    if (peek(p)->kind == TOK_LT) {
        default_attrib = parse_attribute(p);
        if (default_attrib < 0) return NULL;
    }
    if (peek(p)->kind != TOK_IDENT) {
        set_error(p, "expected identifier after `local`");
        return NULL;
    }
    ItemBuf names;
    ib_init(&names, sizeof(const Token *));
    ItemBuf attribs_b;
    ib_init(&attribs_b, sizeof(int));
#define LOCAL_FAIL()         \
    do {                     \
        ib_free(&names);     \
        ib_free(&attribs_b); \
        return NULL;         \
    } while (0)
    *(const Token **)ib_push(&names) = advance(p);
    *(int *)ib_push(&attribs_b) = default_attrib;
    /* Optional <attrib> immediately after the name (per-name overrides prefix). */
    if (peek(p)->kind == TOK_LT) {
        int a = parse_attribute(p);
        if (a < 0) LOCAL_FAIL();
        ((int *)attribs_b.data)[attribs_b.count - 1] = a;
    }
    while (match(p, TOK_COMMA)) {
        if (peek(p)->kind != TOK_IDENT) {
            set_error(p, "expected identifier");
            LOCAL_FAIL();
        }
        *(const Token **)ib_push(&names) = advance(p);
        *(int *)ib_push(&attribs_b) = default_attrib;
        if (peek(p)->kind == TOK_LT) {
            int a = parse_attribute(p);
            if (a < 0) LOCAL_FAIL();
            ((int *)attribs_b.data)[attribs_b.count - 1] = a;
        }
    }
    int n_names = (int)names.count;
    const Token **names_buf = names.data;
    int *attribs_buf = attribs_b.data;
    int n_close = 0;
    for (int i = 0; i < n_names; i++) n_close += attribs_buf[i] == 2;
    if (n_close > 1) {
        set_error(p, "multiple to-be-closed variables in local list");
        LOCAL_FAIL();
    }
    /* Parse RHS values BEFORE declaring locals — Lua scoping rule. */
    ItemBuf vals;
    ib_init(&vals, sizeof(Expr *));
    if (match(p, TOK_ASSIGN)) {
        do {
            Expr *v = parse_expr(p);
            if (!p->ok) {
                ib_free(&vals);
                LOCAL_FAIL();
            }
            *(Expr **)ib_push(&vals) = v;
        } while (match(p, TOK_COMMA));
    }
    int n_values = (int)vals.count;
    /* Now declare locals. */
    int *local_idxs = node_pool_alloc(p->pool, sizeof(int) * n_names);
    int any_attrib = 0;
    for (int i = 0; i < n_names; i++) {
        int slot = frame_declare(cur_frame(p), names_buf[i]->start, names_buf[i]->len, names_buf[i]->line);
        if (slot < 0) {
            set_error(p, "too many locals");
            ib_free(&vals);
            LOCAL_FAIL();
        }
        local_idxs[i] = slot;
        if (attribs_buf[i]) {
            FuncFrame *f = cur_frame(p);
            f->locals[f->local_count - 1].attrib = attribs_buf[i];
            if (attribs_buf[i] == 1 && n_values == n_names)
                f->locals[f->local_count - 1].const_init = ((Expr **)vals.data)[i];
            any_attrib = 1;
        }
    }
    int *attribs = NULL;
    const char **attrib_names = NULL;
    size_t *attrib_name_lens = NULL;
    if (any_attrib) {
        attribs = node_pool_alloc(p->pool, sizeof(int) * n_names);
        attrib_names = node_pool_alloc(p->pool, sizeof(const char *) * n_names);
        attrib_name_lens = node_pool_alloc(p->pool, sizeof(size_t) * n_names);
        for (int i = 0; i < n_names; i++) {
            attribs[i] = attribs_buf[i];
            attrib_names[i] = names_buf[i]->start;
            attrib_name_lens[i] = names_buf[i]->len;
        }
    }
    Stmt *s = stmt_new(p->pool, STMT_LOCAL, line);
    s->as.local.n_names = n_names;
    s->as.local.local_idxs = local_idxs;
    s->as.local.attribs = attribs;
    s->as.local.names = attrib_names;
    s->as.local.name_lens = attrib_name_lens;
    s->as.local.n_values = n_values;
    if (n_values) {
        s->as.local.values = ib_finish(&vals, p->pool);
    } else {
        s->as.local.values = NULL;
        ib_free(&vals);
    }
    ib_free(&names);
    ib_free(&attribs_b);
#undef LOCAL_FAIL
    return s;
}

static Stmt *parse_if(Parser *p) {
    /* An if/elseif arm body ends at the next else/elseif/end. */
    static const TokKind ARM_STOPS[] = {TOK_KW_ELSE, TOK_KW_ELSEIF, TOK_KW_END};
    int line = peek(p)->line;
    advance(p);
    ItemBuf arms;
    ib_init(&arms, sizeof(IfArm));
    Expr *cond = parse_expr(p);
    if (!p->ok) {
        ib_free(&arms);
        return NULL;
    }
    expect(p, TOK_KW_THEN, "then");
    Block body = {0};
    int mark = frame_mark(cur_frame(p));
    parse_block(p, &body, ARM_STOPS, 3);
    scope_rewind(p, mark);
    if (!p->ok) {
        ib_free(&arms);
        return NULL;
    }
    *(IfArm *)ib_push(&arms) = (IfArm){.cond = cond, .body = body};

    while (peek(p)->kind == TOK_KW_ELSEIF) {
        advance(p);
        Expr *c = parse_expr(p);
        if (!p->ok) {
            ib_free(&arms);
            return NULL;
        }
        expect(p, TOK_KW_THEN, "then");
        Block b = {0};
        int m = frame_mark(cur_frame(p));
        parse_block(p, &b, ARM_STOPS, 3);
        scope_rewind(p, m);
        if (!p->ok) {
            ib_free(&arms);
            return NULL;
        }
        *(IfArm *)ib_push(&arms) = (IfArm){.cond = c, .body = b};
    }

    int has_else = 0;
    Block else_body = {0};
    if (match(p, TOK_KW_ELSE)) {
        has_else = 1;
        int m = frame_mark(cur_frame(p));
        parse_block1(p, &else_body, TOK_KW_END);
        scope_rewind(p, m);
        if (!p->ok) {
            ib_free(&arms);
            return NULL;
        }
    }
    expect(p, TOK_KW_END, "end (of if)");

    Stmt *s = stmt_new(p->pool, STMT_IF, line);
    s->as.if_stmt.narms = arms.count;
    s->as.if_stmt.arms = ib_finish(&arms, p->pool);
    s->as.if_stmt.has_else = has_else;
    s->as.if_stmt.else_body = else_body;
    return s;
}

static Stmt *parse_while(Parser *p) {
    int line = peek(p)->line;
    advance(p);
    Expr *cond = parse_expr(p);
    if (!p->ok) return NULL;
    expect(p, TOK_KW_DO, "do");
    Block body = {0};
    int mark = frame_mark(cur_frame(p));
    parse_block1(p, &body, TOK_KW_END);
    scope_rewind(p, mark);
    expect(p, TOK_KW_END, "end (of while)");
    if (!p->ok) return NULL;
    Stmt *s = stmt_new(p->pool, STMT_WHILE, line);
    s->as.while_stmt.cond = cond;
    s->as.while_stmt.body = body;
    return s;
}

static Stmt *parse_do(Parser *p) {
    int line = peek(p)->line;
    advance(p);
    Block body = {0};
    int mark = frame_mark(cur_frame(p));
    parse_block1(p, &body, TOK_KW_END);
    scope_rewind(p, mark);
    expect(p, TOK_KW_END, "end (of do)");
    if (!p->ok) return NULL;
    Stmt *s = stmt_new(p->pool, STMT_DO, line);
    s->as.do_stmt.body = body;
    return s;
}

static int looks_like_block_end(TokKind k) {
    return k == TOK_EOF || k == TOK_KW_END || k == TOK_KW_ELSE ||
           k == TOK_KW_ELSEIF || k == TOK_KW_UNTIL || k == TOK_SEMI;
}

static Stmt *parse_return(Parser *p) {
    int line = peek(p)->line;
    advance(p);
    ItemBuf vals;
    ib_init(&vals, sizeof(Expr *));
    if (!looks_like_block_end(peek(p)->kind)) {
        do {
            Expr *v = parse_expr(p);
            if (!p->ok) {
                ib_free(&vals);
                return NULL;
            }
            *(Expr **)ib_push(&vals) = v;
        } while (match(p, TOK_COMMA));
    }
    match(p, TOK_SEMI);
    Stmt *s = stmt_new(p->pool, STMT_RETURN, line);
    s->as.return_stmt.n_values = (int)vals.count;
    if (vals.count) {
        s->as.return_stmt.values = ib_finish(&vals, p->pool);
    } else {
        ib_free(&vals);
    }
    return s;
}

/* <const> enforcement for an assignment target: a const local of this frame,
 * one captured from an enclosing frame, or a read-only global. */
static int check_assignable(Parser *p, const Expr *e) {
    if (e->kind != EXPR_VAR) return 1;
    int is_const = e->as.var.ro;
    if (e->as.var.kind == VAR_LOCAL)
        is_const = frame_local_attrib_by_slot(cur_frame(p), e->as.var.idx) == 1;
    else if (e->as.var.kind == VAR_UPVAL)
        is_const = upval_is_const(p, e->as.var.idx);
    if (!is_const) return 1;
    char buf[160];
    snprintf(buf, sizeof(buf), "attempt to assign to const variable '%.*s'", (int)e->as.var.name_len,
             e->as.var.name);
    set_error(p, buf);
    return 0;
}

static AssignTarget expr_to_target(Expr *e) {
    AssignTarget t = {0};
    if (e->kind == EXPR_VAR) {
        t.kind = TGT_VAR;
        t.as.var.kind = e->as.var.kind;
        t.as.var.idx = e->as.var.idx;
    } else {
        t.kind = TGT_INDEX;
        t.as.index.table = e->as.index.table;
        t.as.index.key = e->as.index.key;
    }
    return t;
}

static Stmt *parse_ident_stmt(Parser *p) {
    int line = peek(p)->line;
    Expr *first = parse_prefix_chain(p);
    if (!p->ok) return NULL;

    if (first->kind == EXPR_CALL || first->kind == EXPR_METHOD_CALL) {
        Stmt *s = stmt_new(p->pool, STMT_EXPR, line);
        s->as.expr_stmt.expr = first;
        return s;
    }
    if (first->kind != EXPR_VAR && first->kind != EXPR_INDEX) {
        set_error(p, "expression statement must be a call or assignment");
        return NULL;
    }
    /* Reassigning a builtin name (e.g. `print = my_print`) is valid Lua —
     * the assignment writes a new entry in _G. Codegen routes it through
     * \$g_globals just like any other global write. */

    ItemBuf targets;
    ib_init(&targets, sizeof(AssignTarget));
    if (!check_assignable(p, first)) {
        ib_free(&targets);
        return NULL;
    }
    *(AssignTarget *)ib_push(&targets) = expr_to_target(first);
    while (match(p, TOK_COMMA)) {
        Expr *t = parse_prefix_chain(p);
        if (!p->ok) {
            ib_free(&targets);
            return NULL;
        }
        if (t->kind != EXPR_VAR && t->kind != EXPR_INDEX) {
            set_error(p, "invalid assignment target");
            ib_free(&targets);
            return NULL;
        }
        if (!check_assignable(p, t)) {
            ib_free(&targets);
            return NULL;
        }
        *(AssignTarget *)ib_push(&targets) = expr_to_target(t);
    }
    expect(p, TOK_ASSIGN, "= (assignment)");
    if (!p->ok) {
        ib_free(&targets);
        return NULL;
    }
    ItemBuf vals;
    ib_init(&vals, sizeof(Expr *));
    do {
        Expr *v = parse_expr(p);
        if (!p->ok) {
            ib_free(&targets);
            ib_free(&vals);
            return NULL;
        }
        *(Expr **)ib_push(&vals) = v;
    } while (match(p, TOK_COMMA));
    Stmt *s = stmt_new(p->pool, STMT_ASSIGN, line);
    s->as.assign.n_targets = (int)targets.count;
    s->as.assign.targets = ib_finish(&targets, p->pool);
    s->as.assign.n_values = (int)vals.count;
    s->as.assign.values = ib_finish(&vals, p->pool);
    return s;
}

static Stmt *parse_for(Parser *p) {
    int line = peek(p)->line;
    advance(p); /* for */
    if (peek(p)->kind != TOK_IDENT) {
        set_error(p, "expected identifier after `for`");
        return NULL;
    }
    const Token *first = advance(p);
    if (peek(p)->kind == TOK_ASSIGN) {
        /* numeric */
        advance(p);
        Expr *start = parse_expr(p);
        if (!p->ok) return NULL;
        expect(p, TOK_COMMA, ",");
        Expr *stop = parse_expr(p);
        if (!p->ok) return NULL;
        Expr *step = NULL;
        if (match(p, TOK_COMMA)) {
            step = parse_expr(p);
            if (!p->ok) return NULL;
        }
        expect(p, TOK_KW_DO, "do");
        int mark = frame_mark(cur_frame(p));
        int slot = frame_declare(cur_frame(p), first->start, first->len, first->line);
        if (slot < 0) {
            set_error(p, "too many locals");
            return NULL;
        }
        frame_mark_last_const(cur_frame(p)); /* numeric control var is const */
        Block body = {0};
        parse_block1(p, &body, TOK_KW_END);
        scope_rewind(p, mark);
        expect(p, TOK_KW_END, "end (of for)");
        if (!p->ok) return NULL;
        Stmt *s = stmt_new(p->pool, STMT_FOR_NUM, line);
        s->as.for_num.name = first->start;
        s->as.for_num.name_len = first->len;
        s->as.for_num.local_idx = slot;
        s->as.for_num.start = start;
        s->as.for_num.stop = stop;
        s->as.for_num.step = step;
        s->as.for_num.body = body;
        return s;
    }
    /* generic: for k [, v, ...] in expr_list do ... end */
    ItemBuf names;
    ib_init(&names, sizeof(const Token *));
    *(const Token **)ib_push(&names) = first;
    while (match(p, TOK_COMMA)) {
        if (peek(p)->kind != TOK_IDENT) {
            set_error(p, "expected name");
            ib_free(&names);
            return NULL;
        }
        *(const Token **)ib_push(&names) = advance(p);
    }
    expect(p, TOK_KW_IN, "in");
    ItemBuf exprs;
    ib_init(&exprs, sizeof(Expr *));
    do {
        Expr *e = parse_expr(p);
        if (!p->ok) {
            ib_free(&names);
            ib_free(&exprs);
            return NULL;
        }
        *(Expr **)ib_push(&exprs) = e;
    } while (match(p, TOK_COMMA));
    expect(p, TOK_KW_DO, "do");
    int n_names = (int)names.count;
    const Token **names_toks = names.data;
    int mark = frame_mark(cur_frame(p));
    int *local_idxs = node_pool_alloc(p->pool, sizeof(int) * n_names);
    const char **names_arr = node_pool_alloc(p->pool, sizeof(char *) * n_names);
    size_t *lens_arr = node_pool_alloc(p->pool, sizeof(size_t) * n_names);
    for (int i = 0; i < n_names; i++) {
        int slot = frame_declare(cur_frame(p), names_toks[i]->start, names_toks[i]->len, names_toks[i]->line);
        if (slot < 0) {
            set_error(p, "too many locals");
            ib_free(&names);
            ib_free(&exprs);
            return NULL;
        }
        /* Lua 5.5: only the first (control) variable of a generic for is
         * const; the remaining variables are ordinary assignable locals. */
        if (i == 0) frame_mark_last_const(cur_frame(p));
        local_idxs[i] = slot;
        names_arr[i] = names_toks[i]->start;
        lens_arr[i] = names_toks[i]->len;
    }
    ib_free(&names);
    Block body = {0};
    parse_block1(p, &body, TOK_KW_END);
    scope_rewind(p, mark);
    expect(p, TOK_KW_END, "end (of for)");
    if (!p->ok) {
        ib_free(&exprs);
        return NULL;
    }
    Stmt *s = stmt_new(p->pool, STMT_FOR_GEN, line);
    s->as.for_gen.n_names = n_names;
    s->as.for_gen.names = names_arr;
    s->as.for_gen.name_lens = lens_arr;
    s->as.for_gen.local_idxs = local_idxs;
    s->as.for_gen.n_exprs = (int)exprs.count;
    s->as.for_gen.exprs = ib_finish(&exprs, p->pool);
    s->as.for_gen.body = body;
    s->as.for_gen.end_line = last_line(p);
    return s;
}

static Stmt *parse_repeat(Parser *p) {
    int line = peek(p)->line;
    advance(p); /* repeat */
    Block body = {0};
    int mark = frame_mark(cur_frame(p));
    parse_block1(p, &body, TOK_KW_UNTIL);
    /* `until cond` is evaluated in scope where the loop's locals are still visible */
    expect(p, TOK_KW_UNTIL, "until");
    Expr *cond = parse_expr(p);
    body.end_line = last_line(p); /* the body's <close> vars close after cond */
    scope_rewind(p, mark);
    if (!p->ok) return NULL;
    Stmt *s = stmt_new(p->pool, STMT_REPEAT, line);
    s->as.repeat.body = body;
    s->as.repeat.cond = cond;
    return s;
}

static Stmt *parse_break(Parser *p) {
    int line = peek(p)->line;
    advance(p);
    Stmt *s = stmt_new(p->pool, STMT_BREAK, line);
    return s;
}

/* Is a label of this name visible here: defined earlier in this block or an
 * enclosing one of the same function? */
static int label_visible(const Parser *p, const char *name, size_t name_len) {
    const LabelRec *l = p->labels.data;
    for (size_t i = p->fn_labels; i < p->labels.count; i++)
        if (l[i].name_len == name_len && memcmp(l[i].name, name, name_len) == 0) return 1;
    return 0;
}

/* Does the label just parsed end its block: only labels and `;` follow before
 * the block closes? (`until` doesn't count: its condition still sees the
 * body's locals.) */
static int label_ends_block(Parser *p) {
    for (size_t i = 0;; i++) {
        TokKind k = peek_at(p, i)->kind;
        if (k == TOK_SEMI) continue;
        if (k == TOK_DBLCOLON && peek_at(p, i + 1)->kind == TOK_IDENT && peek_at(p, i + 2)->kind == TOK_DBLCOLON) {
            i += 2;
            continue;
        }
        return k == TOK_KW_END || k == TOK_KW_ELSE || k == TOK_KW_ELSEIF || k == TOK_EOF;
    }
}

static Stmt *parse_goto(Parser *p) {
    int line = peek(p)->line;
    advance(p); /* goto */
    if (peek(p)->kind != TOK_IDENT) {
        set_error(p, "expected identifier after `goto`");
        return NULL;
    }
    const Token *nm = advance(p);
    /* A jump to a label already visible goes backward and can't enter a
     * scope; a forward one waits for its label (parse_label). */
    if (!label_visible(p, nm->start, nm->len))
        *(GotoRec *)ib_push(&p->gotos) = (GotoRec){
            .name = nm->start, .name_len = nm->len, .line = line, .nactvar = cur_frame(p)->local_count};
    Stmt *s = stmt_new(p->pool, STMT_GOTO, line);
    s->as.label.name = nm->start;
    s->as.label.name_len = nm->len;
    return s;
}

static Stmt *parse_label(Parser *p) {
    int line = peek(p)->line;
    advance(p); /* :: */
    if (peek(p)->kind != TOK_IDENT) {
        set_error(p, "expected identifier inside `::...::`");
        return NULL;
    }
    const Token *nm = advance(p);
    if (peek(p)->kind != TOK_DBLCOLON) {
        set_error(p, "expected `::` after label name");
        return NULL;
    }
    advance(p);
    /* A label that ends its block stands outside the block's declarations,
     * so `goto continue` past a local is fine; anywhere else, a pending goto
     * to it must not jump into the scope of a declaration made since. */
    int nactvar = label_ends_block(p) ? p->blk_nactvar : cur_frame(p)->local_count;
    GotoRec *g = p->gotos.data;
    for (size_t i = p->blk_gotos; i < p->gotos.count; i++) {
        if (g[i].resolved || g[i].name_len != nm->len || memcmp(g[i].name, nm->start, nm->len) != 0) continue;
        if (g[i].nactvar < nactvar) {
            const LocalSlot *d = &cur_frame(p)->locals[g[i].nactvar];
            char buf[256];
            snprintf(buf, sizeof(buf), "<goto %.*s> at line %d jumps into the scope of '%.*s'", (int)nm->len,
                     nm->start, g[i].line, d->name ? (int)d->name_len : 1, d->name ? d->name : "*");
            set_error(p, buf);
            return NULL;
        }
        g[i].resolved = 1;
    }
    *(LabelRec *)ib_push(&p->labels) = (LabelRec){.name = nm->start, .name_len = nm->len, .nactvar = nactvar};
    Stmt *s = stmt_new(p->pool, STMT_LABEL, line);
    s->as.label.name = nm->start;
    s->as.label.name_len = nm->len;
    return s;
}

static Stmt *parse_global(Parser *p) {
    int line = peek(p)->line;
    advance(p); /* global */

    /* `global function name(...) ... end` declares name (read-write) before
     * the body, so the body can refer to it, then initializes it as
     * `global name = function(...) ... end` would (raising if it is already
     * defined). */
    if (match(p, TOK_KW_FUNCTION)) {
        if (peek(p)->kind != TOK_IDENT) {
            set_error(p, "expected function name");
            return NULL;
        }
        const Token *fname = advance(p);
        int gi = global_index(p, fname->start, fname->len);
        if (gi < 0) return NULL;
        if (frame_declare_global(cur_frame(p), fname->start, fname->len, 0) < 0) {
            set_error(p, "too many declarations");
            return NULL;
        }
        Expr *fn = expr_new(p->pool, EXPR_FUNCTION, line);
        fn->as.func_expr.func = parse_function_body_ex(p, line, 0);
        if (!p->ok) return NULL;
        Stmt *s = stmt_new(p->pool, STMT_GLOBAL, line);
        s->as.global_decl.n_names = 1;
        s->as.global_decl.global_idxs = node_pool_alloc(p->pool, sizeof(int));
        s->as.global_decl.global_idxs[0] = gi;
        s->as.global_decl.n_values = 1;
        s->as.global_decl.values = node_pool_alloc(p->pool, sizeof(Expr *));
        s->as.global_decl.values[0] = fn;
        return s;
    }

    /* Optional prefix `<attr>` — `global <const> ...` — applying to every
     * name (a per-name attribute wins). */
    int default_attrib = 0;
    if (peek(p)->kind == TOK_LT) {
        default_attrib = parse_attribute(p);
        if (default_attrib < 0) return NULL;
    }
    if (default_attrib == 2) {
        set_error(p, "global variables cannot be to-be-closed");
        return NULL;
    }

    /* Collective form: `global *` / `global<const> *` declares every name
     * not declared otherwise as a global (read-only with <const>). */
    if (match(p, TOK_STAR)) {
        if (frame_declare_global(cur_frame(p), NULL, 0, default_attrib) < 0) set_error(p, "too many declarations");
        return NULL; /* parse_block ignores NULL — no AST node needed */
    }

    if (peek(p)->kind != TOK_IDENT) {
        set_error(p, "expected identifier after `global`");
        return NULL;
    }
    ItemBuf names, attribs_b, vals;
    ib_init(&names, sizeof(const Token *));
    ib_init(&attribs_b, sizeof(int));
    ib_init(&vals, sizeof(Expr *));
#define GLOBAL_FAIL()        \
    do {                     \
        ib_free(&names);     \
        ib_free(&attribs_b); \
        ib_free(&vals);      \
        return NULL;         \
    } while (0)
    do {
        if (peek(p)->kind != TOK_IDENT) {
            set_error(p, "expected identifier");
            GLOBAL_FAIL();
        }
        const Token *nm = advance(p);
        int attrib = peek(p)->kind == TOK_LT ? parse_attribute(p) : default_attrib;
        if (attrib < 0) GLOBAL_FAIL();
        if (attrib == 2) {
            set_error_at(p, nm->line, "global variables cannot be to-be-closed");
            GLOBAL_FAIL();
        }
        *(const Token **)ib_push(&names) = nm;
        *(int *)ib_push(&attribs_b) = attrib;
    } while (match(p, TOK_COMMA));
    int n_names = (int)names.count;
    const Token **names_buf = names.data;
    int *global_idxs = node_pool_alloc(p->pool, sizeof(int) * n_names);
    for (int i = 0; i < n_names; i++)
        if ((global_idxs[i] = global_index(p, names_buf[i]->start, names_buf[i]->len)) < 0) GLOBAL_FAIL();
    if (match(p, TOK_ASSIGN)) {
        do {
            Expr *v = parse_expr(p);
            if (!p->ok) GLOBAL_FAIL();
            *(Expr **)ib_push(&vals) = v;
        } while (match(p, TOK_COMMA));
    }
    /* The names come into scope after their initializers, as in reference Lua. */
    for (int i = 0; i < n_names; i++)
        if (frame_declare_global(cur_frame(p), names_buf[i]->start, names_buf[i]->len,
                                 ((int *)attribs_b.data)[i]) < 0) {
            set_error(p, "too many declarations");
            GLOBAL_FAIL();
        }
    Stmt *s = stmt_new(p->pool, STMT_GLOBAL, line);
    s->as.global_decl.n_names = n_names;
    s->as.global_decl.global_idxs = global_idxs;
    s->as.global_decl.n_values = (int)vals.count;
    s->as.global_decl.values = vals.count ? ib_finish(&vals, p->pool) : NULL;
    ib_free(&vals);
    ib_free(&names);
    ib_free(&attribs_b);
#undef GLOBAL_FAIL
    return s;
}

/* `function NAME (.NAME)* (:NAME)? (params) body end` — top-level form.
 * Lowers to an assignment whose target is built from the dotted path and
 * whose value is an EXPR_FUNCTION. The `:` variant prepends an implicit
 * `self` parameter to the function. */
static Stmt *parse_function_stmt(Parser *p) {
    int line = peek(p)->line;
    advance(p); /* function */
    if (peek(p)->kind != TOK_IDENT) {
        set_error(p, "expected function name");
        return NULL;
    }
    const Token *first = advance(p);
    VarKind kind;
    int idx, ro;
    if (!resolve_name(p, first->start, first->len, &kind, &idx, &ro)) {
        char buf[160];
        snprintf(buf, sizeof(buf),
                 "function `%.*s` is not declared (add `global %.*s` first or use `local function`)",
                 (int)first->len, first->start, (int)first->len, first->start);
        set_error(p, buf);
        return NULL;
    }
    /* A builtin name is redefined like `print = function ... end` would:
     * the assignment writes a new _G entry. */
    /* Build the base expression for the path. */
    Expr *base = expr_new(p->pool, EXPR_VAR, line);
    base->as.var.name = first->start;
    base->as.var.name_len = first->len;
    base->as.var.kind = kind;
    base->as.var.idx = idx;
    base->as.var.ro = ro;
    /* `function f()` assigns f itself (`function T.m()` only reads T) */
    if (peek(p)->kind != TOK_DOT && peek(p)->kind != TOK_COLON && !check_assignable(p, base)) return NULL;

    /* Walk .NAME chain (intermediate field access). */
    while (peek(p)->kind == TOK_DOT) {
        advance(p);
        if (peek(p)->kind != TOK_IDENT) {
            set_error(p, "expected name after '.'");
            return NULL;
        }
        base = make_index(p->pool, base, advance(p));
    }
    /* Optional :METHOD suffix. */
    int with_self = 0;
    if (peek(p)->kind == TOK_COLON) {
        advance(p);
        if (peek(p)->kind != TOK_IDENT) {
            set_error(p, "expected name after ':'");
            return NULL;
        }
        base = make_index(p->pool, base, advance(p));
        with_self = 1;
    }
    /* base is now the assignment target. */
    AssignTarget target = expr_to_target(base);

    LuaFunc *fn = parse_function_body_ex(p, line, with_self);
    if (!p->ok) return NULL;
    Expr *func_expr = expr_new(p->pool, EXPR_FUNCTION, line);
    func_expr->as.func_expr.func = fn;

    Stmt *s = stmt_new(p->pool, STMT_ASSIGN, line);
    s->as.assign.n_targets = 1;
    s->as.assign.targets = node_pool_alloc(p->pool, sizeof(AssignTarget));
    s->as.assign.targets[0] = target;
    s->as.assign.n_values = 1;
    s->as.assign.values = node_pool_alloc(p->pool, sizeof(Expr *));
    s->as.assign.values[0] = func_expr;
    return s;
}

static Stmt *parse_stmt(Parser *p) {
    switch (peek(p)->kind) {
    case TOK_SEMI: advance(p); return NULL;
    case TOK_KW_LOCAL: return parse_local(p);
    case TOK_KW_FUNCTION: return parse_function_stmt(p);
    case TOK_KW_IF: return parse_if(p);
    case TOK_KW_WHILE: return parse_while(p);
    case TOK_KW_DO: return parse_do(p);
    case TOK_KW_RETURN: return parse_return(p);
    case TOK_KW_FOR: return parse_for(p);
    case TOK_KW_REPEAT: return parse_repeat(p);
    case TOK_KW_BREAK: return parse_break(p);
    case TOK_KW_GOTO: return parse_goto(p);
    case TOK_DBLCOLON: return parse_label(p);
    case TOK_LPAREN:
        /* `(prefixexp)(args)` or `(prefixexp):method(args)` are valid
         * statements — `parse_ident_stmt` already walks a prefix chain
         * via `parse_prefix_chain`, which handles a paren-grouped primary. */
        return parse_ident_stmt(p);
    case TOK_IDENT: {
        /* `global` is a contextual keyword: it introduces a declaration
         * only when followed by a name, `function`, an attribute `<`, or
         * the wildcard `*`. In any other position (`global = 5`,
         * `global.x = 1`, `global()`, `global:m()`) it is an ordinary
         * identifier, so fall through to the assignment/call parser. The
         * lexer keeps it as a plain TOK_IDENT; we disambiguate here. */
        const Token *t = peek(p);
        if (t->len == 6 && memcmp(t->start, "global", 6) == 0) {
            TokKind nxt = peek_at(p, 1)->kind;
            if (nxt == TOK_IDENT || nxt == TOK_KW_FUNCTION ||
                nxt == TOK_LT || nxt == TOK_STAR) {
                return parse_global(p);
            }
        }
        return parse_ident_stmt(p);
    }
    default:
        set_error(p, "expected a statement");
        return NULL;
    }
}

static void parse_block(Parser *p, Block *out, const TokKind *stops, int n_stops) {
    Stmt **vec = NULL;
    size_t count = 0, cap = 0;
    /* The block's labels are visible until it ends; a label in it may take
     * the gotos pending from here on (its own, and those its nested blocks
     * leave unresolved). */
    size_t outer_labels = p->labels.count, outer_gotos = p->blk_gotos;
    int outer_nactvar = p->blk_nactvar;
    p->blk_gotos = p->gotos.count;
    p->blk_nactvar = cur_frame(p)->local_count;
    while (p->ok && !is_block_end(peek(p)->kind, stops, n_stops)) {
        Stmt *st = parse_stmt(p);
        if (!p->ok) break;
        if (!st) continue;
        if (count == cap) {
            cap = cap ? cap * 2 : 8;
            vec = xrealloc(vec, cap * sizeof(Stmt *));
        }
        vec[count++] = st;
    }
    out->count = count;
    out->end_line = last_line(p);
    p->labels.count = outer_labels;
    p->blk_gotos = outer_gotos;
    p->blk_nactvar = outer_nactvar;
    if (count) {
        out->items = node_pool_alloc(p->pool, sizeof(Stmt *) * count);
        memcpy(out->items, vec, sizeof(Stmt *) * count);
    } else {
        out->items = NULL;
    }
    free(vec);
}

/* Parse `(params) body end` after a `function` keyword. Pushes/pops a frame.
 * If `with_self`, an implicit "self" parameter is declared first (for the
 * `:` method-definition sugar). */
static LuaFunc *parse_function_body_ex(Parser *p, int line, int with_self);

static LuaFunc *parse_function_body(Parser *p, int line) {
    return parse_function_body_ex(p, line, /*with_self*/ 0);
}

/* A function with a named vararg table (`...t`) starts its body with the
 * declaration `local <const> t = <the extra arguments as a table>`, so every
 * analysis sees t as an ordinary read-only local. */
static void prepend_vararg_decl(Parser *p, Block *body, const FuncFrame *f, int line) {
    Expr *pack = expr_new(p->pool, EXPR_VARARG, line);
    pack->as.vararg.tab = NULL;
    pack->as.vararg.pack = 1;
    Stmt *s = stmt_new(p->pool, STMT_LOCAL, line);
    s->as.local.n_names = 1;
    s->as.local.local_idxs = node_pool_alloc(p->pool, sizeof(int));
    s->as.local.local_idxs[0] = f->vararg_slot;
    s->as.local.attribs = node_pool_alloc(p->pool, sizeof(int));
    s->as.local.attribs[0] = 1;
    s->as.local.names = node_pool_alloc(p->pool, sizeof(const char *));
    s->as.local.names[0] = f->vararg_name;
    s->as.local.name_lens = node_pool_alloc(p->pool, sizeof(size_t));
    s->as.local.name_lens[0] = f->vararg_name_len;
    s->as.local.n_values = 1;
    s->as.local.values = node_pool_alloc(p->pool, sizeof(Expr *));
    s->as.local.values[0] = pack;
    Stmt **items = node_pool_alloc(p->pool, sizeof(Stmt *) * (body->count + 1));
    items[0] = s;
    if (body->count) memcpy(items + 1, body->items, sizeof(Stmt *) * body->count);
    body->items = items;
    body->count++;
}

static LuaFunc *parse_function_body_ex(Parser *p, int line, int with_self) {
    if (p->n_funcs >= MAX_FUNCS) {
        set_error(p, "too many functions");
        return NULL;
    }
    int func_idx = p->n_funcs;
    LuaFunc *fn = func_new(p->pool, func_idx, line);
    fn->parent_idx = p->cur_fn;
    p->funcs[p->n_funcs++] = fn;

    if (p->frame_depth + 1 >= MAX_FRAME_DEPTH) {
        set_error(p, "function nesting too deep");
        return NULL;
    }
    int prev_fn = p->cur_fn;
    p->cur_fn = func_idx;
    p->frame_depth++;
    frame_init(cur_frame(p));
    cur_frame(p)->barrier = p->next_barrier;
    p->next_barrier = 0;

    int n_params = 0;
    if (with_self) {
        /* implicit `self` for : method definitions */
        frame_declare(cur_frame(p), "self", 4, line);
        n_params++;
    }
    expect(p, TOK_LPAREN, "( in function declaration");
    if (peek(p)->kind != TOK_RPAREN) {
        do {
            if (peek(p)->kind == TOK_ELLIPSIS) {
                advance(p);
                FuncFrame *f = cur_frame(p);
                f->is_vararg = 1;
                /* Lua 5.5 named vararg table: `...name` makes `name` a
                 * read-only local holding {extra args..., n = count}. It is
                 * declared by a `local <const>` the body starts with (below). */
                if (peek(p)->kind == TOK_IDENT) {
                    const Token *vn = advance(p);
                    f->vararg_slot = frame_declare(f, vn->start, vn->len, vn->line);
                    if (f->vararg_slot < 0) {
                        set_error(p, "too many locals");
                        break;
                    }
                    frame_mark_last_const(f);
                    f->vararg_name = vn->start;
                    f->vararg_name_len = vn->len;
                }
                break;
            }
            if (peek(p)->kind != TOK_IDENT) {
                set_error(p, "expected parameter name");
                break;
            }
            const Token *pn = advance(p);
            if (frame_declare(cur_frame(p), pn->start, pn->len, pn->line) < 0) {
                set_error(p, "too many params");
                break;
            }
            n_params++;
        } while (match(p, TOK_COMMA));
    }
    expect(p, TOK_RPAREN, ")");

    Block body = {0};
    size_t outer_fn_labels = p->fn_labels, outer_fn_gotos = p->fn_gotos;
    p->fn_labels = p->labels.count;
    p->fn_gotos = p->gotos.count;
    parse_block1(p, &body, TOK_KW_END);
    p->gotos.count = p->fn_gotos; /* unmatched: codegen reports "no visible label" */
    p->fn_labels = outer_fn_labels;
    p->fn_gotos = outer_fn_gotos;
    expect(p, TOK_KW_END, "end (of function)");
    body.end_line = last_line(p);
    if (p->ok && cur_frame(p)->vararg_slot >= 0) prepend_vararg_decl(p, &body, cur_frame(p), line);

    fn->n_params = n_params;
    fn->n_locals = cur_frame(p)->next_slot;
    fn->body = body;
    fn->is_vararg = cur_frame(p)->is_vararg;
    fn->n_upvalues = cur_frame(p)->n_upvalues;
    if (fn->n_upvalues) {
        fn->upvalues = node_pool_alloc(p->pool, sizeof(UpvalueRef) * fn->n_upvalues);
        memcpy(fn->upvalues, cur_frame(p)->upvalues, sizeof(UpvalueRef) * fn->n_upvalues);
    } else {
        fn->upvalues = NULL;
    }
    if (fn->n_locals) {
        fn->captured = node_pool_alloc(p->pool, (size_t)fn->n_locals);
        memcpy(fn->captured, cur_frame(p)->captured, (size_t)fn->n_locals);
        fn->decls = copy_decls(p->pool, cur_frame(p), fn->n_locals);
    } else {
        fn->captured = NULL;
    }

    p->frame_depth--;
    p->cur_fn = prev_fn;
    return fn;
}

ParseResult parse(const TokenList *tokens, NodePool *pool) {
    Parser p = {.toks = tokens, .pool = pool, .ok = 1, .frame_depth = 0, .cur_fn = -1};
    frame_init(&p.frames[0]);
    ib_init(&p.labels, sizeof(LabelRec));
    ib_init(&p.gotos, sizeof(GotoRec));
    ib_init(&p.loads, sizeof(StaticLoad));
    ib_init(&p.chunks, sizeof(LoadedChunk *));
    /* Pre-declare stdlib library tables and well-known globals so user code can name them. */
    globals_declare(&p, "math", 4);
    globals_declare(&p, "string", 6);
    globals_declare(&p, "io", 2);
    globals_declare(&p, "table", 5);
    globals_declare(&p, "utf8", 4);
    globals_declare(&p, "debug", 5);
    globals_declare(&p, "package", 7);
    /* Stub libraries — empty tables, but their names exist so `require`
     * succeeds and `os == os` identity checks pass. */
    globals_declare(&p, "os", 2);
    globals_declare(&p, "coroutine", 9);
    globals_declare(&p, "_VERSION", 8);
    globals_declare(&p, "_G", 2);

    Block main = {0};
    parse_block1(&p, &main, TOK_EOF);
    if (p.ok) apply_static_loads(&p, &main);

    ParseResult r = {0};
    r.ok = p.ok;
    r.main_body = main;
    r.main_n_locals = p.frames[0].next_slot;
    if (r.main_n_locals) {
        r.main_captured = node_pool_alloc(pool, (size_t)r.main_n_locals);
        memcpy(r.main_captured, p.frames[0].captured, (size_t)r.main_n_locals);
        r.main_decls = copy_decls(pool, &p.frames[0], r.main_n_locals);
    }
    r.funcs.count = (size_t)p.n_funcs;
    if (p.n_funcs) {
        r.funcs.items = xmalloc(sizeof(LuaFunc *) * p.n_funcs);
        memcpy(r.funcs.items, p.funcs, sizeof(LuaFunc *) * p.n_funcs);
    }
    r.globals.count = (size_t)p.n_globals;
    if (p.n_globals) {
        r.globals.items = xmalloc(sizeof(GlobalDecl) * p.n_globals);
        memcpy(r.globals.items, p.globals, sizeof(GlobalDecl) * p.n_globals);
    }
    if (!p.ok) memcpy(r.error, p.error, sizeof(r.error));
    ib_free(&p.labels);
    ib_free(&p.gotos);
    ib_free(&p.loads);
    for (int i = 0; i < MAX_FRAME_DEPTH; i++) frame_free(&p.frames[i]);
    r.n_chunks = p.chunks.count;
    r.chunks = p.chunks.data; /* owned by the result: the AST points into them */
    return r;
}

void parse_result_free(ParseResult *r) {
    LoadedChunk **ch = r->chunks;
    for (size_t i = 0; i < r->n_chunks; i++) {
        tokenlist_free(&ch[i]->toks);
        free(ch[i]->src);
        free(ch[i]);
    }
    free(r->chunks);
    r->chunks = NULL;
    r->n_chunks = 0;
    free(r->funcs.items);
    r->funcs.items = NULL;
    r->funcs.count = 0;
    free(r->globals.items);
    r->globals.items = NULL;
    r->globals.count = 0;
}
