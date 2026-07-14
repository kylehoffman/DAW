#!/bin/bash
# Orchestrates the P5 render-path tests (needs the C3 asset store).
# Usage: client/tests/run_render_tests.sh (from repo root)
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PORT=${1:-18768}
DATA=$(mktemp -d)

cd "$ROOT/server"
node --import tsx src/assets.ts "$PORT" "$DATA" &
SERVER_PID=$!
trap 'kill $SERVER_PID 2>/dev/null; rm -rf "$DATA"' EXIT
sleep 1

"$ROOT/client/build/render_tests_artefacts/Release/render_tests" \
  "$ROOT/client/build/plugin_host_artefacts/Release/plugin_host" \
  "$ROOT/client/build/TestGain_artefacts/Release/VST3/TestGain.vst3" \
  "$PORT"
