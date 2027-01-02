#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"
BUILD_DIR="${1:-$PROJECT_DIR/build/release}"
OUTPUT_DIR="${2:-$PROJECT_DIR/build/conformance-results}"
RUNNER="$SCRIPT_DIR/runner/node_modules/.bin/conformance"
SERVER="$BUILD_DIR/conformance/mcp-conformance-everything-server"
CLIENT="$BUILD_DIR/conformance/mcp-conformance-everything-client"
BASELINE="$SCRIPT_DIR/expected-failures.yml"
PENDING_BASELINE="$SCRIPT_DIR/expected-failures-pending.yml"
SPEC_VERSION="2025-11-25"
PORT="${MCP_CONFORMANCE_PORT:-3001}"
SERVER_TIMEOUT="${MCP_CONFORMANCE_SERVER_TIMEOUT:-15m}"
CLIENT_TIMEOUT="${MCP_CONFORMANCE_CLIENT_TIMEOUT:-10m}"

# shellcheck source=conformance/lib.sh
source "$SCRIPT_DIR/lib.sh"
require_runner "$RUNNER" "$SCRIPT_DIR/runner/package.json"
require_fixtures
require_empty_output_dir

mkdir -p "$OUTPUT_DIR/server" "$OUTPUT_DIR/server-pending" "$OUTPUT_DIR/client" \
    "$OUTPUT_DIR/client-backcompat"

{
    echo "runner=@modelcontextprotocol/conformance@$runner_version"
    echo "protocol_version=$SPEC_VERSION"
    print_source_metadata
} >"$OUTPUT_DIR/metadata.txt"

trap stop_server EXIT
start_server "$OUTPUT_DIR/server"

set +e
timeout --signal=INT --kill-after=10s "$SERVER_TIMEOUT" "$RUNNER" server \
    --url "http://127.0.0.1:$PORT/mcp" \
    --suite active \
    --spec-version "$SPEC_VERSION" \
    --expected-failures "$BASELINE" \
    --output-dir "$OUTPUT_DIR/server/results" \
    2>&1 | tee "$OUTPUT_DIR/server/runner.log"
server_status=${PIPESTATUS[0]}

# The pending suite holds the scenarios the runner does not score yet. Its baseline fails a
# scenario on any warning, so check_pending_sse.py checks server-sse-polling check by check.
timeout --signal=INT --kill-after=10s "$SERVER_TIMEOUT" "$RUNNER" server \
    --url "http://127.0.0.1:$PORT/mcp" \
    --suite pending \
    --spec-version "$SPEC_VERSION" \
    --expected-failures "$PENDING_BASELINE" \
    --output-dir "$OUTPUT_DIR/server-pending/results" \
    2>&1 | tee "$OUTPUT_DIR/server-pending/runner.log"
pending_status=${PIPESTATUS[0]}
python3 "$SCRIPT_DIR/check_pending_sse.py" "$OUTPUT_DIR/server-pending/results" \
    2>&1 | tee -a "$OUTPUT_DIR/server-pending/runner.log"
pending_check_status=${PIPESTATUS[0]}
if [[ "$pending_status" -eq 0 && "$pending_check_status" -ne 0 ]]; then
    pending_status=$pending_check_status
fi

timeout --signal=INT --kill-after=10s "$CLIENT_TIMEOUT" "$RUNNER" client \
    --command "exec $CLIENT" \
    --suite core \
    --timeout 30000 \
    --spec-version "$SPEC_VERSION" \
    --expected-failures "$BASELINE" \
    --output-dir "$OUTPUT_DIR/client/results" \
    2>&1 | tee "$OUTPUT_DIR/client/runner.log"
client_status=${PIPESTATUS[0]}

# No --spec-version: that filter leaves the back-compat suite empty.
timeout --signal=INT --kill-after=10s "$CLIENT_TIMEOUT" "$RUNNER" client \
    --command "exec $CLIENT" \
    --suite backcompat \
    --timeout 30000 \
    --expected-failures "$BASELINE" \
    --output-dir "$OUTPUT_DIR/client-backcompat/results" \
    2>&1 | tee "$OUTPUT_DIR/client-backcompat/runner.log"
backcompat_status=${PIPESTATUS[0]}
backcompat_results="$(find "$OUTPUT_DIR/client-backcompat/results" -name checks.json 2>/dev/null |
    wc -l)"
if [[ "$backcompat_status" -eq 0 && "$backcompat_results" -lt 2 ]]; then
    echo "The back-compat suite produced $backcompat_results results; expected 2" >&2
    backcompat_status=1
fi
set -e

python3 "$SCRIPT_DIR/summarize.py" \
    --server-results "$OUTPUT_DIR/server/results" \
    --server-pending-results "$OUTPUT_DIR/server-pending/results" \
    --client-results "$OUTPUT_DIR/client/results" \
    --client-backcompat-results "$OUTPUT_DIR/client-backcompat/results" \
    --output-dir "$OUTPUT_DIR" \
    --server-status "$server_status" \
    --server-pending-status "$pending_status" \
    --client-status "$client_status" \
    --client-backcompat-status "$backcompat_status"

if [[ "$server_status" -ne 0 || "$pending_status" -ne 0 || "$client_status" -ne 0 ||
    "$backcompat_status" -ne 0 ]]; then
    echo "Conformance regression detected (server=$server_status," \
        "server-pending=$pending_status, client=$client_status," \
        "client-backcompat=$backcompat_status)" >&2
    exit 1
fi
