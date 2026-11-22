#include "ast.h"
#include "xalloc.h"
#include <stdlib.h>
#include <string.h>

struct PoolChunk {
    PoolChunk *next;
    size_t used;
    size_t cap;
    /* Flexible array member follows. */
    char data[];
};

#define POOL_CHUNK_BYTES 8192

void node_pool_init(NodePool *p) {
    p->chunks = NULL;
}

void node_pool_free(NodePool *p) {
    PoolChunk *c = p->chunks;
    while (c) {
        PoolChunk *next = c->next;
        free(c);
        c = next;
    }
    p->chunks = NULL;
}

void *node_pool_alloc(NodePool *p, size_t bytes) {
    size_t aligned = (bytes + 7u) & ~(size_t)7u;
    PoolChunk *c = p->chunks;
    if (!c || c->used + aligned > c->cap) {
        /* Need a new chunk. Pick max(default size, requested) so any single
         * request fits. Chunks are never realloc'd, so returned pointers
         * remain stable for the lifetime of the pool. */
        size_t cap = aligned > POOL_CHUNK_BYTES ? aligned : POOL_CHUNK_BYTES;
        c = xmalloc(sizeof(PoolChunk) + cap);
        c->next = p->chunks;
        c->used = 0;
        c->cap = cap;
        p->chunks = c;
    }
    void *ptr = c->data + c->used;
    c->used += aligned;
    memset(ptr, 0, aligned);
    return ptr;
}

Expr *expr_new(NodePool *p, ExprKind k, int line) {
    Expr *e = node_pool_alloc(p, sizeof(Expr));
    e->kind = k;
    e->line = line;
    e->paren = 0;
    return e;
}

Stmt *stmt_new(NodePool *p, StmtKind k, int line) {
    Stmt *s = node_pool_alloc(p, sizeof(Stmt));
    s->kind = k;
    s->line = line;
    return s;
}

LuaFunc *func_new(NodePool *p, int func_idx, int line) {
    LuaFunc *f = node_pool_alloc(p, sizeof(LuaFunc));
    f->func_idx = func_idx;
    f->line = line;
    return f;
}

/* ----- traversal -----
 * One function body at a time: every statement, those in nested blocks
 * included, but not nested function literals — each function is visited on
 * its own (ParseResult.funcs lists them all). */

/* Call fn on each block nested directly in s, in source order: an `if`'s arm
 * bodies then its else body, or the body of a loop or `do`. */
void for_each_nested_block(const Stmt *s, BlockVisit fn, void *ctx) {
    switch (s->kind) {
    case STMT_IF:
        for (size_t a = 0; a < s->as.if_stmt.narms; a++) fn(&s->as.if_stmt.arms[a].body, ctx);
        if (s->as.if_stmt.has_else) fn(&s->as.if_stmt.else_body, ctx);
        break;
    case STMT_WHILE: fn(&s->as.while_stmt.body, ctx); break;
    case STMT_DO: fn(&s->as.do_stmt.body, ctx); break;
    case STMT_REPEAT: fn(&s->as.repeat.body, ctx); break;
    case STMT_FOR_NUM: fn(&s->as.for_num.body, ctx); break;
    case STMT_FOR_GEN: fn(&s->as.for_gen.body, ctx); break;
    default: break;
    }
}

typedef struct {
    StmtVisit fn;
    void *ctx;
} StmtWalk;
static void walk_stmts_in(const Block *b, void *walk) {
    const StmtWalk *w = walk;
    for (size_t i = 0; i < b->count; i++) {
        w->fn(b->items[i], w->ctx);
        for_each_nested_block(b->items[i], walk_stmts_in, walk);
    }
}

/* Call fn on every statement of b, nested ones included, in source order:
 * each statement before those nested in it. */
void walk_stmts(const Block *b, StmtVisit fn, void *ctx) {
    StmtWalk w = {fn, ctx};
    walk_stmts_in(b, &w);
}

/* Call fn on each expression s evaluates itself — not those of its nested
 * blocks: values, conditions, index targets, loop bounds, iterators. */
void for_each_own_expr(const Stmt *s, ExprVisit fn, void *ctx) {
    switch (s->kind) {
    case STMT_LOCAL:
        for (int i = 0; i < s->as.local.n_values; i++) fn(s->as.local.values[i], ctx);
        break;
    case STMT_ASSIGN:
        for (int i = 0; i < s->as.assign.n_targets; i++)
            if (s->as.assign.targets[i].kind == TGT_INDEX) {
                fn(s->as.assign.targets[i].as.index.table, ctx);
                fn(s->as.assign.targets[i].as.index.key, ctx);
            }
        for (int i = 0; i < s->as.assign.n_values; i++) fn(s->as.assign.values[i], ctx);
        break;
    case STMT_EXPR: fn(s->as.expr_stmt.expr, ctx); break;
    case STMT_IF:
        for (size_t a = 0; a < s->as.if_stmt.narms; a++) fn(s->as.if_stmt.arms[a].cond, ctx);
        break;
    case STMT_WHILE: fn(s->as.while_stmt.cond, ctx); break;
    case STMT_REPEAT: fn(s->as.repeat.cond, ctx); break;
    case STMT_RETURN:
        for (int i = 0; i < s->as.return_stmt.n_values; i++) fn(s->as.return_stmt.values[i], ctx);
        break;
    case STMT_FOR_NUM:
        fn(s->as.for_num.start, ctx);
        fn(s->as.for_num.stop, ctx);
        if (s->as.for_num.step) fn(s->as.for_num.step, ctx);
        break;
    case STMT_FOR_GEN:
        for (int i = 0; i < s->as.for_gen.n_exprs; i++) fn(s->as.for_gen.exprs[i], ctx);
        break;
    case STMT_GLOBAL:
        for (int i = 0; i < s->as.global_decl.n_values; i++) fn(s->as.global_decl.values[i], ctx);
        break;
    default: break;
    }
}

/* Call fn on each direct sub-expression of e, in evaluation order. A function
 * literal's body is not entered: it is analysed as a function of its own. */
void for_each_subexpr(const Expr *e, ExprVisit fn, void *ctx) {
    switch (e->kind) {
    case EXPR_CALL:
        fn(e->as.call.callee, ctx);
        for (size_t i = 0; i < e->as.call.nargs; i++) fn(e->as.call.args[i], ctx);
        break;
    case EXPR_METHOD_CALL:
        fn(e->as.method_call.recv, ctx);
        for (size_t i = 0; i < e->as.method_call.nargs; i++) fn(e->as.method_call.args[i], ctx);
        break;
    case EXPR_BINOP:
        fn(e->as.binop.lhs, ctx);
        fn(e->as.binop.rhs, ctx);
        break;
    case EXPR_UNOP: fn(e->as.unop.operand, ctx); break;
    case EXPR_INDEX:
        fn(e->as.index.table, ctx);
        fn(e->as.index.key, ctx);
        break;
    case EXPR_TABLE:
        for (int i = 0; i < e->as.table_ctor.n_entries; i++) {
            if (e->as.table_ctor.entries[i].key) fn(e->as.table_ctor.entries[i].key, ctx);
            fn(e->as.table_ctor.entries[i].value, ctx);
        }
        break;
    case EXPR_VARARG:
        if (e->as.vararg.tab) fn(e->as.vararg.tab, ctx); /* `...t`: reads t */
        break;
    default: break;
    }
}
