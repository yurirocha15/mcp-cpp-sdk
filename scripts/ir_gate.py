#!/usr/bin/env python3
"""Compare the instructions a workload takes in two builds of the SDK.

Runs the workload executable of each build under Callgrind with two iteration counts. The
difference, divided by the difference in iterations, is the instruction count of one iteration
without the start-up, and does not depend on the host's load. The base build is measured twice;
when the two measurements disagree by more than 0.5% the run is invalid. Then each group's
head/base ratio is held to its limit in LIMITS, which also says why the limits differ.

The workloads and their groups:

  schema    mcp-schema-workload (test/perf/schema_workload.cpp)
            tools        tool schemas
            native       schemas of single keywords
            applicators  schemas built on applicators and references
            stops        validations the work budget stops
            compile      compiling the schemas of the other groups
  requests  mcp-request-workload (test/perf/request_workload.cpp)
            memory, memory_legacy, http, http_legacy
                         one tools/call per iteration over the memory transport or
                         Streamable HTTP, with the protocol the client picks or 2025-11-25

A group is compared only when both builds print the same fingerprint for it, so that only the same
workload is compared, and only when the base build knows the group (its workload exits with 2 for
one it does not). A group that is not compared is reported and does not fail the gate, so a change
can change the workload.

With --wall-rounds, the workloads also run without Callgrind, head and base in turn, and the
ratio of their median times is reported. Those times depend on the host, so they never fail the
gate.

Usage:
  python3 scripts/ir_gate.py --workload requests --head BUILD/mcp-request-workload
      --base MAIN/mcp-request-workload [--head-label SHA] [--base-label SHA]
      [--groups memory,http,...] [--wall-rounds N] [--wall-iterations N] [--output result.json]

Exits 1 when a limit is exceeded, a run fails or the base build does not repeat.
"""

from __future__ import annotations

import argparse
import json
import re
import statistics
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Callable

# The most instructions head may take per iteration, as a fraction of base's: 1.03 lets head take
# up to 3% more than base, 1.00 allows no increase.
LIMITS = {
    "schema": {
        # Evaluation every tool call runs: a 3% margin for changes to the shared evaluation code.
        "tools": 1.03,
        "native": 1.03,
        # Applicator and reference schemas evaluate subschemas many times over, so a small cost per
        # subschema adds up; a stopped validation's instructions are the most work an input can
        # cause. Neither may grow.
        "applicators": 1.00,
        "stops": 1.00,
        # A schema is compiled once and cached, while validation runs on every call, so compiling
        # may take up to 20% more.
        "compile": 1.20,
    },
    # Every request takes this path: a 3% margin. The HTTP groups repeat within 0.1%.
    "requests": {
        "memory": 1.03,
        "memory_legacy": 1.03,
        "http": 1.03,
        "http_legacy": 1.03,
    },
}
FEW = 1
MANY = 101
REPEAT_TOLERANCE = 0.005
# The exit status of a workload that does not know the group it was given.
UNKNOWN_GROUP = 2

_TOTALS = re.compile(r"^(?:totals|summary):\s+(\d+)", re.MULTILINE)
_FINGERPRINT = re.compile(r"^fingerprint ([0-9a-f]{16}) valid (\d+)$", re.MULTILINE)


class GateError(Exception):
    """The measurement could not be made."""


class UnknownGroup(GateError):
    """The workload does not know the group."""


def parse_callgrind_total(text: str) -> int:
    """The instruction count in a Callgrind output file."""
    found = _TOTALS.findall(text)
    if not found:
        raise GateError("no totals or summary line in the Callgrind output")
    return int(found[-1])


def parse_fingerprint(stdout: str) -> str:
    found = _FINGERPRINT.search(stdout)
    if found is None:
        raise GateError(f"the workload printed no fingerprint: {stdout!r}")
    return found.group(1)


@dataclass(frozen=True)
class Run:
    instructions: int
    fingerprint: str


