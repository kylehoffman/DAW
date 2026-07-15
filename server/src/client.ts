// Reference C2 client: local Y.Doc replica + WebSocket sync + presence.
// Used by integration tests and any JS tooling; the C++ client (yrs FFI)
// implements the same handshake.

import * as Y from 'yjs'
import { WebSocket } from 'ws'
import {
  Channel, ControlMessage, PresenceMessage, LockKind, LockServerMessage,
  encodeFrame, encodeJsonFrame, decodeFrame, decodeJson, b64,
} from './protocol.js'

export interface SyncClientOptions {
  url: string
  projectId: string
  userId: string
  token: string
  doc?: Y.Doc // reuse an existing replica (reconnect case)
}

export class SyncClient {
  readonly doc: Y.Doc
  readonly userId: string
  color = ''
  readonly peers = new Map<string, { color: string }>()
  readonly presence = new Map<string, PresenceMessage>()
  /** objectId -> holder userId, mirrored from server lock fan-out. */
  readonly locks = new Map<string, string>()
  onLockDenied: ((objectId: string, holder: string) => void) | null = null
  // §7.2 versions
  onSaved: ((version: unknown) => void) | null = null
  onVersions: ((list: unknown[]) => void) | null = null
  onVersionData: ((id: string, data: Uint8Array) => void) | null = null
  onRestored: ((projectId: string) => void) | null = null
  private ws: WebSocket | null = null
  private connected = false
  private readonly origin: string

  constructor(private readonly opts: SyncClientOptions) {
    this.doc = opts.doc ?? new Y.Doc({ gc: true })
    this.userId = opts.userId
    this.origin = `user:${opts.userId}` // C2 author tag
    this.doc.on('update', (update: Uint8Array, origin: unknown) => {
      // relay local edits only; remote/oplog updates must not echo
      if (origin === 'remote') return
      if (this.connected && this.ws) this.ws.send(encodeFrame(Channel.Ops, update))
    })
  }

  /** Run a local mutation with the author-tagged origin (C2). */
  transact(fn: () => void): void {
    this.doc.transact(fn, this.origin)
  }

  connect(): Promise<void> {
    return new Promise((resolve, reject) => {
      const ws = new WebSocket(this.opts.url)
      this.ws = ws
      ws.binaryType = 'nodebuffer'
      ws.once('open', () => {
        ws.send(encodeJsonFrame(Channel.Control, {
          type: 'hello',
          projectId: this.opts.projectId,
          userId: this.opts.userId,
          token: this.opts.token,
          stateVector: b64.encode(Y.encodeStateVector(this.doc)),
        }))
      })
      ws.on('message', (data: Buffer) => {
        const frame = decodeFrame(new Uint8Array(data))
        switch (frame.channel) {
          case Channel.Control: {
            const msg = decodeJson<ControlMessage>(frame.payload)
            if (msg.type === 'welcome') {
              this.color = msg.color
              for (const p of msg.peers) this.peers.set(p.userId, { color: p.color })
              this.connected = true
              // push everything the server may be missing (offline edits)
              const full = Y.encodeStateAsUpdate(this.doc)
              if (full.byteLength > 2) ws.send(encodeFrame(Channel.Ops, full))
              resolve()
            } else if (msg.type === 'error') {
              if (!this.connected) { reject(new Error(`${msg.code}: ${msg.message}`)); ws.close() }
            } else if ((msg as { type: string }).type === 'saved') {
              this.onSaved?.((msg as unknown as { version: unknown }).version)
            } else if ((msg as { type: string }).type === 'versions') {
              this.onVersions?.((msg as unknown as { list: unknown[] }).list)
            } else if ((msg as { type: string }).type === 'version') {
              const m = msg as unknown as { id: string; data: string }
              this.onVersionData?.(m.id, b64.decode(m.data))
            } else if ((msg as { type: string }).type === 'restored') {
              this.onRestored?.((msg as unknown as { projectId: string }).projectId)
            }
            break
          }
          case Channel.Ops:
            Y.applyUpdate(this.doc, new Uint8Array(frame.payload), 'remote')
            break
          case Channel.Lock: {
            const msg = decodeJson<LockServerMessage>(frame.payload)
            switch (msg.type) {
              case 'grant': this.locks.set(msg.objectId, msg.holder); break
              case 'released': this.locks.delete(msg.objectId); break
              case 'denied': this.onLockDenied?.(msg.objectId, msg.holder); break
              case 'state':
                this.locks.clear()
                for (const l of msg.locks) this.locks.set(l.objectId, l.holder)
                break
            }
            break
          }
          case Channel.Presence: {
            const p = decodeJson<PresenceMessage & { left?: boolean; joined?: boolean; color?: string }>(
              frame.payload)
            if (p.userId) {
              if (p.left) { this.presence.delete(p.userId); this.peers.delete(p.userId) }
              else {
                if (p.color) this.peers.set(p.userId, { color: p.color })
                if (!p.joined) this.presence.set(p.userId, p)
              }
            }
            break
          }
        }
      })
      ws.once('close', () => { this.connected = false })
      ws.once('error', (e) => reject(e))
    })
  }

  sendPresence(p: PresenceMessage): void {
    if (this.connected && this.ws) this.ws.send(encodeJsonFrame(Channel.Presence, p))
  }

  sendLock(action: 'acquire' | 'renew' | 'release', objectId: string, objectKind: LockKind = 'clip'): void {
    if (this.connected && this.ws)
      this.ws.send(encodeJsonFrame(Channel.Lock, { action, objectId, objectKind }))
  }

  sendControl(obj: Record<string, unknown>): void {
    if (this.connected && this.ws) this.ws.send(encodeJsonFrame(Channel.Control, obj))
  }

  disconnect(): Promise<void> {
    return new Promise((resolve) => {
      if (!this.ws || this.ws.readyState === WebSocket.CLOSED) return resolve()
      this.ws.once('close', () => resolve())
      this.ws.close()
    })
  }
}
