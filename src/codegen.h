#ifndef LUA2WASM_CODEGEN_H
#define LUA2WASM_CODEGEN_H

#include "parser.h"
#include "wat_builder.h"

/* tree_shake: when nonzero, only emit globals / elem-declare / _G
 * registrations for builtins referenced by the AST. Lets wasm-opt
 * drop the function bodies that no longer have a ref.func keeping
 * them live. Costs: `_G.print` access fails if user code never names
 * `print`. Default off.
 *
 * opt: optimization level. 0 (-O0) is the boxed fallback — every Lua value
 * is a host-GC object and arithmetic goes through generic dispatch. >=1 (the
 * default) enables numeric/call specialization: int/float slot unboxing,
 * typed direct-call entries, and comparison specialization. Behaviour is
 * identical across levels; only the emitted code shape and speed differ.
 *
 * embed_api: when nonzero, emit the host-call ABI — a block of exported thunks
 * (lua_str_new/lua_str_setb, lua_get_global, lua_args_new/set/get/len,
 * lua_call, lua_pcall, lua_table_new/get/set/len) that let an embedder build
 * Lua values and tables, look up globals by name, and invoke Lua functions
 * (raw or protected) from outside the module. Because that ABI can reach any
 * global and call anything, it forces the whole stdlib live and keeps
 * $g_globals populated (i.e. it disables tree-shaking and the skip-runtime-init
 * optimization for this module). Off by default; opt-in via the CLI's
 * --embed-api. See examples/embed/. */
/* Iterations an outlined loop of a run-once body (the main chunk) runs per
 * call before returning, so the engine can switch to optimized code (see
 * src/codegen/outline.c); 0 keeps such loops inline. A tuning and testing
 * knob: the CLI's --loop-chunk=N sets it. */
extern int codegen_loop_chunk;

/* --explain: when `mode` is set, codegen_module appends to `out` a report of
 * the operations, calls and global reads that took a slow path, grouped by
 * the line that caused them and ranked by how many run in loops, plus totals
 * (src/codegen/explain.c). `path` names the source in the report. The module
 * it emits is the same either way. */
enum { EXPLAIN_OFF = 0,
       EXPLAIN_TEXT,
       EXPLAIN_JSON };
typedef struct {
    int mode;
    const char *path;
    WatBuilder *out;
} ExplainOpts;
extern ExplainOpts codegen_explain;

/* --check-proofs: when set, the module checks what the compiler proved as it
 * runs (typed and checked operators against the runtime helpers, read-only
 * stdlib names against their lookups, run-once functions) and traps with a
 * message on stderr where a proof fails (src/codegen/proofs.c). 2 also makes
 * integer `+` deliberately wrong inline, to test the checks. */
extern int codegen_check_proofs;

int codegen_module(const ParseResult *pr, const char *src_name,
                   int tree_shake, int opt, int embed_api, WatBuilder *out,
                   char *errbuf, size_t errbuf_len);

#endif
