#!/bin/bash
# Orchestrates the C++ transfer manager tests against the real asset store.
# Usage: client/tests/run_transfer_tests.sh (from repo root)
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PORT=${1:-18766}
DATA=$(mktemp -d)
WORK=$(mktemp -d)

cd "$ROOT/server"
node --import tsx src/assets.ts "$PORT" "$DATA" &
SERVER_PID=$!
trap 'kill $SERVER_PID 2>/dev/null; rm -rf "$DATA" "$WORK"' EXIT
sleep 1

"$ROOT/client/build/transfer_tests_artefacts/Release/transfer_tests" "$PORT" "$WORK"
