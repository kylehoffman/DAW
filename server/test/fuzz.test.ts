// P2 convergence fuzz (DEVELOPMENT §P2 exit criteria): N replicas performing
// random schema ops through the real server, with random partitions
// (disconnect + offline edits + reconnect). After quiescence every replica —
// plus a fresh late joiner that must reconstruct everything from the op log —
// reaches an identical canonical state.
//
// Seeded PRNG: a failure reproduces exactly. Override with FUZZ_SEED=<n>.
import { test, before, after } from 'node:test'
import assert from 'node:assert/strict'
import * as fs from 'node:fs'
import * as os from 'node:os'
import * as path from 'node:path'
import * as Y from 'yjs'
import { SyncServer } from '../src/server.js'
import { SyncClient } from '../src/client.js'

const SEED = Number(process.env.FUZZ_SEED ?? 892031)
const CLIENTS = 5
const ROUNDS = 400

const dataDir = fs.mkdtempSync(path.join(os.tmpdir(), 'daw-fuzz-'))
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

// mulberry32 — tiny seeded PRNG
function rng(seed: number): () => number {
  let a = seed >>> 0
  return () => {
    a += 0x6d2b79f5
    let t = a
    t = Math.imul(t ^ (t >>> 15), t | 1)
    t ^= t + Math.imul(t ^ (t >>> 7), t | 61)
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296
  }
}

const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms))
function canonical(v: unknown): string {
  if (Array.isArray(v)) return `[${v.map(canonical).join(',')}]`
  if (v !== null && typeof v === 'object') {
    const o = v as Record<string, unknown>
    return `{${Object.keys(o).sort().map((k) => `${JSON.stringify(k)}:${canonical(o[k])}`).join(',')}}`
  }
  return JSON.stringify(v)
}

