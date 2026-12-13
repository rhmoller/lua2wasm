/* Table layouts, phase 0: the whole-program analysis of docs/design/26.
 *
 * Which constructor built each table a value may hold, and what each field
 * of those tables may hold. Nothing here changes the module: --dump-layouts
 * prints the result (goldens in tests/layout/), and phase 1 will lower the
 * eligible sites to WasmGC structs.
 *
 * Abstract values. An AV is a set of primitive kinds (nil, boolean, integer,
 * float, string), a set of allocation sites (tables), a set of functions
 * (user functions and builtins), and "unknown": the value may also come from
 * code the analysis can't see. An allocation site is a table constructor, a
 * named vararg table, or a frozen table.pack / table.create call.
 *
 * Nodes hold the AVs that persist across rounds: every local slot (upvalues
 * resolve to the slot they capture), global, builtin name, parameter,
 * function result position, call result position, and per site its constant
 * string fields, its other-key elements, the keys stored into it, its
 * metatable and what stores with an unknown key put into it. The analysis is
 * context-insensitive and flow-insensitive: each round walks every function
 * body, joins what each statement can store into the nodes it can reach, and
 * the rounds repeat until no node grows (every join is monotone over finite
 * sets, so it ends). Calls go wherever the callee value's function set
 * says, so the call graph grows with the values, as in Bun AOT's "Link".
 *
 * Escapes. A value that reaches code the analysis can't see (an unknown
 * callee, a store into an unknown or escaped table, a builtin with no model)
 * escapes: its sites' contents become unknown, and its functions can be
 * called with anything. A site is eligible for a layout only if it never
 * escapes and no store with a key that may be a non-constant string reaches
 * it (decision 2 of the note: all or nothing). A program that isn't globally
 * closed (_G, _ENV, a dynamic load, require) isn't analyzed: every table
 * escapes. */
#include "internal.h"

LayoutOpts codegen_layouts;

enum { MAX_ROUNDS = 1000 }; /* the fixpoint's bound; one that hits it is not trusted */
enum { R = 8 };             /* positions tracked one by one; position R is "R and beyond" */

enum {
    P_NIL = 1u,
    P_BOOL = 2u,
    P_INT = 4u,
    P_FLOAT = 8u,
    P_STR = 16u,
    P_UNK = 32u,
    P_NUM = P_INT | P_FLOAT,
};

typedef struct {
    unsigned prim;
    unsigned char inexact; /* may hold an integer with |v| > 2^53 (not exact in f64) */
    uint64_t *b;           /* [A.words]: sites, then user functions, then builtins */
} AV;

typedef struct {
    int key, node;
} FieldRef;

typedef struct {
    const Expr *expr;
    int line;
    FieldRef *fields;
    int n_fields, cap_fields;
    int ctor_keys;  /* the first ctor_keys of fields are set by the constructor */
    int *init_keys; /* keys stored right after it, before anything can read it (find_init_phases) */
    int n_init;
    int elems, dyn, keys, meta;
    int escaped, esc_line;
    const char *esc_why;
    int born_meta; /* built as setmetatable(<this constructor>, m): never seen without m */
    int dynstr, dyn_line;
    int has_nil_store; /* an explicit `t[k] = nil` store may reach this site's array part */
} Site;

typedef struct {
    const void *key;
    int val;
} PtrSlot;
typedef struct {
    PtrSlot *slots;
    int cap, n;
} PtrMap;

typedef struct Chunk Chunk;
struct Chunk {
    Chunk *next;
    size_t used, cap;
    uint64_t w[];
};

typedef struct {
    const char *s;
    size_t n;
} Key;

typedef struct {
    CG *c;
    const ParseResult *pr;
    int ns, nf, nb, words;
    AV *nodes;
    int n_nodes, cap_nodes;
    Site *sites;
    int *local_base; /* [nf + 1]: [0] the main chunk, [i + 1] function i */
    int glob_base, blt_base, err_node, sink;
    int *ret_base;          /* [nf]: R + 1 nodes each */
    int *va_node;           /* [nf] */
    int *fesc;              /* [nf]: the function escaped */
    unsigned char *fcalled; /* [nf]: the function is called by some call site */
    PtrMap calls;           /* call expression -> its result nodes (R + 1) */
    PtrMap ctors;           /* allocating expression -> site */
    Key *keys;
    int n_keys, cap_keys;
    int changed, line, cur_fn, collect, debug_meta;
    int *int_line, *float_line; /* by node: the first statement that stored one there */
    /* Type tests narrow (narrow_test): the narrowings in force while the
     * fixpoint walks a statement, each read's narrowing once recorded
     * (var_mask: expression -> mask + 1), and the nodes of locals that are
     * assigned after their declaration (never narrowed). */
    struct Narrow *narrows;
    int n_narrows, cap_narrows, walking;
    PtrMap var_mask;
    unsigned char *reassigned;
    Chunk *arena;
    /* compute_layouts: each site's layout (-1: none) and why not */
    int *site_layout;
    const char **site_why;
    LayoutDesc *layouts;
    int n_layouts;
    /* prove_reads: constant-key reads whose receiver is always one layout's
     * table (or nil): read -> index into reads */
    PtrMap read_map;
    struct ProvenRead *reads;
    int n_reads, cap_reads;
    /* prove_call: calls and method calls whose callee is always one user
     * function or one builtin: call -> index into calls_to */
    PtrMap call_map;
    struct CallTarget *calls_to;
    int n_calls_to, cap_calls_to;
    /* prove_metamethod: operators whose metamethod is always one function:
     * expression -> (function index << 1) | (1 when the table is the rhs) */
    PtrMap mm_map;
    /* prove_len: `#x` that can't call __len (x a string, or a table that
     * never has a metatable): expression -> 1 */
    PtrMap len_map;
    /* compute_array_promotes: per site, 1 if int elements may be stored as f64 */
    unsigned char *site_promote_f;
} A;

typedef struct CallTarget {
    int func;      /* the user function's index, or -1 */
    int builtin;   /* the builtin's index, or -1 */
    int maybe_nil; /* the callee may be nil: the call raises */
    int raw;       /* finding the callee runs no code (raw_lookup) */
} CallTarget;

typedef struct ProvenRead {
    int layout, slot;
    LayoutKind kind;
    int int_line, float_line; /* LK_NUM: where an integer and a float are first stored */
} ProvenRead;

/* ----- small infrastructure ----- */

static size_t ptr_hash(const void *p) {
    uintptr_t x = (uintptr_t)p;
    x ^= x >> 17;
    x *= 0xed5ad4bbu;
    x ^= x >> 11;
    return (size_t)x;
}

static void pm_put(PtrMap *m, const void *k, int v) {
    if ((m->n + 1) * 2 > m->cap) {
        PtrSlot *old = m->slots;
        int oc = m->cap;
        m->cap = oc ? oc * 2 : 256;
        m->slots = xcalloc((size_t)m->cap, sizeof(PtrSlot));
        m->n = 0;
        for (int i = 0; i < oc; i++)
            if (old[i].key) pm_put(m, old[i].key, old[i].val);
        free(old);
    }
    size_t mask = (size_t)m->cap - 1;
    for (size_t h = ptr_hash(k) & mask;; h = (h + 1) & mask)
        if (!m->slots[h].key) {
            m->slots[h] = (PtrSlot){k, v};
            m->n++;
            return;
        } else if (m->slots[h].key == k) {
            m->slots[h].val = v;
            return;
        }
}

static int pm_get(const PtrMap *m, const void *k) {
    if (!m->cap) return -1;
    size_t mask = (size_t)m->cap - 1;
    for (size_t h = ptr_hash(k) & mask; m->slots[h].key; h = (h + 1) & mask)
        if (m->slots[h].key == k) return m->slots[h].val;
    return -1;
}

static uint64_t *arena_words(A *a, int n) {
    Chunk *ch = a->arena;
    if (!ch || ch->used + (size_t)n > ch->cap) {
        size_t cap = (size_t)n > 4096 ? (size_t)n : 4096;
        Chunk *nc = xmalloc(sizeof(Chunk) + cap * sizeof(uint64_t));
        nc->next = ch;
        nc->used = 0;
        nc->cap = cap;
        a->arena = ch = nc;
    }
    uint64_t *w = ch->w + ch->used;
    ch->used += (size_t)n;
    memset(w, 0, sizeof(uint64_t) * (size_t)n);
    return w;
}

/* Temporaries live until the end of the current top-level statement. */
static void arena_reset(A *a) {
    if (!a->arena) return;
    Chunk *ch = a->arena->next;
    while (ch) {
        Chunk *n = ch->next;
        free(ch);
        ch = n;
    }
    a->arena->next = NULL;
    a->arena->used = 0;
}

static AV tmp(A *a, unsigned prim) {
    return (AV){.prim = prim, .inexact = (unsigned char)((prim & (P_INT | P_UNK)) != 0), .b = arena_words(a, a->words)};
}

static int new_node(A *a) {
    if (a->n_nodes == a->cap_nodes) {
        a->cap_nodes = a->cap_nodes ? a->cap_nodes * 2 : 1024;
        a->nodes = xrealloc(a->nodes, sizeof(AV) * (size_t)a->cap_nodes);
    }
    a->nodes[a->n_nodes] = (AV){.prim = 0, .inexact = 0, .b = xcalloc((size_t)a->words, sizeof(uint64_t))};
    if (a->n_nodes % 1024 == 0) {
        a->int_line = xrealloc(a->int_line, sizeof(int) * (size_t)(a->n_nodes + 1024));
        a->float_line = xrealloc(a->float_line, sizeof(int) * (size_t)(a->n_nodes + 1024));
    }
    a->int_line[a->n_nodes] = a->float_line[a->n_nodes] = 0;
    return a->n_nodes++;
}

static int bit(const AV *v, int i) { return (int)((v->b[i >> 6] >> (i & 63)) & 1u); }
static void set_bit(AV *v, int i) { v->b[i >> 6] |= (uint64_t)1 << (i & 63); }
/* A bad index would alias another function's bit and give a wrong answer
 * quietly, so it stops the compiler instead. */
static int fn_bit(const A *a, int f) {
    if (f < 0 || f >= a->nf) abort();
    return a->ns + f;
}
static int blt_bit(const A *a, int b) {
    if (b < 0 || b >= a->nb) abort();
    return a->ns + a->nf + b;
}

/* dst |= src; a join into a node (persistent) reports growth. */
static void join(A *a, AV *dst, AV src, int persistent) {
    int grew = (src.prim & ~dst->prim) != 0 || (src.inexact && !dst->inexact);
    dst->prim |= src.prim;
    dst->inexact |= src.inexact;
    for (int i = 0; i < a->words; i++) {
        uint64_t nw = dst->b[i] | src.b[i];
        grew |= nw != dst->b[i];
        dst->b[i] = nw;
    }
    if (grew && persistent) a->changed = 1;
}
static void note_lines(A *a, int n, unsigned prim) {
    if ((prim & P_INT) && !(a->nodes[n].prim & P_INT)) a->int_line[n] = a->line;
    if ((prim & P_FLOAT) && !(a->nodes[n].prim & P_FLOAT)) a->float_line[n] = a->line;
}
static void join_node(A *a, int n, AV src) {
    note_lines(a, n, src.prim);
    join(a, &a->nodes[n], src, 1);
}
static void join_prim(A *a, int n, unsigned prim) {
    note_lines(a, n, prim);
    int inx = (prim & (P_INT | P_UNK)) != 0;
    if ((prim & ~a->nodes[n].prim) || (inx && !a->nodes[n].inexact)) a->changed = 1;
    a->nodes[n].prim |= prim;
    if (inx) a->nodes[n].inexact = 1;
}
static AV node(A *a, int n) { return a->nodes[n]; }
static AV copy(A *a, AV v) {
    AV t = tmp(a, v.prim);
    t.inexact = v.inexact;
    memcpy(t.b, v.b, sizeof(uint64_t) * (size_t)a->words);
    return t;
}

static int key_id(A *a, const char *s, size_t n) {
    for (int i = 0; i < a->n_keys; i++)
        if (a->keys[i].n == n && memcmp(a->keys[i].s, s, n) == 0) return i;
    if (a->n_keys == a->cap_keys) {
        a->cap_keys = a->cap_keys ? a->cap_keys * 2 : 64;
        a->keys = xrealloc(a->keys, sizeof(Key) * (size_t)a->cap_keys);
    }
    a->keys[a->n_keys] = (Key){s, n};
    return a->n_keys++;
}
static int key_lit(A *a, const char *s) { return key_id(a, s, strlen(s)); }

static int site_field(A *a, int s, int key) {
    Site *st = &a->sites[s];
    for (int i = 0; i < st->n_fields; i++)
        if (st->fields[i].key == key) return st->fields[i].node;
    if (st->n_fields == st->cap_fields) {
        st->cap_fields = st->cap_fields ? st->cap_fields * 2 : 8;
        st->fields = xrealloc(st->fields, sizeof(FieldRef) * (size_t)st->cap_fields);
    }
    int n = new_node(a);
    st = &a->sites[s]; /* new_node never moves sites, but keep the reload obvious */
    st->fields[st->n_fields++] = (FieldRef){key, n};
    if (st->escaped) join_prim(a, n, P_UNK);
    return n;
}

/* ----- escapes ----- */

static void escape_at(A *a, AV v, const char *why, int line) {
    for (int s = 0; s < a->ns; s++)
        if (bit(&v, s) && !a->sites[s].escaped) {
            a->sites[s].escaped = 1;
            a->sites[s].esc_line = line;
            a->sites[s].esc_why = why;
            a->changed = 1;
        }
    for (int f = 0; f < a->nf; f++)
        if (bit(&v, fn_bit(a, f)) && !a->fesc[f]) {
            a->fesc[f] = 1;
            a->changed = 1;
        }
}
static void escape(A *a, AV v, const char *why) { escape_at(a, v, why, a->line); }

/* What escaped sites and functions hand to unknown code, and what unknown
 * code can put into them. */
static void settle_escapes(A *a) {
    for (int s = 0; s < a->ns; s++) {
        Site *st = &a->sites[s];
        if (!st->escaped) continue;
        int fixed[] = {st->elems, st->dyn, st->keys, st->meta};
        int line = st->esc_line;
        for (int i = 0; i < 4; i++) {
            escape_at(a, node(a, fixed[i]), "held by an escaped table", line);
            join_prim(a, fixed[i], P_UNK);
        }
        for (int i = 0; i < a->sites[s].n_fields; i++) {
            int n = a->sites[s].fields[i].node;
            escape_at(a, node(a, n), "held by an escaped table", line);
            join_prim(a, n, P_UNK);
        }
    }
    for (int f = 0; f < a->nf; f++) {
        if (!a->fesc[f]) continue;
        const LuaFunc *F = a->pr->funcs.items[f];
        for (int p = 0; p < F->n_params; p++) join_prim(a, a->local_base[f + 1] + p, P_UNK);
        join_prim(a, a->va_node[f], P_UNK);
        for (int p = 0; p <= R; p++) escape_at(a, node(a, a->ret_base[f] + p), "returned to unknown code", a->pr->funcs.items[f]->line);
    }
}

/* ----- multiple values ----- */

typedef enum { M_ONE,
               M_ALL,
               M_NODES,
               M_VARARG,
               M_NONE } MKind;
typedef struct {
    MKind kind;
    AV one;   /* M_ONE */
    int base; /* M_NODES: R + 1 result nodes; M_VARARG: the vararg node */
} Multi;

static AV multi_at(A *a, const Multi *m, int p) {
    switch (m->kind) {
    case M_ONE: return p == 0 ? m->one : tmp(a, P_NIL);
    case M_ALL: return m->one; /* every position: a named vararg table's values */
    case M_NODES: return node(a, m->base + (p < R ? p : R));
    case M_VARARG: {
        AV v = copy(a, node(a, m->base));
        v.prim |= P_NIL;
        return v;
    }
    default: return tmp(a, P_NIL);
    }
}

/* Every position from p on, joined. */
static AV multi_from(A *a, const Multi *m, int p) {
    AV v = tmp(a, 0);
    for (int i = p; i <= R; i++) join(a, &v, multi_at(a, m, i), 0);
    v.prim |= P_NIL;
    return v;
}

typedef struct {
    AV *fixed;
    int n_fixed;
    Multi tail;      /* positions after the fixed ones (M_NONE: none) */
    int a0_quotient; /* the first argument is an integer over a constant (int_range_quotient) */
} Args;

static AV args_at(A *a, const Args *g, int p) {
    if (p < g->n_fixed) return g->fixed[p];
    return multi_at(a, &g->tail, p - g->n_fixed);
}
static AV args_from(A *a, const Args *g, int p) {
    AV v = tmp(a, P_NIL);
    for (int i = p; i < g->n_fixed; i++) join(a, &v, g->fixed[i], 0);
    join(a, &v, multi_from(a, &g->tail, p > g->n_fixed ? p - g->n_fixed : 0), 0);
    return v;
}
static void escape_args(A *a, const Args *g) {
    for (int i = 0; i < g->n_fixed; i++) escape(a, g->fixed[i], "passed to unknown code");
    escape(a, multi_from(a, &g->tail, 0), "passed to unknown code");
}

/* A result vector: persistent nodes for a call expression, or temporaries. */
typedef struct {
    AV *v; /* [R + 1] temporaries, or NULL */
    int base;
} Res;
static void res_join(A *a, Res r, int p, AV v) {
    if (p > R) p = R;
    if (r.v) join(a, &r.v[p], v, 0);
    else join_node(a, r.base + p, v);
}
static void res_prim(A *a, Res r, int p, unsigned prim) { res_join(a, r, p, tmp(a, prim)); }
static void res_all(A *a, Res r, unsigned prim) {
    for (int p = 0; p <= R; p++) res_prim(a, r, p, prim);
}
/* A builtin that returns n values: positions n and beyond are nil. */
static void res_n(A *a, Res r, int n) {
    for (int p = n; p <= R; p++) res_prim(a, r, p, P_NIL);
}
static Res res_tmp(A *a) {
    Res r = {.v = (AV *)arena_words(a, (int)((sizeof(AV) * (R + 1) + 7) / 8))};
    for (int p = 0; p <= R; p++) r.v[p] = tmp(a, 0);
    return r;
}
static AV res_at(A *a, Res r, int p) { return r.v ? r.v[p] : node(a, r.base + p); }

/* ----- forward declarations ----- */

static AV eval(A *a, const Expr *e);
static Multi eval_multi(A *a, const Expr *e);
static void call_value(A *a, AV callee, const Args *g, Res r);
static AV read(A *a, AV t, AV k, int kc, int raw, int depth);
static void store(A *a, AV t, AV k, int kc, AV v, int raw, int depth);
static void walk_block(A *a, const Block *b);

static AV site_value(A *a, int s) {
    AV v = tmp(a, 0);
    set_bit(&v, s);
    return v;
}

static int has_tables(const A *a, AV v) {
    if (v.prim & P_UNK) return 1;
    for (int s = 0; s < a->ns; s++)
        if (bit(&v, s)) return 1;
    return 0;
}

/* t's tables may have a metatable (or t is unknown). */
static int may_have_meta(A *a, AV t) {
    if (t.prim & P_UNK) return 1;
    for (int s = 0; s < a->ns; s++)
        if (bit(&t, s) && has_tables(a, node(a, a->sites[s].meta))) return 1;
    return 0;
}

/* The functions in v (user and builtin), nothing else. */
static AV only_funcs(A *a, AV v) {
    AV o = tmp(a, 0);
    for (int i = a->ns; i < a->ns + a->nf + a->nb; i++)
        if (bit(&v, i)) set_bit(&o, i);
    return o;
}
static AV only_sites(A *a, AV v) {
    AV o = tmp(a, v.prim & P_UNK);
    for (int s = 0; s < a->ns; s++)
        if (bit(&v, s)) set_bit(&o, s);
    return o;
}

/* The `event` field of the metatables of t's sites (raw), joined; unknown
 * for a table the analysis can't see. */
static AV meta_handler(A *a, AV t, int event, int depth) {
    AV h = tmp(a, t.prim & P_UNK);
    for (int s = 0; s < a->ns; s++) {
        if (!bit(&t, s)) continue;
        AV m = node(a, a->sites[s].meta);
        if (has_tables(a, m)) join(a, &h, read(a, m, tmp(a, P_STR), event, 1, depth + 1), 0);
    }
    return h;
}

/* Call each handler of `event` in the metatables of t's sites (unknown code
 * for an unknown t) with g; the first result joins *out. */
static void call_meta(A *a, AV t, int event, const Args *g, AV *out, int depth) {
    if (depth > 6) {
        escape_args(a, g);
        if (out) out->prim |= P_UNK;
        return;
    }
    AV h = meta_handler(a, t, event, depth);
    if (h.prim & P_UNK) {
        escape_args(a, g);
        if (out) out->prim |= P_UNK;
    }
    Res r = res_tmp(a);
    call_value(a, (AV){.prim = 0, .b = h.b}, g, r);
    if (out) join(a, out, res_at(a, r, 0), 0);
}

static Args args2(A *a, AV x, AV y) {
    Args g = {.fixed = (AV *)arena_words(a, (int)((sizeof(AV) * 2 + 7) / 8)), .n_fixed = 2, .tail = {.kind = M_NONE}};
    g.fixed[0] = x;
    g.fixed[1] = y;
    return g;
}

/* ----- table reads and stores ----- */

static int key_is_num(AV k) { return (k.prim & ~(P_NUM | P_NIL)) == 0 && !(k.prim & P_UNK); }
static int key_may_str(AV k) { return (k.prim & (P_STR | P_UNK)) != 0; }

/* May site s's metatable have a __newindex field? (Then a store of an
 * absent key goes to the handler, initialization stores too.) */
static int may_newindex(A *a, int s) {
    AV m = node(a, a->sites[s].meta);
    if (m.prim & P_UNK) return 1;
    int kc = key_lit(a, "__newindex");
    for (int j = 0; j < a->ns; j++) {
        if (!bit(&m, j)) continue;
        if (a->sites[j].escaped) return 1;
        AV h = copy(a, node(a, a->sites[j].dyn));
        for (int i = 0; i < a->sites[j].n_fields; i++) /* no field: never stored */
            if (a->sites[j].fields[i].key == kc) join(a, &h, node(a, a->sites[j].fields[i].node), 0);
        if ((h.prim & ~P_NIL) || has_tables(a, h)) return 1;
        for (int i = a->ns; i < a->ns + a->nf + a->nb; i++)
            if (bit(&h, i)) return 1;
    }
    return 0;
}

/* Is constant string key kc always present (never nil) in site s? */
static int present(A *a, int s, int kc) {
    Site *st = &a->sites[s];
    int found = 0;
    for (int i = 0; i < st->ctor_keys; i++) found |= st->fields[i].key == kc;
    if (!found && st->n_init) {
        /* an initialization store makes the key present only when it is a
         * raw store: no __newindex to take it */
        for (int i = 0; i < st->n_init; i++) found |= st->init_keys[i] == kc;
        if (found && may_newindex(a, s)) return 0;
    }
    if (!found) return 0;
    if (node(a, st->dyn).prim & (P_NIL | P_UNK)) return 0;
    AV v = node(a, site_field(a, s, kc));
    return !(v.prim & (P_NIL | P_UNK));
}

static AV read_string(A *a, int kc) {
    /* `s.k` / `s:k()`: the string metatable's __index is the string library. */
    int g = -1;
    for (size_t i = 0; i < a->pr->globals.count; i++)
        if (a->pr->globals.items[i].name_len == 6 && memcmp(a->pr->globals.items[i].name, "string", 6) == 0) g = (int)i;
    if (kc < 0 || g < 0 || !a->c->frozen_lib || !a->c->frozen_lib[g]) return tmp(a, P_UNK);
    for (int b = 0; b < a->nb; b++)
        if (builtin_class(b) == BLT_LIB_STRING && strlen(builtin_lib_key(b)) == a->keys[kc].n &&
            memcmp(builtin_lib_key(b), a->keys[kc].s, a->keys[kc].n) == 0) {
            AV v = tmp(a, 0);
            set_bit(&v, blt_bit(a, b));
            return v;
        }
    return tmp(a, P_NIL);
}

static AV read(A *a, AV t, AV k, int kc, int raw, int depth) {
    AV out = tmp(a, t.prim & P_UNK);
    if (t.prim & P_STR) join(a, &out, read_string(a, kc), 0);
    if (depth > 6) {
        /* a chain longer than followed: its handlers get t and k from code
         * the analysis doesn't see */
        escape(a, t, "read through a long __index chain");
        escape(a, k, "used as a key through a long __index chain");
        out.prim |= P_UNK;
        return out;
    }
    for (int s = 0; s < a->ns; s++) {
        if (!bit(&t, s)) continue;
        Site *st = &a->sites[s];
        int absent = 1;
        if (kc >= 0) {
            join(a, &out, node(a, site_field(a, s, kc)), 0);
            join(a, &out, node(a, a->sites[s].dyn), 0);
            absent = !present(a, s, kc);
        } else if (key_is_num(k)) {
            join(a, &out, node(a, st->elems), 0);
            join(a, &out, node(a, st->dyn), 0);
        } else {
            for (int i = 0; i < a->sites[s].n_fields; i++) join(a, &out, node(a, a->sites[s].fields[i].node), 0);
            join(a, &out, node(a, a->sites[s].elems), 0);
            join(a, &out, node(a, a->sites[s].dyn), 0);
        }
        if (!absent) continue;
        /* An absent key reads nil, unless a metatable's __index supplies it:
         * a table to read instead, or a function to call. */
        AV m = node(a, a->sites[s].meta);
        if (raw || (m.prim & P_NIL) || !has_tables(a, m)) out.prim |= P_NIL;
        if (raw || !has_tables(a, m)) continue;
        AV h = read(a, m, tmp(a, P_STR), key_lit(a, "__index"), 1, depth + 1);
        if (h.prim & (P_NIL | P_UNK)) out.prim |= h.prim & (P_NIL | P_UNK);
        join(a, &out, read(a, only_sites(a, (AV){.prim = 0, .b = h.b}), k, kc, 0, depth + 1), 0);
        Args g = args2(a, site_value(a, s), k);
        Res r = res_tmp(a);
        call_value(a, only_funcs(a, h), &g, r);
        join(a, &out, res_at(a, r, 0), 0);
    }
    return out;
}

static void store(A *a, AV t, AV k, int kc, AV v, int raw, int depth) {
    if (t.prim & P_UNK) {
        escape(a, v, "stored in a table the analysis can't see");
        escape(a, k, "used as a key of a table the analysis can't see");
    }
    if (depth > 6) {
        escape(a, t, "stored into through a long __newindex chain");
        escape(a, k, "used as a key through a long __newindex chain");
        escape(a, v, "stored through a long __newindex chain");
        return;
    }
    for (int s = 0; s < a->ns; s++) {
        if (!bit(&t, s)) continue;
        if (a->sites[s].escaped) {
            escape(a, v, "stored in an escaped table");
            escape(a, k, "used as a key of an escaped table");
            continue;
        }
        int absent = 1;
        if (kc >= 0) {
            absent = !present(a, s, kc);
            join_node(a, site_field(a, s, kc), v);
            join_prim(a, a->sites[s].keys, P_STR);
        } else {
            if (key_may_str(k) && !a->sites[s].dynstr) {
                a->sites[s].dynstr = 1;
                a->sites[s].dyn_line = a->line;
                a->changed = 1;
            }
            join_node(a, key_is_num(k) ? a->sites[s].elems : a->sites[s].dyn, v);
            join_node(a, a->sites[s].keys, k);
        }
        if (!absent || raw) continue;
        AV m = node(a, a->sites[s].meta);
        if (!has_tables(a, m)) continue;
        AV h = read(a, m, tmp(a, P_STR), key_lit(a, "__newindex"), 1, depth + 1);
        store(a, only_sites(a, h), k, kc, v, 0, depth + 1);
        Args g = {.fixed = (AV *)arena_words(a, (int)((sizeof(AV) * 3 + 7) / 8)), .n_fixed = 3, .tail = {.kind = M_NONE}};
        g.fixed[0] = site_value(a, s);
        g.fixed[1] = k;
        g.fixed[2] = v;
        call_value(a, only_funcs(a, h), &g, res_tmp(a));
    }
}

/* Store v into every non-string-key slot of the tables in t (table.insert,
 * table.move, sort's permutation). */
static void store_elem(A *a, AV t, AV v) { store(a, t, tmp(a, P_INT), -1, v, 0, 0); }
static AV read_elem(A *a, AV t) { return read(a, t, tmp(a, P_INT), -1, 0, 0); }

/* ----- builtins ----- */

static int name_is(int b, const char *n) { return strcmp(builtin_name(b), n) == 0; }

/* A top-level builtin by name, including the internal iterators that
 * lookup_builtin hides. */
static int builtin_named(const char *n) {
    for (int b = 0; b < builtin_count(); b++)
        if (builtin_class(b) == BLT_TOPLEVEL && name_is(b, n)) return b;
    return -1;
}

static void put_builtin(A *a, AV *v, const char *n) {
    int b = builtin_named(n);
    if (b >= 0) set_bit(v, blt_bit(a, b));
    else v->prim |= P_UNK;
}

