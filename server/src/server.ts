// P1 sync server: WebSocket relay + durable op log + late-join catch-up +
// ephemeral presence. Locks (C2 lock channel) arrive in P2.
//
// Lifecycle per connection:
//   1. client sends control hello {projectId, userId, token, stateVector}
//   2. server auths (P1: non-empty token stub), joins the project room,
//      replies control welcome {color, peers} then one ops frame containing
//      the catch-up diff for the client's state vector
//   3. thereafter: ops frames are appended to the durable log and fanned out
//      verbatim to room peers; presence frames are fanned out only (never
//      persisted, per C2); server tags presence with the sender's userId
//   4. disconnect: peers get a presence tombstone {userId, left: true}

import { WebSocketServer, WebSocket } from 'ws'
import {
  Channel, ControlHello, LockRequest, encodeFrame, encodeJsonFrame, decodeFrame, decodeJson, b64,
} from './protocol.js'
import { LogStore } from './oplog.js'
import { LockTable } from './locks.js'
import { VersionStore, AutosaveTracker } from './versions.js'

interface Client {
  ws: WebSocket
  projectId: string
  userId: string
  color: string
}

const PRESENCE_COLORS = ['#e6194b', '#3cb44b', '#4363d8', '#f58231', '#911eb4', '#46f0f0', '#f032e6', '#bcf60c']

export interface SyncServerOptions {
  port: number
  dataDir: string
  /** P1 auth stub: accept any non-empty token. Replace with real membership in P2+. */
  authenticate?: (projectId: string, userId: string, token: string) => boolean
  /** Lock lease TTL (C2: 60 s). Overridable so tests can exercise expiry fast. */
  lockTtlMs?: number
  /** Expiry sweep cadence. */
  lockSweepMs?: number
  /** Autosave fires only after this much edit silence (never mid-gesture). */
  autosaveQuietMs?: number
}

export class SyncServer {
  private readonly wss: WebSocketServer
  private readonly store: LogStore
  private readonly rooms = new Map<string, Set<Client>>()
  private readonly locks = new Map<string, LockTable>() // projectId -> table
  private readonly versions: VersionStore
  private readonly autosave = new Map<string, AutosaveTracker>()
  private readonly sweeper: ReturnType<typeof setInterval>
  private colorCounter = 0

  constructor(private readonly opts: SyncServerOptions) {
    this.store = new LogStore(opts.dataDir)
    this.versions = new VersionStore(opts.dataDir)
    this.wss = new WebSocketServer({ port: opts.port })
    this.wss.on('connection', (ws) => this.onConnection(ws))
    this.sweeper = setInterval(() => {
      this.sweepLocks()
      this.sweepAutosaves()
    }, opts.lockSweepMs ?? 1000)
    this.sweeper.unref?.()
  }

  // ---- §7.2 versions --------------------------------------------------------

  /** Autosave knobs are project settings (synced in the doc); defaults 5/20. */
  private autosaveKnobs(projectId: string): { minutes: number; edits: number } {
    const settings = this.store.open(projectId).doc.getMap('project').get('settings') as
      | { get: (k: string) => unknown } | undefined
    const num = (k: string, dflt: number) => {
      const v = settings?.get(k)
      return typeof v === 'number' && v > 0 ? v : dflt
    }
    return { minutes: num('autosaveMinutes', 5), edits: num('autosaveEdits', 20) }
  }

  private tracker(projectId: string): AutosaveTracker {
    let t = this.autosave.get(projectId)
    if (!t) { t = new AutosaveTracker(); this.autosave.set(projectId, t) }
    return t
  }

  private saveVersion(projectId: string, name: string, author: string): void {
    const meta = this.versions.save(projectId, this.store.open(projectId).diffFor(null),
                                    name, author)
    this.tracker(projectId).noteSaved()
    this.broadcast(projectId, encodeJsonFrame(Channel.Control, { type: 'saved', version: meta }))
  }

  private sweepAutosaves(): void {
    const quietMs = this.opts.autosaveQuietMs ?? 10_000
    for (const [projectId, t] of this.autosave) {
      const { minutes, edits } = this.autosaveKnobs(projectId)
      if (t.due(minutes, edits, quietMs)) this.saveVersion(projectId, 'autosave', 'autosave')
    }
  }

  private lockTable(projectId: string): LockTable {
    let t = this.locks.get(projectId)
    if (!t) { t = new LockTable(this.opts.lockTtlMs ?? 60_000); this.locks.set(projectId, t) }
    return t
  }

