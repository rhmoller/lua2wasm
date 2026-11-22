// node --test: every literal the runtime prelude addresses by absolute offset
// into the $str_data slab — the `(i32.const off) (i32.const len)` operands of
// $lit / $throw_lit / $throw_lit_at / $for_error / $os_date_field /
// $os_date_set_int and of `array.new_data … $str_data` — must lie inside one
// entry of LITERAL_SLAB in src/codegen/module.c, and every entry must be used
// (by the prelude, or by codegen through slab_ref). The slab's own consistency
// (offsets contiguous, bytes matching LITERAL_PREFIX) is checked by
// verify_literal_slab at compile time; this closes the other side: an edit
// that shifts the slab under an offset the prelude still uses, or leaves an
// entry nothing reads.
import { test } from "node:test";
import assert from "node:assert/strict";
import { readFileSync, readdirSync } from "node:fs";
import { fileURLToPath } from "node:url";

const root = fileURLToPath(new URL("..", import.meta.url));
const codegen = readFileSync(`${root}src/codegen/module.c`, "utf8");
const preludeDir = `${root}runtime/prelude/`;
const prelude = readdirSync(preludeDir)
    .filter(f => f.endsWith(".wat"))
    .map(f => readFileSync(preludeDir + f, "utf8"))
    .join("\n");
const codegenDir = `${root}src/codegen/`;
const codegenSources = readdirSync(codegenDir)
    .filter(f => f.endsWith(".c"))
    .map(f => readFileSync(codegenDir + f, "utf8"))
    .join("\n");

function slabEntries() {
    const start = codegen.indexOf("LITERAL_SLAB[] = {");
    const table = codegen.slice(start, codegen.indexOf("};", start));
    return [...table.matchAll(/\{(\d+), "((?:[^"\\]|\\.)*)"\}/g)].map(m => ({
        off: Number(m[1]),
        text: JSON.parse(`"${m[2]}"`),
    }));
}

function preludeRefs() {
    const code = prelude.split("\n").map(l => l.split(";;")[0]).join("\n");
    const pair = String.raw`\(i32\.const (\d+)\)\s+\(i32\.const (\d+)\)`;
    const arg = String.raw`\(local\.get \$\w+\)\s+`;
    const forms = [
        new RegExp(String.raw`\$(?:lit|throw_lit(?:_at)?)\s+` + pair, "g"),
        new RegExp(String.raw`\$str_data\s+` + pair, "g"),
        new RegExp(String.raw`\$(?:for_error|os_date_field)\s+` + arg + pair, "g"),
        new RegExp(String.raw`\$os_date_set_int\s+` + arg + arg + pair, "g"),
    ];
    return forms.flatMap(re => [...code.matchAll(re)].map(m => ({ off: Number(m[1]), len: Number(m[2]), at: m[0] })));
}

test("the slab table parses", () => {
    const entries = slabEntries();
    assert.ok(entries.length > 40, `only ${entries.length} slab entries found`);
    assert.equal(entries[0].off, 0);
});

test("every prelude literal reference lies inside one slab entry", () => {
    const entries = slabEntries();
    const refs = preludeRefs();
    assert.ok(refs.length > 50, `only ${refs.length} literal references found`);
    for (const r of refs) {
        const inside = entries.some(e => e.off <= r.off && r.off + r.len <= e.off + e.text.length);
        assert.ok(inside, `${r.at} addresses bytes ${r.off}..${r.off + r.len}, which span no single slab entry`);
    }
});

test("every slab entry is used", () => {
    const refs = preludeRefs();
    const named = new Set([...codegenSources.matchAll(/slab_ref\("((?:[^"\\]|\\.)*)"\)/g)].map(m => JSON.parse(`"${m[1]}"`)));
    for (const e of slabEntries()) {
        const used = named.has(e.text) || refs.some(r => e.off <= r.off && r.off + r.len <= e.off + e.text.length);
        assert.ok(used, `slab entry ${e.off} ${JSON.stringify(e.text)} is never read: drop it from LITERAL_SLAB`);
    }
});
