# Benchmark results

Two runs put the same MCP/Redis/HTTP workload on every target, on one machine:

- The **paced run** (`production-full`, 2026-12-07) gives every target the same
  offered load. Each of the 50 virtual users pauses 50 ms after every iteration
  of four operations, so the rate cannot exceed 4,000 operations per second. A
  target that keeps up shows how much latency, CPU and memory that load costs
  it.
- The **capacity run** (`capacity-full`, 2026-12-07) removes the pause. Each
  target then runs as fast as its 2-CPU limit allows, which shows its maximum
  throughput and its latency at that point.

The two runs used different load models and are never combined in one table.
They measured the same commit, targets and CPU placement (see [Run
configuration](#run-configuration)). Each section below shows the paced table
first and the capacity table second. [Audit evidence](#audit-evidence) at the
end lists what each run passed.

## Run configuration

Both runs measured the same 27 targets in three counterbalanced rounds. Each
round used 50 VUs, a separate 15-second ramp plus 60-second warmup, and a
five-minute constant-load measurement for every target. Every target container
had the same 2-CPU and 2-GiB limits and ran on two CPUs of its own, on separate
physical cores, with the other hardware threads of those cores left idle (see
[Concurrency and resource
controls](README.md#concurrency-and-resource-controls)). Every row used the
shared `upstream-v2-strict-mcp-v1` measured contract, and every C++ target also
had to pass the `adapter-exact-v1` adapter checks in preflight and postflight.
Both runs built the C++ targets on Ubuntu 26.04 (see [Comparable C++
scope](README.md#comparable-c-scope)).

| | Paced run | Capacity run |
|---|---|---|
| Profile | `production-full` | `capacity-full` |
| Targets | 27 | 27 |
| Target CPUs | CPUs 10 and 11; 22 and 23 idle | CPUs 10 and 11; 22 and 23 idle |
| Pause per iteration | 50 ms | none |
| k6 limits | 4 CPUs, 2 GiB | 8 CPUs, 4 GiB |
| API service CPU limit | 2 CPUs | 8 CPUs |
| Redis CPU limit | 0.5 CPU | 1 CPU |
| Order seed | 1796612357 | 1796580312 |
| C++ target image base | Ubuntu 26.04 | Ubuntu 26.04 |
| Commit | `2c89fdd4f56156334f93ab302c12d91e749dde1b` | `2c89fdd4f56156334f93ab302c12d91e749dde1b` |

Every target, k6, Redis, and the API service ran on one machine: an AMD Ryzen 9
9900X (12 cores, 24 threads) with 30.4 GiB of memory, on Ubuntu 24.04 with Linux
7.0.0 and Docker 29.9.2, using the `powersave` CPU governor. Absolute numbers
will differ on other hardware and between runs. Sample CV shows how much the
three rounds of a run varied.

Operations are `tools/call` and `tools/list` requests; lifecycle messages are
not counted. Latency is the combined tool-call latency of the selected round.
CPU follows Docker's convention: 100% is one fully used core. Resource values
are from the round selected for that target's median throughput. CPU ms/op is
the target's mean CPU in that round divided by its operation rate. Target
saturation is reported but not gated. Headroom gates apply to Redis, the API
service, k6, and the host, and every one of them passed in every completed
round.

These numbers describe this pinned MCP/Redis/HTTP workload and environment; they
are not a general-purpose application-performance claim.

## This SDK and the official Rust, Go and Python SDKs

The Rust, Go and Python targets are the pinned upstream benchmark's server
applications, ported to the official SDKs: Rust SDK (`rmcp` 3.8.0), Go
SDK (`go-sdk` v1.8.0) and Python SDK (`mcp` 2.3.0). See [Language
baselines](README.md#language-baselines). Each is its own application with its
own Redis and HTTP clients, so a difference between rows includes the
application code as well as the SDK.

This SDK appears in three builds. The coroutines build runs its tool handlers
as C++20 coroutines over asynchronous Redis and HTTP clients, without a handler
thread pool. The threads build runs the shared, synchronous C++ workload that
the [C++ SDKs](#c-sdks) section uses. See [Coroutine
workload](README.md#coroutine-workload). The sync-mode build runs the same
shared workload as a sync mode program. See [Sync mode
workload](README.md#sync-mode-workload).

Stateless and stateful rows use protocol `2024-11-05`. Sessionless rows use
`2026-07-28`, which has no sessions. Python has no stateful row (see [Session
modes](README.md#session-modes)).

### Paced run

| SDK | Mode | Protocol | Median ops/s | Sample CV | p50 ms | p95 ms | p99 ms | CPU ms/op | Target p95 CPU | Target p95 memory | Errors |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| This SDK, coroutines | stateless | 2024-11-05 | 3,724.83 | 0.08% | 0.26 | 1.49 | 2.29 | 0.095 | 36.90% | 8.70 MiB | 0 |
| This SDK, threads | stateless | 2024-11-05 | 3,697.69 | 0.09% | 0.35 | 1.66 | 2.56 | 0.113 | 43.59% | 29.22 MiB | 0 |
| This SDK, sync mode | stateless | 2024-11-05 | 3,686.99 | 0.13% | 0.35 | 1.76 | 2.72 | 0.098 | 37.61% | 27.89 MiB | 0 |
| Rust SDK | stateless | 2024-11-05 | 3,705.94 | 0.05% | 0.32 | 1.58 | 2.41 | 0.114 | 44.20% | 12.71 MiB | 0 |
| Go SDK | stateless | 2024-11-05 | 3,177.87 | 0.36% | 1.29 | 4.83 | 7.55 | 0.509 | 170.15% | 13.95 MiB | 0 |
| Python SDK | stateless | 2024-11-05 | 1,111.42 | 0.30% | 19.80 | 50.69 | 76.35 | 1.797 | 202.28% | 269.70 MiB | 0 |
| This SDK, coroutines | stateful | 2024-11-05 | 3,664.95 | 0.03% | 0.29 | 1.43 | 2.25 | 0.137 | 52.47% | 8.94 MiB | 0 |
| This SDK, threads | stateful | 2024-11-05 | 3,623.48 | 0.08% | 0.39 | 1.64 | 2.57 | 0.159 | 60.84% | 29.95 MiB | 0 |
| This SDK, sync mode | stateful | 2024-11-05 | 3,628.42 | 0.07% | 0.37 | 1.62 | 2.56 | 0.126 | 47.98% | 26.94 MiB | 0 |
| Rust SDK | stateful | 2024-11-05 | 3,655.15 | 0.11% | 0.34 | 1.38 | 2.15 | 0.150 | 57.25% | 18.05 MiB | 0 |
| Go SDK | stateful | 2024-11-05 | 3,339.39 | 0.44% | 0.88 | 2.89 | 4.52 | 0.443 | 154.37% | 13.76 MiB | 0 |
| This SDK, coroutines | sessionless | 2026-07-28 | 3,765.05 | 0.14% | 0.43 | 2.16 | 3.30 | 0.091 | 36.11% | 8.85 MiB | 0 |
| This SDK, threads | sessionless | 2026-07-28 | 3,741.94 | 0.02% | 0.53 | 2.36 | 3.64 | 0.105 | 41.80% | 30.76 MiB | 0 |
| This SDK, sync mode | sessionless | 2026-07-28 | 3,740.04 | 0.03% | 0.53 | 2.43 | 3.74 | 0.094 | 36.93% | 29.17 MiB | 0 |
| Rust SDK | sessionless | 2026-07-28 | 3,755.30 | 0.05% | 0.51 | 2.11 | 3.16 | 0.104 | 41.55% | 15.96 MiB | 0 |
| Go SDK | sessionless | 2026-07-28 | 3,569.41 | 0.25% | 1.10 | 4.00 | 6.67 | 0.376 | 137.98% | 13.71 MiB | 0 |
| Python SDK | sessionless | 2026-07-28 | 2,128.20 | 2.37% | 10.86 | 36.79 | 61.18 | 0.936 | 201.88% | 268.90 MiB | 0 |

In every mode, the three builds of this SDK and Rust reached rates within 1.2%
of each other without reaching their CPU limit. The coroutines build used
0.095 ms of CPU per operation stateless (Rust: 0.114), 0.091 ms sessionless
(Rust: 0.104) and 0.137 ms stateful (Rust: 0.150). Its target p95 memory was
8.70 to 8.94 MiB, against 12.71 to 18.05 MiB for Rust. The sync-mode build used
0.094 to 0.126 ms per operation, and the threads build 0.105 to 0.159 ms.

The measured operation rates for all rounds were:

| SDK | Mode | Round 1 | Round 2 | Round 3 | Selected round |
|---|---|---:|---:|---:|---:|
| This SDK, coroutines | stateless | 3,719.90 | 3,724.93 | 3,724.83 | 3 |
| This SDK, threads | stateless | 3,693.18 | 3,699.36 | 3,697.69 | 3 |
| This SDK, sync mode | stateless | 3,694.60 | 3,685.58 | 3,686.99 | 3 |
| Rust SDK | stateless | 3,707.02 | 3,703.30 | 3,705.94 | 3 |
| Go SDK | stateless | 3,180.78 | 3,159.44 | 3,177.87 | 3 |
| Python SDK | stateless | 1,107.31 | 1,113.96 | 1,111.42 | 3 |
| This SDK, coroutines | stateful | 3,666.66 | 3,664.95 | 3,664.46 | 2 |
| This SDK, threads | stateful | 3,619.23 | 3,623.48 | 3,624.30 | 2 |
| This SDK, sync mode | stateful | 3,630.42 | 3,628.42 | 3,625.62 | 2 |
| Rust SDK | stateful | 3,655.15 | 3,652.54 | 3,660.18 | 1 |
| Go SDK | stateful | 3,359.64 | 3,339.39 | 3,331.07 | 2 |
| This SDK, coroutines | sessionless | 3,765.05 | 3,772.02 | 3,761.82 | 1 |
| This SDK, threads | sessionless | 3,741.91 | 3,743.21 | 3,741.94 | 3 |
| This SDK, sync mode | sessionless | 3,740.04 | 3,739.54 | 3,741.84 | 1 |
| Rust SDK | sessionless | 3,758.15 | 3,754.71 | 3,755.30 | 3 |
| Go SDK | sessionless | 3,583.48 | 3,569.41 | 3,566.45 | 2 |
| Python SDK | sessionless | 2,163.07 | 2,064.27 | 2,128.20 | 3 |

### Capacity run

| SDK | Mode | Protocol | Median ops/s | Sample CV | p50 ms | p95 ms | p99 ms | CPU ms/op | Target p95 CPU | Target p95 memory | Errors |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| This SDK, coroutines | stateless | 2024-11-05 | 20,114.58 | 0.39% | 1.33 | 2.98 | 3.78 | 0.087 | 183.85% | 10.12 MiB | 0 |
| This SDK, threads | stateless | 2024-11-05 | 18,398.88 | 1.05% | 1.11 | 3.18 | 4.41 | 0.101 | 193.02% | 31.86 MiB | 0 |
| This SDK, sync mode | stateless | 2024-11-05 | 17,854.11 | 3.10% | 1.13 | 3.28 | 4.54 | 0.092 | 170.17% | 29.82 MiB | 0 |
| Rust SDK | stateless | 2024-11-05 | 17,087.47 | 0.63% | 1.77 | 3.38 | 5.09 | 0.106 | 192.09% | 14.86 MiB | 0 |
| Go SDK | stateless | 2024-11-05 | 3,690.44 | 0.12% | 7.14 | 17.25 | 22.92 | 0.510 | 191.46% | 16.78 MiB | 0 |
| Python SDK | stateless | 2024-11-05 | 1,098.39 | 0.18% | 29.44 | 42.10 | 79.48 | 1.822 | 202.36% | 273.10 MiB | 0 |
| This SDK, coroutines | stateful | 2024-11-05 | 14,965.64 | 0.58% | 1.93 | 3.26 | 4.32 | 0.126 | 199.34% | 13.64 MiB | 0 |
| This SDK, threads | stateful | 2024-11-05 | 13,550.96 | 1.94% | 1.46 | 3.11 | 4.40 | 0.142 | 200.05% | 33.41 MiB | 0 |
| This SDK, sync mode | stateful | 2024-11-05 | 13,655.73 | 1.57% | 1.45 | 3.25 | 4.60 | 0.115 | 163.41% | 29.83 MiB | 0 |
| Rust SDK | stateful | 2024-11-05 | 12,854.34 | 1.09% | 1.91 | 3.50 | 5.15 | 0.146 | 197.37% | 21.76 MiB | 0 |
| Go SDK | stateful | 2024-11-05 | 4,282.24 | 0.58% | 4.98 | 11.30 | 15.04 | 0.442 | 192.99% | 16.83 MiB | 0 |
| This SDK, coroutines | sessionless | 2026-07-28 | 26,454.20 | 0.52% | 1.95 | 3.62 | 4.57 | 0.069 | 192.55% | 9.35 MiB | 0 |
| This SDK, threads | sessionless | 2026-07-28 | 23,248.27 | 0.82% | 2.04 | 4.25 | 5.51 | 0.080 | 190.77% | 32.25 MiB | 0 |
| This SDK, sync mode | sessionless | 2026-07-28 | 23,013.09 | 0.11% | 2.01 | 4.29 | 5.55 | 0.074 | 174.04% | 30.27 MiB | 0 |
| Rust SDK | sessionless | 2026-07-28 | 22,470.09 | 0.04% | 2.33 | 4.06 | 5.86 | 0.083 | 196.51% | 15.31 MiB | 0 |
| Go SDK | sessionless | 2026-07-28 | 5,077.53 | 0.17% | 10.62 | 21.71 | 28.08 | 0.372 | 192.72% | 17.96 MiB | 0 |
| Python SDK | sessionless | 2026-07-28 | 1,969.73 | 0.90% | 24.34 | 82.50 | 132.42 | 1.017 | 202.00% | 270.90 MiB | 0 |

The coroutines build reached 20,114.58 operations per second stateless (Rust:
17,087.47), 26,454.20 sessionless (Rust: 22,470.09) and 14,965.64 stateful
(Rust: 12,854.34). Its p99 stayed between 3.78 and 4.57 ms (Rust: 5.09 to
5.86 ms), and its target p95 memory between 9.35 and 13.64 MiB (Rust: 14.86 to
21.76 MiB). The threads build reached 103.5% to 107.7% of Rust's rate in each
mode, and the sync-mode build 102.4% to 106.2%. The sync-mode build's target
p95 CPU was 163.41% to 174.04%; every other target in this group reached
183.85% or more.

The measured operation rates for all rounds were:

| SDK | Mode | Round 1 | Round 2 | Round 3 | Selected round |
|---|---|---:|---:|---:|---:|
| This SDK, coroutines | stateless | 20,051.68 | 20,114.58 | 20,206.76 | 2 |
| This SDK, threads | stateless | 18,574.79 | 18,188.74 | 18,398.88 | 3 |
| This SDK, sync mode | stateless | 17,854.11 | 16,918.24 | 17,869.27 | 1 |
| Rust SDK | stateless | 17,087.47 | 16,918.78 | 17,117.90 | 1 |
| Go SDK | stateless | 3,694.80 | 3,690.44 | 3,686.03 | 2 |
| Python SDK | stateless | 1,096.84 | 1,100.82 | 1,098.39 | 3 |
| This SDK, coroutines | stateful | 14,965.64 | 14,837.19 | 15,001.30 | 1 |
| This SDK, threads | stateful | 13,115.97 | 13,550.96 | 13,582.81 | 2 |
| This SDK, sync mode | stateful | 13,655.73 | 13,355.45 | 13,768.20 | 1 |
| Rust SDK | stateful | 12,716.23 | 12,854.34 | 12,997.58 | 2 |
| Go SDK | stateful | 4,242.23 | 4,287.60 | 4,282.24 | 3 |
| This SDK, coroutines | sessionless | 26,270.20 | 26,540.29 | 26,454.20 | 3 |
| This SDK, threads | sessionless | 23,248.27 | 23,120.36 | 23,496.01 | 1 |
| This SDK, sync mode | sessionless | 22,972.14 | 23,019.09 | 23,013.09 | 3 |
| Rust SDK | sessionless | 22,470.09 | 22,470.50 | 22,455.32 | 1 |
| Go SDK | sessionless | 5,067.55 | 5,077.53 | 5,085.04 | 2 |
| Python SDK | sessionless | 1,969.73 | 1,995.34 | 1,961.16 | 1 |


### Supplemental checks

All three language SDKs passed every eligibility gate in both runs, including
the direct Redis side-effect checks. The `adapter-exact-v1` checks are advisory
for them. Rust passed them. Go and Python failed one check in every gate of both
runs: the input schema each advertises for the `checkout` tool differs from the
exact schema the C++ adapters advertise. Their search, cart and checkout results
matched the exact fixtures.

## C++ SDKs

These targets are adapters that call one shared, synchronous application
workload through each SDK's public API (see [Comparable C++
scope](README.md#comparable-c-scope)). This SDK runs it in its threads and
sync-mode builds. The tables also list this SDK's coroutines build, whose
handlers suspend while they wait for Redis and the API service instead of
holding a thread (see [Coroutine workload](README.md#coroutine-workload)). The
other four SDKs take a tool handler as a function that returns its result, so
each of their handlers holds a thread until the result is ready. The
coroutines build reaches the services through its own asio clients rather
than libcurl and hiredis, so a difference between its rows and another SDK's
includes those clients as well as the SDK.
hkr04/cpp-mcp, FastMCPP and Neumann-Labs/mcp-cpp only serve sessions and answer
`initialize` with the revision they choose, so the stateful rows do not share
one revision. cxxmcp is the only other SDK here that serves `2026-07-28`.

hkr04/cpp-mcp, FastMCPP, cxxmcp, and Neumann-Labs/mcp-cpp leave `TCP_NODELAY`
off. The same adapters built with it on are in [TCP_NODELAY
builds](#tcp_nodelay-builds).

### Paced run

| SDK | Mode | Protocol | Median ops/s | Sample CV | p50 ms | p95 ms | p99 ms | CPU ms/op | Target p95 CPU | Target p95 memory | Errors |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| This SDK, threads | stateful | 2024-11-05 | 3,623.48 | 0.08% | 0.39 | 1.64 | 2.57 | 0.159 | 60.84% | 29.95 MiB | 0 |
| This SDK, coroutines (async workload) | stateful | 2024-11-05 | 3,664.95 | 0.03% | 0.29 | 1.43 | 2.25 | 0.137 | 52.47% | 8.94 MiB | 0 |
| This SDK, sync mode | stateful | 2024-11-05 | 3,628.42 | 0.07% | 0.37 | 1.62 | 2.56 | 0.126 | 47.98% | 26.94 MiB | 0 |
| hkr04/cpp-mcp | stateful | 2025-03-26 | 680.17 | 0.02% | 40.78 | 41.84 | 41.91 | 0.164 | 12.02% | 22.62 MiB | 0 |
| FastMCPP | stateful | 2024-11-05 | 1,130.63 | 0.11% | 0.32 | 41.22 | 42.00 | 0.207 | 25.04% | 31.74 MiB | 0 |
| cxxmcp | stateful | 2024-11-05 | 3,668.44 | 0.08% | 0.41 | 1.41 | 2.21 | 0.169 | 64.17% | 40.37 MiB | 0 |
| Neumann-Labs/mcp-cpp | stateful | 2025-11-25 | 679.90 | 0.04% | 40.81 | 41.85 | 41.92 | 0.313 | 22.54% | 42.90 MiB | 0 |
| This SDK, threads | sessionless | 2026-07-28 | 3,741.94 | 0.02% | 0.53 | 2.36 | 3.64 | 0.105 | 41.80% | 30.76 MiB | 0 |
| This SDK, coroutines (async workload) | sessionless | 2026-07-28 | 3,765.05 | 0.14% | 0.43 | 2.16 | 3.30 | 0.091 | 36.11% | 8.85 MiB | 0 |
| This SDK, sync mode | sessionless | 2026-07-28 | 3,740.04 | 0.03% | 0.53 | 2.43 | 3.74 | 0.094 | 36.93% | 29.17 MiB | 0 |
| cxxmcp | sessionless | 2026-07-28 | 3,758.72 | 0.10% | 0.54 | 1.86 | 2.79 | 0.131 | 53.43% | 32.30 MiB | 0 |

The measured operation rates for all rounds were:

| SDK | Mode | Round 1 | Round 2 | Round 3 | Selected round |
|---|---|---:|---:|---:|---:|
| This SDK, threads | stateful | 3,619.23 | 3,623.48 | 3,624.30 | 2 |
| This SDK, coroutines (async workload) | stateful | 3,666.66 | 3,664.95 | 3,664.46 | 2 |
| This SDK, sync mode | stateful | 3,630.42 | 3,628.42 | 3,625.62 | 2 |
| hkr04/cpp-mcp | stateful | 679.99 | 680.17 | 680.30 | 2 |
| FastMCPP | stateful | 1,130.63 | 1,128.46 | 1,130.64 | 1 |
| cxxmcp | stateful | 3,668.44 | 3,663.59 | 3,668.79 | 1 |
| Neumann-Labs/mcp-cpp | stateful | 680.25 | 679.78 | 679.90 | 3 |
| This SDK, threads | sessionless | 3,741.91 | 3,743.21 | 3,741.94 | 3 |
| This SDK, coroutines (async workload) | sessionless | 3,765.05 | 3,772.02 | 3,761.82 | 1 |
| This SDK, sync mode | sessionless | 3,740.04 | 3,739.54 | 3,741.84 | 1 |
| cxxmcp | sessionless | 3,758.72 | 3,757.12 | 3,764.57 | 1 |

### Capacity run

| SDK | Mode | Protocol | Median ops/s | Sample CV | p50 ms | p95 ms | p99 ms | CPU ms/op | Target p95 CPU | Target p95 memory | Errors |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| This SDK, threads | stateful | 2024-11-05 | 13,550.96 | 1.94% | 1.46 | 3.11 | 4.40 | 0.142 | 200.05% | 33.41 MiB | 0 |
| This SDK, coroutines (async workload) | stateful | 2024-11-05 | 14,965.64 | 0.58% | 1.93 | 3.26 | 4.32 | 0.126 | 199.34% | 13.64 MiB | 0 |
| This SDK, sync mode | stateful | 2024-11-05 | 13,655.73 | 1.57% | 1.45 | 3.25 | 4.60 | 0.115 | 163.41% | 29.83 MiB | 0 |
| hkr04/cpp-mcp | stateful | 2025-03-26 | 706.56 | 0.04% | 40.78 | 41.84 | 41.89 | 0.169 | 12.44% | 34.42 MiB | 0 |
| FastMCPP | stateful | 2024-11-05 | 1,323.70 | 0.10% | 0.29 | 41.18 | 42.02 | 0.204 | 28.73% | 23.15 MiB | 0 |
| cxxmcp | stateful | 2024-11-05 | 11,330.89 | 1.77% | 2.30 | 3.83 | 4.86 | 0.169 | 196.99% | 49.00 MiB | 0 |
| Neumann-Labs/mcp-cpp | stateful | 2025-11-25 | 706.54 | 0.05% | 40.81 | 41.85 | 41.90 | 0.312 | 23.12% | 52.07 MiB | 0 |
| This SDK, threads | sessionless | 2026-07-28 | 23,248.27 | 0.82% | 2.04 | 4.25 | 5.51 | 0.080 | 190.77% | 32.25 MiB | 0 |
| This SDK, coroutines (async workload) | sessionless | 2026-07-28 | 26,454.20 | 0.52% | 1.95 | 3.62 | 4.57 | 0.069 | 192.55% | 9.35 MiB | 0 |
| This SDK, sync mode | sessionless | 2026-07-28 | 23,013.09 | 0.11% | 2.01 | 4.29 | 5.55 | 0.074 | 174.04% | 30.27 MiB | 0 |
| cxxmcp | sessionless | 2026-07-28 | 16,001.05 | 0.68% | 2.99 | 5.66 | 7.46 | 0.121 | 196.43% | 42.75 MiB | 0 |

This SDK's threads build reached 13,550.96 operations per second stateful and
23,248.27 sessionless, its coroutines build 14,965.64 and 26,454.20, and its
sync-mode build 13,655.73 and 23,013.09. cxxmcp, the fastest of the other SDKs
in their default builds, reached 11,330.89 and 16,001.05. The default builds
of hkr04/cpp-mcp, FastMCPP and Neumann-Labs/mcp-cpp reached 706.54 to
1,323.70; [TCP_NODELAY builds](#tcp_nodelay-builds) has their builds with
`TCP_NODELAY` on.

The measured operation rates for all rounds were:

| SDK | Mode | Round 1 | Round 2 | Round 3 | Selected round |
|---|---|---:|---:|---:|---:|
| This SDK, threads | stateful | 13,115.97 | 13,550.96 | 13,582.81 | 2 |
| This SDK, coroutines (async workload) | stateful | 14,965.64 | 14,837.19 | 15,001.30 | 1 |
| This SDK, sync mode | stateful | 13,655.73 | 13,355.45 | 13,768.20 | 1 |
| hkr04/cpp-mcp | stateful | 706.31 | 706.56 | 706.85 | 2 |
| FastMCPP | stateful | 1,324.81 | 1,323.70 | 1,322.21 | 2 |
| cxxmcp | stateful | 11,330.89 | 11,430.10 | 11,046.46 | 1 |
| Neumann-Labs/mcp-cpp | stateful | 706.54 | 706.96 | 706.29 | 1 |
| This SDK, threads | sessionless | 23,248.27 | 23,120.36 | 23,496.01 | 1 |
| This SDK, coroutines (async workload) | sessionless | 26,270.20 | 26,540.29 | 26,454.20 | 3 |
| This SDK, sync mode | sessionless | 22,972.14 | 23,019.09 | 23,013.09 | 3 |
| cxxmcp | sessionless | 16,022.61 | 16,001.05 | 15,826.08 | 2 |


## TCP_NODELAY builds

Each `-nodelay` target is the same adapter as the default build, compiled with
`CPPHTTPLIB_TCP_NODELAY=true` (see the [README](README.md#tcp_nodelay-builds)).
Each pair below comes from the same run. Each table starts with this SDK's
threads build from that run, over the same shared workload; it has no separate
TCP_NODELAY build.

### Paced run

| SDK | Mode | Build | Protocol | Median ops/s | Sample CV | p50 ms | p95 ms | p99 ms | CPU ms/op | Target p95 CPU | Target p95 memory | Errors |
|---|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| This SDK, threads | stateful | default | 2024-11-05 | 3,623.48 | 0.08% | 0.39 | 1.64 | 2.57 | 0.159 | 60.84% | 29.95 MiB | 0 |
| This SDK, threads | sessionless | default | 2026-07-28 | 3,741.94 | 0.02% | 0.53 | 2.36 | 3.64 | 0.105 | 41.80% | 30.76 MiB | 0 |
| hkr04/cpp-mcp | stateful | default | 2025-03-26 | 680.17 | 0.02% | 40.78 | 41.84 | 41.91 | 0.164 | 12.02% | 22.62 MiB | 0 |
| hkr04/cpp-mcp | stateful | TCP_NODELAY | 2025-03-26 | 3,671.15 | 0.09% | 0.29 | 1.33 | 2.14 | 0.132 | 50.21% | 36.16 MiB | 0 |
| FastMCPP | stateful | default | 2024-11-05 | 1,130.63 | 0.11% | 0.32 | 41.22 | 42.00 | 0.207 | 25.04% | 31.74 MiB | 0 |
| FastMCPP | stateful | TCP_NODELAY | 2024-11-05 | 3,619.13 | 0.06% | 0.33 | 1.22 | 1.96 | 0.170 | 63.87% | 24.72 MiB | 0 |
| cxxmcp | stateful | default | 2024-11-05 | 3,668.44 | 0.08% | 0.41 | 1.41 | 2.21 | 0.169 | 64.17% | 40.37 MiB | 0 |
| cxxmcp | stateful | TCP_NODELAY | 2024-11-05 | 3,665.61 | 0.04% | 0.41 | 1.44 | 2.24 | 0.169 | 63.82% | 31.78 MiB | 0 |
| Neumann-Labs/mcp-cpp | stateful | default | 2025-11-25 | 679.90 | 0.04% | 40.81 | 41.85 | 41.92 | 0.313 | 22.54% | 42.90 MiB | 0 |
| Neumann-Labs/mcp-cpp | stateful | TCP_NODELAY | 2025-11-25 | 3,595.87 | 0.14% | 0.42 | 1.39 | 2.06 | 0.249 | 91.78% | 47.69 MiB | 0 |
| cxxmcp | sessionless | default | 2026-07-28 | 3,758.72 | 0.10% | 0.54 | 1.86 | 2.79 | 0.131 | 53.43% | 32.30 MiB | 0 |
| cxxmcp | sessionless | TCP_NODELAY | 2026-07-28 | 3,762.06 | 0.01% | 0.53 | 1.85 | 2.76 | 0.130 | 53.60% | 32.80 MiB | 0 |

With `TCP_NODELAY` on, the p50 of hkr04/cpp-mcp fell from 40.78 ms to 0.29 ms,
and that of Neumann-Labs/mcp-cpp from 40.81 ms to 0.42 ms. FastMCPP's p95 fell
from 41.22 ms to 1.22 ms. cxxmcp's median throughput changed by less than 0.1%.

The measured operation rates for all rounds were:

| SDK | Mode | Build | Round 1 | Round 2 | Round 3 | Selected round |
|---|---|---|---:|---:|---:|---:|
| This SDK, threads | stateful | default | 3,619.23 | 3,623.48 | 3,624.30 | 2 |
| This SDK, threads | sessionless | default | 3,741.91 | 3,743.21 | 3,741.94 | 3 |
| hkr04/cpp-mcp | stateful | TCP_NODELAY | 3,671.15 | 3,667.17 | 3,673.61 | 1 |
| FastMCPP | stateful | TCP_NODELAY | 3,615.23 | 3,619.13 | 3,619.13 | 2 |
| cxxmcp | stateful | TCP_NODELAY | 3,665.01 | 3,667.87 | 3,665.61 | 3 |
| Neumann-Labs/mcp-cpp | stateful | TCP_NODELAY | 3,595.87 | 3,588.68 | 3,598.43 | 1 |
| cxxmcp | sessionless | TCP_NODELAY | 3,761.88 | 3,762.33 | 3,762.06 | 3 |

### Capacity run

| SDK | Mode | Build | Protocol | Median ops/s | Sample CV | p50 ms | p95 ms | p99 ms | CPU ms/op | Target p95 CPU | Target p95 memory | Errors |
|---|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| This SDK, threads | stateful | default | 2024-11-05 | 13,550.96 | 1.94% | 1.46 | 3.11 | 4.40 | 0.142 | 200.05% | 33.41 MiB | 0 |
| This SDK, threads | sessionless | default | 2026-07-28 | 23,248.27 | 0.82% | 2.04 | 4.25 | 5.51 | 0.080 | 190.77% | 32.25 MiB | 0 |
| hkr04/cpp-mcp | stateful | default | 2025-03-26 | 706.56 | 0.04% | 40.78 | 41.84 | 41.89 | 0.169 | 12.44% | 34.42 MiB | 0 |
| hkr04/cpp-mcp | stateful | TCP_NODELAY | 2025-03-26 | 14,257.74 | 0.47% | 1.33 | 2.61 | 3.40 | 0.138 | 204.07% | 39.01 MiB | 0 |
| FastMCPP | stateful | default | 2024-11-05 | 1,323.70 | 0.10% | 0.29 | 41.18 | 42.02 | 0.204 | 28.73% | 23.15 MiB | 0 |
| FastMCPP | stateful | TCP_NODELAY | 2024-11-05 | 11,304.32 | 0.42% | 0.71 | 1.52 | 2.09 | 0.170 | 199.82% | 25.24 MiB | 0 |
| cxxmcp | stateful | default | 2024-11-05 | 11,330.89 | 1.77% | 2.30 | 3.83 | 4.86 | 0.169 | 196.99% | 49.00 MiB | 0 |
| cxxmcp | stateful | TCP_NODELAY | 2024-11-05 | 11,369.74 | 0.32% | 2.30 | 3.83 | 4.85 | 0.169 | 197.10% | 37.20 MiB | 0 |
| Neumann-Labs/mcp-cpp | stateful | default | 2025-11-25 | 706.54 | 0.05% | 40.81 | 41.85 | 41.90 | 0.312 | 23.12% | 52.07 MiB | 0 |
| Neumann-Labs/mcp-cpp | stateful | TCP_NODELAY | 2025-11-25 | 7,155.94 | 0.36% | 1.40 | 5.14 | 7.39 | 0.270 | 196.37% | 65.05 MiB | 0 |
| cxxmcp | sessionless | default | 2026-07-28 | 16,001.05 | 0.68% | 2.99 | 5.66 | 7.46 | 0.121 | 196.43% | 42.75 MiB | 0 |
| cxxmcp | sessionless | TCP_NODELAY | 2026-07-28 | 15,805.08 | 0.27% | 3.03 | 5.74 | 7.58 | 0.122 | 196.39% | 52.54 MiB | 0 |

With `TCP_NODELAY` on, hkr04/cpp-mcp reached 14,257.74 operations per second,
FastMCPP 11,304.32 and Neumann-Labs/mcp-cpp 7,155.94, against 706.54 to
1,323.70 for their default builds. cxxmcp's median throughput changed by less
than 1.3%.

The measured operation rates for all rounds were:

| SDK | Mode | Build | Round 1 | Round 2 | Round 3 | Selected round |
|---|---|---|---:|---:|---:|---:|
| This SDK, threads | stateful | default | 13,115.97 | 13,550.96 | 13,582.81 | 2 |
| This SDK, threads | sessionless | default | 23,248.27 | 23,120.36 | 23,496.01 | 1 |
| hkr04/cpp-mcp | stateful | TCP_NODELAY | 14,257.74 | 14,324.69 | 14,190.84 | 1 |
| FastMCPP | stateful | TCP_NODELAY | 11,336.83 | 11,243.24 | 11,304.32 | 3 |
| cxxmcp | stateful | TCP_NODELAY | 11,369.74 | 11,316.78 | 11,385.04 | 1 |
| Neumann-Labs/mcp-cpp | stateful | TCP_NODELAY | 7,155.94 | 7,133.55 | 7,185.16 | 1 |
| cxxmcp | sessionless | TCP_NODELAY | 15,733.08 | 15,806.86 | 15,805.08 | 3 |


## Audit evidence

Both runs completed with `publishable_candidate` set and no failed cells. Each
passed:

- 162/162 protocol gates (preflight and postflight for 81 measured rounds)
  under the universal contract, with the required `adapter-exact-v1` checks
  passing in all 114 gates of the 19 C++ targets;
- 81/81 warmups and 81/81 measurements with zero MCP, HTTP, or check failures;
- 405/405 collector audits and 81/81 per-round resource/headroom reports.

Both runs used the `baseline-cohort-retire-v1` host network policy and measured
a clean working tree.