  private sweepLocks(): void {
    for (const [projectId, table] of this.locks)
      for (const objectId of table.sweep())
        this.broadcast(projectId, encodeJsonFrame(Channel.Lock, { type: 'released', objectId }))
  }

  async listening(): Promise<number> {
    if (this.wss.address()) return (this.wss.address() as { port: number }).port
    await new Promise<void>((res) => this.wss.once('listening', () => res()))
    return (this.wss.address() as { port: number }).port
  }

  private onConnection(ws: WebSocket): void {
    let client: Client | null = null

    ws.on('message', (data: Buffer) => {
      let frame
      try {
        frame = decodeFrame(new Uint8Array(data))
      } catch (e) {
        ws.send(encodeJsonFrame(Channel.Control, { type: 'error', code: 'protocol', message: String(e) }))
        ws.close()
        return
      }

      if (client === null) {
        // first frame must be control hello
        if (frame.channel !== Channel.Control) { ws.close(); return }
        const hello = decodeJson<ControlHello>(frame.payload)
        const authOk = (this.opts.authenticate ?? ((_p, _u, token) => token.length > 0))(
          hello.projectId, hello.userId, hello.token)
        if (hello.type !== 'hello' || !authOk) {
          ws.send(encodeJsonFrame(Channel.Control, { type: 'error', code: 'auth', message: 'authentication failed' }))
          ws.close()
          return
        }
        client = this.join(ws, hello)
        return
      }

      switch (frame.channel) {
        case Channel.Ops: {
          const update = new Uint8Array(frame.payload) // copy out of ws buffer
          this.store.open(client.projectId).append(update)
          this.fanOut(client, encodeFrame(Channel.Ops, update))
          this.tracker(client.projectId).noteEdit() // sweep decides when to save
          break
        }
        case Channel.Control: {
          this.handleControl(client, decodeJson<Record<string, unknown>>(frame.payload))
          break
        }
        case Channel.Presence: {
          const p = decodeJson<Record<string, unknown>>(frame.payload)
          p.userId = client.userId // server-authoritative attribution
          p.color = client.color   // self-describing: fixes one-way cursors
          this.fanOut(client, encodeJsonFrame(Channel.Presence, p))
          break
        }
        case Channel.Lock: {
          this.handleLock(client, decodeJson<LockRequest>(frame.payload))
          break
        }
        default:
          break
      }
    })

    ws.on('close', () => {
      if (client === null) return
      const room = this.rooms.get(client.projectId)
      room?.delete(client)
      this.fanOut(client, encodeJsonFrame(Channel.Presence, { userId: client.userId, left: true }))
      // a dead client (killed mid-drag) frees everything it held immediately
      for (const objectId of this.lockTable(client.projectId).releaseAllFor(client.userId))
        this.broadcast(client.projectId, encodeJsonFrame(Channel.Lock, { type: 'released', objectId }))
    })
  }

  private join(ws: WebSocket, hello: ControlHello): Client {
    const client: Client = {
      ws,
      projectId: hello.projectId,
      userId: hello.userId,
      color: PRESENCE_COLORS[this.colorCounter++ % PRESENCE_COLORS.length],
    }
    let room = this.rooms.get(hello.projectId)
    if (!room) { room = new Set(); this.rooms.set(hello.projectId, room) }

    ws.send(encodeJsonFrame(Channel.Control, {
      type: 'welcome',
      userId: client.userId,
      color: client.color,
      peers: [...room].map((c) => ({ userId: c.userId, color: c.color })),
    }))

    // catch-up: everything the client is missing, as one ops frame
    const log = this.store.open(hello.projectId)
    const sv = hello.stateVector ? b64.decode(hello.stateVector) : null
    const diff = log.diffFor(sv)
    if (diff.byteLength > 2) ws.send(encodeFrame(Channel.Ops, diff)) // empty update encodes as 2 bytes

    // current lock table, so a late joiner shows peers' in-flight gestures
    const leases = this.lockTable(hello.projectId).snapshot()
    if (leases.length > 0)
      ws.send(encodeJsonFrame(Channel.Lock, { type: 'state', locks: leases }))

    room.add(client)
    // announce the join to existing members: without this, whoever joined
    // FIRST never learns a later joiner's color (welcome only covers
    // pre-existing peers) and paints their cursor invisibly
    this.fanOut(client, encodeJsonFrame(Channel.Presence, {
      userId: client.userId, color: client.color, joined: true,
    }))
    return client
  }