def callgrind_run(executable: Path, group: str, iterations: int) -> Run:
    """Runs @p executable under Callgrind and returns its instruction count and fingerprint."""
    with tempfile.TemporaryDirectory() as scratch:
        output = Path(scratch) / "callgrind.out"
        result = subprocess.run(
            [
                "valgrind",
                "--tool=callgrind",
                # The HTTP groups run the server on a thread of its own, and with Valgrind's default
                # scheduling the count of a run depends on which thread runs next.
                "--fair-sched=yes",
                f"--callgrind-out-file={output}",
                str(executable.absolute()),
                group,
                str(iterations),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        if result.returncode == UNKNOWN_GROUP:
            raise UnknownGroup(f"{executable} does not know the group {group}")
        if result.returncode != 0:
            raise GateError(f"{executable} {group} {iterations} failed: {result.stderr[-2000:]}")
        return Run(parse_callgrind_total(output.read_text()), parse_fingerprint(result.stdout))


Runner = Callable[[Path, str, int], Run]


def per_iteration(runner: Runner, executable: Path, group: str) -> tuple[float, str]:
    few = runner(executable, group, FEW)
    many = runner(executable, group, MANY)
    if few.fingerprint != many.fingerprint:
        raise GateError(f"{executable} {group}: the fingerprint changed between runs")
    return (many.instructions - few.instructions) / (MANY - FEW), few.fingerprint


def measure(runner: Runner, head: Path, base: Path, groups: list[str], limits: dict[str, float]) -> dict:
    """Measures every group and decides whether the head build passes."""
    result: dict = {"groups": {}, "passed": True, "problems": [], "not_compared": []}
    for group in groups:
        head_ir, head_print = per_iteration(runner, head, group)
        try:
            base_ir, base_print = per_iteration(runner, base, group)
        except UnknownGroup:
            result["not_compared"].append(f"{group}: the base build has no such group")
            continue
        if head_print != base_print:
            result["not_compared"].append(f"{group}: the workload changed ({base_print} -> {head_print})")
            continue
        repeat_ir, _ = per_iteration(runner, base, group)
        entry = {
            "head": head_ir,
            "base": base_ir,
            "base_repeat": repeat_ir,
            "limit": limits[group],
            "ratio": head_ir / base_ir if base_ir > 0 else None,
        }
        result["groups"][group] = entry
        if base_ir <= 0 or abs(repeat_ir - base_ir) > REPEAT_TOLERANCE * base_ir:
            result["problems"].append(
                f"{group}: the base build does not repeat ({base_ir:.0f} vs {repeat_ir:.0f})"
            )
            continue
        if entry["ratio"] > limits[group]:
            result["problems"].append(
                f"{group}: head takes {entry['ratio']:.1%} of base's instructions, "
                f"limit {limits[group]:.0%}"
            )
    result["passed"] = not result["problems"]
    return result


def timed_run(executable: Path, group: str, iterations: int) -> float:
    """Runs @p executable without Callgrind and returns its time in seconds."""
    start = time.perf_counter()
    result = subprocess.run(
        [str(executable.absolute()), group, str(iterations)], capture_output=True, text=True, check=False
    )
    elapsed = time.perf_counter() - start
    if result.returncode != 0:
        raise GateError(f"{executable} {group} {iterations} failed: {result.stderr[-2000:]}")
    return elapsed


Timer = Callable[[Path, str, int], float]


def wall_clock(timer: Timer, head: Path, base: Path, groups: list[str], rounds: int, iterations: int) -> dict:
    """Head's median time over base's for each group, from rounds that alternate the two builds."""
    ratios = {}
    for group in groups:
        head_times, base_times = [], []
        for _ in range(rounds):
            head_times.append(timer(head, group, iterations))
            base_times.append(timer(base, group, iterations))
        ratios[group] = statistics.median(head_times) / statistics.median(base_times)
    return ratios


def main(argv: list[str] | None = None, runner: Runner = callgrind_run, timer: Timer = timed_run) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--workload", choices=sorted(LIMITS), required=True, help="the workload to compare")
    parser.add_argument("--head", type=Path, required=True, help="workload executable of the change")
    parser.add_argument("--base", type=Path, required=True, help="workload executable of the base")
    parser.add_argument("--head-label", default="head", help="commit of the head build")
    parser.add_argument("--base-label", default="base", help="commit of the base build")
    parser.add_argument("--groups", help="comma-separated groups; all of the workload's by default")
    parser.add_argument("--wall-rounds", type=int, default=0, help="rounds of timed runs to report")
    parser.add_argument("--wall-iterations", type=int, default=2000, help="iterations of each timed run")
    parser.add_argument("--output", type=Path, help="write the result as JSON here")
    args = parser.parse_args(argv)

    limits = LIMITS[args.workload]
    groups = [group for group in (args.groups or ",".join(limits)).split(",") if group]
    unknown = [group for group in groups if group not in limits]
    if unknown:
        parser.error(f"unknown groups: {', '.join(unknown)}")
    try:
        result = measure(runner, args.head, args.base, groups, limits)
        if args.wall_rounds > 0:
            compared = list(result["groups"])
            result["wall_clock"] = wall_clock(
                timer, args.head, args.base, compared, args.wall_rounds, args.wall_iterations
            )
    except GateError as error:
        print(f"instruction gate: {error}", file=sys.stderr)
        return 1
    result["workload"] = args.workload
    result["head_label"] = args.head_label
    result["base_label"] = args.base_label
    for group, entry in result["groups"].items():
        ratio = "n/a" if entry["ratio"] is None else f"{entry['ratio']:.1%}"
        print(
            f"{group:14} head {entry['head']:>14.0f}  base {entry['base']:>14.0f}  "
            f"ratio {ratio:>7}  limit {entry['limit']:.0%}"
        )
    for group, ratio in result.get("wall_clock", {}).items():
        print(f"{group:14} time ratio {ratio:.1%} (reported, not gated)")
    for note in result["not_compared"]:
        print(f"NOT COMPARED {note}")
    for problem in result["problems"]:
        print(f"FAIL {problem}")
    if args.output:
        args.output.write_text(json.dumps(result, indent=2, sort_keys=True) + "\n")
    print("instruction gate: " + ("passed" if result["passed"] else "failed"))
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
