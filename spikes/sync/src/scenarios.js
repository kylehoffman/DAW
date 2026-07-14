// P0-S scenarios: convergence, conflicts, ordering, partitions, op-rate
// measurement, per-user undo. Run: node src/scenarios.js
import * as Y from 'yjs'
import { Relay, converged, snapshot, check, section, summary, kb } from './harness.js'
import { initProject, addTrack, addClip, addPluginSlot, ordered, ordBetween } from './schema.js'

// ---------------------------------------------------------------- scenario 1
section('1. Concurrent edits on different fields/clips converge')
{
  const relay = new Relay()
  const A = relay.join('A')
  const B = relay.join('B')
  initProject(A.doc)
  addTrack(A.doc, { id: 't1', name: 'Guitar', ord: 1 })
  addClip(A.doc, 't1', { id: 'c1', start: 0, length: 4 })
  addClip(A.doc, 't1', { id: 'c2', start: 8, length: 4 })
  relay.pump()

  // A moves c1 while B trims c2 and renames the track — all concurrent
  A.doc.getMap('project').get('tracks').get('t1').get('clips').get('c1').set('start', 16)
  B.doc.getMap('project').get('tracks').get('t1').get('clips').get('c2').set('length', 2)
  B.doc.getMap('project').get('tracks').get('t1').set('name', 'Lead Guitar')
  relay.pump()

  check('replicas converged', converged(A, B))
  const t1 = A.doc.getMap('project').get('tracks').get('t1')
  check('c1.start=16 and c2.length=2 both applied',
    t1.get('clips').get('c1').get('start') === 16 &&
    t1.get('clips').get('c2').get('length') === 2)
}

// ---------------------------------------------------------------- scenario 2
section('2. Same-field conflict resolves to one winner (LWW)')
{
  const relay = new Relay()
  const A = relay.join('A')
  const B = relay.join('B')
  initProject(A.doc)
  addTrack(A.doc, { id: 't1', name: 'Drums', ord: 1 })
  addClip(A.doc, 't1', { id: 'c1', start: 0, length: 4 })
  relay.pump()

  A.doc.getMap('project').get('tracks').get('t1').get('clips').get('c1').set('start', 10)
  B.doc.getMap('project').get('tracks').get('t1').get('clips').get('c1').set('start', 20)
  relay.pump()

  const sA = A.doc.getMap('project').get('tracks').get('t1').get('clips').get('c1').get('start')
  check('replicas converged', converged(A, B))
  check('single winner picked', sA === 10 || sA === 20, `start=${sA}`)
  console.log('  note: v1 product prevents this case entirely via per-clip locks (§3.1)')
}

// ---------------------------------------------------------------- scenario 3
section('3. Track ordering: Y.Array concurrent move vs fractional index')
{
  // 3a. The naive Y.Array approach: move = delete + reinsert
  const relay = new Relay()
  const A = relay.join('A')
  const B = relay.join('B')
  {
    const arr = A.doc.getMap('project').set('trackOrder', new Y.Array())
    arr.insert(0, ['t1', 't2', 't3'])
  }
  relay.pump()
  const move = (client, from, to) => {
    const arr = client.doc.getMap('project').get('trackOrder')
    client.doc.transact(() => {
      const v = arr.get(from)
      arr.delete(from, 1)
      arr.insert(to, [v])
    })
  }
  move(A, 0, 2) // A moves t1 to the end
  move(B, 0, 1) // B concurrently moves t1 to the middle
  relay.pump()
  const after = A.doc.getMap('project').get('trackOrder').toArray()
  check('Y.Array move duplicates under concurrency (expected failure mode)',
    after.filter((x) => x === 't1').length === 2,
    `order=[${after}]`)

  // 3b. Fractional-index order on a Y.Map: same concurrent intent
  const relay2 = new Relay()
  const C = relay2.join('C')
  const D = relay2.join('D')
  initProject(C.doc)
  addTrack(C.doc, { id: 't1', name: 'a', ord: 1 })
  addTrack(C.doc, { id: 't2', name: 'b', ord: 2 })
  addTrack(C.doc, { id: 't3', name: 'c', ord: 3 })
  relay2.pump()
  const tracksC = C.doc.getMap('project').get('tracks')
  const tracksD = D.doc.getMap('project').get('tracks')
  tracksC.get('t1').set('ord', ordBetween(3, null)) // C: t1 after t3
  tracksD.get('t1').set('ord', ordBetween(2, 3))    // D: t1 between t2,t3
  relay2.pump()
  const orderC = ordered(tracksC).map((t) => t.get('id'))
  const orderD = ordered(tracksD).map((t) => t.get('id'))
  check('fractional index: converged, no duplicates',
    JSON.stringify(orderC) === JSON.stringify(orderD) && orderC.length === 3,
    `order=[${orderC}]`)
}