/* __tostring runs on the tables among arguments `from` and on (print,
 * tostring, string.format): every fixed argument, and the whole tail. */
static void tostring_args(A *a, const Args *g, int from) {
    for (int i = 0; i <= g->n_fixed; i++) {
        AV x = i < g->n_fixed ? (i >= from ? g->fixed[i] : tmp(a, 0))
                              : multi_from(a, &g->tail, from > g->n_fixed ? from - g->n_fixed : 0);
        if (has_tables(a, x) || (x.prim & P_UNK)) {
            Args h = args2(a, x, tmp(a, P_NIL));
            h.n_fixed = 1;
            call_meta(a, x, key_lit(a, "__tostring"), &h, NULL, 0);
        }
    }
}

/* The table library's implicit `#t` (insert, remove, concat, unpack, sort)
 * honours __len. */
static void table_len(A *a, AV t) {
    if (!has_tables(a, t)) return;
    Args h = args2(a, t, t);
    call_meta(a, t, key_lit(a, "__len"), &h, NULL, 0);
}

/* A builtin called with g: what it does to the values, and its results. */
static void call_builtin(A *a, int b, const Args *g, Res r) {
    BuiltinClass cls = builtin_class(b);
    AV a0 = args_at(a, g, 0), a1 = args_at(a, g, 1), a2 = args_at(a, g, 2);
    if (cls == BLT_TOPLEVEL) {
        if (name_is(b, "print") || name_is(b, "warn") || name_is(b, "tostring")) {
            tostring_args(a, g, 0);
            if (name_is(b, "tostring")) res_prim(a, r, 0, P_STR);
            res_n(a, r, name_is(b, "tostring") ? 1 : 0);
        } else if (name_is(b, "error")) {
            join_node(a, a->err_node, a0);
        } else if (name_is(b, "pcall") || name_is(b, "xpcall")) {
            int skip = name_is(b, "xpcall") ? 2 : 1;
            Args h = *g;
            if (h.n_fixed >= skip) {
                h.fixed += skip;
                h.n_fixed -= skip;
            } else {
                /* the function or handler came from a multi-value tail: give up on precision */
                h = (Args){.n_fixed = 0, .tail = {.kind = M_ONE, .one = tmp(a, P_UNK)}};
            }
            Res fr = res_tmp(a);
            call_value(a, a0, &h, fr);
            AV err = copy(a, node(a, a->err_node));
            err.prim |= P_STR | P_NIL;
            if (skip == 2) {
                Args hh = args2(a, err, tmp(a, P_NIL));
                hh.n_fixed = 1;
                Res hr = res_tmp(a);
                call_value(a, a1, &hh, hr);
                for (int p = 0; p <= R; p++) join(a, &err, res_at(a, hr, p), 0);
            }
            res_prim(a, r, 0, P_BOOL);
            for (int p = 1; p <= R; p++) {
                res_join(a, r, p, res_at(a, fr, p - 1));
                res_join(a, r, p, err);
            }
            res_join(a, r, R, res_at(a, fr, R)); /* the callee's "R and beyond" */
        } else if (name_is(b, "type")) {
            res_prim(a, r, 0, P_STR);
            res_n(a, r, 1);
        } else if (name_is(b, "tonumber")) {
            res_prim(a, r, 0, P_NUM | P_NIL);
            res_n(a, r, 1);
        } else if (name_is(b, "ipairs") || name_is(b, "pairs")) {
            int ip = name_is(b, "ipairs");
            if (!ip && has_tables(a, a0)) {
                /* __pairs: its results are the iterator triple */
                AV h = meta_handler(a, a0, key_lit(a, "__pairs"), 0);
                Args g1 = args2(a, a0, tmp(a, P_NIL));
                g1.n_fixed = 1;
                if (h.prim & P_UNK) {
                    escape(a, a0, "iterated by an unknown __pairs");
                    res_all(a, r, P_UNK);
                }
                call_value(a, (AV){.prim = 0, .b = h.b}, &g1, r);
            }
            AV it = tmp(a, 0);
            put_builtin(a, &it, ip ? "_ipairs_iter" : "next");
            res_join(a, r, 0, it);
            res_join(a, r, 1, a0);
            res_prim(a, r, 2, ip ? P_INT : P_NIL);
            res_n(a, r, 3);
        } else if (name_is(b, "next")) {
            AV k = tmp(a, a0.prim & P_UNK);
            AV v = tmp(a, a0.prim & P_UNK);
            for (int s = 0; s < a->ns; s++) {
                if (!bit(&a0, s)) continue;
                join(a, &k, node(a, a->sites[s].keys), 0);
                for (int i = 0; i < a->sites[s].n_fields; i++) join(a, &v, node(a, a->sites[s].fields[i].node), 0);
                join(a, &v, node(a, a->sites[s].elems), 0);
                join(a, &v, node(a, a->sites[s].dyn), 0);
            }
            k.prim |= P_NIL;
            res_join(a, r, 0, k);
            res_join(a, r, 1, v);
            res_n(a, r, 2);
        } else if (name_is(b, "_ipairs_iter")) {
            AV v = read_elem(a, a0);
            res_prim(a, r, 0, P_INT | P_NIL);
            res_join(a, r, 1, v);
            res_n(a, r, 2);
        } else if (name_is(b, "setmetatable")) {
            for (int s = 0; s < a->ns; s++)
                if (bit(&a0, s)) {
                    if (a->sites[s].escaped) escape(a, a1, "made the metatable of an escaped table");
                    join_node(a, a->sites[s].meta, a1);
                }
            if (a0.prim & P_UNK) escape(a, a1, "made the metatable of a table the analysis can't see");
            res_join(a, r, 0, a0);
            res_n(a, r, 1);
        } else if (name_is(b, "getmetatable")) {
            AV m = tmp(a, (a0.prim & (P_UNK | P_STR)) ? P_UNK : 0);
            for (int s = 0; s < a->ns; s++)
                if (bit(&a0, s)) join(a, &m, node(a, a->sites[s].meta), 0);
            AV mm = read(a, m, tmp(a, P_STR), key_lit(a, "__metatable"), 1, 0);
            join(a, &m, mm, 0);
            m.prim |= P_NIL;
            res_join(a, r, 0, m);
            res_n(a, r, 1);
        } else if (name_is(b, "assert") || name_is(b, "select")) {
            if (name_is(b, "assert")) {
                for (int p = 0; p < R; p++) res_join(a, r, p, args_at(a, g, p));
                res_join(a, r, R, args_from(a, g, R));
                join_node(a, a->err_node, args_at(a, g, 1)); /* assert(false, v) raises v */
            } else {
                AV all = args_from(a, g, 1);
                all.prim |= P_INT;
                res_all(a, r, 0);
                for (int p = 0; p <= R; p++) res_join(a, r, p, all);
            }
        } else if (name_is(b, "rawequal")) {
            res_prim(a, r, 0, P_BOOL);
            res_n(a, r, 1);
        } else if (name_is(b, "rawlen")) {
            res_prim(a, r, 0, P_INT);
            res_n(a, r, 1);
        } else if (name_is(b, "rawget")) {
            res_join(a, r, 0, read(a, a0, a1, -1, 1, 0));
            res_n(a, r, 1);
        } else if (name_is(b, "rawset")) {
            store(a, a0, a1, -1, a2, 1, 0);
            res_join(a, r, 0, a0);
            res_n(a, r, 1);
        } else if (name_is(b, "collectgarbage")) {
            res_prim(a, r, 0, P_NUM | P_BOOL | P_STR);
            res_n(a, r, 1);
        } else if (name_is(b, "_utf8_codes_iter")) {
            res_prim(a, r, 0, P_INT | P_NIL);
            res_prim(a, r, 1, P_INT);
            res_n(a, r, 2);
        } else {
            escape_args(a, g);
            res_all(a, r, P_UNK);
        }
        return;
    }
    if (cls == BLT_LIB_MATH) {
        if (name_is(b, "type")) res_prim(a, r, 0, P_STR | P_NIL);
        else if (name_is(b, "ult")) res_prim(a, r, 0, P_BOOL);
        else if (name_is(b, "tointeger")) res_prim(a, r, 0, P_INT | P_NIL);
        else if (name_is(b, "abs") && a0.prim && !(a0.prim & ~P_NUM))
            res_prim(a, r, 0, a0.prim); /* the same kind (abs(mininteger) wraps) */
        else if ((name_is(b, "max") || name_is(b, "min")) && (g->n_fixed >= 1 || g->tail.kind != M_NONE)) {
            /* one of the arguments as passed; compares tables via __lt */
            AV all = args_from(a, g, 0);
            if (has_tables(a, all)) {
                Args hm = args2(a, all, all);
                call_meta(a, all, key_lit(a, "__lt"), &hm, NULL, 0);
            }
            res_join(a, r, 0, all);
        } else if (name_is(b, "floor") || name_is(b, "ceil"))
            res_prim(a, r, 0, a0.prim == P_INT || g->a0_quotient ? P_INT : P_NUM);
        else if (name_is(b, "sqrt") || name_is(b, "sin") || name_is(b, "cos") || name_is(b, "tan") ||
                 name_is(b, "asin") || name_is(b, "acos") || name_is(b, "atan") || name_is(b, "exp") ||
                 name_is(b, "log") || name_is(b, "deg") || name_is(b, "rad") || name_is(b, "fmod"))
            res_prim(a, r, 0, name_is(b, "fmod") ? P_NUM : P_FLOAT);
        else if (name_is(b, "modf")) {
            /* an integer is its own integral part */
            res_prim(a, r, 0, P_FLOAT | ((a0.prim & (P_INT | P_UNK)) ? P_INT : 0));
            res_prim(a, r, 1, P_FLOAT);
        } else res_prim(a, r, 0, P_NUM);
        res_n(a, r, name_is(b, "modf") ? 2 : 1);
        return;
    }
    if (cls == BLT_LIB_STRING) {
        if (name_is(b, "gsub")) {
            /* a table replacement is read by the captures; a function is called with them */
            if (has_tables(a, a2)) read(a, only_sites(a, a2), tmp(a, P_STR | P_INT), -1, 0, 0);
            Args h = {.n_fixed = 0, .tail = {.kind = M_ALL, .one = tmp(a, P_STR | P_INT | P_NIL)}};
            call_value(a, only_funcs(a, a2), &h, res_tmp(a));
            res_prim(a, r, 0, P_STR);
            res_prim(a, r, 1, P_INT);
            res_n(a, r, 2);
            return;
        }
        if (name_is(b, "format")) tostring_args(a, g, 1);
        if (name_is(b, "gmatch")) {
            res_prim(a, r, 0, P_UNK);
        } else if (name_is(b, "upper") || name_is(b, "lower") || name_is(b, "reverse") || name_is(b, "sub") ||
                   name_is(b, "rep") || name_is(b, "char") || name_is(b, "format") || name_is(b, "pack") ||
                   name_is(b, "dump")) {
            res_prim(a, r, 0, P_STR);
            res_n(a, r, 1);
        } else if (name_is(b, "len") || name_is(b, "packsize")) {
            res_prim(a, r, 0, P_INT);
            res_n(a, r, 1);
        } else if (name_is(b, "byte")) {
            for (int p = 0; p <= R; p++) res_prim(a, r, p, P_INT | P_NIL);
        } else {
            for (int p = 0; p <= R; p++) res_prim(a, r, p, P_STR | P_INT | P_FLOAT | P_NIL);
        }
        return;
    }
    if (cls == BLT_LIB_TABLE) {
        if (name_is(b, "insert")) {
            /* the value is the last argument: insert(t, v) or insert(t, pos, v) */
            int n = g->n_fixed;
            AV v = n >= 3 ? a2 : a1;
            if (n == 2 && g->tail.kind != M_NONE) {
                v = copy(a, a1);
                join(a, &v, args_at(a, g, 2), 0);
            }
            if (n < 2 && g->tail.kind != M_NONE) v = args_from(a, g, 1);
            table_len(a, a0);
            store_elem(a, a0, v);
            res_n(a, r, 0);
        } else if (name_is(b, "remove")) {
            table_len(a, a0);
            AV v = read_elem(a, a0);
            v.prim |= P_NIL;
            res_join(a, r, 0, v);
            res_n(a, r, 1);
        } else if (name_is(b, "concat")) {
            table_len(a, a0);
            read_elem(a, a0);
            res_prim(a, r, 0, P_STR);
            res_n(a, r, 1);
        } else if (name_is(b, "unpack")) {
            table_len(a, a0);
            AV v = read_elem(a, a0);
            v.prim |= P_NIL;
            for (int p = 0; p <= R; p++) res_join(a, r, p, v);
        } else if (name_is(b, "pack") || name_is(b, "create")) {
            /* At a frozen direct call the call expression is the allocation
             * site (eval_call); called through a value, a fresh table no one
             * else holds. */
            if (!a->collect) res_prim(a, r, 0, P_UNK);
            res_n(a, r, 1);
        } else if (name_is(b, "move")) {
            AV dst = g->n_fixed >= 5 ? args_at(a, g, 4) : a0;
            if (g->n_fixed < 5 && g->tail.kind != M_NONE) join(a, &dst, args_at(a, g, 4), 0);
            store_elem(a, dst, read_elem(a, a0));
            res_join(a, r, 0, dst);
            res_n(a, r, 1);
        } else if (name_is(b, "sort")) {
            table_len(a, a0);
            AV v = read_elem(a, a0);
            store_elem(a, a0, v);
            Args h = args2(a, v, v);
            call_value(a, a1, &h, res_tmp(a));
            if (has_tables(a, v)) {
                Args hm = args2(a, v, v);
                call_meta(a, v, key_lit(a, "__lt"), &hm, NULL, 0);
            }
            res_n(a, r, 0);
        } else {
            escape_args(a, g);
            res_all(a, r, P_UNK);
        }
        return;
    }
    if (cls == BLT_LIB_UTF8) {
        if (name_is(b, "codes")) {
            AV it = tmp(a, 0);
            put_builtin(a, &it, "_utf8_codes_iter");
            res_join(a, r, 0, it);
            res_prim(a, r, 1, P_STR);
            res_prim(a, r, 2, P_INT);
            res_n(a, r, 3);
        } else {
            for (int p = 0; p <= R; p++) res_prim(a, r, p, P_STR | P_INT | P_NIL);
        }
        return;
    }
    if (cls == BLT_LIB_OS || cls == BLT_LIB_IO) {
        /* Strings, numbers, file handles; tables only from os.date("*t"),
         * which nothing else holds. Arguments are strings and numbers, so
         * nothing escapes. */
        if (name_is(b, "clock") || name_is(b, "difftime")) res_prim(a, r, 0, P_FLOAT);
        else if (name_is(b, "time")) {
            /* os.time(t) reads t's date fields, through __index */
            if (has_tables(a, a0) || (a0.prim & P_UNK)) read(a, a0, tmp(a, P_STR), -1, 0, 0);
            res_prim(a, r, 0, P_INT | P_NIL);
        } else if (name_is(b, "getenv")) res_prim(a, r, 0, P_STR | P_NIL);
        else if (cls == BLT_LIB_IO && name_is(b, "read")) {
            for (int p = 0; p <= R; p++) res_prim(a, r, p, P_STR | P_NUM | P_NIL);
        } else res_all(a, r, P_UNK);
        res_n(a, r, 1);
        return;
    }
    if (cls == BLT_LIB_DEBUG && name_is(b, "traceback")) {
        res_prim(a, r, 0, P_STR);
        res_n(a, r, 1);
        return;
    }
    escape_args(a, g);
    res_all(a, r, P_UNK);
}

/* ----- calls ----- */

static void call_user(A *a, int f, const Args *g, Res r) {
    a->fcalled[f] = 1;
    const LuaFunc *F = a->pr->funcs.items[f];
    int base = a->local_base[f + 1];
    for (int p = 0; p < F->n_params; p++) join_node(a, base + p, args_at(a, g, p));
    if (F->is_vararg) join_node(a, a->va_node[f], args_from(a, g, F->n_params));
    for (int p = 0; p <= R; p++) res_join(a, r, p, node(a, a->ret_base[f] + p));
}

static void call_value(A *a, AV callee, const Args *g, Res r) {
    if (callee.prim & P_UNK) {
        escape_args(a, g);
        res_all(a, r, P_UNK);
    }
    for (int f = 0; f < a->nf; f++)
        if (bit(&callee, fn_bit(a, f))) call_user(a, f, g, r);
    for (int b = 0; b < a->nb; b++)
        if (bit(&callee, blt_bit(a, b))) call_builtin(a, b, g, r);
    /* A table with __call: the handler gets the table first. */
    int tables = 0;
    for (int s = 0; s < a->ns && !tables; s++) tables = bit(&callee, s);
    if (tables) {
        AV only = tmp(a, 0);
        for (int s = 0; s < a->ns; s++)
            if (bit(&callee, s)) set_bit(&only, s);
        AV *fx = (AV *)arena_words(a, (int)((sizeof(AV) * (size_t)(g->n_fixed + 1) + 7) / 8));
        fx[0] = only;
        for (int i = 0; i < g->n_fixed; i++) fx[i + 1] = g->fixed[i];
        Args h = {.fixed = fx, .n_fixed = g->n_fixed + 1, .tail = g->tail};
        AV hd = meta_handler(a, only, key_lit(a, "__call"), 0);
        if (hd.prim & P_UNK) {
            escape_args(a, &h);
            res_all(a, r, P_UNK);
        }
        call_value(a, (AV){.prim = 0, .b = hd.b}, &h, r);
    }
}

/* Arguments of a call or a method call (with the receiver first). */
static Args eval_args(A *a, AV *recv, Expr *const *xs, size_t n) {
    Args g = {.fixed = (AV *)arena_words(a, (int)((sizeof(AV) * (n + 1) + 7) / 8)), .tail = {.kind = M_NONE}};
    if (recv) g.fixed[g.n_fixed++] = *recv;
    for (size_t i = 0; i < n; i++) {
        if (i + 1 == n) {
            Multi m = eval_multi(a, xs[i]);
            if (m.kind == M_ONE) g.fixed[g.n_fixed++] = m.one;
            else g.tail = m;
        } else {
            g.fixed[g.n_fixed++] = eval(a, xs[i]);
        }
    }
    return g;
}

static int call_nodes(A *a, const Expr *e) {
    int base = pm_get(&a->calls, e);
    if (base < 0) {
        base = new_node(a);
        for (int p = 1; p <= R; p++) new_node(a);
        pm_put(&a->calls, e, base);
    }
    return base;
}

/* The builtin a callee expression names, when it is frozen. */
static int callee_builtin(A *a, const Expr *callee) { return frozen_builtin_of(a->c, callee); }

static void eval_call(A *a, const Expr *e, int base) {
    Res r = {.base = base};
    if (e->kind == EXPR_METHOD_CALL) {
        AV recv = eval(a, e->as.method_call.recv);
        int kc = key_id(a, e->as.method_call.method, e->as.method_call.method_len);
        AV fn = read(a, recv, tmp(a, P_STR), kc, 0, 0);
        Args g = eval_args(a, &recv, e->as.method_call.args, e->as.method_call.nargs);
        call_value(a, fn, &g, r);
        return;
    }
    AV fn = eval(a, e->as.call.callee);
    Args g = eval_args(a, NULL, e->as.call.args, e->as.call.nargs);
    if (e->as.call.nargs >= 1) {
        const Expr *x = int_range_quotient(e->as.call.args[0]);
        AV xv = x ? eval(a, x) : tmp(a, 0);
        g.a0_quotient = x && xv.prim == P_INT && !has_tables(a, xv); /* a table might have __div */
    }
    int s = pm_get(&a->ctors, e); /* table.pack / table.create */
    a->collect = s >= 0;
    call_value(a, fn, &g, r);
    a->collect = 0;
    if (s >= 0) {
        int b = callee_builtin(a, e->as.call.callee);
        if (b >= 0 && name_is(b, "pack")) {
            join_node(a, a->sites[s].elems, args_from(a, &g, 0));
            join_prim(a, a->sites[s].keys, P_INT | P_STR); /* the elements, and "n" */
            int n = site_field(a, s, key_lit(a, "n"));
            join_prim(a, n, P_INT);
        }
        join_node(a, base, site_value(a, s));
    }
}

/* ----- expressions ----- */

static int upval_node(A *a, int fn, int u) {
    for (int guard = 0; guard < 256; guard++) {
        if (fn < 0) return a->sink;
        const LuaFunc *F = a->pr->funcs.items[fn];
        if (u < 0 || u >= F->n_upvalues) return a->sink;
        UpvalueRef ref = F->upvalues[u];
        int parent = F->parent_idx;
        if (ref.src == UPVAL_FROM_LOCAL) return a->local_base[parent + 1] + ref.idx;
        fn = parent;
        u = ref.idx;
    }
    return a->sink;
}

static int lib_class(const A *a, const Expr *e) {
    if (e->kind != EXPR_VAR || e->as.var.kind != VAR_GLOBAL) return -1;
    const GlobalDecl *g = &a->pr->globals.items[e->as.var.idx];
    static const struct {
        const char *n;
        int cls;
    } L[] = {{"math", BLT_LIB_MATH}, {"string", BLT_LIB_STRING}, {"io", BLT_LIB_IO}, {"table", BLT_LIB_TABLE}, {"utf8", BLT_LIB_UTF8}, {"debug", BLT_LIB_DEBUG}, {"os", BLT_LIB_OS}};
    for (size_t i = 0; i < sizeof L / sizeof L[0]; i++)
        if (g->name_len == strlen(L[i].n) && memcmp(g->name, L[i].n, g->name_len) == 0) return L[i].cls;
    if ((g->name_len == 7 && memcmp(g->name, "package", 7) == 0) ||
        (g->name_len == 9 && memcmp(g->name, "coroutine", 9) == 0))
        return 100;
    return -1;
}

static int var_node(A *a, VarKind kind, int idx) {
    switch (kind) {
    case VAR_LOCAL: return a->local_base[a->cur_fn + 1] + idx;
    case VAR_UPVAL: return upval_node(a, a->cur_fn, idx);
    case VAR_GLOBAL: return a->glob_base + idx;
    case VAR_BUILTIN: return a->blt_base + idx;
    }
    return a->sink;
}

static unsigned arith_prim(BinOp op, unsigned l, unsigned r) {
    unsigned ln = (l & (P_STR | P_UNK)) ? P_NUM : (l & P_NUM);
    unsigned rn = (r & (P_STR | P_UNK)) ? P_NUM : (r & P_NUM);
    switch (op) {
    case BIN_DIV:
    case BIN_POW: return (ln && rn) ? P_FLOAT : 0;
    case BIN_BAND:
    case BIN_BOR:
    case BIN_BXOR:
    case BIN_SHL:
    case BIN_SHR: return (ln && rn) ? P_INT : 0;
    default: {
        unsigned out = 0;
        if ((ln & P_INT) && (rn & P_INT)) out |= P_INT;
        if ((ln & P_FLOAT) || (rn & P_FLOAT)) out |= (ln && rn) ? P_FLOAT : 0;
        return out;
    }
    }
}

/* The metamethod event of a binary operator (NULL for and / or). */
const char *binop_event(BinOp op) {
    switch (op) {
    case BIN_ADD: return "__add";
    case BIN_SUB: return "__sub";
    case BIN_MUL: return "__mul";
    case BIN_DIV: return "__div";
    case BIN_FDIV: return "__idiv";
    case BIN_MOD: return "__mod";
    case BIN_POW: return "__pow";
    case BIN_BAND: return "__band";
    case BIN_BOR: return "__bor";
    case BIN_BXOR: return "__bxor";
    case BIN_SHL: return "__shl";
    case BIN_SHR: return "__shr";
    case BIN_CONCAT: return "__concat";
    case BIN_EQ:
    case BIN_NEQ: return "__eq";
    case BIN_LT:
    case BIN_GT: return "__lt";
    case BIN_LE:
    case BIN_GE: return "__le";
    default: return NULL;
    }
}

static AV eval_binop(A *a, const Expr *e) {
    BinOp op = e->as.binop.op;
    AV l = eval(a, e->as.binop.lhs), r = eval(a, e->as.binop.rhs);
    if (op == BIN_AND) {
        AV out = copy(a, r);
        out.prim |= l.prim & (P_NIL | P_BOOL | P_UNK);
        return out;
    }
    if (op == BIN_OR) {
        /* `c and x or y` with x never nil or false: x or y (the falsy part
         * of `c and x` comes from c, and `or` replaces it) */
        const Expr *lhs = e->as.binop.lhs;
        if (lhs->kind == EXPR_BINOP && lhs->as.binop.op == BIN_AND) {
            AV x = eval(a, lhs->as.binop.rhs);
            if (!(x.prim & (P_NIL | P_BOOL | P_UNK))) {
                AV out = copy(a, x);
                join(a, &out, r, 0);
                return out;
            }
        }
        AV out = copy(a, l);
        out.prim &= ~P_NIL;
        join(a, &out, r, 0);
        return out;
    }
    AV out = tmp(a, 0);
    if (op >= BIN_EQ) out.prim = P_BOOL;
    else if (op == BIN_CONCAT) out.prim = P_STR;
    else out.prim = arith_prim(op, l.prim, r.prim);
    if (out.prim & (P_INT | P_UNK)) out.inexact = 1;
    if (has_tables(a, l) || has_tables(a, r)) {
        Args g = args2(a, l, r);
        AV res = tmp(a, 0);
        int ev = key_lit(a, binop_event(op));
        call_meta(a, l, ev, &g, &res, 0);
        call_meta(a, r, ev, &g, &res, 0);
        if (op < BIN_EQ) join(a, &out, res, 0);
    }
    return out;
}

static AV eval_ctor(A *a, const Expr *e) {
    int s = pm_get(&a->ctors, e);
    const TableEntry *en = e->as.table_ctor.entries;
    int n = e->as.table_ctor.n_entries;
    for (int i = 0; i < n; i++) {
        if (en[i].kind == TENT_POSITIONAL) {
            if (i + 1 == n) {
                Multi m = eval_multi(a, en[i].value);
                join_node(a, a->sites[s].elems, m.kind == M_ONE ? m.one : multi_from(a, &m, 0));
            } else {
                join_node(a, a->sites[s].elems, eval(a, en[i].value));
            }
            join_prim(a, a->sites[s].keys, P_INT);
            continue;
        }
        AV v = eval(a, en[i].value);
        if (en[i].key->kind == EXPR_STRING) {
            int kc = key_id(a, en[i].key->as.s.bytes, en[i].key->as.s.len);
            int saved = a->line; /* a field's store is on its value's line */
            a->line = en[i].value->line;
            int fn = site_field(a, s, kc);
            unsigned had = a->nodes[fn].prim;
            join_node(a, fn, v);
            a->line = saved;
            /* A value read from a variable (a parameter, say): the number
             * kinds arrived where they reached the variable. */
            const Expr *ve = en[i].value;
            if (ve->kind == EXPR_VAR && (ve->as.var.kind == VAR_LOCAL || ve->as.var.kind == VAR_UPVAL)) {
                int vn = var_node(a, ve->as.var.kind, ve->as.var.idx);
                if (!(had & P_INT) && (a->nodes[fn].prim & P_INT) && a->int_line[vn]) a->int_line[fn] = a->int_line[vn];
                if (!(had & P_FLOAT) && (a->nodes[fn].prim & P_FLOAT) && a->float_line[vn])
                    a->float_line[fn] = a->float_line[vn];
            }
            join_prim(a, a->sites[s].keys, P_STR);
        } else {
            AV k = eval(a, en[i].key);
            store(a, site_value(a, s), k, -1, v, 1, 0);
        }
    }
    return site_value(a, s);
}

/* ----- type tests narrow -----
 * `if type(x) == "number" then ... end`: inside the arm x is a number; in
 * the later arms and the else, and after the if when the arm always
 * returns, it isn't. That holds for a local never assigned after its
 * declaration (a parameter, typically): its value can't change between
 * the test and a read. Reads are narrowed as the fixpoint walks them, and
 * each read's narrowing is recorded, so a later evaluation of the same
 * expression (proofs, codegen's queries) sees it too. */
typedef struct Narrow {
    int node;
    unsigned mask; /* NARROW_* bits: what the value may still be */
} Narrow;
enum {
    NARROW_PRIM = 0xffu, /* primitive kinds kept (P_*) */
    NARROW_TABLES = 0x100u,
    NARROW_FUNCS = 0x200u,
    NARROW_ALL = 0x3ffu,
};

static AV narrowed(A *a, AV v, unsigned mask) {
    v.prim &= (mask & NARROW_PRIM) | P_UNK;
    for (int i = 0; i < a->ns + a->nf + a->nb; i++) {
        int keep = i < a->ns ? (mask & NARROW_TABLES) != 0 : (mask & NARROW_FUNCS) != 0;
        if (!keep && bit(&v, i)) v.b[i >> 6] &= ~((uint64_t)1 << (i & 63));
    }
    return v;
}

