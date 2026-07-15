// P1 server integration tests: convergence through the real server over real
// sockets, offline/reconnect, late join, durability across server restart,
// presence fan-out, auth rejection.
import { test, before, after } from 'node:test'
import assert from 'node:assert/strict'
import * as fs from 'node:fs'
import * as os from 'node:os'
import * as path from 'node:path'
import * as Y from 'yjs'
import { SyncServer } from '../src/server.js'
import { SyncClient } from '../src/client.js'

const dataDir = fs.mkdtempSync(path.join(os.tmpdir(), 'daw-oplog-'))
let server: SyncServer
let url: string

before(async () => {
  server = new SyncServer({ port: 0, dataDir })
  url = `ws://127.0.0.1:${await server.listening()}`
})
after(async () => {
  await server.close()
  fs.rmSync(dataDir, { recursive: true, force: true })
})

const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms))

async function settle(fn: () => boolean, timeoutMs = 2000): Promise<void> {
  const t0 = Date.now()
  while (!fn()) {
    if (Date.now() - t0 > timeoutMs) throw new Error('settle timeout')
    await sleep(10)
  }
}

const proj = (c: SyncClient) => c.doc.getMap('project')
// canonical (key-sorted) serialization: Y.Map.toJSON key order reflects local
// insertion order and legitimately differs across converged replicas
function canonical(v: unknown): string {
  if (Array.isArray(v)) return `[${v.map(canonical).join(',')}]`
  if (v !== null && typeof v === 'object') {
    const o = v as Record<string, unknown>
    return `{${Object.keys(o).sort().map((k) => `${JSON.stringify(k)}:${canonical(o[k])}`).join(',')}}`
  }
  return JSON.stringify(v)
}
const json = (c: SyncClient) => canonical(proj(c).toJSON())

function makeClient(projectId: string, userId: string, doc?: Y.Doc): SyncClient {
  return new SyncClient({ url, projectId, userId, token: 'test-token', doc })
}

test('two clients converge through the server', async () => {
  const a = makeClient('p1', 'alice')
  const b = makeClient('p1', 'bob')
  await a.connect()
  await b.connect()

  a.transact(() => proj(a).set('tempo', 128))
  b.transact(() => proj(b).set('name', 'Demo Song'))
  await settle(() => proj(a).get('name') === 'Demo Song' && proj(b).get('tempo') === 128)
  assert.equal(json(a), json(b))

  await a.disconnect()
  await b.disconnect()
})

test('offline edits merge on reconnect (state-vector catch-up both ways)', async () => {
  const a = makeClient('p2', 'alice')
  const b = makeClient('p2', 'bob')
  await a.connect()
  await b.connect()
  a.transact(() => proj(a).set('base', 1))
  await settle(() => proj(b).get('base') === 1)

  // b goes offline; both keep editing
  await b.disconnect()
  b.transact(() => proj(b).set('offlineEdit', 'from-bob'))
  a.transact(() => proj(a).set('onlineEdit', 'from-alice'))
  await settle(() => proj(a).get('onlineEdit') === 'from-alice')
  assert.equal(proj(a).get('offlineEdit'), undefined) // not yet visible

  // reconnect with the same replica
  const b2 = makeClient('p2', 'bob', b.doc)
  await b2.connect()
  await settle(() =>
    proj(a).get('offlineEdit') === 'from-bob' && proj(b2).get('onlineEdit') === 'from-alice')
  assert.equal(json(a), json(b2))

  await a.disconnect()
  await b2.disconnect()
})

test('late joiner converges from op log alone (originals gone)', async () => {
  const a = makeClient('p3', 'alice')
  await a.connect()
  a.transact(() => {
    const tracks = new Y.Map()
    proj(a).set('tracks', tracks)
  })
  a.transact(() => (proj(a).get('tracks') as Y.Map<unknown>).set('t1', 'guitar'))
  await sleep(50) // let updates reach the log
  await a.disconnect() // author leaves entirely

  const late = makeClient('p3', 'carol')
  await late.connect()
  await settle(() => (proj(late).get('tracks') as Y.Map<unknown> | undefined)?.get('t1') === 'guitar')
  await late.disconnect()
})

test('op log survives server restart (durability)', async () => {
  const a = makeClient('p4', 'alice')
  await a.connect()
  a.transact(() => proj(a).set('survives', 'restart'))
  await sleep(50)
  await a.disconnect()

  await server.close()
  server = new SyncServer({ port: 0, dataDir }) // same dataDir, fresh process state
  url = `ws://127.0.0.1:${await server.listening()}`

  const b = makeClient('p4', 'bob')
  await b.connect()
  await settle(() => proj(b).get('survives') === 'restart')
  await b.disconnect()
})

test('presence fans out with server-authoritative userId and clears on leave', async () => {
  const a = makeClient('p5', 'alice')
  const b = makeClient('p5', 'bob')
  await a.connect()
  await b.connect()

  a.sendPresence({ userId: 'spoofed!', playhead: 42, cursor: { trackId: 't1', tick: 960 } })
  await settle(() => b.presence.has('alice'))
  assert.equal(b.presence.get('alice')?.playhead, 42)
  assert.ok(!b.presence.has('spoofed!'), 'server must overwrite client-claimed userId')

  await a.disconnect()
  await settle(() => !b.presence.has('alice'))
  await b.disconnect()
})

test('EARLIER joiner learns a LATER joiner\'s color (join announce + tagged presence)', async () => {
  const early = makeClient('p5b', 'early-bird')
  await early.connect()

  const late = makeClient('p5b', 'late-comer')
  await late.connect()

  // join announcement alone must deliver the color (before any cursor move)
  await settle(() => early.peers.has('late-comer'))
  const announced = early.peers.get('late-comer')?.color ?? ''
  assert.match(announced, /^#/, 'early joiner got the late joiner\'s color from the join announce')

  // and the cursor presence itself is color-tagged too
  late.sendPresence({ cursor: { trackId: 't1', tick: 0 } })
  await settle(() => early.presence.has('late-comer'))
  assert.equal((early.presence.get('late-comer') as { color?: string }).color, announced)

  await early.disconnect()
  await late.disconnect()
})

test('empty token is rejected', async () => {
  const bad = new SyncClient({ url, projectId: 'p6', userId: 'mallory', token: '' })
  await assert.rejects(() => bad.connect(), /auth/)
})

test('projects are isolated', async () => {
  const a = makeClient('iso-1', 'alice')
  const b = makeClient('iso-2', 'bob')
  await a.connect()
  await b.connect()
  a.transact(() => proj(a).set('secret', 'p1-only'))
  await sleep(100)
  assert.equal(proj(b).get('secret'), undefined)
  await a.disconnect()
  await b.disconnect()
})
