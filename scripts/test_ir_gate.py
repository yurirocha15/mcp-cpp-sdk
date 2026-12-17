#!/usr/bin/env python3
"""Tests for the instruction gate, with a runner standing in for Callgrind."""

from __future__ import annotations

import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import ir_gate  # noqa: E402

HEAD = Path("head/workload")
BASE = Path("base/workload")


SCHEMA = ir_gate.LIMITS["schema"]


def fake_runner(per_iteration: dict[tuple[Path, str], float], fingerprints=None, repeat_drift=0.0):
    """A runner whose instruction counts are start-up plus per_iteration times the iterations.

    A group with no cost for an executable is one that executable's workload does not know.
    """
    calls: dict[tuple[Path, str], int] = {}

    def run(executable: Path, group: str, iterations: int) -> ir_gate.Run:
        key = (executable, group)
        if key not in per_iteration:
            raise ir_gate.UnknownGroup(f"{executable} does not know {group}")
        calls[key] = calls.get(key, 0) + 1
        cost = per_iteration[key]
        # The base build is measured twice, two runs each; the second measurement drifts.
        if executable == BASE and calls[key] > 2:
            cost *= 1 + repeat_drift
        fingerprint = (fingerprints or {}).get(key, "00000000000000aa")
        return ir_gate.Run(int(50_000 + cost * iterations), fingerprint)

    return run


class ParsingTest(unittest.TestCase):
    def test_reads_the_last_totals_line(self) -> None:
        text = "events: Ir\nsummary: 120\nfn=main\ntotals: 1234567\n"
        self.assertEqual(ir_gate.parse_callgrind_total(text), 1234567)

    def test_reads_a_summary_line_without_totals(self) -> None:
        self.assertEqual(ir_gate.parse_callgrind_total("events: Ir\nsummary: 99\n"), 99)

    def test_output_without_a_count_is_an_error(self) -> None:
        with self.assertRaises(ir_gate.GateError):
            ir_gate.parse_callgrind_total("events: Ir\n")

    def test_reads_the_fingerprint(self) -> None:
        self.assertEqual(
            ir_gate.parse_fingerprint("fingerprint 0123456789abcdef valid 12\n"), "0123456789abcdef"
        )
        with self.assertRaises(ir_gate.GateError):
            ir_gate.parse_fingerprint("nothing\n")


class CallgrindRunTest(unittest.TestCase):
    """callgrind_run() and timed_run() with a valgrind on PATH that runs the workload as Valgrind does."""

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        directory = Path(scratch.name)
        tools = directory / "bin"
        tools.mkdir()
        # Writes a count to --callgrind-out-file and runs the program after the options.
        self.executable(
            tools / "valgrind",
            'for arg; do case "$arg" in\n'
            '  --callgrind-out-file=*) echo "totals: 7" > "${arg#*=}" ;;\n'
            "  -*) ;;\n"
            "  *) break ;;\n"
            "esac; shift; done\n"
            'exec "$@"\n',
        )
        self.executable(
            directory / "workload",
            '[ "$1" = known ] || exit 2\necho "fingerprint 00000000000000aa valid $2"\n',
        )
        environment = mock.patch.dict(os.environ, {"PATH": f"{tools}{os.pathsep}{os.environ['PATH']}"})
        environment.start()
        self.addCleanup(environment.stop)
        self.addCleanup(os.chdir, os.getcwd())
        os.chdir(directory)

    @staticmethod
    def executable(path: Path, script: str) -> None:
        path.write_text("#!/bin/sh\n" + script)
        path.chmod(0o755)

    def test_a_workload_that_exits_with_2_does_not_know_the_group(self) -> None:
        with self.assertRaises(ir_gate.UnknownGroup):
            ir_gate.callgrind_run(Path("workload").absolute(), "unknown", 1)

    def test_a_relative_workload_path_runs(self) -> None:
        self.assertEqual(ir_gate.callgrind_run(Path("./workload"), "known", 3), ir_gate.Run(7, "00000000000000aa"))
        self.assertGreater(ir_gate.timed_run(Path("./workload"), "known", 3), 0)