// ---------------------------------------------------------------- scenario 4
section('4. Offline edit + reconnect merges (state-vector reconciliation)')
{
  const relay = new Relay()
  const A = relay.join('A')
  const B = relay.join('B')
  initProject(A.doc)
  addTrack(A.doc, { id: 't1', name: 'Bass', ord: 1 })
  addClip(A.doc, 't1', { id: 'c1', start: 0, length: 4 })
  relay.pump()

  relay.setOnline(B, false)
  // B edits offline; A keeps working online
  B.doc.getMap('project').get('tracks').get('t1').get('clips').get('c1').set('gain', -6)
  addClip(B.doc, 't1', { id: 'c-offline', start: 32, length: 8 })
  addTrack(A.doc, { id: 't2', name: 'Keys', ord: 2 })
  A.doc.getMap('project').get('tracks').get('t1').set('name', 'Bass DI')
  relay.pump() // B misses all of this

  relay.reconnect(B)
  check('replicas converged after reconnect', converged(A, B))
  const p = A.doc.getMap('project')
  check('offline clip + online track both present',
    p.get('tracks').get('t1').get('clips').has('c-offline') && p.get('tracks').has('t2'))
}

// ---------------------------------------------------------------- scenario 5
section('5. Op-rate / size measurement (exaggerated session)')
{
  const relay = new Relay()
  const A = relay.join('A')
  const B = relay.join('B')
  initProject(A.doc)
  for (let t = 0; t < 32; t++) {
    addTrack(A.doc, { id: `t${t}`, name: `Track ${t}`, ord: t })
    for (let c = 0; c < 16; c++) {
      addClip(A.doc, `t${t}`, { id: `t${t}c${c}`, start: c * 4, length: 4 })
    }
    addPluginSlot(A.doc, `t${t}`, { id: `t${t}p0`, name: 'Archetype Tim Henson X', vendor: 'Neural DSP', ord: 0, ownerUserId: 'kyle' })
  }
  relay.pump()
  const buildBytes = relay.stats.bytes
  console.log(`  build: 32 tracks / 512 clips / 32 plugin slots — ${kb(buildBytes)} total updates`)

  // Param stream: automation-write-like burst, 10k param sets
  const t0 = performance.now()
  const before = relay.stats
  const preBytes = before.bytes
  const preUpdates = before.updates
  const params = A.doc.getMap('project').get('tracks').get('t0').get('chain').get('t0p0').get('params')
  for (let i = 0; i < 10_000; i++) {
    params.set('gain', Math.sin(i / 100))
  }
  relay.pump()
  const dt = performance.now() - t0
  const dBytes = relay.stats.bytes - preBytes
  const dUpdates = relay.stats.updates - preUpdates
  console.log(`  param burst: 10,000 sets in ${dt.toFixed(0)} ms — ${dUpdates} updates, ${kb(dBytes)} (${(dBytes / dUpdates).toFixed(1)} B/op avg)`)

  const fullState = Y.encodeStateAsUpdate(A.doc)
  console.log(`  late-joiner full state after all of the above: ${kb(fullState.byteLength)}`)
  check('replicas converged', converged(A, B))
  check('10k ops/burst handled well under 5 s', dt < 5000, `${dt.toFixed(0)} ms`)
  check('late-join state stays compact (<2 MB)', fullState.byteLength < 2 * 1024 * 1024)
}

