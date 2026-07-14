# Vendored dependencies

## y-crdt (yrs)

The Rust port of Yjs, wire-compatible with the Yjs binary update format. The
C++ client links its C FFI (`yffi` crate → `libyrs.a` + `libyrs.h`) to keep a
local CRDT replica that speaks the same ops as the Node/Yjs sync server.

- **Source:** https://github.com/y-crdt/y-crdt
- **Pinned at:** `v0.26.0` (commit `5238955`)
- **Why not latest (v0.27.x):** 0.27 uses `if let` match guards, a Rust
  feature still unstable on the toolchain here (E0658). 0.26.0 builds clean
  and covers everything P1 needs. Revisit when the guard feature stabilizes
  or the toolchain moves.

**Build** (produces `target/release/libyrs.a`, gitignored):

```sh
cd client/vendor/y-crdt
cargo build --release -p yffi
```

The generated C header lives at `tests-ffi/include/libyrs.h`; the client's
CMake picks up both automatically.

Vendored as a git submodule (see `.gitmodules`), pinned to the `v0.26.0`
commit above. After cloning this repo:

```sh
git submodule update --init client/vendor/y-crdt
```