static AV eval_var(A *a, const Expr *e, int n) {
    AV v = copy(a, node(a, n));
    unsigned mask = NARROW_ALL;
    if (a->walking) {
        for (int i = 0; i < a->n_narrows; i++)
            if (a->narrows[i].node == n) mask &= a->narrows[i].mask;
        if (mask != NARROW_ALL) pm_put(&a->var_mask, e, (int)mask + 1);
    } else {
        int m = pm_get(&a->var_mask, e);
        if (m > 0) mask = (unsigned)m - 1;
    }
    return mask == NARROW_ALL ? v : narrowed(a, v, mask);
}

/* `type(x) == "name"` (or ~=, either way round) on a narrowable local: its
 * node, and what x may be when the test is true (*yes) and false (*no). */
static int narrow_test(A *a, const Expr *cond, int *node_out, unsigned *yes, unsigned *no) {
    if (cond->kind != EXPR_BINOP || (cond->as.binop.op != BIN_EQ && cond->as.binop.op != BIN_NEQ)) return 0;
    const Expr *call = cond->as.binop.lhs, *name = cond->as.binop.rhs;
    if (call->kind == EXPR_STRING) {
        const Expr *t = call;
        call = name;
        name = t;
    }
    if (call->kind != EXPR_CALL || name->kind != EXPR_STRING || call->as.call.nargs != 1) return 0;
    int b = frozen_builtin_of(a->c, call->as.call.callee);
    const Expr *x = call->as.call.args[0];
    if (b < 0 || !name_is(b, "type") || x->kind != EXPR_VAR ||
        (x->as.var.kind != VAR_LOCAL && x->as.var.kind != VAR_UPVAL))
        return 0;
    static const struct {
        const char *name;
        unsigned mask;
    } T[] = {{"number", P_INT | P_FLOAT}, {"string", P_STR}, {"boolean", P_BOOL}, {"nil", P_NIL}, {"table", NARROW_TABLES}, {"function", NARROW_FUNCS}};
    unsigned m = 0;
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++)
        if (strlen(T[i].name) == name->as.s.len && memcmp(T[i].name, name->as.s.bytes, name->as.s.len) == 0) m = T[i].mask;
    if (!m) return 0;
    int n = var_node(a, x->as.var.kind, x->as.var.idx);
    if (n == a->sink || a->reassigned[n]) return 0;
    *node_out = n;
    *yes = cond->as.binop.op == BIN_EQ ? m : NARROW_ALL & ~m;
    *no = cond->as.binop.op == BIN_EQ ? NARROW_ALL & ~m : m;
    return 1;
}

static void push_narrow(A *a, int n, unsigned mask) {
    if (a->n_narrows == a->cap_narrows) {
        a->cap_narrows = a->cap_narrows ? a->cap_narrows * 2 : 16;
        a->narrows = xrealloc(a->narrows, sizeof(Narrow) * (size_t)a->cap_narrows);
    }
    a->narrows[a->n_narrows++] = (Narrow){n, mask};
}

static AV eval(A *a, const Expr *e) {
    switch (e->kind) {
    case EXPR_NIL: return tmp(a, P_NIL);
    case EXPR_TRUE:
    case EXPR_FALSE: return tmp(a, P_BOOL);
    case EXPR_INT: {
        AV v = tmp(a, P_INT);
        v.inexact = (e->as.i_val < -9007199254740992LL || e->as.i_val > 9007199254740992LL) ? 1 : 0;
        return v;
    }
    case EXPR_FLOAT: return tmp(a, P_FLOAT);
    case EXPR_STRING: return tmp(a, P_STR);
    case EXPR_VAR:
        if (lib_class(a, e) >= 0) return tmp(a, P_UNK); /* a library table as a value */
        return eval_var(a, e, var_node(a, e->as.var.kind, e->as.var.idx));
    case EXPR_CALL:
    case EXPR_METHOD_CALL: {
        int base = call_nodes(a, e);
        eval_call(a, e, base);
        return copy(a, node(a, base));
    }
    case EXPR_BINOP: return eval_binop(a, e);
    case EXPR_UNOP: {
        AV x = eval(a, e->as.unop.operand);
        AV out = tmp(a, 0);
        const char *ev = NULL;
        switch (e->as.unop.op) {
        case UN_NOT: out.prim = P_BOOL; break;
        case UN_NEG:
            out.prim = arith_prim(BIN_SUB, P_INT, x.prim);
            out.inexact = (unsigned char)(x.inexact || (x.prim & P_UNK) != 0);
            ev = "__unm";
            break;
        case UN_BNOT:
            out.prim = P_INT;
            out.inexact = 1;
            ev = "__bnot";
            break;
        case UN_LEN:
            out.prim = P_INT;
            out.inexact = 1;
            ev = "__len";
            break;
        }
        if (ev && has_tables(a, x)) {
            Args g = args2(a, x, x);
            call_meta(a, x, key_lit(a, ev), &g, &out, 0);
        }
        return out;
    }
    case EXPR_FUNCTION: {
        AV v = tmp(a, 0);
        set_bit(&v, fn_bit(a, e->as.func_expr.func->func_idx));
        return v;
    }
    case EXPR_INDEX: {
        const Expr *t = e->as.index.table, *k = e->as.index.key;
        int cls = lib_class(a, t);
        if (cls >= 0) {
            int b = frozen_builtin_of(a->c, e);
            if (b >= 0) {
                AV v = tmp(a, 0);
                set_bit(&v, blt_bit(a, b));
                return v;
            }
            if (cls == BLT_LIB_MATH && k->kind == EXPR_STRING && a->c->frozen_lib[t->as.var.idx]) {
                if ((k->as.s.len == 2 && !memcmp(k->as.s.bytes, "pi", 2)) || (k->as.s.len == 4 && !memcmp(k->as.s.bytes, "huge", 4)))
                    return tmp(a, P_FLOAT);
                if (k->as.s.len == 10 && (!memcmp(k->as.s.bytes, "maxinteger", 10) || !memcmp(k->as.s.bytes, "mininteger", 10)))
                    return tmp(a, P_INT);
            }
            eval(a, k);
            return tmp(a, P_UNK);
        }
        AV tv = eval(a, t);
        if (k->kind == EXPR_STRING) return read(a, tv, tmp(a, P_STR), key_id(a, k->as.s.bytes, k->as.s.len), 0, 0);
        return read(a, tv, eval(a, k), -1, 0, 0);
    }
    case EXPR_TABLE: return eval_ctor(a, e);
    case EXPR_VARARG: {
        if (a->cur_fn < 0) return tmp(a, P_UNK); /* the main chunk's `...` */
        if (e->as.vararg.tab && !e->as.vararg.pack) return read_elem(a, eval(a, e->as.vararg.tab));
        int s = pm_get(&a->ctors, e);
        if (s >= 0) {
            join_node(a, a->sites[s].elems, node(a, a->va_node[a->cur_fn]));
            join_prim(a, a->sites[s].keys, P_INT | P_STR); /* the elements, and "n" */
            join_prim(a, site_field(a, s, key_lit(a, "n")), P_INT);
            return site_value(a, s);
        }
        AV v = copy(a, node(a, a->va_node[a->cur_fn]));
        v.prim |= P_NIL;
        return v;
    }
    }
    return tmp(a, P_UNK);
}

static Multi eval_multi(A *a, const Expr *e) {
    if (!e->paren && (e->kind == EXPR_CALL || e->kind == EXPR_METHOD_CALL)) {
        int base = call_nodes(a, e);
        eval_call(a, e, base);
        return (Multi){.kind = M_NODES, .base = base};
    }
    if (!e->paren && e->kind == EXPR_VARARG && e->as.vararg.tab && !e->as.vararg.pack) {
        AV v = read_elem(a, eval(a, e->as.vararg.tab));
        v.prim |= P_NIL;
        return (Multi){.kind = M_ALL, .one = v};
    }
    if (!e->paren && e->kind == EXPR_VARARG && !e->as.vararg.tab && !e->as.vararg.pack && a->cur_fn >= 0)
        return (Multi){.kind = M_VARARG, .base = a->va_node[a->cur_fn]};
    if (!e->paren && e->kind == EXPR_VARARG && a->cur_fn < 0) return (Multi){.kind = M_ALL, .one = tmp(a, P_UNK | P_NIL)};
    return (Multi){.kind = M_ONE, .one = eval(a, e)};
}

/* An expression list: values[0..n), the last spread. */
typedef struct {
    AV *fixed;
    int n;
    Multi tail;
} List;
static List eval_list(A *a, Expr *const *xs, int n) {
    List l = {.fixed = (AV *)arena_words(a, (int)((sizeof(AV) * (size_t)(n + 1) + 7) / 8)), .tail = {.kind = M_NONE}};
    for (int i = 0; i < n; i++) {
        if (i + 1 == n) l.tail = eval_multi(a, xs[i]);
        else l.fixed[l.n++] = eval(a, xs[i]);
    }
    return l;
}
static AV list_at(A *a, const List *l, int p) {
    if (p < l->n) return l->fixed[p];
    return multi_at(a, &l->tail, p - l->n);
}

/* ----- statements ----- */

static int stmt_always_returns(const Stmt *s);
static int block_always_returns(const Block *b) { return b->count > 0 && stmt_always_returns(b->items[b->count - 1]); }
static int stmt_always_returns(const Stmt *s) {
    switch (s->kind) {
    case STMT_RETURN: return 1;
    case STMT_DO: return block_always_returns(&s->as.do_stmt.body);
    case STMT_IF:
        if (!s->as.if_stmt.has_else) return 0;
        for (size_t i = 0; i < s->as.if_stmt.narms; i++)
            if (!block_always_returns(&s->as.if_stmt.arms[i].body)) return 0;
        return block_always_returns(&s->as.if_stmt.else_body);
    default: return 0;
    }
}

static void close_value(A *a, AV v) {
    if (!has_tables(a, v)) return;
    AV err = copy(a, node(a, a->err_node));
    err.prim |= P_NIL | P_STR;
    Args g = args2(a, v, err);
    call_meta(a, v, key_lit(a, "__close"), &g, NULL, 0);
}

static void assign_var(A *a, VarKind kind, int idx, AV v) { join_node(a, var_node(a, kind, idx), v); }

static void walk_stmt(A *a, const Stmt *s) {
    a->line = s->line;
    switch (s->kind) {
    case STMT_LOCAL: {
        List l = eval_list(a, s->as.local.values, s->as.local.n_values);
        for (int i = 0; i < s->as.local.n_names; i++) {
            AV v = s->as.local.n_values ? list_at(a, &l, i) : tmp(a, P_NIL);
            join_node(a, a->local_base[a->cur_fn + 1] + s->as.local.local_idxs[i], v);
            if (s->as.local.attribs && s->as.local.attribs[i] == 2) close_value(a, v);
        }
        break;
    }
    case STMT_ASSIGN: {
        /* Evaluate the targets' table and key expressions, then the values. */
        int n = s->as.assign.n_targets;
        AV *tt = (AV *)arena_words(a, (int)((sizeof(AV) * (size_t)(2 * n + 1) + 7) / 8));
        for (int i = 0; i < n; i++) {
            const AssignTarget *t = &s->as.assign.targets[i];
            if (t->kind != TGT_INDEX) continue;
            if (lib_class(a, t->as.index.table) >= 0) {
                tt[2 * i] = tmp(a, P_UNK);
                tt[2 * i + 1] = eval(a, t->as.index.key);
                continue;
            }
            tt[2 * i] = eval(a, t->as.index.table);
            tt[2 * i + 1] = t->as.index.key->kind == EXPR_STRING ? tmp(a, P_STR) : eval(a, t->as.index.key);
        }
        List l = eval_list(a, s->as.assign.values, s->as.assign.n_values);
        for (int i = 0; i < n; i++) {
            const AssignTarget *t = &s->as.assign.targets[i];
            AV v = list_at(a, &l, i);
            if (t->kind == TGT_VAR) {
                assign_var(a, t->as.var.kind, t->as.var.idx, v);
                continue;
            }
            const Expr *k = t->as.index.key;
            int kc = k->kind == EXPR_STRING ? key_id(a, k->as.s.bytes, k->as.s.len) : -1;
            if (kc < 0 && (i >= s->as.assign.n_values || s->as.assign.values[i]->kind == EXPR_NIL))
                for (int si = 0; si < a->ns; si++)
                    if (bit(&tt[2 * i], si)) a->sites[si].has_nil_store = 1;
            store(a, tt[2 * i], tt[2 * i + 1], kc, v, 0, 0);
        }
        break;
    }
    case STMT_EXPR: eval_multi(a, s->as.expr_stmt.expr); break;
    case STMT_IF: {
        /* each arm sees its own type test true and the earlier ones false */
        int base = a->n_narrows;
        for (size_t i = 0; i < s->as.if_stmt.narms; i++) {
            eval(a, s->as.if_stmt.arms[i].cond);
            int n;
            unsigned yes, no;
            int t = narrow_test(a, s->as.if_stmt.arms[i].cond, &n, &yes, &no);
            if (t) push_narrow(a, n, yes);
            walk_block(a, &s->as.if_stmt.arms[i].body);
            if (t) a->narrows[a->n_narrows - 1].mask = no;
        }
        if (s->as.if_stmt.has_else) walk_block(a, &s->as.if_stmt.else_body);
        a->n_narrows = base;
        break;
    }
    case STMT_WHILE:
        eval(a, s->as.while_stmt.cond);
        walk_block(a, &s->as.while_stmt.body);
        break;
    case STMT_DO: walk_block(a, &s->as.do_stmt.body); break;
    case STMT_REPEAT:
        walk_block(a, &s->as.repeat.body);
        eval(a, s->as.repeat.cond);
        break;
    case STMT_RETURN: {
        if (a->cur_fn < 0) {
            eval_list(a, s->as.return_stmt.values, s->as.return_stmt.n_values);
            break;
        }
        List l = eval_list(a, s->as.return_stmt.values, s->as.return_stmt.n_values);
        int base = a->ret_base[a->cur_fn];
        for (int p = 0; p < R; p++) join_node(a, base + p, list_at(a, &l, p));
        /* "R and beyond": the fixed values from R on, and the tail's from there */
        AV rest = tmp(a, P_NIL);
        for (int p = R; p < l.n; p++) join(a, &rest, l.fixed[p], 0);
        join(a, &rest, multi_from(a, &l.tail, l.n < R ? R - l.n : 0), 0);
        join_node(a, base + R, rest);
        break;
    }
    case STMT_LOCAL_FUNC: {
        AV v = tmp(a, 0);
        set_bit(&v, fn_bit(a, s->as.local_func.func->func_idx));
        join_node(a, a->local_base[a->cur_fn + 1] + s->as.local_func.local_idx, v);
        break;
    }
    case STMT_FOR_NUM: {
        AV st = eval(a, s->as.for_num.start);
        eval(a, s->as.for_num.stop);
        AV step = s->as.for_num.step ? eval(a, s->as.for_num.step) : tmp(a, P_INT);
        unsigned ints = (st.prim & ~(P_INT)) == 0 && (step.prim & ~P_INT) == 0;
        join_prim(a, a->local_base[a->cur_fn + 1] + s->as.for_num.local_idx, ints ? P_INT : P_NUM);
        walk_block(a, &s->as.for_num.body);
        break;
    }
    case STMT_FOR_GEN: {
        List l = eval_list(a, s->as.for_gen.exprs, s->as.for_gen.n_exprs);
        AV f = list_at(a, &l, 0), st = list_at(a, &l, 1), ctl = copy(a, list_at(a, &l, 2));
        close_value(a, list_at(a, &l, 3));
        int v0 = a->local_base[a->cur_fn + 1] + s->as.for_gen.local_idxs[0];
        join(a, &ctl, node(a, v0), 0);
        Args g = args2(a, st, ctl);
        Res r = res_tmp(a);
        call_value(a, f, &g, r);
        for (int i = 0; i < s->as.for_gen.n_names; i++) {
            AV v = copy(a, res_at(a, r, i < R ? i : R));
            if (i == 0) v.prim &= ~P_NIL; /* the loop ends on a nil control value */
            join_node(a, a->local_base[a->cur_fn + 1] + s->as.for_gen.local_idxs[i], v);
        }
        walk_block(a, &s->as.for_gen.body);
        break;
    }
    case STMT_GLOBAL: {
        List l = eval_list(a, s->as.global_decl.values, s->as.global_decl.n_values);
        for (int i = 0; i < s->as.global_decl.n_names; i++)
            join_node(a, a->glob_base + s->as.global_decl.global_idxs[i],
                      s->as.global_decl.n_values ? list_at(a, &l, i) : tmp(a, P_NIL));
        break;
    }
    default: break;
    }
}

/* A block's statements in order. After `if <type test> then ... end` whose
 * one arm always returns, the rest of the block sees the test false. */
static void walk_seq(A *a, const Block *b, int reset) {
    int base = a->n_narrows;
    for (size_t i = 0; i < b->count; i++) {
        const Stmt *s = b->items[i];
        walk_stmt(a, s);
        if (reset) arena_reset(a);
        int n;
        unsigned yes, no;
        if (s->kind == STMT_IF && s->as.if_stmt.narms == 1 && !s->as.if_stmt.has_else &&
            block_always_returns(&s->as.if_stmt.arms[0].body) && narrow_test(a, s->as.if_stmt.arms[0].cond, &n, &yes, &no))
            push_narrow(a, n, no);
    }
    a->n_narrows = base;
}

static void walk_block(A *a, const Block *b) { walk_seq(a, b, 0); }

static void walk_body(A *a, int fn, const Block *b) {
    a->cur_fn = fn;
    a->walking = 1;
    walk_seq(a, b, 1);
    a->walking = 0;
    if (fn >= 0 && !block_always_returns(b))
        for (int p = 0; p <= R; p++) join_prim(a, a->ret_base[fn] + p, P_NIL);
}

/* ----- setup: allocation sites, nodes ----- */

typedef struct {
    A *a;
    int count_only;
} Collect;

static void add_site(A *a, const Expr *e) {
    if (pm_get(&a->ctors, e) >= 0) return;
    a->sites = xrealloc(a->sites, sizeof(Site) * (size_t)(a->ns + 1));
    a->sites[a->ns] = (Site){.expr = e, .line = e->line};
    pm_put(&a->ctors, e, a->ns);
    a->ns++;
}

static void collect_expr(const Expr *e, void *ctx) {
    A *a = ctx;
    /* debug.setmetatable can give strings or numbers a metatable: then any
     * operation may call anything. So can `debug` reached as a value. */
    if (e->kind == EXPR_VAR && lib_class(a, e) == BLT_LIB_DEBUG) a->debug_meta = 1;
    if (e->kind == EXPR_INDEX && lib_class(a, e->as.index.table) == BLT_LIB_DEBUG) {
        const Expr *k = e->as.index.key;
        if (k->kind == EXPR_STRING && k->as.s.len == 7 && memcmp(k->as.s.bytes, "traceback", 7) == 0) return;
        if (k->kind == EXPR_STRING && k->as.s.len == 12 && memcmp(k->as.s.bytes, "getmetatable", 12) == 0) return;
    }
    if (e->kind == EXPR_TABLE) add_site(a, e);
    if (e->kind == EXPR_VARARG && e->as.vararg.pack) add_site(a, e);
    if (e->kind == EXPR_CALL) {
        int b = frozen_builtin_of(a->c, e->as.call.callee);
        if (b >= 0 && builtin_class(b) == BLT_LIB_TABLE && (name_is(b, "pack") || name_is(b, "create"))) add_site(a, e);
        /* setmetatable({...}, m): nothing can see the table before m is set
         * (m's evaluation can't reach it), so it never lacks m */
        if (b >= 0 && name_is(b, "setmetatable") && e->as.call.nargs >= 1 && e->as.call.args[0]->kind == EXPR_TABLE) {
            add_site(a, e->as.call.args[0]);
            a->sites[pm_get(&a->ctors, e->as.call.args[0])].born_meta = 1;
        }
    }
    for_each_subexpr(e, collect_expr, ctx);
}
static void collect_stmt(const Stmt *s, void *ctx) { for_each_own_expr(s, collect_expr, ctx); }

/* ----- the report ----- */

/* A site's name in the report: its line, or line.k for the k-th of several
 * sites on one line (in source order). */
static void site_label(A *a, int s, char *out, size_t cap) {
    int line = a->sites[s].line, k = 0, n = 0;
    for (int i = 0; i < a->ns; i++)
        if (a->sites[i].line == line) {
            n++;
            if (i < s) k++;
        }
    if (n > 1) snprintf(out, cap, "%d.%d", line, k + 1);
    else snprintf(out, cap, "%d", line);
}

static void put_type(A *a, WatBuilder *w, AV v, int site_layout_only, const int *layout_of) {
    int first = 1;
#define SEP() (first ? (first = 0, "") : "|")
    static const struct {
        unsigned p;
        const char *n;
    } P[] = {{P_NIL, "nil"}, {P_BOOL, "boolean"}, {P_INT, "integer"}, {P_FLOAT, "float"}, {P_STR, "string"}};
    for (size_t i = 0; i < sizeof P / sizeof P[0]; i++)
        if (v.prim & P[i].p) wat_appendf(w, "%s%s", SEP(), P[i].n);
    int any_site = 0;
    for (int s = 0; s < a->ns; s++) any_site |= bit(&v, s);
    if (any_site) {
        wat_appendf(w, "%stable(", SEP());
        int f2 = 1;
        for (int s = 0; s < a->ns; s++)
            if (bit(&v, s)) {
                char lb[24];
                site_label(a, s, lb, sizeof lb);
                wat_appendf(w, "%s%s", f2 ? "" : ",", lb);
                f2 = 0;
            }
        wat_append(w, ")");
    }
    int any_fn = 0;
    for (int f = 0; f < a->nf; f++) any_fn |= bit(&v, fn_bit(a, f));
    if (any_fn) {
        wat_appendf(w, "%sfunction(", SEP());
        int f2 = 1;
        for (int f = 0; f < a->nf; f++)
            if (bit(&v, fn_bit(a, f))) {
                wat_appendf(w, "%s%d", f2 ? "" : ",", a->pr->funcs.items[f]->line);
                f2 = 0;
            }
        wat_append(w, ")");
    }
    for (int b = 0; b < a->nb; b++)
        if (bit(&v, blt_bit(a, b))) wat_appendf(w, "%s%s", SEP(), builtin_name(b));
    if (v.prim & P_UNK) wat_appendf(w, "%sunknown", SEP());
    if (first) wat_append(w, "nothing");
#undef SEP
    (void)site_layout_only;
    (void)layout_of;
}

static int key_cmp(const A *a, int x, int y) {
    const Key *p = &a->keys[x], *q = &a->keys[y];
    size_t n = p->n < q->n ? p->n : q->n;
    int c = memcmp(p->s, q->s, n);
    return c ? c : (p->n < q->n ? -1 : p->n > q->n);
}

/* The layout keys of eligible site s, sorted, into out; returns how many. */
static int layout_keys(A *a, int s, int *out) {
    Site *st = &a->sites[s];
    int n = 0;
    for (int i = 0; i < st->ctor_keys; i++)
        if (present(a, s, st->fields[i].key)) out[n++] = st->fields[i].key;
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && key_cmp(a, out[j - 1], out[j]) > 0; j--) {
            int t = out[j];
            out[j] = out[j - 1];
            out[j - 1] = t;
        }
    return n;
}

/* Phase 1 builds a layout's tables in their constructor: the constructor's
 * always-present constant string keys are the layout (at most
 * LAYOUT_MAX_FIELDS, codegen's CTOR_SHAPE_MAX); its other entries (a key
 * that may be nil, positional values) are stored the ordinary way right
 * after. So a constructor qualifies when it has such a key and no computed
 * key, repeated key or multi-value tail, and its keys are short enough to
 * hoist (KSTR_MAX). Sites with the same layout keys share a layout, whose
 * field kinds join theirs. */
enum { LAYOUT_MAX_FIELDS = 32 };

static LayoutKind kind_of(A *a, AV v) {
    if (v.prim & P_UNK) return LK_ANY;
    for (int i = 0; i < a->ns + a->nf + a->nb; i++)
        if (bit(&v, i)) return LK_ANY;
    unsigned p = v.prim & ~P_NIL;
    if (p == P_INT) return LK_INT;
    if (p == P_FLOAT) return LK_FLOAT;
    if (p && (p & ~P_NUM) == 0) return LK_NUM;
    return LK_ANY;
}

static const char *ctor_ineligible(A *a, int s) {
    Site *st = &a->sites[s];
    const Expr *e = st->expr;
    if (e->kind == EXPR_VARARG) return "a vararg table";
    if (e->kind != EXPR_TABLE) return "built by a library function";
    int n = e->as.table_ctor.n_entries, n_present = 0;
    if (n == 0) return "an empty constructor";
    for (int i = 0; i < n; i++) {
        const TableEntry *en = &e->as.table_ctor.entries[i];
        if (en->kind == TENT_POSITIONAL) {
            if (i + 1 == n && !en->value->paren &&
                (en->value->kind == EXPR_CALL || en->value->kind == EXPR_METHOD_CALL || en->value->kind == EXPR_VARARG))
                return "its constructor ends in a multi-value call or `...`";
            continue;
        }
        if (en->key->kind != EXPR_STRING) return "its constructor has a computed key";
        if (en->key->as.s.len > KSTR_MAX) return "a key is too long";
        for (int j = 0; j < i; j++) {
            const TableEntry *o = &e->as.table_ctor.entries[j];
            if (o->kind != TENT_POSITIONAL && o->key->kind == EXPR_STRING && o->key->as.s.len == en->key->as.s.len &&
                memcmp(o->key->as.s.bytes, en->key->as.s.bytes, en->key->as.s.len) == 0)
                return "its constructor repeats a key";
        }
        n_present += present(a, s, key_id(a, en->key->as.s.bytes, en->key->as.s.len));
    }
    if (n_present == 0) return "no constant field is always present";
    if (n_present > LAYOUT_MAX_FIELDS) return "more fields than a layout holds";
    return NULL;
}

static void compute_layouts(A *a) {
    a->site_layout = xcalloc((size_t)a->ns + 1, sizeof(int));
    a->site_why = xcalloc((size_t)a->ns + 1, sizeof(char *));
    a->layouts = xcalloc((size_t)a->ns + 1, sizeof(LayoutDesc));
    int **lkeys = xcalloc((size_t)a->ns + 1, sizeof(int *));
    int *ord = xcalloc((size_t)a->ns + 1, sizeof(int));
    for (int i = 0; i < a->ns; i++) ord[i] = i;
    for (int i = 1; i < a->ns; i++)
        for (int j = i; j > 0 && a->sites[ord[j - 1]].line > a->sites[ord[j]].line; j--) {
            int t = ord[j];
            ord[j] = ord[j - 1];
            ord[j - 1] = t;
        }
    for (int s = 0; s < a->ns; s++) a->site_layout[s] = -1;
    for (int oi = 0; oi < a->ns; oi++) {
        int s = ord[oi];
        Site *st = &a->sites[s];
        if (st->escaped || st->dynstr) continue;
        const char *why = ctor_ineligible(a, s);
        if (why) {
            a->site_why[s] = why;
            continue;
        }
        int *ks = xcalloc((size_t)st->n_fields + 1, sizeof(int));
        int nk = layout_keys(a, s, ks);
        int l = 0;
        for (; l < a->n_layouts; l++)
            if (a->layouts[l].n == nk && memcmp(lkeys[l], ks, sizeof(int) * (size_t)nk) == 0) break;
        if (l == a->n_layouts) {
            lkeys[l] = ks;
            LayoutDesc *d = &a->layouts[l];
            d->n = nk;
            d->key = xcalloc((size_t)nk + 1, sizeof(char *));
            d->len = xcalloc((size_t)nk + 1, sizeof(size_t));
            d->kind = xcalloc((size_t)nk + 1, sizeof(LayoutKind));
            for (int i = 0; i < nk; i++) {
                d->key[i] = a->keys[ks[i]].s;
                d->len[i] = a->keys[ks[i]].n;
            }
            a->n_layouts++;
        } else {
            free(ks);
        }
        a->site_layout[s] = l;
    }
    /* Each field's kind: the join over the layout's sites. */
    for (int l = 0; l < a->n_layouts; l++)
        for (int i = 0; i < a->layouts[l].n; i++) {
            AV v = tmp(a, 0);
            for (int s = 0; s < a->ns; s++)
                if (a->site_layout[s] == l) join(a, &v, node(a, site_field(a, s, lkeys[l][i])), 0);
            a->layouts[l].kind[i] = kind_of(a, v);
        }
    arena_reset(a);
    for (int l = 0; l < a->n_layouts; l++) free(lkeys[l]);
    free(lkeys);
    free(ord);
}