// ---------------------------------------------------------------- scenario 6
section('6. Per-user undo: author-tagged origins + selective inverse')
{
  const relay = new Relay()
  const A = relay.join('A')
  const B = relay.join('B')
  initProject(A.doc)
  addTrack(A.doc, { id: 't1', name: 'Vox', ord: 1 })
  addClip(A.doc, 't1', { id: 'c1', start: 0, length: 4 })
  addClip(A.doc, 't1', { id: 'c2', start: 8, length: 4 })
  relay.pump()

  // Author-tagged: each client transacts with its own origin; the
  // UndoManager tracks only the local origin => per-user undo.
  const originA = 'user:A'
  const originB = 'user:B'
  const clipsA = A.doc.getMap('project').get('tracks').get('t1').get('clips')
  const clipsB = B.doc.getMap('project').get('tracks').get('t1').get('clips')
  const undoA = new Y.UndoManager(clipsA, { trackedOrigins: new Set([originA]), captureTimeout: 0 })

  // Interleave: A moves c1, B moves c2, A trims c1, B gains c2
  A.doc.transact(() => clipsA.get('c1').set('start', 100), originA)
  relay.pump()
  B.doc.transact(() => clipsB.get('c2').set('start', 200), originB)
  relay.pump()
  A.doc.transact(() => clipsA.get('c1').set('length', 2), originA)
  relay.pump()
  B.doc.transact(() => clipsB.get('c2').set('gain', -3), originB)
  relay.pump()

  undoA.undo() // should revert only A's trim (length 2 -> 4)
  relay.pump()
  let c1 = clipsA.get('c1')
  let c2 = clipsA.get('c2')
  check('A undo #1 reverts only A trim', c1.get('length') === 4 && c1.get('start') === 100)
  check("B's interleaved edits untouched", c2.get('start') === 200 && c2.get('gain') === -3)

  undoA.undo() // should revert A's move (start 100 -> 0)
  relay.pump()
  c1 = clipsA.get('c1')
  check('A undo #2 reverts A move, skipping B ops', c1.get('start') === 0)
  check('replicas converged after selective undo', converged(A, B))

  undoA.redo()
  relay.pump()
  check('redo restores A move', clipsA.get('c1').get('start') === 100)
}

// ---------------------------------------------------------------- scenario 7
section('7. Undo vs concurrent overwrite (lock-collision analogue)')
{
  // A sets a value, B overwrites the same field, then A undoes.
  // Documents what "undo collides with someone else's later edit" does.
  const relay = new Relay()
  const A = relay.join('A')
  const B = relay.join('B')
  initProject(A.doc)
  addTrack(A.doc, { id: 't1', name: 'Synth', ord: 1 })
  addClip(A.doc, 't1', { id: 'c1', start: 0, length: 4 })
  relay.pump()

  const clipsA = A.doc.getMap('project').get('tracks').get('t1').get('clips')
  const clipsB = B.doc.getMap('project').get('tracks').get('t1').get('clips')
  const undoA = new Y.UndoManager(clipsA, { trackedOrigins: new Set(['user:A']), captureTimeout: 0 })

  A.doc.transact(() => clipsA.get('c1').set('start', 50), 'user:A')
  relay.pump()
  B.doc.transact(() => clipsB.get('c1').set('start', 75), 'user:B') // B wins later
  relay.pump()
  undoA.undo()
  relay.pump()

  const s = clipsA.get('c1').get('start')
  console.log(`  after A-undo of an overwritten edit: start=${s}`)
  check('replicas converged', converged(A, B))
  check("undo of an overwritten key is a no-op — B's later edit survives", s === 75)
  console.log("  observed: Yjs UndoManager does NOT stomp B's later overwrite of the same key —")
  console.log('  exactly the safe behavior §7.3 wants; product adds a "nothing to undo here"')
  console.log('  surface, and per-clip locks prevent most of these interleavings anyway')
}

// ---------------------------------------------------------------- scenario 8
section('8. Fractional-index tie: concurrent inserts at the same position')
{
  const relay = new Relay()
  const A = relay.join('A')
  const B = relay.join('B')
  initProject(A.doc)
  addTrack(A.doc, { id: 't1', name: 'a', ord: 1 })
  addTrack(A.doc, { id: 't2', name: 'b', ord: 2 })
  relay.pump()

  // Both clients concurrently insert "between t1 and t2" => identical ord 1.5
  addTrack(A.doc, { id: 'tA', name: 'from A', ord: ordBetween(1, 2) })
  addTrack(B.doc, { id: 'tB', name: 'from B', ord: ordBetween(1, 2) })
  relay.pump()

  const orderA = ordered(A.doc.getMap('project').get('tracks')).map((t) => t.get('id'))
  const orderB = ordered(B.doc.getMap('project').get('tracks')).map((t) => t.get('id'))
  check('equal ords resolve to identical order on all replicas (id tiebreak)',
    JSON.stringify(orderA) === JSON.stringify(orderB),
    `A=[${orderA}] B=[${orderB}]`)
  check('no entries lost', orderA.length === 4)
}