test(`fuzz: ${CLIENTS} replicas, ${ROUNDS} random ops + partitions converge (seed ${SEED})`, async () => {
  const rand = rng(SEED)
  const pick = <T>(arr: T[]): T => arr[Math.floor(rand() * arr.length)]

  interface Peer { client: SyncClient; online: boolean; userId: string }
  const peers: Peer[] = []
  for (let i = 0; i < CLIENTS; i++) {
    const userId = `fuzz-${i}`
    const client = new SyncClient({ url, projectId: 'fuzz', userId, token: 't' })
    await client.connect()
    peers.push({ client, online: true, userId })
  }

  // seed the schema from peer 0
  peers[0].client.transact(() => {
    const p = peers[0].client.doc.getMap('project')
    p.set('tracks', new Y.Map())
    p.set('meta', new Y.Map())
  })
  await sleep(50)

  const trackIds: string[] = []
  const clipIds: string[] = [] // "trackId/clipId"
  const busIds: string[] = []
  const returnIds: string[] = [] // U4 routing targets
  const midiClips: string[] = [] // U5: "trackId/clipId"
  let idCounter = 0

  const ops: ((peer: Peer) => void)[] = [
    function addTrack(peer) {
      const id = `t${idCounter++}`
      peer.client.transact(() => {
        const t = new Y.Map()
        t.set('id', id); t.set('name', id); t.set('ord', rand() * 100)
        t.set('clips', new Y.Map()); t.set('chain', new Y.Map())
        const m = new Y.Map(); m.set('gain', 0); m.set('pan', 0); t.set('mixer', m)
        ;(peer.client.doc.getMap('project').get('tracks') as Y.Map<unknown>).set(id, t)
      })
      trackIds.push(id)
    },
    function addClip(peer) {
      if (trackIds.length === 0) return
      const trackId = pick(trackIds)
      const id = `c${idCounter++}`
      peer.client.transact(() => {
        const track = (peer.client.doc.getMap('project').get('tracks') as Y.Map<any>).get(trackId)
        if (!track) return
        const c = new Y.Map()
        c.set('id', id); c.set('assetRef', null)
        c.set('start', Math.floor(rand() * 1e6)); c.set('offset', 0)
        c.set('length', 1000 + Math.floor(rand() * 1e5))
        c.set('gain', 0); c.set('fadeIn', 0); c.set('fadeOut', 0)
        track.get('clips').set(id, c)
      })
      clipIds.push(`${trackId}/${id}`)
    },
    function moveClip(peer) {
      if (clipIds.length === 0) return
      const [trackId, clipId] = pick(clipIds).split('/')
      peer.client.transact(() => {
        const clip = (peer.client.doc.getMap('project').get('tracks') as Y.Map<any>)
          .get(trackId)?.get('clips')?.get(clipId)
        clip?.set('start', Math.floor(rand() * 1e6))
      })
    },
    function clipGain(peer) {
      if (clipIds.length === 0) return
      const [trackId, clipId] = pick(clipIds).split('/')
      peer.client.transact(() => {
        const clip = (peer.client.doc.getMap('project').get('tracks') as Y.Map<any>)
          .get(trackId)?.get('clips')?.get(clipId)
        clip?.set('gain', Math.round(rand() * -240) / 10)
      })
    },
    function removeClip(peer) {
      if (clipIds.length === 0) return
      const idx = Math.floor(rand() * clipIds.length)
      const [trackId, clipId] = clipIds[idx].split('/')
      peer.client.transact(() => {
        ;(peer.client.doc.getMap('project').get('tracks') as Y.Map<any>)
          .get(trackId)?.get('clips')?.delete(clipId)
      })
      clipIds.splice(idx, 1)
    },
    function mixer(peer) {
      if (trackIds.length === 0) return
      const trackId = pick(trackIds)
      peer.client.transact(() => {
        const mixer = (peer.client.doc.getMap('project').get('tracks') as Y.Map<any>)
          .get(trackId)?.get('mixer')
        mixer?.set('gain', Math.round(rand() * -120) / 10)
        mixer?.set('pan', Math.round((rand() * 2 - 1) * 100) / 100)
      })
    },
    // U4 routing ops
    function addBusOrReturn(peer) {
      const kind = rand() < 0.5 ? 'bus' : 'return'
      const id = `${kind[0]}${idCounter++}`
      peer.client.transact(() => {
        const t = new Y.Map()
        t.set('id', id); t.set('name', id); t.set('type', kind); t.set('ord', rand() * 100)
        t.set('clips', new Y.Map()); t.set('chain', new Y.Map()); t.set('sends', new Y.Map())
        const m = new Y.Map(); m.set('gain', 0); m.set('pan', 0); t.set('mixer', m)
        ;(peer.client.doc.getMap('project').get('tracks') as Y.Map<unknown>).set(id, t)
      })
      if (kind === 'bus') busIds.push(id)
      else returnIds.push(id)
    },
    function setOutput(peer) {
      if (trackIds.length === 0 || busIds.length === 0) return
      const trackId = pick(trackIds)
      peer.client.transact(() => {
        ;(peer.client.doc.getMap('project').get('tracks') as Y.Map<any>)
          .get(trackId)?.set('output', rand() < 0.3 ? null : pick(busIds))
      })
    },
    // U5 MIDI ops
    function addMidiClipAndNotes(peer) {
      if (trackIds.length === 0) return
      const trackId = pick(trackIds)
      const clipId = `mc${idCounter++}`
      peer.client.transact(() => {
        const track = (peer.client.doc.getMap('project').get('tracks') as Y.Map<any>).get(trackId)
        if (!track) return
        const c = new Y.Map()
        c.set('id', clipId); c.set('assetRef', null)
        c.set('start', Math.floor(rand() * 1e6)); c.set('offset', 0)
        c.set('length', 96000); c.set('gain', 0); c.set('fadeIn', 0); c.set('fadeOut', 0)
        const midi = new Y.Map()
        for (let i = 0; i < 3; i++) {
          const n = new Y.Map()
          const nid = `n${idCounter++}`
          n.set('id', nid); n.set('pitch', 36 + Math.floor(rand() * 60))
          n.set('start', Math.floor(rand() * 90000)); n.set('length', 6000)
          n.set('vel', 1 + Math.floor(rand() * 126))
          midi.set(nid, n)
        }
        c.set('midi', midi)
        track.get('clips').set(clipId, c)
      })
      midiClips.push(`${trackId}/${clipId}`)
    },
    function tweakNote(peer) {
      if (midiClips.length === 0) return
      const [trackId, clipId] = pick(midiClips).split('/')
      peer.client.transact(() => {
        const midi = (peer.client.doc.getMap('project').get('tracks') as Y.Map<any>)
          .get(trackId)?.get('clips')?.get(clipId)?.get('midi')
        if (!midi || midi.size === 0) return
        const keys = [...midi.keys()]
        const note = midi.get(keys[Math.floor(rand() * keys.length)])
        note?.set('pitch', 36 + Math.floor(rand() * 60))
        note?.set('start', Math.floor(rand() * 90000))
      })
    },
    function setSend(peer) {
      if (trackIds.length === 0 || returnIds.length === 0) return
      const trackId = pick(trackIds)
      peer.client.transact(() => {
        const track = (peer.client.doc.getMap('project').get('tracks') as Y.Map<any>).get(trackId)
        if (!track) return
        if (!track.get('sends')) track.set('sends', new Y.Map())
        const send = new Y.Map()
        send.set('level', Math.round(rand() * -240) / 10)
        send.set('pre', rand() < 0.5)
        track.get('sends').set(pick(returnIds), send)
      })
    },
  ]

  let partitions = 0
  for (let round = 0; round < ROUNDS; round++) {
    const peer = pick(peers)

    // random partition events: ~4% drop, ~8% rejoin (so partitions heal)
    const roll = rand()
    if (roll < 0.04 && peer.online && peers.filter((p) => p.online).length > 2) {
      await peer.client.disconnect()
      peer.online = false
      partitions++
      continue
    }
    if (roll < 0.12 && !peer.online) {
      const revived = new SyncClient({
        url, projectId: 'fuzz', userId: peer.userId, token: 't', doc: peer.client.doc,
      })
      await revived.connect()
      ;(peer as { client: SyncClient }).client = revived
      peer.online = true
      continue
    }

    pick(ops)(peer) // offline peers keep editing their local replica
    if (round % 50 === 0) await sleep(20) // let the relay breathe
  }

  // heal every partition, then quiesce
  for (const peer of peers) {
    if (!peer.online) {
      const revived = new SyncClient({
        url, projectId: 'fuzz', userId: peer.userId, token: 't', doc: peer.client.doc,
      })
      await revived.connect()
      ;(peer as { client: SyncClient }).client = revived
      peer.online = true
    }
  }
  await sleep(500)

  const states = peers.map((p) => canonical(p.client.doc.getMap('project').toJSON()))
  for (let i = 1; i < states.length; i++)
    assert.equal(states[i], states[0], `replica ${i} diverged (seed ${SEED})`)

  // a fresh late joiner must reach the same state purely from the op log
  const late = new SyncClient({ url, projectId: 'fuzz', userId: 'late', token: 't' })
  await late.connect()
  await sleep(300)
  assert.equal(canonical(late.doc.getMap('project').toJSON()), states[0],
    `late joiner diverged (seed ${SEED})`)

  assert.ok(partitions >= 3, `fuzz exercised partitions (got ${partitions})`)
  assert.ok(trackIds.length > 0 && states[0].length > 100, 'fuzz actually built state')

  for (const p of peers) await p.client.disconnect()
  await late.disconnect()
})
