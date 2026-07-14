// C3 asset store tests: round-trip, dedupe, chunked upload with resume
// across a server restart (P3 exit criterion), hash verification, ranges.
import { test, before, after } from 'node:test'
import assert from 'node:assert/strict'
import * as fs from 'node:fs'
import * as os from 'node:os'
import * as path from 'node:path'
import { AssetStore, CHUNK_SIZE, sha256Ref } from '../src/assets.js'

const dataDir = fs.mkdtempSync(path.join(os.tmpdir(), 'daw-assets-'))
let store: AssetStore
let base: string

before(async () => {
  store = new AssetStore(dataDir)
  base = `http://127.0.0.1:${await store.listen(0)}`
})
after(async () => {
  await store.close()
  fs.rmSync(dataDir, { recursive: true, force: true })
})

const pseudoRandom = (n: number, seed = 1): Buffer => {
  const b = Buffer.alloc(n)
  let s = seed
  for (let i = 0; i < n; i++) { s = (s * 1103515245 + 12345) & 0x7fffffff; b[i] = s & 0xff }
  return b
}

test('small blob PUT round-trips and is content-addressed', async () => {
  const blob = Buffer.from('plugin state blob, tiny')
  const put = await fetch(`${base}/asset`, { method: 'PUT', body: blob })
  const { hash, size } = await put.json()
  assert.equal(hash, sha256Ref(blob))
  assert.equal(size, blob.byteLength)

  const got = await fetch(`${base}/asset/${hash}`)
  assert.deepEqual(Buffer.from(await got.arrayBuffer()), blob)
  assert.equal((await fetch(`${base}/asset/${hash}`, { method: 'HEAD' })).status, 200)
  assert.equal((await fetch(`${base}/asset/sha256:${'0'.repeat(64)}`, { method: 'HEAD' })).status, 404)
})

test('chunked upload: init -> chunks -> complete, then meta and range GET', async () => {
  const data = pseudoRandom(Math.floor(CHUNK_SIZE * 2.5)) // 3 chunks
  const hash = sha256Ref(data)

  const init = await (await fetch(`${base}/asset/init`, {
    method: 'POST', body: JSON.stringify({ size: data.byteLength, hash }),
  })).json()
  assert.equal(init.have.length, 0)

  for (let i = 0; i * CHUNK_SIZE < data.byteLength; i++)
    await fetch(`${base}/asset/${init.uploadId}/chunk/${i}`, {
      method: 'PUT', body: data.subarray(i * CHUNK_SIZE, (i + 1) * CHUNK_SIZE),
    })

  const done = await fetch(`${base}/asset/${init.uploadId}/complete`, {
    method: 'POST', body: JSON.stringify({ hash }),
  })
  assert.equal(done.status, 200)

  const meta = await (await fetch(`${base}/asset/${hash}/meta`)).json()
  assert.equal(meta.size, data.byteLength)

  const range = await fetch(`${base}/asset/${hash}`, { headers: { range: 'bytes=100-199' } })
  assert.equal(range.status, 206)
  assert.deepEqual(Buffer.from(await range.arrayBuffer()), data.subarray(100, 200))
})

test('identical content re-upload short-circuits at init (dedupe proof)', async () => {
  const data = pseudoRandom(CHUNK_SIZE, 42)
  const hash = sha256Ref(data)

  // first client uploads fully
  const init1 = await (await fetch(`${base}/asset/init`, {
    method: 'POST', body: JSON.stringify({ size: data.byteLength, hash }),
  })).json()
  await fetch(`${base}/asset/${init1.uploadId}/chunk/0`, { method: 'PUT', body: data })
  await fetch(`${base}/asset/${init1.uploadId}/complete`, {
    method: 'POST', body: JSON.stringify({ hash }),
  })

  // "identical file re-recorded elsewhere does not re-upload"
  assert.equal((await fetch(`${base}/asset/${hash}`, { method: 'HEAD' })).status, 200)
  const init2 = await (await fetch(`${base}/asset/init`, {
    method: 'POST', body: JSON.stringify({ size: data.byteLength, hash }),
  })).json()
  assert.equal(init2.complete, true, 'init short-circuits: no chunks needed')
})

test('upload resumes across a server restart (chunks survive on disk)', async () => {
  const data = pseudoRandom(CHUNK_SIZE * 3, 7)
  const hash = sha256Ref(data)

  const init1 = await (await fetch(`${base}/asset/init`, {
    method: 'POST', body: JSON.stringify({ size: data.byteLength, hash }),
  })).json()
  // send only chunk 0 and 2, then "crash"
  await fetch(`${base}/asset/${init1.uploadId}/chunk/0`, { method: 'PUT', body: data.subarray(0, CHUNK_SIZE) })
  await fetch(`${base}/asset/${init1.uploadId}/chunk/2`, { method: 'PUT', body: data.subarray(2 * CHUNK_SIZE) })

  await store.close()
  store = new AssetStore(dataDir) // same disk, fresh process
  base = `http://127.0.0.1:${await store.listen(0)}`

  // re-init with the same hash: server reports what it already has
  const init2 = await (await fetch(`${base}/asset/init`, {
    method: 'POST', body: JSON.stringify({ size: data.byteLength, hash }),
  })).json()
  assert.deepEqual(init2.have, [0, 2], 'survived restart; only chunk 1 missing')

  await fetch(`${base}/asset/${init2.uploadId}/chunk/1`, {
    method: 'PUT', body: data.subarray(CHUNK_SIZE, 2 * CHUNK_SIZE),
  })
  const done = await fetch(`${base}/asset/${init2.uploadId}/complete`, {
    method: 'POST', body: JSON.stringify({ hash }),
  })
  assert.equal(done.status, 200)
  const got = await fetch(`${base}/asset/${hash}`)
  assert.deepEqual(Buffer.from(await got.arrayBuffer()), data)
})

test('corrupted upload is rejected with 409 hashMismatch (invariant 1)', async () => {
  const data = pseudoRandom(1000, 9)
  const hash = sha256Ref(data)
  const init = await (await fetch(`${base}/asset/init`, {
    method: 'POST', body: JSON.stringify({ size: data.byteLength, hash }),
  })).json()
  const corrupted = Buffer.from(data)
  corrupted[500] ^= 0xff
  await fetch(`${base}/asset/${init.uploadId}/chunk/0`, { method: 'PUT', body: corrupted })
  const done = await fetch(`${base}/asset/${init.uploadId}/complete`, {
    method: 'POST', body: JSON.stringify({ hash }),
  })
  assert.equal(done.status, 409)
  assert.equal((await fetch(`${base}/asset/${hash}`, { method: 'HEAD' })).status, 404,
    'corrupt content never becomes addressable')
})
