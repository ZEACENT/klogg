"""Fail-closed contract for native-core candidate production in CI Build."""

from __future__ import annotations

import importlib.util
import json
import os
import pathlib
import re
import subprocess
import tempfile
import textwrap
import unittest

from test_ci_environment_workflow import event_expression


ROOT = pathlib.Path(__file__).parents[2]
SPEC = importlib.util.spec_from_file_location("lint_ci_quality", ROOT / "scripts/lint_ci_quality.py")
LINT = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(LINT)
WORKFLOW = ROOT / ".github/workflows/ci-build.yml"
UPLOAD = "actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a"
CONDITION = "${{ github.event_name == 'workflow_dispatch' && (inputs.dependency-mode == 'qualify' || inputs.dependency-mode == 'publish') }}"
NATIVE_BUILDER_IF = "${{ ((github.event_name != 'workflow_dispatch' || (inputs.environment-mode == 'off' && inputs.dependency-mode == 'off')) || (github.event_name == 'workflow_dispatch' && (inputs.dependency-mode == 'qualify' || inputs.dependency-mode == 'publish'))) && !contains(github.event.head_commit.message, '[skip ci]') }}"
NATIVE_ONLY_IF = "${{ (github.event_name == 'workflow_dispatch' && (inputs.dependency-mode == 'qualify' || inputs.dependency-mode == 'publish')) && !contains(github.event.head_commit.message, '[skip ci]') }}"
# Explicit dependency builder jobs: six real jobs covering seven catalog targets.
# Capacity-constrained macOS arm64 runners build both arm64 targets in one
# dependency-mode-only job with namespaced outputs (`adb_*`, `ios_*`); ordinary
# runs fold both into MacArmPackages.
BUILDER_JOBS = {
    "BuildAdbLinuxX64": ("ubuntu-24.04", NATIVE_BUILDER_IF, (("adb-linux-x86_64", "adb", ""),)),
    "BuildAdbLinuxArm64": ("ubuntu-24.04-arm", NATIVE_BUILDER_IF, (("adb-linux-arm64", "adb", ""),)),
    "BuildAdbWindowsX64": ("windows-2022", NATIVE_BUILDER_IF, (("adb-windows-x86_64", "adb", ""),)),
    "BuildAdbMacX64": ("macos-26-intel", NATIVE_BUILDER_IF, (("adb-macos-x86_64", "adb", ""),)),
    "BuildIosNativeX64": ("macos-26-intel", NATIVE_BUILDER_IF, (("ios-x86_64", "ios", ""),)),
    "BuildNativeMacArm64": ("macos-26", NATIVE_ONLY_IF, (
        ("adb-macos-arm64", "adb", "adb_"),
        ("ios-arm64", "ios", "ios_"),
    )),
}


