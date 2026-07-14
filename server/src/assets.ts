// C3 asset store (docs/contracts/C3-asset-api.md v2.0.0): content-addressed
// (sha256:<hex>), immutable, chunked + resumable blob store over HTTP.
//
// Layout on disk:
//   <dir>/objects/<hex>              completed, immutable blobs
//   <dir>/uploads/<uploadId>/i.chunk in-flight upload chunks
//   <dir>/uploads/<uploadId>/meta.json
//
// Uploads keyed by the client-declared hash when known (recorded takes hash
// before upload), so a client OR server restart resumes by re-init'ing with
// the same hash and diffing against `have`. Auth is the same P1-level stub
// as the sync server (P3 scope); both trust boundaries harden together.

import * as http from 'node:http'
import * as fs from 'node:fs'
import * as path from 'node:path'
import { createHash } from 'node:crypto'

export const CHUNK_SIZE = 1 << 20 // 1 MiB

export const sha256Ref = (data: Buffer): string =>
  'sha256:' + createHash('sha256').update(data).digest('hex')

const hexOf = (ref: string): string | null =>
  /^sha256:[0-9a-f]{64}$/.test(ref) ? ref.slice(7) : null

interface UploadMeta {
  size: number
  hash?: string // declared at init when known
}

export class AssetStore {
  private readonly objectsDir: string
  private readonly uploadsDir: string
  private readonly server: http.Server

  constructor(dir: string) {
    this.objectsDir = path.join(dir, 'objects')
    this.uploadsDir = path.join(dir, 'uploads')
    fs.mkdirSync(this.objectsDir, { recursive: true })
    fs.mkdirSync(this.uploadsDir, { recursive: true })
    this.server = http.createServer((req, res) => {
      this.route(req, res).catch((e) => {
        res.writeHead(500).end(JSON.stringify({ error: String(e) }))
      })
    })
  }

  listen(port: number): Promise<number> {
    return new Promise((resolve) => {
      this.server.listen(port, () => {
        resolve((this.server.address() as { port: number }).port)
      })
    })
  }

  close(): Promise<void> {
    return new Promise((resolve) => this.server.close(() => resolve()))
  }

  has(ref: string): boolean {
    const hex = hexOf(ref)
    return hex !== null && fs.existsSync(path.join(this.objectsDir, hex))
  }

  private objectPath(hex: string): string { return path.join(this.objectsDir, hex) }
  private uploadDir(id: string): string { return path.join(this.uploadsDir, id) }

