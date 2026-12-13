#!/usr/bin/env python3
"""Run the repository's complete fast CI-quality gate through one entry point."""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
import pathlib
import subprocess
import sys
import time
from typing import Any


def quality_commands(root: pathlib.Path) -> list[list[str]]:
    del root
    return [
        # Reject stale authenticated environment policy before the slower lint suite.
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
    ]


def default_jobs() -> int:
    # Cap at 4 workers (matching GitHub's 4-core ubuntu-24.04 runner) to maximize
    # parallelism without starving subprocess-heavy tests on local laptops.
    return min(4, max(1, os.cpu_count() or 1))


def discover_script_test_modules(root: pathlib.Path) -> list[tuple[str, int]]:
    tests_dir = root / "tests" / "scripts"
    modules: list[tuple[str, int]] = []
    for candidate in sorted(tests_dir.glob("test_*.py")):
        if candidate.is_file():
            modules.append((candidate.stem, candidate.stat().st_size))
    return modules


def partition_test_modules(
    modules: list[tuple[str, int]], shards: int
) -> list[list[str]]:
    if not modules:
        return []
    count = max(1, min(shards, len(modules)))
    buckets: list[list[str]] = [[] for _ in range(count)]
    weights = [0] * count
    # Longest-processing-time (file-size proxy) assignment keeps large contract
    # suites in separate workers instead of stacking them on one shard.
    for name, size in sorted(modules, key=lambda item: (-item[1], item[0])):
        target = min(range(count), key=lambda idx: (weights[idx], len(buckets[idx]), idx))
        buckets[target].append(name)
        weights[target] += max(1, size)
    return [sorted(bucket) for bucket in buckets if bucket]


def repository_identity(root: pathlib.Path) -> tuple[str, bool]:
    commit = subprocess.run(
        ["git", "rev-parse", "HEAD"],
        cwd=root,
        text=True,
        capture_output=True,
        check=True,
    ).stdout.strip()
    status = subprocess.run(
        ["git", "status", "--porcelain"],
        cwd=root,
        text=True,
        capture_output=True,
        check=True,
    ).stdout
    return commit, bool(status.strip())


def _run_command(
    root: pathlib.Path,
    command: list[str],
    *,
    env: dict[str, str] | None = None,
) -> dict[str, Any]:
    started = time.monotonic()
    kwargs: dict[str, Any] = {
        "cwd": root,
        "text": True,
        "capture_output": True,
        "check": False,
    }
    if env is not None:
        kwargs["env"] = env
    completed = subprocess.run(command, **kwargs)
    duration = time.monotonic() - started
    return {
        "command": command,
        "durationSeconds": round(duration, 3),
        "returncode": completed.returncode,
        "stdout": completed.stdout,
        "stderr": completed.stderr,
    }


def _run_sharded_unittest_discovery(
    root: pathlib.Path,
    command: list[str],
    jobs: int,
) -> dict[str, Any]:
    modules = discover_script_test_modules(root)
    shards = partition_test_modules(modules, jobs)
    if len(shards) <= 1:
        return _run_command(root, command)

    tests_dir = str(root / "tests" / "scripts")
    env = os.environ.copy()
    existing = env.get("PYTHONPATH", "")
    env["PYTHONPATH"] = (
        f"{tests_dir}{os.pathsep}{existing}" if existing else tests_dir
    )

    started = time.monotonic()
    shard_commands = [
        [sys.executable, "-m", "unittest", *shard] for shard in shards
    ]
    with ThreadPoolExecutor(max_workers=len(shard_commands)) as executor:
        futures = [
            executor.submit(_run_command, root, shard_cmd, env=env)
            for shard_cmd in shard_commands
        ]
        results = [future.result() for future in futures]
    duration = time.monotonic() - started

    returncode = 0
    stdout_parts: list[str] = []
    stderr_parts: list[str] = []
    shard_receipts: list[dict[str, Any]] = []
    for index, result in enumerate(results, 1):
        shard_receipts.append(
            {
                "shard": index,
                "command": result["command"],
                "durationSeconds": result["durationSeconds"],
                "returncode": int(result["returncode"]),
            }
        )
        if result["returncode"] != 0 and returncode == 0:
            returncode = int(result["returncode"])
        if result["stdout"]:
            stdout_parts.append(result["stdout"])
        if result["stderr"]:
            prefix = (
                f"[shard {index}/{len(results)}: {' '.join(result['command'])}]\n"
                if result["returncode"] != 0
                else ""
            )
            stderr_parts.append(prefix + result["stderr"])
    return {
        "command": command,
        "shards": shard_receipts,
        "durationSeconds": round(duration, 3),
        "returncode": returncode,
        "stdout": "".join(stdout_parts),
        "stderr": "".join(stderr_parts),
    }


