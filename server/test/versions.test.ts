// §7.2 version tests: manual save + fan-out, list, fetch, restore-as-copy
// into a fresh project, autosave by edit count, autosave knobs from project
// settings, and version content correctness (restored state == state at
// save time, not current).
import { test, before, after } from 'node:test'
import assert from 'node:assert/strict'
import * as fs from 'node:fs'
import * as os from 'node:os'
import * as path from 'node:path'
import * as Y from 'yjs'
import { SyncServer } from '../src/server.js'
import { SyncClient } from '../src/client.js'

const dataDir = fs.mkdtempSync(path.join(os.tmpdir(), 'daw-versions-'))
let server: SyncServer
let url: string

before(async () => {
  // fast sweep + short quiet window so the autosave test runs in ms
  server = new SyncServer({ port: 0, dataDir, lockSweepMs: 40, autosaveQuietMs: 80 })
  url = `ws://127.0.0.1:${await server.listening()}`
})
after(async () => {
  await server.close()
  fs.rmSync(dataDir, { recursive: true, force: true })
})

const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms))
async function settle(fn: () => boolean, timeoutMs = 3000): Promise<void> {
  const t0 = Date.now()
  while (!fn()) {
    if (Date.now() - t0 > timeoutMs) throw new Error('settle timeout')
    await sleep(10)
  }
}
const makeClient = (projectId: string, userId: string) =>
  new SyncClient({ url, projectId, userId, token: 't' })

test('manual save fans out; version restores the state AT SAVE TIME', async () => {
  const a = makeClient('vp1', 'alice')
  const b = makeClient('vp1', 'bob')
  await a.connect()
  await b.connect()

  a.transact(() => a.doc.getMap('project').set('tempo', 120))
  await sleep(50)

  let savedMeta: { id?: string; name?: string; author?: string } | null = null
  const bobSaw: unknown[] = []
  b.onSaved = (v) => bobSaw.push(v)
  a.onSaved = (v) => { savedMeta = v as typeof savedMeta }
  a.sendControl({ type: 'save', name: 'take one' })
  await settle(() => savedMeta !== null && bobSaw.length > 0)
  assert.equal(savedMeta!.name, 'take one')
  assert.equal(savedMeta!.author, 'alice')

  // mutate AFTER the save; the version must not include it
  a.transact(() => a.doc.getMap('project').set('tempo', 999))
  await sleep(50)

  let versionBytes: Uint8Array | null = null
  a.onVersionData = (_id, data) => { versionBytes = data }
  a.sendControl({ type: 'version', id: savedMeta!.id })
  await settle(() => versionBytes !== null)
  const restored = new Y.Doc()
  Y.applyUpdate(restored, versionBytes!)
  assert.equal(restored.getMap('project').get('tempo'), 120, 'version = state at save time')

  await a.disconnect()
  await b.disconnect()
})

test('versions list accumulates; restore-as-copy seeds a NEW project', async () => {
  const a = makeClient('vp2', 'alice')
  await a.connect()
  a.transact(() => a.doc.getMap('project').set('name', 'original'))
  await sleep(50)

  let saved: { id?: string } | null = null
  a.onSaved = (v) => { saved = v as typeof saved }
  a.sendControl({ type: 'save', name: 'v1' })
  await settle(() => saved !== null)

  let list: unknown[] | null = null
  a.onVersions = (l) => { list = l }
  a.sendControl({ type: 'versions' })
  await settle(() => list !== null)
  assert.ok(list!.length >= 1, 'listed')

  let restoredProject = ''
  a.onRestored = (pid) => { restoredProject = pid }
  a.sendControl({ type: 'restoreCopy', id: saved!.id, newProjectId: 'vp2-copy' })
  await settle(() => restoredProject === 'vp2-copy')

  // the copy is an independent project with the saved state
  const c = makeClient('vp2-copy', 'carol')
  await c.connect()
  await settle(() => c.doc.getMap('project').get('name') === 'original')
  // and edits to the copy do NOT touch the original
  c.transact(() => c.doc.getMap('project').set('name', 'the copy'))
  await sleep(100)
  assert.equal(a.doc.getMap('project').get('name'), 'original')

  await a.disconnect()
  await c.disconnect()
})

test('autosave: edit-count knob triggers ONE save after the burst settles', async () => {
  const a = makeClient('vp3', 'alice')
  await a.connect()
  // set a low edit threshold via project settings (synced knob)
  a.transact(() => {
    const settings = new Y.Map()
    settings.set('autosaveEdits', 5)
    settings.set('autosaveMinutes', 999) // isolate the edit path
    a.doc.getMap('project').set('settings', settings)
  })

  const saves: { name?: string; author?: string }[] = []
  a.onSaved = (v) => saves.push(v as { name?: string })
  // an edit burst well past the threshold — like a drag gesture
  for (let i = 0; i < 40; i++) {
    a.transact(() => a.doc.getMap('project').set(`k${i}`, i))
    await sleep(5)
  }
  assert.equal(saves.length, 0, 'never snapshots mid-burst')
  await settle(() => saves.length >= 1, 5000)
  await sleep(300) // several sweeps later…
  assert.equal(saves.length, 1, 'exactly one autosave for the whole burst')
  assert.equal(saves[0].name, 'autosave')
  assert.equal(saves[0].author, 'autosave')

  await a.disconnect()
})
