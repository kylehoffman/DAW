// C2 wire framing (docs/contracts/C2-op-wire-schema.md), P1 subset.
//
// Binary frame layout:
//   byte 0        protocol version (1)
//   byte 1        channel: 0=control, 1=ops, 2=presence  (3=lock reserved, P2)
//   bytes 2..     payload
//
// ops payload:      raw Yjs binary update (opaque to the server's relay path)
// control/presence: UTF-8 JSON
//
// The C2 envelope fields (projectId, userId, seq) live at the connection
// level: projectId/userId are established by the control hello and bound to
// the socket server-side; seq is per-connection implicit in TCP ordering for
// P1 (explicit seq comes with reconnect resume in a later rev).

export const PROTOCOL_VERSION = 1

export enum Channel {
  Control = 0,
  Ops = 1,
  Presence = 2,
  Lock = 3, // reserved, P2
}

export interface ControlHello {
  type: 'hello'
  projectId: string
  userId: string
  token: string
  stateVector: string // base64 Yjs state vector
}

export interface ControlWelcome {
  type: 'welcome'
  userId: string
  color: string
  peers: { userId: string; color: string }[]
}

export interface ControlError {
  type: 'error'
  code: 'auth' | 'protocol'
  message: string
}

export type ControlMessage = ControlHello | ControlWelcome | ControlError

// ---- lock channel (C2 §lock: server-authoritative lease) --------------------

export type LockKind = 'clip' | 'pluginSlot'

export interface LockRequest {
  action: 'acquire' | 'renew' | 'release'
  objectId: string
  objectKind: LockKind
}

export type LockServerMessage =
  | { type: 'grant'; objectId: string; holder: string; expiresAt: number }
  | { type: 'denied'; objectId: string; holder: string }
  | { type: 'released'; objectId: string }
  // full table snapshot, sent once on join (late joiners see current leases)
  | { type: 'state'; locks: { objectId: string; holder: string; expiresAt: number; objectKind: LockKind }[] }

export interface PresenceMessage {
  userId?: string // filled by server on fan-out
  cursor?: { trackId: string; tick: number }
  selection?: string[]
  playhead?: number
  flags?: { monitoring?: boolean; recording?: boolean }
}

export function encodeFrame(channel: Channel, payload: Uint8Array): Uint8Array {
  const frame = new Uint8Array(2 + payload.byteLength)
  frame[0] = PROTOCOL_VERSION
  frame[1] = channel
  frame.set(payload, 2)
  return frame
}

export function encodeJsonFrame(channel: Channel, obj: unknown): Uint8Array {
  return encodeFrame(channel, new TextEncoder().encode(JSON.stringify(obj)))
}

export interface DecodedFrame {
  channel: Channel
  payload: Uint8Array
}

export function decodeFrame(data: Uint8Array): DecodedFrame {
  if (data.byteLength < 2) throw new Error('frame too short')
  if (data[0] !== PROTOCOL_VERSION) throw new Error(`unsupported protocol version ${data[0]}`)
  const channel = data[1]
  if (channel > Channel.Lock) throw new Error(`unknown channel ${channel}`)
  return { channel, payload: data.subarray(2) }
}

export function decodeJson<T>(payload: Uint8Array): T {
  return JSON.parse(new TextDecoder().decode(payload)) as T
}

export const b64 = {
  encode: (u: Uint8Array): string => Buffer.from(u).toString('base64'),
  decode: (s: string): Uint8Array => new Uint8Array(Buffer.from(s, 'base64')),
}