class MeasureTest(unittest.TestCase):
    def costs(self, group: str, head: float, base: float) -> dict[tuple[Path, str], float]:
        return {(HEAD, group): head, (BASE, group): base}

    def test_start_up_cost_does_not_count(self) -> None:
        result = ir_gate.measure(fake_runner(self.costs("native", 1000, 1000)), HEAD, BASE, ["native"], SCHEMA)
        self.assertEqual(result["groups"]["native"]["head"], 1000)
        self.assertTrue(result["passed"])

    def test_each_group_is_held_to_its_limit(self) -> None:
        for group, limit in SCHEMA.items():
            with self.subTest(group=group):
                at_limit = round(1000 * limit)
                runner = fake_runner(self.costs(group, at_limit - 1, 1000))
                self.assertTrue(ir_gate.measure(runner, HEAD, BASE, [group], SCHEMA)["passed"])
                runner = fake_runner(self.costs(group, at_limit + 1, 1000))
                self.assertFalse(ir_gate.measure(runner, HEAD, BASE, [group], SCHEMA)["passed"])

    def test_a_changed_workload_is_reported_and_not_compared(self) -> None:
        runner = fake_runner(
            self.costs("native", 5000, 1000), fingerprints={(HEAD, "native"): "00000000000000bb"}
        )
        result = ir_gate.measure(runner, HEAD, BASE, ["native"], SCHEMA)
        self.assertTrue(result["passed"])
        self.assertEqual(result["groups"], {})
        self.assertIn("workload changed", result["not_compared"][0])

    def test_a_group_the_base_does_not_know_is_reported_and_not_compared(self) -> None:
        runner = fake_runner({(HEAD, "native"): 1000})
        result = ir_gate.measure(runner, HEAD, BASE, ["native"], SCHEMA)
        self.assertTrue(result["passed"])
        self.assertIn("no such group", result["not_compared"][0])

    def test_a_group_the_head_does_not_know_fails(self) -> None:
        runner = fake_runner({(BASE, "native"): 1000})
        with self.assertRaises(ir_gate.UnknownGroup):
            ir_gate.measure(runner, HEAD, BASE, ["native"], SCHEMA)

    def test_a_base_build_that_does_not_repeat_invalidates_the_run(self) -> None:
        runner = fake_runner(self.costs("native", 1000, 1000), repeat_drift=0.01)
        result = ir_gate.measure(runner, HEAD, BASE, ["native"], SCHEMA)
        self.assertFalse(result["passed"])
        self.assertIn("does not repeat", result["problems"][0])
        runner = fake_runner(self.costs("native", 1000, 1000), repeat_drift=0.004)
        self.assertTrue(ir_gate.measure(runner, HEAD, BASE, ["native"], SCHEMA)["passed"])


class WallClockTest(unittest.TestCase):
    def test_reports_the_median_ratio_of_alternating_runs(self) -> None:
        order = []
        times = {HEAD: iter([1.0, 9.0, 1.2]), BASE: iter([2.0, 2.0, 0.1])}

        def timer(executable: Path, group: str, iterations: int) -> float:
            order.append(executable)
            return next(times[executable])

        ratios = ir_gate.wall_clock(timer, HEAD, BASE, ["memory"], rounds=3, iterations=10)
        self.assertEqual(order, [HEAD, BASE] * 3)
        self.assertAlmostEqual(ratios["memory"], 1.2 / 2.0)


class MainTest(unittest.TestCase):
    def test_writes_the_result_with_both_labels(self) -> None:
        requests = ir_gate.LIMITS["requests"]
        costs = {(executable, group): 1000.0 for executable in (HEAD, BASE) for group in requests}
        with tempfile.TemporaryDirectory() as scratch:
            output = Path(scratch) / "result.json"
            status = ir_gate.main(
                ["--workload", "requests", "--head", str(HEAD), "--base", str(BASE), "--head-label", "abc",
                 "--base-label", "def", "--wall-rounds", "1", "--output", str(output)],
                runner=fake_runner(costs),
                timer=lambda executable, group, iterations: 1.0,
            )
            self.assertEqual(status, 0)
            result = json.loads(output.read_text())
        self.assertEqual((result["head_label"], result["base_label"]), ("abc", "def"))
        self.assertEqual(set(result["groups"]), set(requests))
        self.assertEqual(set(result["wall_clock"]), set(requests))

    def test_fails_when_a_limit_is_exceeded(self) -> None:
        costs = {(HEAD, "stops"): 1100.0, (BASE, "stops"): 1000.0}
        status = ir_gate.main(
            ["--workload", "schema", "--head", str(HEAD), "--base", str(BASE), "--groups", "stops"],
            runner=fake_runner(costs),
        )
        self.assertEqual(status, 1)

    def test_a_slower_time_does_not_fail_the_gate(self) -> None:
        costs = {(HEAD, "memory"): 1000.0, (BASE, "memory"): 1000.0}
        status = ir_gate.main(
            ["--workload", "requests", "--head", str(HEAD), "--base", str(BASE), "--groups", "memory",
             "--wall-rounds", "1"],
            runner=fake_runner(costs),
            timer=lambda executable, group, iterations: 5.0 if executable == HEAD else 1.0,
        )
        self.assertEqual(status, 0)


if __name__ == "__main__":
    unittest.main()
