// PLAN §7.2 save snapshots + version history (server-authoritative).
//
// A version is the project's full CRDT state (one Yjs update blob) captured
// at save time, plus metadata. Saving is about MARKING, not durability —
// the op log already guarantees no edit is ever lost (§7.1).
//
// Storage: <dir>/versions/<projectId>/<versionId>.snap + index.json
// Restore-as-copy never rewrites history: it seeds a NEW project's op log
// with the snapshot bytes.

import * as fs from 'node:fs'
import * as path from 'node:path'

export interface VersionMeta {
  id: string
  name: string
  author: string // userId, or "autosave"
  timestamp: number // server ms epoch
  size: number // snapshot bytes
}

export class VersionStore {
  constructor(private readonly dir: string) {}

  save(projectId: string, docState: Uint8Array, name: string, author: string): VersionMeta {
    const pdir = this.projectDir(projectId)
    fs.mkdirSync(pdir, { recursive: true })
    const meta: VersionMeta = {
      id: `v-${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 8)}`,
      name,
      author,
      timestamp: Date.now(),
      size: docState.byteLength,
    }
    fs.writeFileSync(path.join(pdir, `${meta.id}.snap`), docState)
    const index = this.list(projectId)
    index.push(meta)
    fs.writeFileSync(path.join(pdir, 'index.json'), JSON.stringify(index, null, 2))
    return meta
  }

  list(projectId: string): VersionMeta[] {
    const file = path.join(this.projectDir(projectId), 'index.json')
    if (!fs.existsSync(file)) return []
    try {
      return JSON.parse(fs.readFileSync(file, 'utf8')) as VersionMeta[]
    } catch {
      return []
    }
  }

  load(projectId: string, versionId: string): Uint8Array | null {
    if (!/^[a-z0-9-]+$/.test(versionId)) return null // path safety
    const file = path.join(this.projectDir(projectId), `${versionId}.snap`)
    return fs.existsSync(file) ? new Uint8Array(fs.readFileSync(file)) : null
  }

  private projectDir(projectId: string): string {
    return path.join(this.dir, 'versions', projectId.replace(/[^a-zA-Z0-9_-]/g, '_'))
  }
}

/** §7.2 autosave policy: every N minutes or every ~M edits, whichever
    first — but never mid-burst. A drag gesture generates tens of CRDT
    updates per second (measured ~28/s), so thresholds alone would snapshot
    every ~0.7 s during a gesture. Saves therefore only fire from the sweep
    once the project has been QUIET for `quietMs`. */
export class AutosaveTracker {
  private edits = 0
  private lastSave = Date.now()
  private lastEdit = 0

  /** Called per appended op. */
  noteEdit(): void {
    this.edits++
    this.lastEdit = Date.now()
  }

  /** Sweep check: thresholds crossed AND the burst has settled. */
  due(autosaveMinutes: number, autosaveEdits: number, quietMs: number): boolean {
    if (this.edits === 0) return false // nothing new: never snapshot no-ops
    if (Date.now() - this.lastEdit < quietMs) return false
    return this.edits >= autosaveEdits
      || Date.now() - this.lastSave >= autosaveMinutes * 60_000
  }

  noteSaved(): void {
    this.edits = 0
    this.lastSave = Date.now()
  }
}
