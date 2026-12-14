// Checks the WebAssembly build against the trip times the same core gave on QNX OS 8.0.5
// on Graviton3, for the same faults:
//   3PH at 2 km, 0 ohm: 50 in 10.25 ms    (evidence/hw/2026-12-14-graviton/02-scenarios.txt)
//   3PH at 5 km, 0 ohm: 51 in 403.75 ms   (the 51 repeats in the same file, fault 3PH 0.5 0 0 temp)
//   3PH at 5 km, 0.01 ohm: 51 in 404 ms   (the recorded kill run, web/sessions/standby-kill.json)
// Usage: node web/sim/check.mjs
import { readFileSync } from "node:fs";
const m = new WebAssembly.Module(readFileSync(new URL("./gt_sim.wasm", import.meta.url)));
const imp = {};
for (const i of WebAssembly.Module.imports(m)) (imp[i.module] = imp[i.module] || {})[i.name] = () => 52;
const EL = ["", "50", "51", "50BF", "79"];
function trip(loc, rf) {
  const x = new WebAssembly.Instance(m, imp).exports;
  if (x.sim_init(1) !== 0) throw new Error("init failed");
  x.sim_run(8000); x.sim_ev_clear();
  x.sim_fault(1, loc, rf, 0, 0);
  x.sim_run(8000);
  const n = x.sim_ev_count(), v = new DataView(x.memory.buffer, x.sim_ev_ptr(), n * 32);
  for (let k = 0; k < n; k++) if (v.getInt32(k * 32 + 16, true) === 2) return { el: EL[v.getInt32(k * 32 + 20, true)], ms: (v.getFloat64(k * 32, true) - v.getFloat64(k * 32 + 8, true)) / 1e6 };
  return null;
}
let bad = 0;
for (const [loc, rf, el, ms] of [[0.2, 0, "50", 10.25], [0.5, 0, "51", 403.75], [0.5, 0.01, "51", 404]]) {
  const t = trip(loc, rf);
  const ok = t && t.el === el && Math.abs(t.ms - ms) < 1e-6;
  console.log(`${ok ? "PASS" : "FAIL"}  3PH at ${loc * 10} km, ${rf} ohm: ${t ? t.el + " in " + t.ms + " ms" : "no trip"} (QNX: ${el} in ${ms} ms)`);
  if (!ok) bad++;
}
process.exit(bad ? 1 : 0);