def candidate_issues(text: str) -> list[str]:
    """Inspect resolved anchors, direct job outputs, and exact candidate boundaries."""
    issues = []
    blocks = LINT.workflow_job_blocks(text)
    try:
        steps = LINT.workflow_job_steps(text)
    except ValueError as error:
        return [str(error)]
    catalog = json.loads((ROOT / "ci/dependencies/catalog.json").read_text())["targets"]
    expected_targets = {target for _, _, slots in BUILDER_JOBS.values() for target, _, _ in slots}
    if set(catalog) != expected_targets:
        issues.append("catalog target set differs from seven explicit builder targets")
    for job, (runner, expected_if, slots) in BUILDER_JOBS.items():
        block = blocks.get(job, [])
        job_steps = [LINT.workflow_step_fields(step) for step in steps.get(job, [])]
        failure = lambda reason, job=job: issues.append(f"{job}: {reason}")
        if LINT.workflow_job_direct_value(block, "runs-on") != runner:
            failure("runner mismatch")
        if LINT.workflow_job_direct_value(block, "if") != expected_if:
            failure("ordinary and isolated native dispatch projections changed")
        expected_outputs = {}
        for _target_id, family, output_prefix in slots:
            candidate_step_id = "candidate" if family == "adb" else "ios_candidate"
            upload_step_id = "upload_candidate" if family == "adb" else "ios_upload_candidate"
            full_step_id = "upload_full" if family == "adb" else "resolve_full_artifact"
            expected_outputs.update({
                f"{output_prefix}artifact_id": f"${{{{ steps.{upload_step_id}.outputs.artifact-id }}}}",
                f"{output_prefix}candidate_sha256": f"${{{{ steps.{candidate_step_id}.outputs.candidate-sha256 }}}}",
                f"{output_prefix}archive_sha256": f"${{{{ steps.{candidate_step_id}.outputs.archive-sha256 }}}}",
                f"{output_prefix}full_artifact_id": f"${{{{ steps.{full_step_id}.outputs.artifact-id }}}}",
            })
        mapping = LINT.workflow_mapping_block(block, "outputs", 4)
        if mapping is None or {key: value for key, (value, _) in mapping.items()} != expected_outputs:
            failure("missing or substituted immutable job outputs")
        env_mapping = LINT.workflow_mapping_block(block, "env", 4)
        env = {} if env_mapping is None else {key: value for key, (value, _) in env_mapping.items()}
        for target_id, family, _output_prefix in slots:
            candidate_step_id = "candidate" if family == "adb" else "ios_candidate"
            upload_step_id = "upload_candidate" if family == "adb" else "ios_upload_candidate"
            candidate_dir_name = "native-core-candidate" if family == "adb" else "native-core-candidate-ios"
            generated = [(index, fields) for index, (fields, _) in enumerate(job_steps)
                         if fields.get("id") == candidate_step_id]
            uploaded = [(index, fields, children.get("with", {})) for index, (fields, children) in enumerate(job_steps)
                        if fields.get("id") == upload_step_id]
            if len(generated) != 1 or len(uploaded) != 1:
                failure(f"{target_id}: exactly one generator and upload required")
                continue
            index, generate = generated[0]
            upload_index, upload, options = uploaded[0]
            prefix = "adb-helper" if family == "adb" else "ios-native"
            target_expression = "adb-${KLOGG_ADB_HELPER_TARGET}" if family == "adb" else "ios-${KLOGG_IOS_ARCHITECTURE}"
            archive_expression = (f"{prefix}-${{KLOGG_ADB_HELPER_TARGET}}.tar.gz" if family == "adb"
                                  else f"{prefix}-${{KLOGG_IOS_ARCHITECTURE}}.tar.gz")
            input_root = "$RUNNER_TEMP/adb-helper-artifact" if family == "adb" else "$RUNNER_TEMP/ios-native-stack"
            source_root = "$RUNNER_TEMP/adb-helper-package-support" if family == "adb" else "$RUNNER_TEMP/ios-native-stack"
            script = generate.get("run", "")
            commands = LINT.environment_shell_commands(steps[job][index])
            expected_command = [
                "python3", "scripts/ci_dependency_producer.py",
                "--target-id", target_expression, "--artifact-root", input_root,
                "--source-assets-root", source_root,
                "--archive", f"$candidate_dir/{archive_expression}",
                "--candidate-receipt", "$candidate_dir/candidate.json",
            ]
            required = (
                "set -euo pipefail",
                f'candidate_dir="$RUNNER_TEMP/{candidate_dir_name}"',
                "python3 scripts/ci_dependency_producer.py",
                f'--target-id "{target_expression}"', f'--artifact-root "{input_root}"',
                f'--source-assets-root "{source_root}"',
                f'--archive "$candidate_dir/{archive_expression}"',
                '--candidate-receipt "$candidate_dir/candidate.json"',
                'mkdir -p "$candidate_dir"', 'hashlib.sha256(',
                'print(f"candidate-sha256={hashlib.sha256(receipt.read_bytes()).hexdigest()}")',
                'print(f"archive-sha256={hashlib.sha256(archive.read_bytes()).hexdigest()}")',
                'GITHUB_OUTPUT',
            )
            if (generate.get("name") != "Produce offline native-core candidate"
                    or generate.get("if") != CONDITION or generate.get("shell") != "bash"
                    or generate.get("continue-on-error") not in (None, "false")
                    or any(marker not in script for marker in required)
                    or commands.count(expected_command) != 1
                    or re.search(r"(?m)^\s*#.*ci_dependency_producer.py", script)):
                failure(f"{target_id}: candidate generator must run offline with exact target and legal roots")
            expected_archive = catalog[target_id]["archive_name"]
            if f"{prefix}-{target_id.split('-', 1)[1]}.tar.gz" != expected_archive:
                failure(f"{target_id}: catalog archive mismatch")
            target_var = "KLOGG_ADB_HELPER_TARGET" if family == "adb" else "KLOGG_IOS_ARCHITECTURE"
            if env.get(target_var) != target_id.split("-", 1)[1]:
                failure(f"{target_id}: job target differs from catalog")
            github_target = f"${{{{ env.{target_var} }}}}"
            if (upload_index <= index or upload.get("if") != CONDITION or upload.get("uses") != UPLOAD
                    or upload.get("continue-on-error") not in (None, "false")
                    or options != {
                        "name": f"native-core-candidate-{family}-{github_target}-${{{{ github.run_id }}}}-${{{{ github.run_attempt }}}}",
                        "path": (f"${{{{ runner.temp }}}}/{candidate_dir_name}/{prefix}-{github_target}.tar.gz\n"
                                 f"${{{{ runner.temp }}}}/{candidate_dir_name}/candidate.json"),
                        "if-no-files-found": "error", "compression-level": "0",
                    }):
                failure(f"{target_id}: candidate upload must contain only two exact same-attempt files")
            required_prior = ("./.github/actions/build-adb-helper",) if family == "adb" else ()
            prior_steps = [fields for fields, _ in job_steps[:index]]
            if family == "adb":
                if not any(fields.get("uses") in required_prior for fields in prior_steps):
                    failure("ADB full smoke/legal verification must precede candidate")
                if not any(fields.get("name") == "Package ADB helper without losing file modes" for fields in prior_steps):
                    failure("legacy ADB full archive must precede candidate")
            elif not any(fields.get("name") == "Bind iOS native artifact with SHA256SUMS" for fields in prior_steps):
                failure("iOS full build/legal verification must precede candidate")
            expected_full_upload_id = "upload_full" if family == "adb" else "upload_ios_stack"
            if not any(fields.get("uses") == UPLOAD and fields.get("if") is None
                       and fields.get("id") == expected_full_upload_id for fields in prior_steps):
                failure(f"{target_id}: existing full artifact upload must precede candidate")
    return issues


ATTEST = "actions/attest-build-provenance@4d101475d8b20a2381f78447822ac1eab6504dd8"
NON_PR = "${{ github.event_name != 'pull_request' }}"


