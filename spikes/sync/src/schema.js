// PLAN.md §2.4 schema mapped onto Yjs types.
//
// Track ordering note: Y.Array "move" is delete+reinsert, which duplicates
// under concurrent moves. We therefore store track order as a fractional
// index ("ord" field) on each track and keep tracks in a Y.Map keyed by id.
// scenarios.js tests BOTH approaches to document the failure mode.
import * as Y from 'yjs'

export function initProject(doc, { tempo = 120, sampleRate = 48000 } = {}) {
  const project = doc.getMap('project')
  doc.transact(() => {
    const settings = new Y.Map()
    settings.set('tempo', tempo)
    settings.set('timeSig', '4/4')
    settings.set('sampleRate', sampleRate)
    settings.set('trackSoftCap', 64)
    project.set('settings', settings)
    project.set('tracks', new Y.Map()) // id -> Track, ordered by 'ord'
    project.set('meta', new Y.Map())
  })
  return project
}

export function addTrack(doc, { id, name, type = 'audio', ord }) {
  const tracks = doc.getMap('project').get('tracks')
  doc.transact(() => {
    const t = new Y.Map()
    t.set('id', id)
    t.set('name', name)
    t.set('type', type)
    t.set('ord', ord)
    t.set('clips', new Y.Map()) // id -> Clip
    t.set('chain', new Y.Map()) // id -> PluginSlot (ordered by 'ord')
    const mixer = new Y.Map()
    mixer.set('gain', 0.0)
    mixer.set('pan', 0.0)
    t.set('mixer', mixer)
    tracks.set(id, t)
  })
  return tracks.get(id)
}

export function addClip(doc, trackId, { id, assetRef = null, start, length, gain = 0 }) {
  const track = doc.getMap('project').get('tracks').get(trackId)
  doc.transact(() => {
    const c = new Y.Map()
    c.set('id', id)
    c.set('assetRef', assetRef)
    c.set('start', start)
    c.set('offset', 0)
    c.set('length', length)
    c.set('gain', gain)
    c.set('fadeIn', 0)
    c.set('fadeOut', 0)
    track.get('clips').set(id, c)
  })
  return track.get('clips').get(id)
}

export function addPluginSlot(doc, trackId, { id, name, vendor, ord, ownerUserId }) {
  const track = doc.getMap('project').get('tracks').get(trackId)
  doc.transact(() => {
    const s = new Y.Map()
    s.set('id', id)
    s.set('ident', JSON.stringify({ name, vendor, format: 'VST3' }))
    s.set('ord', ord)
    s.set('ownerUserId', ownerUserId)
    s.set('params', new Y.Map()) // paramId -> float (CRDT per-parameter)
    const blob = new Y.Map() // atomic: version counter + assetRef, LWW
    blob.set('version', 0)
    blob.set('assetRef', null)
    s.set('stateBlob', blob)
    track.get('chain').set(id, s)
  })
  return track.get('chain').get(id)
}

// Ordered view over a Y.Map of {ord}-bearing entries.
// Equal ords MUST tie-break on id (contract C2): concurrent inserts can
// compute the same fractional index, and without a deterministic tiebreak
// replicas would disagree on display order while "converged" on state.
export function ordered(ymap) {
  return [...ymap.values()].sort((a, b) =>
    (a.get('ord') - b.get('ord')) || (a.get('id') < b.get('id') ? -1 : a.get('id') > b.get('id') ? 1 : 0))
}

// Fractional index between two neighbors.
export function ordBetween(before, after) {
  if (before == null && after == null) return 1
  if (before == null) return after - 1
  if (after == null) return before + 1
  return (before + after) / 2
}
