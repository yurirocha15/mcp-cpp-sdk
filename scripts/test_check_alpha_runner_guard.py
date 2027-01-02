#!/usr/bin/env python3
"""Tests for check_alpha_runner_guard: the runner pins, the alpha install and where the alpha runner may run."""

from __future__ import annotations

import json
import tempfile
import unittest
from pathlib import Path

import check_alpha_runner_guard as guard

READING_RUN_SH = 'expected="$(python3 -c "..." "$SCRIPT_DIR/runner/package.json")"\n'


class CheckPinTest(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.package_json = self.root / "package.json"
        self.run_sh = self.root / "run.sh"
        self.run_sh.write_text(READING_RUN_SH, encoding="utf-8")

    def pin(self, version: str) -> None:
        self.package_json.write_text(
            json.dumps({"dependencies": {guard.RUNNER_PACKAGE: version}}), encoding="utf-8"
        )

    def test_exact_release_passes(self) -> None:
        self.pin("0.1.16")
        self.assertEqual(guard.check_pin(self.run_sh, self.package_json), "0.1.16")

    def test_prerelease_pin_fails(self) -> None:
        for version in ("0.2.0-alpha.12", "0.2.0-rc.1", "0.2.0-beta.3"):
            with self.subTest(version=version):
                self.pin(version)
                with self.assertRaises(guard.GuardError):
                    guard.check_pin(self.run_sh, self.package_json)

    def test_range_pin_fails(self) -> None:
        for version in ("^0.1.16", "~0.1.16", ">=0.1.16", "latest", "0.1"):
            with self.subTest(version=version):
                self.pin(version)
                with self.assertRaises(guard.GuardError):
                    guard.check_pin(self.run_sh, self.package_json)

    def test_missing_dependency_fails(self) -> None:
        self.package_json.write_text(json.dumps({"dependencies": {}}), encoding="utf-8")
        with self.assertRaises(guard.GuardError):
            guard.check_pin(self.run_sh, self.package_json)

    def test_run_sh_with_its_own_version_fails(self) -> None:
        self.pin("0.1.16")
        self.run_sh.write_text(READING_RUN_SH + 'expected="0.1.16"\n', encoding="utf-8")
        with self.assertRaises(guard.GuardError):
            guard.check_pin(self.run_sh, self.package_json)

    def test_run_sh_not_reading_package_json_fails(self) -> None:
        self.pin("0.1.16")
        self.run_sh.write_text("true\n", encoding="utf-8")
        with self.assertRaises(guard.GuardError):
            guard.check_pin(self.run_sh, self.package_json)

    def test_address_in_run_sh_is_not_a_version(self) -> None:
        self.pin("0.1.16")
        self.run_sh.write_text(READING_RUN_SH + 'curl http://127.0.0.1:3001\n', encoding="utf-8")
        self.assertEqual(guard.check_pin(self.run_sh, self.package_json), "0.1.16")

    def test_repository_passes(self) -> None:
        guard.check_pin()


ALPHA_JOB_TEXT = """  alpha-runner:
    runs-on: ubuntu-24.04
    steps:
      - run: bash conformance/run_alpha.sh build/release build/conformance-results-alpha
"""


def workflow(*jobs: str) -> str:
    return "name: test\non: push\njobs:\n" + "".join(jobs)


ALPHA_VERSION = "0.2.0-alpha.12"
ALPHA_RUN_SH_TEXT = """REQUIREMENT_SETS=(2026-07-28 2025-11-25)
RUNNER="$SCRIPT_DIR/runner-alpha/node_modules/.bin/conformance"
BASELINE="$SCRIPT_DIR/expected-failures-alpha.yml"
expected="$(python3 -c "..." "$SCRIPT_DIR/runner-alpha/package.json")"
"$RUNNER" server --requirements "$set" --expected-failures "$BASELINE"
"$RUNNER" client --requirements "$set" --expected-failures "$BASELINE"
curl http://127.0.0.1:3002/mcp
"""
ALPHA_INSTALL_STEP = "      - run: npm ci --ignore-scripts --prefix conformance/runner-alpha\n"


class AlphaInstallTest(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.package_json = self.root / "package.json"
        self.lockfile = self.root / "package-lock.json"
        self.run_sh = self.root / "run_alpha.sh"
        self.baseline = self.root / "expected-failures-alpha.yml"
        self.workflow = self.root / "conformance-alpha.yml"
        self.run_sh.write_text(ALPHA_RUN_SH_TEXT, encoding="utf-8")
        self.baseline.write_text("client: []\nserver: []\n", encoding="utf-8")
        self.workflow.write_text(workflow(ALPHA_JOB_TEXT + ALPHA_INSTALL_STEP), encoding="utf-8")
        self.pin(ALPHA_VERSION)
        self.lock(ALPHA_VERSION, ALPHA_VERSION)

    def pin(self, version: str) -> None:
        self.package_json.write_text(
            json.dumps({"dependencies": {guard.RUNNER_PACKAGE: version}}), encoding="utf-8"
        )

    def lock(self, wanted: str, locked: str) -> None:
        self.lockfile.write_text(
            json.dumps(
                {
                    "packages": {
                        "": {"dependencies": {guard.RUNNER_PACKAGE: wanted}},
                        f"node_modules/{guard.RUNNER_PACKAGE}": {"version": locked},
                    }
                }
            ),
            encoding="utf-8",
        )

    def harness(self) -> None:
        guard.check_alpha_harness(self.run_sh, self.baseline)

    def test_exact_prerelease_pin_passes(self) -> None:
        for version in ("0.2.0-alpha.12", "0.2.0", "1.0.0-rc.1"):
            with self.subTest(version=version):
                self.pin(version)
                self.assertEqual(guard.read_alpha_pin(self.package_json), version)

    def test_range_or_tag_pin_fails(self) -> None:
        for version in ("^0.2.0-alpha.12", "~0.2.0", ">=0.2.0-alpha.1", "alpha", "latest", "0.2"):
            with self.subTest(version=version):
                self.pin(version)
                with self.assertRaises(guard.GuardError):
                    guard.read_alpha_pin(self.package_json)

    def test_missing_package_json_fails(self) -> None:
        self.package_json.unlink()
        with self.assertRaises(guard.GuardError):
            guard.read_alpha_pin(self.package_json)

    def test_matching_lockfile_passes(self) -> None:
        guard.check_alpha_lockfile(ALPHA_VERSION, self.lockfile)

    def test_missing_lockfile_fails(self) -> None:
        self.lockfile.unlink()
        with self.assertRaisesRegex(guard.GuardError, "does not exist"):
            guard.check_alpha_lockfile(ALPHA_VERSION, self.lockfile)

    def test_lockfile_with_another_version_fails(self) -> None:
        self.lock(ALPHA_VERSION, "0.2.0-alpha.11")
        with self.assertRaisesRegex(guard.GuardError, "regenerate"):
            guard.check_alpha_lockfile(ALPHA_VERSION, self.lockfile)

    def test_lockfile_with_another_range_fails(self) -> None:
        self.lock("^0.2.0-alpha.12", ALPHA_VERSION)
        with self.assertRaises(guard.GuardError):
            guard.check_alpha_lockfile(ALPHA_VERSION, self.lockfile)

    def test_lockfile_without_the_runner_fails(self) -> None:
        self.lockfile.write_text(json.dumps({"packages": {"": {}}}), encoding="utf-8")
        with self.assertRaises(guard.GuardError):
            guard.check_alpha_lockfile(ALPHA_VERSION, self.lockfile)

    def test_harness_passes(self) -> None:
        self.harness()

    def test_harness_fetching_with_npx_fails(self) -> None:
        self.run_sh.write_text(ALPHA_RUN_SH_TEXT + "npx --yes pkg\n", encoding="utf-8")
        with self.assertRaisesRegex(guard.GuardError, "npx"):
            self.harness()

    def test_harness_with_its_own_version_fails(self) -> None:
        self.run_sh.write_text(ALPHA_RUN_SH_TEXT + 'VERSION="0.2.0"\n', encoding="utf-8")
        with self.assertRaisesRegex(guard.GuardError, "version of its own"):
            self.harness()

    def test_harness_missing_a_requirement_set_fails(self) -> None:
        for requirement_set in guard.ALPHA_REQUIREMENT_SETS:
            with self.subTest(requirement_set=requirement_set):
                self.run_sh.write_text(
                    ALPHA_RUN_SH_TEXT.replace(requirement_set, "1999-01-01", 1), encoding="utf-8"
                )
                with self.assertRaisesRegex(guard.GuardError, requirement_set):
                    self.harness()

    def test_harness_without_the_baseline_flag_fails(self) -> None:
        self.run_sh.write_text(
            ALPHA_RUN_SH_TEXT.replace(' --expected-failures "$BASELINE"', "", 1), encoding="utf-8"
        )
        with self.assertRaisesRegex(guard.GuardError, "expected-failures"):
            self.harness()

    def test_harness_not_reading_the_pin_fails(self) -> None:
        self.run_sh.write_text(
            ALPHA_RUN_SH_TEXT.replace("runner-alpha/package.json", "package.json"), encoding="utf-8"
        )
        with self.assertRaises(guard.GuardError):
            self.harness()

    def test_missing_baseline_fails(self) -> None:
        self.baseline.unlink()
        with self.assertRaises(guard.GuardError):
            self.harness()

    def test_workflow_with_the_locked_install_passes(self) -> None:
        guard.check_alpha_install_step(self.workflow)

    def test_workflow_without_the_locked_install_fails(self) -> None:
        for step in (
            "      - run: npm install --prefix conformance/runner-alpha\n",
            "      - run: npm ci --prefix conformance/runner-alpha\n",
            "      - run: npm ci --ignore-scripts --prefix conformance/runner\n",
            "      - run: npx --yes pkg\n",
        ):
            with self.subTest(step=step):
                self.workflow.write_text(workflow(ALPHA_JOB_TEXT + step), encoding="utf-8")
                with self.assertRaises(guard.GuardError):
                    guard.check_alpha_install_step(self.workflow)

    def test_workflow_with_the_install_and_npx_fails(self) -> None:
        text = workflow(ALPHA_JOB_TEXT + ALPHA_INSTALL_STEP + "      - run: npx --yes pkg\n")
        self.workflow.write_text(text, encoding="utf-8")
        with self.assertRaisesRegex(guard.GuardError, "npx"):
            guard.check_alpha_install_step(self.workflow)

    def test_repository_alpha_install_passes(self) -> None:
        guard.check_alpha_lockfile(guard.read_alpha_pin())
        guard.check_alpha_harness()
        guard.check_alpha_install_step()


if __name__ == "__main__":
    unittest.main()
