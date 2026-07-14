// JS side of the C++<->JS CRDT interop test (client/tests/crdt_tests.cpp).
//
// Usage: node interop.mjs <dir>
//   reads  <dir>/cpp-update.bin   (full-state update exported by the C++ yrs doc)
//   writes <dir>/js-update.bin    (full state after JS edits)
//          <dir>/js-report.json   (verification results for the C++ side to print)
//
// Convergence is checked format-independently: each side verifies the other
// has nothing it is missing (empty diff both ways), rather than comparing
// JSON strings across two serializers.

// Phase 2 — `node interop.mjs <dir> verify`:
//   reads  <dir>/js-update.bin + <dir>/cpp-final.bin (C++ state post-merge)
//   checks that C++'s merged state adds nothing to (and lost nothing from)
//   the JS replica — same-serializer comparison, so it's exact.

import * as Y from 'yjs'
import { readFileSync, writeFileSync } from 'node:fs'
import { join } from 'node:path'

const dir = process.argv[2]
const report = { checks: [], failures: 0 }
const check = (cond, label, detail = '') => {
  report.checks.push({ pass: !!cond, label, detail: String(detail) })
  if (!cond) report.failures++
}

const canonical = (v) => Array.isArray(v)
  ? `[${v.map(canonical).join(',')}]`
  : v !== null && typeof v === 'object'
    ? `{${Object.keys(v).sort().map((k) => `${JSON.stringify(k)}:${canonical(v[k])}`).join(',')}}`
    : JSON.stringify(v)

if (process.argv[3] === 'verify') {
  const jsDoc = new Y.Doc({ gc: true })
  Y.applyUpdate(jsDoc, new Uint8Array(readFileSync(join(dir, 'js-update.bin'))), 'remote')
  const before = canonical(jsDoc.getMap('project').toJSON())
  Y.applyUpdate(jsDoc, new Uint8Array(readFileSync(join(dir, 'cpp-final.bin'))), 'remote')
  const after = canonical(jsDoc.getMap('project').toJSON())
  check(before === after, 'C++ post-merge state is a no-op on the JS replica (converged)')
  writeFileSync(join(dir, 'js-report2.json'), JSON.stringify(report, null, 2))
  process.exit(report.failures === 0 ? 0 : 1)
}

// 1. apply the C++-authored update to a fresh JS replica
const doc = new Y.Doc({ gc: true })
const cppUpdate = new Uint8Array(readFileSync(join(dir, 'cpp-update.bin')))
Y.applyUpdate(doc, cppUpdate, 'remote')

// 2. verify the structure written by C++ (schema.js shape)
const project = doc.getMap('project')
const settings = project.get('settings')
const tracks = project.get('tracks')
check(settings?.get('tempo') === 120, 'settings.tempo readable in JS', settings?.get('tempo'))
check(settings?.get('sampleRate') === 48000, 'settings.sampleRate readable in JS')
check(tracks?.size === 2, 'both C++ tracks visible', `size=${tracks?.size}`)

const t1 = tracks?.get('t1')
check(t1?.get('name') === 'Guitar', 'track name string round-trips', t1?.get('name'))
check(t1?.get('ord') === 1, 'track ord number round-trips')
check(t1?.get('mixer')?.get('pan') === 0, 'nested mixer map readable')

const c1 = t1?.get('clips')?.get('c1')
check(c1?.get('start') === 48000, 'clip start int64 round-trips', c1?.get('start'))
check(c1?.get('length') === 96000, 'clip length int64 round-trips')
check(c1?.get('assetRef') === 'asset-guitar-di', 'clip assetRef round-trips')
check(t1?.get('clips')?.get('c2')?.get('assetRef') === null, 'null assetRef round-trips')

// 3. make JS-side edits: move a clip (LWW field), add a track, remove a clip
doc.transact(() => {
  c1.set('start', 24000)                      // move gesture
  c1.set('gain', -6)                          // clip gain
  const t3 = new Y.Map()
  t3.set('id', 't3'); t3.set('name', 'JS Synth'); t3.set('type', 'audio'); t3.set('ord', 3)
  t3.set('clips', new Y.Map()); t3.set('chain', new Y.Map())
  const mixer = new Y.Map(); mixer.set('gain', -3); mixer.set('pan', 0.5)
  t3.set('mixer', mixer)
  tracks.set('t3', t3)
  t1.get('clips').delete('c2')                // structural remove
}, 'user:js-peer')

// 4. hand full state back to C++ (idempotent overlap is fine)
writeFileSync(join(dir, 'js-update.bin'), Y.encodeStateAsUpdate(doc))
writeFileSync(join(dir, 'js-state-vector.bin'), Y.encodeStateVector(doc))
writeFileSync(join(dir, 'js-report.json'), JSON.stringify(report, null, 2))
process.exit(report.failures === 0 ? 0 : 1)
