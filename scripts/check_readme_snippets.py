#!/usr/bin/env python3
"""
Compile the complete C++ snippets embedded in README.md.

The README is the first thing a new user copies, so it is compiled the same way
a user would compile it: each fenced ``cpp`` block that contains ``int main(``
is written out as a standalone translation unit and fed to the compiler that
built the SDK, with the SDK's own include paths and language standard.

Fenced blocks without ``int main(`` are fragments that only make sense inside a
larger program, so they are reported as skipped rather than compiled.

The README's server and client must also be the programs of
examples/sync/minimal_server.cpp and minimal_client.cpp, which the getting-started
page shows and CI runs, so that the copies stay the same.

Compiler flags are taken from ``compile_commands.json`` in the build directory,
so this script needs a configured build tree. With no --build-dir it looks for
one under build/, preferring build/release, which is what scripts/build.py
produces.
"""
import argparse
import json
import re
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

FENCE_RE = re.compile(r"^```cpp\s*$(.*?)^```\s*$", re.MULTILINE | re.DOTALL)

REPO = Path(__file__).resolve().parents[1]
README_PROGRAMS = ("examples/sync/minimal_server.cpp", "examples/sync/minimal_client.cpp")

# Flags that carry the information a snippet needs: where the headers are, which
# language standard applies, which macros the SDK's own headers expect, and which
# toolchain root the compiler was aimed at. The last group is what makes this work
# on macOS: CMake drives an Xcode clang with ``-isysroot <SDK>``, and without it
# that compiler cannot find its own ``<concepts>``, so every snippet fails for a
# reason that has nothing to do with the snippet.
PASSTHROUGH_PREFIXES = ("-I", "-D", "-std=", "-m", "-stdlib=", "--sysroot=",
                        "--target=")
PASSTHROUGH_PAIRS = ("-isystem", "-include", "-imacros", "-isysroot", "--sysroot",
                     "-arch", "-target")


def extract_snippets(readme_path):
    text = readme_path.read_text(encoding="utf-8")
    snippets = []
    for match in FENCE_RE.finditer(text):
        body = match.group(1)
        line_no = text.count("\n", 0, match.start()) + 1
        snippets.append((line_no, body))
    return snippets


def code_lines(text):
    """The lines that are compared: stripped, without blank and comment-only lines."""
    lines = []
    for line in text.splitlines():
        stripped = line.strip()
        if stripped and not stripped.startswith("//"):
            lines.append(stripped)
    return lines


def program_problems(snippets):
    """The README_PROGRAMS that no snippet holds as it is."""
    blocks = [code_lines(body) for _, body in snippets]
    return [f"README.md: no cpp block holds {name} as it is" for name in README_PROGRAMS
            if code_lines((REPO / name).read_text(encoding="utf-8")) not in blocks]


def is_cpp_example(entry):
    """Whether a compile command builds a C++ example; a C example's names the C compiler."""
    path = entry["file"].replace("\\", "/")
    return "/examples/" in path and path.endswith(".cpp")


def has_example_entry(database):
    try:
        entries = json.loads(database.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return False
    return any(is_cpp_example(item) for item in entries)


def find_build_dir(explicit):
    if explicit:
        return Path(explicit)
    preferred = Path("build/release")
    candidates = [preferred / "compile_commands.json"]
    candidates += sorted(Path("build").glob("*/compile_commands.json"))
    for database in candidates:
        if database.is_file() and has_example_entry(database):
            return database.parent
    return preferred


def compile_flags(build_dir):
    database = Path(build_dir) / "compile_commands.json"
    if not database.is_file():
        raise FileNotFoundError(
            f"{database} not found. Configure a build first, "
            f"for example: python scripts/build.py --examples"
        )

    entries = json.loads(database.read_text(encoding="utf-8"))
    # Only a C++ example's compile line will do. A snippet is consumer code, and the
    # library's own translation units are compiled with export-side macros that a
    # consumer must never see.
    entry = next((item for item in entries if is_cpp_example(item)), None)
    if entry is None:
        raise RuntimeError(
            f"{database} holds no compile command for a C++ example, so no consumer-side "
            f"flags are available. Build with examples first, "
            f"for example: python scripts/build.py --examples"
        )

    argv = entry.get("arguments") or shlex.split(entry["command"])
    compiler = argv[0]

    flags = []
    index = 1
    while index < len(argv):
        arg = argv[index]
        if arg in PASSTHROUGH_PAIRS and index + 1 < len(argv):
            flags.extend([arg, argv[index + 1]])
            index += 2
            continue
        if arg.startswith(PASSTHROUGH_PREFIXES):
            flags.append(arg)
        index += 1

    return compiler, flags


def compile_snippets(snippets, compiler, flags, source_label, noun):
    """Compile every (line_no, body) snippet that has a main; return an exit code.

    ``source_label`` prefixes each report line (``file:line``); when it is None the
    first tuple element is already the full label. ``noun`` names the kind of
    document in the summary.
    """
    compiled = 0
    skipped = 0
    failed = 0

    with tempfile.TemporaryDirectory() as tmp_dir:
        for number, (line_no, body) in enumerate(snippets):
            label = line_no if source_label is None else f"{source_label}:{line_no}"
            if "int main(" not in body:
                print(f"{label}: SKIP (fragment, no main)")
                skipped += 1
                continue

            source = Path(tmp_dir) / f"snippet_{number}.cpp"
            source.write_text(body, encoding="utf-8")

            print(f"{label}: compiling...", end=" ", flush=True)
            result = subprocess.run(
                [compiler, "-fsyntax-only", *flags, str(source)],
                capture_output=True,
                text=True,
            )
            if result.returncode == 0:
                print("PASS")
                compiled += 1
            else:
                print("FAIL")
                print("--- snippet ---")
                print(body.rstrip())
                if result.stdout:
                    print("--- stdout ---")
                    print(result.stdout.rstrip())
                if result.stderr:
                    print("--- stderr ---")
                    print(result.stderr.rstrip())
                failed += 1

    print(f"\n{'=' * 50}")
    print(f"Results: {compiled} compiled, {skipped} skipped, {failed} failed")

    if failed:
        print(f"\nSome {noun} snippets do not compile!")
        return 1
    if compiled == 0:
        print(f"\nNo complete {noun} snippet was compiled; the check proved nothing.")
        return 1
    print(f"\nAll {noun} snippets compiled.")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build-dir", default=None,
                        help="Configured build directory holding compile_commands.json "
                             "(default: build/release, or the first build/* that has one)")
    parser.add_argument("--readme", default="README.md", help="Markdown file to check")
    args = parser.parse_args()

    readme_path = Path(args.readme)
    snippets = extract_snippets(readme_path)
    if not snippets:
        print(f"No cpp snippets found in {readme_path}")
        return 1
    if readme_path.resolve() == (REPO / "README.md").resolve():
        problems = program_problems(snippets)
        for problem in problems:
            print(f"error: {problem}")
        if problems:
            return 1

    build_dir = find_build_dir(args.build_dir)
    try:
        compiler, flags = compile_flags(build_dir)
    except (FileNotFoundError, RuntimeError) as error:
        print(f"error: {error}")
        return 1
    print(f"Build directory: {build_dir}")
    print(f"Compiler: {compiler}")
    print(f"Flags: {' '.join(flags)}\n")

    return compile_snippets(snippets, compiler, flags, str(readme_path), "README")


if __name__ == "__main__":
    sys.exit(main())