static void report(A *a, WatBuilder *w) {
    int *layout = a->site_layout;
    int n_layouts = a->n_layouts;
    /* Sites in source order: by line, then position on the line. */
    int *ord = xcalloc((size_t)a->ns + 1, sizeof(int));
    for (int i = 0; i < a->ns; i++) ord[i] = i;
    for (int i = 1; i < a->ns; i++)
        for (int j = i; j > 0 && a->sites[ord[j - 1]].line > a->sites[ord[j]].line; j--) {
            int t = ord[j];
            ord[j] = ord[j - 1];
            ord[j - 1] = t;
        }
    for (int oi = 0; oi < a->ns; oi++) {
        int s = ord[oi];
        Site *st = &a->sites[s];
        char lb[24];
        site_label(a, s, lb, sizeof lb);
        wat_appendf(w, "site %s", lb);
        if (st->expr->kind != EXPR_TABLE) wat_append(w, st->expr->kind == EXPR_VARARG ? " (vararg table)" : " (table.pack/create)");
        if (layout[s] >= 0) wat_appendf(w, ": layout L%d\n", layout[s] + 1);
        else if (st->escaped)
            wat_appendf(w, ": no layout, escapes at line %d (%s)\n", st->esc_line, st->esc_why);
        else if (st->dynstr) wat_appendf(w, ": no layout, a computed string key is stored at line %d\n", st->dyn_line);
        else wat_appendf(w, ": no layout, %s\n", a->site_why[s] ? a->site_why[s] : "unknown");
        if (st->escaped) continue;
        if (layout[s] < 0)
            for (int i = 0; i < st->ctor_keys; i++) {
                int k = st->fields[i].key;
                wat_appendf(w, "  %.*s: ", (int)a->keys[k].n, a->keys[k].s);
                AV fv = copy(a, node(a, st->fields[i].node));
                join(a, &fv, node(a, st->dyn), 0);
                put_type(a, w, fv, 0, NULL);
                wat_append(w, "\n");
            }
        AV el = node(a, st->elems);
        if (el.prim || has_tables(a, el)) {
            wat_append(w, "  [other keys]: ");
            AV e2 = copy(a, el);
            join(a, &e2, node(a, st->dyn), 0);
            put_type(a, w, e2, 0, NULL);
            wat_append(w, "\n");
        }
        AV mt = node(a, st->meta);
        if (has_tables(a, mt)) {
            wat_append(w, "  metatable: ");
            put_type(a, w, mt, 0, NULL);
            wat_append(w, "\n");
        }
    }
    for (int l = 0; l < n_layouts; l++) {
        wat_appendf(w, "layout L%d, from site", l + 1);
        int cnt = 0;
        for (int s = 0; s < a->ns; s++) cnt += layout[s] == l;
        wat_append(w, cnt > 1 ? "s" : "");
        int f2 = 1;
        for (int oi = 0; oi < a->ns; oi++)
            if (layout[ord[oi]] == l) {
                char lb[24];
                site_label(a, ord[oi], lb, sizeof lb);
                wat_appendf(w, "%s%s", f2 ? " " : ", ", lb);
                f2 = 0;
            }
        wat_append(w, "\n");
        static const char *const KN[] = {"int", "float", "num", "any"};
        for (int i = 0; i < a->layouts[l].n; i++) {
            int k = key_id(a, a->layouts[l].key[i], a->layouts[l].len[i]);
            AV v = tmp(a, 0);
            for (int s = 0; s < a->ns; s++)
                if (layout[s] == l) join(a, &v, node(a, site_field(a, s, k)), 0);
            wat_appendf(w, "  %.*s: ", (int)a->keys[k].n, a->keys[k].s);
            put_type(a, w, v, 1, layout);
            wat_appendf(w, " [%s]\n", KN[a->layouts[l].kind[i]]);
        }
    }
    free(ord);
}

/* Method and field calls: which functions each may call. */
typedef struct {
    A *a;
    WatBuilder *w;
} CallsWalk;

static void calls_expr(const Expr *e, void *ctx) {
    CallsWalk *cw = ctx;
    A *a = cw->a;
    const Expr *callee = e->kind == EXPR_CALL ? e->as.call.callee : NULL;
    if (e->kind == EXPR_METHOD_CALL || (callee && callee->kind == EXPR_INDEX && lib_class(a, callee->as.index.table) < 0)) {
        AV fn;
        if (e->kind == EXPR_METHOD_CALL) {
            AV recv = eval(a, e->as.method_call.recv);
            fn = read(a, recv, tmp(a, P_STR), key_id(a, e->as.method_call.method, e->as.method_call.method_len), 0, 0);
        } else {
            fn = eval(a, callee);
        }
        int n_user = 0, other = (fn.prim & ~P_NIL) != 0;
        for (int f = 0; f < a->nf; f++) n_user += bit(&fn, fn_bit(a, f));
        for (int i = 0; i < a->ns; i++) other |= bit(&fn, i);
        for (int b = 0; b < a->nb; b++) other |= bit(&fn, blt_bit(a, b));
        if (e->kind == EXPR_METHOD_CALL)
            wat_appendf(cw->w, "call line %d :%.*s -> ", e->line, (int)e->as.method_call.method_len, e->as.method_call.method);
        else if (callee->as.index.key->kind == EXPR_STRING)
            wat_appendf(cw->w, "call line %d .%.*s -> ", e->line, (int)callee->as.index.key->as.s.len, callee->as.index.key->as.s.bytes);
        else wat_appendf(cw->w, "call line %d [...] -> ", e->line);
        put_type(a, cw->w, fn, 0, NULL);
        wat_append(cw->w, n_user == 1 && !other ? " (direct)\n" : "\n");
    }
    for_each_subexpr(e, calls_expr, ctx);
}
static void calls_stmt(const Stmt *s, void *ctx) { for_each_own_expr(s, calls_expr, ctx); }

/* ----- initialization phases -----
 * A class is usually built as `local C = {}` followed by `C.k = v` stores
 * (`function C:m() ... end`). A flow-insensitive analysis can't tell those
 * keys are set before anything reads them, so every read of them would
 * include nil. But when the stores directly follow the constructor, with
 * nothing in between that can run code which reaches the table, they are
 * part of its construction: such keys count as present from the start
 * (present()). Statements that continue a phase: a `local` whose values are
 * inert, `local function`, and `X.k = <inert, non-nil>` for a table X in its
 * phase. Anything else ends every phase of its block. A value is inert when
 * evaluating it runs no code: a constant, a function expression, a variable
 * read, a constructor of inert values, `setmetatable(<constructor>,
 * <inert>)` through the frozen builtin; a stored value may also read a key
 * stored earlier in the phase (phase_read). Only these keys' presence changes;
 * a layout's keys still come from its constructor alone. */

static int inert(A *a, const Expr *e) {
    switch (e->kind) {
    case EXPR_TRUE:
    case EXPR_FALSE:
    case EXPR_INT:
    case EXPR_FLOAT:
    case EXPR_STRING:
    case EXPR_FUNCTION:
    case EXPR_VAR: return lib_class(a, e) < 0;
    case EXPR_NIL: return 1;
    case EXPR_TABLE:
        for (int i = 0; i < e->as.table_ctor.n_entries; i++) {
            const TableEntry *en = &e->as.table_ctor.entries[i];
            if ((en->key && !inert(a, en->key)) || !inert(a, en->value)) return 0;
            if (en->key && en->key->kind == EXPR_NIL) return 0; /* raises */
        }
        return 1;
    case EXPR_CALL: {
        int b = frozen_builtin_of(a->c, e->as.call.callee);
        return b >= 0 && name_is(b, "setmetatable") && e->as.call.nargs == 2 &&
               e->as.call.args[0]->kind == EXPR_TABLE && inert(a, e->as.call.args[0]) && inert(a, e->as.call.args[1]);
    }
    default: return 0;
    }
}

/* The site a value builds when it's a constructor (directly, or through an
 * inert setmetatable), else -1. */
static int built_site(A *a, const Expr *e) {
    if (e->kind == EXPR_CALL && inert(a, e)) e = e->as.call.args[0];
    return e->kind == EXPR_TABLE ? pm_get(&a->ctors, e) : -1;
}

static void add_init_key(A *a, int s, int key) {
    Site *st = &a->sites[s];
    for (int i = 0; i < st->n_init; i++)
        if (st->init_keys[i] == key) return;
    st->init_keys = xrealloc(st->init_keys, sizeof(int) * (size_t)(st->n_init + 1));
    st->init_keys[st->n_init++] = key;
}

typedef struct {
    int slot, site;
} Phase;

static void init_phases_block(const Block *b, void *ctx);
static void init_phases_nested(A *a, const Stmt *s) { for_each_nested_block(s, init_phases_block, a); }

/* `X.j`, with X a table in its phase and j stored earlier in it (`C.__add =
 * C.add`): a raw read of a present, non-nil key, so it runs no code. Not for
 * a table born with a metatable, whose stores may have gone to __newindex. */
static int phase_read(A *a, const Phase *ph, int n, const Expr *v) {
    if (v->kind != EXPR_INDEX || v->as.index.table->kind != EXPR_VAR || v->as.index.table->as.var.kind != VAR_LOCAL ||
        v->as.index.key->kind != EXPR_STRING)
        return 0;
    int key = key_id(a, v->as.index.key->as.s.bytes, v->as.index.key->as.s.len);
    for (int p = 0; p < n; p++) {
        if (ph[p].slot != v->as.index.table->as.var.idx || a->sites[ph[p].site].born_meta) continue;
        const Site *st = &a->sites[ph[p].site];
        for (int i = 0; i < st->n_init; i++)
            if (st->init_keys[i] == key) return 1;
    }
    return 0;
}

static void init_phases_block(const Block *b, void *ctx) {
    A *a = ctx;
    Phase *ph = xcalloc(b->count + 1, sizeof(Phase));
    int n = 0;
    for (size_t i = 0; i < b->count; i++) {
        const Stmt *s = b->items[i];
        int cont = 0;
        if (s->kind == STMT_LOCAL_FUNC) {
            cont = 1;
        } else if (s->kind == STMT_LOCAL) {
            cont = 1;
            for (int j = 0; j < s->as.local.n_values; j++) cont &= inert(a, s->as.local.values[j]);
            if (s->as.local.attribs) cont = 0; /* <close> / <const>: keep it simple */
            if (cont)
                for (int j = 0; j < s->as.local.n_names && j < s->as.local.n_values; j++) {
                    int site = built_site(a, s->as.local.values[j]);
                    if (site >= 0) ph[n++] = (Phase){s->as.local.local_idxs[j], site};
                }
        } else if (s->kind == STMT_ASSIGN && s->as.assign.n_targets == 1 && s->as.assign.n_values == 1) {
            const AssignTarget *t = &s->as.assign.targets[0];
            const Expr *v = s->as.assign.values[0];
            if (t->kind == TGT_INDEX && t->as.index.table->kind == EXPR_VAR &&
                t->as.index.table->as.var.kind == VAR_LOCAL && t->as.index.key->kind == EXPR_STRING &&
                v->kind != EXPR_NIL && (inert(a, v) || phase_read(a, ph, n, v))) {
                for (int p = 0; p < n; p++)
                    if (ph[p].slot == t->as.index.table->as.var.idx) {
                        add_init_key(a, ph[p].site, key_id(a, t->as.index.key->as.s.bytes, t->as.index.key->as.s.len));
                        cont = 1;
                    }
            }
        }
        if (!cont) n = 0;
        init_phases_nested(a, s);
    }
    free(ph);
}

static void find_init_phases(A *a) {
    init_phases_block(&a->pr->main_body, a);
    for (int f = 0; f < a->nf; f++) init_phases_block(&a->pr->funcs.items[f]->body, a);
}

/* The locals assigned after their declaration (by node), which type tests
 * don't narrow: an assignment in their function, or through an upvalue in a
 * nested one. */
typedef struct {
    A *a;
    int fn;
} Reassign;

static void reassign_stmt(const Stmt *s, void *ctx) {
    Reassign *r = ctx;
    if (s->kind != STMT_ASSIGN) return;
    for (int i = 0; i < s->as.assign.n_targets; i++) {
        const AssignTarget *t = &s->as.assign.targets[i];
        if (t->kind != TGT_VAR) continue;
        int n = t->as.var.kind == VAR_LOCAL   ? r->a->local_base[r->fn + 1] + t->as.var.idx
                : t->as.var.kind == VAR_UPVAL ? upval_node(r->a, r->fn, t->as.var.idx)
                                              : -1;
        if (n >= 0) r->a->reassigned[n] = 1;
    }
}

static void find_reassigned(A *a) {
    a->reassigned = xcalloc((size_t)a->n_nodes + 1, 1);
    Reassign r = {a, -1};
    walk_stmts(&a->pr->main_body, reassign_stmt, &r);
    for (int f = 0; f < a->nf; f++) {
        r.fn = f;
        walk_stmts(&a->pr->funcs.items[f]->body, reassign_stmt, &r);
    }
}

/* ----- proven reads (phase 1) ----- */

/* `t.k` reads whose receiver can only be a table of one layout that has k,
 * or nil (which raises the usual error): their type is the field's kind,
 * so the numeric analyses can type them (expr_is_int / expr_is_float). */
static void prove_read(A *a, const Expr *e) {
    const Expr *key = e->as.index.key;
    if (key->kind != EXPR_STRING || key->as.s.len > KSTR_MAX || lib_class(a, e->as.index.table) >= 0) return;
    AV v = eval(a, e->as.index.table);
    if ((v.prim & ~P_NIL) != 0) return;
    for (int i = a->ns; i < a->ns + a->nf + a->nb; i++)
        if (bit(&v, i)) return;
    int lay = -1;
    for (int s = 0; s < a->ns; s++) {
        if (!bit(&v, s)) continue;
        int l = a->site_layout[s];
        if (l < 0 || (lay >= 0 && l != lay)) return;
        lay = l;
    }
    if (lay < 0) return;
    int slot = layout_slot(&a->layouts[lay], key->as.s.bytes, key->as.s.len);
    if (slot < 0) return;
    if (a->n_reads == a->cap_reads) {
        a->cap_reads = a->cap_reads ? a->cap_reads * 2 : 64;
        a->reads = xrealloc(a->reads, sizeof(ProvenRead) * (size_t)a->cap_reads);
    }
    ProvenRead r = {lay, slot, a->layouts[lay].kind[slot], 0, 0};
    if (r.kind == LK_NUM) {
        int kid = key_id(a, key->as.s.bytes, key->as.s.len);
        for (int s = 0; s < a->ns; s++) {
            if (a->site_layout[s] != lay) continue;
            int n = site_field(a, s, kid);
            if (a->int_line[n] && (!r.int_line || a->int_line[n] < r.int_line)) r.int_line = a->int_line[n];
            if (a->float_line[n] && (!r.float_line || a->float_line[n] < r.float_line)) r.float_line = a->float_line[n];
        }
    }
    a->reads[a->n_reads] = r;
    pm_put(&a->read_map, e, a->n_reads++);
}
/* Is `t.k` (constant key kc), for every table t can be, a lookup that runs
 * no code and can't fail: t is never nil (a method call's receiver may be:
 * codegen still raises then), and each of its tables holds k (present),
 * or lacks it for good (never stored, no dynamic string keys, not escaped)
 * with a metatable it never lacks whose __index is present and holds only
 * tables that hold k. */
static int raw_lookup(A *a, AV t, int kc, int nil_ok, int depth) {
    if (kc < 0 || depth > 4 || (t.prim & ~(nil_ok ? P_NIL : 0))) return 0;
    int any = 0, idx = key_lit(a, "__index");
    for (int i = 0; i < a->ns + a->nf + a->nb; i++) {
        if (!bit(&t, i)) continue;
        if (i >= a->ns || a->sites[i].escaped) return 0;
        any = 1;
        if (present(a, i, kc)) continue;
        const Site *st = &a->sites[i];
        AV dyn = node(a, st->dyn);
        if (st->dynstr || dyn.prim || has_tables(a, dyn)) return 0;
        for (int f = 0; f < st->n_fields; f++) {
            AV v = node(a, st->fields[f].node);
            if (st->fields[f].key == kc && (v.prim || has_tables(a, v))) return 0;
            for (int j = a->ns; j < a->ns + a->nf + a->nb; j++)
                if (st->fields[f].key == kc && bit(&v, j)) return 0;
        }
        AV m = node(a, st->meta);
        if (m.prim) return 0;
        int any_m = 0;
        for (int j = 0; j < a->ns + a->nf + a->nb; j++) {
            if (!bit(&m, j)) continue;
            if (j >= a->ns || a->sites[j].escaped || !present(a, j, idx)) return 0;
            any_m = 1;
            AV h = copy(a, node(a, site_field(a, j, idx)));
            join(a, &h, node(a, a->sites[j].dyn), 0);
            if (!raw_lookup(a, h, kc, 0, depth + 1)) return 0;
        }
        if (!any_m) return 0;
    }
    return any;
}

static int av_has_bits(const A *a, AV v) {
    for (int i = 0; i < a->words; i++)
        if (v.b[i]) return 1;
    return 0;
}

/* A call (or method call) whose callee is always the same user function or
 * builtin, or nil. A builtin counts only when the callee expression reads a
 * variable or a library field, which can't have side effects: codegen may
 * then skip evaluating it. */
static void prove_call(A *a, const Expr *e) {
    AV fn;
    int pure = 0, raw = 0;
    if (e->kind == EXPR_METHOD_CALL) {
        AV recv = eval(a, e->as.method_call.recv);
        int kc = key_id(a, e->as.method_call.method, e->as.method_call.method_len);
        fn = read(a, recv, tmp(a, P_STR), kc, 0, 0);
        raw = raw_lookup(a, recv, kc, 1, 0);
        if (recv.prim == P_STR && !av_has_bits(a, recv)) pure = 1;
    } else {
        const Expr *callee = e->as.call.callee;
        int b = frozen_builtin_of(a->c, callee);
        if (b >= 0) {
            fn = tmp(a, 0);
            set_bit(&fn, blt_bit(a, b));
        } else {
            fn = eval(a, callee);
        }
        pure = b >= 0 || callee->kind == EXPR_VAR;
        if (callee->kind == EXPR_VAR &&
            (callee->as.var.kind == VAR_LOCAL || callee->as.var.kind == VAR_UPVAL)) {
            raw = 1;
        } else if (callee->kind == EXPR_INDEX && callee->as.index.key->kind == EXPR_STRING &&
                   callee->as.index.table->kind == EXPR_VAR &&
                   (callee->as.index.table->as.var.kind == VAR_LOCAL ||
                    callee->as.index.table->as.var.kind == VAR_UPVAL)) {
            AV tv = eval(a, callee->as.index.table);
            int kc = key_id(a, callee->as.index.key->as.s.bytes, callee->as.index.key->as.s.len);
            raw = raw_lookup(a, tv, kc, 0, 0);
        }
    }
    if ((fn.prim & ~P_NIL) != 0) return;
    int func = -1, builtin = -1, n = 0;
    for (int i = 0; i < a->ns + a->nf + a->nb; i++) {
        if (!bit(&fn, i)) continue;
        if (++n > 1 || i < a->ns) return;
        if (i < a->ns + a->nf) func = i - a->ns;
        else builtin = i - a->ns - a->nf;
    }
    if (n != 1 || (builtin >= 0 && (!pure || (fn.prim & P_NIL)))) return;
    if (a->n_calls_to == a->cap_calls_to) {
        a->cap_calls_to = a->cap_calls_to ? a->cap_calls_to * 2 : 64;
        a->calls_to = xrealloc(a->calls_to, sizeof(CallTarget) * (size_t)a->cap_calls_to);
    }
    a->calls_to[a->n_calls_to] = (CallTarget){func, builtin, (fn.prim & P_NIL) != 0, raw};
    pm_put(&a->call_map, e, a->n_calls_to++);
}

/* The one function every table in t calls for `event`: t holds only tables
 * (or nil too, when nil_ok), each with a metatable (never missing), whose
 * `event` field is present and always that function. -1 otherwise. */
static int handler_of(A *a, AV t, int event, int nil_ok) {
    if (t.prim & ~(nil_ok ? P_NIL : 0)) return -1;
    int f = -1, any = 0;
    for (int i = 0; i < a->ns + a->nf + a->nb; i++) {
        if (!bit(&t, i)) continue;
        if (i >= a->ns) return -1;
        any = 1;
        AV m = node(a, a->sites[i].meta);
        if (m.prim) return -1;
        for (int j = 0; j < a->ns + a->nf + a->nb; j++) {
            if (!bit(&m, j)) continue;
            if (j >= a->ns || !present(a, j, event)) return -1;
            AV h = copy(a, node(a, site_field(a, j, event)));
            join(a, &h, node(a, a->sites[j].dyn), 0);
            if (h.prim) return -1;
            int g = -1;
            for (int k = 0; k < a->ns + a->nf + a->nb; k++) {
                if (!bit(&h, k)) continue;
                if (k < a->ns || k >= a->ns + a->nf || g >= 0) return -1;
                g = k - a->ns;
            }
            if (g < 0 || (f >= 0 && f != g)) return -1;
            f = g;
        }
    }
    return any ? f : -1;
}

/* An arithmetic or bitwise operator, `-x` or `#x` whose metamethod is
 * always one function: the left operand is always a table with a handler
 * for it, or always a number (never a string, which has metamethods of its
 * own) with the right one such a table. That table operand may also be nil
 * (an array element, say): codegen then tests it, and a nil takes the
 * generic operator, which raises or finds the other operand's handler. */
static void prove_metamethod(A *a, const Expr *e) {
    int f = -1, rhs = 0;
    AV tab = {0};
    if (e->kind == EXPR_BINOP) {
        BinOp op = e->as.binop.op;
        if (op > BIN_SHR) return; /* arithmetic and bitwise only (not .., comparisons, and/or) */
        int ev = key_lit(a, binop_event(op));
        AV l = eval(a, e->as.binop.lhs), r = eval(a, e->as.binop.rhs);
        f = handler_of(a, l, ev, 1);
        tab = l;
        if (f >= 0 && (tab.prim & P_NIL) && handler_of(a, r, ev, 0) == f) {
            tab = r;
            rhs = 1;
        }
        if (f < 0 && l.prim && (l.prim & ~P_NUM) == 0 && !has_tables(a, l)) {
            int other = 0;
            for (int i = a->ns; i < a->ns + a->nf + a->nb; i++) other |= bit(&l, i);
            if (!other) {
                f = handler_of(a, r, ev, 1);
                tab = r;
                rhs = 1;
            }
        }
    } else if (e->kind == EXPR_UNOP && (e->as.unop.op == UN_NEG || e->as.unop.op == UN_LEN)) {
        tab = eval(a, e->as.unop.operand);
        f = handler_of(a, tab, key_lit(a, e->as.unop.op == UN_NEG ? "__unm" : "__len"), 1);
    }
    if (f >= 0) pm_put(&a->mm_map, e, (f << 2) | ((tab.prim & P_NIL) ? 2 : 0) | rhs);
}

/* `#x` whose result is the raw length, an integer: x is always a string,
 * or always a table that never has a metatable (so no __len). */
static void prove_len(A *a, const Expr *e) {
    AV v = eval(a, e->as.unop.operand);
    if ((v.prim & ~P_STR) != 0) return;
    for (int i = a->ns; i < a->ns + a->nf + a->nb; i++)
        if (bit(&v, i)) return;
    if (has_tables(a, v) && may_have_meta(a, v)) return;
    if (!v.prim && !has_tables(a, v)) return; /* never evaluated */
    pm_put(&a->len_map, e, 1);
}

static void prove_expr(const Expr *e, void *ctx) {
    if (e->kind == EXPR_INDEX) prove_read(ctx, e);
    if (e->kind == EXPR_UNOP && e->as.unop.op == UN_LEN) prove_len(ctx, e);
    if (e->kind == EXPR_BINOP || e->kind == EXPR_UNOP) prove_metamethod(ctx, e);
    if (e->kind == EXPR_CALL || e->kind == EXPR_METHOD_CALL) prove_call(ctx, e);
    for_each_subexpr(e, prove_expr, ctx);
}
static void prove_stmt(const Stmt *s, void *ctx) {
    A *a = ctx;
    a->line = s->line;
    for_each_own_expr(s, prove_expr, ctx);
    /* an assignment target's table and key are evaluated too */
    if (s->kind == STMT_ASSIGN)
        for (int i = 0; i < s->as.assign.n_targets; i++)
            if (s->as.assign.targets[i].kind == TGT_INDEX) {
                prove_expr(s->as.assign.targets[i].as.index.table, ctx);
                prove_expr(s->as.assign.targets[i].as.index.key, ctx);
            }
}
static void prove_reads(A *a) {
    a->cur_fn = -1;
    walk_stmts(&a->pr->main_body, prove_stmt, a);
    arena_reset(a);
    for (int f = 0; f < a->nf; f++) {
        a->cur_fn = f;
        walk_stmts(&a->pr->funcs.items[f]->body, prove_stmt, a);
        arena_reset(a);
    }
    a->cur_fn = -1;
}

/* ----- entry ----- */

typedef struct Layouts Layouts;
struct Layouts {
    A a;
    int analyzed;
    char why_not[200];
};

/* ----- float versions of loops -----
 * A loop that reads int-or-float (LK_NUM) fields may run a float version
 * (stmt.c, emit_float_version) while their counters say no table holds an
 * integer there. That holds for the whole loop only if nothing in it can
 * store an integer into such a field behind the version's back: no user
 * code may run (a call other than a math builtin, a metamethod, an __index
 * or __newindex function, a generic for's iterator), no store with a
 * computed key may reach a table of a layout with such fields, and no
 * constructor of such a layout may run. */

typedef struct {
    A *a;
    CG *c;
    int ok;
    int *nums, n_nums, max_nums; /* the fields: layout << 8 | slot */
    const Expr **stores;         /* values stored into them */
    int n_stores, max_stores;
} FloatLoop;

static void fl_num(FloatLoop *x, int l, int s) {
    int v = l << 8 | s;
    for (int i = 0; i < x->n_nums; i++)
        if (x->nums[i] == v) return;
    if (x->n_nums == x->max_nums) x->ok = 0;
    else x->nums[x->n_nums++] = v;
}

/* True if reading a string key from `t` may invoke a Lua `__index` function.
 * Plain table `__index` chains (e.g. class inheritance `Enemy -> Entity`) never
 * execute user code and return 0. */
static int index_may_run_code(A *a, AV t, int depth) {
    if (depth > 4 || (t.prim & P_UNK)) return 1;
    int idx = key_lit(a, "__index");
    for (int s = 0; s < a->ns; s++) {
        if (!bit(&t, s)) continue;
        if (a->sites[s].escaped) return 1;
        AV m = node(a, a->sites[s].meta);
        if (m.prim & P_UNK) return 1;
        for (int j = 0; j < a->ns; j++) {
            if (!bit(&m, j)) continue;
            if (a->sites[j].escaped || a->sites[j].dynstr) return 1;
            AV dy = node(a, a->sites[j].dyn);
            if ((dy.prim & ~P_NIL) || av_has_bits(a, dy)) return 1;
            int fni = -1;
            for (int f = 0; f < a->sites[j].n_fields; f++)
                if (a->sites[j].fields[f].key == idx) {
                    fni = a->sites[j].fields[f].node;
                    break;
                }
            if (fni < 0) continue;
            AV h = node(a, fni);
            if ((h.prim & ~P_NIL) != 0) return 1;
            for (int k = a->ns; k < a->ns + a->nf + a->nb; k++)
                if (bit(&h, k)) return 1; /* __index is a function/builtin */
            if (has_tables(a, h) && index_may_run_code(a, h, depth + 1)) return 1;
        }
    }
    return 0;
}

static int fl_is_born_setmeta(CG *c, const Expr *e) {
    if (!e || e->kind != EXPR_CALL || e->as.call.nargs != 2 || e->as.call.args[0]->kind != EXPR_TABLE) return 0;
    int b = frozen_builtin_of(c, e->as.call.callee);
    return b >= 0 && builtin_class(b) == BLT_TOPLEVEL && strcmp(builtin_name(b), "setmetatable") == 0;
}

/* Record every LK_NUM field initializer of layout table constructor `e` into
 * x->stores[] so the float version verifies each stores a float. */
static void fl_check_ctor(FloatLoop *x, const Expr *e) {
    A *a = x->a;
    int s = pm_get(&a->ctors, e);
    int l = s < 0 ? -1 : a->site_layout[s];
    if (l < 0) return;
    const LayoutDesc *d = &a->layouts[l];
    for (int i = 0; i < e->as.table_ctor.n_entries && x->ok; i++) {
        const TableEntry *en = &e->as.table_ctor.entries[i];
        if (en->kind == TENT_POSITIONAL || !en->key || en->key->kind != EXPR_STRING) continue;
        int slot = layout_slot(d, en->key->as.s.bytes, en->key->as.s.len);
        if (slot < 0 || d->kind[slot] != LK_NUM) continue;
        if (!en->value || x->n_stores == x->max_stores) x->ok = 0;
        else x->stores[x->n_stores++] = en->value;
    }
}

