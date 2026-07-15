// P6 hardening: chaos — the server is killed and restarted (same data dir)
// MID-fuzz while clients keep editing; everyone reconnects and converges
// with zero data loss. Versions saved before the kill survive it.
import { test } from 'node:test'
import assert from 'node:assert/strict'
import * as fs from 'node:fs'
import * as os from 'node:os'
import * as path from 'node:path'
import * as Y from 'yjs'
import { SyncServer } from '../src/server.js'
import { SyncClient } from '../src/client.js'

const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms))
async function settle(fn: () => boolean, timeoutMs = 5000): Promise<void> {
  const t0 = Date.now()
  while (!fn()) {
    if (Date.now() - t0 > timeoutMs) throw new Error('settle timeout')
    await sleep(15)
  }
}
function canonical(v: unknown): string {
  if (Array.isArray(v)) return `[${v.map(canonical).join(',')}]`
  if (v !== null && typeof v === 'object') {
    const o = v as Record<string, unknown>
    return `{${Object.keys(o).sort().map((k) => `${JSON.stringify(k)}:${canonical(o[k])}`).join(',')}}`
  }
  return JSON.stringify(v)
}

test('chaos: server killed mid-session; clients edit through it; zero loss', async () => {
  const dataDir = fs.mkdtempSync(path.join(os.tmpdir(), 'daw-chaos-'))
  let server = new SyncServer({ port: 0, dataDir })
  const port = await server.listening()
  const url = () => `ws://127.0.0.1:${port}`

  const mk = (userId: string, doc?: Y.Doc) =>
    new SyncClient({ url: url(), projectId: 'chaos', userId, token: 't', doc })

  let a = mk('alice')
  let b = mk('bob')
  await a.connect()
  await b.connect()

  a.transact(() => {
    const t = new Y.Map()
    t.set('id', 't1'); t.set('ord', 1); t.set('clips', new Y.Map())
    const tracks = new Y.Map(); tracks.set('t1', t)
    a.doc.getMap('project').set('tracks', tracks)
  })
  await sleep(80)

  // a manual save that must survive the kill
  let savedId = ''
  a.onSaved = (v) => { savedId = (v as { id: string }).id }
  a.sendControl({ type: 'save', name: 'pre-chaos' })
  await settle(() => savedId !== '')

  // ---- kill the server (hard) ------------------------------------------------
  await server.close()

  // clients keep editing against their local replicas (offline-first)
  for (let i = 0; i < 10; i++) {
    a.transact(() => a.doc.getMap('project').set(`a${i}`, i))
    b.transact(() => b.doc.getMap('project').set(`b${i}`, i * 10))
  }

  // ---- restart on the same data dir + same port -------------------------------
  server = new SyncServer({ port, dataDir })
  await server.listening()

  // reconnect with the SAME docs (offline edits push in the welcome flow)
  a = mk('alice', a.doc)
  b = mk('bob', b.doc)
  await a.connect()
  await b.connect()
  await settle(() =>
    canonical(a.doc.getMap('project').toJSON()) === canonical(b.doc.getMap('project').toJSON())
    && a.doc.getMap('project').get('b9') === 90
    && b.doc.getMap('project').get('a9') === 9)

  // a fresh late joiner reconstructs EVERYTHING from the durable log
  const late = mk('late')
  await late.connect()
  await settle(() =>
    canonical(late.doc.getMap('project').toJSON()) === canonical(a.doc.getMap('project').toJSON()))
  assert.equal(late.doc.getMap('project').get('a9'), 9, 'pre-kill offline edit survived')

  // the pre-chaos version survived the kill too
  let list: { id: string }[] | null = null
  late.onVersions = (l) => { list = l as { id: string }[] }
  late.sendControl({ type: 'versions' })
  await settle(() => list !== null)
  assert.ok(list!.some((v) => v.id === savedId), 'saved version survived the restart')

  await a.disconnect()
  await b.disconnect()
  await late.disconnect()
  await server.close()
  fs.rmSync(dataDir, { recursive: true, force: true })
})
