# run.sh and run_alpha.sh set PROJECT_DIR, SERVER, CLIENT, OUTPUT_DIR and PORT before they source this.

# Sets runner_version, and fails unless it is the version that package.json pins.
require_runner() {
    local runner="$1" package_json="$2" expected_version
    if [[ ! -x "$runner" ]]; then
        echo "Conformance runner is not installed; run:" \
            "npm ci --ignore-scripts --prefix $(dirname "$package_json")" >&2
        return 2
    fi
    runner_version="$("$runner" --version)"
    expected_version="$(python3 -c '
import json, sys
print(json.load(open(sys.argv[1]))["dependencies"]["@modelcontextprotocol/conformance"])
' "$package_json")"
    if [[ "$runner_version" != "$expected_version" ]]; then
        echo "Unexpected conformance runner version: $runner_version (expected $expected_version)" >&2
        return 2
    fi
}

require_fixtures() {
    if [[ ! -x "$SERVER" || ! -x "$CLIENT" ]]; then
        echo "Conformance fixtures are missing; run: python scripts/build.py --conformance" >&2
        return 2
    fi
}

require_empty_output_dir() {
    if [[ -d "$OUTPUT_DIR" ]] && [[ -n "$(find "$OUTPUT_DIR" -mindepth 1 -print -quit)" ]]; then
        echo "Conformance output directory must be empty: $OUTPUT_DIR" >&2
        return 2
    fi
}

print_source_metadata() {
    local revision="unknown" dirty="unknown" value
    if value="$(git -C "$PROJECT_DIR" rev-parse HEAD 2>/dev/null)"; then
        revision="$value"
    fi
    if value="$(git -C "$PROJECT_DIR" status --porcelain 2>/dev/null)"; then
        dirty="false"
        if [[ -n "$value" ]]; then
            dirty="true"
        fi
    fi
    echo "source_revision=$revision"
    echo "source_tree_dirty=$dirty"
    echo "started_at=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
}

server_pid=""
stop_server() {
    if [[ -n "$server_pid" ]] && kill -0 "$server_pid" 2>/dev/null; then
        kill "$server_pid" 2>/dev/null || true
        wait "$server_pid" 2>/dev/null || true
    fi
    server_pid=""
}

# Returns once the server answers. Its output goes to the given directory.
start_server() {
    local log_dir="$1"
    "$SERVER" "$PORT" >"$log_dir/stdout.txt" 2>"$log_dir/stderr.txt" &
    server_pid=$!
    for _ in {1..100}; do
        if ! kill -0 "$server_pid" 2>/dev/null; then
            echo "Conformance server exited before becoming ready" >&2
            return 1
        fi
        if curl --silent --show-error --connect-timeout 1 --max-time 1 --output /dev/null \
            "http://127.0.0.1:$PORT/mcp"; then
            return 0
        fi
        sleep 0.1
    done
    echo "Conformance server did not become ready" >&2
    return 1
}