  private async route(req: http.IncomingMessage, res: http.ServerResponse): Promise<void> {
    const url = new URL(req.url ?? '/', 'http://x')
    const parts = url.pathname.split('/').filter(Boolean) // ["asset", ...]

    if (parts[0] !== 'asset') { res.writeHead(404).end(); return }

    // PUT /asset — small blobs, one shot
    if (req.method === 'PUT' && parts.length === 1) {
      const body = await readBody(req)
      const ref = sha256Ref(body)
      const hex = hexOf(ref)!
      if (!fs.existsSync(this.objectPath(hex)))
        atomicWrite(this.objectPath(hex), body)
      res.writeHead(200, jsonHdr).end(JSON.stringify({ hash: ref, size: body.byteLength }))
      return
    }

    // POST /asset/init { size, hash? } -> { uploadId, chunkSize, have }
    if (req.method === 'POST' && parts[1] === 'init' && parts.length === 2) {
      const body = JSON.parse((await readBody(req)).toString() || '{}') as UploadMeta
      // dedupe short-circuit: content already stored
      if (body.hash && this.has(body.hash)) {
        res.writeHead(200, jsonHdr).end(JSON.stringify({ complete: true, hash: body.hash }))
        return
      }
      const uploadId = body.hash ? hexOf(body.hash) ?? randomId() : randomId()
      const dir = this.uploadDir(uploadId)
      fs.mkdirSync(dir, { recursive: true })
      fs.writeFileSync(path.join(dir, 'meta.json'), JSON.stringify(body))
      res.writeHead(200, jsonHdr).end(JSON.stringify({
        uploadId, chunkSize: CHUNK_SIZE, have: this.chunksPresent(uploadId),
      }))
      return
    }

    // PUT /asset/{uploadId}/chunk/{i}
    if (req.method === 'PUT' && parts[2] === 'chunk' && parts.length === 4) {
      const uploadId = parts[1]
      const index = Number(parts[3])
      const dir = this.uploadDir(uploadId)
      if (!fs.existsSync(dir) || !Number.isInteger(index) || index < 0) {
        res.writeHead(404).end()
        return
      }
      const body = await readBody(req)
      atomicWrite(path.join(dir, `${index}.chunk`), body)
      res.writeHead(200, jsonHdr).end(JSON.stringify({ received: this.chunksPresent(uploadId) }))
      return
    }

    // POST /asset/{uploadId}/complete { hash }
    if (req.method === 'POST' && parts[2] === 'complete' && parts.length === 3) {
      const uploadId = parts[1]
      const dir = this.uploadDir(uploadId)
      if (!fs.existsSync(dir)) { res.writeHead(404).end(); return }
      const { hash } = JSON.parse((await readBody(req)).toString()) as { hash: string }
      const hex = hexOf(hash)
      if (!hex) { res.writeHead(400, jsonHdr).end(JSON.stringify({ error: 'bad hash format' })); return }

      const assembled = Buffer.concat(
        this.chunksPresent(uploadId).map((i) => fs.readFileSync(path.join(dir, `${i}.chunk`))))
      if (sha256Ref(assembled) !== hash) { // invariant 1: server verifies
        res.writeHead(409, jsonHdr).end(JSON.stringify({ error: 'hashMismatch' }))
        return
      }
      if (!fs.existsSync(this.objectPath(hex)))
        atomicWrite(this.objectPath(hex), assembled) // invariant 4: durable before 200
      fs.rmSync(dir, { recursive: true, force: true })
      res.writeHead(200, jsonHdr).end(JSON.stringify({ hash, size: assembled.byteLength }))
      return
    }

    // HEAD/GET /asset/{hash}[ /meta ]
    const hex = parts.length >= 2 ? hexOf(parts[1]) : null
    if (hex !== null) {
      const file = this.objectPath(hex)
      if (!fs.existsSync(file)) { res.writeHead(404).end(); return }
      const size = fs.statSync(file).size

      if (req.method === 'HEAD') { res.writeHead(200, { 'content-length': size }).end(); return }
      if (req.method === 'GET' && parts[2] === 'meta') {
        res.writeHead(200, jsonHdr).end(JSON.stringify({ size }))
        return
      }
      if (req.method === 'GET') {
        const range = /^bytes=(\d+)-(\d*)$/.exec(req.headers.range ?? '')
        if (range) {
          const from = Number(range[1])
          const to = range[2] ? Math.min(Number(range[2]), size - 1) : size - 1
          res.writeHead(206, {
            'content-range': `bytes ${from}-${to}/${size}`,
            'content-length': to - from + 1,
          })
          fs.createReadStream(file, { start: from, end: to }).pipe(res)
        } else {
          res.writeHead(200, { 'content-length': size })
          fs.createReadStream(file).pipe(res)
        }
        return
      }
    }

    res.writeHead(404).end()
  }

  private chunksPresent(uploadId: string): number[] {
    const dir = this.uploadDir(uploadId)
    if (!fs.existsSync(dir)) return []
    return fs.readdirSync(dir)
      .filter((f) => f.endsWith('.chunk'))
      .map((f) => Number(f.replace('.chunk', '')))
      .sort((a, b) => a - b)
  }
}

const jsonHdr = { 'content-type': 'application/json' }

function readBody(req: http.IncomingMessage): Promise<Buffer> {
  return new Promise((resolve, reject) => {
    const chunks: Buffer[] = []
    req.on('data', (c: Buffer) => chunks.push(c))
    req.on('end', () => resolve(Buffer.concat(chunks)))
    req.on('error', reject)
  })
}

/** Write-to-temp + rename: a crash never leaves a half-written object. */
function atomicWrite(file: string, data: Buffer): void {
  const tmp = `${file}.tmp-${process.pid}-${Math.random().toString(36).slice(2)}`
  fs.writeFileSync(tmp, data)
  fs.renameSync(tmp, file)
}

const randomId = (): string => Math.random().toString(36).slice(2) + Date.now().toString(36)

// CLI entry: node --import tsx src/assets.ts [port] [dataDir]
if (import.meta.url === `file://${process.argv[1]}`) {
  const port = Number(process.argv[2] ?? 8766)
  const dir = process.argv[3] ?? './asset-data'
  new AssetStore(dir).listen(port).then((p) => console.log(`asset store on :${p}, data in ${dir}`))
}
