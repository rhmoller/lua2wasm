// Field access on V8, four ways (docs/design/26-table-layouts.md, "What it is
// worth"): a statically typed layout struct, the same struct reached through
// anyref plus a ref.cast, a shape-guarded f64 array, and today's path (shape
// guard, anyref slots, a $LuaFloat box per store). Each iteration does four
// field reads and two writes on one of eight objects.
//
//   build/wat2wasm bench/micro/field-access.wat -o /tmp/fa.wasm
//   node bench/micro/field-access.mjs /tmp/fa.wasm
import { readFileSync } from "node:fs";
const { instance } = await WebAssembly.instantiate(readFileSync(process.argv[2]));
const N = 50_000_000;
for (const name of ["typed", "cast", "farr", "boxed"]) {
    const f = instance.exports[name];
    f(1_000_000); f(1_000_000); // tier up
    let best = Infinity;
    for (let r = 0; r < 5; r++) {
        const t = performance.now();
        f(N);
        best = Math.min(best, performance.now() - t);
    }
    console.log(`${name.padEnd(6)} ${(best * 1e6 / N).toFixed(2)} ns/iteration`);
}
