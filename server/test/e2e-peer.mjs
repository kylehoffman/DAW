// JS peer for the live C++<->JS end-to-end test (client/tests/sync_e2e.cpp).
// Both processes connect to a real sync server and converse through it:
//   1. wait for the C++ client's track/clip to arrive
//   2. add a JS-authored track + send presence
//   3. wait for the C++ client to edit *our* track's mixer
//   4. ack via meta.jsDone so the C++ side can assert and exit
//
// Usage: node e2e-peer.mjs <port>

import * as Y from 'yjs'
import { SyncClient } from '../src/client.ts' // run with: node --import tsx

const port = Number(process.argv[2])
const deadline = Date.now() + 15000
const until = async (label, fn) => {
  while (!fn()) {
    if (Date.now() > deadline) {
      console.error(`e2e-peer TIMEOUT waiting for: ${label}`)
      process.exit(1)
    }
    await new Promise((r) => setTimeout(r, 25))
  }
  console.log(`e2e-peer: ${label}`)
}

const client = new SyncClient({
  url: `ws://127.0.0.1:${port}`, projectId: 'e2e', userId: 'js-peer', token: 'dev',
})
await client.connect()
const project = client.doc.getMap('project')

await until('saw C++ track t-cpp with clip', () =>
  project.get('tracks')?.get('t-cpp')?.get('clips')?.get('c-cpp')?.get('start') === 48000)

client.transact(() => {
  const t = new Y.Map()
  t.set('id', 't-js'); t.set('name', 'JS Keys'); t.set('type', 'audio'); t.set('ord', 2)
  t.set('clips', new Y.Map()); t.set('chain', new Y.Map())
  const mixer = new Y.Map(); mixer.set('gain', 0); mixer.set('pan', 0)
  t.set('mixer', mixer)
  project.get('tracks').set('t-js', t)
})
client.sendPresence({ cursor: { trackId: 't-js', tick: 480 } })

await until('C++ edited t-js mixer to -6 dB', () =>
  project.get('tracks')?.get('t-js')?.get('mixer')?.get('gain') === -6)

// -- lock dance (C2 lock channel, P2) ----------------------------------------
await until('saw C++ lock on c-cpp', () => client.locks.get('c-cpp') === 'cpp-user')
let denied = null
client.onLockDenied = (objectId, holder) => { denied = { objectId, holder } }
client.sendLock('acquire', 'c-cpp')
await until('denied: c-cpp held by cpp-user', () =>
  denied?.objectId === 'c-cpp' && denied?.holder === 'cpp-user')
client.sendLock('acquire', 'c-js-obj')
await until('own lock on c-js-obj granted', () => client.locks.get('c-js-obj') === 'js-peer')

client.transact(() => { project.get('meta').set('jsDone', true) })
await new Promise((r) => setTimeout(r, 100)) // let the op flush
await client.disconnect()
console.log('e2e-peer: done')