  /** Post-join control messages (§7.2 version operations). */
  private handleControl(client: Client, msg: Record<string, unknown>): void {
    const send = (obj: unknown) => client.ws.send(encodeJsonFrame(Channel.Control, obj))
    switch (msg.type) {
      case 'save': // Cmd+S from any collaborator
        this.saveVersion(client.projectId,
                         typeof msg.name === 'string' && msg.name ? msg.name : 'manual save',
                         client.userId)
        break
      case 'versions':
        send({ type: 'versions', list: this.versions.list(client.projectId) })
        break
      case 'version': {
        const data = typeof msg.id === 'string'
          ? this.versions.load(client.projectId, msg.id) : null
        if (data) send({ type: 'version', id: msg.id, data: b64.encode(data) })
        else send({ type: 'error', code: 'protocol', message: 'no such version' })
        break
      }
      case 'restoreCopy': { // §7.2 restore-as-copy: seed a NEW project
        const data = typeof msg.id === 'string'
          ? this.versions.load(client.projectId, msg.id) : null
        const newProjectId = typeof msg.newProjectId === 'string' && msg.newProjectId
          ? msg.newProjectId : `${client.projectId}-restore-${Date.now().toString(36)}`
        if (data === null)
        {
          send({ type: 'error', code: 'protocol', message: 'no such version' })
          break
        }
        this.store.open(newProjectId).append(data)
        send({ type: 'restored', projectId: newProjectId, fromVersion: msg.id })
        break
      }
      default:
        break
    }
  }

  private handleLock(client: Client, req: LockRequest): void {
    const table = this.lockTable(client.projectId)
    switch (req.action) {
      case 'acquire': {
        const r = table.acquire(client.userId, req.objectId, req.objectKind)
        if (r.ok)
          this.broadcast(client.projectId, encodeJsonFrame(Channel.Lock, {
            type: 'grant', objectId: r.lease.objectId, holder: r.lease.holder, expiresAt: r.lease.expiresAt,
          }))
        else
          client.ws.send(encodeJsonFrame(Channel.Lock, {
            type: 'denied', objectId: req.objectId, holder: r.holder,
          }))
        break
      }
      case 'renew': {
        const r = table.renew(client.userId, req.objectId)
        if (r.ok)
          client.ws.send(encodeJsonFrame(Channel.Lock, {
            type: 'grant', objectId: r.lease.objectId, holder: r.lease.holder, expiresAt: r.lease.expiresAt,
          }))
        else
          client.ws.send(encodeJsonFrame(Channel.Lock, {
            type: 'denied', objectId: req.objectId, holder: r.holder,
          }))
        break
      }
      case 'release': {
        if (table.release(client.userId, req.objectId))
          this.broadcast(client.projectId, encodeJsonFrame(Channel.Lock, {
            type: 'released', objectId: req.objectId,
          }))
        break
      }
    }
  }

  private fanOut(from: Client, frame: Uint8Array): void {
    const room = this.rooms.get(from.projectId)
    if (!room) return
    for (const peer of room) {
      if (peer === from || peer.ws.readyState !== WebSocket.OPEN) continue
      peer.ws.send(frame)
    }
  }

  /** Send to every open socket in the room, including the originator. */
  private broadcast(projectId: string, frame: Uint8Array): void {
    const room = this.rooms.get(projectId)
    if (!room) return
    for (const peer of room)
      if (peer.ws.readyState === WebSocket.OPEN) peer.ws.send(frame)
  }

  async close(): Promise<void> {
    clearInterval(this.sweeper)
    for (const room of this.rooms.values()) for (const c of room) c.ws.close()
    await new Promise<void>((res) => this.wss.close(() => res()))
    this.store.closeAll()
  }
}

// CLI entry: node --import tsx src/server.ts [port] [dataDir]
// Also hosts the C3 asset store on port+1 (convention the client relies on).
if (import.meta.url === `file://${process.argv[1]}`) {
  const port = Number(process.argv[2] ?? 8765)
  const dataDir = process.argv[3] ?? './data'
  const server = new SyncServer({ port, dataDir })
  server.listening().then(async (p) => {
    const { AssetStore } = await import('./assets.js')
    const assetPort = await new AssetStore(`${dataDir}/assets`).listen(p + 1)
    console.log(`sync server on :${p}, assets on :${assetPort}, data in ${dataDir}`)
  })
}
