// diff-speed v2: a native driver with a dependency-free JS fallback.
//
// The harness runs `node /bot/main.ts` (node22). It reads every case from
// /input/cases.json, answers each one, and writes /output/answers.json.
//
// Fast path: diff.node's runAll parses the cases JSON, diffs every case and
// escapes the answers in C (diff.c / native.c) — no JSON.parse / JSON.stringify
// of the multi-megabyte texts. If the native module cannot load or throws
// (wrong architecture, old libc, ...), the entry falls back to solve.js's
// run() — the same algorithm in dependency-free JS — with the baseline driver,
// so the entry stays correct, just slower.

import { readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { setFlagsFromString } from 'node:v8';
import { createRequire } from 'node:module';

// V8's incremental marking off, set before anything else runs (the rules: the
// house baseline runs with --no-incremental-marking, and an entry may tune V8's
// flags too).
setFlagsFromString('--no-incremental-marking');

const INPUT_DIR = process.env.MAKEFUN_INPUT_DIR ?? '/input';
const OUTPUT_DIR = process.env.MAKEFUN_OUTPUT_DIR ?? '/output';

const casesBuf = readFileSync(join(INPUT_DIR, 'cases.json'));

let outBuf: Buffer | null = null;
try {
  const require = createRequire(import.meta.url);
  const native = require('./diff.node') as { runAll: (b: Buffer) => Buffer };
  outBuf = native.runAll(casesBuf);
} catch {
  outBuf = null;
}

if (outBuf === null) {
  const { run } = (await import(new URL('./solve.js', import.meta.url).href)) as { run: (input: unknown) => unknown };
  const cases = JSON.parse(casesBuf.toString('utf8')) as { id: string; input: unknown }[];
  const answers: unknown[] = [];
  for (const c of cases) answers.push(run(c.input));
  outBuf = Buffer.from(JSON.stringify(answers));
}

writeFileSync(join(OUTPUT_DIR, 'answers.json'), outBuf);