def run_quality_checks(root: pathlib.Path, *, jobs: int = 1) -> dict[str, Any]:
    commands = quality_commands(root)
    if jobs <= 1:
        checks: list[dict[str, Any]] = []
        returncode = 0
        for command in commands:
            result = _run_command(root, command)
            checks.append(result)
            if result["returncode"] != 0:
                returncode = int(result["returncode"])
                break
        return {"returncode": returncode, "checks": checks}

    # Step 0: fail-fast environment reuse compatibility preflight.
    checks = [_run_command(root, commands[0])]
    if checks[0]["returncode"] != 0:
        return {"returncode": int(checks[0]["returncode"]), "checks": checks}

    # Steps 1..N-2: run independent read-only lint scripts in parallel, preserving order.
    lint_commands = commands[1:-1]
    if lint_commands:
        with ThreadPoolExecutor(max_workers=min(jobs, len(lint_commands))) as executor:
            futures = [
                executor.submit(_run_command, root, command)
                for command in lint_commands
            ]
            lint_results = [future.result() for future in futures]
        checks.extend(lint_results)
        for result in lint_results:
            if result["returncode"] != 0:
                return {"returncode": int(result["returncode"]), "checks": checks}

    # Final step: shard tests/scripts unittest discovery across parallel workers.
    discovery = _run_sharded_unittest_discovery(root, commands[-1], jobs)
    checks.append(discovery)
    return {"returncode": int(discovery["returncode"]), "checks": checks}


def render_human(payload: dict[str, Any]) -> None:
    print(f"CI quality base: {payload['commit']} (dirty={str(payload['dirty']).lower()})")
    for check in payload["checks"]:
        command = " ".join(check["command"])
        print(f"\n==> {command}")
        for shard in check.get("shards", []):
            shard_cmd = " ".join(shard["command"])
            print(
                f"  [shard {shard['shard']}] exit {shard['returncode']} "
                f"in {shard['durationSeconds']:.3f}s: {shard_cmd}"
            )
        if check["stdout"]:
            print(check["stdout"], end="" if check["stdout"].endswith("\n") else "\n")
        if check["stderr"]:
            print(
                check["stderr"],
                end="" if check["stderr"].endswith("\n") else "\n",
                file=sys.stderr,
            )
        print(
            f"<== exit {check['returncode']} in {check['durationSeconds']:.3f}s"
        )
    if payload["returncode"] == 0:
        print("\nCI quality checks passed.")
    else:
        print("\nCI quality checks failed; remaining commands were not run.", file=sys.stderr)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--json", action="store_true", help="Emit a JSON result receipt.")
    parser.add_argument(
        "--jobs",
        "-j",
        type=int,
        default=0,
        help="Parallel worker count (0 = auto based on CPU count, 1 = serial).",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    jobs = default_jobs() if args.jobs <= 0 else args.jobs
    root = pathlib.Path(__file__).resolve().parents[1]
    commit, dirty = repository_identity(root)
    result = run_quality_checks(root, jobs=jobs)
    payload = {"commit": commit, "dirty": dirty, **result}
    if args.json:
        print(json.dumps(payload, indent=2))
    else:
        render_human(payload)
    return int(result["returncode"])


if __name__ == "__main__":
    raise SystemExit(main())