static void fl_expr(const Expr *e, void *ctx) {
    FloatLoop *x = ctx;
    A *a = x->a;
    if (!x->ok) return;
    switch (e->kind) {
    case EXPR_CALL: {
        if (fl_is_born_setmeta(x->c, e)) break;
        int i = pm_get(&a->call_map, e);
        int b = i < 0 ? -1 : a->calls_to[i].builtin;
        int f = i < 0 || a->calls_to[i].maybe_nil ? -1 : a->calls_to[i].func;
        /* a pure function, through a direct call: one of the sites whose
         * argument types make its parameters typed numbers */
        if (b < 0 && f >= 0 && !direct_call_target(x->c, e)) f = -1;
        if (b >= 0 ? builtin_class(b) != BLT_LIB_MATH : f < 0 || !fn_float_pure(x->c, a->pr->funcs.items[f])) x->ok = 0;
        break;
    }
    case EXPR_METHOD_CALL: x->ok = 0; break;
    case EXPR_TABLE:
        /* a constructor stores into its layout's fields: check each LK_NUM
         * initializer is a float in the version's view (stores[]). */
        fl_check_ctor(x, e);
        break;
    case EXPR_INDEX: {
        if (lib_class(a, e->as.index.table) >= 0) break;
        int r = pm_get(&a->read_map, e);
        if (r >= 0) { /* a present field: no __index */
            if (a->reads[r].kind == LK_NUM) fl_num(x, a->reads[r].layout, a->reads[r].slot);
            break;
        }
        if (e->as.index.key->kind == EXPR_STRING ? index_may_run_code(a, eval(a, e->as.index.table), 0)
                                                 : may_have_meta(a, eval(a, e->as.index.table)))
            x->ok = 0;
        break;
    }
    case EXPR_BINOP:
        if (e->as.binop.op != BIN_AND && e->as.binop.op != BIN_OR &&
            (has_tables(a, eval(a, e->as.binop.lhs)) || has_tables(a, eval(a, e->as.binop.rhs))))
            x->ok = 0;
        break;
    case EXPR_UNOP: {
        AV v = eval(a, e->as.unop.operand);
        if (e->as.unop.op == UN_LEN ? may_have_meta(a, v) : (e->as.unop.op != UN_NOT && has_tables(a, v))) x->ok = 0;
        break;
    }
    default: break;
    }
    if (x->ok) for_each_subexpr(e, fl_expr, ctx);
}

static void fl_store(FloatLoop *x, const AssignTarget *t, const Expr *value) {
    A *a = x->a;
    if (lib_class(a, t->as.index.table) >= 0) {
        x->ok = 0;
        return;
    }
    AV tv = eval(a, t->as.index.table);
    const Expr *k = t->as.index.key;
    int kc = k->kind == EXPR_STRING ? key_id(a, k->as.s.bytes, k->as.s.len) : -1;
    if (tv.prim & P_UNK) {
        x->ok = 0;
        return;
    }
    for (int s = 0; s < a->ns; s++) {
        if (!bit(&tv, s)) continue;
        if (has_tables(a, node(a, a->sites[s].meta)) && (kc < 0 || !present(a, s, kc))) {
            x->ok = 0; /* __newindex may run */
            return;
        }
        int l = a->site_layout[s];
        if (l < 0) continue;
        const LayoutDesc *d = &a->layouts[l];
        if (kc < 0) {
            for (int i = 0; i < d->n; i++)
                if (d->kind[i] == LK_NUM) x->ok = 0; /* a computed key may name one */
            continue;
        }
        int slot = layout_slot(d, a->keys[kc].s, a->keys[kc].n);
        if (slot < 0 || d->kind[slot] != LK_NUM) continue;
        fl_num(x, l, slot);
        if (!value || x->n_stores == x->max_stores) x->ok = 0;
        else x->stores[x->n_stores++] = value;
    }
}

static void fl_stmt(const Stmt *s, void *ctx) {
    FloatLoop *x = ctx;
    if (!x->ok) return;
    x->a->line = s->line;
    switch (s->kind) {
    case STMT_FOR_GEN:
    case STMT_GOTO:
    case STMT_LABEL: x->ok = 0; return;
    case STMT_LOCAL:
        if (s->as.local.attribs) x->ok = 0;
        break;
    case STMT_ASSIGN: {
        int n = s->as.assign.n_targets;
        int single = s->as.assign.n_values == n;
        for (int i = 0; i < n && x->ok; i++)
            if (s->as.assign.targets[i].kind == TGT_INDEX)
                fl_store(x, &s->as.assign.targets[i], single ? s->as.assign.values[i] : NULL);
        break;
    }
    default: break;
    }
    if (x->ok) for_each_own_expr(s, fl_expr, ctx);
}

int layout_float_loop(CG *c, const Stmt *loop, int *nums, int max_nums, const Expr **stores, int max_stores,
                      int *n_stores) {
    Layouts *L = c->lay;
    if (!L || !L->analyzed) return -1;
    A *a = &L->a;
    int saved = a->cur_fn;
    a->cur_fn = c->cur_func_idx;
    FloatLoop x = {.a = a, .c = c, .ok = 1, .nums = nums, .max_nums = max_nums, .stores = stores, .max_stores = max_stores};
    fl_stmt(loop, &x);
    if (x.ok) {
        const Block *body = loop->kind == STMT_FOR_NUM ? &loop->as.for_num.body
                            : loop->kind == STMT_WHILE ? &loop->as.while_stmt.body
                                                       : &loop->as.repeat.body;
        walk_stmts(body, fl_stmt, &x);
        if (loop->kind == STMT_REPEAT && x.ok) fl_expr(loop->as.repeat.cond, &x);
    }
    arena_reset(a);
    a->cur_fn = saved;
    *n_stores = x.n_stores;
    return x.ok ? x.n_nums : -1;
}

typedef struct {
    int valid;
    int param, outer_l, outer_f;
} FfAlias;

typedef struct {
    FloatLoop fl;
    ParamCheck *pchecks;
    int n_pchecks, max_pchecks;
    unsigned char *reassigned;
    FfAlias *alias;      /* [cur_n_locals]: local alias of param.<outer_f> */
    int *fresh_ctor_lay; /* [cur_n_locals]: layout of fresh ctor local, else -1 */
    int stmts;
    int seq;
    /* Track last preorder seq of any 1-hop read per (outer_l, outer_f) */
    int hop_ol[32], hop_of[32], hop_last_seq[32], n_hops;
    /* Ctors already validated (or dead-store ctors whose layout must not be in global_nums) */
    const Expr *handled_ctors[32];
    int n_handled_ctors;
    int untracked_lays[32];
    int n_untracked_lays;
    /* Known user functions called inside body: verified at the end not to
     * write any checked (layout, field) pair. */
    int called_fns[16];
    int n_called_fns;
} FloatFunc;

static void ff_pcheck(FloatFunc *ff, int param, int ol, int of, int il, int if_) {
    for (int i = 0; i < ff->n_pchecks; i++) {
        ParamCheck *p = &ff->pchecks[i];
        if (p->param == param && p->outer_l == ol && p->outer_f == of && p->inner_l == il && p->inner_f == if_) return;
    }
    if (ff->n_pchecks == ff->max_pchecks) ff->fl.ok = 0;
    else ff->pchecks[ff->n_pchecks++] = (ParamCheck){param, ol, of, il, if_};
}

static int ff_resolve_1hop(const FloatFunc *ff, const Expr *t, int *param, int *ol, int *of) {
    if (!t) return 0;
    if (t->kind == EXPR_VAR && t->as.var.kind == VAR_LOCAL) {
        int s = t->as.var.idx;
        if (s >= 0 && s < ff->fl.c->cur_n_locals && ff->alias[s].valid) {
            *param = ff->alias[s].param;
            *ol = ff->alias[s].outer_l;
            *of = ff->alias[s].outer_f;
            return 1;
        }
        return 0;
    }
    if (t->kind == EXPR_INDEX && lib_class(ff->fl.a, t->as.index.table) < 0) {
        const Expr *base = t->as.index.table;
        if (base->kind == EXPR_VAR && base->as.var.kind == VAR_LOCAL && base->as.var.idx < ff->fl.c->cur_n_params &&
            !ff->reassigned[base->as.var.idx] && !slot_is_boxed(ff->fl.c, base->as.var.idx)) {
            int r = pm_get(&ff->fl.a->read_map, t);
            if (r >= 0 && ff->fl.a->reads[r].kind == LK_ANY) {
                *param = base->as.var.idx;
                *ol = ff->fl.a->reads[r].layout;
                *of = ff->fl.a->reads[r].slot;
                return 1;
            }
        }
    }
    return 0;
}

static int ff_hop_last_seq(const FloatFunc *ff, int ol, int of) {
    for (int i = 0; i < ff->n_hops; i++)
        if (ff->hop_ol[i] == ol && ff->hop_of[i] == of) return ff->hop_last_seq[i];
    return 0;
}

static void ff_record_hop_read(FloatFunc *ff, int ol, int of, int seq) {
    for (int i = 0; i < ff->n_hops; i++)
        if (ff->hop_ol[i] == ol && ff->hop_of[i] == of) {
            if (seq > ff->hop_last_seq[i]) ff->hop_last_seq[i] = seq;
            return;
        }
    if (ff->n_hops < 32) {
        ff->hop_ol[ff->n_hops] = ol;
        ff->hop_of[ff->n_hops] = of;
        ff->hop_last_seq[ff->n_hops++] = seq;
    }
}

static const Expr *ff_unwrap_ctor(CG *c, const Expr *e) {
    if (!e) return NULL;
    if (e->kind == EXPR_TABLE) return e;
    if (fl_is_born_setmeta(c, e)) return e->as.call.args[0];
    return NULL;
}

static void ff_prescan_expr(const Expr *e, void *ctx) {
    FloatFunc *ff = ctx;
    if (e->kind == EXPR_INDEX && lib_class(ff->fl.a, e->as.index.table) < 0) {
        int r = pm_get(&ff->fl.a->read_map, e);
        if (r >= 0 && ff->fl.a->reads[r].kind == LK_NUM) {
            int p, ol, of;
            if (ff_resolve_1hop(ff, e->as.index.table, &p, &ol, &of)) ff_record_hop_read(ff, ol, of, ff->seq);
        }
    }
    if (e->kind != EXPR_FUNCTION) for_each_subexpr(e, ff_prescan_expr, ctx);
}

static void ff_prescan_stmt(const Stmt *s, void *ctx) {
    FloatFunc *ff = ctx;
    ff->seq++;
    if (s->kind == STMT_LOCAL && s->as.local.n_names == 1 && s->as.local.n_values == 1 && !s->as.local.attribs) {
        int slot = s->as.local.local_idxs[0];
        const Expr *rhs = s->as.local.values[0];
        if (slot >= ff->fl.c->cur_n_params && slot < ff->fl.c->cur_n_locals && !ff->reassigned[slot] &&
            !slot_is_boxed(ff->fl.c, slot)) {
            int p, ol, of;
            if (ff_resolve_1hop(ff, rhs, &p, &ol, &of)) {
                /* Only alias top-level or pre-store param.<f>; still verified at stores. */
                ff->alias[slot] = (FfAlias){1, p, ol, of};
            }
            const Expr *ct = ff_unwrap_ctor(ff->fl.c, rhs);
            if (ct) {
                int site = pm_get(&ff->fl.a->ctors, ct);
                if (site >= 0 && ff->fl.a->site_layout[site] >= 0) ff->fresh_ctor_lay[slot] = ff->fl.a->site_layout[site];
            }
        }
    }
    for_each_own_expr(s, ff_prescan_expr, ctx);
}

static void ff_expr(const Expr *e, void *ctx) {
    FloatFunc *ff = ctx;
    FloatLoop *x = &ff->fl;
    A *a = x->a;
    if (!x->ok) return;
    if (e->kind == EXPR_INDEX && lib_class(a, e->as.index.table) < 0) {
        int r = pm_get(&a->read_map, e);
        if (r >= 0 && a->reads[r].kind == LK_NUM) {
            const Expr *t = e->as.index.table;
            if (t->kind == EXPR_VAR && t->as.var.kind == VAR_LOCAL && t->as.var.idx < x->c->cur_n_params &&
                !ff->reassigned[t->as.var.idx] && !slot_is_boxed(x->c, t->as.var.idx)) {
                ff_pcheck(ff, t->as.var.idx, -1, -1, a->reads[r].layout, a->reads[r].slot);
                return;
            }
            int p, ol, of;
            if (ff_resolve_1hop(ff, t, &p, &ol, &of)) {
                ff_pcheck(ff, p, ol, of, a->reads[r].layout, a->reads[r].slot);
                return;
            }
        }
    }
    switch (e->kind) {
    case EXPR_CALL: {
        if (fl_is_born_setmeta(x->c, e)) break;
        int i = pm_get(&a->call_map, e);
        int b = i < 0 ? -1 : a->calls_to[i].builtin;
        int f = i < 0 ? -1 : a->calls_to[i].func;
        if (b >= 0) {
            if (builtin_class(b) != BLT_LIB_MATH) x->ok = 0;
        } else if (f >= 0) {
            if (direct_call_target(x->c, e) && fn_float_pure(x->c, a->pr->funcs.items[f])) break;
            /* Defer safety check until we know the exact checked (layout, slot) set. */
            int dup = 0;
            for (int k = 0; k < ff->n_called_fns; k++)
                if (ff->called_fns[k] == f) dup = 1;
            if (!dup) {
                if (ff->n_called_fns >= 16) x->ok = 0;
                else ff->called_fns[ff->n_called_fns++] = f;
            }
        } else {
            /* Calling a value proven to be strictly nil always raises and never returns. */
            AV cv = eval(a, e->as.call.callee);
            if (!(cv.prim == P_NIL && !av_has_bits(a, cv))) x->ok = 0;
        }
        break;
    }
    case EXPR_METHOD_CALL: x->ok = 0; break;
    case EXPR_TABLE: {
        int handled = 0;
        for (int k = 0; k < ff->n_handled_ctors; k++)
            if (ff->handled_ctors[k] == e) handled = 1;
        if (!handled) fl_check_ctor(x, e);
        break;
    }
    case EXPR_INDEX: {
        if (lib_class(a, e->as.index.table) >= 0) break;
        int r = pm_get(&a->read_map, e);
        if (r >= 0) {
            if (a->reads[r].kind == LK_NUM) fl_num(x, a->reads[r].layout, a->reads[r].slot);
            break;
        }
        if (e->as.index.key->kind == EXPR_STRING ? index_may_run_code(a, eval(a, e->as.index.table), 0)
                                                 : may_have_meta(a, eval(a, e->as.index.table)))
            x->ok = 0;
        break;
    }
    case EXPR_BINOP:
        if (e->as.binop.op != BIN_AND && e->as.binop.op != BIN_OR &&
            (has_tables(a, eval(a, e->as.binop.lhs)) || has_tables(a, eval(a, e->as.binop.rhs))))
            x->ok = 0;
        break;
    case EXPR_UNOP: {
        AV v = eval(a, e->as.unop.operand);
        if (e->as.unop.op == UN_LEN ? may_have_meta(a, v) : (e->as.unop.op != UN_NOT && has_tables(a, v))) x->ok = 0;
        break;
    }
    default: break;
    }
    if (x->ok) for_each_subexpr(e, ff_expr, ctx);
}

static void ff_mark_assigned(const Stmt *s, void *ctx) {
    unsigned char *ra = ctx;
    if (s->kind != STMT_ASSIGN) return;
    for (int i = 0; i < s->as.assign.n_targets; i++) {
        const AssignTarget *t = &s->as.assign.targets[i];
        if (t->kind == TGT_VAR && t->as.var.kind == VAR_LOCAL) ra[t->as.var.idx] = 1;
    }
}

static void fl_func_stmt(const Stmt *s, void *ctx) {
    FloatFunc *ff = ctx;
    FloatLoop *x = &ff->fl;
    if (!x->ok) return;
    if (++ff->stmts > 80) {
        x->ok = 0;
        return;
    }
    ff->seq++;
    x->a->line = s->line;
    switch (s->kind) {
    case STMT_FOR_NUM:
    case STMT_FOR_GEN:
    case STMT_WHILE:
    case STMT_REPEAT:
    case STMT_GOTO:
    case STMT_LABEL: x->ok = 0; return;
    case STMT_LOCAL:
        if (s->as.local.attribs) {
            x->ok = 0;
            return;
        }
        break;
    case STMT_ASSIGN: {
        int n = s->as.assign.n_targets;
        int single = s->as.assign.n_values == n;
        for (int i = 0; i < n && x->ok; i++)
            if (s->as.assign.targets[i].kind == TGT_INDEX) {
                const AssignTarget *t = &s->as.assign.targets[i];
                const Expr *val = single ? s->as.assign.values[i] : NULL;
                int before = x->n_nums;
                fl_store(x, t, val);
                /* If the store targets a 0-hop or 1-hop checked parameter field,
                 * we don't need the global $lnum counter for it. */
                int p, ol, of;
                if (x->ok &&
                    ((t->as.index.table->kind == EXPR_VAR && t->as.index.table->as.var.kind == VAR_LOCAL &&
                      t->as.index.table->as.var.idx < x->c->cur_n_params &&
                      !ff->reassigned[t->as.index.table->as.var.idx]) ||
                     ff_resolve_1hop(ff, t->as.index.table, &p, &ol, &of)))
                    x->n_nums = before;
                /* If storing into a 1-hop parent field (e.g. self.pos = vec(...)),
                 * check whether that (outer_l, outer_f) is read again later. */
                if (x->ok && t->as.index.key->kind == EXPR_STRING) {
                    AV tv = eval(x->a, t->as.index.table);
                    int kc = key_id(x->a, t->as.index.key->as.s.bytes, t->as.index.key->as.s.len);
                    for (int site = 0; site < x->a->ns && x->ok; site++) {
                        if (!bit(&tv, site)) continue;
                        int sl = x->a->site_layout[site];
                        if (sl < 0) continue;
                        int sf = layout_slot(&x->a->layouts[sl], x->a->keys[kc].s, x->a->keys[kc].n);
                        if (sf < 0 || x->a->layouts[sl].kind[sf] != LK_ANY) continue;
                        int last = ff_hop_last_seq(ff, sl, sf);
                        if (last == 0) continue; /* not a 1-hop checked field */
                        const Expr *ct = ff_unwrap_ctor(x->c, val);
                        if (last <= ff->seq) {
                            /* Never read again in this straight-line function:
                             * a fresh ctor here needn't have float-only fields
                             * (unless its layout also ends up in global_nums). */
                            if (ct && ff->n_handled_ctors < 32 && ff->n_untracked_lays < 32) {
                                int cs = pm_get(&x->a->ctors, ct);
                                int cl = cs < 0 ? -1 : x->a->site_layout[cs];
                                if (cl >= 0) {
                                    ff->handled_ctors[ff->n_handled_ctors++] = ct;
                                    ff->untracked_lays[ff->n_untracked_lays++] = cl;
                                }
                            }
                        } else {
                            /* Read again later: RHS must be a fresh float-checked ctor
                             * or a 1-hop checked alias/fresh ctor local! */
                            int ok_rhs = 0;
                            if (ct) ok_rhs = 1; /* ff_expr will check ct's LK_NUM fields via stores[] */
                            else if (val && val->kind == EXPR_VAR && val->as.var.kind == VAR_LOCAL &&
                                     val->as.var.idx < x->c->cur_n_locals &&
                                     (ff->fresh_ctor_lay[val->as.var.idx] >= 0 || ff->alias[val->as.var.idx].valid))
                                ok_rhs = 1;
                            if (!ok_rhs) x->ok = 0;
                        }
                    }
                }
            }
        break;
    }
    case STMT_RETURN:
        if (s->as.return_stmt.n_values == 1) {
            const Expr *e = s->as.return_stmt.values[0];
            if (e->kind == EXPR_CALL && layout_call_raw(x->c, e)) {
                for (size_t i = 0; i < e->as.call.nargs && x->ok; i++) ff_expr(e->as.call.args[i], ctx);
                return;
            }
            if (e->kind == EXPR_METHOD_CALL && layout_call_raw(x->c, e)) {
                ff_expr(e->as.method_call.recv, ctx);
                for (size_t i = 0; i < e->as.method_call.nargs && x->ok; i++) ff_expr(e->as.method_call.args[i], ctx);
                return;
            }
        }
        break;
    default: break;
    }
    if (x->ok) for_each_own_expr(s, ff_expr, ctx);
}

/* Verify that called user function `fn_idx` (and anything it calls) cannot
 * modify any (layout, slot) checked by `ff` (neither an LK_NUM slot nor a
 * 1-hop parent slot) and cannot run unknown code. */
typedef struct {
    A *a;
    const FloatFunc *ff;
    unsigned char *vis;
    int ok;
} FfSafe;

static int ff_touches_field(const FloatFunc *ff, int l, int slot) {
    for (int i = 0; i < ff->n_pchecks; i++) {
        const ParamCheck *p = &ff->pchecks[i];
        if (p->inner_l == l && (slot < 0 || p->inner_f == slot)) return 1;
        if (p->outer_l >= 0 && p->outer_l == l && (slot < 0 || p->outer_f == slot)) return 1;
    }
    for (int i = 0; i < ff->fl.n_nums; i++) {
        int nl = ff->fl.nums[i] >> 8, ns = ff->fl.nums[i] & 255;
        if (nl == l && (slot < 0 || ns == slot)) return 1;
    }
    return 0;
}

static void ff_safe_fn(FfSafe *sf, int fn_idx);

static void ff_safe_expr(const Expr *e, void *ctx) {
    FfSafe *sf = ctx;
    A *a = sf->a;
    if (!sf->ok) return;
    switch (e->kind) {
    case EXPR_CALL: {
        int i = pm_get(&a->call_map, e);
        int b = i < 0 ? -1 : a->calls_to[i].builtin;
        int f = i < 0 ? -1 : a->calls_to[i].func;
        if (b >= 0) {
            if (builtin_class(b) != BLT_LIB_MATH) sf->ok = 0;
        } else if (f >= 0) {
            ff_safe_fn(sf, f);
        } else {
            sf->ok = 0;
        }
        break;
    }
    case EXPR_METHOD_CALL: sf->ok = 0; break;
    case EXPR_INDEX:
        if (lib_class(a, e->as.index.table) < 0 && pm_get(&a->read_map, e) < 0 &&
            may_have_meta(a, eval(a, e->as.index.table)))
            sf->ok = 0;
        break;
    case EXPR_BINOP:
        if (e->as.binop.op != BIN_AND && e->as.binop.op != BIN_OR &&
            (has_tables(a, eval(a, e->as.binop.lhs)) || has_tables(a, eval(a, e->as.binop.rhs))))
            sf->ok = 0;
        break;
    case EXPR_UNOP:
        if (e->as.unop.op != UN_NOT && has_tables(a, eval(a, e->as.unop.operand))) sf->ok = 0;
        break;
    case EXPR_TABLE: {
        int s = pm_get(&a->ctors, e);
        int l = s < 0 ? -1 : a->site_layout[s];
        if (l >= 0)
            for (int k = 0; k < sf->ff->fl.n_nums; k++)
                if ((sf->ff->fl.nums[k] >> 8) == l) sf->ok = 0;
        break;
    }
    default: break;
    }
    if (sf->ok && e->kind != EXPR_FUNCTION) for_each_subexpr(e, ff_safe_expr, ctx);
}

static void ff_safe_stmt(const Stmt *s, void *ctx) {
    FfSafe *sf = ctx;
    A *a = sf->a;
    if (!sf->ok) return;
    if (s->kind == STMT_FOR_GEN || (s->kind == STMT_LOCAL && s->as.local.attribs)) {
        sf->ok = 0;
        return;
    }
    if (s->kind == STMT_ASSIGN) {
        for (int i = 0; i < s->as.assign.n_targets && sf->ok; i++) {
            const AssignTarget *t = &s->as.assign.targets[i];
            if (t->kind != TGT_INDEX) continue;
            if (lib_class(a, t->as.index.table) >= 0) {
                sf->ok = 0;
                return;
            }
            AV tv = eval(a, t->as.index.table);
            if (tv.prim & P_UNK) {
                sf->ok = 0;
                return;
            }
            const Expr *k = t->as.index.key;
            int kc = k->kind == EXPR_STRING ? key_id(a, k->as.s.bytes, k->as.s.len) : -1;
            for (int site = 0; site < a->ns && sf->ok; site++) {
                if (!bit(&tv, site)) continue;
                if (has_tables(a, node(a, a->sites[site].meta)) && (kc < 0 || !present(a, site, kc))) {
                    sf->ok = 0;
                    return;
                }
                int l = a->site_layout[site];
                if (l < 0) continue;
                if (kc < 0) {
                    if (ff_touches_field(sf->ff, l, -1)) sf->ok = 0;
                } else {
                    int slot = layout_slot(&a->layouts[l], a->keys[kc].s, a->keys[kc].n);
                    if (slot >= 0 && ff_touches_field(sf->ff, l, slot)) sf->ok = 0;
                }
            }
        }
    }
    if (sf->ok) for_each_own_expr(s, ff_safe_expr, ctx);
}

static void ff_safe_fn(FfSafe *sf, int fn_idx) {
    if (!sf->ok || fn_idx < 0 || fn_idx >= sf->a->nf || sf->vis[fn_idx]) return;
    sf->vis[fn_idx] = 1;
    int saved = sf->a->cur_fn;
    sf->a->cur_fn = fn_idx;
    walk_stmts(&sf->a->pr->funcs.items[fn_idx]->body, ff_safe_stmt, sf);
    sf->a->cur_fn = saved;
}

int layout_float_func(CG *c, const Block *body, int *global_nums, int max_global, ParamCheck *param_checks,
                      int max_pchecks, int *n_pchecks, const Expr **stores, int max_stores, int *n_stores) {
    Layouts *L = c->lay;
    if (!L || !L->analyzed || !body || body->count == 0 || body->count > 64) return -1;
    A *a = &L->a;
    int saved = a->cur_fn;
    a->cur_fn = c->cur_func_idx;
    int nl = c->cur_n_locals;
    unsigned char *ra = xcalloc((size_t)nl + 1, 1);
    walk_stmts(body, ff_mark_assigned, ra);
    FfAlias *alias = xcalloc((size_t)nl + 1, sizeof(FfAlias));
    int *fcl = xmalloc(sizeof(int) * (size_t)(nl + 1));
    for (int i = 0; i <= nl; i++) fcl[i] = -1;
    FloatFunc ff = {
        .fl = {.a = a, .c = c, .ok = 1, .nums = global_nums, .max_nums = max_global, .stores = stores, .max_stores = max_stores},
        .pchecks = param_checks,
        .max_pchecks = max_pchecks,
        .reassigned = ra,
        .alias = alias,
        .fresh_ctor_lay = fcl,
    };
    walk_stmts(body, ff_prescan_stmt, &ff);
    ff.seq = 0;
    walk_stmts(body, fl_func_stmt, &ff);
    /* Untracked dead-store ctors must not belong to any global_nums layout. */
    for (int i = 0; i < ff.n_untracked_lays && ff.fl.ok; i++)
        for (int j = 0; j < ff.fl.n_nums && ff.fl.ok; j++)
            if ((ff.fl.nums[j] >> 8) == ff.untracked_lays[i]) ff.fl.ok = 0;
    /* Verify all called user functions cannot modify any checked field. */
    if (ff.fl.ok && ff.n_called_fns > 0) {
        unsigned char *vis = xcalloc((size_t)a->nf + 1, 1);
        FfSafe sf = {.a = a, .ff = &ff, .vis = vis, .ok = 1};
        for (int i = 0; i < ff.n_called_fns && sf.ok; i++) ff_safe_fn(&sf, ff.called_fns[i]);
        free(vis);
        if (!sf.ok) ff.fl.ok = 0;
    }
    free(ra);
    free(alias);
    free(fcl);
    arena_reset(a);
    a->cur_fn = saved;
    *n_pchecks = ff.n_pchecks;
    *n_stores = ff.fl.n_stores;
    return (ff.fl.ok && (ff.fl.n_nums > 0 || ff.n_pchecks > 0)) ? ff.fl.n_nums : -1;
}

typedef struct {
    A *a;
    int ok;
} RoWalk;

static void ro_expr(const Expr *e, void *ctx) {
    RoWalk *r = ctx;
    if (!r->ok) return;
    switch (e->kind) {
    case EXPR_CALL: {
        int i = pm_get(&r->a->call_map, e);
        int b = i < 0 ? -1 : r->a->calls_to[i].builtin;
        if (b < 0 || builtin_class(b) != BLT_LIB_MATH) r->ok = 0;
        break;
    }
    case EXPR_METHOD_CALL: r->ok = 0; break;
    case EXPR_INDEX:
        if (lib_class(r->a, e->as.index.table) < 0 && pm_get(&r->a->read_map, e) < 0 &&
            may_have_meta(r->a, eval(r->a, e->as.index.table)))
            r->ok = 0;
        break;
    case EXPR_BINOP:
        if (e->as.binop.op != BIN_AND && e->as.binop.op != BIN_OR &&
            (has_tables(r->a, eval(r->a, e->as.binop.lhs)) || has_tables(r->a, eval(r->a, e->as.binop.rhs))))
            r->ok = 0;
        break;
    case EXPR_UNOP:
        if (e->as.unop.op != UN_NOT && has_tables(r->a, eval(r->a, e->as.unop.operand))) r->ok = 0;
        break;
    default: break;
    }
    if (r->ok && e->kind != EXPR_FUNCTION) for_each_subexpr(e, ro_expr, ctx);
}

