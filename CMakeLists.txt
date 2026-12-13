cmake_minimum_required(VERSION 3.25)
project(lua2wasm C)

set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug)
endif()

add_compile_options(-Wall -Wextra -Wpedantic -Wno-unused-parameter)

set(COMPILER_SOURCES
    src/ast.c
    src/lexer.c
    src/parser.c
    src/wat_builder.c
    src/codegen/strings.c
    src/codegen/analysis.c
    src/codegen/expr.c
    src/codegen/maybe.c
    src/codegen/arrays.c
    src/codegen/stmt.c
    src/codegen/outline.c
    src/codegen/layout.c
    src/codegen/inline.c
    src/codegen/count.c
    src/codegen/explain.c
    src/codegen/proofs.c
    src/codegen/module.c
    src/builtins.c
    src/xalloc.c
)

add_library(lua2wasm_core STATIC ${COMPILER_SOURCES})
target_include_directories(lua2wasm_core PUBLIC src)
# `#embed "prelude/*.wat"` in codegen/module.c — clang's #embed search uses its own
# --embed-dir= flag, not -I. Point it at runtime/ so both the native build and
# the freestanding wasm build (scripts/build-wasm.sh) find it.
target_compile_options(lua2wasm_core PRIVATE --embed-dir=${CMAKE_SOURCE_DIR}/runtime)
# Re-link when the embedded prelude changes.
file(GLOB PRELUDE_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/runtime/prelude/*.wat)
set_source_files_properties(src/codegen/module.c PROPERTIES
    OBJECT_DEPENDS "${PRELUDE_SOURCES}")

# wat2wasm: a standalone WAT -> wasm binary assembler. Self-contained (no
# dependency on lua2wasm_core or the runtime), so it links cleanly into both
# the lua2wasm compiler (for direct -o .wasm output) and its own CLI.
add_library(wat2wasm_core STATIC src/wat2wasm.c)
target_include_directories(wat2wasm_core PUBLIC src)

add_executable(wat2wasm src/wat2wasm_cli.c)
target_link_libraries(wat2wasm PRIVATE wat2wasm_core)

# lua2wasm emits WAT by default and a binary module directly (via the
# wat2wasm assembler) when the output path ends in .wasm.
add_executable(lua2wasm src/main.c)
target_link_libraries(lua2wasm PRIVATE lua2wasm_core wat2wasm_core)

# --- µnit tests ---------------------------------------------------------
enable_testing()

add_library(munit STATIC third_party/munit/munit.c)
target_include_directories(munit PUBLIC third_party/munit)
# munit predates C23 (uses removed ATOMIC_VAR_INIT). Build it as C11.
set_source_files_properties(third_party/munit/munit.c PROPERTIES
    LANGUAGE C
    COMPILE_FLAGS "-std=c11 -Wno-pedantic -Wno-extra")

function(add_unit_test name file)
    add_executable(${name} ${file})
    target_link_libraries(${name} PRIVATE lua2wasm_core munit)
    add_test(NAME ${name} COMMAND ${name})
endfunction()

add_unit_test(test_lexer   tests/test_lexer.c)
add_unit_test(test_parser  tests/test_parser.c)
add_unit_test(test_codegen tests/test_codegen.c)

# Differential test for the freestanding baselib's number<->string routines
# (src/freestanding/fmt.c + the vendored dtoa.c). These are the same sources
# the wasm build uses; here they are compiled natively under symbol aliases so
# they don't collide with the host libc, and diffed against glibc over a large
# corpus (see tests/freestanding_fmt_test.c). Catches float-format / strtod
# rounding drift that would corrupt WAT goldens, without needing a wasm runtime.
add_executable(test_freestanding_fmt
    tests/freestanding_fmt_test.c
    src/freestanding/fmt.c
    src/freestanding/dtoa_glue.c)
# fmt.c includes "host.h" (alongside it) but "stdio.h"/"string.h" must resolve
# to the *system* headers in this native build, so deliberately do NOT add
# src/freestanding/include to the include path here.
set_source_files_properties(src/freestanding/fmt.c PROPERTIES
    COMPILE_OPTIONS "-w;-DL2W_NATIVE_TEST")
set_source_files_properties(src/freestanding/dtoa_glue.c PROPERTIES
    COMPILE_OPTIONS "-w;-Dstrtod=dg_strtod")
target_link_libraries(test_freestanding_fmt PRIVATE m) # test corpus uses pow()
add_test(NAME test_freestanding_fmt COMMAND test_freestanding_fmt)

# --- End-to-end test ----------------------------------------------------
add_test(
    NAME test_e2e_print_sum
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_e2e.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)

# Data-driven e2e suite: one ctest per row of tests/e2e/manifest.tsv,
# each compiling a fixture and diffing stdout against its golden in
# tests/e2e/expected/. Regenerate goldens with tests/e2e/regen.sh.
file(STRINGS ${CMAKE_SOURCE_DIR}/tests/e2e/manifest.tsv _e2e_rows)
foreach(_row ${_e2e_rows})
    if(_row MATCHES "^#" OR _row STREQUAL "")
        continue()
    endif()
    string(REPLACE "\t" ";" _parts "${_row}")
    list(GET _parts 0 _e2e_name)
    list(GET _parts 1 _e2e_fixture)
    add_test(
        NAME test_e2e_${_e2e_name}
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/e2e/run.sh
                $<TARGET_FILE:lua2wasm> ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR}
                ${_e2e_name} ${_e2e_fixture})
endforeach()

# Fallback pass: numeric/call specialization is on by default, so the default
# e2e loop above already exercises the optimized codegen. This loop re-runs
# every fixture with -O0 (the boxed fallback) against the *same* golden — the
# fallback must stay behaviour-identical. _e2e_o0_skip lists cases whose -O0
# output legitimately differs (e.g. error-message text matched only
# semantically); currently empty.
set(_e2e_o0_skip)
foreach(_row ${_e2e_rows})
    if(_row MATCHES "^#" OR _row STREQUAL "")
        continue()
    endif()
    string(REPLACE "\t" ";" _parts "${_row}")
    list(GET _parts 0 _e2e_name)
    list(GET _parts 1 _e2e_fixture)
    if(_e2e_name IN_LIST _e2e_o0_skip)
        continue()
    endif()
    add_test(
        NAME test_e2e_o0_${_e2e_name}
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/e2e/run.sh
                $<TARGET_FILE:lua2wasm> ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR}
                o0_${_e2e_name} ${_e2e_fixture} ${_e2e_name} -O0)
endforeach()

# Resume pass: the main chunk's loops run in functions of their own that
# return every so many iterations and are called again (src/codegen/outline.c).
# With a budget of one iteration every iteration suspends and resumes, which
# must not change any output.
foreach(_row ${_e2e_rows})
    if(_row MATCHES "^#" OR _row STREQUAL "")
        continue()
    endif()
    string(REPLACE "\t" ";" _parts "${_row}")
    list(GET _parts 0 _e2e_name)
    list(GET _parts 1 _e2e_fixture)
    add_test(
        NAME test_e2e_chunk1_${_e2e_name}
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/e2e/run.sh
                $<TARGET_FILE:lua2wasm> ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR}
                chunk1_${_e2e_name} ${_e2e_fixture} ${_e2e_name} --loop-chunk=1)
endforeach()

# Proof pass: every fixture with --check-proofs (src/codegen/proofs.c), so the
# module checks what the compiler proved as it runs; a failed proof traps.
foreach(_row ${_e2e_rows})
    if(_row MATCHES "^#" OR _row STREQUAL "")
        continue()
    endif()
    string(REPLACE "\t" ";" _parts "${_row}")
    list(GET _parts 0 _e2e_name)
    list(GET _parts 1 _e2e_fixture)
    add_test(
        NAME test_e2e_proofs_${_e2e_name}
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/e2e/run.sh
                $<TARGET_FILE:lua2wasm> ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR}
                proofs_${_e2e_name} ${_e2e_fixture} ${_e2e_name} --check-proofs)
endforeach()

# E2E tests that need custom drivers (stdin, stderr capture, -m modules,
# multiple compiler invocations, or multi-fixture sweeps) keep their own
# scripts under tests/.
add_test(
    NAME test_e2e_attributes
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_e2e_attributes.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
# Compile-time checks reference Lua makes (strict globals, goto into a scope).
add_test(
    NAME test_frozen_stdlib
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_frozen_stdlib.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
# --explain: report goldens, and the report leaves the module unchanged.
# --dump-layouts: the table-layout analysis (design note 26, phase 0).
add_test(
    NAME test_layouts
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_layouts.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
# --count: counted builds behave like plain ones; --explain --counts goldens.
add_test(
    NAME test_count
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_count.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
add_test(
    NAME test_explain
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_explain.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
add_test(
    NAME test_compile_checks
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_compile_checks.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
add_test(
    NAME test_e2e_io_read
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_e2e_io_read.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
add_test(
    NAME test_e2e_tree_shake_bootstrap
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_e2e_tree_shake_bootstrap.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
add_test(
    NAME test_e2e_skip_stdlib_init
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_e2e_skip_stdlib_init.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
add_test(
    NAME test_e2e_default_tree_shake
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_e2e_default_tree_shake.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
add_test(
    NAME test_e2e_io_read_full
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_e2e_io_read_full.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
add_test(
    NAME test_e2e_milestone25
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_e2e_milestone25.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
add_test(
    NAME test_e2e_module_shebang
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_e2e_module_shebang.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
add_test(
    NAME test_e2e_read_file_errors
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_e2e_read_file_errors.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
add_test(
    NAME test_e2e_os_lib
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_e2e_os_lib.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
add_test(
    NAME test_e2e_binary_string
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_e2e_binary_string.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
add_test(
    NAME test_e2e_const_upvalue
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_e2e_const_upvalue.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
add_test(
    NAME test_e2e_samples
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_e2e_samples.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
add_test(
    NAME test_e2e_xpcall_warn
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_e2e_xpcall_warn.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
add_test(
    NAME test_e2e_global_attr_reject
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_e2e_global_attr_reject.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)

add_test(
    NAME test_host_format
    COMMAND node --test ${CMAKE_SOURCE_DIR}/tests/test_host_format.mjs
)

# Prelude literal references ($throw_lit offsets etc.) vs codegen's LITERAL_SLAB.
add_test(
    NAME test_literal_slab
    COMMAND node --test ${CMAKE_SOURCE_DIR}/tests/test_literal_slab.mjs
)

# --embed-api host-call ABI: compile a fixture with the ABI exported, then call
# named Lua functions from the host (lua_call / lua_get_global / lua_args_*) and
# check args, multiple returns, persistent state, and error propagation.
add_test(
    NAME test_embed_api
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_embed_api.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)

# wat2wasm assembler: TDD harness. Each case assembles a tiny WAT module with
# our wat2wasm, instantiates it under Node, and asserts behavior; when wasm-as
# is on PATH it cross-checks against that reference assembler.
find_program(WASM_AS_PROG NAMES wasm-as)
# --test-isolation=none keeps the run in this process so the
# --experimental-wasm-exnref V8 flag applies to the WebAssembly compiles
# (the test runner does not forward it to per-file child processes).
add_test(
    NAME test_wat2wasm
    COMMAND node --experimental-wasm-exnref --test --test-isolation=none
            ${CMAKE_SOURCE_DIR}/tests/wat2wasm/run.mjs
)
if(WASM_AS_PROG)
    set_tests_properties(test_wat2wasm PROPERTIES ENVIRONMENT
        "WAT2WASM=$<TARGET_FILE:wat2wasm>;WASM_AS=${WASM_AS_PROG}")
else()
    set_tests_properties(test_wat2wasm PROPERTIES ENVIRONMENT
        "WAT2WASM=$<TARGET_FILE:wat2wasm>")
endif()

add_test(
    NAME test_playground_presets_in_sync
    COMMAND node ${CMAKE_SOURCE_DIR}/scripts/bundle-presets.mjs --check
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)

# Every error the runtime raises goes through $raised (xpcall handlers run at
# the raise point); only marked rethrows may throw bare.
add_test(
    NAME test_prelude_raises
    COMMAND node ${CMAKE_SOURCE_DIR}/scripts/check-raises.mjs ${CMAKE_SOURCE_DIR}
)

# Freestanding (plain-clang, no-Emscripten) wasm build: assert its output is
# byte-identical to the native compiler across the e2e fixtures. Builds
# build-wasm/lua2wasm.wasm via scripts/build-wasm.sh, then diffs WAT + assembled
# wasm for every manifest fixture. Skips itself if wasm-ld is unavailable.
add_test(
    NAME test_freestanding
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_freestanding.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)

# Differential check vs reference Lua 5.5 (golden files in tests/diff/expected,
# captured via `scripts/diff-test.sh --regen` on a host with lua5.5). Check mode
# needs no lua5.5: it diffs compiled output against the checked-in goldens.
# `pass` cases guard against regressions; `xfail` cases are captured bugs and
# turn this test red if one starts matching again (promote it to `pass`).
add_test(
    NAME test_diff_reference
    COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/diff-test.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
# The same cases with a loop budget of one iteration: every loop the main
# chunk outlines (src/codegen/outline.c) suspends and resumes on every
# iteration, which must stay unobservable.
add_test(
    NAME test_diff_reference_chunk1
    COMMAND ${CMAKE_COMMAND} -E env L2W_FLAGS=--loop-chunk=1 DIFF_WORK_DIR=${CMAKE_BINARY_DIR}/diff_chunk1
            bash ${CMAKE_SOURCE_DIR}/scripts/diff-test.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
# And through the boxed fallback (-O0), which must match reference Lua too —
# the specialized paths can hide a fallback bug from the default run.
add_test(
    NAME test_diff_reference_o0
    COMMAND ${CMAKE_COMMAND} -E env L2W_FLAGS=-O0 DIFF_WORK_DIR=${CMAKE_BINARY_DIR}/diff_o0
            bash ${CMAKE_SOURCE_DIR}/scripts/diff-test.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)

add_test(
    NAME test_diff_reference_proofs
    COMMAND ${CMAKE_COMMAND} -E env L2W_FLAGS=--check-proofs DIFF_WORK_DIR=${CMAKE_BINARY_DIR}/diff_proofs
            bash ${CMAKE_SOURCE_DIR}/scripts/diff-test.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
# Restartable versions of loops (stmt.c, SpecLoop): every other speculated
# check fails, so each such loop restarts iterations in its generic version.
add_test(
    NAME test_diff_reference_specfail
    COMMAND ${CMAKE_COMMAND} -E env L2W_FLAGS=--spec-fail=2 DIFF_WORK_DIR=${CMAKE_BINARY_DIR}/diff_specfail
            bash ${CMAKE_SOURCE_DIR}/scripts/diff-test.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)
add_test(
    NAME test_check_proofs
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/test_check_proofs.sh
            $<TARGET_FILE:lua2wasm>
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_BINARY_DIR}
)

# --- formatting ---------------------------------------------------------
# `format` rewrites src/ in place; `format-check` fails if anything is unformatted.
# Both are no-ops on machines without clang-format. The .clang-format config and
# the optional .githooks/pre-commit hook (git config core.hooksPath .githooks)
# are the source of truth for C style.
find_program(CLANG_FORMAT NAMES clang-format)
if(CLANG_FORMAT)
    file(GLOB FORMAT_SOURCES CONFIGURE_DEPENDS
        ${CMAKE_SOURCE_DIR}/src/*.c ${CMAKE_SOURCE_DIR}/src/*.h
        ${CMAKE_SOURCE_DIR}/src/codegen/*.c ${CMAKE_SOURCE_DIR}/src/codegen/*.h)
    add_custom_target(format
        COMMAND ${CLANG_FORMAT} -i ${FORMAT_SOURCES}
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "clang-format -i src/*.{c,h} src/codegen/*.{c,h}")
    add_custom_target(format-check
        COMMAND ${CLANG_FORMAT} --dry-run -Werror ${FORMAT_SOURCES}
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "clang-format --dry-run -Werror (fails if unformatted)")
endif()
