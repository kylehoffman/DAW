// P2 lock-channel integration tests over real sockets. This suite runs its
// own server with a short lease TTL so expiry is testable in milliseconds;
// production TTL is 60 s (C2).
import { test, before, after } from 'node:test'
import assert from 'node:assert/strict'
import * as fs from 'node:fs'
import * as os from 'node:os'
import * as path from 'node:path'
import { SyncServer } from '../src/server.js'
import { SyncClient } from '../src/client.js'

const TTL = 250
const dataDir = fs.mkdtempSync(path.join(os.tmpdir(), 'daw-locks-'))
let server: SyncServer
let url: string

before(async () => {
  server = new SyncServer({ port: 0, dataDir, lockTtlMs: TTL, lockSweepMs: 40 })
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
const makeClient = (projectId: string, userId: string) =>
  new SyncClient({ url, projectId, userId, token: 'test-token' })

test('acquire grants and fans out; second client is denied with holder', async () => {
  const a = makeClient('lk1', 'alice')
  const b = makeClient('lk1', 'bob')
  await a.connect()
  await b.connect()

  let denied: { objectId: string; holder: string } | null = null
  b.onLockDenied = (objectId, holder) => { denied = { objectId, holder } }

  a.sendLock('acquire', 'clip-1')
  await settle(() => a.locks.get('clip-1') === 'alice' && b.locks.get('clip-1') === 'alice')

  b.sendLock('acquire', 'clip-1')
  await settle(() => denied !== null)
  assert.deepEqual(denied, { objectId: 'clip-1', holder: 'alice' })

  // different object: unrestricted (simultaneous edits on different clips)
  b.sendLock('acquire', 'clip-2')
  await settle(() => a.locks.get('clip-2') === 'bob')

  await a.disconnect()
  await b.disconnect()
})

test('explicit release frees the lock for the next acquirer', async () => {
  const a = makeClient('lk2', 'alice')
  const b = makeClient('lk2', 'bob')
  await a.connect()
  await b.connect()

  a.sendLock('acquire', 'clip-1')
  await settle(() => b.locks.get('clip-1') === 'alice')
  a.sendLock('release', 'clip-1')
  await settle(() => !b.locks.has('clip-1'))

  b.sendLock('acquire', 'clip-1')
  await settle(() => a.locks.get('clip-1') === 'bob')

  await a.disconnect()
  await b.disconnect()
})

test('heartbeat renewal keeps a lease alive past the TTL', async () => {
  const a = makeClient('lk3', 'alice')
  const b = makeClient('lk3', 'bob')
  await a.connect()
  await b.connect()

  a.sendLock('acquire', 'clip-1')
  await settle(() => b.locks.get('clip-1') === 'alice')

  // renew at half-TTL cadence across 3 full TTLs — the drag-gesture heartbeat
  const heartbeat = setInterval(() => a.sendLock('renew', 'clip-1'), TTL / 2)
  await sleep(TTL * 3)
  clearInterval(heartbeat)
  assert.equal(b.locks.get('clip-1'), 'alice', 'lease held while heartbeating')

  // heartbeat stopped: lease expires and the release fans out
  await settle(() => !b.locks.has('clip-1'), TTL * 4)

  await a.disconnect()
  await b.disconnect()
})

test('client killed mid-gesture frees its locks immediately on disconnect', async () => {
  const a = makeClient('lk4', 'alice')
  const b = makeClient('lk4', 'bob')
  await a.connect()
  await b.connect()

  a.sendLock('acquire', 'clip-1')
  a.sendLock('acquire', 'clip-2')
  await settle(() => b.locks.get('clip-1') === 'alice' && b.locks.get('clip-2') === 'alice')

  await a.disconnect() // socket close = kill; no explicit release sent
  await settle(() => !b.locks.has('clip-1') && !b.locks.has('clip-2'))

  b.sendLock('acquire', 'clip-1')
  await settle(() => b.locks.get('clip-1') === 'bob')

  await b.disconnect()
})

test('late joiner receives the current lock table', async () => {
  const a = makeClient('lk5', 'alice')
  await a.connect()
  a.sendLock('acquire', 'clip-1')
  await settle(() => a.locks.get('clip-1') === 'alice')

  const late = makeClient('lk5', 'carol')
  await late.connect()
  await settle(() => late.locks.get('clip-1') === 'alice')

  // keep alice's lease alive long enough for the assertion window above
  await a.disconnect()
  await late.disconnect()
})

test('re-acquiring your own lease renews it; renewing an expired lease fails', async () => {
  const a = makeClient('lk6', 'alice')
  await a.connect()

  a.sendLock('acquire', 'clip-1')
  await settle(() => a.locks.get('clip-1') === 'alice')
  a.sendLock('acquire', 'clip-1') // own re-acquire = renew, not deny
  let denied = false
  a.onLockDenied = () => { denied = true }
  await sleep(100)
  assert.equal(denied, false, 'own re-acquire is not denied')

  // let it expire, then a bare renew must fail (expired under you)
  await settle(() => !a.locks.has('clip-1'), TTL * 4)
  a.sendLock('renew', 'clip-1')
  await settle(() => denied)

  await a.disconnect()
})