static void ro_stmt(const Stmt *s, void *ctx) {
    RoWalk *r = ctx;
    if (!r->ok) return;
    if (s->kind == STMT_FOR_GEN) {
        r->ok = 0;
        return;
    }
    if (s->kind == STMT_LOCAL && s->as.local.attribs) {
        r->ok = 0;
        return;
    }
    if (s->kind == STMT_ASSIGN) {
        for (int i = 0; i < s->as.assign.n_targets; i++)
            if (s->as.assign.targets[i].kind == TGT_INDEX) {
                r->ok = 0;
                return;
            }
    }
    for_each_own_expr(s, ro_expr, ctx);
}

int layout_fn_readonly(const CG *c, const LuaFunc *fn) {
    Layouts *L = c->lay;
    if (!L || !L->analyzed || !fn) return 0;
    A *a = &L->a;
    int saved = a->cur_fn;
    a->cur_fn = fn->func_idx;
    RoWalk r = {a, 1};
    walk_stmts(&fn->body, ro_stmt, &r);
    arena_reset(a);
    a->cur_fn = saved;
    return r.ok;
}

/* ----- unobservable int-to-float promotion for numeric arrays (note 27) -----
 * An unescaped numeric array site holding both exact integers (|v| <= 2^53)
 * and floats can store its integers as f64 (keeping AK_FLOAT dense) when no
 * consumer can observe the integer-vs-float subtype. `obs[n]` is 1 if any
 * consumer of node `n` could observe subtype or integer precision/wrapping. */
static void mark_obs(unsigned char *obs, int n_nodes, int n, int *changed) {
    if (n >= 0 && n < n_nodes && !obs[n]) {
        obs[n] = 1;
        *changed = 1;
    }
}

static int is_pure_float(const A *a, AV v) { return v.prim == P_FLOAT && !av_has_bits(a, v); }

static void mark_av_sites_obs(const A *a, unsigned char *obs, AV v, int *changed) {
    for (int s = 0; s < a->ns; s++) {
        if (!bit(&v, s)) continue;
        mark_obs(obs, a->n_nodes, a->sites[s].elems, changed);
        mark_obs(obs, a->n_nodes, a->sites[s].dyn, changed);
    }
}

static int site_field_find(const A *a, int s, int kc) {
    const Site *st = &a->sites[s];
    for (int i = 0; i < st->n_fields; i++)
        if (st->fields[i].key == kc) return st->fields[i].node;
    return -1;
}

static int fmt_arg_is_float(const char *s, size_t len, int arg_idx) {
    int cur = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] != '%') continue;
        i++;
        if (i >= len) return 0;
        if (s[i] == '%') continue;
        while (i < len && (s[i] == '-' || s[i] == '+' || s[i] == ' ' || s[i] == '#' || s[i] == '0')) i++;
        while (i < len && s[i] >= '0' && s[i] <= '9') i++;
        if (i < len && s[i] == '.') {
            i++;
            while (i < len && s[i] >= '0' && s[i] <= '9') i++;
        }
        if (i >= len) return 0;
        char ch = s[i];
        if (cur == arg_idx)
            return ch == 'f' || ch == 'F' || ch == 'e' || ch == 'E' || ch == 'g' || ch == 'G' || ch == 'a' ||
                   ch == 'A';
        cur++;
    }
    return 0;
}

static int math_coerces_float(int b) {
    return builtin_class(b) == BLT_LIB_MATH &&
           (name_is(b, "sin") || name_is(b, "cos") || name_is(b, "tan") || name_is(b, "asin") ||
            name_is(b, "acos") || name_is(b, "atan") || name_is(b, "sinh") || name_is(b, "cosh") ||
            name_is(b, "tanh") || name_is(b, "exp") || name_is(b, "log") || name_is(b, "sqrt") ||
            name_is(b, "deg") || name_is(b, "rad") || name_is(b, "floor") || name_is(b, "ceil"));
}

static void obs_expr(A *a, unsigned char *obs, const Expr *e, int needed, int multi, int *changed);

static void obs_expr_list(A *a, unsigned char *obs, Expr *const *vals, int n_vals, const int *tgt_obs, int n_tgts,
                          int *changed) {
    for (int i = 0; i < n_vals; i++) {
        if (i + 1 == n_vals && is_multival_tail(vals[i])) {
            int need = 0;
            for (int j = i; j < n_tgts; j++) need |= tgt_obs[j];
            obs_expr(a, obs, vals[i], need, 1, changed);
        } else {
            int need = i < n_tgts ? tgt_obs[i] : 0;
            obs_expr(a, obs, vals[i], need, 0, changed);
        }
    }
}

static void obs_expr(A *a, unsigned char *obs, const Expr *e, int needed, int multi, int *changed) {
    if (!e) return;
    switch (e->kind) {
    case EXPR_NIL:
    case EXPR_TRUE:
    case EXPR_FALSE:
    case EXPR_INT:
    case EXPR_FLOAT:
    case EXPR_STRING:
    case EXPR_FUNCTION: break;
    case EXPR_VAR:
        if (lib_class(a, e) >= 0) break;
        if (needed) mark_obs(obs, a->n_nodes, var_node(a, e->as.var.kind, e->as.var.idx), changed);
        break;
    case EXPR_VARARG:
        if (e->as.vararg.tab) {
            obs_expr(a, obs, e->as.vararg.tab, 0, 0, changed);
            if (needed) mark_av_sites_obs(a, obs, eval(a, e->as.vararg.tab), changed);
        } else if (needed && a->cur_fn >= 0) {
            mark_obs(obs, a->n_nodes, a->va_node[a->cur_fn], changed);
        }
        break;
    case EXPR_INDEX: {
        if (lib_class(a, e->as.index.table) >= 0) {
            obs_expr(a, obs, e->as.index.key, 1, 0, changed);
            break;
        }
        obs_expr(a, obs, e->as.index.table, 0, 0, changed);
        obs_expr(a, obs, e->as.index.key, 1, 0, changed);
        if (needed) {
            AV tv = eval(a, e->as.index.table);
            int kc = e->as.index.key->kind == EXPR_STRING
                         ? key_id(a, e->as.index.key->as.s.bytes, e->as.index.key->as.s.len)
                         : -1;
            for (int s = 0; s < a->ns; s++) {
                if (!bit(&tv, s)) continue;
                mark_obs(obs, a->n_nodes, a->sites[s].dyn, changed);
                if (kc >= 0) {
                    int fn = site_field_find(a, s, kc);
                    if (fn >= 0) mark_obs(obs, a->n_nodes, fn, changed);
                } else {
                    mark_obs(obs, a->n_nodes, a->sites[s].elems, changed);
                }
            }
        }
        break;
    }
    case EXPR_BINOP: {
        BinOp op = e->as.binop.op;
        if (op == BIN_AND || op == BIN_OR) {
            obs_expr(a, obs, e->as.binop.lhs, needed, 0, changed);
            obs_expr(a, obs, e->as.binop.rhs, needed, 0, changed);
            break;
        }
        AV lv = eval(a, e->as.binop.lhs), rv = eval(a, e->as.binop.rhs);
        int meta = has_tables(a, lv) || has_tables(a, rv) || ((lv.prim | rv.prim) & P_UNK);
        if (!meta && (op == BIN_DIV || op == BIN_POW || op >= BIN_EQ)) {
            obs_expr(a, obs, e->as.binop.lhs, 0, 0, changed);
            obs_expr(a, obs, e->as.binop.rhs, 0, 0, changed);
        } else if (!meta && (op == BIN_ADD || op == BIN_SUB || op == BIN_MUL)) {
            obs_expr(a, obs, e->as.binop.lhs, is_pure_float(a, rv) ? 0 : 1, 0, changed);
            obs_expr(a, obs, e->as.binop.rhs, is_pure_float(a, lv) ? 0 : 1, 0, changed);
        } else {
            obs_expr(a, obs, e->as.binop.lhs, 1, 0, changed);
            obs_expr(a, obs, e->as.binop.rhs, 1, 0, changed);
        }
        break;
    }
    case EXPR_UNOP:
        obs_expr(a, obs, e->as.unop.operand, e->as.unop.op == UN_NOT ? 0 : 1, 0, changed);
        break;
    case EXPR_TABLE: {
        int s = pm_get(&a->ctors, e);
        for (int i = 0; i < e->as.table_ctor.n_entries; i++) {
            const TableEntry *en = &e->as.table_ctor.entries[i];
            if (en->kind == TENT_POSITIONAL) {
                int to = s >= 0 ? (obs[a->sites[s].elems] | obs[a->sites[s].dyn]) : 1;
                obs_expr(a, obs, en->value, to, i + 1 == e->as.table_ctor.n_entries && is_multival_tail(en->value),
                         changed);
            } else if (en->key->kind == EXPR_STRING) {
                int to = 1;
                if (s >= 0) {
                    int fn = site_field_find(a, s, key_id(a, en->key->as.s.bytes, en->key->as.s.len));
                    to = obs[a->sites[s].dyn] | (fn >= 0 ? obs[fn] : 0);
                }
                obs_expr(a, obs, en->value, to, 0, changed);
            } else {
                obs_expr(a, obs, en->key, 1, 0, changed);
                int to = s >= 0 ? (obs[a->sites[s].elems] | obs[a->sites[s].dyn]) : 1;
                obs_expr(a, obs, en->value, to, 0, changed);
            }
        }
        break;
    }
    case EXPR_CALL: {
        int ci = pm_get(&a->call_map, e);
        int nargs = e->as.call.nargs;
        Expr *const *args = e->as.call.args;
        if (ci >= 0 && a->calls_to[ci].builtin >= 0) {
            int b = a->calls_to[ci].builtin;
            obs_expr(a, obs, e->as.call.callee, 0, 0, changed);
            int any_meta = 0;
            for (int i = 0; i < nargs; i++) {
                AV av = eval(a, args[i]);
                if (has_tables(a, av) || (av.prim & P_UNK)) any_meta = 1;
            }
            if (!any_meta && math_coerces_float(b)) {
                for (int i = 0; i < nargs; i++) obs_expr(a, obs, args[i], 0, 0, changed);
                break;
            }
            if (!any_meta && builtin_class(b) == BLT_LIB_MATH &&
                (name_is(b, "abs") || name_is(b, "min") || name_is(b, "max"))) {
                for (int i = 0; i < nargs; i++) obs_expr(a, obs, args[i], needed, 0, changed);
                break;
            }
            if (builtin_class(b) == BLT_LIB_STRING && name_is(b, "format") && nargs >= 1 &&
                args[0]->kind == EXPR_STRING) {
                obs_expr(a, obs, args[0], 0, 0, changed);
                for (int i = 1; i < nargs; i++) {
                    int mv = i + 1 == nargs && is_multival_tail(args[i]);
                    int flt = !mv && fmt_arg_is_float(args[0]->as.s.bytes, args[0]->as.s.len, i - 1);
                    obs_expr(a, obs, args[i], flt ? 0 : 1, mv, changed);
                }
                break;
            }
            if (builtin_class(b) == BLT_LIB_TABLE && name_is(b, "sort") && nargs >= 1) {
                obs_expr(a, obs, args[0], 0, 0, changed);
                if (nargs >= 2) {
                    obs_expr(a, obs, args[1], 0, 0, changed);
                    AV cv = eval(a, args[1]);
                    int cf = -1, ok = !(cv.prim & ~0u);
                    for (int s = 0; s < a->ns && ok; s++)
                        if (bit(&cv, s)) ok = 0;
                    for (int bl = 0; bl < a->nb && ok; bl++)
                        if (bit(&cv, blt_bit(a, bl))) ok = 0;
                    for (int f = 0; f < a->nf && ok; f++)
                        if (bit(&cv, fn_bit(a, f))) {
                            if (cf >= 0) ok = 0;
                            else cf = f;
                        }
                    int cobs = 1;
                    if (ok && cf >= 0 && !a->fesc[cf]) {
                        const LuaFunc *CF = a->pr->funcs.items[cf];
                        cobs = 0;
                        for (int p = 0; p < 2; p++)
                            cobs |= p < CF->n_params ? obs[a->local_base[cf + 1] + p]
                                                     : (CF->is_vararg ? obs[a->va_node[cf]] : 0);
                    }
                    if (cobs) mark_av_sites_obs(a, obs, eval(a, args[0]), changed);
                }
                for (int i = 2; i < nargs; i++) obs_expr(a, obs, args[i], 1, 0, changed);
                break;
            }
            for (int i = 0; i < nargs; i++) {
                obs_expr(a, obs, args[i], 1, i + 1 == nargs && is_multival_tail(args[i]), changed);
                mark_av_sites_obs(a, obs, eval(a, args[i]), changed);
            }
            break;
        }
        if (ci >= 0 && a->calls_to[ci].func >= 0) {
            int f = a->calls_to[ci].func;
            const LuaFunc *F = a->pr->funcs.items[f];
            obs_expr(a, obs, e->as.call.callee, 0, 0, changed);
            if (needed) {
                int lim = multi ? R : 0;
                for (int p = 0; p <= lim; p++) mark_obs(obs, a->n_nodes, a->ret_base[f] + p, changed);
            }
            for (int i = 0; i < nargs; i++) {
                if (i + 1 == nargs && is_multival_tail(args[i])) {
                    int ao = F->is_vararg ? obs[a->va_node[f]] : 0;
                    for (int p = i; p < F->n_params; p++) ao |= obs[a->local_base[f + 1] + p];
                    obs_expr(a, obs, args[i], ao, 1, changed);
                } else {
                    int ao = i < F->n_params ? obs[a->local_base[f + 1] + i]
                                             : (F->is_vararg ? obs[a->va_node[f]] : 0);
                    obs_expr(a, obs, args[i], ao, 0, changed);
                }
            }
            break;
        }
        obs_expr(a, obs, e->as.call.callee, 1, 0, changed);
        for (int i = 0; i < nargs; i++) {
            obs_expr(a, obs, args[i], 1, i + 1 == nargs && is_multival_tail(args[i]), changed);
            mark_av_sites_obs(a, obs, eval(a, args[i]), changed);
        }
        break;
    }
    case EXPR_METHOD_CALL: {
        int ci = pm_get(&a->call_map, e);
        int nargs = e->as.method_call.nargs;
        Expr *const *args = e->as.method_call.args;
        if (ci >= 0 && a->calls_to[ci].func >= 0) {
            int f = a->calls_to[ci].func;
            const LuaFunc *F = a->pr->funcs.items[f];
            if (needed) {
                int lim = multi ? R : 0;
                for (int p = 0; p <= lim; p++) mark_obs(obs, a->n_nodes, a->ret_base[f] + p, changed);
            }
            int ro = F->n_params > 0 ? obs[a->local_base[f + 1] + 0] : (F->is_vararg ? obs[a->va_node[f]] : 0);
            obs_expr(a, obs, e->as.method_call.recv, ro, 0, changed);
            for (int i = 0; i < nargs; i++) {
                int pi = i + 1;
                if (i + 1 == nargs && is_multival_tail(args[i])) {
                    int ao = F->is_vararg ? obs[a->va_node[f]] : 0;
                    for (int p = pi; p < F->n_params; p++) ao |= obs[a->local_base[f + 1] + p];
                    obs_expr(a, obs, args[i], ao, 1, changed);
                } else {
                    int ao = pi < F->n_params ? obs[a->local_base[f + 1] + pi]
                                              : (F->is_vararg ? obs[a->va_node[f]] : 0);
                    obs_expr(a, obs, args[i], ao, 0, changed);
                }
            }
            break;
        }
        obs_expr(a, obs, e->as.method_call.recv, 1, 0, changed);
        mark_av_sites_obs(a, obs, eval(a, e->as.method_call.recv), changed);
        for (int i = 0; i < nargs; i++) {
            obs_expr(a, obs, args[i], 1, i + 1 == nargs && is_multival_tail(args[i]), changed);
            mark_av_sites_obs(a, obs, eval(a, args[i]), changed);
        }
        break;
    }
    }
}

static void obs_block(A *a, unsigned char *obs, const Block *b, int *changed);

static void obs_stmt(A *a, unsigned char *obs, const Stmt *s, int *changed) {
    switch (s->kind) {
    case STMT_LOCAL: {
        int n = s->as.local.n_names;
        int *to = xcalloc((size_t)n + 1, sizeof(int));
        for (int i = 0; i < n; i++) to[i] = obs[a->local_base[a->cur_fn + 1] + s->as.local.local_idxs[i]];
        obs_expr_list(a, obs, s->as.local.values, s->as.local.n_values, to, n, changed);
        free(to);
        break;
    }
    case STMT_ASSIGN: {
        int n = s->as.assign.n_targets;
        int *to = xcalloc((size_t)n + 1, sizeof(int));
        for (int i = 0; i < n; i++) {
            const AssignTarget *t = &s->as.assign.targets[i];
            if (t->kind == TGT_VAR) {
                to[i] = obs[var_node(a, t->as.var.kind, t->as.var.idx)];
            } else {
                obs_expr(a, obs, t->as.index.table, 0, 0, changed);
                obs_expr(a, obs, t->as.index.key, 1, 0, changed);
                AV tv = eval(a, t->as.index.table);
                int o = (tv.prim & P_UNK) != 0;
                int kc = t->as.index.key->kind == EXPR_STRING
                             ? key_id(a, t->as.index.key->as.s.bytes, t->as.index.key->as.s.len)
                             : -1;
                for (int si = 0; si < a->ns && !o; si++) {
                    if (!bit(&tv, si)) continue;
                    o |= obs[a->sites[si].dyn];
                    if (kc >= 0) {
                        int fn = site_field_find(a, si, kc);
                        if (fn >= 0) o |= obs[fn];
                    } else {
                        o |= obs[a->sites[si].elems];
                    }
                }
                to[i] = o;
            }
        }
        obs_expr_list(a, obs, s->as.assign.values, s->as.assign.n_values, to, n, changed);
        free(to);
        break;
    }
    case STMT_GLOBAL: {
        int n = s->as.global_decl.n_names;
        int *to = xcalloc((size_t)n + 1, sizeof(int));
        for (int i = 0; i < n; i++) to[i] = obs[a->glob_base + s->as.global_decl.global_idxs[i]];
        obs_expr_list(a, obs, s->as.global_decl.values, s->as.global_decl.n_values, to, n, changed);
        free(to);
        break;
    }
    case STMT_RETURN: {
        int n = s->as.return_stmt.n_values;
        int *to = xcalloc((size_t)n + 1, sizeof(int));
        for (int i = 0; i < n; i++)
            to[i] = a->cur_fn >= 0 ? obs[a->ret_base[a->cur_fn] + (i < R ? i : R)] : 1;
        obs_expr_list(a, obs, s->as.return_stmt.values, n, to, n, changed);
        free(to);
        break;
    }
    case STMT_EXPR: obs_expr(a, obs, s->as.expr_stmt.expr, 0, 0, changed); break;
    case STMT_DO: obs_block(a, obs, &s->as.do_stmt.body, changed); break;
    case STMT_IF:
        for (size_t i = 0; i < s->as.if_stmt.narms; i++) {
            obs_expr(a, obs, s->as.if_stmt.arms[i].cond, 0, 0, changed);
            obs_block(a, obs, &s->as.if_stmt.arms[i].body, changed);
        }
        if (s->as.if_stmt.has_else) obs_block(a, obs, &s->as.if_stmt.else_body, changed);
        break;
    case STMT_WHILE:
        obs_expr(a, obs, s->as.while_stmt.cond, 0, 0, changed);
        obs_block(a, obs, &s->as.while_stmt.body, changed);
        break;
    case STMT_REPEAT:
        obs_block(a, obs, &s->as.repeat.body, changed);
        obs_expr(a, obs, s->as.repeat.cond, 0, 0, changed);
        break;
    case STMT_FOR_NUM:
        obs_expr(a, obs, s->as.for_num.start, 1, 0, changed);
        obs_expr(a, obs, s->as.for_num.stop, 1, 0, changed);
        if (s->as.for_num.step) obs_expr(a, obs, s->as.for_num.step, 1, 0, changed);
        obs_block(a, obs, &s->as.for_num.body, changed);
        break;
    case STMT_FOR_GEN:
        for (int i = 0; i < s->as.for_gen.n_exprs; i++) {
            obs_expr(a, obs, s->as.for_gen.exprs[i], 1,
                     i + 1 == s->as.for_gen.n_exprs && is_multival_tail(s->as.for_gen.exprs[i]), changed);
            mark_av_sites_obs(a, obs, eval(a, s->as.for_gen.exprs[i]), changed);
        }
        obs_block(a, obs, &s->as.for_gen.body, changed);
        break;
    default: break;
    }
}

static void obs_block(A *a, unsigned char *obs, const Block *b, int *changed) {
    for (size_t i = 0; i < b->count; i++) {
        obs_stmt(a, obs, b->items[i], changed);
        arena_reset(a);
    }
}

static void compute_array_promotes(A *a) {
    a->site_promote_f = xcalloc((size_t)a->ns + 1, 1);
    if (!a->ns) return;
    unsigned char *obs = xcalloc((size_t)a->n_nodes + 1, 1);
    int changed = 0;
    mark_obs(obs, a->n_nodes, a->err_node, &changed);
    mark_obs(obs, a->n_nodes, a->sink, &changed);
    for (int s = 0; s < a->ns; s++) {
        if (!a->sites[s].escaped) continue;
        mark_obs(obs, a->n_nodes, a->sites[s].elems, &changed);
        mark_obs(obs, a->n_nodes, a->sites[s].dyn, &changed);
        for (int i = 0; i < a->sites[s].n_fields; i++) mark_obs(obs, a->n_nodes, a->sites[s].fields[i].node, &changed);
    }
    for (int f = 0; f < a->nf; f++)
        if (a->fesc[f])
            for (int p = 0; p <= R; p++) mark_obs(obs, a->n_nodes, a->ret_base[f] + p, &changed);
    for (int round = 0; round < MAX_ROUNDS; round++) {
        changed = 0;
        a->cur_fn = -1;
        obs_block(a, obs, &a->pr->main_body, &changed);
        for (int f = 0; f < a->nf; f++) {
            a->cur_fn = f;
            obs_block(a, obs, &a->pr->funcs.items[f]->body, &changed);
        }
        if (!changed) break;
        if (round + 1 == MAX_ROUNDS) {
            free(obs);
            return;
        }
    }
    for (int s = 0; s < a->ns; s++) {
        const Site *st = &a->sites[s];
        if (st->escaped || st->dynstr || st->expr->kind != EXPR_TABLE) continue;
        AV m = node(a, st->meta);
        if (has_tables(a, m) || (m.prim & P_UNK)) continue;
        AV el = node(a, st->elems);
        AV dy = node(a, st->dyn);
        if ((dy.prim & ~P_NIL) || av_has_bits(a, dy)) continue;
        if (av_has_bits(a, el)) continue;
        if ((el.prim & ~P_NIL) != P_NUM) continue;
        if (el.inexact) continue;
        if (obs[st->elems] || obs[st->dyn]) continue;
        a->site_promote_f[s] = 1;
    }
    free(obs);
}

/* ----- sealed slim $LuaRecord layouts (design note 29, Step 4.3) -----
 * A layout whose instances never escape, never gain extra/dynamic/array keys,
 * never expose a metatable at runtime (no __eq/__tostring/__len/__newindex/...),
 * and are only ever consumed by statically resolved field accesses, type(),
 * ==/~=/rawequal, truthiness, or user calls can be emitted as a slim subtype
 * of $LuaRecord containing only its payload fields (no $LuaTable header, no
 * $TArr of $LMark, no $g_next_table_id, no $setmeta_new). */
typedef struct {
    A *a;
    unsigned char *sealed;
    const unsigned char *has_eq;
} SealAudit;

static void unseal_av(A *a, unsigned char *sealed, AV v) {
    for (int s = 0; s < a->ns; s++) {
        if (!bit(&v, s)) continue;
        int l = a->site_layout[s];
        if (l >= 0) sealed[l] = 0;
    }
}

static void audit_index_table(SealAudit *sa, const Expr *tab, const Expr *key) {
    A *a = sa->a;
    AV tv = eval(a, tab);
    if (key->kind != EXPR_STRING) {
        unseal_av(a, sa->sealed, tv);
        return;
    }
    int ls[4], n = 0, overflow = 0;
    for (int s = 0; s < a->ns; s++) {
        if (!bit(&tv, s)) continue;
        int l = a->site_layout[s];
        if (l < 0) continue;
        if (layout_slot(&a->layouts[l], key->as.s.bytes, key->as.s.len) < 0) {
            sa->sealed[l] = 0;
            continue;
        }
        int dup = 0;
        for (int i = 0; i < n; i++) dup |= ls[i] == l;
        if (!dup) {
            if (n == 4) overflow = 1;
            else ls[n++] = l;
        }
    }
    if (overflow) unseal_av(a, sa->sealed, tv);
}

static void seal_audit_expr(const Expr *e, void *ctx) {
    SealAudit *sa = ctx;
    A *a = sa->a;
    if (!e) return;
    switch (e->kind) {
    case EXPR_INDEX:
        unseal_av(a, sa->sealed, eval(a, e->as.index.key));
        if (lib_class(a, e->as.index.table) < 0) audit_index_table(sa, e->as.index.table, e->as.index.key);
        break;
    case EXPR_TABLE:
        for (int i = 0; i < e->as.table_ctor.n_entries; i++)
            if (e->as.table_ctor.entries[i].key) unseal_av(a, sa->sealed, eval(a, e->as.table_ctor.entries[i].key));
        break;
    case EXPR_BINOP:
        if (e->as.binop.op == BIN_EQ || e->as.binop.op == BIN_NEQ) {
            AV lv = eval(a, e->as.binop.lhs), rv = eval(a, e->as.binop.rhs);
            for (int s = 0; s < a->ns; s++) {
                int l = a->site_layout[s];
                if (l >= 0 && sa->has_eq[l] && (bit(&lv, s) || bit(&rv, s))) sa->sealed[l] = 0;
            }
        } else if (e->as.binop.op != BIN_AND && e->as.binop.op != BIN_OR) {
            int mv = pm_get(&a->mm_map, e);
            int mf = mv >= 0 ? (mv >> 2) : -1;
            int pinned = !a->c->check && mf >= 0 && a->c->clo_once && a->c->clo_once[mf] &&
                         !a->pr->funcs.items[mf]->is_vararg;
            if (!pinned) {
                unseal_av(a, sa->sealed, eval(a, e->as.binop.lhs));
                unseal_av(a, sa->sealed, eval(a, e->as.binop.rhs));
            }
        }
        break;
    case EXPR_UNOP:
        if (e->as.unop.op != UN_NOT) {
            int mv = pm_get(&a->mm_map, e);
            int mf = mv >= 0 ? (mv >> 2) : -1;
            int pinned = !a->c->check && mf >= 0 && a->c->clo_once && a->c->clo_once[mf] &&
                         !a->pr->funcs.items[mf]->is_vararg;
            if (!pinned) unseal_av(a, sa->sealed, eval(a, e->as.unop.operand));
        }
        break;
    case EXPR_CALL: {
        unseal_av(a, sa->sealed, eval(a, e->as.call.callee));
        int fb = frozen_builtin_of(a->c, e->as.call.callee);
        /* Birth `setmetatable({...}, mt)` handled by emit_setmeta_new. */
        if (fb >= 0 && builtin_class(fb) == BLT_TOPLEVEL && strcmp(builtin_name(fb), "setmetatable") == 0 &&
            e->as.call.nargs == 2 && e->as.call.args[0]->kind == EXPR_TABLE && !is_multival_tail(e->as.call.args[1])) {
            AV mv = eval(a, e->as.call.args[1]);
            unseal_av(a, sa->sealed, mv); /* metatable itself must stay $LuaTable */
            int mt_ok = !(mv.prim & ~P_NIL);
            for (int k = a->ns; k < a->ns + a->nf + a->nb && mt_ok; k++)
                if (bit(&mv, k)) mt_ok = 0;
            if (!mt_ok) unseal_av(a, sa->sealed, eval(a, e->as.call.args[0]));
            break;
        }
        int ci = pm_get(&a->call_map, e);
        int b = ci >= 0 ? a->calls_to[ci].builtin : -1;
        int f = ci >= 0 ? a->calls_to[ci].func : -1;
        if (b < 0 && f < 0) b = fb;
        int args_ok = 0;
        if (f >= 0 && !a->pr->funcs.items[f]->is_vararg) {
            args_ok = 1;
        } else if (b >= 0 && builtin_class(b) == BLT_TOPLEVEL) {
            const char *bn = builtin_name(b);
            if (strcmp(bn, "type") == 0 || strcmp(bn, "rawequal") == 0 || strcmp(bn, "select") == 0) args_ok = 1;
        }
        if (!args_ok) {
            for (size_t i = 0; i < e->as.call.nargs; i++) unseal_av(a, sa->sealed, eval(a, e->as.call.args[i]));
        }
        break;
    }
    case EXPR_METHOD_CALL: {
        unseal_av(a, sa->sealed, eval(a, e->as.method_call.recv));
        int ci = pm_get(&a->call_map, e);
        int f = ci >= 0 ? a->calls_to[ci].func : -1;
        if (f < 0 || a->pr->funcs.items[f]->is_vararg) {
            for (size_t i = 0; i < e->as.method_call.nargs; i++)
                unseal_av(a, sa->sealed, eval(a, e->as.method_call.args[i]));
        }
        break;
    }
    default: break;
    }
    if (e->kind != EXPR_FUNCTION) for_each_subexpr(e, seal_audit_expr, ctx);
}