// ---------------------------------------------------------------- scenario 9
section('9. True late joiner: third client joins after history exists')
{
  const relay = new Relay()
  const A = relay.join('A')
  const B = relay.join('B')
  initProject(A.doc)
  addTrack(A.doc, { id: 't1', name: 'Guitar', ord: 1 })
  addClip(A.doc, 't1', { id: 'c1', start: 0, length: 4 })
  relay.pump()
  B.doc.getMap('project').get('tracks').get('t1').get('clips').get('c1').set('gain', -4)
  relay.pump()

  const C = relay.join('C') // fresh doc, no history
  relay.reconnect(C)        // state-vector catch-up, as a real join would do
  check('late joiner converges from catch-up alone', converged(A, B, C))
  // ...and can immediately edit
  C.doc.getMap('project').get('tracks').get('t1').set('name', 'Gtr (renamed by C)')
  relay.pump()
  check('late joiner edits propagate to originals', converged(A, B, C))
}

// --------------------------------------------------------------- scenario 10
section('10. Structural undo: delete-clip vs concurrent edit, then undo delete')
{
  // The §7.3 danger case the field-level tests do not cover: A deletes a
  // clip (removing a nested Y.Map subtree) while B concurrently edits inside
  // that subtree; then A undoes the delete. Documents exactly what survives.
  const relay = new Relay()
  const A = relay.join('A')
  const B = relay.join('B')
  initProject(A.doc)
  addTrack(A.doc, { id: 't1', name: 'Keys', ord: 1 })
  addClip(A.doc, 't1', { id: 'c1', start: 0, length: 4, gain: 0 })
  relay.pump()

  const clipsA = A.doc.getMap('project').get('tracks').get('t1').get('clips')
  const clipsB = B.doc.getMap('project').get('tracks').get('t1').get('clips')
  const undoA = new Y.UndoManager(clipsA, { trackedOrigins: new Set(['user:A']), captureTimeout: 0 })

  // concurrent: A deletes c1, B tweaks c1.gain
  A.doc.transact(() => clipsA.delete('c1'), 'user:A')
  B.doc.transact(() => clipsB.get('c1').set('gain', -9), 'user:B')
  relay.pump()
  check('delete vs nested-edit converges (delete wins)', converged(A, B) && !clipsA.has('c1'))

  undoA.undo() // restore the deleted clip
  relay.pump()
  const restored = clipsA.get('c1')
  check('undo restores the deleted clip on all replicas', restored != null && converged(A, B))
  if (restored != null) {
    console.log(`  restored clip content: ${JSON.stringify(restored.toJSON())}`)
    check('restored clip retains its field content (start/length/etc.)',
      restored.get('start') === 0 && restored.get('length') === 4,
      `start=${restored.get('start')} length=${restored.get('length')}`)
  }
}

// -------------------------------------------------------------- scenario 10b
section('10b. Same structural undo with gc:false docs')
{
  const relay = new Relay()
  const A = relay.join('A', { gc: false })
  const B = relay.join('B', { gc: false })
  initProject(A.doc)
  addTrack(A.doc, { id: 't1', name: 'Keys', ord: 1 })
  addClip(A.doc, 't1', { id: 'c1', start: 0, length: 4, gain: 0 })
  relay.pump()

  const clipsA = A.doc.getMap('project').get('tracks').get('t1').get('clips')
  const clipsB = B.doc.getMap('project').get('tracks').get('t1').get('clips')
  const undoA = new Y.UndoManager(clipsA, { trackedOrigins: new Set(['user:A']), captureTimeout: 0 })
  // identical sequence to scenario 10: concurrent delete + nested edit
  A.doc.transact(() => clipsA.delete('c1'), 'user:A')
  B.doc.transact(() => clipsB.get('c1').set('gain', -9), 'user:B')
  relay.pump()
  undoA.undo()
  relay.pump()

  const restored = clipsA.get('c1')
  console.log(`  restored clip content: ${restored ? JSON.stringify(restored.toJSON()) : 'null'}`)
  // Finding: the concurrently-overwritten key is lost EVEN WITH gc:false —
  // the loss is inherent to CRDT undo-of-delete (the peer's newer item lives
  // inside the deleted subtree; undo only resurrects the tracked delete's own
  // items). GC is not the culprit; explicit inverse ops are the fix.
  check('gc:false does NOT preserve a concurrently-overwritten key (inherent to CRDT undo)',
    restored != null && restored.get('start') === 0 && restored.get('length') === 4
      && restored.get('gain') === undefined && converged(A, B),
    restored ? `gain=${restored.get('gain')} (lost either way)` : 'clip missing')
  console.log('  product rule confirmed (C2/DEVELOPMENT §6): structural delete ops MUST ship an')
  console.log('  explicit inverse (plain-data snapshot at delete time); per-clip locks (§3.1)')
  console.log('  prevent the concurrent-edit half of this scenario in normal operation')
}

summary()
