// Simulated multi-client harness: N Y.Doc replicas joined by a fake relay
// that can be partitioned per client. Update delivery is explicit (pump()),
// so tests control exactly when sync happens.
import * as Y from 'yjs'

export class Relay {
  constructor() {
    this.clients = []
    this.stats = { updates: 0, bytes: 0, maxUpdate: 0 }
  }

  join(name, docOpts = {}) {
    const doc = new Y.Doc(docOpts)
    const client = { name, doc, online: true, outbox: [], inbox: [] }
    doc.on('update', (update, origin) => {
      if (origin === 'remote') return
      this.stats.updates++
      this.stats.bytes += update.byteLength
      this.stats.maxUpdate = Math.max(this.stats.maxUpdate, update.byteLength)
      client.outbox.push(update)
    })
    this.clients.push(client)
    return client
  }

  setOnline(client, online) {
    client.online = online
  }

  // Deliver all queued updates between online clients until quiescent.
  pump() {
    let moved = true
    while (moved) {
      moved = false
      for (const from of this.clients) {
        if (!from.online || from.outbox.length === 0) continue
        const batch = from.outbox.splice(0)
        moved = true
        for (const to of this.clients) {
          if (to === from || !to.online) continue
          for (const u of batch) to.inbox.push(u)
        }
        // offline clients miss these forever; reconnect uses state vectors
      }
      for (const to of this.clients) {
        if (!to.online || to.inbox.length === 0) continue
        const batch = to.inbox.splice(0)
        moved = true
        for (const u of batch) Y.applyUpdate(to.doc, u, 'remote')
      }
    }
  }

  // Full state-vector reconciliation, as a reconnect would do.
  reconnect(client) {
    client.online = true
    client.outbox.length = 0
    client.inbox.length = 0
    for (const peer of this.clients) {
      if (peer === client || !peer.online) continue
      const toPeer = Y.encodeStateAsUpdate(client.doc, Y.encodeStateVector(peer.doc))
      const toClient = Y.encodeStateAsUpdate(peer.doc, Y.encodeStateVector(client.doc))
      this.stats.bytes += toPeer.byteLength + toClient.byteLength
      Y.applyUpdate(peer.doc, toPeer, 'remote')
      Y.applyUpdate(client.doc, toClient, 'remote')
    }
  }
}

export function snapshot(doc) {
  return JSON.stringify(doc.getMap('project').toJSON())
}

export function converged(...clients) {
  const first = snapshot(clients[0].doc)
  return clients.every((c) => snapshot(c.doc) === first)
}

let failures = 0
export function check(label, cond, detail = '') {
  const mark = cond ? 'PASS' : 'FAIL'
  if (!cond) failures++
  console.log(`  [${mark}] ${label}${detail ? ` — ${detail}` : ''}`)
}

export function section(title) {
  console.log(`\n=== ${title} ===`)
}

export function summary() {
  console.log(`\n${failures === 0 ? 'ALL CHECKS PASSED' : failures + ' CHECK(S) FAILED'}`)
  process.exitCode = failures === 0 ? 0 : 1
}

export function kb(n) {
  return (n / 1024).toFixed(1) + ' KB'
}