static void seal_audit_stmt(const Stmt *s, void *ctx) {
    SealAudit *sa = ctx;
    A *a = sa->a;
    switch (s->kind) {
    case STMT_ASSIGN:
        for (int i = 0; i < s->as.assign.n_targets; i++) {
            const AssignTarget *t = &s->as.assign.targets[i];
            if (t->kind == TGT_INDEX) {
                unseal_av(a, sa->sealed, eval(a, t->as.index.key));
                if (lib_class(a, t->as.index.table) < 0) audit_index_table(sa, t->as.index.table, t->as.index.key);
            }
        }
        break;
    case STMT_LOCAL:
        if (s->as.local.attribs) {
            for (int i = 0; i < s->as.local.n_names; i++)
                if (s->as.local.attribs[i] == 2 && i < s->as.local.n_values)
                    unseal_av(a, sa->sealed, eval(a, s->as.local.values[i]));
        }
        break;
    case STMT_FOR_NUM:
        unseal_av(a, sa->sealed, eval(a, s->as.for_num.start));
        unseal_av(a, sa->sealed, eval(a, s->as.for_num.stop));
        if (s->as.for_num.step) unseal_av(a, sa->sealed, eval(a, s->as.for_num.step));
        break;
    case STMT_FOR_GEN:
        for (int i = 0; i < s->as.for_gen.n_exprs; i++) unseal_av(a, sa->sealed, eval(a, s->as.for_gen.exprs[i]));
        break;
    default: break;
    }
    for_each_own_expr(s, seal_audit_expr, ctx);
}

static void unseal_meta_chain(A *a, unsigned char *sealed, AV m, int k_idx, int k_ni, int depth) {
    if (depth > 8) return;
    unseal_av(a, sealed, m);
    for (int j = 0; j < a->ns; j++) {
        if (!bit(&m, j)) continue;
        for (int f = 0; f < a->sites[j].n_fields; f++) {
            int fk = a->sites[j].fields[f].key;
            if (fk == k_idx || fk == k_ni) {
                AV h = node(a, a->sites[j].fields[f].node);
                unseal_av(a, sealed, h);
                for (int k = 0; k < a->ns; k++)
                    if (bit(&h, k)) unseal_meta_chain(a, sealed, node(a, a->sites[k].meta), k_idx, k_ni, depth + 1);
            }
        }
    }
}

static void compute_sealed_layouts(A *a) {
    if (a->n_layouts == 0 || a->debug_meta) return;
    unsigned char *sealed = xmalloc((size_t)a->n_layouts);
    unsigned char *has_eq = xcalloc((size_t)a->n_layouts, 1);
    memset(sealed, 1, (size_t)a->n_layouts);

    int k_idx = key_id(a, "__index", 7);
    int k_ni = key_id(a, "__newindex", 10);
    int k_mt = key_id(a, "__metatable", 11);
    int k_eq = key_id(a, "__eq", 4);

    /* Any table used as a metatable or as an __index / __newindex target of
     * any site (including non-layout tables like `{}`) must remain $LuaTable
     * so runtime index/newindex chains can traverse it. */
    for (int s = 0; s < a->ns; s++) unseal_meta_chain(a, sealed, node(a, a->sites[s].meta), k_idx, k_ni, 0);

    for (int s = 0; s < a->ns; s++) {
        int l = a->site_layout[s];
        if (l < 0 || !sealed[l]) continue;
        const Site *st = &a->sites[s];
        const LayoutDesc *d = &a->layouts[l];
        if (st->escaped || st->dynstr || st->expr->kind != EXPR_TABLE) {
            sealed[l] = 0;
            continue;
        }
        AV dy = node(a, st->dyn), el = node(a, st->elems);
        if (dy.prim || av_has_bits(a, dy) || el.prim || av_has_bits(a, el)) {
            sealed[l] = 0;
            continue;
        }
        /* Constructor must contain ONLY the layout's keys (no extra/positional entries). */
        if (st->expr->as.table_ctor.n_entries != d->n) {
            sealed[l] = 0;
            continue;
        }
        for (int i = 0; i < st->expr->as.table_ctor.n_entries && sealed[l]; i++) {
            const TableEntry *en = &st->expr->as.table_ctor.entries[i];
            if (en->kind == TENT_POSITIONAL || !en->key || en->key->kind != EXPR_STRING ||
                layout_slot(d, en->key->as.s.bytes, en->key->as.s.len) < 0)
                sealed[l] = 0;
        }
        /* No non-layout fields ever written to this site. */
        for (int f = 0; f < st->n_fields && sealed[l]; f++) {
            const Key *k = &a->keys[st->fields[f].key];
            if (layout_slot(d, k->s, k->n) >= 0) continue;
            AV fv = node(a, st->fields[f].node);
            if ((fv.prim & ~P_NIL) || av_has_bits(a, fv)) sealed[l] = 0;
        }
        /* Metatable checks. */
        AV m = node(a, st->meta);
        if ((m.prim & ~P_NIL) || av_has_bits(a, m)) {
            if (!st->born_meta || (m.prim & P_UNK)) {
                sealed[l] = 0;
                continue;
            }
            for (int j = 0; j < a->ns + a->nf + a->nb && sealed[l]; j++) {
                if (!bit(&m, j)) continue;
                if (j >= a->ns || a->sites[j].escaped || a->sites[j].dynstr) {
                    sealed[l] = 0;
                    break;
                }
                if (a->site_layout[j] >= 0) sealed[a->site_layout[j]] = 0;
                AV mdy = node(a, a->sites[j].dyn);
                if ((mdy.prim & ~P_NIL) || av_has_bits(a, mdy)) {
                    sealed[l] = 0;
                    break;
                }
                for (int f = 0; f < a->sites[j].n_fields && sealed[l]; f++) {
                    int fk = a->sites[j].fields[f].key;
                    AV mv = node(a, a->sites[j].fields[f].node);
                    if (!((mv.prim & ~P_NIL) || av_has_bits(a, mv))) continue;
                    if (fk == k_ni || fk == k_mt) sealed[l] = 0;
                    else if (fk == k_eq) has_eq[l] = 1;
                }
            }
        }
    }

    SealAudit sa = {a, sealed, has_eq};
    int saved = a->cur_fn;
    a->cur_fn = -1;
    walk_stmts(&a->pr->main_body, seal_audit_stmt, &sa);
    arena_reset(a);
    for (int f = 0; f < a->nf; f++) {
        a->cur_fn = f;
        walk_stmts(&a->pr->funcs.items[f]->body, seal_audit_stmt, &sa);
        arena_reset(a);
    }
    a->cur_fn = saved;

    for (int l = 0; l < a->n_layouts; l++) a->layouts[l].sealed = sealed[l];
    free(has_eq);
    free(sealed);
}

void layout_analyze(CG *c, int closed, const TreeShakeEscape *esc) {
    const ParseResult *pr = c->pr;
    Layouts *L = xcalloc(1, sizeof(Layouts));
    c->lay = L;
    if (!c->frozen_lib) {
        snprintf(L->why_not, sizeof L->why_not, "-O0 specializes nothing");
        return;
    }
    if (!closed) {
        if (esc && esc->name[0])
            snprintf(L->why_not, sizeof L->why_not, "`%s` at line %d reaches values by name, so every table escapes",
                     esc->name, esc->line);
        else snprintf(L->why_not, sizeof L->why_not, "the program isn't globally closed, so every table escapes");
        return;
    }
    A *ap = &L->a;
    *ap = (A){.c = c, .pr = pr, .nf = (int)pr->funcs.count, .nb = builtin_count(), .cur_fn = -1};
    walk_stmts(&pr->main_body, collect_stmt, ap);
    for (int f = 0; f < ap->nf; f++) walk_stmts(&pr->funcs.items[f]->body, collect_stmt, ap);
    if (ap->debug_meta) {
        snprintf(L->why_not, sizeof L->why_not, "`debug` can change the metatables of strings and numbers");
        return;
    }
    ap->words = (ap->ns + ap->nf + ap->nb + 63) / 64 + 1;

    ap->local_base = xcalloc((size_t)ap->nf + 1, sizeof(int));
    ap->local_base[0] = ap->n_nodes;
    for (int i = 0; i < pr->main_n_locals; i++) new_node(ap);
    for (int f = 0; f < ap->nf; f++) {
        ap->local_base[f + 1] = ap->n_nodes;
        for (int i = 0; i < pr->funcs.items[f]->n_locals; i++) new_node(ap);
    }
    ap->glob_base = ap->n_nodes;
    for (size_t g = 0; g < pr->globals.count; g++) {
        int n = new_node(ap);
        const GlobalDecl *gd = &pr->globals.items[g];
        ap->nodes[n].prim = gd->name_len == 8 && memcmp(gd->name, "_VERSION", 8) == 0 ? P_STR : P_NIL;
    }
    ap->blt_base = ap->n_nodes;
    for (int b = 0; b < ap->nb; b++) {
        int n = new_node(ap);
        set_bit(&ap->nodes[n], blt_bit(ap, b));
    }
    ap->err_node = new_node(ap);
    ap->sink = new_node(ap);
    ap->nodes[ap->sink].prim = P_UNK;
    ap->ret_base = xcalloc((size_t)ap->nf + 1, sizeof(int));
    ap->va_node = xcalloc((size_t)ap->nf + 1, sizeof(int));
    ap->fesc = xcalloc((size_t)ap->nf + 1, sizeof(int));
    ap->fcalled = xcalloc((size_t)ap->nf + 1, 1);
    for (int f = 0; f < ap->nf; f++) {
        ap->ret_base[f] = ap->n_nodes;
        for (int p = 0; p <= R; p++) new_node(ap);
        ap->va_node[f] = new_node(ap);
    }
    for (int s = 0; s < ap->ns; s++) {
        ap->sites[s].elems = new_node(ap);
        ap->sites[s].dyn = new_node(ap);
        ap->sites[s].keys = new_node(ap);
        ap->sites[s].meta = new_node(ap);
        /* no metatable until setmetatable, unless built inside its call */
        if (!ap->sites[s].born_meta) join_prim(ap, ap->sites[s].meta, P_NIL);
        /* the constructor's own constant string keys come first */
        const Expr *e = ap->sites[s].expr;
        if (e->kind == EXPR_TABLE)
            for (int i = 0; i < e->as.table_ctor.n_entries; i++) {
                const TableEntry *en = &e->as.table_ctor.entries[i];
                if (en->kind == TENT_KEY_EXPR && en->key->kind == EXPR_STRING)
                    site_field(ap, s, key_id(ap, en->key->as.s.bytes, en->key->as.s.len));
            }
        ap->sites[s].ctor_keys = ap->sites[s].n_fields;
    }
    find_init_phases(ap);
    find_reassigned(ap);
    for (int rounds = 0;; rounds++) {
        ap->changed = 0;
        walk_body(ap, -1, &pr->main_body);
        for (int f = 0; f < ap->nf; f++) walk_body(ap, f, &pr->funcs.items[f]->body);
        settle_escapes(ap);
        arena_reset(ap);
        if (!ap->changed) break;
        if (rounds == MAX_ROUNDS) { /* not a fixpoint: nothing it says holds */
            snprintf(L->why_not, sizeof L->why_not, "the analysis didn't settle within %d rounds", MAX_ROUNDS);
            return;
        }
    }
    compute_layouts(ap);
    prove_reads(ap);
    compute_array_promotes(ap);
    compute_sealed_layouts(ap);
    L->analyzed = 1;
}

void layout_dump(CG *c) {
    WatBuilder *w = codegen_layouts.out;
    Layouts *L = c->lay;
    if (!w || !L) return;
    const ParseResult *pr = c->pr;
    wat_appendf(w, "lua2wasm --dump-layouts: %s\n", codegen_layouts.path ? codegen_layouts.path : "input");
    if (!L->analyzed) {
        wat_appendf(w, "not analyzed: %s\n", L->why_not);
        return;
    }
    A *ap = &L->a;
    report(ap, w);
    for (int f = 0; f < ap->nf; f++) {
        const LuaFunc *F = pr->funcs.items[f];
        wat_appendf(w, "function %d(", F->line);
        for (int p = 0; p < F->n_params; p++) {
            const SlotDecl *d = F->decls ? &F->decls[p] : NULL;
            wat_appendf(w, "%s%.*s: ", p ? ", " : "", d ? (int)d->len : 1, d ? d->name : "?");
            put_type(ap, w, node(ap, ap->local_base[f + 1] + p), 0, NULL);
        }
        if (F->is_vararg) {
            wat_append(w, F->n_params ? ", ...: " : "...: ");
            put_type(ap, w, node(ap, ap->va_node[f]), 0, NULL);
        }
        wat_append(w, ") -> ");
        put_type(ap, w, node(ap, ap->ret_base[f]), 0, NULL);
        if (ap->fesc[f]) wat_append(w, " (escapes)");
        wat_append(w, "\n");
        arena_reset(ap);
    }
    CallsWalk cw = {.a = ap, .w = w};
    ap->cur_fn = -1;
    walk_stmts(&pr->main_body, calls_stmt, &cw);
    arena_reset(ap);
    for (int f = 0; f < ap->nf; f++) {
        ap->cur_fn = f;
        walk_stmts(&pr->funcs.items[f]->body, calls_stmt, &cw);
        arena_reset(ap);
    }
}

/* ----- what codegen asks ----- */

int layout_of_ctor(const CG *c, const Expr *ctor) {
    const Layouts *L = c->lay;
    if (!L || !L->analyzed) return -1;
    int s = pm_get(&L->a.ctors, ctor);
    return s < 0 ? -1 : L->a.site_layout[s];
}

int layout_is_smap_ctor(const CG *c, const Expr *ctor) {
    const Layouts *L = c->lay;
    if (!L || !L->analyzed || !ctor || ctor->as.table_ctor.n_entries != 0) return 0;
    int s = pm_get(&L->a.ctors, ctor);
    if (s < 0) return 0;
    const Site *st = &L->a.sites[s];
    return st->dynstr && st->n_fields == 0;
}

int layout_read(const CG *c, const Expr *e, int *lay, int *slot) {
    const Layouts *L = c->lay;
    if (!L || !L->analyzed || e->kind != EXPR_INDEX) return -1;
    int i = pm_get(&L->a.read_map, e);
    if (i < 0) return -1;
    if (lay) *lay = L->a.reads[i].layout;
    if (slot) *slot = L->a.reads[i].slot;
    return (int)L->a.reads[i].kind;
}

int layout_read_mixed(const CG *c, const Expr *e, int *int_line, int *float_line) {
    const Layouts *L = c->lay;
    if (!L || !L->analyzed || e->kind != EXPR_INDEX) return 0;
    int i = pm_get(&L->a.read_map, e);
    if (i < 0 || L->a.reads[i].kind != LK_NUM) return 0;
    *int_line = L->a.reads[i].int_line;
    *float_line = L->a.reads[i].float_line;
    return 1;
}

int layout_call_target(const CG *c, const Expr *call, int *maybe_nil) {
    const Layouts *L = c->lay;
    if (!L || !L->analyzed) return -1;
    int i = pm_get(&L->a.call_map, call);
    if (i < 0 || L->a.calls_to[i].func < 0) return -1;
    if (maybe_nil) *maybe_nil = L->a.calls_to[i].maybe_nil;
    return L->a.calls_to[i].func;
}

/* The tables `t` can be, as allocation sites, in the current function (an
 * AV with only site bits and maybe nil); 0 when it may be anything else. */
static int tables_only(const CG *c, const Expr *t, AV *out) {
    Layouts *L = c->lay;
    if (!L || !L->analyzed) return 0;
    A *a = &L->a;
    int saved = a->cur_fn;
    a->cur_fn = c->cur_func_idx;
    AV v = copy(a, eval(a, t));
    a->cur_fn = saved;
    if (v.prim & ~P_NIL) return 0;
    for (int i = a->ns; i < a->ns + a->nf + a->nb; i++)
        if (bit(&v, i)) return 0;
    *out = v;
    return 1;
}

int layout_elems_numeric(const CG *c, const Expr *t) {
    AV v;
    if (!tables_only(c, t, &v)) return 0;
    A *a = &c->lay->a;
    int any_float = 0, any_int = 0, any = 0;
    for (int s = 0; s < a->ns; s++) {
        if (!bit(&v, s)) continue;
        if (a->sites[s].escaped) return 0;
        AV el = node(a, a->sites[s].elems);
        if ((el.prim & ~(P_NUM | P_NIL)) || has_tables(a, el)) return 0;
        for (int i = a->ns; i < a->ns + a->nf + a->nb; i++)
            if (bit(&el, i)) return 0;
        any_float |= (el.prim & P_FLOAT) != 0;
        any_int |= (el.prim & P_INT) != 0;
        any = 1;
    }
    arena_reset(a);
    return !any ? 0 : any_float ? 1
                  : any_int     ? 2
                                : 0;
}

int layout_local_num(const CG *c, int slot) {
    const Layouts *L = c->lay;
    int fn = c->cur_func_idx;
    if (!L || !L->analyzed || fn < -1 || fn >= L->a.nf) return 0;
    const A *a = &L->a;
    int n = fn >= 0 ? a->pr->funcs.items[fn]->n_locals : a->pr->main_n_locals;
    if (slot < 0 || slot >= n) return 0;
    unsigned p = a->nodes[a->local_base[fn + 1] + slot].prim;
    return (p & P_FLOAT) ? 1 : (p & P_INT) ? 2
                                           : 0;
}

int layout_may_alias(const CG *c, const Expr *t1, const Expr *t2) {
    AV v1, v2;
    if (!tables_only(c, t1, &v1)) return 1;
    AV keep = v1; /* tables_only's next eval may reuse the arena: copy the bits first */
    int n = c->lay->a.ns;
    unsigned char *bits = xcalloc((size_t)n + 1, 1);
    for (int s = 0; s < n; s++) bits[s] = (unsigned char)bit(&keep, s);
    int alias = 1;
    if (tables_only(c, t2, &v2)) {
        alias = 0;
        for (int s = 0; s < n && !alias; s++) alias = bits[s] && bit(&v2, s);
    }
    free(bits);
    arena_reset(&c->lay->a);
    return alias;
}

int layout_call_raw(const CG *c, const Expr *call) {
    const Layouts *L = c->lay;
    if (!L || !L->analyzed) return 0;
    int i = pm_get(&L->a.call_map, call);
    return i >= 0 && L->a.calls_to[i].func >= 0 && !L->a.calls_to[i].maybe_nil && L->a.calls_to[i].raw;
}

int layout_metamethod(const CG *c, const Expr *e, int *table_rhs, int *nilable) {
    const Layouts *L = c->lay;
    if (!L || !L->analyzed) return -1;
    int v = pm_get(&L->a.mm_map, e);
    if (v < 0) return -1;
    if (table_rhs) *table_rhs = v & 1;
    if (nilable) *nilable = (v >> 1) & 1;
    return v >> 2;
}

int layout_never_number(const CG *c, int fn, int slot) {
    const Layouts *L = c->lay;
    if (!L || !L->analyzed || fn < -1 || fn >= L->a.nf) return 0;
    const A *a = &L->a;
    int n = (fn >= 0 ? a->pr->funcs.items[fn]->n_locals : a->pr->main_n_locals);
    if (slot < 0 || slot >= n) return 0;
    AV v = a->nodes[a->local_base[fn + 1] + slot];
    return !(v.prim & (P_NUM | P_UNK | P_STR)); /* a string converts in arithmetic */
}

int layout_len_raw(const CG *c, const Expr *e) {
    const Layouts *L = c->lay;
    return L && L->analyzed && pm_get(&L->a.len_map, e) > 0;
}

int layout_ctor_promote_float(const CG *c, const Expr *ctor) {
    const Layouts *L = c->lay;
    if (!L || !L->analyzed || !L->a.site_promote_f) return 0;
    int s = pm_get(&L->a.ctors, ctor);
    return s >= 0 && L->a.site_promote_f[s];
}

int layout_array_promote_float(const CG *c, const Expr *tab) {
    const Layouts *L = c->lay;
    if (!L || !L->analyzed || !L->a.site_promote_f) return 0;
    AV v;
    if (!tables_only(c, tab, &v)) return 0;
    A *a = &c->lay->a;
    int any = 0, ok = 1;
    for (int s = 0; s < a->ns; s++) {
        if (!bit(&v, s)) continue;
        any = 1;
        if (!a->site_promote_f[s]) {
            ok = 0;
            break;
        }
    }
    arena_reset(a);
    return any && ok;
}

int layout_elems_dense(const CG *c, const Expr *t) {
    AV v;
    if (!tables_only(c, t, &v)) return 0;
    A *a = &c->lay->a;
    int any = 0, any_float = 0, any_int = 0, any_unprom_int = 0, any_nil_store = 0;
    for (int s = 0; s < a->ns; s++) {
        if (!bit(&v, s)) continue;
        const Site *st = &a->sites[s];
        if (st->escaped) {
            arena_reset(a);
            return 0;
        }
        AV el = node(a, st->elems);
        if ((el.prim & ~(P_NUM | P_NIL)) || av_has_bits(a, el)) {
            arena_reset(a);
            return 0;
        }
        int pf = a->site_promote_f && a->site_promote_f[s];
        any_float |= (el.prim & P_FLOAT) != 0 || pf;
        any_int |= (el.prim & P_INT) != 0 && !pf;
        if ((el.prim & P_INT) && !pf) any_unprom_int = 1;
        if (st->has_nil_store) any_nil_store = 1;
        any = 1;
    }
    arena_reset(a);
    if (!any) return 0;
    if (any_nil_store) return (any_int && !any_float) ? 4 : 0;
    if (any_float && !any_unprom_int) return 1;
    if (any_int && !any_float) return 2;
    if (any_float && any_unprom_int) return 3;
    return 0;
}

int layout_elems_float_only(const CG *c, const Expr *t) {
    AV v;
    if (!tables_only(c, t, &v)) return 0;
    A *a = &c->lay->a;
    int any = 0, ok = 1;
    for (int s = 0; s < a->ns && ok; s++) {
        if (!bit(&v, s)) continue;
        const Site *st = &a->sites[s];
        AV el = node(a, st->elems);
        AV dy = node(a, st->dyn);
        /* a promoted site (note 27) stores every integer as a float */
        int pf = a->site_promote_f && a->site_promote_f[s];
        int prims = pf ? P_NUM | P_NIL : P_FLOAT | P_NIL;
        if (st->escaped || (el.prim & ~prims) || av_has_bits(a, el) || (dy.prim & P_INT)) ok = 0;
        any = 1;
    }
    arena_reset(a);
    return any && ok;
}

int layout_call_builtin(const CG *c, const Expr *call) {
    const Layouts *L = c->lay;
    if (!L || !L->analyzed) return -1;
    int i = pm_get(&L->a.call_map, call);
    return i < 0 ? -1 : L->a.calls_to[i].builtin;
}

int layout_is_table_only(const CG *c, const Expr *e) {
    AV v;
    if (!tables_only(c, e, &v)) return 0;
    arena_reset(&c->lay->a);
    return 1;
}

int layout_expr_is_layout(const CG *c, const Expr *e) {
    const Layouts *L = c->lay;
    if (!L || !L->analyzed || !L->a.site_layout) return 0;
    A *a = &c->lay->a;
    a->cur_fn = c->cur_func_idx;
    AV v = eval(a, e);
    int hit = 0;
    for (int s = 0; s < a->ns && !hit; s++)
        if (bit(&v, s) && a->site_layout[s] >= 0) hit = 1;
    arena_reset(a);
    return hit;
}

int layout_fn_reachable(const CG *c, int fn_idx) {
    const Layouts *L = c->lay;
    if (!L || !L->analyzed || fn_idx < 0 || fn_idx >= L->a.nf) return 1;
    return L->a.fcalled[fn_idx] || L->a.fesc[fn_idx];
}

int layout_fn_uses_layout(const CG *c, int fn_idx) {
    const Layouts *L = c->lay;
    if (!L || !L->analyzed || !L->a.site_layout || fn_idx < 0 || fn_idx >= L->a.nf) return 0;
    A *a = &c->lay->a;
    const LuaFunc *fn = a->pr->funcs.items[fn_idx];
    for (int p = 0; p < fn->n_params; p++) {
        AV v = node(a, a->local_base[fn_idx + 1] + p);
        for (int s = 0; s < a->ns; s++)
            if (bit(&v, s) && a->site_layout[s] >= 0) return 1;
    }
    AV rv = node(a, a->ret_base[fn_idx]);
    for (int s = 0; s < a->ns; s++)
        if (bit(&rv, s) && a->site_layout[s] >= 0) return 1;
    return 0;
}

int layout_meta_plain(const CG *c, const Expr *mt) {
    AV v;
    if (!tables_only(c, mt, &v)) return 0;
    A *a = &c->lay->a;
    int kni = key_id(a, "__newindex", 10);
    int kmt = key_id(a, "__metatable", 11);
    int ok = 1;
    for (int s = 0; s < a->ns && ok; s++) {
        if (!bit(&v, s)) continue;
        const Site *st = &a->sites[s];
        if (st->escaped || st->dynstr) {
            ok = 0;
            break;
        }
        AV dy = node(a, st->dyn);
        if ((dy.prim & ~P_NIL) || av_has_bits(a, dy)) {
            ok = 0;
            break;
        }
        int fni = site_field_find(a, s, kni);
        if (fni >= 0 && ((node(a, fni).prim & ~P_NIL) || av_has_bits(a, node(a, fni)))) ok = 0;
        int fmt = site_field_find(a, s, kmt);
        if (fmt >= 0 && ((node(a, fmt).prim & ~P_NIL) || av_has_bits(a, node(a, fmt)))) ok = 0;
    }
    arena_reset(a);
    return ok;
}

int layout_expr_non_nil(const CG *c, const Expr *e) {
    const Layouts *L = c->lay;
    if (!L || !L->analyzed) return 0;
    A *a = &c->lay->a;
    a->cur_fn = c->cur_func_idx;
    AV v = eval(a, e);
    int ok = !(v.prim & (P_NIL | P_UNK)) && (v.prim != 0 || av_has_bits(a, v));
    arena_reset(a);
    return ok;
}

int layout_count(const CG *c) { return c->lay && c->lay->analyzed ? c->lay->a.n_layouts : 0; }

const LayoutDesc *layout_desc(const CG *c, int l) { return &c->lay->a.layouts[l]; }

int layout_is_sealed(const CG *c, int l) {
    return c->lay && c->lay->analyzed && l >= 0 && l < c->lay->a.n_layouts && c->lay->a.layouts[l].sealed;
}

int layout_slot(const LayoutDesc *d, const char *key, size_t len) {
    for (int i = 0; i < d->n; i++)
        if (d->len[i] == len && memcmp(d->key[i], key, len) == 0) return i;
    return -1;
}

void layout_free(CG *c) {
    Layouts *L = c->lay;
    if (!L) return;
    A *a = &L->a;
    for (int i = 0; i < a->n_nodes; i++) free(a->nodes[i].b);
    free(a->nodes);
    for (int s = 0; s < a->ns; s++) {
        free(a->sites[s].fields);
        free(a->sites[s].init_keys);
    }
    free(a->sites);
    free(a->local_base);
    free(a->ret_base);
    free(a->va_node);
    free(a->fesc);
    free(a->fcalled);
    free(a->calls.slots);
    free(a->ctors.slots);
    free(a->keys);
    for (int l = 0; l < a->n_layouts; l++) {
        free(a->layouts[l].key);
        free(a->layouts[l].len);
        free(a->layouts[l].kind);
    }
    free(a->layouts);
    free(a->site_layout);
    free(a->site_why);
    free(a->read_map.slots);
    free(a->reads);
    free(a->narrows);
    free(a->var_mask.slots);
    free(a->reassigned);
    free(a->call_map.slots);
    free(a->calls_to);
    free(a->mm_map.slots);
    free(a->len_map.slots);
    free(a->site_promote_f);
    free(a->int_line);
    free(a->float_line);
    while (a->arena) {
        Chunk *n = a->arena->next;
        free(a->arena);
        a->arena = n;
    }
    free(L);
    c->lay = NULL;
}

/* ----- lowering (phase 1): layout types, constructors, getters/setters ----- */

/* Constructor sites lowered so far, for layout_emit_module: which layout,
 * and each of its keys' slot in source order. */
typedef struct {
    const Expr *expr;
    int layout, n; /* n entries */
    int *slot;     /* per entry: its layout slot; -1 a key outside the layout; -2 positional */
} LCtor;
static LCtor *lctors;
static int n_lctors, cap_lctors;

static const char *const BASE_FIELDS =
    "(field $shape (mut (ref $Shape))) (field $vals (mut (ref null $TArr))) (field $own (mut i32))"
    " (field $meta (mut (ref null $LuaTable))) (field $id i32) (field $arr (mut (ref null $TArr)))"
    " (field $alen (mut i32)) (field $fvals (mut (ref null $FArr))) (field $farr (mut (ref null $FArr)))"
    " (field $akind (mut i32)) (field $iarr (mut (ref null $I64Arr)))"
    " (field $desc (ref $LDesc))";