def _check_full_artifact_family(
    job: str, steps: list[tuple[dict[str, str], dict[str, dict[str, str]]]], family: str, issues: list[str]
) -> int | None:
    expected_name = "adb-helper-${{ env.KLOGG_ADB_HELPER_TARGET }}" if family == "adb" else "${{ env.KLOGG_IOS_ARTIFACT }}"
    expected_archive = ("${{ runner.temp }}/adb-helper-${{ env.KLOGG_ADB_HELPER_TARGET }}.tar.gz"
                        if family == "adb" else "${{ runner.temp }}/${{ env.KLOGG_IOS_ARTIFACT }}.tar.gz")
    def match(name):
        return [(index, field, children) for index, (field, children) in enumerate(steps)
                if field.get("name") == name]
    uploads = [(index, field, child) for index, (field, child) in enumerate(steps)
               if field.get("id") == ("upload_full" if family == "adb" else "upload_ios_stack")]
    candidates = [(index, field, child) for index, (field, child) in enumerate(steps)
                  if field.get("id") == ("candidate" if family == "adb" else "ios_candidate")]
    archive_steps = match("Package ADB helper without losing file modes" if family == "adb"
                          else "Bind iOS native artifact with SHA256SUMS")
    original_attests = match("Attest target-bound ADB helper build provenance" if family == "adb"
                             else "Attest target-bound iOS native stack provenance")
    signed_tars = match("Attest exact full native tar provenance" if family == "adb"
                        else "Attest exact full iOS native tar provenance")
    if not all(len(group) == 1 for group in (uploads, candidates, archive_steps, original_attests, signed_tars)):
        issues.append(f"{job}/{family}: missing unique full upload, SHA signing, tar signing, or candidate")
        return None
    upload_index, upload, upload_child = uploads[0]
    attest_index, attest, attest_child = signed_tars[0]
    sha_index, sha_attest, sha_child = original_attests[0]
    if not (archive_steps[0][0] < upload_index < sha_index < attest_index < candidates[0][0]):
        issues.append(f"{job}/{family}: tar signing must follow packaging/full upload/SHA signing and precede candidate")
    if (upload.get("uses") != UPLOAD or upload_child.get("with") != {
            "name": expected_name, "path": expected_archive, "if-no-files-found": "error",
    } or upload.get("if") is not None or
            upload.get("continue-on-error") != (None if family == "adb" else "true")):
        issues.append(f"{job}/{family}: full artifact upload path or failure semantics changed")
    expected_sha = ("${{ runner.temp }}/adb-helper-artifact/SHA256SUMS" if family == "adb"
                    else "${{ runner.temp }}/ios-native-stack/SHA256SUMS")
    if (sha_attest.get("uses") != ATTEST or sha_attest.get("if") != NON_PR
            or sha_child.get("with") != {"subject-path": expected_sha}):
        issues.append(f"{job}/{family}: prior SHA256SUMS attestation must be preserved")
    if (attest.get("uses") != ATTEST or attest.get("if") != NON_PR
            or attest.get("continue-on-error") not in (None, "false")
            or attest_child.get("with") != {"subject-path": expected_archive}):
        issues.append(f"{job}/{family}: exact full tar bytes must be signed on non-PR events")
    if family == "ios":
        retries = [(index, field, child) for index, (field, child) in enumerate(steps)
                   if field.get("id") == "retry_ios_stack"]
        resolves = [(index, field, child) for index, (field, child) in enumerate(steps)
                    if field.get("id") == "resolve_full_artifact"]
        if len(retries) != 1 or len(resolves) != 1:
            issues.append(f"{job}/{family}: iOS retry and effective ID resolution must be explicit")
            return attest_index
        retry_index, retry, retry_child = retries[0]
        resolve_index, resolve, resolve_child = resolves[0]
        if not upload_index < retry_index < resolve_index < attest_index:
            issues.append(f"{job}/{family}: iOS effective ID must be resolved after original/retry uploads")
        if (retry.get("uses") != UPLOAD or retry.get("if") != "${{ steps.upload_ios_stack.outcome == 'failure' }}"
                or retry_child.get("with") != {
                    "name": expected_name, "path": expected_archive,
                    "if-no-files-found": "error", "overwrite": "true",
                }):
            issues.append(f"{job}/{family}: original iOS retry must remain fail-closed")
        required_env = {
            "KLOGG_PRIMARY_OUTCOME": "${{ steps.upload_ios_stack.outcome }}",
            "KLOGG_PRIMARY_ID": "${{ steps.upload_ios_stack.outputs.artifact-id }}",
            "KLOGG_RETRY_OUTCOME": "${{ steps.retry_ios_stack.outcome }}",
            "KLOGG_RETRY_ID": "${{ steps.retry_ios_stack.outputs.artifact-id }}",
        }
        if (resolve.get("if") != "${{ always() && (steps.upload_ios_stack.outcome == 'success' || steps.upload_ios_stack.outcome == 'failure') }}"
                or resolve.get("shell") != "bash" or resolve.get("continue-on-error") not in (None, "false")
                or resolve_child.get("env") != required_env):
            issues.append(f"{job}/{family}: effective iOS ID must bind both actual upload outcomes")
    return attest_index


def full_artifact_issues(text: str) -> list[str]:
    """Original transport identity and signed tar bytes must precede candidates."""
    blocks = LINT.workflow_job_blocks(text)
    try:
        jobs = LINT.workflow_job_steps(text)
    except ValueError as error:
        return [str(error)]
    issues = []
    for job, (_, _, slots) in BUILDER_JOBS.items():
        block = blocks.get(job, [])
        steps = [LINT.workflow_step_fields(step) for step in jobs.get(job, [])]
        mapping = LINT.workflow_mapping_block(block, "outputs", 4)
        outputs = {} if mapping is None else {key: value for key, (value, _) in mapping.items()}
        expected_keys = set()
        for _target_id, family, output_prefix in slots:
            expected_full_id = ("${{ steps.upload_full.outputs.artifact-id }}" if family == "adb"
                                else "${{ steps.resolve_full_artifact.outputs.artifact-id }}")
            expected_keys.update(
                f"{output_prefix}{field}"
                for field in ("artifact_id", "candidate_sha256", "archive_sha256", "full_artifact_id")
            )
            if outputs.get(f"{output_prefix}full_artifact_id") != expected_full_id:
                issues.append(f"{job}/{family}: original full artifact ID must be independent of candidate")
        if set(outputs) != expected_keys:
            issues.append(job + ": original full artifact IDs and output keys must match exact target slots")
        for _target_id, family, _output_prefix in slots:
            _check_full_artifact_family(job, steps, family, issues)
    mac_arm_steps = [LINT.workflow_step_fields(step) for step in jobs.get("MacArmPackages", [])]
    adb_attest = _check_full_artifact_family("MacArmPackages", mac_arm_steps, "adb", issues)
    ios_attest = _check_full_artifact_family("MacArmPackages", mac_arm_steps, "ios", issues)
    handoffs = [(index, field, child) for index, (field, child) in enumerate(mac_arm_steps)
                if field.get("name") == "Hand off in-job native artifacts and release scratch space"]
    if len(handoffs) != 1:
        issues.append("MacArmPackages: missing unique in-job native handoff step")
    else:
        handoff_index, handoff, handoff_child = handoffs[0]
        if (handoff.get("shell") != "bash" or handoff.get("continue-on-error") not in (None, "false")
                or handoff_child.get("env") != {
                    "KLOGG_ADB_FULL_ARTIFACT_ID": "${{ steps.upload_full.outputs.artifact-id }}",
                    "KLOGG_IOS_FULL_ARTIFACT_ID": "${{ steps.resolve_full_artifact.outputs.artifact-id }}",
                }
                or (adb_attest is not None and handoff_index <= adb_attest)
                or (ios_attest is not None and handoff_index <= ios_attest)):
            issues.append("MacArmPackages: in-job handoff must follow both tar attestations with exact full IDs")
    return issues


