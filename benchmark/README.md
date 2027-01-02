# MCP benchmark

A reproducible, end-to-end benchmark for MCP servers. The workload sends MCP
requests over HTTP and exercises the same Redis and HTTP application operations
for every comparable C++ SDK.

## Highlights

Release 0.5.0 at full load, with every server limited to 2 CPUs on the same
machine ([all results](RESULTS.md)):

- **The highest throughput of every SDK measured, in every session mode**: 16% to
  18% more operations per second than the official Rust SDK, 3.5 to 5.4 times as
  many as the Go SDK and 13 to 18 times as many as the Python SDK.
- **The least memory of every SDK measured**: 9 to 14 MiB at the 95th percentile,
  against 15 to 22 MiB for Rust, 17 to 18 MiB for Go and over 270 MiB for Python.
- **A lower p99 latency than the official SDKs**: 3.8 to 4.6 ms, against 5.1 to
  5.9 ms for Rust, 15 to 28 ms for Go and 79 to 132 ms for Python.
- **Less CPU per operation than Rust**: 14% to 18% less.
- **Fast without coroutines too**: in sync mode, with plain-function handlers, it
  still serves 2% to 6% more operations per second than Rust.

| Operations per second | This SDK | Rust SDK | Go SDK | Python SDK |
|---|---:|---:|---:|---:|
| Protocol `2026-07-28` | 26,454 | 22,470 | 5,078 | 1,970 |
| Older protocol, stateless | 20,115 | 17,087 | 3,690 | 1,098 |
| Older protocol, with sessions | 14,966 | 12,854 | 4,282 | not measured |