/* A constructor's value for a field of kind k, as the field stores it: an
 * i64 (int), an f64 (float), an i64 payload and a kind (int-or-float: the
 * float's bits, kind 1 for a float), or the Lua value. A typed value goes
 * unboxed, a maybe-typed one through its cell; a boxed one is split, which
 * checks its kind as the field's setter would. */
static void emit_field_value(CG *c, const Expr *v, LayoutKind k, int depth) {
    switch (k) {
    case LK_INT:
        if (expr_is_int(c, v)) {
            emit_int_expr(c, v, depth);
            return;
        }
        emit_line(c, depth, "(call $layout_int\n");
        break;
    case LK_FLOAT:
        if (expr_is_float(c, v)) {
            emit_float_expr(c, v, depth);
            return;
        }
        emit_line(c, depth, "(call $layout_float\n");
        break;
    case LK_NUM:
        if (expr_is_int(c, v)) {
            emit_int_expr(c, v, depth);
            emit_line(c, depth, "(i32.const 0)\n");
            return;
        }
        if (expr_is_float(c, v)) {
            emit_line(c, depth, "(i64.reinterpret_f64\n");
            emit_float_expr(c, v, depth + 1);
            emit_line(c, depth, ")\n(i32.const 1)\n");
            return;
        }
        if (v->kind == EXPR_VAR && v->as.var.kind == VAR_LOCAL && slot_is_maybe(c, v->as.var.idx)) {
            MCell cell = mcell_slot(v->as.var.idx);
            emit_linef(c, depth, "(call $cell_num %s %s %s %s)\n", cell.t, cell.i, cell.f, cell.b);
            return;
        }
        if ((v->kind == EXPR_BINOP || v->kind == EXPR_UNOP) && expr_involves_maybe(c, v)) {
            int t = mt_alloc(c, 1);
            MCell cell = mcell_tmp(t);
            emit_line(c, depth, "(block (result i64 i32)\n");
            emit_maybe_lower(c, v, &cell, depth + 1);
            emit_linef(c, depth + 1, "(call $cell_num %s %s %s %s))\n", cell.t, cell.i, cell.f, cell.b);
            c->mt_depth = t;
            return;
        }
        emit_line(c, depth, "(call $layout_num_split\n");
        break;
    case LK_ANY: emit_expr(c, v, depth); return;
    }
    emit_expr(c, v, depth + 1);
    emit_line(c, depth, ")\n");
}

/* `{k1 = v1, ...}` at a layout site: its values, in source order, to the
 * site's constructor function, which builds the struct. */
void emit_layout_ctor(CG *c, const Expr *e, int l, int depth) {
    int k = 0;
    for (; k < n_lctors; k++)
        if (lctors[k].expr == e) break;
    if (k == n_lctors) {
        if (n_lctors == cap_lctors) {
            cap_lctors = cap_lctors ? cap_lctors * 2 : 32;
            lctors = xrealloc(lctors, sizeof(LCtor) * (size_t)cap_lctors);
        }
        LCtor *lc = &lctors[n_lctors++];
        const LayoutDesc *d = layout_desc(c, l);
        lc->expr = e;
        lc->layout = l;
        lc->n = e->as.table_ctor.n_entries;
        lc->slot = xcalloc((size_t)lc->n + 1, sizeof(int));
        for (int i = 0; i < lc->n; i++) {
            const TableEntry *en = &e->as.table_ctor.entries[i];
            lc->slot[i] = en->kind == TENT_POSITIONAL ? -2 : layout_slot(d, en->key->as.s.bytes, en->key->as.s.len);
        }
    }
    const LayoutDesc *d = layout_desc(c, l);
    emit_linef(c, depth, "(call $lnew_%d\n", k);
    for (int i = 0; i < e->as.table_ctor.n_entries; i++) {
        const Expr *v = e->as.table_ctor.entries[i].value;
        int s = lctors[k].slot[i];
        emit_field_value(c, v, s >= 0 ? d->kind[s] : LK_ANY, depth + 1);
    }
    emit_line(c, depth, ")\n");
}

/* Slot s of layout l, of the struct `r` (a WAT expression), as a Lua value. */
static void emit_box_of(CG *c, const LayoutDesc *d, int l, int s, const char *r) {
    switch (d->kind[s]) {
    case LK_INT: wat_appendf(c->w, "(call $make_int (struct.get $Lay%d $f%d %s))", l, s, r); break;
    case LK_FLOAT: wat_appendf(c->w, "(call $make_float (struct.get $Lay%d $f%d %s))", l, s, r); break;
    case LK_NUM:
        wat_appendf(c->w, "(call $layout_num_box (struct.get $Lay%d $f%d %s) (struct.get $Lay%d $k%d %s))", l, s, r, l,
                    s, r);
        break;
    case LK_ANY: wat_appendf(c->w, "(struct.get $Lay%d $f%d %s)", l, s, r); break;
    }
}
static void emit_box(CG *c, const LayoutDesc *d, int l, int s) { emit_box_of(c, d, l, s, "(local.get $l)"); }

/* The struct field values for slot s from anyref `src` (a WAT expression). */
static void emit_unbox(CG *c, const LayoutDesc *d, int s, const char *src) {
    switch (d->kind[s]) {
    case LK_INT: wat_appendf(c->w, "(call $layout_int %s)", src); break;
    case LK_FLOAT: wat_appendf(c->w, "(call $layout_float %s)", src); break;
    case LK_NUM: wat_appendf(c->w, "(call $layout_num_bits %s) (call $layout_num_kind %s)", src, src); break;
    case LK_ANY: wat_appendf(c->w, "(call $layout_any %s)", src); break;
    }
}

/* A br_table over a layout's slots, with `body(slot)` for each. */
static void emit_slot_switch(CG *c, int n, void (*body)(CG *, int, int, void *), int l, void *ctx) {
    for (int s = n - 1; s >= 0; s--) wat_appendf(c->w, "    (block $s%d\n", s);
    wat_append(c->w, "      (br_table");
    for (int s = 0; s < n; s++) wat_appendf(c->w, " $s%d", s);
    wat_appendf(c->w, " $s%d (local.get $slot)))\n", n - 1);
    /* The code for slot s follows block $s's end; the last slot's follows
     * them all. */
    for (int s = 0; s < n; s++) {
        wat_append(c->w, "    ");
        body(c, l, s, ctx);
        wat_append(c->w, s + 1 < n ? ")\n" : "\n");
    }
}

/* Every int-or-float (LK_NUM) field has a counter, $lnum<l>_<s>: how many
 * tables of the layout hold an integer in it (constructors and stores keep
 * it; a table that dies holding one keeps it raised). A float version of a
 * loop (expr.c, emit_float_version) runs while its fields' counters are 0.
 * Emit the update for a store of kind `new_kind` (an i32 expression, 1 for
 * a float) into slot s of the struct `r`, before the store. */
static void emit_num_count(CG *c, int l, int s, const char *r, const char *new_kind) {
    wat_appendf(c->w, "(global.set $lnum%d_%d (i32.add (global.get $lnum%d_%d) (i32.sub (i32.eqz %s)"
                      " (i32.eqz (struct.get $Lay%d $k%d %s)))))\n      ",
                l, s, l, s, new_kind, l, s, r);
}

static void getter_case(CG *c, int l, int s, void *ctx) {
    (void)ctx;
    wat_append(c->w, "(return ");
    emit_box(c, layout_desc(c, l), l, s);
    wat_append(c->w, ")");
}
static void setter_case(CG *c, int l, int s, void *ctx) {
    (void)ctx;
    const LayoutDesc *d = layout_desc(c, l);
    if (d->kind[s] == LK_NUM) {
        emit_num_count(c, l, s, "(local.get $l)", "(call $layout_num_kind (local.get $v))");
        wat_appendf(c->w, "(struct.set $Lay%d $f%d (local.get $l) (call $layout_num_bits (local.get $v)))", l, s);
        wat_appendf(c->w, " (struct.set $Lay%d $k%d (local.get $l) (call $layout_num_kind (local.get $v)))", l, s);
    } else {
        wat_appendf(c->w, "(struct.set $Lay%d $f%d (local.get $l) ", l, s);
        emit_unbox(c, d, s, "(local.get $v)");
        wat_append(c->w, ")");
    }
    wat_append(c->w, " (return)");
}

/* ----- constant-key accesses on layout tables (phase 1) ----- */

/* The layouts a table expression's value may have that hold `key`, into
 * out (at most max); 0 when none (or the analysis didn't run). The value is
 * re-evaluated in the function being emitted; at the fixpoint that changes
 * no node. */
static int receiver_layouts(CG *c, const Expr *tab, const char *key, size_t len, int *out, int max) {
    Layouts *L = c->lay;
    if (!L || !L->analyzed) return 0;
    A *a = &L->a;
    int saved = a->cur_fn;
    a->cur_fn = c->cur_func_idx;
    AV v = eval(a, tab);
    int n = 0;
    for (int s = 0; s < a->ns && n <= max; s++) {
        int l = a->site_layout[s];
        if (!bit(&v, s) || l < 0 || layout_slot(&a->layouts[l], key, len) < 0) continue;
        int dup = 0;
        for (int i = 0; i < n; i++) dup |= out[i] == l;
        if (!dup) {
            if (n == max) {
                n = max + 1; /* too many to test one by one */
                break;
            }
            out[n++] = l;
        }
    }
    arena_reset(a);
    a->cur_fn = saved;
    return n > max ? 0 : n;
}

/* Typed reads of a proven `t.k` (int or float field): a function per
 * (layout, slot, key) that reads the field behind a test and otherwise
 * indexes the value the ordinary way, which raises (t is nil). */
typedef struct {
    int layout, slot;
    const char *key;
    size_t len;
} LTyped;
static LTyped *ltyped;
static int n_ltyped, cap_ltyped;

void emit_layout_read_typed(CG *c, const Expr *e, int depth) {
    int lay, slot;
    layout_read(c, e, &lay, &slot);
    const Expr *key = e->as.index.key;
    int k = 0;
    for (; k < n_ltyped; k++)
        if (ltyped[k].layout == lay && ltyped[k].slot == slot) break;
    if (k == n_ltyped) {
        if (n_ltyped == cap_ltyped) {
            cap_ltyped = cap_ltyped ? cap_ltyped * 2 : 32;
            ltyped = xrealloc(ltyped, sizeof(LTyped) * (size_t)cap_ltyped);
        }
        ltyped[n_ltyped++] = (LTyped){lay, slot, key->as.s.bytes, key->as.s.len};
    }
    ex_index(c, e, IDX_CONST);
    emit_linef(c, depth, "(call $lrdt%d\n", k);
    emit_expr(c, e->as.index.table, depth + 1);
    emit_linef(c, depth + 1, "(i32.const %d))\n", e->line);
}

/* An int-or-float field is read as a float only in a float version of a
 * loop, whose field counters say no table holds an integer there; under
 * --check-proofs the read checks it. */
static void emit_typed_read_fn(CG *c, int k) {
    const LTyped *t = &ltyped[k];
    const LayoutDesc *d = layout_desc(c, t->layout);
    LayoutKind kind = d->kind[t->slot];
    char eb[160], r[64], field[160];
    snprintf(r, sizeof r, "(ref.cast (ref $Lay%d) (local.get $tv))", t->layout);
    if (kind == LK_NUM) snprintf(field, sizeof field, "(f64.reinterpret_i64 (struct.get $Lay%d $f%d %s))", t->layout, t->slot, r);
    else snprintf(field, sizeof field, "(struct.get $Lay%d $f%d %s)", t->layout, t->slot, r);
    wat_appendf(c->w, "  (func $lrdt%d (param $tv anyref) (param $line i32) (result %s)\n"
                      "    (if (ref.test (ref $Lay%d) (local.get $tv))\n      (then\n",
                k, kind == LK_INT ? "i64" : "f64", t->layout);
    if (kind == LK_NUM && c->check) {
        char mb[200];
        wat_appendf(c->w, "        (if (i32.eqz (struct.get $Lay%d $k%d %s)) (then (call $proof_failed %s)))\n", t->layout,
                    t->slot, r,
                    pc_static_msg(c, "lua2wasm --check-proofs: a float version of a loop read an integer field\n", mb, sizeof mb));
    }
    wat_appendf(c->w, "        (return %s)))\n"
                      "    (drop (call $lua_index_sk (local.get $tv) %s (local.get $line)))\n"
                      "    unreachable)\n",
                field, kstr_expr(c, t->key, t->len, eb, sizeof eb));
}

enum { LACC_MAX = 4 };
typedef struct {
    LayoutAccess form;
    int n, lay[LACC_MAX], slot[LACC_MAX];
} LAcc;
static LAcc *laccs;
static int n_laccs, cap_laccs;

/* The function a constant-key access `tab.key` of the given form calls when
 * its receiver may be a layout table: the inline-cached prelude entry's
 * signature, with each possible layout's field read or written directly
 * behind a cast, else the entry itself. NULL: use the entry. */
const char *layout_access(CG *c, LayoutAccess form, const Expr *tab, const char *key, size_t len, char *buf,
                          size_t cap) {
    int ls[LACC_MAX];
    int n = receiver_layouts(c, tab, key, len, ls, LACC_MAX);
    if (!n) return NULL;
    LAcc acc = {.form = form, .n = n};
    for (int i = 0; i < n; i++) {
        acc.lay[i] = ls[i];
        acc.slot[i] = layout_slot(layout_desc(c, ls[i]), key, len);
        /* a float store needs a field that can hold a float */
        if (form == LACC_WRITE_F && layout_desc(c, ls[i])->kind[acc.slot[i]] == LK_INT) return NULL;
    }
    int k = 0;
    for (; k < n_laccs; k++)
        if (laccs[k].form == form && laccs[k].n == n && !memcmp(laccs[k].lay, acc.lay, sizeof acc.lay) &&
            !memcmp(laccs[k].slot, acc.slot, sizeof acc.slot))
            break;
    if (k == n_laccs) {
        if (n_laccs == cap_laccs) {
            cap_laccs = cap_laccs ? cap_laccs * 2 : 32;
            laccs = xrealloc(laccs, sizeof(LAcc) * (size_t)cap_laccs);
        }
        memset(&laccs[k], 0, sizeof(LAcc));
        laccs[k] = acc;
        n_laccs++;
    }
    snprintf(buf, cap, "$lacc%d", k);
    return buf;
}

static void emit_access_fn(CG *c, int k) {
    const LAcc *x = &laccs[k];
    static const char *const SIG[] = {
        [LACC_READ] = "(param $tv anyref) (param $k (ref $LuaString)) (param $line i32) (param $ic (ref $IC)) (result anyref)",
        [LACC_READ_CELL] = ("(param $tv anyref) (param $k (ref $LuaString)) (param $line i32) (param $ic (ref $IC))"
                            " (result i32 i64 f64 anyref)"),
        [LACC_WRITE] = "(param $ic (ref $IC)) (param $tv anyref) (param $k (ref $LuaString)) (param $v anyref)",
        [LACC_WRITE_F] = "(param $ic (ref $IC)) (param $tv anyref) (param $k (ref $LuaString)) (param $f f64)",
    };
    static const char *const FALLBACK[] = {
        [LACC_READ] = "$lua_index_ic (local.get $tv) (local.get $k) (local.get $line) (local.get $ic)",
        [LACC_READ_CELL] = "$lua_index_ic_cell (local.get $tv) (local.get $k) (local.get $line) (local.get $ic)",
        [LACC_WRITE] = "$lua_tabset_ic (local.get $ic) (local.get $tv) (local.get $k) (local.get $v)",
        [LACC_WRITE_F] = "$lua_tabset_ic_f (local.get $ic) (local.get $tv) (local.get $k) (local.get $f)",
    };
    wat_appendf(c->w, "  (func $lacc%d %s\n    (local $b i64) (local $a anyref)\n", k, SIG[x->form]);
    for (int i = 0; i < x->n; i++) {
        int l = x->lay[i], s = x->slot[i];
        const LayoutDesc *d = layout_desc(c, l);
        char r[64];
        snprintf(r, sizeof r, "(ref.cast (ref $Lay%d) (local.get $tv))", l);
        wat_appendf(c->w, "    (if (ref.test (ref $Lay%d) (local.get $tv)) (then\n      ", l);
        switch (x->form) {
        case LACC_READ:
            wat_append(c->w, "(return ");
            emit_box_of(c, d, l, s, r);
            wat_append(c->w, ")");
            break;
        case LACC_READ_CELL:
            switch (d->kind[s]) {
            case LK_INT:
                wat_appendf(c->w, "(return (i32.const 1) (struct.get $Lay%d $f%d %s) (f64.const 0) (ref.null any))", l, s, r);
                break;
            case LK_FLOAT:
                wat_appendf(c->w, "(return (i32.const 2) (i64.const 0) (struct.get $Lay%d $f%d %s) (ref.null any))", l, s, r);
                break;
            case LK_NUM:
                wat_appendf(c->w, "(local.set $b (struct.get $Lay%d $f%d %s))\n      ", l, s, r);
                wat_appendf(c->w, "(return (i32.add (i32.const 1) (struct.get $Lay%d $k%d %s)) (local.get $b)"
                                  " (f64.reinterpret_i64 (local.get $b)) (ref.null any))",
                            l, s, r);
                break;
            case LK_ANY:
                wat_appendf(c->w, "(local.set $a (struct.get $Lay%d $f%d %s))\n      ", l, s, r);
                wat_append(c->w, "(return (call $unbox_num (local.get $a)) (local.get $a))");
                break;
            }
            break;
        case LACC_WRITE:
            if (d->kind[s] == LK_NUM) {
                emit_num_count(c, l, s, r, "(call $layout_num_kind (local.get $v))");
                wat_appendf(c->w, "(struct.set $Lay%d $f%d %s (call $layout_num_bits (local.get $v)))\n      ", l, s, r);
                wat_appendf(c->w, "(struct.set $Lay%d $k%d %s (call $layout_num_kind (local.get $v)))", l, s, r);
            } else {
                wat_appendf(c->w, "(struct.set $Lay%d $f%d %s ", l, s, r);
                emit_unbox(c, d, s, "(local.get $v)");
                wat_append(c->w, ")");
            }
            wat_append(c->w, " (return)");
            break;
        case LACC_WRITE_F:
            switch (d->kind[s]) {
            case LK_FLOAT: wat_appendf(c->w, "(struct.set $Lay%d $f%d %s (local.get $f))", l, s, r); break;
            case LK_NUM:
                wat_appendf(c->w,
                            "(if (i32.eqz (struct.get $Lay%d $k%d %s)) (then"
                            " (global.set $lnum%d_%d (i32.sub (global.get $lnum%d_%d) (i32.const 1)))"
                            " (struct.set $Lay%d $k%d %s (i32.const 1))))\n      ",
                            l, s, r, l, s, l, s, l, s, r);
                wat_appendf(c->w, "(struct.set $Lay%d $f%d %s (i64.reinterpret_f64 (local.get $f)))", l, s, r);
                break;
            default: wat_appendf(c->w, "(struct.set $Lay%d $f%d %s (call $make_float (local.get $f)))", l, s, r); break;
            }
            wat_append(c->w, " (return)");
            break;
        }
        wat_append(c->w, "))\n");
    }
    wat_appendf(c->w, "    (return_call %s))\n", FALLBACK[x->form]);
}

/* Types, getters, setters and descriptors of every layout; the constructor
 * functions of the sites emit_layout_ctor lowered; the slot markers. Before
 * emit_kstr_globals, since constructors name their keys' constant strings. */
void layout_emit_module(CG *c) {
    int nl = layout_count(c), max_n = 0;
    if (!nl) goto done;
    wat_append(c->w, "\n  ;; Table layouts (src/codegen/layout.c; design note 26)\n");
    for (int l = 0; l < nl; l++) {
        const LayoutDesc *d = layout_desc(c, l);
        if (!d->sealed && d->n > max_n) max_n = d->n;
        if (d->sealed) {
            wat_appendf(c->w, "  (type $Lay%d (sub final $LuaRecord (struct", l);
        } else {
            wat_appendf(c->w, "  (type $Lay%d (sub final $LuaLayout (struct %s", l, BASE_FIELDS);
        }
        for (int s = 0; s < d->n; s++) {
            static const char *const T[] = {"i64", "f64", "i64", "anyref"};
            wat_appendf(c->w, " (field $f%d (mut %s))", s, T[d->kind[s]]);
            if (d->kind[s] == LK_NUM) wat_appendf(c->w, " (field $k%d (mut i32))", s);
        }
        wat_append(c->w, ")))\n");
        for (int s = 0; s < d->n; s++)
            if (d->kind[s] == LK_NUM) wat_appendf(c->w, "  (global $lnum%d_%d (mut i32) (i32.const 0))\n", l, s);
        if (d->sealed) continue;
        wat_appendf(c->w, "  (func $lget%d (type $LGetFn) (param $t (ref $LuaLayout)) (param $slot i32) (result anyref)\n"
                          "    (local $l (ref $Lay%d))\n"
                          "    (local.set $l (ref.cast (ref $Lay%d) (local.get $t)))\n",
                    l, l, l);
        emit_slot_switch(c, d->n, getter_case, l, NULL);
        wat_append(c->w, "    unreachable)\n");
        wat_appendf(c->w, "  (func $lset%d (type $LSetFn) (param $t (ref $LuaLayout)) (param $slot i32) (param $v anyref)\n"
                          "    (local $l (ref $Lay%d))\n"
                          "    (local.set $l (ref.cast (ref $Lay%d) (local.get $t)))\n",
                    l, l, l);
        emit_slot_switch(c, d->n, setter_case, l, NULL);
        wat_append(c->w, "    unreachable)\n");
        wat_appendf(c->w, "  (elem declare func $lget%d $lset%d)\n", l, l);
        wat_appendf(c->w, "  (global $ldesc%d (ref $LDesc) (struct.new $LDesc (ref.func $lget%d) (ref.func $lset%d)))\n", l,
                    l, l);
    }
    for (int k = 0; k < n_lctors; k++) {
        const LCtor *lc = &lctors[k];
        const LayoutDesc *d = layout_desc(c, lc->layout);
        const Expr *e = lc->expr;
        if (d->sealed) {
            wat_appendf(c->w, "  (func $lnew_%d", k);
            for (int i = 0; i < lc->n; i++) {
                LayoutKind fk = lc->slot[i] >= 0 ? d->kind[lc->slot[i]] : LK_ANY;
                if (fk == LK_INT) wat_appendf(c->w, " (param $p%d i64)", i);
                else if (fk == LK_FLOAT) wat_appendf(c->w, " (param $p%d f64)", i);
                else if (fk == LK_NUM) wat_appendf(c->w, " (param $p%d i64) (param $q%d i32)", i, i);
                else wat_appendf(c->w, " (param $p%d anyref)", i);
            }
            wat_append(c->w, " (result anyref)\n");
            for (int s = 0; s < d->n; s++) {
                if (d->kind[s] != LK_NUM) continue;
                int p = lc->n - 1;
                while (p >= 0 && lc->slot[p] != s) p--;
                wat_appendf(c->w,
                            "    (global.set $lnum%d_%d (i32.add (global.get $lnum%d_%d)"
                            " (i32.eqz (local.get $q%d))))\n",
                            lc->layout, s, lc->layout, s, p);
            }
            wat_appendf(c->w, "    (struct.new $Lay%d", lc->layout);
            for (int s = 0; s < d->n; s++) {
                int p = lc->n - 1;
                while (p >= 0 && lc->slot[p] != s) p--;
                if (d->kind[s] == LK_NUM) wat_appendf(c->w, " (local.get $p%d) (local.get $q%d)", p, p);
                else if (d->kind[s] == LK_ANY) wat_appendf(c->w, " (call $layout_any (local.get $p%d))", p);
                else wat_appendf(c->w, " (local.get $p%d)", p);
            }
            wat_append(c->w, "))\n");
            continue;
        }
        int nl = 0;
        for (int i = 0; i < lc->n; i++) nl += lc->slot[i] >= 0;
        wat_appendf(c->w, "  (global $lshape%d (mut (ref null $Shape)) (ref.null $Shape))\n", k);
        wat_appendf(c->w, "  (func $lnew%d_shape (result (ref $Shape))\n"
                          "    (if (ref.is_null (global.get $lshape%d))\n"
                          "      (then (global.set $lshape%d (call $shape_for_keys (array.new_fixed $TArr %d",
                    k, k, k, nl);
        for (int i = 0; i < lc->n; i++) {
            if (lc->slot[i] < 0) continue;
            const Expr *key = e->as.table_ctor.entries[i].key;
            char eb[160];
            wat_appendf(c->w, " %s", kstr_expr(c, key->as.s.bytes, key->as.s.len, eb, sizeof eb));
        }
        wat_appendf(c->w, ")))))\n    (ref.as_non_null (global.get $lshape%d)))\n", k);
        wat_appendf(c->w, "  (func $lnew_%d", k);
        /* a field's value comes as the field stores it (emit_field_value) */
        for (int i = 0; i < lc->n; i++) {
            LayoutKind fk = lc->slot[i] >= 0 ? d->kind[lc->slot[i]] : LK_ANY;
            if (fk == LK_INT) wat_appendf(c->w, " (param $p%d i64)", i);
            else if (fk == LK_FLOAT) wat_appendf(c->w, " (param $p%d f64)", i);
            else if (fk == LK_NUM) wat_appendf(c->w, " (param $p%d i64) (param $q%d i32)", i, i);
            else wat_appendf(c->w, " (param $p%d anyref)", i);
        }
        wat_appendf(c->w, " (result anyref)\n    (local $id i32) (local $t (ref null $Lay%d))\n", lc->layout);
        wat_append(c->w, "    (local.set $id (global.get $g_next_table_id))\n"
                         "    (global.set $g_next_table_id (i32.add (local.get $id) (i32.const 1)))\n");
        wat_appendf(c->w, "    (local.set $t (struct.new $Lay%d (call $lnew%d_shape) (array.new_fixed $TArr %d", lc->layout,
                    k, nl);
        for (int i = 0; i < lc->n; i++)
            if (lc->slot[i] >= 0) wat_appendf(c->w, " (global.get $g_lmark%d)", lc->slot[i]);
        wat_appendf(c->w, ")\n      (i32.const 0) (ref.null $LuaTable) (local.get $id) (ref.null $TArr) (i32.const 0)"
                          " (ref.null $FArr) (ref.null $FArr) (i32.const 0) (ref.null $I64Arr) (global.get $ldesc%d)\n     ",
                    lc->layout);
        for (int s = 0; s < d->n; s++) {
            int p = lc->n - 1; /* a key given twice: the later value, as the stores would leave it */
            while (p >= 0 && lc->slot[p] != s) p--;
            if (d->kind[s] == LK_NUM) wat_appendf(c->w, " (local.get $p%d) (local.get $q%d)", p, p);
            else if (d->kind[s] == LK_ANY) wat_appendf(c->w, " (call $layout_any (local.get $p%d))", p);
            else wat_appendf(c->w, " (local.get $p%d)", p);
        }
        wat_append(c->w, "))\n");
        for (int s = 0; s < d->n; s++)
            if (d->kind[s] == LK_NUM)
                wat_appendf(c->w, "    (global.set $lnum%d_%d (i32.add (global.get $lnum%d_%d)"
                                  " (i32.eqz (struct.get $Lay%d $k%d (ref.as_non_null (local.get $t))))))\n",
                            lc->layout, s, lc->layout, s, lc->layout, s);
        /* The other entries, in order, as the constructor would store them:
         * a key that may be nil into the hash part (nil stores nothing),
         * positional values into the array part. */
        int pos = 1;
        for (int i = 0; i < lc->n; i++) {
            if (lc->slot[i] >= 0) continue;
            if (lc->slot[i] == -2) {
                wat_appendf(c->w, "    (call $tab_set_ik (ref.as_non_null (local.get $t)) (i64.const %d) (local.get $p%d))\n",
                            pos++, i);
                continue;
            }
            const Expr *key = e->as.table_ctor.entries[i].key;
            char eb[160];
            wat_appendf(c->w, "    (call $tab_set_hash_str (ref.as_non_null (local.get $t)) %s (i32.const %d) (local.get $p%d))\n",
                        kstr_expr(c, key->as.s.bytes, key->as.s.len, eb, sizeof eb),
                        (int)kstr_hash(key->as.s.bytes, key->as.s.len), i);
        }
        wat_append(c->w, "    (local.get $t))\n");
    }
    for (int s = 0; s < max_n; s++)
        wat_appendf(c->w, "  (global $g_lmark%d (ref $LMark) (struct.new $LMark (i32.const %d)))\n", s, s);
    for (int k = 0; k < n_laccs; k++) emit_access_fn(c, k);
    for (int k = 0; k < n_ltyped; k++) emit_typed_read_fn(c, k);
done:
    free(ltyped);
    ltyped = NULL;
    n_ltyped = cap_ltyped = 0;
    free(laccs);
    laccs = NULL;
    n_laccs = cap_laccs = 0;
    for (int k = 0; k < n_lctors; k++) free(lctors[k].slot);
    free(lctors);
    lctors = NULL;
    n_lctors = cap_lctors = 0;
}
