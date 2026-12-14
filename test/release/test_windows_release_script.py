from __future__ import annotations

from pathlib import Path
import json
import re
import unittest

from release.model import SemVer


ROOT = Path(__file__).resolve().parents[2]
SCRIPT_PATH = ROOT / "scripts" / "release" / "build_windows.ps1"
PROFILE_PATH = ROOT / "release" / "windows" / "conan-msvc-release.profile"
TOOL_LOCK_PATH = ROOT / "release" / "windows" / "tool-lock.json"
TOOL_INSTALLER_PATH = ROOT / "scripts" / "release" / "install_windows_tools.ps1"


REQUIRED_FRAGMENTS = (
    "Set-StrictMode -Version Latest",
    "$ErrorActionPreference = 'Stop'",
    "function Invoke-CheckedCommand",
    "function Invoke-CapturedCommand",
    "function Assert-ExactToolVersion",
    "function Assert-InstalledConsumer",
    "function Assert-ExactOutputInventory",
    "build_deterministic_zip.ps1",
    "$sourceVersion -cne $Version",
    "$versionMatch.Groups['major'].Value -eq '0'",
    "$abiVersion = if",
    "$versionCore",
    "$env:VSCMD_ARG_TGT_ARCH -cne 'x64'",
    "$env:VSCMD_ARG_HOST_ARCH -cne 'x64'",
    "$env:PROCESSOR_ARCHITECTURE -cne 'AMD64'",
    "$actualVCToolsVersion -cne $ExpectedVCToolsVersion",
    "$mscVer -ne $ExpectedMscVer",
    "-ToolName 'CMake'",
    "-ToolName 'Conan'",
    "-ToolName 'Chocolatey'",
    "-ToolName 'Python'",
    "'/nologo', '/EHsc', '/O2', '/MD', '/DNDEBUG'",
    "release/windows/conan-msvc-release.profile",
    "--lockfile=release/windows/conan.lock",
    "--profile:host=$profilePath",
    "--profile:build=$profilePath",
    "'-G', 'Visual Studio 17 2022'",
    "'-A', 'x64'",
    "'-T', 'v143'",
    "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL",
    "-DMCP_CPP_SDK_BUILD_SHARED=ON",
    "-DMCP_CPP_SDK_BUILD_STATIC=ON",
    "-DMCP_CPP_SDK_DEFAULT_LINKAGE=shared",
    "-DBUILD_TESTING=ON",
    "-DBUILD_EXAMPLES=OFF",
    "-DBUILD_DOCS=OFF",
    "find_package(mcp-cpp-sdk CONFIG REQUIRED)",
    'mcp::sdk_$Linkage',
    'mcp::c_$Linkage',
    "add_executable($cExecutableName main.c)",
    "-Linkage 'shared'",
    "-Linkage 'static'",
    "Installed $Linkage consumer execution failed",
    "'/HEADERS'",
    "8664 machine \\(x64\\)",
    "'/DEPENDENTS'",
    "'/DIRECTIVES'",
    "/DEFAULTLIB:MSVCRT",
    "LIBCMTD?",
    "MSVCRTD",
    "shared_compile_flags = @('/MD', '/O2', '/DNDEBUG')",
    "scripts/release/collect_build_identity.py",
    "'--kind', 'windows'",
    "build-identity-windows-x64-v143-md.json",
    "mcp-cpp-sdk-$Version-windows-x64-v143-md.zip",
    'mcp-cpp-sdk.$Version.nupkg',
)

FORBIDDEN_PATTERNS = (
    re.compile(r"scripts[\\/](?:init|build)\.py", re.IGNORECASE),
    re.compile(r"(?:^|[ '\"])-G(?:[ '\"]+)Ninja(?:$|[ '\"])", re.IGNORECASE),
    re.compile(r"packaging[\\/]render_release_metadata\.py", re.IGNORECASE),
    re.compile(r"(?:C:\\Users\\|/Users/|/home/)[^ '\";]+", re.IGNORECASE),
    re.compile(r"(?:USERPROFILE|COMPUTERNAME|HOSTNAME)", re.IGNORECASE),
    re.compile(r"\bCompress-Archive\b", re.IGNORECASE),
)


def validate_script_contract(text: str) -> None:
    missing = [fragment for fragment in REQUIRED_FRAGMENTS if fragment not in text]
    forbidden = [pattern.pattern for pattern in FORBIDDEN_PATTERNS if pattern.search(text)]
    if missing or forbidden:
        raise AssertionError(f"missing={missing!r}; forbidden={forbidden!r}")


class WindowsReleaseScriptContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.script = SCRIPT_PATH.read_text(encoding="utf-8")

    def test_checked_in_script_satisfies_the_release_contract(self) -> None:
        validate_script_contract(self.script)
        profile = PROFILE_PATH.read_text(encoding="utf-8")
        for fragment in (
            "compiler=msvc", "compiler.cppstd=20", "compiler.runtime=dynamic",
            "compiler.runtime_type=Release", "build_type=Release",
        ):
            self.assertIn(fragment, profile)

    def test_all_build_tool_versions_are_explicit_inputs(self) -> None:
        expected_parameters = {
            "ExpectedCMakeVersion",
            "ExpectedConanVersion",
            "ExpectedChocolateyVersion",
            "ExpectedPythonVersion",
            "ExpectedVCToolsVersion",
            "ExpectedMscVer",
        }
        for parameter in expected_parameters:
            with self.subTest(parameter=parameter):
                self.assertRegex(
                    self.script,
                    rf"\[Parameter\(Mandatory = \$true\)\]\s+"
                    rf"(?:\[ValidateRange\([^\]]+\)\]\s+)?"
                    rf"\[(?:string|int)\]\${parameter}\b",
                )

    def test_contract_rejects_removed_guards_and_legacy_builder_insertion(self) -> None:
        for fragment in (
            "$sourceVersion -cne $Version",
            "$actualVCToolsVersion -cne $ExpectedVCToolsVersion",
            "-DMCP_CPP_SDK_BUILD_STATIC=ON",
            "-Linkage 'shared'",
            "scripts/release/collect_build_identity.py",
        ):
            with self.subTest(fragment=fragment), self.assertRaises(AssertionError):
                validate_script_contract(self.script.replace(fragment, ""))

        with self.assertRaises(AssertionError):
            validate_script_contract(self.script + "\npython scripts/build.py --release\n")

    def test_pre_one_abi_identity_uses_the_exact_semver_core(self) -> None:
        """Keep the PowerShell derivation aligned with the cross-platform policy."""

        for version, expected in (
            ("0.2.0", "0.2.0"),
            ("0.2.0-rc.1", "0.2.0"),
            ("0.12.34", "0.12.34"),
            ("0.12.34-rc.9", "0.12.34"),
            ("1.2.3", "1"),
            ("1.2.3-rc.4", "1"),
        ):
            with self.subTest(version=version):
                self.assertEqual(SemVer.parse(version).abi_version, expected)
        self.assertIn(
            "$versionCore = \"$($versionMatch.Groups['major'].Value)."
            "$($versionMatch.Groups['minor'].Value)."
            "$($versionMatch.Groups['patch'].Value)\"",
            self.script,
        )
        self.assertRegex(
            self.script,
            re.compile(
                r"\$abiVersion = if \(\$versionMatch\.Groups\['major'\]\.Value -eq '0'\) \{\s*"
                r"\$versionCore\s*\}\s*else \{\s*"
                r"\$versionMatch\.Groups\['major'\]\.Value\s*\}",
                re.DOTALL,
            ),
        )
        self.assertIn("if ($sourceVersion -cne $Version)", self.script)
        self.assertNotIn("if ($sourceVersion -cne $versionCore)", self.script)

    def test_only_reviewed_public_artifacts_are_admitted(self) -> None:
        inventory_match = re.search(
            r"Assert-ExactOutputInventory.+?-ExpectedNames @\((.*?)\n\s*\)",
            self.script,
            flags=re.DOTALL,
        )
        self.assertIsNotNone(inventory_match)
        assert inventory_match is not None
        names = re.findall(r"\$(identityName|archiveName|nupkgName)\b", inventory_match.group(1))
        self.assertEqual(names, ["identityName", "archiveName", "nupkgName"])


def job_block(workflow: str, job: str) -> str:
    """The lines of one job of @p workflow, after its key up to the next job's."""

    match = re.search(rf"(?ms)^  {re.escape(job)}:\n(.*?)(?=^  [a-z][a-z0-9-]*:\n|\Z)", workflow)
    if match is None:
        raise AssertionError(f"job {job!r} is missing")
    return match.group(1)


class WindowsToolInstallerTests(unittest.TestCase):
    def test_lock_binds_each_tool_version_to_a_sha256(self) -> None:
        lock = json.loads(TOOL_LOCK_PATH.read_text(encoding="utf-8"))
        self.assertEqual(set(lock), {"cmake", "chocolatey"})
        for name, entry in lock.items():
            with self.subTest(tool=name):
                self.assertEqual(set(entry), {"version", "sha256"})
                self.assertRegex(entry["version"], r"^[0-9]+\.[0-9]+\.[0-9]+$")
                self.assertRegex(entry["sha256"], r"^[0-9a-f]{64}$")

    def test_installer_checks_the_pins_and_hashes_before_installing(self) -> None:
        installer = TOOL_INSTALLER_PATH.read_text(encoding="utf-8")
        for fragment in (
            "Set-StrictMode -Version Latest",
            "$ErrorActionPreference = 'Stop'",
            "$entry.version -cne $ExpectedVersion",
            "Get-FileHash -LiteralPath $file -Algorithm SHA256",
            "$actual -cne $entry.sha256",
            "https://github.com/Kitware/CMake/releases/download/v$ExpectedCMakeVersion/$cmakeName.zip",
            "https://github.com/chocolatey/choco/releases/download/$ExpectedChocolateyVersion/"
            "chocolatey.$ExpectedChocolateyVersion.nupkg",
            "cmake version $([regex]::Escape($ExpectedCMakeVersion))",
            "--allow-downgrade --force",
            "$GitHubPath,\n    \"$cmakeBin`n\"",
            "$chocolateyVersion -cne $ExpectedChocolateyVersion",
        ):
            with self.subTest(fragment=fragment):
                self.assertIn(fragment, installer)
        self.assertLess(installer.index("$actual -cne $entry.sha256"), installer.index("ExtractToDirectory"))

    def test_windows_builds_install_the_locked_tools_first(self) -> None:
        workflows = ROOT / ".github" / "workflows"
        for workflow, job in (("ci.yml", "windows-package"), ("release-candidate.yml", "build-windows")):
            with self.subTest(workflow=workflow):
                block = job_block((workflows / workflow).read_text(encoding="utf-8"), job)
                self.assertIn("-Lock release/windows/tool-lock.json", block)
                self.assertIn("-ExpectedCMakeVersion $env:WINDOWS_RELEASE_CMAKE_VERSION", block)
                self.assertIn("-ExpectedChocolateyVersion $env:WINDOWS_RELEASE_CHOCO_VERSION", block)
                self.assertLess(
                    block.index("install_windows_tools.ps1"), block.index("build_windows.ps1")
                )


if __name__ == "__main__":
    unittest.main()