The sync mode line aside, these are the figures of the build with
[coroutine handlers](#coroutine-workload). The [full results](RESULTS.md) cover
every build, a fixed moderate load and the other C++ SDKs.

## Origin

The application workload is based on
[TM Dev Lab v2](https://github.com/thiagomendes/benchmark-mcp-servers-v2), pinned
to commit `8a9a5f8ef505f46b6079072ef4603304ca672e33`. That repository supplies the API
service and Redis seeder. The Python, Go and Rust baselines are its servers ported
to the official SDKs; see
[Language baselines](#language-baselines). Load generation uses the audited
local profile in `alternatives/benchmark.js`; it does not use the upstream k6
script.

The measured results are in [RESULTS.md](RESULTS.md). A reduced smoke test proves
that the harness works; it is not a performance result.

## Prerequisites

- A Linux host with Docker cgroup accounting enabled; the harness reads Linux
  CPU affinity and cgroup files and uses host networking
- Docker with Compose v2 (`docker compose`)
- `python3`, `jq`, and `git`

k6 runs from a container image pinned by digest, so a host k6 installation is
not required. The server under test needs two CPUs on separate physical cores
of the orchestrator's effective affinity set, and a full-duration run needs as
many further CPUs as the limits of Redis, the API service and k6 add up to:
7 for the paced load model and 17 for the capacity model (see
[Concurrency and resource controls](#concurrency-and-resource-controls)).

## Quick start

```bash
cd benchmark

# Run the five comparable C++ SDKs.
./run.sh cpp-sdks

# Run the language baselines as a diagnostic (not a publishable ranking).
./run.sh baseline

# Run the comparable C++ SDKs and the language baselines in one run.
./run.sh all

# Run the C++ SDKs, ours-coroutines, ours-sync, their TCP_NODELAY builds, and the
# language baselines in one counterbalanced run.
./run.sh full

# Run selected servers.
./run.sh ours-comparable-stateful hkr04

# Compare this SDK's thread-based and coroutine-based workloads.
./run.sh ours-comparable-stateful ours-coroutines-stateful

# Compare this SDK's async mode and sync mode on the same workload.
./run.sh ours-comparable-stateful ours-sync-stateful
```

The default C++ comparison measures each SDK in three runs, each with 50 virtual
users and five minutes of constant load. Environment variables that `run.sh`
reads can shorten a local smoke test, whose results do not compare with
[RESULTS.md](RESULTS.md). Only one `run.sh` may use the host at a time: an
exclusive lock in `/tmp` rejects a second one, from any checkout, before the two
can share the fixed containers or ports.

The result-directory suffix and `run_manifest.json` identify the effective
profile:

| Invocation | Result profile | What the results are good for |
|---|---|---|
| `./run.sh cpp-sdks` with exact defaults | `production` | Comparing the C++ SDKs, once every gate passes |
| `./run.sh baseline` with exact defaults | `baseline-diagnostic` | Diagnosis only; the servers do not do equal work |
| `./run.sh full` with exact defaults | `production-full` | Comparing all servers, once every gate passes; the pause per iteration caps the offered load at 4,000 operations per second |
| `BENCHMARK_LOAD_MODEL=capacity ./run.sh full` with exact defaults | `capacity-full` | Comparing all servers, once every gate passes; the target's CPU limit sets each cell's throughput |
| Any parameter override or other server selection | `smoke` | Checking that the harness works |
| `BENCHMARK_LOAD_MODEL=capacity` with any parameter override or other server selection | `capacity-smoke` | Checking that the harness works |

In `run_manifest.json`, `publishable_candidate` becomes true when a run of the
`production`, `production-full` or `capacity-full` profile reaches
`status: "complete"`. A script that reads a result must check both fields and
`failed_cells`, since a capacity run whose only failures are cell failures still
ends `complete` with exit 0. Git ignores the result directories.

## Comparable C++ scope

`cpp-sdks` contains five public-API adapters:

| Benchmark name | SDK | Host port |
|---|---|---:|
| `ours-comparable-stateful`, `ours-comparable-stateless`, `ours-comparable-modern` | this SDK | 8089 |
| `hkr04` | hkr04/cpp-mcp | 8084 |
| `fastmcpp` | FastMCPP | 8085 |
| `cxxmcp`, `cxxmcp-modern` | cxxmcp | 8086 |
| `neumann` | Neumann-Labs/mcp-cpp | 8087 |

`ours-coroutines-stateful`, `ours-coroutines-stateless` and `ours-coroutines-modern` (host port 8098) are not part of
`cpp-sdks`. They run a second build of this SDK's adapter whose tool handlers are C++20 coroutines; see
[Coroutine workload](#coroutine-workload). Select them by name or through `full`.

`ours-sync-stateful`, `ours-sync-stateless` and `ours-sync-modern` (host port 8099) are not part of `cpp-sdks`
either. They serve the shared workload through this SDK's sync mode; see
[Sync mode workload](#sync-mode-workload). Select them by name or through `full`.

External source repositories and exact commits are recorded in
`alternatives/sources.tsv`. The adapters use each SDK's public API. They do not
copy, vendor, patch, or bypass another SDK's protocol or server implementation.

The harness pins direct source commits and top-level container images, but it
does not claim a bit-for-bit hermetic rebuild. Ubuntu package repositories and
transitive dependencies resolved by the alternatives' CMake builds are not all
content-addressed; their resolved image identities are therefore captured with
each run.

Every C++ target, this SDK's included, is built on Ubuntu 26.04. On Ubuntu
24.04, whose glibc is 2.39, cxxmcp and the TCP_NODELAY build of
Neumann-Labs/mcp-cpp crashed under the capacity load model: both detach a thread
they start for a request, and that glibc's `pthread_detach()` can read the
thread's state after the thread has freed it ([glibc bug
19951](https://sourceware.org/bugzilla/show_bug.cgi?id=19951)). The
`pthread_detach()` of Ubuntu 26.04's glibc 2.43 does not.

Gopher MCP remains recorded in the source manifest but excluded from this
group. Its public server transport uses legacy HTTP+SSE rather than the single
Streamable HTTP endpoint exercised here, so including it would test a different
transport contract. cxxmcp is included: the local client sends the required
negotiated protocol-version header after initialization.

## Session modes

A server name carries the session mode the server runs older protocol revisions in. Protocol
`2026-07-28` has no sessions, so the mode only matters for the revisions before it. `run.sh` passes
the mode to the server as `MCP_SESSION_MODE` (`stateful` or `stateless`) when it starts the service,
records it in `run_manifest.json` under `session_modes`, and prints it in `comparison.txt`.
Both keys of an SDK start the same container.

| SDK | Stateful | Stateless |
|---|---|---|
| this SDK (threads, coroutines, sync mode) | `ours-comparable-stateful`, `ours-coroutines-stateful`, `ours-sync-stateful` | `ours-comparable-stateless`, `ours-coroutines-stateless`, `ours-sync-stateless` |
| Rust (`rmcp`) | `rust-stateful` | `rust-stateless` |
| Go | `go-stateful` | `go-stateless` |
| Python | none | `python-stateless` |
| hkr04, FastMCPP, cxxmcp, Neumann and their TCP_NODELAY builds | `hkr04`, `fastmcpp`, `cxxmcp`, `neumann` (and `-nodelay`) | none |

Protocol `2026-07-28` runs under the names `ours-comparable-modern`, `ours-coroutines-modern`,
`ours-sync-modern`, `python-modern`, `go-modern` and `rust-modern`. They start the same containers, request that
revision through `alternatives/benchmark_modern.js` and the verifier's `--protocol-version
2026-07-28` (a `server/discover` check, then self-contained requests), and show `sessionless` in the
Mode column. Every request of `benchmark_modern.js` carries its own id, built from the number of the virtual user
and a counter of that user's requests, so no two requests of one k6 process share one except the
single request in `setup()`, which uses id 1; the warmup and the measurement are separate processes. cxxmcp serves the
revision from v1.3.0 and has the keys `cxxmcp-modern` and `cxxmcp-nodelay-modern`; with a fixed id it
answered 562 of 800 requests of 20 concurrent clients with `"duplicate client request id"`.
hkr04, FastMCPP and Neumann-Labs answer every `initialize` with an older revision, including when it
asks for `2026-07-28`, so they have no key for it (checked against the pinned commits).

A server that has no switch for a mode has no name for it, so it is left out of that comparison
rather than approximated. The reasons, read from each SDK's source at the pinned commit and, for
Python, observed on the benchmark container:

- hkr04, FastMCPP and Neumann-Labs only serve sessions: a request without a known session id is
  rejected.
- cxxmcp can serve stateless requests, but only those that carry the protocol version, client
  information and capabilities in `_meta`. The k6 profile does not send them, so the harness
  does not offer that mode.
- The Python container runs four uvicorn workers. Sessions live in the memory of one worker, so
  the session id of a later request reaches a worker that does not hold it and the server answers
  404. A stateful run would need a single worker, which is a different deployment from the
  stateless run.

Each server answers `initialize` with the revision it chooses, so the stateful runs do not share
one revision. By their source, hkr04 answers `2025-03-26`, FastMCPP `2024-11-05` and Neumann-Labs
`2025-11-25` whatever the client requests. `comparison.txt` records the revision each row
measured.

## Language baselines

The baseline group is separate from the comparable C++ group. Each baseline is
a standalone server application written against its language's official MCP
SDK, not an adapter over the shared C++ workload:

| Benchmark name | SDK | Host port |
|---|---|---:|
| `python-stateless` | Python SDK (`mcp` 2.3.0) | 8081 |
| `go-stateful`, `go-stateless` | Go SDK (`github.com/modelcontextprotocol/go-sdk` v1.8.0) | 8082 |
| `rust-stateful`, `rust-stateless` | Rust SDK (`rmcp` 3.8.0) | 8083 |

The pinned upstream repository supplies the shared infrastructure; the three servers are the
copies under `baselines/`. The upstream Python server was written for the 1.x `mcp` API, which the
2.x releases removed, and its version ranges now resolve to 2.x. The
`baselines/python-server` copy makes only the changes 2.x requires: `FastMCP`
became `MCPServer`, the stateless JSON transport options moved to
`streamable_http_app()`, and the server passes the `mcp` package version as its
own because 2.x no longer fills it in. It also pins its dependencies and base
image. The optimized `cpp` baseline is retained as a separate application
implementation and must not be presented as an SDK-adapter result.

Python, Go, and Rust are rerun after harness changes. The Python, Go and Rust copies pin their
dependencies (`constraints.txt`, `go.sum`, `Cargo.lock`) and their base images by digest.
`baselines/go-server` is the upstream Go server built against the Go SDK release that serves
`2026-07-28`; the workload is unchanged. The Rust copy also sets `TCP_NODELAY` on the connections
its listener accepts, as the Go server does; the upstream Rust server sets it only on its outbound
HTTP client. Exact built image identities are retained with every run.

Every target uses the same `upstream-v2-strict-mcp-v1` measurement eligibility
contract. It preserves the pinned benchmark's observable business predicates
while adding uniform MCP lifecycle, zero-error, resource, and Redis-side-effect
gates. The five C++ adapters also must pass `adapter-exact-v1` during preflight
and postflight because their glue and shared workload are controlled here; that
supplemental check does not execute in the measured k6 path.

The supplemental diagnostics do not exclude otherwise working language
baselines. Python advertises unconstrained array elements for its untyped
`items: list` parameter, and the `checkout` schema the Go SDK derives from the
Go server's argument types differs from the adapters' exact schema. Both accept
the canonical checkout call, pass the inherited observable predicates and the
direct Redis side-effect gate, and record the corresponding `adapter-exact-v1`
diagnostic as false. Because each baseline is its own application, the language
baselines are reported in their own table next to this SDK rather than in the
C++ SDK ranking.

## TCP_NODELAY builds

hkr04, FastMCPP, cxxmcp, and Neumann serve HTTP through cpp-httplib, which
leaves `TCP_NODELAY` off unless `CPPHTTPLIB_TCP_NODELAY` is defined as true.
None of the four turns it on. The `hkr04-nodelay`, `fastmcpp-nodelay`,
`cxxmcp-nodelay`, and `neumann-nodelay` targets build the same adapters with
`CPPHTTPLIB_TCP_NODELAY=true`, listen on ports 8094 to 8097, and must pass the
same supplemental adapter checks as the default builds. They measure how much
of each SDK's result depends on that one socket option. They are not part of
`cpp-sdks` and are never ranked against the default builds.

## Workload

Every comparable adapter registers the same three tools and uses the shared
`benchmark_workload` implementation:

| Tool | End-to-end operations |
|---|---|
| `search_products` | HTTP product search in parallel with Redis popularity lookup |
| `get_user_cart` | Redis cart lookup followed by HTTP product lookup and Redis history lookup |
| `checkout` | HTTP total calculation, Redis rate-limit increment, history append, and popularity update submitted concurrently |

Each virtual user repeatedly opens MCP sessions, calls all three tools, calls
`tools/list`, and closes stateful sessions. The headline operations rate counts
`tools/call` and `tools/list` responses only after their shape and universal
contract checks have run. Raw HTTP request rate is reported separately because it also
includes initialization, notification, and session cleanup traffic. Tool-call
latency is collected in one combined k6 trend across the three tools, with each
tool also reported separately.

This is an end-to-end Redis/HTTP workload. It is not a parser-only,
serialization-only, or in-process SDK microbenchmark.

## Coroutine workload

`ours-comparable` runs the shared, synchronous `benchmark_workload`: each tool
handler blocks on libcurl and hiredis, submits its parallel steps to a 64-thread
pool, and runs on a 50-thread handler pool. `ours-coroutines` runs the same
tools as coroutines. `common/async_workload.cpp` reaches the API service and
Redis through asio sockets (a Beast HTTP client and a small RESP client), a
handler suspends while it waits, and the parallel steps of one tool call run
concurrently without extra threads. It sets no handler pool; the two I/O threads
run the handlers.

The Redis commands, HTTP requests, and result shape match the shared workload,
and `ours-coroutines` must pass the same `upstream-v2-strict-mcp-v1` and
`adapter-exact-v1` checks as `ours-comparable`. Two differences remain: the
shared workload gives each HTTP request a 10 s timeout and a 2 s connect
timeout, and the coroutine workload sets neither; and the coroutine workload
retries a request once on a fresh connection when a pooled one was closed by
the peer while idle.

The other C++ SDKs take a tool handler as a function that returns its result, so
each of their handlers holds a thread until its result is ready.
`ours-coroutines` is listed with them in the C++ tables, labelled as this
workload: a difference between its rows and another SDK's includes these clients
and the two differences above as well as the SDK. The build is chosen with the
`OURS_MODEL` build argument of `alternatives/Dockerfile.ours` (`threads`, the
default, `coroutines` or `sync`).

## Sync mode workload

`ours-sync` runs the shared `benchmark_workload` that `ours-comparable` runs,
written as a sync mode program (`alternatives/adapters/ours_sync.cpp`): one
`Server` constructed with a name and version, plain-function tool handlers that
return the workload's JSON text, a 50-thread `Runtime` passed to
`set_handler_executor()`, and `run_http()`. The two builds differ in what sync
mode decides for the program: `run_http()` runs the server's event loop on the
calling thread alone, where `ours-comparable` runs it on two I/O threads, and it
serves every session with the one `Server`, where `ours-comparable` builds a
`Server` per session. Both pass the same `upstream-v2-strict-mcp-v1` and
`adapter-exact-v1` checks, and `ours-sync` is reported next to `ours-comparable`
like `ours-coroutines`.

## Protocol revision 2026-07-28

`run.sh` measures with `alternatives/benchmark.js`, which negotiates protocol
`2024-11-05`, for the stateful and stateless server keys. For the `*-modern` keys it
measures with `alternatives/benchmark_modern.js`, which runs the same workload and
checks over protocol `2026-07-28`, where each request stands alone and no session is
created. It reads these environment variables, which `run.sh` sets for each cell:

| Variable | Default | Meaning |
|---|---|---|
| `SERVER_URL` | `http://localhost:8080/mcp` | Endpoint under test |
| `SERVER_NAME` | `unknown` | Label in the summary |
| `MCP_PROTOCOL_VERSION` | `2026-07-28` | Revision requested |
| `BENCHMARK_MODE` | `measurement` | `warmup` or `measurement` |
| `BENCHMARK_VUS` | `50` | Virtual users |
| `BENCHMARK_THINK_TIME` | `0.05` | Seconds each virtual user sleeps per iteration; a finite number of at least 0 |
| `BENCHMARK_RAMP_DURATION` | `15s` | Warmup ramp |
| `BENCHMARK_WARMUP_DURATION` | `60s` | Warmup load |
| `BENCHMARK_MEASURE_DURATION` | `5m` | Measurement load |
| `OUTPUT_PATH` | `<SERVER_NAME>_<mode>_summary.json` | Summary file |
| `EXPECTED_PROTOCOL_VERSION` | unset | Revision the run expects the server to negotiate, recorded in the summary |
| `BENCHMARK_CONTRACT` | `upstream-v2-strict-mcp-v1` | Eligibility contract recorded in the summary; any other value is refused |

To measure one cell of it, name its key:

```bash
cd benchmark
./run.sh ours-coroutines-modern
```

`baselines/rust-server` is the Rust server of the pinned upstream benchmark
ported to `rmcp` 3.8.0, a release that serves `2026-07-28`. Its dependency
set (`Cargo.lock`), its compiler and runtime images, and `rmcp` itself are
pinned. The workload is the upstream one, except that `checkout` returns the
result of the `INCR` command as `rate_limit_count`, as the C++ servers do. It
listens on port 8095 inside its container, so publish it with `-p 8089:8095`:

```bash
docker build -t rmcp-3.8 benchmark/baselines/rust-server
docker run -d --name modern-server --network benchmark_mcp-network -p 8089:8095 \
  -e REDIS_URL=redis://redis:6379 -e API_SERVICE_URL=http://api-service:8100 rmcp-3.8
```

On older protocol revisions the server serves no sessions unless `MCP_SESSION_MODE=stateful` is set;
`2026-07-28` requests never have one.

Compare servers at the same `BENCHMARK_THINK_TIME`. The API service is shared by every server and
saturates before the servers do when `BENCHMARK_THINK_TIME=0`.

## Concurrency and resource controls

Each comparable server container is limited to 2 CPUs and 2 GiB of memory.
Top-level blocking request/handler capacity is normalized to 50, matching the
production profile's 50 VUs. This prevents an HTTP implementation whose workers
own persistent keep-alive connections from being limited to fewer active
clients than the load profile. It is an admission-capacity control, not a claim
that every process has the same number of OS threads or 50 CPUs.

All five adapters call the same application workload, whose internal pool has
64 threads for the Redis and HTTP work. Its Redis connections are pooled across
threads, so an SDK that runs each request on a new thread reuses them instead
of opening one per call. This SDK retains two asynchronous I/O
threads. hkr04's separate two-thread async pool is not used by its synchronous
Streamable HTTP path. SDK/runtime-owned I/O, session, timer, logging, and other
auxiliary threads otherwise remain native to each implementation and can
differ. Those differences are not hidden; they are part of the process measured
by Docker CPU, memory, and network sampling. The harness records the effective
container limits and image identity for every measured run.

Redis is limited to 0.5 CPU and 512 MiB, the API service to 2 CPUs and 2 GiB,
and k6 to 4 CPUs and 2 GiB.

The server under test runs on two CPUs of its own, on separate physical cores,
chosen from the host CPU-affinity set inherited by the harness by
`cpu_partition.py`: the two highest-numbered cores, one hardware thread each. The
other hardware threads of those cores are left idle, and Redis, the API service
and k6 share the remaining CPUs. With its 2-CPU limit spread over the whole host
instead, a server whose threads run at once can use up its quota early in each
scheduling period and is then stopped until the next one. `run_manifest.json`
records the sets
under `cpu_sets`, and the preflight rejects a container whose Docker or effective
cgroup CPU set differs from the one chosen for it.

These are the limits of the paced load model, `BENCHMARK_LOAD_MODEL=paced`, which
is the default. Each virtual user sleeps 50 ms per iteration of 4 operations, so
50 virtual users cannot exceed 4,000 operations per second whatever the target
can do. `BENCHMARK_LOAD_MODEL=capacity` removes that ceiling: the think time is 0,
k6 gets 8 CPUs and 4 GiB, the API service 8 CPUs, and Redis 1 CPU, while the target
keeps 2 CPUs and 2 GiB. The model is fixed per run: `BENCHMARK_THINK_TIME` and the
limits above are not read from the environment by `run.sh`. A capacity run is
labeled `capacity-full` when it selects `full` with the production round and
duration settings and `capacity-smoke` otherwise; it is never labeled `production`
or `production-full`. Beside the server's two CPUs and
their idle hardware threads, the preflight requires as many CPUs as the shared
containers' limits add up to: 7 for the paced model and 17 for the capacity
model.

A capacity run records a cell that crosses a k6 threshold (k6 exit code 99 in the
warmup or the measurement) as failed and continues; a paced run still stops at the
first failure. `run.sh` fixes this per run from the load model and records it as
`parameters.cell_failures_allowed`. The failed cell's server is stopped, its
`docker logs` are saved, and it is skipped in later rounds. Each failure is appended
to `failed_cells.json` with `server`, `round`, `stage`, `reason`, `evidence_log` and
`k6_exit`, and the manifest's `failed_cells` array carries the same entries (`[]`
when there are none). `comparison.txt` lists a failed server with `FAILED` in the
Ops/s column and `-` in the other numeric columns, followed by a "Failed cells"
section. Any other failure, including any other k6 exit code, a collector, headroom
or protocol check, startup, or capture, still stops the run.

One-second collectors cover the target, Redis, API service, k6, and host for
the measurement window. Collector audit files must show complete sampling,
zero failed attempts, sufficient duration, and bounded gaps. The target's
utilization is reported rather than rejected because target saturation is a
result; Redis, API, k6, and host p95 CPU and memory must each remain below 90%
of the recorded limit or the run is invalid.

Host network counters use the interface cohort present when measurement starts.
If Docker retires one of those interfaces during the run, its last counters are
frozen so the aggregate stays monotonic and the retirement is recorded in the
collector audit. Interfaces created after the baseline are not adopted, and a
counter reset on an interface that remains present still invalidates collection.

## Run procedure

The C++ SDK comparison follows this sequence:

1. Pin and verify every source checkout, build the selected images once, and
   capture host, toolchain, source-tree, image, and Compose provenance.
2. Start the shared Redis and API services and generate a deterministic,
   seed-recorded counterbalanced order for three rounds. Only one MCP server is
   under load at a time.
3. Before each SDK/run pair, reset and re-seed Redis and run the standalone
   protocol and workload verifier. It checks the Redis counter, history, and
   popularity deltas around checkout; C++ adapters also run supplemental exact
   adapter validation.
4. Run a separate warmup invocation: ramp from 0 to 50 VUs for 15 seconds, then
   hold 50 VUs for 60 seconds. Warmup metrics are never merged into measured
   metrics. Ramp-down and graceful-stop time are both zero.
5. Reset and re-seed Redis again so the measurement starts from the canonical
   fixture state.
6. Start per-run resource collection and run exactly five minutes at a constant
   50 VUs. There is no measured ramp-up or ramp-down phase, and graceful-stop
   time is zero, so the load generator cannot extend the measurement boundary.
7. Stop resource collection immediately after k6 exits, re-seed, and verify the
   server again. Any eligibility, required supplemental, or correctness-threshold
   failure makes that run fail.
8. After all three counterbalanced rounds, select each SDK's median run by
   measured operations per second. Copy the resource samples and container/image
   evidence from that same run; do not combine resources from another run.

The counterbalanced schedule varies server position across rounds, reducing
fixed-order thermal and cache bias. In a three-round
schedule of five servers, or of any even number from four up as in `full`, each
server runs in three different positions and every pair runs in both orders.
Its seed and exact per-round order are retained with the result bundle.

Sessions unfinished at the hard time boundary are right-censored. An operation
is counted only after its HTTP response, shape check, contract check, and metric
recording complete; a response interrupted before that point is not counted.
An unfinished session contributes neither a completion result nor full-session
latency. Check totals may exceed the conservative operation counter if k6 stops
a VU in the tiny interval after its checks but before the counter update.
Started and completed session counts are reported separately so this boundary
behavior remains visible.

## Protocol and correctness gate

The client requests MCP revision `2024-11-05` during `initialize`. Each server
may select a supported revision; that selected revision is recorded in the
preflight, postflight, k6 summary, median-run metadata, and comparison table.
It must remain stable across all rounds for that server, and every subsequent
request uses the selected value in `MCP-Protocol-Version`.

The standalone verifier and local k6 profile use the same universal eligibility
contract for every target. They check:

- the negotiated `initialize` result;
- acceptance of `notifications/initialized`;
- exactly the three expected tools from `tools/list`, each with an input-schema
  object, followed by successful canonical calls;
- the pinned workload's observable predicates: search count/list sizes, the
  requested user's nonempty cart and five history entries, and a confirmed
  two-item checkout with a positive total and numeric rate-limit field;
- direct pre/post checkout Redis evidence that the rate counter, history length,
  and product popularity score each increase by one; and
- session deletion when the server issued a session ID.

The gate also validates JSON-RPC response identity, MCP response media type and
framing, session headers, and the required empty `202` response to the
initialized notification. Post-initialization requests include
`MCP-Protocol-Version` with the selected version and `Mcp-Session-Id` when
applicable. The k6 thresholds require a 100% check pass rate, zero HTTP request
failures, and zero MCP errors. Threshold evaluation aborts a load phase as soon
as a violation is observed because that phase is already invalid; it is never
eligible for a comparison table.

`adapter-exact-v1` is separate, out-of-band validation. It checks detailed input
schemas, deterministic rows and histories, exact checkout fields, and
server-type markers. Its outcome is recorded for every target and required for
the five authored C++ adapters. It is advisory for the pinned language
baselines, so schema precision or a mislabeled response field cannot silently
change the inherited workload eligibility. Because this harness counts only
completed `tools/call` and `tools/list` operations, its operations/s values must
not be compared directly with the upstream repository's RPS metric, which also
counted initialization requests.

## Reported metrics

- Operations per second: `tools/call` plus `tools/list`, excluding lifecycle
  messages from the headline rate
- Raw HTTP requests per second, including lifecycle traffic
- Combined tool-call p50/p90/p95/p99 and per-tool latency distributions
- Session success/failure counts and strict correctness/error rates
- Per-run Docker CPU, memory, and network samples
- Three-run sample coefficient of variation and, for the default three runs, a
  95% t-interval for mean operations rate

Percentiles come directly from the selected run's raw k6 trend. Percentiles are
not averaged or reconstructed from pre-aggregated per-tool quantiles.

## Result and provenance files

Results are written under `results/<timestamp>_<profile>/`; a baseline run uses
the explicit `baseline-diagnostic` suffix. Before any checkout or image build,
the harness stages read-only copies of the resolved runtime inputs under
`harness/`: `docker-compose.yml`, `benchmark.js`, and `SHA256SUMS`. Their
in-memory expected hashes are checked before Compose and k6 operations and once
more before completion.

The root bundle also contains `source_snapshot.tar`, `environment.json`,
`run_order.json`, `compose.resolved.yml`, `compose_images.json`, `build.log`, and
`run_manifest.json`. The manifest names the universal eligibility contract and
the targets for which supplemental adapter validation is required. The
deterministic source snapshot covers the local SDK,
adapters, and harness inputs; its digest is checked after builds and again
before aggregation and completion. Environment metadata records the local
worktree state, exact alternative and upstream commits/origins, host affinity,
tool versions, and pinned k6 image identity. Each server directory retains, for
every round:

- `warmup_summary_runN.json` and `warmup_console_runN.log`;
- `k6_summary_runN.json` and `k6_console_runN.log`;
- `protocol_preflight_runN.json` and `protocol_postflight_runN.json`, with
  eligibility checks, supplemental diagnostics, Redis side-effect observations,
  and matching `.log` files that preserve verifier output even when JSON
  evidence cannot be produced;
- `stats_runN.json`, `redis_stats_runN.json`, `api_stats_runN.json`,
  `k6_stats_runN.json`, and `host_stats_runN.json`, each paired with an
  `.audit.json` collector record. Host audits identify the initial, active,
  retired, and ignored-new interface sets under the recorded
  `baseline-cohort-retire-v1` policy;
- `resource_headroom_runN.json` with the integrity and headroom verdict;
- `container_inspect_runN.json`, `image_inspect_runN.json`,
  `cgroup_runN.json`, and `server_runN.log`; and
- matching k6 container, image, and cgroup evidence under `k6/`.

After median selection, `k6_summary.json`, `stats.json`,
`container_inspect.json`, and `image_inspect.json` are copies from the same
selected run. The selected protocol, cgroup, resource-headroom, collector-audit,
and k6 provenance records are paired the same way. `resource_summary.json`
summarizes only those selected resource samples. Its host network observation
is explicitly scoped to the baseline interface cohort and labels coverage
partial when an interface retires or a new interface is ignored.
`k6_multi_run_stats.json` records the three measured rates and selection
statistics.
Failed manifests also record the failing stage, exit code, final diagnostic,
and relative evidence-log path when the verifier identified the failure.

## Manual protocol check

The benchmark requests protocol revision `2024-11-05`. An initialize request
does not need a protocol-version header:

```bash
curl -i -sS -X POST http://localhost:8089/mcp \
  -H 'Content-Type: application/json' \
  -H 'Accept: application/json, text/event-stream' \
  -d '{
    "jsonrpc":"2.0",
    "id":1,
    "method":"initialize",
    "params":{
      "protocolVersion":"2024-11-05",
      "clientInfo":{"name":"manual-check","version":"1.0"},
      "capabilities":{}
    }
  }'
```

Read the server-selected version from the initialize result. Use that value and
the returned `Mcp-Session-Id` on every later request:

```bash
curl -sS -X POST http://localhost:8089/mcp \
  -H 'Content-Type: application/json' \
  -H 'Accept: application/json, text/event-stream' \
  -H 'MCP-Protocol-Version: <server-selected-version>' \
  -H 'Mcp-Session-Id: <session-id>' \
  -d '{"jsonrpc":"2.0","method":"notifications/initialized"}'
```

## Teardown

```bash
# Stop and remove benchmark containers.
docker compose down

# Optional full cleanup, including images and volumes.
docker compose down --rmi all --volumes
```