class CandidateWorkflowTest(unittest.TestCase):
    def test_original_full_archives_have_independent_ids_and_non_pr_byte_attestations(self):
        self.assertEqual(full_artifact_issues(WORKFLOW.read_text()), [])

    def test_full_archive_attestation_and_id_mutations_fail_closed(self):
        workflow = WORKFLOW.read_text()
        mutations = {
            "forged ADB ID": ("steps.upload_full.outputs.artifact-id", "steps.upload_candidate.outputs.artifact-id"),
            "wrong signed tar": ("subject-path: ${{ runner.temp }}/adb-helper-${{ env.KLOGG_ADB_HELPER_TARGET }}.tar.gz",
                                 "subject-path: ${{ runner.temp }}/adb-helper-artifact/SHA256SUMS"),
            "PR signing leak": ("        name: Attest exact full native tar provenance\n        if: " + NON_PR,
                                "        name: Attest exact full native tar provenance\n        if: ${{ github.event_name != 'push' }}"),
            "iOS PR signing leak": ("        name: Attest exact full iOS native tar provenance\n        if: " + NON_PR,
                                    "        name: Attest exact full iOS native tar provenance\n        if: ${{ github.event_name != 'push' }}"),
            "forgotten retry ID": ("        id: retry_ios_stack\n", "        # id: retry_ios_stack\n"),
            "untrusted outcome": ("${{ steps.retry_ios_stack.outcome }}", "${{ steps.upload_candidate.outcome }}"),
            "untrusted retry ID": ("${{ steps.retry_ios_stack.outputs.artifact-id }}", "${{ steps.upload_candidate.outputs.artifact-id }}"),
            "no failed branch": ("KLOGG_RETRY_OUTCOME: ${{ steps.retry_ios_stack.outcome }}", "KLOGG_RETRY_OUTCOME: success"),
            "unsigned iOS bytes": ("subject-path: ${{ runner.temp }}/${{ env.KLOGG_IOS_ARTIFACT }}.tar.gz",
                                   "subject-path: ${{ runner.temp }}/ios-native-stack/SHA256SUMS"),
            "changed original iOS upload": ("        id: upload_ios_stack\n        continue-on-error: true",
                                            "        id: upload_ios_stack\n        continue-on-error: false"),
            "forged shared arm64 iOS ID": ("ios_full_artifact_id: ${{ steps.resolve_full_artifact.outputs.artifact-id }}",
                                           "ios_full_artifact_id: ${{ steps.upload_full.outputs.artifact-id }}"),
            "forged in-job handoff ID": ("KLOGG_IOS_FULL_ARTIFACT_ID: ${{ steps.resolve_full_artifact.outputs.artifact-id }}",
                                         "KLOGG_IOS_FULL_ARTIFACT_ID: ${{ steps.upload_full.outputs.artifact-id }}"),
        }
        for name, (old, new) in mutations.items():
            with self.subTest(name=name):
                self.assertIn(old, workflow)
                self.assertTrue(full_artifact_issues(workflow.replace(old, new, 1)), name)

    def test_ios_effective_id_requires_successful_actual_upload_branch(self):
        text = WORKFLOW.read_text()
        all_steps = LINT.workflow_job_steps(text)
        steps = all_steps["BuildIosNativeX64"]
        resolver = [LINT.workflow_step_fields(step)[0] for step in steps
                    if LINT.workflow_step_fields(step)[0].get("id") == "resolve_full_artifact"]
        self.assertEqual(len(resolver), 1)
        script = resolver[0].get("run", "")
        for shared_job in ("BuildNativeMacArm64", "MacArmPackages"):
            shared_resolvers = [LINT.workflow_step_fields(step)[0] for step in all_steps[shared_job]
                                if LINT.workflow_step_fields(step)[0].get("id") == "resolve_full_artifact"]
            self.assertEqual(shared_resolvers, resolver, shared_job)
        for primary, primary_id, retry, retry_id, chosen in (
                ("success", "123", "skipped", "", "123"),
                ("failure", "", "success", "456", "456"),
                ("failure", "", "failure", "", None),
                ("failure", "", "skipped", "", None),
                ("success", "", "skipped", "", None),
                ("failure", "", "success", "invalid", None),
                ("success", "000", "skipped", "", None),
                ("success", "123", "success", "456", None),
                ("failure", "123", "success", "456", None),
                ("success", "123", "skipped", "456", None)):
            with self.subTest(primary=primary, primary_id=primary_id, retry=retry, retry_id=retry_id):
                with tempfile.TemporaryDirectory() as directory:
                    output = pathlib.Path(directory) / "github-output"
                    env = {**os.environ, "GITHUB_OUTPUT": str(output),
                           "KLOGG_PRIMARY_OUTCOME": primary, "KLOGG_PRIMARY_ID": primary_id,
                           "KLOGG_RETRY_OUTCOME": retry, "KLOGG_RETRY_ID": retry_id}
                    result = subprocess.run(["bash", "-c", script], env=env,
                                            capture_output=True, text=True, timeout=10)
                    if chosen is None:
                        self.assertNotEqual(result.returncode, 0)
                        self.assertFalse(output.exists(), result.stdout + result.stderr)
                    else:
                        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                        self.assertEqual(output.read_text(), "artifact-id=" + chosen + "\n")

    def test_real_six_builders_expose_seven_immutable_binary_candidates(self):
        self.assertEqual(candidate_issues(WORKFLOW.read_text()), [])

    def test_real_workflow_mutations_fail_closed(self):
        original = WORKFLOW.read_text()
        mutations = {
            "missing generator": ("        name: Produce offline native-core candidate", "        name: Not a candidate"),
            "PR leak": ("        if: " + CONDITION, "        if: ${{ github.event_name != 'push' }}"),
            "wrong legal root": ('--source-assets-root "$RUNNER_TEMP/adb-helper-package-support"', '--source-assets-root "$RUNNER_TEMP/adb-helper-artifact"'),
            "full closure upload": ("${{ runner.temp }}/native-core-candidate/candidate.json", "${{ runner.temp }}/adb-helper-artifact"),
            "wrong target": ('--target-id "adb-${KLOGG_ADB_HELPER_TARGET}"', '--target-id "adb-linux-x86_64"'),
            "unreviewed upload": ("        id: upload_candidate\n        if: " + CONDITION + "\n        uses: " + UPLOAD,
                                  "        id: upload_candidate\n        if: " + CONDITION + "\n        uses: actions/upload-artifact@" + "f" * 40),
            "wrong runner": ("    runs-on: ubuntu-24.04-arm\n", "    runs-on: ubuntu-24.04\n"),
            "missing hash": ("candidate-sha256=", "unbound-candidate-sha256="),
            "wrong output": ("steps.upload_candidate.outputs.artifact-id", "steps.upload_ios_stack.outputs.artifact-id"),
            "no-op comment": ("python3 scripts/ci_dependency_producer.py", "# python3 scripts/ci_dependency_producer.py"),
            "string spoof": ("          python3 scripts/ci_dependency_producer.py \\\n", "          printf '%s\\n' 'python3 scripts/ci_dependency_producer.py' \\\n"),
            "malformed candidate step": ("        id: candidate\n", "        id: candidate\n        id: fake_candidate\n"),
            "extra uploaded closure": ("${{ runner.temp }}/native-core-candidate/candidate.json\n", "${{ runner.temp }}/native-core-candidate/candidate.json\n            ${{ runner.temp }}/ios-native-stack\n"),
            "colliding iOS candidate dir": ('candidate_dir="$RUNNER_TEMP/native-core-candidate-ios"', 'candidate_dir="$RUNNER_TEMP/native-core-candidate"'),
            "shared arm64 ordinary leak": ("    if: " + NATIVE_ONLY_IF, "    if: " + NATIVE_BUILDER_IF),
            "swapped arm64 outputs": ("ios_artifact_id: ${{ steps.ios_upload_candidate.outputs.artifact-id }}", "ios_artifact_id: ${{ steps.upload_candidate.outputs.artifact-id }}"),
        }
        for label, (before, after) in mutations.items():
            with self.subTest(label=label):
                self.assertIn(before, original)
                self.assertTrue(candidate_issues(original.replace(before, after, 1)), label)

    def test_only_explicit_dispatch_candidate_modes_match(self):
        self.assertTrue(CONDITION.startswith("${{ ") and CONDITION.endswith(" }}"))
        expression = CONDITION[4:-3]
        for event, mode in (("push", "off"), ("pull_request", "off"),
                            ("workflow_dispatch", "off"), ("workflow_dispatch", "qualify"),
                            ("workflow_dispatch", "publish")):
            with self.subTest(event=event, mode=mode):
                projected = expression.replace("github.event_name", repr(event)).replace("inputs.dependency-mode", repr(mode))
                projected = projected.replace("&&", " and ").replace("||", " or ")
                self.assertEqual(eval(projected, {"__builtins__": {}}, {}),
                                 event == "workflow_dispatch" and mode in {"qualify", "publish"})


