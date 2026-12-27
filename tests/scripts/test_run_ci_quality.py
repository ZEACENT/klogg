from __future__ import annotations

import importlib.util
import io
import json
import pathlib
import sys
import unittest
from contextlib import redirect_stdout
from unittest import mock


ROOT = pathlib.Path(__file__).parents[2]
SCRIPT = ROOT / "scripts" / "run_ci_quality.py"
SPEC = importlib.util.spec_from_file_location("run_ci_quality", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
MODULE = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = MODULE
SPEC.loader.exec_module(MODULE)


class Result:
    def __init__(self, returncode: int = 0, stdout: str = "", stderr: str = ""):
        self.returncode = returncode
        self.stdout = stdout
        self.stderr = stderr


class RunCiQualityTest(unittest.TestCase):
    def test_commands_cover_every_fast_ci_quality_gate_in_order(self) -> None:
        commands = MODULE.quality_commands(ROOT)
        self.assertEqual(
            commands,
            [
                [
                    sys.executable,
                    "-m",
                    "unittest",
                    "discover",
                    "-s",
                    "tests/scripts",
                    "-p",
                    "test_ci_reuse_lock_compatibility.py",
                ],
                [sys.executable, "scripts/lint_repo_hygiene.py"],
                [sys.executable, "scripts/lint_platform_fragile.py"],
                [sys.executable, "scripts/lint_test_determinism.py"],
                [sys.executable, "scripts/lint_linux_package_runtime.py"],
                [sys.executable, "scripts/lint_ci_quality.py"],
                [sys.executable, "scripts/lint_translation_catalogs.py"],
                [
                    sys.executable,
                    "-m",
                    "unittest",
                    "discover",
                    "-s",
                    "tests/scripts",
                    "-p",
                    "test_*.py",
                ],
            ],
        )

    def test_incompatible_environment_stops_before_lints_and_full_discovery(self) -> None:
        def run(command: list[str], **_: object) -> Result:
            return Result(returncode=1 if command[-1] == "test_ci_reuse_lock_compatibility.py" else 0)

        with mock.patch.object(MODULE.subprocess, "run", side_effect=run) as runner:
            result = MODULE.run_quality_checks(ROOT)

        self.assertEqual(result["returncode"], 1)
        self.assertEqual(len(result["checks"]), 1)
        runner.assert_called_once()
        self.assertEqual(runner.call_args.args[0][-1], "test_ci_reuse_lock_compatibility.py")

    def test_failure_is_fail_fast_and_propagated(self) -> None:
        calls: list[list[str]] = []

        def run(command: list[str], **_: object) -> Result:
            calls.append(command)
            return Result(returncode=7 if len(calls) == 2 else 0)

        with mock.patch.object(MODULE.subprocess, "run", side_effect=run):
            result = MODULE.run_quality_checks(ROOT)

        self.assertEqual(result["returncode"], 7)
        self.assertEqual(len(result["checks"]), 2)
        self.assertEqual(calls, MODULE.quality_commands(ROOT)[:2])

    def test_json_output_contains_repository_identity_and_durations(self) -> None:
        completed = Result()
        command_count = len(MODULE.quality_commands(ROOT))
        with mock.patch.object(
            MODULE, "repository_identity", return_value=("a" * 40, True)
        ), mock.patch.object(
            MODULE.subprocess, "run", return_value=completed
        ), mock.patch.object(
            MODULE.time, "monotonic", side_effect=[1.0, 1.25] * command_count
        ), mock.patch.object(sys, "argv", [str(SCRIPT), "--json", "--jobs", "1"]):
            output = io.StringIO()
            with redirect_stdout(output):
                returncode = MODULE.main()

        payload = json.loads(output.getvalue())
        self.assertEqual(returncode, 0)
        self.assertEqual(payload["commit"], "a" * 40)
        self.assertIs(payload["dirty"], True)
        self.assertEqual(len(payload["checks"]), command_count)
        self.assertTrue(all(check["durationSeconds"] == 0.25 for check in payload["checks"]))

    def test_partition_test_modules_covers_every_module_without_duplicates(self) -> None:
        modules = MODULE.discover_script_test_modules(ROOT)
        self.assertGreater(len(modules), 10)
        shards = MODULE.partition_test_modules(modules, 4)
        self.assertEqual(len(shards), 4)
        flattened = [name for shard in shards for name in shard]
        self.assertEqual(sorted(flattened), sorted(name for name, _ in modules))
        self.assertEqual(len(flattened), len(set(flattened)))

    def test_parallel_run_shards_discovery_and_propagates_failure(self) -> None:
        seen: list[list[str]] = []

        def run(command: list[str], **_: object) -> Result:
            seen.append(command)
            if command[:3] == [sys.executable, "-m", "unittest"] and "test_run_ci_quality" in command:
                return Result(returncode=3, stderr="synthetic shard failure\n")
            return Result(returncode=0)

        with mock.patch.object(MODULE.subprocess, "run", side_effect=run):
            result = MODULE.run_quality_checks(ROOT, jobs=4)

        self.assertEqual(result["returncode"], 3)
        self.assertEqual(len(result["checks"]), len(MODULE.quality_commands(ROOT)))
        self.assertEqual(seen[0][-1], "test_ci_reuse_lock_compatibility.py")
        shard_calls = [
            cmd for cmd in seen if cmd[:3] == [sys.executable, "-m", "unittest"] and "discover" not in cmd
        ]
        self.assertEqual(len(shard_calls), 4)
        self.assertIn("synthetic shard failure", result["checks"][-1]["stderr"])
        shards = result["checks"][-1].get("shards", [])
        self.assertEqual(len(shards), 4)
        self.assertEqual(sorted(s["command"] for s in shards), sorted(shard_calls))
        self.assertEqual(sum(1 for s in shards if s["returncode"] == 3), 1)


if __name__ == "__main__":
    unittest.main()
