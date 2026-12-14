"""Tests for check_readme_snippets.py."""

import json
import tempfile
import unittest
from pathlib import Path

import check_readme_snippets


class CompileFlagsTest(unittest.TestCase):
    def test_flags_come_from_a_cpp_example_when_a_c_example_comes_first(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            entries = [
                {"directory": directory, "file": "/repo/src/core/version.cpp",
                 "command": "/usr/bin/c++ -DMCP_BUILD_DLL -std=c++20 -c /repo/src/core/version.cpp"},
                {"directory": directory, "file": "/repo/examples/c/server.c",
                 "command": "/usr/bin/cc -DMCP_DLL -I/repo/include -std=c99 -c /repo/examples/c/server.c"},
                {"directory": directory, "file": "/repo/examples/sync/minimal_server.cpp",
                 "command": "/usr/bin/c++ -DMCP_DLL -I/repo/include -std=c++20 "
                            "-c /repo/examples/sync/minimal_server.cpp"},
            ]
            (Path(directory) / "compile_commands.json").write_text(json.dumps(entries), encoding="utf-8")
            self.assertEqual(
                check_readme_snippets.compile_flags(directory),
                ("/usr/bin/c++", ["-DMCP_DLL", "-I/repo/include", "-std=c++20"]),
            )


if __name__ == "__main__":
    unittest.main()
