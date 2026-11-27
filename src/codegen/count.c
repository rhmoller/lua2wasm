/* --count: execution counters on the sites --explain reports.
 *
 * Every operation, call, table read and global read that the emitters report
 * to explain.c (the ex_* hooks) is also a counted site: the first time a hook
 * sees an expression it gets the next id, and with codegen_count set each
 * emission of the site (a body is emitted once per wasm entry, and outlined
 * or inlined copies reuse the expression) increments counter `id`. The module
 * keeps the counters in one GC array of i64 and exports them:
 *
 *   lua2wasm_count_n()    the number of sites
 *   lua2wasm_count_sig()  a fingerprint of the site list (ids, lines, kinds)
 *   lua2wasm_count(i)     site i's count
 *
 * runtime/host.mjs writes them to a file as the program exits, and
 * `--explain --counts=FILE` ranks the report by them (explain.c). Ids are
 * handed out in emission order, so a build without --count assigns the same
 * ids; the fingerprint catches counts from a different program or flags.
 *
 * Static position says little about where the time goes ("in a loop" covers
 * a loop that runs twice and one that runs a billion times); this measures. */
#include "internal.h"

int codegen_count;

struct Counts {
    const void **node; /* by id */
    int n, cap;
    int *index; /* open addressing: node -> id + 1 */
    int index_cap;
    uint32_t sig; /* FNV-1a over (line, kind) by id */
};

static size_t node_hash(const void *p) {
    uintptr_t x = (uintptr_t)p;
    x ^= x >> 17;
    x *= 0xed5ad4bbu;
    x ^= x >> 11;
    return (size_t)x;
}

static void index_put(Counts *k, const void *node, int id) {
    size_t m = (size_t)k->index_cap - 1;
    for (size_t h = node_hash(node) & m;; h = (h + 1) & m)
        if (!k->index[h]) {
            k->index[h] = id + 1;
            return;
        }
}

int count_lookup(const CG *c, const void *node) {
    const Counts *k = c->cnt;
    if (!k || !k->index_cap) return -1;
    size_t m = (size_t)k->index_cap - 1;
    for (size_t h = node_hash(node) & m; k->index[h]; h = (h + 1) & m)
        if (k->node[k->index[h] - 1] == node) return k->index[h] - 1;
    return -1;
}

static void sig_mix(Counts *k, uint32_t v) {
    for (int i = 0; i < 4; i++) {
        k->sig ^= (v >> (8 * i)) & 0xffu;
        k->sig *= 16777619u;
    }
}

void count_site(CG *c, const Expr *e, int kind) {
    Counts *k = c->cnt;
    int id = count_lookup(c, e);
    if (id < 0) {
        if (k->n == k->cap) {
            k->cap = k->cap ? k->cap * 2 : 256;
            k->node = xrealloc(k->node, sizeof(void *) * (size_t)k->cap);
        }
        if ((k->n + 1) * 2 > k->index_cap) {
            free(k->index);
            k->index_cap = k->index_cap ? k->index_cap * 2 : 512;
            k->index = xcalloc((size_t)k->index_cap, sizeof(int));
            for (int i = 0; i < k->n; i++) index_put(k, k->node[i], i);
        }
        id = k->n++;
        k->node[id] = e;
        index_put(k, e, id);
        sig_mix(k, (uint32_t)e->line);
        sig_mix(k, (uint32_t)kind);
    }
    if (!codegen_count) return;
    /* Stack-neutral, so it can stand anywhere an instruction can. */
    wat_appendf(c->w,
                "    (array.set $CountArr (global.get $g_counts) (i32.const %d)"
                " (i64.add (array.get $CountArr (global.get $g_counts) (i32.const %d)) (i64.const 1)))\n",
                id, id);
}

void count_begin(CG *c) {
    if (!codegen_count && !codegen_explain.counts) return;
    c->cnt = xcalloc(1, sizeof(Counts));
    c->cnt->sig = 2166136261u;
}

int count_n(const CG *c) { return c->cnt ? c->cnt->n : 0; }
uint32_t count_sig(const CG *c) { return c->cnt ? c->cnt->sig : 0; }

/* The counters and their exports, at the end of the module (WAT resolves
 * names in any order). */
void count_emit_module(CG *c) {
    if (!codegen_count || !c->cnt) return;
    int n = c->cnt->n;
    wat_append(c->w, "\n  ;; --count: execution counters, by site id\n");
    wat_append(c->w, "  (type $CountArr (array (mut i64)))\n");
    wat_appendf(c->w, "  (global $g_counts (ref $CountArr) (array.new_default $CountArr (i32.const %d)))\n", n);
    wat_appendf(c->w, "  (func (export \"lua2wasm_count_n\") (result i32) (i32.const %d))\n", n);
    wat_appendf(c->w, "  (func (export \"lua2wasm_count_sig\") (result i32) (i32.const %d))\n",
                (int32_t)c->cnt->sig);
    wat_append(c->w, "  (func (export \"lua2wasm_count\") (param $i i32) (result i64)\n"
                     "    (array.get $CountArr (global.get $g_counts) (local.get $i)))\n");
}

void count_finish(CG *c) {
    if (!c->cnt) return;
    free(c->cnt->node);
    free(c->cnt->index);
    free(c->cnt);
    c->cnt = NULL;
}
