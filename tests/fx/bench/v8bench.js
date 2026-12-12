// Run with ELECTRON_RUN_AS_NODE=1 on both builds of VS Code.
// v8bench.js [richards|deltablue|navier|churn|all] [positive iteration count]
// Expects a chromium/octane checkout under artifacts/octane or OCTANE_DIR.
// These are equal-work timing loops, not Octane scores.
'use strict';

const fs = require('fs');
const path = require('path');
const vm = require('vm');

const root = process.env.OCTANE_DIR || path.resolve(__dirname, '../../../artifacts/octane');
const selected = process.argv[2] || 'all';
const iterations = process.argv[3] === undefined ? undefined : Number(process.argv[3]);
if (!['richards', 'deltablue', 'navier', 'churn', 'all'].includes(selected) ||
    process.argv.length > 4 || (iterations !== undefined &&
    (!Number.isSafeInteger(iterations) || iterations < 1))) {
    throw new Error('expected a benchmark name and optional positive iteration count');
}

console.log('ENGINE', JSON.stringify({arch: process.arch, platform: process.platform, ...process.versions}));
for (const name of ['base', 'richards', 'deltablue', 'navier-stokes']) {
    const file = path.join(root, name + '.js');
    vm.runInThisContext(fs.readFileSync(file, 'utf8'), {filename: file});
}
// DeltaBlue signals a failed constraint through alert().
global.alert = message => { throw new Error(message); };

function measure(name, warm, defaultCount, run, check) {
    if (selected !== 'all' && selected !== name) return;
    const n = iterations ?? defaultCount;
    if (name === 'navier') setupNavierStokes();
    const start = process.hrtime.bigint();
    for (let i = 0; i < warm; ++i) run(i);
    const ready = process.hrtime.bigint();
    for (let i = 0; i < n; ++i) run(i);
    const end = process.hrtime.bigint();
    console.log('V8TIME', JSON.stringify({
        name, warm, n, warmMs: Number(ready - start) * 1e-6,
        ms: Number(end - ready) * 1e-6, check: check()
    }));
    if (name === 'navier') tearDownNavierStokes();
}

// runRichards checks the scheduler's counters on every iteration.
measure('richards', 500, 1000, runRichards, () => [EXPECTED_QUEUE_COUNT, EXPECTED_HOLD_COUNT]);
measure('deltablue', 200, 3000, deltaBlue, () => planner.currentMark);
measure('navier', 40, 1000, runNavierStokes, () => {
    let hash = 2166136261;
    for (const x of solver.getDens()) {
        if (!Number.isFinite(x)) throw new Error('non-finite density');
        hash = Math.imul(hash ^ Math.round(x * 1e6), 16777619);
    }
    return [nsFrameCounter, hash];
});

// Separate synthetic workload exercising generation of many small functions.
let sum = 0;
measure('churn', 100, 10000, i => {
    sum = (sum + Function('x', 'return (x*37+' + i + ')|0')(i)) | 0;
}, () => sum);