class DependencyQualificationWorkflowTest(unittest.TestCase):
    CHILD = ROOT / ".github/workflows/ci-dependencies.yml"
    ROOT_JOBS = ("SaveVersion", "PrefetchAdbHelperSources", "PrefetchIosNativeSources")
    NATIVE_ONLY_JOBS = ("BuildNativeMacArm64",)
    NATIVE_JOBS = (*ROOT_JOBS, "BuildAdbHelperLegalAssets", *BUILDER_JOBS)
    MACOS_NATIVE_JOBS = (
        ("BuildAdbMacX64", ("adb",), True, True),
        ("BuildIosNativeX64", ("ios",), True, True),
        ("BuildNativeMacArm64", ("adb", "ios"), False, True),
        ("MacArmPackages", ("adb", "ios", "mac"), True, False),
    )

    def test_optional_preflight_succeeds_as_noop_without_skipping_ordinary_descendants(self):
        workflow = WORKFLOW.read_text()
        block = LINT.workflow_job_blocks(workflow)["DependencyModePreflight"]
        steps = [LINT.workflow_step_fields(step)[0]
                 for step in LINT.workflow_job_steps(workflow)["DependencyModePreflight"]]
        active = "${{ github.event_name == 'workflow_dispatch' && inputs.dependency-mode != 'off' }}"
        inactive = "${{ github.event_name != 'workflow_dispatch' || inputs.dependency-mode == 'off' }}"
        self.assertIsNone(LINT.workflow_job_direct_value(block, "if"))
        inactive_step = next(step for step in steps
                             if step.get("name") == "Inactive native dependency preflight")
        checkout = next(step for step in steps if step.get("uses", "").startswith("actions/checkout@"))
        validation = next(step for step in steps
                          if step.get("name") == "Validate isolated dependency mode and exact source")
        self.assertEqual(inactive_step.get("if"), inactive)
        self.assertEqual(inactive_step.get("run"), ":")
        self.assertEqual(checkout.get("if"), active)
        self.assertEqual(validation.get("if"), active)
        self.assertLess(steps.index(inactive_step), steps.index(checkout))
        self.assertLess(steps.index(checkout), steps.index(validation))
        for event, mode in (("pull_request", "off"), ("push", "off"),
                            ("workflow_dispatch", "off"),
                            ("workflow_dispatch", "qualify"),
                            ("workflow_dispatch", "publish"),
                            ("workflow_dispatch", "invalid")):
            with self.subTest(event=event, mode=mode):
                for condition, expected in (
                        (inactive_step["if"], event != "workflow_dispatch" or mode == "off"),
                        (checkout["if"], event == "workflow_dispatch" and mode != "off")):
                    expression = (condition[4:-3].replace("github.event_name", repr(event))
                                  .replace("inputs.dependency-mode", repr(mode))
                                  .replace("&&", " and ").replace("||", " or "))
                    self.assertEqual(eval(expression, {"__builtins__": {}}, {}), expected)

    def test_both_dispatch_modes_run_native_builds_only_after_preflight(self):
        workflow = WORKFLOW.read_text()
        blocks = LINT.workflow_job_blocks(workflow)
        needs = LINT.workflow_job_needs(workflow)
        preflight = LINT.workflow_job_steps(workflow)["DependencyModePreflight"]
        validation = [LINT.workflow_step_fields(step)[0].get("run", "") for step in preflight
                      if LINT.workflow_step_fields(step)[0].get("name") == "Validate isolated dependency mode and exact source"]
        self.assertEqual(len(validation), 1)
        self.assertNotIn("dependency producer child is not wired", validation[0])
        self.assertNotIn("exit 1", validation[0])
        for job in self.ROOT_JOBS:
            with self.subTest(job=job):
                self.assertIn("DependencyModePreflight", needs[job])
                condition = LINT.workflow_job_direct_value(blocks[job], "if") or ""
                self.assertIn("!cancelled()", condition)
                self.assertIn("needs.DependencyModePreflight.result == 'success'", condition)
        for job in self.NATIVE_JOBS:
            with self.subTest(job=job):
                block = blocks[job]
                self.assertIn("inputs.dependency-mode == 'qualify'", LINT.workflow_job_direct_value(block, "if") or "")
                self.assertIn("inputs.dependency-mode == 'publish'", LINT.workflow_job_direct_value(block, "if") or "")
                name = LINT.workflow_job_direct_value(block, "name") or ""
                self.assertIn("inputs.environment-mode != 'off'", name)
                self.assertNotIn("inputs.dependency-mode != 'off'", name)
        self.assertEqual(needs["BuildAdbHelperLegalAssets"], {"SaveVersion", "PrefetchAdbHelperSources"})
        self.assertEqual(needs["BuildNativeMacArm64"],
                         {"BuildAdbHelperLegalAssets", "SaveVersion", "PrefetchIosNativeSources"})
        for job in BUILDER_JOBS:
            self.assertTrue(needs[job] & {"BuildAdbHelperLegalAssets", "SaveVersion"}, job)

    def test_native_job_event_projections_preserve_ordinary_ci_and_isolate_producers(self):
        blocks = LINT.workflow_job_blocks(WORKFLOW.read_text())
        cases = (
            ("pull_request", "off", "off", "success", True),
            ("push", "off", "off", "success", True),
            ("workflow_dispatch", "off", "off", "success", True),
            ("workflow_dispatch", "off", "qualify", "success", True),
            ("workflow_dispatch", "off", "publish", "success", True),
            ("workflow_dispatch", "off", "qualify", "failure", False),
            ("workflow_dispatch", "off", "observe-ios-host", "success", False),
            ("workflow_dispatch", "off", "observe-ios-host", "failure", False),
            ("workflow_dispatch", "qualify", "off", "success", False),
            ("workflow_dispatch", "qualify", "qualify", "failure", False),
        )
        for event, environment, dependency, preflight, should_run in cases:
            arm64_active = []
            for job in (*self.NATIVE_JOBS, "MacArmPackages"):
                with self.subTest(event=event, environment=environment, dependency=dependency,
                                  preflight=preflight, job=job):
                    condition = LINT.workflow_job_direct_value(blocks[job], "if")[4:-3]
                    expression = (condition.replace("github.event_name", repr(event))
                                  .replace("inputs.environment-mode", repr(environment))
                                  .replace("inputs.dependency-mode", repr(dependency))
                                  .replace("needs.DependencyModePreflight.result", repr(preflight))
                                  .replace("github.event.head_commit.message", repr("normal commit"))
                                  .replace("!cancelled()", "not cancelled")
                                  .replace("!contains", "not contains")
                                  .replace("&&", " and ").replace("||", " or "))
                    projected = eval(expression, {"__builtins__": {}},
                                     {"cancelled": False, "contains": lambda text, substring: substring in text})
                    effective = projected and (job in self.ROOT_JOBS or preflight != "failure")
                    if job in self.NATIVE_ONLY_JOBS:
                        expected_run = should_run and event == "workflow_dispatch" and dependency in {"qualify", "publish"}
                    elif job == "MacArmPackages":
                        expected_run = should_run and (event != "workflow_dispatch" or (environment == "off" and dependency == "off"))
                    else:
                        expected_run = should_run
                    self.assertEqual(effective, expected_run)
                    if job in {"BuildNativeMacArm64", "MacArmPackages"} and effective:
                        arm64_active.append(job)
                    name = LINT.workflow_job_direct_value(blocks[job], "name") or ""
                    prefix = (name.split("}}", 1)[0][4:]
                              .replace("github.event_name", repr(event))
                              .replace("inputs.environment-mode", repr(environment))
                              .replace("inputs.dependency-mode", repr(dependency))
                              .replace("&&", " and ").replace("||", " or "))
                    expected_prefix = ("[producer-mode skipped] "
                                       if (environment != "off" or (job == "MacArmPackages" and dependency != "off"))
                                       else "")
                    self.assertEqual(eval(prefix, {"__builtins__": {}}, {}), expected_prefix)
            # Every valid ordinary or dependency mode allocates exactly one macos-26 job.
            self.assertEqual(len(arm64_active), 1 if should_run else 0,
                             f"{event}/{environment}/{dependency}/{preflight}: {arm64_active}")
        condition = LINT.workflow_job_direct_value(blocks[self.ROOT_JOBS[0]], "if")
        self.assertIn("!cancelled()", condition)
        self.assertIn("!contains(github.event.head_commit.message, '[skip ci]')", condition)

    def test_native_macos_builders_select_exact_xcode_before_tools_and_builds(self):
        self.assert_macos_selection_order(WORKFLOW.read_text())

    def assert_macos_selection_order(self, workflow):
        jobs = LINT.workflow_job_steps(workflow)
        blocks = LINT.workflow_job_blocks(workflow)
        for job, phases, runs_ordinary, runs_dependency in self.MACOS_NATIVE_JOBS:
            records = [LINT.workflow_step_fields(step)[0] for step in jobs[job]]
            selections = [(index, step) for index, step in enumerate(records)
                          if step.get("name") == "Select verified Xcode 26.6"]
            self.assertEqual(len(selections), len(phases), job)
            first_index, first_selection = selections[0]
            env = LINT.workflow_mapping_block(blocks[job], "env", 4)
            target = env["KLOGG_ADB_HELPER_TARGET"][0] if "adb" in phases else ""
            for event, dependency in (("pull_request", "off"), ("push", "off"),
                                      ("workflow_dispatch", "off"), ("workflow_dispatch", "qualify"),
                                      ("workflow_dispatch", "publish")):
                job_condition = LINT.workflow_job_direct_value(blocks[job], "if")
                expected_run = runs_dependency if dependency in {"qualify", "publish"} else runs_ordinary
                self.assertEqual(event_expression(job_condition, event, "off", dependency), expected_run,
                                 f"{job}/{event}/{dependency}")
                if not expected_run:
                    continue
                executed = []
                for step in records[:first_index + 1]:
                    condition = step.get("if")
                    if condition is not None:
                        condition = re.sub(
                            r"(!?)startsWith\(env\.KLOGG_ADB_HELPER_TARGET, '([^']*)'\)",
                            lambda match: repr(not target.startswith(match[2]) if match[1]
                                               else target.startswith(match[2])), condition)
                        condition = condition.replace("env.KLOGG_ADB_HELPER_TARGET", repr(target))
                    if condition is None or event_expression(condition, event, "off", dependency):
                        executed.append(step)
                self.assertEqual(len(executed), 2, f"{job}/{event}/{dependency}: Xcode must be first executed after checkout")
                self.assertTrue(executed[0].get("uses", "").startswith("actions/checkout@"))
                self.assertEqual(executed[1], first_selection)
            for phase, (index, selection) in zip(phases, selections):
                self.assertEqual(selection.get("shell"), "bash")
                self.assertNotIn("continue-on-error", selection)
                self.assertEqual(selection.get("if"),
                                 "${{ startsWith(env.KLOGG_ADB_HELPER_TARGET, 'macos-') }}" if phase == "adb" else None)
                script = LINT.active_script_content(selection.get("run", ""))
                for marker in ("set -euo pipefail", "/Applications/Xcode_26.6.app/Contents/Developer",
                               'test -d "$DEVELOPER_DIR"', "xcodebuild -version", "17F113",
                               '>> "$GITHUB_ENV"'):
                    self.assertIn(marker, script)
                if phase == "adb":
                    self.assertLess(index, next(i for i, step in enumerate(records)
                                                if step.get("name") == "Install locked native CMake toolchain"))
                elif phase == "ios":
                    self.assertLess(index, next(i for i, step in enumerate(records)
                                                if step.get("name") == "Install iOS native source-build tools"))
                    verify = next(i for i, step in enumerate(records)
                                  if step.get("name") == "Verify pinned iOS producer toolchain")
                    self.assertLess(index, verify)
                    self.assertNotIn("Xcode_16.4.app", records[verify].get("run", ""))
                    self.assertIn("ci_dependency_toolchain.py", records[verify].get("run", ""))
                else:
                    self.assertLess(index, next(i for i, step in enumerate(records)
                                                if step.get("name") == "Brew deps"))

    def test_effective_macos_order_rejects_early_executed_actions_and_late_selection(self):
        workflow = WORKFLOW.read_text()
        blocks = LINT.workflow_job_blocks(workflow)
        shared = "\n".join(blocks["BuildAdbLinuxX64"])
        guard = "        if: ${{ env.KLOGG_ADB_HELPER_TARGET == 'windows-x86_64' }}\n"
        self.assertIn(guard, shared)
        cases = [workflow.replace(shared, shared.replace(guard, "", 1), 1)]
        test_header = "        name: Run native Windows dependency filesystem contracts\n"
        self.assertIn(test_header + guard, shared)
        cases.append(workflow.replace(shared, shared.replace(test_header + guard, test_header, 1), 1))
        selection = "      - &adb_select_verified_xcode_26_6\n"
        self.assertIn(selection, shared)
        for action in ("      - uses: actions/setup-python@5fda3b95a4ea91299a34e894583c3862153e4b97\n",
                       "      - uses: lukka/get-cmake@fffaaafeea488556c2c12dad60690008bc1caacb\n"):
            cases.append(workflow.replace(shared, shared.replace(selection, action + selection, 1), 1))
        raw_steps = LINT.workflow_step_blocks(blocks["BuildAdbLinuxX64"])
        resolved_steps = LINT.workflow_job_steps(workflow)["BuildAdbLinuxX64"]
        selection_step = raw_steps[next(i for i, step in enumerate(resolved_steps)
                                        if LINT.workflow_step_fields(step)[0].get("name") == "Select verified Xcode 26.6")]
        tools_step = raw_steps[next(i for i, step in enumerate(resolved_steps)
                                    if LINT.workflow_step_fields(step)[0].get("name") == "Install locked native CMake toolchain")]
        ordered = "\n".join(selection_step) + "\n" + "\n".join(tools_step)
        self.assertIn(ordered, shared)
        reordered = shared.replace(ordered, "\n".join(tools_step) + "\n" + "\n".join(selection_step), 1)
        cases.append(workflow.replace(shared, reordered, 1))
        for arm_job in ("BuildNativeMacArm64", "MacArmPackages"):
            arm_block = "\n".join(blocks[arm_job])
            alias_pair = "      - *adb_select_verified_xcode_26_6\n      - *adb_install_locked_native_cmake_toolchain\n"
            swapped_pair = "      - *adb_install_locked_native_cmake_toolchain\n      - *adb_select_verified_xcode_26_6\n"
            self.assertIn(alias_pair, arm_block)
            cases.append(workflow.replace(arm_block, arm_block.replace(alias_pair, swapped_pair, 1), 1))
        for index, mutated in enumerate(cases):
            self.assertNotEqual(mutated, workflow)
            with self.subTest(mutation=index), self.assertRaises(AssertionError):
                self.assert_macos_selection_order(mutated)

    def test_native_macos_xcode_selection_near_misses_fail_closed(self):
        workflow = WORKFLOW.read_text()
        for job in ("BuildAdbMacX64", "BuildIosNativeX64", "BuildNativeMacArm64", "MacArmPackages"):
            with self.subTest(job=job):
                steps = [LINT.workflow_step_fields(step)[0] for step in LINT.workflow_job_steps(workflow)[job]]
                selections = [step for step in steps if step.get("name") == "Select verified Xcode 26.6"]
                self.assertTrue(selections)
                for selection in selections:
                    script = selection["run"]
                    self.assertNotIn("|| true", script)
                    self.assertNotIn("# xcodebuild -version", script)
                    self.assertNotIn("echo 'xcodebuild -version'", script)
                    self.assertNotIn("sudo xcode-select", script)
                    self.assertIn("17F113", script)
        self.assertNotIn("sudo xcode-select", workflow)

    def test_selected_xcode_rejects_missing_directory_and_near_miss_build(self):
        workflow = WORKFLOW.read_text()
        for job in ("BuildAdbMacX64", "BuildIosNativeX64"):
            steps = [LINT.workflow_step_fields(step)[0] for step in LINT.workflow_job_steps(workflow)[job]]
            selection = next(step for step in steps if step.get("name") == "Select verified Xcode 26.6")
            with self.subTest(job=job), tempfile.TemporaryDirectory() as temporary:
                root = pathlib.Path(temporary)
                developer = root / "Xcode_26.6.app" / "Contents" / "Developer"
                output = root / "github-env"
                bin_dir = root / "bin"
                bin_dir.mkdir()
                xcodebuild = bin_dir / "xcodebuild"
                xcodebuild.write_text('#!/bin/sh\nprintf "Xcode 26.6\\nBuild version %s\\n" "$FAKE_XCODE_BUILD"\n')
                xcodebuild.chmod(0o755)
                script = selection["run"].replace("/Applications/Xcode_26.6.app/Contents/Developer", str(developer))
                for exists, build, allowed in ((False, "17F113", False), (True, "17F112", False),
                                               (True, "17F113", True)):
                    with self.subTest(exists=exists, build=build):
                        if exists:
                            developer.mkdir(parents=True, exist_ok=True)
                        else:
                            output.unlink(missing_ok=True)
                        result = subprocess.run(["bash", "-c", script], capture_output=True, text=True,
                                                timeout=10, env={**os.environ, "GITHUB_ENV": str(output),
                                                                 "FAKE_XCODE_BUILD": build,
                                                                 "PATH": str(bin_dir) + os.pathsep + os.environ["PATH"]})
                        self.assertEqual(result.returncode == 0, allowed, result.stdout + result.stderr)
                        self.assertEqual(output.read_text() if output.exists() else "",
                                         f"DEVELOPER_DIR={developer}\n" if allowed else "")
                        output.unlink(missing_ok=True)

    def test_ios_host_probe_runs_only_for_dependency_dispatch_before_native_build(self):
        steps = LINT.workflow_job_steps(WORKFLOW.read_text())
        for job in ("BuildIosNativeX64", "BuildNativeMacArm64", "MacArmPackages"):
            with self.subTest(job=job):
                parsed = [LINT.workflow_step_fields(step) for step in steps[job]]
                records = [fields for fields, _ in parsed]
                preflight = next(index for index, row in enumerate(records)
                                 if row.get("name") == "Verify pinned iOS producer toolchain")
                probes = [(index, row) for index, row in enumerate(records)
                          if row.get("name") == "Observe unreviewed iOS host tool inputs"]
                self.assertEqual(len(probes), 1)
                index, probe = probes[0]
                source_download = next(
                    i for i, (row, children) in enumerate(parsed)
                    if row.get("uses", "").startswith("actions/download-artifact@")
                    and children.get("with", {}).get("name") == "ios-native-source-cache"
                )
                self.assertLess(preflight, index)
                self.assertLess(index, source_download)
                self.assertEqual(probe.get("if"), CONDITION)
                self.assertEqual(probe.get("shell"), "bash")
                self.assertNotIn("continue-on-error", probe)
                self.assertIn("--probe-unreviewed-host-tools", probe.get("run", ""))
                self.assertIn("ci_dependency_toolchain.py", probe.get("run", ""))

    def test_parent_passes_exact_eight_needs_to_read_only_child(self):
        blocks = LINT.workflow_job_blocks(WORKFLOW.read_text())
        self.assertIn("DependencyGate", blocks)
        gate = blocks["DependencyGate"]
        expected = {"DependencyModePreflight", "BuildAdbHelperLegalAssets", *BUILDER_JOBS}
        self.assertEqual(len(expected), 8)
        self.assertEqual(LINT.workflow_job_needs(WORKFLOW.read_text())["DependencyGate"], expected)
        self.assertEqual(LINT.workflow_job_direct_value(gate, "uses"), "./.github/workflows/ci-dependencies.yml")
        self.assertEqual(LINT.workflow_job_direct_value(gate, "if"), CONDITION)
        self.assertEqual({key: value for key, (value, _) in LINT.workflow_mapping_block(gate, "permissions", 4).items()},
                         {"contents": "read", "actions": "read", "attestations": "read"})
        self.assertEqual({key: value for key, (value, _) in LINT.workflow_mapping_block(gate, "with", 4).items()},
                         {"mode": "${{ inputs.dependency-mode }}", "expected-source-sha": "${{ inputs.expected-source-sha }}",
                          "needs-json": "${{ toJSON(needs) }}"})

    def test_child_filters_only_successful_seven_native_needs_before_gate(self):
        workflow = self.CHILD.read_text()
        blocks = LINT.workflow_job_blocks(workflow)
        self.assertEqual(set(blocks), {"Gate", "Publish"})
        gate = blocks["Gate"]
        self.assertEqual({key: value for key, (value, _) in LINT.workflow_mapping_block(gate, "permissions", 4).items()},
                         {"contents": "read", "actions": "read", "attestations": "read"})
        steps = [LINT.workflow_step_fields(step)[0] for step in LINT.workflow_job_steps(workflow)["Gate"]]
        shell_script = next(step["run"] for step in steps if step.get("name") == "Validate and filter parent needs")
        raw_step = workflow.split("      - name: Validate and filter parent needs\n", 1)[1].split("\n      - name:", 1)[0]
        raw_shell = textwrap.dedent(raw_step.split("        run: |\n", 1)[1])
        script = raw_shell.partition("python3 - <<'PY'\n")[2].rpartition("\nPY")[0]
        self.assertTrue(script.startswith("import json"), shell_script)
        self.assertIn("BuildAdbHelperLegalAssets", script)
        for job in BUILDER_JOBS:
            self.assertIn(job, script)
        runs = "\n".join(step.get("run", "") for step in steps)
        self.assertIn("ci_dependency_gate.py", runs)
        for option in ("--mode", "--needs-json", "--output-dir", "--repo-root"):
            self.assertIn(option, runs)
        self.assertIn("write_gate_archive", runs)
        self.assertLess(next(i for i, step in enumerate(steps) if step.get("name") == "Validate and filter parent needs"),
                        next(i for i, step in enumerate(steps) if step.get("name") == "Verify independent full builds and qualify exact candidate bytes"))
        archive = next(step for step in steps if step.get("id") == "archive")
        self.assertIn("identity['sha256']", archive.get("run", ""))
        self.assertIn("identity['size']", archive.get("run", ""))
        uploaded = [(i, LINT.workflow_step_fields(step)) for i, step in enumerate(LINT.workflow_job_steps(workflow)["Gate"])
                    if LINT.workflow_step_fields(step)[0].get("id") == "upload_gate"]
        self.assertEqual(len(uploaded), 1)
        upload_index, (upload, children) = uploaded[0]
        self.assertEqual(upload.get("uses"), UPLOAD)
        self.assertEqual(children.get("with"), {
            "name": "native-gate-${{ github.run_id }}-${{ github.run_attempt }}",
            "path": "${{ runner.temp }}/native-gate.tar.gz", "if-no-files-found": "error",
            "compression-level": "0", "retention-days": "7",
        })
        self.assertGreater(upload_index, next(i for i, step in enumerate(steps) if step.get("id") == "archive"))
        self.assertIn("exit 1", "\n".join(LINT.workflow_step_fields(step)[0].get("run", "")
                                            for step in LINT.workflow_job_steps(workflow)["Publish"]))
        self.assertEqual({key: value for key, (value, _) in LINT.workflow_mapping_block(blocks["Publish"], "permissions", 4).items()},
                         {"contents": "read"})

        with tempfile.TemporaryDirectory() as directory:
            filtered = pathlib.Path(directory) / "native-gate-needs.json"
            valid = {job: {"result": "success", "outputs": {}} for job in ("DependencyModePreflight", "BuildAdbHelperLegalAssets", *BUILDER_JOBS)}
            self.assertEqual(len(valid), 8)
            def check(payload, allowed):
                filtered.unlink(missing_ok=True)
                process = subprocess.run(["python3", "-c", script],
                                         env={**os.environ, "RUNNER_TEMP": directory,
                                              "KLOGG_PARENT_NEEDS_JSON": json.dumps(payload)},
                                         capture_output=True, text=True, timeout=10)
                self.assertEqual(process.returncode == 0, allowed, process.stderr)
                if allowed:
                    self.assertEqual(json.loads(filtered.read_text()),
                                     {job: valid[job] for job in ("BuildAdbHelperLegalAssets", *BUILDER_JOBS)})
                else:
                    self.assertFalse(filtered.exists())
            check(valid, True)
            for malformed in ({**valid, "spoof": {"result": "success"}},
                              {key: value for key, value in valid.items() if key != "BuildNativeMacArm64"},
                              {**valid, "DependencyModePreflight": {"result": "failure"}},
                              {**valid, "BuildIosNativeX64": {"result": "skipped"}},
                              [valid]):
                with self.subTest(malformed=str(malformed)[:80]):
                    check(malformed, False)


if __name__ == "__main__":
    unittest.main()
