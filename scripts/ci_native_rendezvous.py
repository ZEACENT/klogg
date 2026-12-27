#!/usr/bin/env python3
"""Wait for verified-identity, same-run native producers without a DAG-wide build barrier."""
from __future__ import annotations

import argparse
from datetime import datetime
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time


POLL_SECONDS = 30
# Producer marker for artifacts built earlier in the job running the rendezvous.
# Capacity-constrained macOS arm64 runners build ADB + iOS + package in one job.
CURRENT_JOB = "(current job)"
IN_JOB_ARTIFACT_ENV = {"adb-helper-": "KLOGG_IN_JOB_ADB_ARTIFACT_ID",
                       "ios-native-": "KLOGG_IN_JOB_IOS_ARTIFACT_ID"}


def identity(environment=None):
    env = os.environ if environment is None else environment
    repository = env.get("GITHUB_REPOSITORY", "")
    sha = env.get("GITHUB_SHA", "")
    if not re.fullmatch(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+", repository):
        raise ValueError("invalid current repository")
    if not re.fullmatch(r"[0-9a-f]{40}", sha):
        raise ValueError("invalid current checkout SHA")
    values = {}
    for key in ("run_id", "run_attempt"):
        value = env.get("GITHUB_" + key.upper(), "")
        if not re.fullmatch(r"[1-9][0-9]*", value):
            raise ValueError("invalid current " + key)
        values[key] = int(value)
    event_name = env.get("GITHUB_EVENT_NAME")
    if event_name not in ("pull_request", "push", "workflow_dispatch"):
        raise ValueError("unsupported native rendezvous event")
    head_sha = sha
    if event_name == "pull_request":
        event = json.loads(Path(env["GITHUB_EVENT_PATH"]).read_text(encoding="utf-8"))
        head_sha = event["pull_request"]["head"]["sha"]
    if not isinstance(head_sha, str) or not re.fullmatch(r"[0-9a-f]{40}", head_sha):
        raise ValueError("invalid current run head SHA")
    return dict(repository=repository, sha=sha, head_sha=head_sha, **values)


def check_run(expected, run):
    if (not isinstance(run, dict) or not isinstance(run.get("repository"), dict)
            or run.get("id") != expected["run_id"]
            or run.get("run_attempt") != expected["run_attempt"]
            or run.get("head_sha") != expected["head_sha"]
            or (run.get("repository") or {}).get("full_name") != expected["repository"]):
        raise ValueError("current run identity changed or mismatched")


def timestamp(value):
    if not isinstance(value, str) or not value.endswith("Z"):
        raise ValueError("missing UTC producer/artifact timestamp")
    return datetime.fromisoformat(value.replace("Z", "+00:00"))


def positive_id(value):
    return type(value) is int and value > 0


def current_job_artifacts(expected, jobs, artifacts, artifact_names, in_job, runner_name):
    """Bind exact in-job upload IDs to the running job on this runner.

    The step outputs name the uploads; the API listing proves they belong to this
    run and were created after the current (in-progress) execution started.
    """
    if not isinstance(runner_name, str) or not runner_name:
        raise ValueError("current runner name is required for in-job native producers")
    current = [job for job in jobs
               if job.get("runner_name") == runner_name and job.get("status") == "in_progress"]
    if len(current) != 1:
        raise ValueError("current native producer job is not uniquely identified")
    job = current[0]
    if (job.get("run_id") != expected["run_id"] or job.get("head_sha") != expected["head_sha"]
            or not positive_id(job.get("id")) or job.get("run_attempt") != expected["run_attempt"]
            or not isinstance(job.get("name"), str) or not job["name"]):
        raise ValueError("current native producer identity mismatch")
    start = timestamp(job.get("started_at"))
    ready = {}
    for artifact_name in artifact_names:
        identifier = (in_job or {}).get(artifact_name)
        if not positive_id(identifier):
            raise ValueError("missing in-job native artifact ID: " + artifact_name)
        matches = [artifact for artifact in artifacts if artifact.get("id") == identifier]
        if len(matches) != 1:
            return None
        artifact = matches[0]
        ancestry = artifact.get("workflow_run")
        if (artifact.get("name") != artifact_name or not isinstance(ancestry, dict)
                or ancestry.get("id") != expected["run_id"]
                or ancestry.get("head_sha") != expected["head_sha"]):
            raise ValueError("in-job native artifact identity mismatch: " + artifact_name)
        if timestamp(artifact.get("created_at")) < start:
            raise ValueError("in-job native artifact predates the current job: " + artifact_name)
        if artifact.get("expired") is not False:
            raise ValueError("native artifact expiry mismatch: " + artifact_name)
        ready[artifact_name] = {"artifact_id": identifier, "producer_id": job["id"],
                                "producer_attempt": expected["run_attempt"],
                                "producer_name": job["name"], "in_job": True}
    return ready


def evaluate(expected, run, jobs, artifacts, producers, *, in_job=None, runner_name=None):
    """Return artifact IDs only after the latest producer execution succeeded.

    A partial rerun can reuse an older successful job. A newer failed or pending
    execution always supersedes it. Artifact timestamps bind an upload to that
    execution because the artifacts API does not expose an uploading job ID.
    Artifacts produced by CURRENT_JOB are bound by their exact upload IDs instead.
    """
    check_run(expected, run)
    if not isinstance(jobs, list) or not isinstance(artifacts, list):
        raise ValueError("malformed native producer listing")
    if not all(isinstance(item, dict) for item in jobs + artifacts):
        raise ValueError("malformed native producer record")
    ready = {}
    waiting = False
    for name, artifact_names in producers.items():
        if name == CURRENT_JOB:
            own = current_job_artifacts(expected, jobs, artifacts, artifact_names, in_job, runner_name)
            if own is None:
                waiting = True
            else:
                ready.update(own)
            continue
        candidates = [job for job in jobs if job.get("name") == name]
        if not candidates:
            waiting = True
            continue
        for job in candidates:
            if (job.get("run_id") != expected["run_id"] or job.get("head_sha") != expected["head_sha"]
                    or not positive_id(job.get("id")) or not positive_id(job.get("run_attempt"))
                    or job["run_attempt"] > expected["run_attempt"]):
                raise ValueError("native producer identity mismatch: " + name)
        attempt = max(job["run_attempt"] for job in candidates)
        latest = [job for job in candidates if job["run_attempt"] == attempt]
        if len(latest) != 1:
            raise ValueError("ambiguous latest native producer: " + name)
        job = latest[0]
        if job.get("status") in ("queued", "waiting", "pending", "requested", "in_progress"):
            waiting = True
            continue
        if job.get("status") != "completed" or job.get("conclusion") != "success":
            raise ValueError(f"native producer {name}: {job.get('status')}/{job.get('conclusion')}")
        start, end = timestamp(job.get("started_at")), timestamp(job.get("completed_at"))
        if end < start:
            raise ValueError("invalid producer interval: " + name)
        for artifact_name in artifact_names:
            matches = [artifact for artifact in artifacts if artifact.get("name") == artifact_name]
            if not matches:
                waiting = True
                continue
            for artifact in matches:
                ancestry = artifact.get("workflow_run")
                if (not positive_id(artifact.get("id")) or not isinstance(ancestry, dict)
                        or ancestry.get("id") != expected["run_id"]
                        or ancestry.get("head_sha") != expected["head_sha"]):
                    raise ValueError("native artifact identity mismatch: " + artifact_name)
            current = [artifact for artifact in matches
                       if start <= timestamp(artifact.get("created_at")) <= end]
            if not current:
                raise ValueError("native artifact is outside latest producer interval: " + artifact_name)
            if len(current) != 1:
                raise ValueError("ambiguous native artifact: " + artifact_name)
            artifact = current[0]
            if artifact.get("expired") is not False:
                raise ValueError("native artifact expiry mismatch: " + artifact_name)
            ready[artifact_name] = {"artifact_id": artifact["id"], "producer_id": job["id"],
                                    "producer_attempt": attempt, "producer_name": name}
    return None if waiting else ready


def profile(platform, architecture):
    if platform == "macOS" and architecture in ("x86_64", "arm64"):
        target = "macos-" + architecture
        gates = ["KLOGG_ADB_HELPER_REQUIRED", "KLOGG_ENABLE_IOS_NATIVE_STACK"]
        artifacts = {"ios-native-" + architecture: "iOS native stack " + architecture}
    elif platform == "Windows" and architecture == "x86_64":
        target = "windows-x86_64"
        gates = ["KLOGG_ADB_HELPER_REQUIRED"]
        artifacts = {}
    else:
        raise ValueError("unsupported native overlap platform/architecture")
    artifacts.update({"adb-helper-" + target: "Source-built ADB helper " + target,
                      "adb-helper-package-support": "Build ADB helper legal assets"})
    if platform == "macOS" and architecture == "arm64":
        # One macos-26 allocation (MacArmPackages) builds both arm64 producers.
        for name in ("adb-helper-" + target, "ios-native-" + architecture):
            artifacts[name] = CURRENT_JOB
    return {"platform": platform, "architecture": architecture, "target": target,
            "gates": gates, "artifacts": artifacts}


def validate_receipt(receipt, expected, architecture, *, platform="macOS"):
    if (not isinstance(receipt, dict) or receipt.get("schema_version") != 1
            or receipt.get("identity") != expected):
        raise ValueError("native rendezvous receipt identity mismatch")
    names = profile(platform, architecture)["artifacts"]
    artifacts = receipt.get("artifacts")
    if not isinstance(artifacts, dict) or set(artifacts) != set(names):
        raise ValueError("native rendezvous receipt artifact names mismatch")
    for name, producer in names.items():
        item = artifacts[name]
        in_job = producer == CURRENT_JOB
        if (not isinstance(item, dict) or item.get("in_job", False) is not in_job
                or not isinstance(item.get("producer_name"), str) or not item["producer_name"]
                or (not in_job and item.get("producer_name") != producer)
                or not positive_id(item.get("artifact_id")) or not positive_id(item.get("producer_id"))
                or not positive_id(item.get("producer_attempt"))
                or item["producer_attempt"] > expected["run_attempt"]):
            raise ValueError("native rendezvous receipt producer mismatch: " + name)


def github_api(path):
    # --paginate --slurp preserves page boundaries; never accept a truncated first page.
    result = subprocess.run(["gh", "api", "--paginate", "--slurp", path],
                            check=True, capture_output=True, text=True, timeout=90)
    pages = json.loads(result.stdout)
    if not isinstance(pages, list) or not pages or not all(isinstance(page, dict) for page in pages):
        raise ValueError("malformed GitHub API pages")
    for key in ("jobs", "artifacts"):
        if key in pages[0]:
            if not all(isinstance(page.get(key), list) for page in pages):
                raise ValueError("malformed paginated " + key)
            items = [item for page in pages for item in page[key]]
            count = pages[0].get("total_count")
            if type(count) is not int or count != len(items):
                raise ValueError("incomplete paginated " + key)
            return {key: items}
    if len(pages) != 1:
        raise ValueError("unexpected paginated run identity")
    return pages[0]


def wait(expected, producers, *, api=github_api, timeout=1800, clock=time.monotonic, sleep=time.sleep,
         in_job=None, runner_name=None):
    if not 1 <= timeout <= 3600:
        raise ValueError("native rendezvous timeout must be 1..3600 seconds")
    prefix = f"repos/{expected['repository']}/actions/runs/{expected['run_id']}"
    deadline = clock() + timeout
    while clock() < deadline:
        try:
            run = api(prefix)
            check_run(expected, run)
            # The attempt snapshot includes inherited producer successes and
            # their original execution intervals. Enumerating every historical
            # attempt grows with reruns and can repeatedly fail server-side.
            jobs = api(prefix + f"/attempts/{expected['run_attempt']}/jobs?per_page=100")["jobs"]
            artifacts = api(prefix + "/artifacts?per_page=100")["artifacts"]
            ready = evaluate(expected, run, jobs, artifacts, producers,
                             in_job=in_job, runner_name=runner_name)
            if ready is not None:
                # Reject a newly started attempt between job and artifact snapshots.
                check_run(expected, api(prefix))
                return ready
            print("Waiting for native producers/artifacts: " + ", ".join(producers), flush=True)
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as error:
            status = re.search(r"\bHTTP\s+([0-9]{3})\b", str(error.stderr or ""))
            detail = f" [HTTP {status[1]}]" if status else ""
            print(f"Native rendezvous API request failed; retrying within deadline: {error}{detail}",
                  file=sys.stderr, flush=True)
        sleep(POLL_SECONDS)
    raise TimeoutError("native producer rendezvous deadline exceeded")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--architecture", choices=("x86_64", "arm64"), required=True)
    parser.add_argument("--platform", choices=("macOS", "Windows"), default="macOS")
    parser.add_argument("--receipt", type=Path, required=True)
    parser.add_argument("--timeout", type=int, default=1800)
    args = parser.parse_args(argv)
    try:
        expected = identity()
        contract = profile(args.platform, args.architecture)
        target = contract["target"]
        producers = {}
        for name, producer in contract["artifacts"].items():
            producers.setdefault(producer, []).append(name)
        in_job = {}
        for name in producers.get(CURRENT_JOB, []):
            variable = next(value for prefix, value in IN_JOB_ARTIFACT_ENV.items() if name.startswith(prefix))
            raw = os.environ.get(variable, "")
            if not re.fullmatch(r"[1-9][0-9]*", raw):
                raise ValueError(f"{variable} must name the exact in-job upload")
            in_job[name] = int(raw)
        ready = wait(expected, producers, timeout=args.timeout, in_job=in_job,
                     runner_name=os.environ.get("RUNNER_NAME"))
        receipt = {"schema_version": 1, "identity": expected, "artifacts": ready}
        args.receipt.parent.mkdir(parents=True, exist_ok=True)
        with args.receipt.open("x", encoding="utf-8") as stream:
            json.dump(receipt, stream, sort_keys=True, indent=2)
            stream.write("\n")
        with open(os.environ["GITHUB_OUTPUT"], "a", encoding="utf-8") as output:
            for key, name in (("adb-artifact-id", "adb-helper-" + target),
                              ("ios-artifact-id", "ios-native-" + args.architecture),
                              ("support-artifact-id", "adb-helper-package-support")):
                if name in ready:
                    output.write(f"{key}={ready[name]['artifact_id']}\n")
        return 0
    except (OSError, ValueError, KeyError, TimeoutError) as error:
        parser.exit(1, f"error: {error}\n")


if __name__ == "__main__":
    raise SystemExit(main())
