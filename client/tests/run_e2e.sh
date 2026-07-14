#!/bin/bash
# Orchestrates the live C++<->JS end-to-end sync test.
# Usage: client/tests/run_e2e.sh (from repo root)
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PORT=${1:-18765}
DATA=$(mktemp -d)

cd "$ROOT/server"
node --import tsx src/server.ts "$PORT" "$DATA" &
SERVER_PID=$!
trap 'kill $SERVER_PID 2>/dev/null; rm -rf "$DATA"' EXIT
sleep 1

node --import tsx test/e2e-peer.mjs "$PORT" &
PEER_PID=$!

"$ROOT/client/build/sync_e2e_artefacts/Release/sync_e2e" "$PORT"
CPP_RC=$?
wait $PEER_PID
PEER_RC=$?

echo "---"
echo "cpp exit=$CPP_RC  js-peer exit=$PEER_RC"
[ "$CPP_RC" = 0 ] && [ "$PEER_RC" = 0 ]
