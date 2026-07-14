// Server-authoritative lock leases (C2 lock channel, PLAN.md §3.1).
//
// One table per project; the server is the single authority — no lock state
// ever enters the CRDT doc. Leases expire after ttlMs (60 s in production)
// unless heartbeat-renewed; a holder's disconnect frees everything it held.
// Locks restrict writing only — every client always views live state.

import { LockKind } from './protocol.js'

export interface Lease {
  objectId: string
  objectKind: LockKind
  holder: string // userId
  expiresAt: number // server clock, ms epoch
}

export type LockResult =
  | { ok: true; lease: Lease }
  | { ok: false; holder: string }

export class LockTable {
  private readonly leases = new Map<string, Lease>()

  constructor(private readonly ttlMs: number, private readonly now: () => number = Date.now) {}

  /** Acquire (or re-acquire/extend — acquiring your own lease renews it). */
  acquire(userId: string, objectId: string, objectKind: LockKind): LockResult {
    const existing = this.live(objectId)
    if (existing && existing.holder !== userId) return { ok: false, holder: existing.holder }
    const lease: Lease = { objectId, objectKind, holder: userId, expiresAt: this.now() + this.ttlMs }
    this.leases.set(objectId, lease)
    return { ok: true, lease }
  }

  /** Heartbeat renewal — holder only. */
  renew(userId: string, objectId: string): LockResult {
    const existing = this.live(objectId)
    if (!existing) return { ok: false, holder: '' } // expired under you: not renewable
    if (existing.holder !== userId) return { ok: false, holder: existing.holder }
    existing.expiresAt = this.now() + this.ttlMs
    return { ok: true, lease: existing }
  }

  /** Explicit release — holder only; releasing something you don't hold is a no-op. */
  release(userId: string, objectId: string): boolean {
    const existing = this.live(objectId)
    if (!existing || existing.holder !== userId) return false
    this.leases.delete(objectId)
    return true
  }

  /** Free everything a departing client held. Returns the freed objectIds. */
  releaseAllFor(userId: string): string[] {
    const freed: string[] = []
    for (const [id, lease] of this.leases)
      if (lease.holder === userId) { this.leases.delete(id); freed.push(id) }
    return freed
  }

  /** Drop expired leases. Returns the expired objectIds (for fan-out). */
  sweep(): string[] {
    const t = this.now()
    const expired: string[] = []
    for (const [id, lease] of this.leases)
      if (lease.expiresAt <= t) { this.leases.delete(id); expired.push(id) }
    return expired
  }

  holderOf(objectId: string): string | null {
    return this.live(objectId)?.holder ?? null
  }

  snapshot(): Lease[] {
    this.sweep()
    return [...this.leases.values()]
  }

  private live(objectId: string): Lease | null {
    const lease = this.leases.get(objectId)
    if (!lease) return null
    if (lease.expiresAt <= this.now()) { this.leases.delete(objectId); return null }
    return lease
  }
}
