// Durable append-only op log per project + in-memory Y.Doc materialization.
//
// Log file format (<dir>/<projectId>.oplog):
//   repeated records of: u32le byteLength | bytes (one Yjs binary update)
//
// The server keeps a live Y.Doc per project (rebuilt from the log on open) so
// late-join catch-up is a state-vector diff (Y.encodeStateAsUpdate against
// the client's vector) instead of a full log replay per join. The relay path
// stays opaque: updates are appended and fanned out verbatim (C2).

import * as Y from 'yjs'
import * as fs from 'node:fs'
import * as path from 'node:path'

export class ProjectLog {
  readonly doc: Y.Doc
  private readonly file: string
  private fd: number

  constructor(dir: string, readonly projectId: string) {
    fs.mkdirSync(dir, { recursive: true })
    this.file = path.join(dir, `${sanitize(projectId)}.oplog`)
    this.doc = new Y.Doc({ gc: true })
    if (fs.existsSync(this.file)) this.replay()
    this.fd = fs.openSync(this.file, 'a')
  }

  private replay(): void {
    const buf = fs.readFileSync(this.file)
    let off = 0
    while (off + 4 <= buf.byteLength) {
      const len = buf.readUInt32LE(off)
      if (off + 4 + len > buf.byteLength) break // torn tail from a crash — ignore
      const update = new Uint8Array(buf.subarray(off + 4, off + 4 + len))
      Y.applyUpdate(this.doc, update, 'oplog')
      off += 4 + len
    }
  }

  append(update: Uint8Array): void {
    const header = Buffer.alloc(4)
    header.writeUInt32LE(update.byteLength, 0)
    fs.writeSync(this.fd, header)
    fs.writeSync(this.fd, update)
    fs.fsyncSync(this.fd) // durability over throughput at P1 scale (~37 B/op measured)
    Y.applyUpdate(this.doc, update, 'oplog')
  }

  /** Catch-up delta for a client at the given state vector (empty vector = full state). */
  diffFor(stateVector: Uint8Array | null): Uint8Array {
    return stateVector && stateVector.byteLength > 0
      ? Y.encodeStateAsUpdate(this.doc, stateVector)
      : Y.encodeStateAsUpdate(this.doc)
  }

  close(): void {
    fs.closeSync(this.fd)
    this.doc.destroy()
  }
}

export class LogStore {
  private readonly logs = new Map<string, ProjectLog>()
  constructor(private readonly dir: string) {}

  open(projectId: string): ProjectLog {
    let log = this.logs.get(projectId)
    if (!log) {
      log = new ProjectLog(this.dir, projectId)
      this.logs.set(projectId, log)
    }
    return log
  }

  closeAll(): void {
    for (const log of this.logs.values()) log.close()
    this.logs.clear()
  }
}

function sanitize(id: string): string {
  return id.replace(/[^a-zA-Z0-9_-]/g, '_')
}
