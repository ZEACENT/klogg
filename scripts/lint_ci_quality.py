#!/usr/bin/env python3
"""Reject CI patterns that silently weaken quality gates."""

from __future__ import annotations

import itertools
import json
import math
import re
import shlex
import sys
from pathlib import Path


CHECKOUT_SHA_RE = re.compile(r"actions/checkout@[0-9a-f]{40}")
REMOTE_ACTION_SHA_RE = re.compile(r"[^\s@]+@[0-9a-f]{40}")
CODEQL_ACTION_SHA_RE = re.compile(
    r"github/codeql-action/(?P<action>init|analyze)@(?P<sha>[0-9a-f]{40})"
)
REVIEWED_ACTION_REVISIONS = {
    "actions/attest-build-provenance": "4d101475d8b20a2381f78447822ac1eab6504dd8",
    "actions/cache": "55cc8345863c7cc4c66a329aec7e433d2d1c52a9",
    "actions/checkout": "3d3c42e5aac5ba805825da76410c181273ba90b1",
    "actions/download-artifact": "3e5f45b2cfb9172054b4087a40e8e0b5a5461e7c",
    "actions/setup-python": "5fda3b95a4ea91299a34e894583c3862153e4b97",
    "actions/upload-artifact": "043fb46d1a93c77aae656e7c1c64a875d1fc6a0a",
    "apple-actions/import-codesign-certs": "5142e029c445c10ffc7149d172e540235a065466",
    "dawidd6/action-download-artifact": "d63b86af1b34672e53c440b1b83979861906bad7",
    "docker/build-push-action": "53b7df96c91f9c12dcc8a07bcb9ccacbed38856a",
    "docker/setup-buildx-action": "bb05f3f5519dd87d3ba754cc423b652a5edd6d2c",
    "github/codeql-action": "cdf488f595d80d6e07e03d4674febd5ab45fa938",
    "joncloud/makensis-action": "971ef20f43e4f9f3af2c7f276cb7348d033da1cd",
    "jurplel/install-qt-action": "48d3ad6db93f3627c8ee7a0454bc6f3744f7e730",
    "lukka/get-cmake": "fffaaafeea488556c2c12dad60690008bc1caacb",
    "mathrix-education/setup-sentry-cli": "ff4fff773f5e628fa214ebd19e46fb7289454ee2",
    "msys2/setup-msys2": "66cd2cce69caa17b53920067426061ca1de3a884",
    "softprops/action-gh-release": "efb35369e0ad2afab669f228072c1b0d510eae64",
}

KNOWN_NODE20_ACTION_REFS = {
    "actions/checkout@11d5960a326750d5838078e36cf38b85af677262",
    "actions/upload-artifact@ea165f8d65b6e75b540449e92b4886f43607fa02",
    "actions/download-artifact@d3f86a106a0bac45b974a628896c90dbdf5c8093",
    "github/codeql-action/init@4187e74d05793876e9989daffde9c3e66b4acd07",
    "github/codeql-action/analyze@4187e74d05793876e9989daffde9c3e66b4acd07",
    "ilammy/msvc-dev-cmd@0b201ec74fa43914dc39ae48a89fd1d8cb592756",
}
LIST_ITEM_RE = re.compile(r"^(?P<indent>\s*)-(?:\s+|$)")
KEY_VALUE_RE = re.compile(r"^(?P<indent>\s*)(?:-\s*)?(?P<key>[\w-]+):\s*(?P<value>.*)$")
BROAD_SUPPRESSION_RE = re.compile(
    r"^(?:race|leak):.*\*(?:Qt|tbb|mimalloc|glib)\*", re.MULTILINE
)

CI_BUILD_REQUIRED_JOBS = {
    "ReleaseQualificationPreflight",
    "SaveVersion",
    "PrefetchCpmCache",
    "PrefetchBoost",
    "PrefetchLinuxDeployQt",
    "PrefetchWindowsTools",
    "PrefetchAdbHelperSources",
    "PrefetchIosNativeSources",
    "BuildAdbHelperLegalAssets",
    "BuildAdbLinuxX64",
    "BuildAdbLinuxArm64",
    "BuildAdbWindowsX64",
    "BuildAdbMacX64",
    "BuildIosNativeX64",
    "LinuxPackages",
    "LinuxSanitizers",
    "LinuxTsan",
    "MacPackages",
    "MacArmPackages",
    "MacSanitizers",
    "WindowsPackages",
    "WindowsAsan",
    "ci-gate",
    "DispatchContinuous",
}

CI_BUILD_POST_GATE_JOBS = {"DispatchContinuous"}
# Dependency qualification builds both capacity-constrained macOS arm64
# producers on one runner; ordinary runs fold them into MacArmPackages instead.
CI_BUILD_ARM64_NATIVE_JOB = "BuildNativeMacArm64"
CI_BUILD_ARM64_NATIVE_NAME = "Source-built native stack macos-arm64 (ADB helper + iOS)"
CI_BUILD_ARM64_HANDOFF_STEP = "Hand off in-job native artifacts and release scratch space"
CI_BUILD_PRODUCER_JOBS = {"EnvironmentModePreflight", "EnvironmentProducer", "DependencyModePreflight", "DependencyGate", "IosHostEvidence",
                          CI_BUILD_ARM64_NATIVE_JOB}
CI_BUILD_NATIVE_ROOT_JOBS = {"SaveVersion", "PrefetchAdbHelperSources", "PrefetchIosNativeSources"}
CI_BUILD_NATIVE_JOBS = CI_BUILD_NATIVE_ROOT_JOBS | {
    "BuildAdbHelperLegalAssets", "BuildAdbLinuxX64", "BuildAdbLinuxArm64",
    "BuildAdbWindowsX64", "BuildAdbMacX64", "BuildIosNativeX64",
    CI_BUILD_ARM64_NATIVE_JOB,
}
CI_BUILD_NATIVE_NAMES = {
    "SaveVersion": "Resolve build version",
    "PrefetchAdbHelperSources": "Prefetch locked ADB helper source closure",
    "PrefetchIosNativeSources": "Prefetch locked iOS native sources",
    "BuildAdbHelperLegalAssets": "Build ADB helper legal assets",
    "BuildAdbLinuxX64": "Source-built ADB helper linux-x86_64",
    "BuildAdbLinuxArm64": "Source-built ADB helper linux-arm64",
    "BuildAdbWindowsX64": "Source-built ADB helper windows-x86_64",
    "BuildAdbMacX64": "Source-built ADB helper macos-x86_64",
    "BuildIosNativeX64": "iOS native stack x86_64",
    CI_BUILD_ARM64_NATIVE_JOB: CI_BUILD_ARM64_NATIVE_NAME,
}
CI_BUILD_ORDINARY_EVENT = "(github.event_name != 'workflow_dispatch' || (inputs.environment-mode == 'off' && inputs.dependency-mode == 'off'))"
CI_BUILD_NATIVE_EVENT = "(github.event_name == 'workflow_dispatch' && (inputs.dependency-mode == 'qualify' || inputs.dependency-mode == 'publish'))"
CI_BUILD_NATIVE_IF = "${{ (" + CI_BUILD_ORDINARY_EVENT + " || " + CI_BUILD_NATIVE_EVENT + ") && !contains(github.event.head_commit.message, '[skip ci]') }}"
CI_BUILD_NATIVE_ONLY_IF = "${{ " + CI_BUILD_NATIVE_EVENT + " && !contains(github.event.head_commit.message, '[skip ci]') }}"
CI_BUILD_NATIVE_ROOT_IF = "${{ !cancelled() && (" + CI_BUILD_ORDINARY_EVENT + " || (" + CI_BUILD_NATIVE_EVENT[1:-1] + " && needs.DependencyModePreflight.result == 'success')) && !contains(github.event.head_commit.message, '[skip ci]') }}"
CI_BUILD_ORDINARY_IF = "${{ " + CI_BUILD_ORDINARY_EVENT + " && !contains(github.event.head_commit.message, '[skip ci]') }}"
CI_BUILD_ORDINARY_GATE_IF = "${{ always() && " + CI_BUILD_ORDINARY_EVENT + " }}"
CI_BUILD_PRODUCER_NAME_PREFIX = (
    "${{ github.event_name == 'workflow_dispatch' && (inputs.environment-mode != 'off' || inputs.dependency-mode != 'off') "
    "&& '[producer-mode skipped] ' || '' }}"
)
CI_BUILD_NATIVE_NAME_PREFIX = (
    "${{ github.event_name == 'workflow_dispatch' && inputs.environment-mode != 'off' "
    "&& '[producer-mode skipped] ' || '' }}"
)
CI_DEPENDENCY_CALL_PERMISSIONS = {"contents": "read", "actions": "read", "attestations": "read"}
CI_ENVIRONMENT_CALL_PERMISSIONS = {
    "contents": "read", "actions": "read", "packages": "write", "id-token": "write",
    "attestations": "write", "security-events": "write",
}

CI_BUILD_PACKAGE_ENABLEMENT = {
    "LinuxPackages": "true",
    "LinuxSanitizers": "false",
    "LinuxTsan": "false",
    "MacPackages": "true",
    "MacArmPackages": "true",
    "MacSanitizers": "false",
    "WindowsPackages": "true",
    "WindowsAsan": "false",
}

CI_BUILD_ROOT_JOBS = {
    "PrefetchCpmCache",
    "PrefetchBoost",
    "PrefetchLinuxDeployQt",
    "PrefetchWindowsTools",
}

CI_BUILD_ARTIFACT_PRODUCERS = {
    "klogg_version": "SaveVersion",
    "cpm-cache": "PrefetchCpmCache",
    "boost-root": "PrefetchBoost",
    "linuxdeployqt": "PrefetchLinuxDeployQt",
    "msys2-tools": "PrefetchWindowsTools",
    "adb-helper-source-cache": "PrefetchAdbHelperSources",
    "adb-helper-package-core": "BuildAdbHelperLegalAssets",
    "adb-helper-package-support": "BuildAdbHelperLegalAssets",
    "adb-helper-legal-assets": "BuildAdbHelperLegalAssets",
    "ios-native-source-cache": "PrefetchIosNativeSources",
    "ios-native-source-assets": "MacArmPackages",
}
# Mode-exclusive alternate uploaders of the same logical artifact.
CI_BUILD_ALTERNATE_ARTIFACT_PRODUCERS = {"ios-native-source-assets": {CI_BUILD_ARM64_NATIVE_JOB}}

CI_BUILD_REQUIRED_ARTIFACT_CONSUMERS = {
    "cpm-cache": {
        "LinuxPackages",
        "LinuxSanitizers",
        "LinuxTsan",
        "MacPackages",
        "MacArmPackages",
        "MacSanitizers",
        "WindowsPackages",
        "WindowsAsan",
    },
    "boost-root": {
        "MacPackages",
        "MacArmPackages",
        "MacSanitizers",
        "WindowsPackages",
        "WindowsAsan",
    },
    "linuxdeployqt": {"LinuxPackages"},
    "msys2-tools": {"WindowsPackages", "WindowsAsan"},
    "adb-helper-source-cache": {
        "BuildAdbHelperLegalAssets",
        "BuildAdbLinuxX64",
        "BuildAdbLinuxArm64",
        "BuildAdbWindowsX64",
        "BuildAdbMacX64",
        CI_BUILD_ARM64_NATIVE_JOB,
        "MacArmPackages",
    },
    "adb-helper-package-core": {
        "BuildAdbLinuxX64",
        "BuildAdbLinuxArm64",
        "BuildAdbWindowsX64",
        "BuildAdbMacX64",
        CI_BUILD_ARM64_NATIVE_JOB,
        "MacArmPackages",
    },
    "adb-helper-package-support": {
        "LinuxPackages",
        "MacPackages",
        "MacArmPackages",
        "WindowsPackages",
    },
    "adb-helper-legal-assets": set(),
    "ios-native-source-cache": {"BuildIosNativeX64", CI_BUILD_ARM64_NATIVE_JOB, "MacArmPackages"},
}

CI_BUILD_REQUIRED_MOBILE_ANCESTORS = {
    "LinuxPackages": {"BuildAdbLinuxX64"},
    "MacPackages": {"BuildAdbMacX64", "BuildIosNativeX64"},
    "WindowsPackages": {"BuildAdbWindowsX64"},
}


CI_BUILD_ARTIFACT_CONDITIONS = {
    ("MacArmPackages", "uploads", "ios-native-source-assets"):
        "${{ env.klogg_ios_architecture == 'arm64' }}",
    (CI_BUILD_ARM64_NATIVE_JOB, "uploads", "ios-native-source-assets"):
        "${{ env.klogg_ios_architecture == 'arm64' }}",
    ("LinuxPackages", "downloads", "linuxdeployqt"):
        "${{ env.klogg_config_os == 'ubuntu_appimage' }}",
    ("BuildAdbHelperLegalAssets", "uploads", "adb-helper-legal-assets"):
        "${{ (github.event_name == 'push' && github.ref == 'refs/heads/master') || (github.event_name == 'workflow_dispatch' && ((github.ref == 'refs/heads/master' && inputs.qualification-mode == 'release') || (github.repository == 'zeacent/klogg' && github.ref_type == 'branch' && inputs.qualification-mode == 'validation' && inputs.environment-mode == 'off' && (inputs.dependency-mode == 'qualify' || inputs.dependency-mode == 'publish')))) }}",
    ("LinuxPackages", "downloads", "adb-helper-package-support"):
        "${{ env.klogg_package_enabled == 'true' }}",
    ("MacPackages", "downloads", "adb-helper-package-support"):
        "${{ env.klogg_package_enabled == 'true' }}",
    ("MacArmPackages", "downloads", "adb-helper-package-support"):
        "${{ env.klogg_package_enabled == 'true' }}",
    ("WindowsPackages", "downloads", "adb-helper-package-support"):
        "${{ env.klogg_package_enabled == 'true' }}",
}


def strip_yaml_comment(value: str) -> str:
    quote: str | None = None
    for index, char in enumerate(value):
        if char in "'\"":
            if quote is None:
                quote = char
            elif quote == char:
                quote = None
        elif char == "#" and quote is None and (index == 0 or value[index - 1].isspace()):
            return value[:index].rstrip()
    return value.strip()


def strip_powershell_comments(value: str) -> str:
    """Blank PowerShell comments while preserving active code and layout.

    Unlike ``strip_yaml_comment``, which only recognizes ``#`` preceded by
    whitespace, PowerShell starts a comment at any unquoted ``#`` (for example
    ``Write-Output ok;# disabled``) and at ``<#`` .. ``#>`` blocks. Required
    markers must never be validated against text that still contains those
    comment forms. Quotes, here-strings, and newlines are preserved so active
    code keeps its line layout for downstream line-based parsing.
    """
    out: list[str] = []
    index = 0
    length = len(value)
    quote: str | None = None
    while index < length:
        char = value[index]
        pair = value[index : index + 2]
        if quote is None and pair == "<#":
            end = value.find("#>", index + 2)
            if end == -1:
                end = length - 2
            out.extend(
                "\n" if ch == "\n" else " " for ch in value[index : end + 2]
            )
            index = end + 2
            continue
        if (
            quote is None
            and pair in ("@'", '@"')
            and value[index + 2 : index + 3] == "\n"
        ):
            terminator = "\n" + pair[1] + "@"
            end = value.find(terminator, index + 3)
            if end == -1:
                out.append(value[index:])
                index = length
                continue
            end += len(terminator)
            out.append(value[index:end])
            index = end
            continue
        if quote is None and char == "#":
            line_end = value.find("\n", index)
            if line_end == -1:
                line_end = length
            out.append(" " * (line_end - index))
            index = line_end
            continue
        if quote is None and char in "'\"":
            quote = char
            out.append(char)
            index += 1
            continue
        if quote is not None:
            if quote == "'" and value[index : index + 2] == "''":
                out.append("''")
                index += 2
                continue
            if quote == '"' and char == "`":
                out.append(value[index : index + 2])
                index += 2
                continue
            if char == quote:
                quote = None
            out.append(char)
            index += 1
            continue
        out.append(char)
        index += 1
    return "".join(out)


def active_script_content(value: str) -> str:
    active_lines = []
    for line in value.splitlines():
        active = strip_yaml_comment(line)
        if active:
            active_lines.append(active)
    return "\n".join(active_lines)


def scalar(value: str) -> str:
    value = strip_yaml_comment(value).strip()
    if len(value) >= 2 and value[0] == value[-1] and value[0] in "'\"":
        return value[1:-1]
    return value


def yaml_value(block: list[str], offset: int, value: str, indent: int) -> str:
    candidate = scalar(value)
    if candidate not in ("|", "|-", "|+", ">", ">-", ">+"):
        return candidate

    content: list[str] = []
    for following in block[offset + 1 :]:
        if following.strip():
            following_indent = len(following) - len(following.lstrip())
            if following_indent <= indent:
                break
            content.append(following.strip())
        else:
            content.append("")
    separator = " " if candidate.startswith(">") else "\n"
    return separator.join(content).strip()


def workflow_run_blocks(text: str) -> list[str]:
    lines = text.splitlines()
    blocks: list[str] = []
    for index, line in enumerate(lines):
        entry = KEY_VALUE_RE.match(line)
        if entry is None or entry.group("key") != "run":
            continue
        indent = len(entry.group("indent"))
        value = yaml_value(lines, index, entry.group("value"), indent)
        blocks.append(active_script_content(value))
    return blocks


def workflow_job_blocks(text: str) -> dict[str, list[str]]:
    lines = text.splitlines()
    jobs_index: int | None = None
    jobs_indent = 0
    for index, line in enumerate(lines):
        entry = KEY_VALUE_RE.match(line)
        if entry is not None and entry.group("key") == "jobs":
            jobs_index = index
            jobs_indent = len(entry.group("indent"))
            break
    if jobs_index is None:
        return {}

    job_starts: list[tuple[int, str, int]] = []
    job_indent: int | None = None
    for index in range(jobs_index + 1, len(lines)):
        line = lines[index]
        active = strip_yaml_comment(line)
        if not active:
            continue
        indent = len(line) - len(line.lstrip())
        if indent <= jobs_indent:
            break
        entry = KEY_VALUE_RE.match(line)
        if entry is None:
            continue
        if job_indent is None:
            job_indent = indent
        if indent == job_indent:
            job_starts.append((index, entry.group("key"), indent))

    blocks: dict[str, list[str]] = {}
    for offset, (start, name, _) in enumerate(job_starts):
        end = job_starts[offset + 1][0] if offset + 1 < len(job_starts) else len(lines)
        blocks[name] = lines[start:end]
    return blocks


def split_inline_yaml_sequence(value: str) -> list[str] | None:
    candidate = scalar(value)
    if not candidate.startswith("[") or not candidate.endswith("]"):
        return None
    inner = candidate[1:-1].strip()
    if not inner:
        return []

    values: list[str] = []
    current: list[str] = []
    quote: str | None = None
    escaped = False
    for char in inner:
        if quote is not None:
            current.append(char)
            if quote == '"' and escaped:
                escaped = False
            elif quote == '"' and char == "\\":
                escaped = True
            elif char == quote:
                quote = None
            continue
        if char in "'\"":
            quote = char
            current.append(char)
        elif char in "[]{}":
            return None
        elif char == ",":
            item = "".join(current).strip()
            if not item:
                return None
            values.append(scalar(item))
            current = []
        else:
            current.append(char)
    if quote is not None or escaped:
        return None
    item = "".join(current).strip()
    if not item:
        return None
    values.append(scalar(item))
    return values if all(values) else None


def parse_inline_yaml_list(value: str) -> set[str] | None:
    values = split_inline_yaml_sequence(value)
    return None if values is None else set(values)


def workflow_job_needs(text: str) -> dict[str, set[str]]:
    result: dict[str, set[str]] = {}
    for name, block in workflow_job_blocks(text).items():
        header = KEY_VALUE_RE.match(block[0])
        if header is None:
            continue
        job_indent = len(header.group("indent"))
        needs: set[str] = set()
        found = False
        for offset, line in enumerate(block[1:], start=1):
            entry = KEY_VALUE_RE.match(line)
            if entry is None or entry.group("key") != "needs":
                continue
            indent = len(entry.group("indent"))
            if indent != job_indent + 2 or found:
                continue
            found = True
            value = scalar(entry.group("value"))
            inline = parse_inline_yaml_list(value)
            if inline is not None:
                needs = inline
                continue
            if value:
                needs = {value}
                continue
            for following in block[offset + 1 :]:
                active = strip_yaml_comment(following)
                if not active:
                    continue
                following_indent = len(following) - len(following.lstrip())
                if following_indent <= indent:
                    break
                item = LIST_ITEM_RE.match(following)
                if item is None:
                    continue
                item_value = scalar(following[item.end() :])
                if item_value:
                    needs.add(item_value)
        result[name] = needs
    return result


def workflow_job_direct_value(block: list[str], key: str) -> str | None:
    if not block:
        return None
    header = KEY_VALUE_RE.match(block[0])
    if header is None:
        return None
    expected_indent = len(header.group("indent")) + 2
    for offset, line in enumerate(block[1:], start=1):
        entry = KEY_VALUE_RE.match(line)
        if (
            entry is not None
            and entry.group("key") == key
            and len(entry.group("indent")) == expected_indent
        ):
            return yaml_value(block, offset, entry.group("value"), expected_indent)
    return None


def workflow_job_ancestors(needs: dict[str, set[str]], job: str) -> set[str]:
    ancestors: set[str] = set()
    visiting: set[str] = set()

    def visit(current: str) -> None:
        if current in visiting:
            raise ValueError(f"workflow dependency cycle includes {current}")
        visiting.add(current)
        for dependency in needs.get(current, set()):
            if dependency not in needs:
                raise ValueError(f"workflow job {current} needs unknown job {dependency}")
            if dependency not in ancestors:
                ancestors.add(dependency)
                visit(dependency)
        visiting.remove(current)

    visit(job)
    return ancestors


def workflow_step_blocks(job_block: list[str]) -> list[list[str]]:
    if not job_block:
        return []
    header = KEY_VALUE_RE.match(job_block[0])
    if header is None:
        return []
    job_indent = len(header.group("indent"))
    steps_index: int | None = None
    steps_indent = 0
    for index, line in enumerate(job_block[1:], start=1):
        entry = KEY_VALUE_RE.match(line)
        if (
            entry is not None
            and entry.group("key") == "steps"
            and len(entry.group("indent")) == job_indent + 2
        ):
            steps_index = index
            steps_indent = len(entry.group("indent"))
            break
    if steps_index is None:
        return []

    step_starts: list[int] = []
    step_indent: int | None = None
    region_end = len(job_block)
    for index in range(steps_index + 1, len(job_block)):
        line = job_block[index]
        active = strip_yaml_comment(line)
        if not active:
            continue
        indent = len(line) - len(line.lstrip())
        if indent < steps_indent:
            region_end = index
            break
        if indent == steps_indent and LIST_ITEM_RE.match(line) is None:
            # A sibling mapping key of steps: (e.g. outputs:) ends the region.
            region_end = index
            break
        item = LIST_ITEM_RE.match(line)
        if item is None:
            continue
        if step_indent is None:
            step_indent = len(item.group("indent"))
        if len(item.group("indent")) == step_indent:
            step_starts.append(index)

    result: list[list[str]] = []
    for offset, start in enumerate(step_starts):
        end = step_starts[offset + 1] if offset + 1 < len(step_starts) else region_end
        result.append(job_block[start:end])
    return result


def workflow_step_fields(
    step: list[str],
) -> tuple[dict[str, str], dict[str, dict[str, str]]]:
    """Parse one workflow step's direct fields and simple child mappings."""
    if not step:
        return {}, {}
    item = LIST_ITEM_RE.match(step[0])
    if item is None:
        return {}, {}
    item_indent = len(item.group("indent"))
    direct_indents = {item_indent, item_indent + 2}
    fields: dict[str, str] = {}
    field_offsets: dict[str, tuple[int, int]] = {}
    for offset, line in enumerate(step):
        entry = KEY_VALUE_RE.match(line)
        if entry is None:
            continue
        indent = len(entry.group("indent"))
        if indent not in direct_indents:
            continue
        key = entry.group("key")
        value_indent = item_indent + 2 if indent == item_indent else indent
        fields[key] = yaml_value(step, offset, entry.group("value"), value_indent)
        field_offsets[key] = (offset, value_indent)

    children: dict[str, dict[str, str]] = {}
    for parent in ("env", "with"):
        position = field_offsets.get(parent)
        if position is None:
            continue
        parent_offset, parent_indent = position
        values: dict[str, str] = {}
        for offset in range(parent_offset + 1, len(step)):
            line = step[offset]
            active = strip_yaml_comment(line)
            if not active:
                continue
            indent = len(line) - len(line.lstrip())
            if indent <= parent_indent:
                break
            entry = KEY_VALUE_RE.match(line)
            if entry is not None and indent == parent_indent + 2:
                values[entry.group("key")] = yaml_value(
                    step, offset, entry.group("value"), indent
                )
        children[parent] = values
    return fields, children


def workflow_job_matrix_values(block: list[str]) -> dict[str, set[str]]:
    if not block:
        return {}
    header = KEY_VALUE_RE.match(block[0])
    if header is None:
        return {}
    job_indent = len(header.group("indent"))
    matrix_index: int | None = None
    matrix_indent = 0
    for index, line in enumerate(block[1:], start=1):
        entry = KEY_VALUE_RE.match(line)
        if (
            entry is not None
            and entry.group("key") == "matrix"
            and len(entry.group("indent")) == job_indent + 4
        ):
            matrix_index = index
            matrix_indent = len(entry.group("indent"))
            break
    if matrix_index is None:
        return {}

    values: dict[str, set[str]] = {}
    for line in block[matrix_index + 1 :]:
        active = strip_yaml_comment(line)
        if not active:
            continue
        indent = len(line) - len(line.lstrip())
        if indent <= matrix_indent:
            break
        entry = KEY_VALUE_RE.match(line)
        if entry is None or entry.group("key") in {"config", "include", "exclude"}:
            continue
        value = scalar(entry.group("value")).lower()
        values.setdefault(entry.group("key"), set()).add(value)
    return values


def workflow_job_condition_values(block: list[str]) -> dict[str, set[str]]:
    values = {
        key.lower(): configured
        for key, configured in workflow_job_matrix_values(block).items()
    }
    if not block:
        return values
    header = KEY_VALUE_RE.match(block[0])
    if header is None:
        return values
    job_indent = len(header.group("indent"))
    env_index: int | None = None
    env_indent = 0
    for index, line in enumerate(block[1:], start=1):
        entry = KEY_VALUE_RE.match(line)
        if (
            entry is not None
            and entry.group("key") == "env"
            and len(entry.group("indent")) == job_indent + 2
        ):
            env_index = index
            env_indent = len(entry.group("indent"))
            break
    if env_index is None:
        return values
    for line in block[env_index + 1 :]:
        active = strip_yaml_comment(line)
        if not active:
            continue
        indent = len(line) - len(line.lstrip())
        if indent <= env_indent:
            break
        entry = KEY_VALUE_RE.match(line)
        if entry is None or indent != env_indent + 2:
            continue
        key = entry.group("key").lower()
        value = scalar(entry.group("value")).lower()
        forwarded = re.fullmatch(
            r"\$\{\{\s*matrix\.(?:config\.)?([\w-]+)\s*}}", value
        )
        if forwarded is not None:
            source = values.get(forwarded.group(1).lower())
            if source is not None:
                values[key] = source
        elif not value.startswith("${{"):
            values[key] = {value}
    return values


def artifact_condition_is_statically_false(
    condition: str | None, condition_values: dict[str, set[str]]
) -> bool:
    if (
        condition is None
        or "||" in condition
        or re.search(r"(?<![=!])!(?!=)", condition)
    ):
        return False

    equality = re.compile(
        r"(?:matrix\.(?:config\.)?|env\.)(?P<key>[\w-]+)\s*"
        r"(?P<operator>==|!=)\s*(?P<value>'[^']*'|\"[^\"]*\"|true|false)"
    )
    for match in equality.finditer(condition):
        values = condition_values.get(match.group("key").lower())
        if not values:
            continue
        expected = scalar(match.group("value")).lower()
        if match.group("operator") == "==" and all(
            value != expected for value in values
        ):
            return True
        if match.group("operator") == "!=" and all(
            value == expected for value in values
        ):
            return True

    startswith = re.compile(
        r"startswith\((?:matrix\.(?:config\.)?|env\.)(?P<key>[\w-]+),\s*"
        r"(?P<prefix>'[^']*'|\"[^\"]*\")\)"
    )
    for match in startswith.finditer(condition):
        values = condition_values.get(match.group("key").lower())
        prefix = scalar(match.group("prefix")).lower()
        if values and all(not value.startswith(prefix) for value in values):
            return True

    return False


def artifact_condition_is_publish_only(condition: str) -> bool:
    expression = scalar(condition).strip()
    if expression.startswith("${{") and expression.endswith("}}"):
        expression = expression[3:-2].strip()
    event_expression = (
        "github.event_name == 'push' || (github.event_name == 'workflow_dispatch' "
        "&& inputs.qualification-mode == 'release')"
    )
    publish_clause = next(
        (
            candidate
            for candidate in (f"({event_expression})", event_expression)
            if expression.endswith(candidate)
        ),
        None,
    )
    if publish_clause is None:
        return False
    prefix = expression[: -len(publish_clause)].rstrip()
    if not prefix:
        return True
    if not prefix.endswith("&&"):
        return False
    prefix = prefix[:-2]
    return (
        "||" not in prefix
        and "github.event_name" not in prefix
        and "inputs.qualification-mode" not in prefix
    )


def workflow_job_steps(
    text: str,
) -> dict[str, list[list[str]]]:
    job_blocks = workflow_job_blocks(text)
    anchors: dict[str, list[list[str]]] = {}
    direct_steps: dict[str, list[list[str]]] = {}
    aliases: dict[str, str] = {}

    for job, block in job_blocks.items():
        steps_value = workflow_job_direct_value(block, "steps")
        if steps_value is None:
            direct_steps[job] = []
            continue
        if steps_value.startswith("&"):
            anchor = steps_value[1:].strip()
            if not anchor or anchor in anchors:
                raise ValueError(f"workflow steps anchor is invalid or duplicated: {steps_value}")
            steps = workflow_step_blocks(block)
            anchors[anchor] = steps
            direct_steps[job] = steps
        elif steps_value.startswith("*"):
            alias = steps_value[1:].strip()
            if not alias:
                raise ValueError(f"workflow steps alias is invalid: {steps_value}")
            aliases[job] = alias
        else:
            direct_steps[job] = workflow_step_blocks(block)

    for job, alias in aliases.items():
        if alias not in anchors:
            raise ValueError(f"workflow job {job} uses unknown steps alias {alias}")
        direct_steps[job] = anchors[alias]

    return resolve_workflow_step_aliases(direct_steps)


STEP_ANCHOR_RE = re.compile(r"^(?P<indent>\s*)-\s+&(?P<name>[A-Za-z0-9_-]+)\s*$")
STEP_ALIAS_RE = re.compile(r"^(?P<indent>\s*)-\s+\*(?P<name>[A-Za-z0-9_-]+)\s*$")


def workflow_step_anchor(step: list[str]) -> str | None:
    match = STEP_ANCHOR_RE.match(step[0]) if step else None
    return match.group("name") if match else None


def workflow_step_alias(step: list[str]) -> str | None:
    if not step or any(strip_yaml_comment(line) for line in step[1:]):
        return None
    match = STEP_ALIAS_RE.match(step[0])
    return match.group("name") if match else None


def resolve_workflow_step_aliases(
    job_steps: dict[str, list[list[str]]],
) -> dict[str, list[list[str]]]:
    """Expand per-step `- &name` anchors and `- *name` aliases.

    An anchored step `- &name` + `  key: value` is normalized to `- key: value`
    so every consumer parses it exactly like an ordinary step. Aliases resolve
    to that normalized step, letting one job compose steps from several shared
    step lists without duplicating their bodies.
    """
    anchored: dict[str, list[str]] = {}
    origins: dict[str, int] = {}
    normalized: dict[str, list[list[str]]] = {}
    for job, steps in job_steps.items():
        result: list[list[str]] = []
        for step in steps:
            name = workflow_step_anchor(step)
            if name is None:
                result.append(step)
                continue
            if name in anchored:
                # A whole-list alias (`steps: *list`) shares the anchored step objects.
                if origins[name] != id(step):
                    raise ValueError(f"workflow step anchor is duplicated: {name}")
                result.append(anchored[name])
                continue
            origins[name] = id(step)
            indent = STEP_ANCHOR_RE.match(step[0]).group("indent")
            body = [line for line in step[1:]]
            first = next((index for index, line in enumerate(body) if strip_yaml_comment(line)), None)
            if first is None:
                raise ValueError(f"workflow step anchor has no step body: {name}")
            merged = [f"{indent}- {body[first].lstrip()}"] + body[:first] + body[first + 1:]
            anchored[name] = merged
            result.append(merged)
        normalized[job] = result
    for job, steps in normalized.items():
        resolved: list[list[str]] = []
        for step in steps:
            name = workflow_step_alias(step)
            if name is None:
                resolved.append(step)
            elif name not in anchored:
                raise ValueError(f"workflow job {job} uses unknown step alias {name}")
            else:
                resolved.append(anchored[name])
        normalized[job] = resolved
    return normalized


WINDOWS_TEST_JOBS = ("WindowsPackages", "WindowsAsan")
WINDOWS_TEST_FAILURE_CONDITION = "${{ always() && steps.run-tests.outcome == 'failure' }}"
WINDOWS_ASAN_FAILURE_CONDITION = (
    "${{ always() && env.KLOGG_SANITIZER == 'address' && "
    "steps.run-tests.outcome == 'failure' }}"
)
WINDOWS_DIAGNOSTIC_RUN_MARKERS = {
    "Collect Windows diagnostics on test failure": (
        "build_root\\Testing\\Temporary",
        "build_root\\crash_dumps",
        "klogg_itests.exe",
        "klogg_itests.pdb",
        "klogg_tests.exe",
        "klogg_tests.pdb",
        "eventlog_application.txt",
    ),
    "Collect Windows ASan diagnostics": (
        "build_root\\asan_diagnostics",
        "klogg_vectorscan_tests.pdb",
    ),
}
WINDOWS_DIAGNOSTIC_UPLOADS = {
    "Upload Windows diagnostics artifact": {
        "name": "windows-${{ env.KLOGG_LABEL }}-test-diagnostics",
        "path": "${{ github.workspace }}\\build_root\\diagnostics\\**\\*",
        "if-no-files-found": "warn",
    },
    "Upload Windows ASan diagnostics artifact": {
        "name": "windows-x64-asan-diagnostics",
        "path": "${{ github.workspace }}\\build_root\\asan_diagnostics\\**\\*",
        "if-no-files-found": "error",
    },
}


def windows_test_diagnostics_issues(text: str) -> list[str]:
    """Validate the fail-closed Windows test diagnostics sequence."""
    issues: list[str] = []
    steps_by_job = workflow_job_steps(text)
    expected = (
        ("Configure crash dumps for Windows test binaries", "name",
         "Configure crash dumps for Windows test binaries"),
        ("run-tests", "uses", "./.github/actions/agent-run-tests"),
        (
            "Collect Windows diagnostics on test failure",
            "name",
            "Collect Windows diagnostics on test failure",
        ),
        (
            "Upload Windows diagnostics artifact",
            "name",
            "Upload Windows diagnostics artifact",
        ),
        (
            "Collect Windows ASan diagnostics",
            "name",
            "Collect Windows ASan diagnostics",
        ),
        (
            "Upload Windows ASan diagnostics artifact",
            "name",
            "Upload Windows ASan diagnostics artifact",
        ),
        ("Fail when tests fail", "name", "Fail when tests fail"),
    )

    for job in WINDOWS_TEST_JOBS:
        if job not in steps_by_job:
            continue
        parsed = [workflow_step_fields(step) for step in steps_by_job[job]]
        selected: list[
            tuple[int, dict[str, str], dict[str, dict[str, str]]]
        ] = []
        for label, key, value in expected:
            matches = [
                (index, fields, children)
                for index, (fields, children) in enumerate(parsed)
                if fields.get(key) == value
                and (label != "run-tests" or fields.get("id") == "run-tests")
            ]
            if len(matches) != 1:
                issues.append(
                    f"CI build job {job} must define exactly one Windows test diagnostics step {label}"
                )
                continue
            selected.append(matches[0])
        if len(selected) != len(expected):
            continue
        if [index for index, _, _ in selected] != sorted(
            index for index, _, _ in selected
        ):
            issues.append(f"CI build job {job} Windows test diagnostics steps are out of order")

        fields_by_label = {
            label: fields for (label, _, _), (_, fields, _) in zip(expected, selected)
        }
        children_by_label = {
            label: children for (label, _, _), (_, _, children) in zip(expected, selected)
        }
        setup = fields_by_label["Configure crash dumps for Windows test binaries"]
        setup_script = active_script_content(strip_powershell_comments(setup.get("run", "")))
        required_setup = (
            'New-Item -ItemType Directory -Force -Path $dumpDir | Out-Null',
            '"KLOGG_TEST_MINIDUMP_DIR=$dumpDir" | Out-File -FilePath $env:GITHUB_ENV -Append -Encoding utf8',
            '"KLOGG_TEST_TRACE_SEARCH_STARTS=1" | Out-File -FilePath $env:GITHUB_ENV -Append -Encoding utf8',
        )
        if (setup.get("shell") != "pwsh" or setup.get("if") is not None
                or setup.get("continue-on-error") not in (None, "false")
                or any(line not in setup_script.splitlines() for line in required_setup)):
            issues.append(f"CI build job {job} must prepare explicit test dump and startup trace before testing")
        run_tests = fields_by_label["run-tests"]
        if run_tests.get("continue-on-error") != "true":
            issues.append(
                f"CI build job {job} run-tests must continue on error so diagnostics can run"
            )
        if "if" in run_tests:
            issues.append(f"CI build job {job} run-tests must execute unconditionally")

        for label in (
            "Collect Windows diagnostics on test failure",
            "Upload Windows diagnostics artifact",
            "Fail when tests fail",
        ):
            if fields_by_label[label].get("if") != WINDOWS_TEST_FAILURE_CONDITION:
                issues.append(
                    f"CI build job {job} step {label} must use {WINDOWS_TEST_FAILURE_CONDITION}"
                )
        for label in (
            "Collect Windows ASan diagnostics",
            "Upload Windows ASan diagnostics artifact",
        ):
            if fields_by_label[label].get("if") != WINDOWS_ASAN_FAILURE_CONDITION:
                issues.append(
                    f"CI build job {job} step {label} must use {WINDOWS_ASAN_FAILURE_CONDITION}"
                )
        for label, required_markers in WINDOWS_DIAGNOSTIC_RUN_MARKERS.items():
            fields = fields_by_label[label]
            if fields.get("continue-on-error") != "true":
                issues.append(f"CI build job {job} step {label} must be best-effort")
            # Strip PowerShell comments first: strip_yaml_comment only
            # removes "#" preceded by whitespace, so markers survive inside
            # ";# ..." comments and "<# ... #>" blocks and would satisfy the
            # check although the collector never runs that code.
            run = active_script_content(
                strip_powershell_comments(fields.get("run", ""))
            )
            if fields.get("shell") != "pwsh" or any(
                marker not in run for marker in required_markers
            ):
                issues.append(f"CI build job {job} step {label} must collect diagnostics")
        for label, expected_with in WINDOWS_DIAGNOSTIC_UPLOADS.items():
            if not fields_by_label[label].get("uses", "").startswith(
                "actions/upload-artifact@"
            ) or children_by_label[label].get("with") != expected_with:
                issues.append(f"CI build job {job} step {label} must upload diagnostics")
        failure = fields_by_label["Fail when tests fail"]
        if (
            failure.get("shell") != "bash"
            or failure.get("run") != "exit 1"
            or failure.get("continue-on-error") not in {None, "false"}
        ):
            issues.append(
                f"CI build job {job} must explicitly fail after collecting test diagnostics"
            )
    return issues


def workflow_artifact_records(
    text: str,
) -> dict[str, list[tuple[str, str, str | None]]]:
    records: dict[str, list[tuple[str, str, str | None]]] = {}
    job_blocks = workflow_job_blocks(text)
    for job, steps in workflow_job_steps(text).items():
        job_records: list[tuple[str, str, str | None]] = []
        condition_values = workflow_job_condition_values(job_blocks.get(job, []))
        for step in steps:
            item = LIST_ITEM_RE.match(step[0])
            if item is None:
                continue
            item_indent = len(item.group("indent"))
            action: str | None = None
            with_indent: int | None = None
            artifact_name: str | None = None
            condition: str | None = None
            continue_on_error: str | None = None
            for offset, step_line in enumerate(step):
                entry = KEY_VALUE_RE.match(step_line)
                if entry is None:
                    continue
                key = entry.group("key")
                indent = len(entry.group("indent"))
                if key == "uses" and indent in {item_indent, item_indent + 2}:
                    action = yaml_value(step, offset, entry.group("value"), indent)
                elif key == "if" and indent in {item_indent, item_indent + 2}:
                    condition = scalar(entry.group("value")).lower()
                elif key == "continue-on-error" and indent in {item_indent, item_indent + 2}:
                    continue_on_error = scalar(entry.group("value")).lower()
                elif key == "with" and indent == item_indent + 2:
                    inline = scalar(entry.group("value"))
                    with_indent = indent
                    if inline.startswith("{") and inline.endswith("}"):
                        for mapping_item in inline[1:-1].split(","):
                            inline_key, separator, inline_value = mapping_item.partition(":")
                            if separator and inline_key.strip() == "name":
                                artifact_name = scalar(inline_value.strip())
                elif with_indent is not None and indent <= with_indent:
                    with_indent = None
                elif key == "name" and with_indent is not None and indent == with_indent + 2:
                    artifact_name = scalar(entry.group("value"))
            if action is None or artifact_name is None:
                continue
            if continue_on_error not in {None, "false"}:
                continue
            if artifact_condition_is_statically_false(condition, condition_values):
                continue
            if (action.startswith("actions/upload-artifact@")
                    or action == "./.github/actions/upload-release-artifact"):
                job_records.append(("uploads", artifact_name, condition))
            elif action.startswith("actions/download-artifact@"):
                job_records.append(("downloads", artifact_name, condition))
        records[job] = job_records
    return records


def workflow_artifact_actions(text: str) -> dict[str, dict[str, set[str]]]:
    actions: dict[str, dict[str, set[str]]] = {}
    disabled_conditions = {"false", "${{ false }}"}
    for job, records in workflow_artifact_records(text).items():
        uploads = {
            name
            for kind, name, condition in records
            if kind == "uploads" and condition not in disabled_conditions
        }
        downloads = {
            name
            for kind, name, condition in records
            if kind == "downloads" and condition not in disabled_conditions
        }
        actions[job] = {"uploads": uploads, "downloads": downloads}
    return actions


CI_ENVIRONMENT_BUILDERS = {
    "BuildFocal": "focal-qt5-gcc13", "BuildJammy": "jammy-qt5", "BuildNoble": "noble-qt6",
    "BuildResolute": "resolute-qt6", "BuildTsan": "jammy-qt5-tsan", "BuildAnalysis": "noble-qt693-analysis",
}
CI_ENVIRONMENT_PROFILES = {
    "QualifyAppImage": ("focal-qt5-gcc13", "appimage", "BuildFocal", True),
    "QualifyJammyDeb": ("jammy-qt5", "deb", "BuildJammy", True),
    "QualifyAsan": ("jammy-qt5", "asan-lsan", "BuildJammy", False),
    "QualifyUbsan": ("jammy-qt5", "ubsan", "BuildJammy", False),
    "QualifyNobleDeb": ("noble-qt6", "deb", "BuildNoble", True),
    "QualifyResoluteDeb": ("resolute-qt6", "deb", "BuildResolute", True),
    "QualifyTsan": ("jammy-qt5-tsan", "tsan", "BuildTsan", False),
    "QualifyStatic": ("noble-qt693-analysis", "static", "BuildAnalysis", False),
    "QualifyCoverage": ("noble-qt693-analysis", "coverage", "BuildAnalysis", False),
    "QualifyCodeql": ("noble-qt693-analysis", "codeql", "BuildAnalysis", False),
}


def environment_shell_commands(step: list[str]) -> list[list[str]]:
    """Read literal shell commands, excluding comments and heredoc payloads."""
    fields, _ = workflow_step_fields(step)
    result: list[list[str]] = []
    pending = ""
    delimiter: str | None = None
    for line in fields.get("run", "").splitlines():
        line = line.strip()
        if delimiter is not None:
            if line == delimiter:
                delimiter = None
            continue
        line = strip_yaml_comment(line)
        if not line:
            continue
        match = re.search(r"<<-?\s*['\"]?([A-Za-z_][A-Za-z0-9_]*)['\"]?", line)
        if match:
            delimiter = match.group(1)
        pending += " " + (line[:-1].rstrip() if line.endswith("\\") else line)
        if line.endswith("\\"):
            continue
        try:
            result.append(shlex.split(pending))
        except ValueError:
            result.append(["<unsupported-shell>"])
        pending = ""
    if pending or delimiter:
        result.append(["<unsupported-shell>"])
    return result


CI_ENVIRONMENT_PRIOR_SOURCE_INPUTS = (
    "prior-source-run-id", "prior-source-artifact-id", "prior-source-run-attempt", "prior-source-sha",
)


def ci_environment_workflow_issues(text: str) -> list[str]:
    """Require the explicit producer DAG and its closed privilege boundaries."""
    issues: list[str] = []
    builders = set(CI_ENVIRONMENT_BUILDERS)
    qualifiers = set(CI_ENVIRONMENT_PROFILES)
    evidence_jobs = builders | qualifiers
    expected_jobs = evidence_jobs | {"Source", "CpmSources", "LinuxFixture", "UploadCodeqlSarif", "QualificationGate", "Publisher", "PublicVerification"}
    blocks = workflow_job_blocks(text)
    needs = workflow_job_needs(text)
    triggers = workflow_trigger_mapping(text)
    if triggers is None or set(triggers) != {"workflow_call"}:
        issues.append("Environment producer must be reusable-only with no timer or direct publication event")
    call_inputs = workflow_mapping_block(text.splitlines(), "inputs", 4)
    if call_inputs is None or set(call_inputs) != {"mode", "expected-source-sha", "analysis-base-sha", *CI_ENVIRONMENT_PRIOR_SOURCE_INPUTS}:
        issues.append("Environment producer requires exact operation, source/base and prior source inputs")
    elif any((fields := workflow_mapping_block(block, key, 6)) is None
             or fields.get("type", (None,))[0] != "string"
             or fields.get("required", (None,))[0] != ("false" if key in CI_ENVIRONMENT_PRIOR_SOURCE_INPUTS else "true")
             or (key in CI_ENVIRONMENT_PRIOR_SOURCE_INPUTS and fields.get("default", (None,))[0] != "")
             for key, (_, block) in call_inputs.items()):
        issues.append("Environment producer inputs must bind required source and optional empty prior source strings")
    if set(blocks) != expected_jobs or workflow_mapping_block(text.splitlines(), "jobs", 0) is None:
        issues.append("Environment producer requires exactly six explicit builders and ten qualification lanes plus reviewed gates")
    root_permissions = workflow_mapping_block(text.splitlines(), "permissions", 0)
    read_only = {"contents": "read", "actions": "read"}
    if root_permissions is None or {key: value for key, (value, _) in root_permissions.items()} != read_only:
        issues.append("Environment workflow default permissions must be read-only")
    root_env = workflow_mapping_block(text.splitlines(), "env", 0)
    if root_env is None or {key: value for key, (value, _) in root_env.items()} != {
        "KLOGG_ENVIRONMENT_MODE": "${{ inputs.mode }}", "KLOGG_EXPECTED_SOURCE_SHA": "${{ inputs.expected-source-sha }}",
        "KLOGG_ANALYSIS_BASE_SHA": "${{ inputs.analysis-base-sha }}", "KLOGG_WORKSPACE": "${{ github.workspace }}",
    }:
        issues.append("Environment producer must bind current source/operation and host workspace explicitly")
    if re.search(r"\bsecrets\b", active_script_content(text)):
        issues.append("Environment producer must not inherit or reference external secrets")
    try:
        steps = workflow_job_steps(text)
        ancestors = {job: workflow_job_ancestors(needs, job) for job in needs}
    except ValueError as error:
        return issues + [str(error)]

    def mapping(job: str, key: str) -> dict[str, str]:
        values = workflow_mapping_block(blocks.get(job, []), key, 4)
        return {} if values is None else {name: value for name, (value, _) in values.items()}

    def command_step(job: str, executable: list[str], flags: dict[str, str] | None = None) -> int | None:
        matches = []
        for index, step in enumerate(steps.get(job, [])):
            fields, _ = workflow_step_fields(step)
            for command in environment_shell_commands(step):
                if command[:len(executable)] != executable:
                    continue
                if fields.get("if") is not None or fields.get("shell") != "bash":
                    continue
                if any(token in command for token in ("||", "&&", ";", "<unsupported-shell>")):
                    continue
                valid = True
                for key, expected in (flags or {}).items():
                    positions = [offset for offset, value in enumerate(command) if value == key]
                    if len(positions) != 1 or positions[0] + 1 >= len(command) or command[positions[0] + 1] != expected:
                        valid = False
                if valid:
                    matches.append(index)
        return matches[0] if len(matches) == 1 else None

    helper = ["python3", "scripts/ci_environment_pipeline.py"]
    direct = {"Source": set(), "CpmSources": {"Source"}, "LinuxFixture": {"Source"},
              "UploadCodeqlSarif": {"QualifyCodeql"}, "QualificationGate": evidence_jobs | {"UploadCodeqlSarif"},
              "Publisher": evidence_jobs | {"QualificationGate"}, "PublicVerification": {"Publisher"}}
    direct.update({job: {"Source"} for job in builders})
    direct.update({job: {"Source", builder, "CpmSources"} | ({"LinuxFixture"} if package else set())
                   for job, (_, _, builder, package) in CI_ENVIRONMENT_PROFILES.items()})
    conditions = {"QualificationGate": "${{ always() }}", "UploadCodeqlSarif": "${{ inputs.mode == 'publish' }}",
                  "Publisher": "${{ inputs.mode == 'publish' && needs.QualificationGate.result == 'success' }}",
                  "PublicVerification": "${{ inputs.mode == 'publish' && needs.Publisher.result == 'success' }}"}
    source_flags = {"--expected-source-sha": "$KLOGG_EXPECTED_SOURCE_SHA", "--analysis-base-sha": "$KLOGG_ANALYSIS_BASE_SHA", "--output": "$RUNNER_TEMP/source.json"}
    for job, block in blocks.items():
        permissions = mapping(job, "permissions")
        expected_permissions = dict(read_only)
        if job == "Publisher":
            expected_permissions.update({"packages": "write", "id-token": "write", "attestations": "write"})
        elif job == "UploadCodeqlSarif":
            expected_permissions["security-events"] = "write"
        if permissions != expected_permissions:
            issues.append("Environment executable build/qualification jobs must be read-only: " + job if job not in {"Publisher", "UploadCodeqlSarif"}
                          else "Environment privileged job requires exact isolated permissions: " + job)
        if needs.get(job) != direct.get(job):
            issues.append("Environment job must have exact reviewed artifact ancestors: " + job)
        if workflow_job_direct_value(block, "if") != conditions.get(job):
            issues.append("Environment job has an unreviewed event/success condition: " + job)
        if (not workflow_job_direct_fields_are_unique(block)
                or workflow_job_direct_value(block, "strategy") is not None
                or workflow_job_direct_value(block, "continue-on-error") is not None
                or workflow_job_direct_value(block, "uses") is not None
                or workflow_job_direct_value(block, "environment") != ("ci-environment-publish" if job == "Publisher" else None)):
            issues.append("Environment jobs must be explicit fail-closed lanes with only a protected publisher: " + job)
        if job != "CpmSources" and job != "UploadCodeqlSarif" and command_step(job, helper + ["source-context"], source_flags) is None:
            issues.append("Environment job must bind exact source/ref/run/attempt through source-context: " + job)
        env = mapping(job, "env")
        if job != "LinuxFixture":
            job_script = active_script_content("\n".join(block))
            prior_steps = [step for step in steps.get(job, [])
                           if job != "Source" or workflow_step_fields(step)[0].get("name") != "Reject partial prior source tuple at reusable boundary"]
            unapproved_inputs = active_script_content("\n".join("\n".join(step) for step in prior_steps))
            if (re.search(r"ci_environment_source_cache\.py|source-cache-import|--source-cache-root", job_script)
                    or re.search(r"inputs\.prior-source-|KLOGG_PRIOR_SOURCE_", unapproved_inputs)):
                issues.append("Environment prior source bytes must stay inside LinuxFixture: " + job)
        for step in steps.get(job, []):
            fields, children = workflow_step_fields(step)
            if not workflow_step_direct_fields_are_unique(step) or fields.get("continue-on-error") not in {None, "false"}:
                issues.append("Environment qualification/publication steps must fail closed: " + job)
            action = fields.get("uses", "")
            values = children.get("with", {})
            if action.startswith("actions/checkout@") and (values.get("ref") != "${{ inputs.expected-source-sha }}" or values.get("persist-credentials") != "false"):
                issues.append("Environment checkout must use the exact source pin without persisted credentials: " + job)
            if action.startswith("actions/download-artifact@"):
                identifier = values.get("artifact-ids", "")
                match = re.fullmatch(r"\$\{\{ needs\.([A-Za-z0-9_-]+)\.outputs\.([A-Za-z0-9_-]+) \}\}", identifier)
                env_match = re.fullmatch(r"\$\{\{ env\.([A-Z0-9_]+) \}\}", identifier)
                # A package-only fixture step is present in the shared Linux
                # anchor but cannot execute for a sanitizer/analysis profile.
                skipped_fixture = (job in qualifiers and not CI_ENVIRONMENT_PROFILES[job][3]
                                   and identifier == "${{ env.KLOGG_FIXTURE_ARTIFACT_ID }}"
                                   and fields.get("if") == "${{ env.KLOGG_PACKAGE_PROFILE == 'true' }}"
                                   and env.get("KLOGG_PACKAGE_PROFILE") == "false")
                if env_match and not skipped_fixture:
                    match = re.fullmatch(r"\$\{\{ needs\.([A-Za-z0-9_-]+)\.outputs\.([A-Za-z0-9_-]+) \}\}", env.get(env_match.group(1), ""))
                if (set(values) != {"artifact-ids", "merge-multiple", "path"} or values.get("merge-multiple") != "true"
                        or (not skipped_fixture and (match is None or match.group(1) not in needs.get(job, set())))):
                    issues.append("Environment artifact downloads require exact same-run IDs: " + job)
            if action.startswith("actions/upload-artifact@") and (values.get("if-no-files-found") != "error" or "${{ github.run_attempt }}" not in values.get("name", "")):
                issues.append("Environment evidence uploads must be exact nonempty current-attempt artifacts: " + job)
            if action.startswith("actions/attest-build-provenance@") and job != "Publisher":
                issues.append("Only the protected environment publisher may create attestations")
            if action.startswith("github/codeql-action/") and (job != "UploadCodeqlSarif" or not action.startswith("github/codeql-action/upload-sarif@")):
                issues.append("CodeQL execution must be read-only and SARIF upload isolated")
            for command in environment_shell_commands(step):
                if (command[:2] == ["docker", "push"] or "--push" in command
                        or command[:2] in (["skopeo", "copy"], ["oras", "push"])):
                    issues.append("Environment registry writes must use only the qualified publication helper")

    source_steps = [workflow_step_fields(step) for step in steps.get("Source", [])]
    source_prior = [(index, fields, children) for index, (fields, children) in enumerate(source_steps)
                    if fields.get("name") == "Reject partial prior source tuple at reusable boundary"]
    source_validation = [index for index, (fields, _) in enumerate(source_steps)
                         if fields.get("name") == "Validate exact producer source and operation"]
    prior_env = {"KLOGG_" + name.upper().replace("-", "_"): "${{ inputs." + name + " }}"
                 for name in CI_ENVIRONMENT_PRIOR_SOURCE_INPUTS}
    source_lines = (active_script_content(source_prior[0][1].get("run", "")).splitlines()
                    if source_prior else [])
    source_rejections = (
        ["keys = ('KLOGG_PRIOR_SOURCE_RUN_ID', 'KLOGG_PRIOR_SOURCE_ARTIFACT_ID',",
         "'KLOGG_PRIOR_SOURCE_RUN_ATTEMPT', 'KLOGG_PRIOR_SOURCE_SHA')",
         "values = [os.environ[key] for key in keys]"],
        ["if any(values) and not all(values):", "raise SystemExit('prior source inputs must be all-or-none')"],
        ["if any(not re.fullmatch('[1-9][0-9]*', value) for value in values[:3]):",
         "raise SystemExit('prior source IDs must be positive decimal strings')"],
        ["if not re.fullmatch('[0-9a-f]{40}', values[3]) or values[3] in ('0' * 40, os.environ['KLOGG_EXPECTED_SOURCE_SHA']):",
         "raise SystemExit('prior source SHA must be an earlier nonzero full commit SHA')"],
    )
    if (len(source_prior) != 1 or len(source_validation) != 1 or source_prior[0][0] >= source_validation[0]
            or source_prior[0][1].get("if") is not None or source_prior[0][1].get("shell") != "bash"
            or source_prior[0][2].get("env") != prior_env
            or not source_prior[0][1].get("run", "").startswith("set -euo pipefail\n")
            or not all(any(source_lines[index:index + len(branch)] == branch
                            for index in range(len(source_lines) - len(branch) + 1))
                       for branch in source_rejections)):
        issues.append("Environment reusable Source must reject incomplete or malformed prior source tuples")

    fixture_steps = [workflow_step_fields(step) for step in steps.get("LinuxFixture", [])]
    import_steps = [(index, fields, children) for index, (fields, children) in enumerate(fixture_steps)
                    if "ci_environment_source_cache.py" in fields.get("run", "")]
    expected_import = ["python3", "scripts/ci_environment_source_cache.py",
                       "--lock", "packaging/adb/adb-helper.lock.json",
                       "--repo-root", "$GITHUB_WORKSPACE", "--source-sha", "$KLOGG_EXPECTED_SOURCE_SHA",
                       "--run-id", "$KLOGG_PRIOR_SOURCE_RUN_ID", "--run-attempt", "$KLOGG_PRIOR_SOURCE_RUN_ATTEMPT",
                       "--artifact-id", "$KLOGG_PRIOR_SOURCE_ARTIFACT_ID", "--prior-sha", "$KLOGG_PRIOR_SOURCE_SHA",
                       "--output-root", "$RUNNER_TEMP/source-cache-import"]
    expected_import_env = {"GH_TOKEN": "${{ github.token }}", **{
        "KLOGG_" + key.upper().replace("-", "_"): "${{ inputs." + key + " }}"
        for key in CI_ENVIRONMENT_PRIOR_SOURCE_INPUTS}}
    if (len(import_steps) != 1
            or import_steps[0][1].get("if") != "${{ inputs.prior-source-run-id != '' }}"
            or import_steps[0][1].get("shell") != "bash"
            or import_steps[0][2].get("env") != expected_import_env
            or [command for command in environment_shell_commands(steps["LinuxFixture"][import_steps[0][0]])
                if command[:2] == expected_import[:2]] != [expected_import]
            or not import_steps[0][1].get("run", "").startswith("set -euo pipefail\n")):
        issues.append("Environment prior source import must be exact, token-scoped and fixture-only")
    prepare_steps = [(index, fields) for index, (fields, _) in enumerate(fixture_steps)
                     if "ci_environment_pipeline.py prepare-fixture" in fields.get("run", "")]
    if (len(prepare_steps) != 1 or not import_steps or import_steps[0][0] >= prepare_steps[0][0]
            or prepare_steps[0][1].get("if") is not None
            or prepare_steps[0][1].get("shell") != "bash"
            or prepare_steps[0][1].get("run", "").count('source_cache_args+=(--source-cache-root "$RUNNER_TEMP/source-cache-import")') != 1
            or 'if [[ -n "$KLOGG_PRIOR_SOURCE_RUN_ID" ]]; then' not in active_script_content(prepare_steps[0][1].get("run", ""))
            or '"${source_cache_args[@]}"' not in active_script_content(prepare_steps[0][1].get("run", ""))
            or prepare_steps[0][1].get("run", "").count("source_cache_args=()") != 1
            or fixture_steps[prepare_steps[0][0]][1].get("env") != {"KLOGG_PRIOR_SOURCE_RUN_ID": "${{ inputs.prior-source-run-id }}"}):
        issues.append("Environment fixture must conditionally bind only imported prior source bytes before preparation")

    for job, family in CI_ENVIRONMENT_BUILDERS.items():
        if job not in blocks:
            continue
        if mapping(job, "env") != {"KLOGG_FAMILY": family}:
            issues.append("Environment builder family must be a literal reviewed mapping: " + job)
        if mapping(job, "outputs") != {"candidate-artifact-id": "${{ steps.upload.outputs.artifact-id }}", "archive-sha256": "${{ steps.identity.outputs.archive-sha256 }}"}:
            issues.append("Environment candidate IDs and original archive hashes must be explicit job outputs: " + job)
        materialize = command_step(job, helper + ["materialize"], {"--family": "$KLOGG_FAMILY", "--source": "$RUNNER_TEMP/source.json"})
        build = command_step(job, ["scripts/build_ci_environment.sh"], {"--family": "$KLOGG_FAMILY", "--inputs": "$RUNNER_TEMP/materialized/inputs.json", "--materials": "$RUNNER_TEMP/materialized/materials", "--source": "$RUNNER_TEMP/source.json"})
        if materialize is None or build is None or materialize > build:
            issues.append("Environment builder must materialize authenticated inputs then build original local OCI bytes: " + job)

    for job, (family, profile, builder, package) in CI_ENVIRONMENT_PROFILES.items():
        if job not in blocks:
            continue
        env = mapping(job, "env")
        expected = {"KLOGG_FAMILY": family, "KLOGG_PROFILE": profile, "KLOGG_PACKAGE_PROFILE": str(package).lower(),
                    "KLOGG_VERSION": "${{ needs.Source.outputs.version }}",
                    "KLOGG_CANDIDATE_ARTIFACT_ID": "${{ needs." + builder + ".outputs.candidate-artifact-id }}",
                    "KLOGG_CANDIDATE_ARCHIVE_SHA256": "${{ needs." + builder + ".outputs.archive-sha256 }}",
                    "KLOGG_CPM_ARTIFACT_ID": "${{ needs.CpmSources.outputs.artifact-id }}",
                    "KLOGG_CPM_ARCHIVE_SHA256": "${{ needs.CpmSources.outputs.archive-sha256 }}"}
        if package:
            expected.update({"KLOGG_FIXTURE_ARTIFACT_ID": "${{ needs.LinuxFixture.outputs.artifact-id }}", "KLOGG_FIXTURE_ARCHIVE_SHA256": "${{ needs.LinuxFixture.outputs.archive-sha256 }}"})
        if env != expected:
            issues.append("Environment qualifier family/profile/source artifact mapping must be exact: " + job)
        if not package and "LinuxFixture" in ancestors.get(job, set()):
            issues.append("Environment sanitizer/analysis lanes must not acquire mobile fixture ancestors: " + job)
        expected_outputs = {"receipt-artifact-id": "${{ steps.upload.outputs.artifact-id }}", "archive-sha256": "${{ steps.identity.outputs.archive-sha256 }}", "receipt-sha256": "${{ steps.identity.outputs.receipt-sha256 }}"}
        if profile == "codeql":
            expected_outputs.update({"sarif-artifact-id": "${{ steps.sarif.outputs.artifact-id }}", "sarif-sha256": "${{ steps.sarif_identity.outputs.sarif-sha256 }}"})
        if mapping(job, "outputs") != expected_outputs:
            issues.append("Environment qualifier artifact/archive/receipt identities must be explicit outputs: " + job)
        prepare = command_step(job, helper + ["prepare-candidate"], {"--candidate-artifact-id": "$KLOGG_CANDIDATE_ARTIFACT_ID", "--archive-sha256": "$KLOGG_CANDIDATE_ARCHIVE_SHA256", "--source": "$RUNNER_TEMP/source.json"})
        receipt = command_step(job, helper + ["profile-receipt"], {"--family": "$KLOGG_FAMILY", "--profile": "$KLOGG_PROFILE", "--candidate-artifact-id": "$KLOGG_CANDIDATE_ARTIFACT_ID", "--source": "$RUNNER_TEMP/source.json"})
        if family == "noble-qt693-analysis":
            validation = command_step(job, ["python3", "scripts/qualify_ci_analysis.py"], {"--role": "$KLOGG_PROFILE", "--analysis-base-sha": "$KLOGG_ANALYSIS_BASE_SHA", "--role-materials": "$GITHUB_WORKSPACE/ci/environments/role-materials.json"})
        else:
            validations = [index for index, step in enumerate(steps.get(job, []))
                           if (parsed := workflow_step_fields(step))[0].get("uses") == "./.github/actions/linux-validate"
                           and parsed[0].get("if") is None
                           and parsed[1].get("with") == {"family": "${{ env.KLOGG_FAMILY }}", "profile": "${{ env.KLOGG_PROFILE }}"}]
            validation = validations[0] if len(validations) == 1 else None
        if prepare is None or validation is None or receipt is None or not prepare < validation < receipt:
            issues.append("Environment qualification must verify candidate, execute real profile, then issue its bound receipt: " + job)
        allowed_uploads = {"${{ runner.temp }}/qualification.tar.gz"}
        if family == "noble-qt693-analysis":
            allowed_uploads.add("${{ runner.temp }}/analysis-result/codeql.sarif")
        for step in steps.get(job, []):
            fields, children = workflow_step_fields(step)
            if fields.get("uses", "").startswith("actions/upload-artifact@") and children.get("with", {}).get("path") not in allowed_uploads:
                issues.append("Environment qualification artifacts must not transport CodeQL binaries or unbounded workspaces: " + job)

    aggregate = command_step("QualificationGate", helper + ["aggregate"], {"--job-results": "$RUNNER_TEMP/job-results.json", "--artifact-identities": "$RUNNER_TEMP/artifact-identities.json", "--operation": "$KLOGG_ENVIRONMENT_MODE", "--sarif-result": "$KLOGG_SARIF_RESULT"})
    if aggregate is None:
        issues.append("Environment gate must bind exact authoritative results and operation/SARIF publication policy")
    publish = command_step("Publisher", helper + ["publish"], {"--qualified-artifact-id": "$KLOGG_QUALIFIED_ARTIFACT_ID", "--qualified-archive-sha256": "$KLOGG_QUALIFIED_ARCHIVE_SHA256", "--evidence-root": "$RUNNER_TEMP/evidence"})
    finalize = command_step("Publisher", helper + ["finalize-publication"], {"--bundle-map": "$RUNNER_TEMP/bundle-map.json", "--publication-root": "$RUNNER_TEMP/publication"})
    attestations = []
    for index, step in enumerate(steps.get("Publisher", [])):
        fields, children = workflow_step_fields(step)
        if fields.get("uses", "").startswith("actions/attest-build-provenance@"):
            attestations.append((index, fields, children.get("with", {})))
    expected_subjects = {}
    for key in ("focal", "jammy", "noble", "resolute", "tsan", "analysis"):
        expected_subjects["attest_" + key + "_image"] = {"subject-name": "ghcr.io/zeacent/klogg-ci-env", "subject-digest": "${{ steps.publish.outputs." + key + "_image_digest }}", "push-to-registry": "false"}
        expected_subjects["attest_" + key + "_receipt"] = {"subject-name": "verification.json", "subject-digest": "sha256:${{ steps.publish.outputs." + key + "_receipt_sha256 }}", "push-to-registry": "false"}
    if (publish is None or finalize is None or len(attestations) != 12
            or {fields.get("id"): values for _, fields, values in attestations} != expected_subjects
            or any(fields.get("if") is not None or not publish < index < finalize for index, fields, _ in attestations)):
        issues.append("Environment publisher must attest all six image and exact raw receipt subjects between qualified copy and evidence retention")
    public = command_step("PublicVerification", helper + ["verify-publication"], {"--publication-artifact-id": "$KLOGG_PUBLICATION_ARTIFACT_ID", "--archive-sha256": "$KLOGG_PUBLICATION_ARCHIVE_SHA256"})
    if public is None or any(command[:3] == helper + ["verify-publication"] for step in steps.get("Publisher", []) for command in environment_shell_commands(step)):
        issues.append("Environment public availability verification must be separate and read-only after evidence retention")
    return issues


def ci_ios_host_evidence_workflow_issues(text: str) -> list[str]:
    """Keep the reusable host inventory disconnected from native qualification."""
    issues: list[str] = []
    triggers = workflow_trigger_mapping(text)
    jobs = workflow_job_blocks(text)
    if triggers is None or set(triggers) != {"workflow_call"} or set(jobs) != {
            "Source", "IosIntel", "IosArm"}:
        issues.append("iOS host diagnostics require a reusable source and two host jobs only")
    inputs = workflow_mapping_block(text.splitlines(), "inputs", 4)
    if (inputs is None or set(inputs) != {"expected-source-sha"}
            or not {"expected-source-sha:", "required: true", "type: string"}.issubset(
                {line.strip() for line in inputs["expected-source-sha"][1]})):
        issues.append("iOS host diagnostics require an exact source SHA input")
    permissions = workflow_mapping_block(text.splitlines(), "permissions", 0)
    allowed = {"contents": "read", "actions": "read"}
    if (permissions is None or {key: value for key, (value, _) in permissions.items()} != allowed
            or re.search(r"\bsecrets\b", active_script_content(text))):
        issues.append("iOS host diagnostics cannot receive publishing or secret credentials")
    try:
        steps = workflow_job_steps(text)
    except ValueError as error:
        return issues + [str(error)]
    needs = workflow_job_needs(text)
    if needs.get("Source") != set() or workflow_job_direct_value(jobs.get("Source", []), "runs-on") != "ubuntu-24.04":
        issues.append("iOS host source prefetch must be independent and hosted")
    for name, block in jobs.items():
        direct = workflow_mapping_block(block, "permissions", 4)
        if (direct is not None and {key: value for key, (value, _) in direct.items()} != allowed
                or workflow_job_direct_value(block, "continue-on-error") not in (None, "false")
                or workflow_job_direct_value(block, "if") is not None):
            issues.append(name + ": diagnostics must not bypass failures or gain credentials")
        limit = workflow_job_direct_value(block, "timeout-minutes")
        if not limit or not limit.isdecimal() or not 0 < int(limit) <= 60:
            issues.append(name + ": diagnostic job requires a bounded timeout")
        rows = [workflow_step_fields(step) for step in steps.get(name, [])]
        allowed_actions = {"actions/checkout", "actions/upload-artifact"}
        if name != "Source":
            allowed_actions.update({"actions/download-artifact", "lukka/get-cmake"})
        pinned_actions = {action + "@" + REVIEWED_ACTION_REVISIONS[action]
                          for action in allowed_actions}
        if any(row["uses"] not in pinned_actions for row, _ in rows if "uses" in row):
            issues.append(name + ": only reviewed diagnostic actions may execute")
        checkouts = [(row, children.get("with", {})) for row, children in rows
                     if row.get("uses", "").startswith("actions/checkout@")]
        if (len(checkouts) != 1
                or checkouts[0][0].get("uses") != "actions/checkout@" + REVIEWED_ACTION_REVISIONS["actions/checkout"]
                or checkouts[0][1] != {"ref": "${{ inputs.expected-source-sha }}", "persist-credentials": "false"}):
            issues.append(name + ": exact SHA checkout without persisted credentials is required")
        if any(row.get("continue-on-error") not in (None, "false")
               or row.get("if") is not None and not (
                   row.get("uses", "").startswith("actions/upload-artifact@")
                   and row["if"] == "${{ always() }}") for row, _ in rows):
            issues.append(name + ": critical diagnostic steps cannot be skipped")
    source = [workflow_step_fields(step) for step in steps.get("Source", [])]
    scripts = active_script_content("\n".join(row.get("run", "") for row, _ in source))
    if (sum(row.get("name") == "Validate exact diagnostic source" for row, _ in source) != 1
            or "prefetch_ios_native_sources.py" not in scripts
            or "libimobiledevice.lock.json" not in scripts
            or "GITHUB_REPOSITORY" not in scripts or "GITHUB_SHA" not in scripts
            or "git', 'rev-parse', 'HEAD'" not in scripts):
        issues.append("iOS host source preflight must bind canonical checkout and locked archives")
    for name, runner, arch in (("IosIntel", "macos-26-intel", "x86_64"),
                               ("IosArm", "macos-26", "arm64")):
        block = jobs.get(name, [])
        if workflow_job_direct_value(block, "runs-on") != runner or needs.get(name) != {"Source"}:
            issues.append(name + ": wrong host or source dependency")
        rows = [workflow_step_fields(step) for step in steps.get(name, [])]
        scripts = active_script_content("\n".join(row.get("run", "") for row, _ in rows))
        if ("ci_ios_host_evidence.py" not in scripts or "build_ios_native_stack.py" not in scripts
                or "verify_ios_native_stack.py" not in scripts or arch not in "\n".join(block)):
            issues.append(name + ": real diagnostic build and fail-closed observer required")
        downloads = [children.get("with", {}) for row, children in rows
                     if row.get("uses", "").startswith("actions/download-artifact@")]
        uploads = [children.get("with", {}) for row, children in rows
                   if row.get("uses", "").startswith("actions/upload-artifact@")]
        if (len(downloads) != 1 or downloads[0].get("name") != "ios-native-source-cache"
                or len(uploads) != 1 or not uploads[0].get("path", "").endswith(".json")
                or "evidence" not in uploads[0].get("name", "")
                or uploads[0].get("if-no-files-found") != "error"):
            issues.append(name + ": only same-run sources and diagnostic JSON may transfer")
    if any(token in active_script_content(text) for token in (
            "ci_dependency_gate.py", "ci_dependency_producer.py", "publish_ci_dependency.py",
            "ghcr.io/", "native-core-candidate-", "--probe-unreviewed-host-tools")):
        issues.append("iOS host diagnostic must not qualify, publish or bypass native preflight")
    return issues


def ci_dependency_workflow_issues(text: str) -> list[str]:
    """Keep the child Gate read-only and publication visibly disabled."""
    issues: list[str] = []
    triggers = workflow_trigger_mapping(text)
    blocks = workflow_job_blocks(text)
    needs = workflow_job_needs(text)
    if triggers is None or set(triggers) != {"workflow_call"} or set(blocks) != {"Gate", "Publish"}:
        issues.append("Native dependency workflow must be reusable-only with exact Gate and disabled Publish jobs")
    inputs = workflow_mapping_block(text.splitlines(), "inputs", 4)
    if (inputs is None or set(inputs) != {"mode", "expected-source-sha", "needs-json"}
            or any((fields := workflow_mapping_block(block, key, 6)) is None
                   or fields.get("type", (None,))[0] != "string"
                   or fields.get("required", (None,))[0] != "true"
                   for key, (_, block) in inputs.items())):
        issues.append("Native Gate inputs must require exact parent mode, SHA and GitHub-controlled needs")
    call_block = triggers.get("workflow_call", (None, []))[1] if triggers is not None else []
    outputs = workflow_mapping_block(call_block, "outputs", 4)
    if (outputs is None or {key: (fields or {}).get("value", (None,))[0]
                            for key, (_, block) in outputs.items()
                            for fields in [workflow_mapping_block(block, key, 6)]} != {
                                key: "${{ jobs.Gate.outputs." + key + " }}"
                                for key in ("gate-tar-sha256", "gate-tar-size", "gate-artifact-id")
                            }):
        issues.append("Native Gate must expose exact archive digest, size and independent upload ID")
    def mapping(block, key):
        values = workflow_mapping_block(block, key, 4)
        return None if values is None else {name: value for name, (value, _) in values.items()}

    root_permissions = workflow_mapping_block(text.splitlines(), "permissions", 0)
    if (root_permissions is None or {key: value for key, (value, _) in root_permissions.items()} != CI_DEPENDENCY_CALL_PERMISSIONS
            or mapping(blocks.get("Gate", []), "permissions") != CI_DEPENDENCY_CALL_PERMISSIONS
            or mapping(blocks.get("Publish", []), "permissions") != {"contents": "read"}
            or re.search(r"\bsecrets\b", active_script_content(text))):
        issues.append("Native qualification jobs must not receive package, OIDC, attestation write or inherited secrets")
    gate = blocks.get("Gate", [])
    publish = blocks.get("Publish", [])
    gate_outputs = mapping(gate, "outputs")
    if (needs.get("Gate") != set() or workflow_job_direct_value(gate, "runs-on") != "ubuntu-24.04"
            or workflow_job_direct_value(gate, "if") is not None
            or gate_outputs != {
                "gate-tar-sha256": "${{ steps.archive.outputs.sha256 }}",
                "gate-tar-size": "${{ steps.archive.outputs.size }}",
                "gate-artifact-id": "${{ steps.upload_gate.outputs.artifact-id }}",
            }):
        issues.append("Native Gate must expose only reviewed same-run artifact identities")
    if (needs.get("Publish") != {"Gate"} or workflow_job_direct_value(publish, "runs-on") != "ubuntu-24.04"
            or workflow_job_direct_value(publish, "if") != "${{ inputs.mode == 'publish' }}"):
        issues.append("Native Publisher must require successful Gate and publish mode")
    try:
        gate_steps = [workflow_step_fields(step) for step in workflow_step_blocks(gate)]
        publish_steps = [workflow_step_fields(step) for step in workflow_step_blocks(publish)]
    except ValueError as error:
        return issues + [str(error)]
    if (any(fields.get("if") is not None or fields.get("continue-on-error") not in (None, "false")
            for fields, _ in gate_steps + publish_steps)
            or any(workflow_job_direct_value(block, "continue-on-error") not in (None, "false")
                   for block in (gate, publish))):
        issues.append("Native Gate and Publisher steps must not skip work or ignore failures")
    if (len(gate_steps) != 5 or len(publish_steps) != 1
            or gate_steps[0][0].get("uses") != "actions/checkout@" + REVIEWED_ACTION_REVISIONS["actions/checkout"]
            or gate_steps[0][1].get("with") != {"ref": "${{ inputs.expected-source-sha }}", "persist-credentials": "false"}
            or [fields.get("name") for fields, _ in gate_steps[1:]] != [
                "Validate and filter parent needs",
                "Verify independent full builds and qualify exact candidate bytes",
                "Archive exact eight Gate publisher inputs",
                "Upload immutable same-run Gate evidence",
            ]):
        issues.append("Native Gate must check out exact source and execute only the reviewed qualification steps")
    else:
        filtered, verify, archive, upload = gate_steps[1:]
        filter_lines = filtered[0].get("run", "").splitlines()
        if (filtered[0].get("shell") != "bash"
                or filtered[1].get("env") != {
                    "KLOGG_DEPENDENCY_MODE": "${{ inputs.mode }}",
                    "KLOGG_EXPECTED_SOURCE_SHA": "${{ inputs.expected-source-sha }}",
                    "KLOGG_PARENT_NEEDS_JSON": "${{ inputs.needs-json }}",
                }
                or not all(line in filter_lines for line in (
                    'test "$(git rev-parse HEAD)" = "$GITHUB_SHA"',
                    'test "$KLOGG_EXPECTED_SOURCE_SHA" = "$GITHUB_SHA"',
                    "if not isinstance(needs, dict) or set(needs) != expected:",
                    "if not isinstance(job, dict) or job.get('result') != 'success' or not isinstance(job.get('outputs'), dict):",
                    "del needs['DependencyModePreflight']",
                    "destination.write_text(json.dumps(needs, sort_keys=True, separators=(',', ':')) + '\\n', encoding='utf-8')",
                ))):
            issues.append("Native Gate must authenticate and filter exactly nine successful parent needs")
        if (verify[0].get("shell") != "bash"
                or verify[1].get("env") != {"GH_TOKEN": "${{ github.token }}", "KLOGG_DEPENDENCY_MODE": "${{ inputs.mode }}"}
                or verify[0].get("run") != '''set -euo pipefail
python3 scripts/ci_dependency_gate.py \\
--mode "$KLOGG_DEPENDENCY_MODE" \\
--repo-root "$GITHUB_WORKSPACE" \\
--needs-json "$RUNNER_TEMP/native-gate-needs.json" \\
--output-dir "$RUNNER_TEMP/native-gate-output"'''):
            issues.append("Native Gate must independently verify full signed builds before archiving")
        if (archive[0].get("id") != "archive" or archive[0].get("shell") != "bash"
                or "identity = write_gate_archive(temp / 'native-gate-output', temp / 'native-gate.tar.gz')" not in archive[0].get("run", "")
                or "output.write('sha256=' + identity['sha256'] + '\\n')" not in archive[0].get("run", "")
                or "output.write('size=' + str(identity['size']) + '\\n')" not in archive[0].get("run", "")):
            issues.append("Native Gate must upload exactly the computed archive digest and size")
        if (upload[0].get("id") != "upload_gate"
                or upload[0].get("uses") != "actions/upload-artifact@" + REVIEWED_ACTION_REVISIONS["actions/upload-artifact"]
                or upload[1].get("with") != {
                    "name": "native-gate-${{ github.run_id }}-${{ github.run_attempt }}",
                    "path": "${{ runner.temp }}/native-gate.tar.gz",
                    "if-no-files-found": "error", "compression-level": "0", "retention-days": "7",
                }):
            issues.append("Native Gate must upload exactly one bounded same-run archive")
    if (len(publish_steps) != 1 or publish_steps[0][0].get("shell") != "bash"
            or publish_steps[0][0].get("run") != (
                "echo '::error::Native dependency publication is not implemented; "
                "no registry or release writes are permitted'\nexit 1")):
        issues.append("Native Publisher must fail explicitly without write privileges")
    return issues


def ci_build_environment_mode_issues(text: str) -> list[str]:
    """Model the producer branch without letting skipped jobs satisfy app checks."""
    issues: list[str] = []
    blocks = workflow_job_blocks(text)
    needs = workflow_job_needs(text)
    for job in sorted(CI_BUILD_REQUIRED_JOBS & set(blocks)):
        name = workflow_job_direct_value(blocks[job], "name") or ""
        expected_name = (CI_BUILD_NATIVE_NAME_PREFIX + CI_BUILD_NATIVE_NAMES[job]
                         if job in CI_BUILD_NATIVE_JOBS else CI_BUILD_PRODUCER_NAME_PREFIX)
        # A post-gate publisher is never required validation. Keep its skipped
        # name readable even when GitHub does not evaluate name expressions.
        if job in CI_BUILD_POST_GATE_JOBS:
            fields = workflow_mapping_block(blocks[job], job, 2)
            if fields is None or fields.get("name", (None,))[0] != "Dispatch Continuous publisher":
                issues.append("CI post-gate dispatch must have the stable display name: Dispatch Continuous publisher")
        elif name != expected_name and not (job not in CI_BUILD_NATIVE_JOBS
                                             and name.startswith(expected_name)):
            issues.append("CI producer mode must distinguish every skipped ordinary check name: " + job)
        if job == "ci-gate" and name != CI_BUILD_PRODUCER_NAME_PREFIX + "ci-gate":
            issues.append("CI ordinary required gate name must remain exactly ci-gate")
        expected = (CI_BUILD_ORDINARY_GATE_IF if job == "ci-gate" else
                    CI_BUILD_NATIVE_ROOT_IF if job in CI_BUILD_NATIVE_ROOT_JOBS else
                    CI_BUILD_NATIVE_IF if job in CI_BUILD_NATIVE_JOBS else CI_BUILD_ORDINARY_IF)
        if job != "DispatchContinuous" and workflow_job_direct_value(blocks[job], "if") != expected:
            issues.append("CI job must isolate ordinary and native dependency dispatch: " + job)
        allowed_producers = {"DependencyModePreflight"} if job in CI_BUILD_NATIVE_ROOT_JOBS else set()
        if needs.get(job, set()) & (CI_BUILD_PRODUCER_JOBS - allowed_producers):
            issues.append("CI ordinary jobs must not depend on the environment producer: " + job)
        if job in CI_BUILD_NATIVE_ROOT_JOBS and needs.get(job) != {"DependencyModePreflight"}:
            issues.append("CI native prerequisites must directly require dispatch preflight: " + job)

    dispatch_inputs = workflow_mapping_block(text.splitlines(), "inputs", 4)
    expected_input_names = {"qualification-mode", "environment-mode", "dependency-mode", "expected-source-sha", "analysis-base-sha", *CI_ENVIRONMENT_PRIOR_SOURCE_INPUTS}
    if dispatch_inputs is None or set(dispatch_inputs) != expected_input_names:
        issues.append("CI environment dispatch requires exact mode and source/base inputs")
    else:
        mode_block = dispatch_inputs["environment-mode"][1]
        mode = workflow_mapping_block(mode_block, "environment-mode", 6)
        options = [scalar(line.strip()[2:]) for line in mode_block if line.startswith("          - ")]
        if (mode is None or mode.get("type", (None,))[0] != "choice"
                or mode.get("default", (None,))[0] != "off"
                or mode.get("required", (None,))[0] != "true"
                or options != ["off", "qualify", "publish"]):
            issues.append("CI environment mode must default off with exact off/qualify/publish choices")
        dependency_block = dispatch_inputs["dependency-mode"][1]
        dependency_fields = workflow_mapping_block(dependency_block, "dependency-mode", 6)
        dependency_options = [scalar(line.strip()[2:]) for line in dependency_block if line.startswith("          - ")]
        if (dependency_fields is None or dependency_fields.get("type", (None,))[0] != "choice"
                or dependency_fields.get("default", (None,))[0] != "off"
                or dependency_fields.get("required", (None,))[0] != "true"
                or dependency_options != ["off", "qualify", "publish", "observe-ios-host"]):
            issues.append("CI dependency mode must default off with exact off/qualify/publish/observe choices")
        for pin in ("expected-source-sha", "analysis-base-sha", *CI_ENVIRONMENT_PRIOR_SOURCE_INPUTS):
            pin_fields = workflow_mapping_block(dispatch_inputs[pin][1], pin, 6)
            if (pin_fields is None or pin_fields.get("type", (None,))[0] != "string"
                    or pin_fields.get("required", (None,))[0] != "false"
                    or pin_fields.get("default", (None,))[0] != ""):
                issues.append("CI producer source pins must not change ordinary dispatch defaults: " + pin)

    preflight = blocks.get("EnvironmentModePreflight", [])
    call = blocks.get("EnvironmentProducer", [])
    call_permissions = workflow_mapping_block(call, "permissions", 4)
    call_inputs = workflow_mapping_block(call, "with", 4)
    if (workflow_job_direct_value(call, "uses") != "./.github/workflows/ci-environments.yml"
            or workflow_job_direct_value(call, "if") != "${{ github.event_name == 'workflow_dispatch' && inputs.dependency-mode == 'off' && (inputs.environment-mode == 'qualify' || inputs.environment-mode == 'publish') }}"
            or needs.get("EnvironmentProducer") != {"EnvironmentModePreflight"}
            or any(workflow_job_direct_value(call, field) is not None for field in ("secrets", "runs-on", "steps", "environment", "continue-on-error"))
            or call_permissions is None
            or {key: value for key, (value, _) in call_permissions.items()} != CI_ENVIRONMENT_CALL_PERMISSIONS
            or call_inputs is None
            or {key: value for key, (value, _) in call_inputs.items()} != {
                "mode": "${{ inputs.environment-mode }}", "expected-source-sha": "${{ inputs.expected-source-sha }}",
                "analysis-base-sha": "${{ inputs.analysis-base-sha }}",
                **{name: "${{ inputs." + name + " }}" for name in CI_ENVIRONMENT_PRIOR_SOURCE_INPUTS}}):
        issues.append("CI environment caller must use the exact source-local reusable workflow and narrow permission ceiling")
    permissions = workflow_mapping_block(preflight, "permissions", 4)
    if (workflow_job_direct_value(preflight, "if") != "${{ github.event_name == 'workflow_dispatch' && inputs.environment-mode != 'off' && inputs.dependency-mode == 'off' }}"
            or needs.get("EnvironmentModePreflight") != set()
            or permissions is None or {key: value for key, (value, _) in permissions.items()} != {"contents": "read"}):
        issues.append("CI environment dispatch preflight must be a read-only producer-only root")
    preflight_steps = [workflow_step_fields(step) for step in workflow_step_blocks(preflight)]
    validation = [fields.get("run", "") for fields, _ in preflight_steps
                  if fields.get("name") == "Validate isolated producer mode and exact source" and fields.get("shell") == "bash"]
    required_validation = (
        "environment producer modes cannot combine with release qualification",
        "dispatched source does not match expected-source-sha", "analysis base must precede the qualification source",
        "git merge-base --is-ancestor", "git rev-parse HEAD",
    )
    if len(validation) != 1 or any(marker not in validation[0] for marker in required_validation):
        issues.append("CI environment dispatch must reject release mixing and stale/non-ancestor source pins")
    validation_steps = [step for step in workflow_step_blocks(preflight)
                        if workflow_step_fields(step)[0].get("name") == "Validate isolated producer mode and exact source"]
    expected_prior_env = {"KLOGG_" + name.upper().replace("-", "_"): "${{ inputs." + name + " }}"
                          for name in CI_ENVIRONMENT_PRIOR_SOURCE_INPUTS}
    required_prior_preflight = (
        ["if any(values) and not all(values):", "raise SystemExit('prior source inputs must be all-or-none')"],
        ["if any(not re.fullmatch('[1-9][0-9]*', value) for value in values[:3]):",
         "raise SystemExit('prior source run, artifact and attempt IDs must be positive decimal strings')"],
        ["if not re.fullmatch('[0-9a-f]{40}', values[3]) or values[3] in ('0' * 40, os.environ['GITHUB_SHA']):",
         "raise SystemExit('prior source SHA must be an earlier nonzero full commit SHA')"],
    )
    validation_lines = active_script_content(validation[0]).splitlines() if validation else []
    prior_preflight_covered = all(any(validation_lines[index:index + len(branch)] == branch
                                      for index in range(len(validation_lines) - len(branch) + 1))
                                  for branch in required_prior_preflight)
    if (len(validation_steps) != 1 or not validation
            or workflow_step_fields(validation_steps[0])[1].get("env", {}) != {
                "KLOGG_ENVIRONMENT_MODE": "${{ inputs.environment-mode }}",
                "KLOGG_QUALIFICATION_MODE": "${{ inputs.qualification-mode }}",
                "KLOGG_EXPECTED_SOURCE_SHA": "${{ inputs.expected-source-sha }}",
                "KLOGG_ANALYSIS_BASE_SHA": "${{ inputs.analysis-base-sha }}", **expected_prior_env}
            or not prior_preflight_covered):
        issues.append("CI environment prior source tuple must be all-or-none with strict source identities")

    # The read-only gate requires the exact preflight and producer ancestry;
    # publication remains explicitly disabled in the called workflow.
    dependency = blocks.get("DependencyModePreflight", [])
    dependency_permissions = workflow_mapping_block(dependency, "permissions", 4)
    dependency_steps = [workflow_step_fields(step) for step in workflow_step_blocks(dependency)]
    prior_guards = [(fields, children) for fields, children in dependency_steps
                    if fields.get("name") == "Reject prior environment source inputs outside producer dispatch"]
    required_isolation = ("os.environ['GITHUB_EVENT_NAME'] == 'workflow_dispatch'",
                          "os.environ['KLOGG_ENVIRONMENT_MODE'] in ('qualify', 'publish')",
                          "os.environ['KLOGG_DEPENDENCY_MODE'] == 'off'")
    prior_lines = active_script_content(prior_guards[0][0].get("run", "")).splitlines() if prior_guards else []
    required_rejection = ["if not producer and any(os.environ[name] for name in prior):",
                          "raise SystemExit('prior source inputs are restricted to environment producer dispatch')"]
    if (len(prior_guards) != 1 or prior_guards[0][0].get("shell") != "bash"
            or prior_guards[0][0].get("if") is not None
            or prior_guards[0][1].get("env") != {"KLOGG_ENVIRONMENT_MODE": "${{ inputs.environment-mode }}",
                                                 "KLOGG_DEPENDENCY_MODE": "${{ inputs.dependency-mode }}", **expected_prior_env}
            or any(marker not in active_script_content(prior_guards[0][0].get("run", "")) for marker in required_isolation)
            or not any(prior_lines[index:index + 2] == required_rejection
                       for index in range(len(prior_lines) - 1))):
        issues.append("CI ordinary and dependency events must reject prior source input leakage")
    native_active = "${{ github.event_name == 'workflow_dispatch' && inputs.dependency-mode != 'off' }}"
    native_inactive = "${{ github.event_name != 'workflow_dispatch' || inputs.dependency-mode == 'off' }}"
    noops = [fields for fields, _ in dependency_steps
             if fields.get("name") == "Inactive native dependency preflight"]
    validations = [fields for fields, _ in dependency_steps
                   if fields.get("name") == "Validate isolated dependency mode and exact source"]
    checkouts = [(fields, children) for fields, children in dependency_steps
                 if fields.get("uses", "").startswith("actions/checkout@")]
    dependency_scripts = [fields.get("run", "") for fields in validations
                          if fields.get("shell") == "bash"]
    dependency_env = [workflow_mapping_block(step, "env", 8) for step in workflow_step_blocks(dependency)
                      if workflow_step_fields(step)[0].get("name") == "Validate isolated dependency mode and exact source"]
    required_script = (
        "os.environ['KLOGG_DEPENDENCY_MODE'] not in ('qualify', 'publish', 'observe-ios-host')",
        "os.environ['KLOGG_DEPENDENCY_MODE'] == 'observe-ios-host'",
        "os.environ['GITHUB_REF'] in ('refs/heads/master', 'refs/heads/main')",
        "iOS host observation requires a non-default branch",
        "os.environ['KLOGG_ENVIRONMENT_MODE'] != 'off'",
        "dependency-mode cannot combine with environment-mode",
        "os.environ['KLOGG_QUALIFICATION_MODE'] != 'validation'",
        "dependency-mode cannot combine with release qualification",
        "os.environ['GITHUB_REPOSITORY'] != 'ZEACENT/klogg'",
        "os.environ['GITHUB_REF'].startswith('refs/heads/')",
        "dependency production requires a canonical repository branch",
        "re.fullmatch('[0-9a-f]{40}', source)",
        "source == '0' * 40",
        "source != os.environ['GITHUB_SHA']",
        "dispatched source does not match expected-source-sha",
        "git rev-parse HEAD",
    )
    required_branches = (
        "if (os.environ['KLOGG_DEPENDENCY_MODE'] == 'observe-ios-host'\nand os.environ['GITHUB_REF'] in ('refs/heads/master', 'refs/heads/main')):\nraise SystemExit('iOS host observation requires a non-default branch')",
        "if os.environ['KLOGG_ENVIRONMENT_MODE'] != 'off':\nraise SystemExit('dependency-mode cannot combine with environment-mode')",
        "if os.environ['KLOGG_QUALIFICATION_MODE'] != 'validation':\nraise SystemExit('dependency-mode cannot combine with release qualification')",
        "if os.environ['GITHUB_REPOSITORY'] != 'ZEACENT/klogg' or not os.environ['GITHUB_REF'].startswith('refs/heads/'):\nraise SystemExit('dependency production requires a canonical repository branch')",
        "if not re.fullmatch('[0-9a-f]{40}', source) or source == '0' * 40:\nraise SystemExit('expected-source-sha must be an explicit nonzero full commit SHA')",
        "if source != os.environ['GITHUB_SHA']:\nraise SystemExit('dispatched source does not match expected-source-sha')",
        "test \"$(git rev-parse HEAD)\" = \"$KLOGG_EXPECTED_SOURCE_SHA\"",
    )
    dependency_lines = active_script_content(dependency_scripts[0]).splitlines() if len(dependency_scripts) == 1 else []
    def contains_active_lines(pattern: str) -> bool:
        lines = pattern.splitlines()
        return any(dependency_lines[index:index + len(lines)] == lines
                   for index in range(len(dependency_lines) - len(lines) + 1))

    if (workflow_job_direct_value(dependency, "if") is not None
            or len(noops) != 1 or noops[0].get("if") != native_inactive
            or active_script_content(noops[0].get("run", "")) != ":"
            or len(validations) != 1 or validations[0].get("if") != native_active
            or len(checkouts) != 1 or checkouts[0][0].get("if") != native_active
            or needs.get("DependencyModePreflight") != set()
            or workflow_job_direct_value(dependency, "runs-on") != "ubuntu-24.04"
            or dependency_permissions is None
            or {key: value for key, (value, _) in dependency_permissions.items()} != {"contents": "read"}
            or len(dependency_scripts) != 1 or len(dependency_env) != 1
            or dependency_env[0] is None
            or {key: value for key, (value, _) in dependency_env[0].items()} != {
                "KLOGG_DEPENDENCY_MODE": "${{ inputs.dependency-mode }}",
                "KLOGG_ENVIRONMENT_MODE": "${{ inputs.environment-mode }}",
                "KLOGG_QUALIFICATION_MODE": "${{ inputs.qualification-mode }}",
                "KLOGG_EXPECTED_SOURCE_SHA": "${{ inputs.expected-source-sha }}",
            }
            or any(marker not in active_script_content(dependency_scripts[0]) for marker in required_script)
            or "exit 1" in active_script_content(dependency_scripts[0])
            or not all(contains_active_lines(branch) for branch in required_branches)
            or not any(fields.get("uses") == "actions/checkout@" + REVIEWED_ACTION_REVISIONS["actions/checkout"]
                       and children.get("with") == {"ref": "${{ github.sha }}", "persist-credentials": "false"}
                       for fields, children in checkouts)):
        issues.append("CI dependency dispatch must reject mixed modes, noncanonical or stale source")

    gate = blocks.get("DependencyGate", [])
    gate_permissions = workflow_mapping_block(gate, "permissions", 4)
    gate_inputs = workflow_mapping_block(gate, "with", 4)
    if (workflow_job_direct_value(gate, "uses") != "./.github/workflows/ci-dependencies.yml"
            or workflow_job_direct_value(gate, "if") != "${{ github.event_name == 'workflow_dispatch' && (inputs.dependency-mode == 'qualify' || inputs.dependency-mode == 'publish') }}"
            or needs.get("DependencyGate") != ({"DependencyModePreflight"} | (CI_BUILD_NATIVE_JOBS - CI_BUILD_NATIVE_ROOT_JOBS))
            or gate_permissions is None
            or {key: value for key, (value, _) in gate_permissions.items()} != CI_DEPENDENCY_CALL_PERMISSIONS
            or gate_inputs is None
            or {key: value for key, (value, _) in gate_inputs.items()} != {
                "mode": "${{ inputs.dependency-mode }}",
                "expected-source-sha": "${{ inputs.expected-source-sha }}",
                "needs-json": "${{ toJSON(needs) }}",
            }
            or any(workflow_job_direct_value(gate, field) is not None
                   for field in ("secrets", "runs-on", "steps", "environment", "continue-on-error"))):
        issues.append("CI dependency caller must require exact eight producer results and read-only local Gate")
    observer = blocks.get("IosHostEvidence", [])
    observer_permissions = workflow_mapping_block(observer, "permissions", 4)
    observer_inputs = workflow_mapping_block(observer, "with", 4)
    if (workflow_job_direct_value(observer, "uses") != "./.github/workflows/ci-ios-host-evidence.yml"
            or workflow_job_direct_value(observer, "if") != "${{ github.event_name == 'workflow_dispatch' && inputs.dependency-mode == 'observe-ios-host' && needs.DependencyModePreflight.result == 'success' }}"
            or needs.get("IosHostEvidence") != {"DependencyModePreflight"}
            or observer_permissions is None
            or {key: value for key, (value, _) in observer_permissions.items()} != {
                "contents": "read", "actions": "read"}
            or observer_inputs is None
            or {key: value for key, (value, _) in observer_inputs.items()} != {
                "expected-source-sha": "${{ inputs.expected-source-sha }}"}
            or any(workflow_job_direct_value(observer, key) is not None for key in (
                "secrets", "runs-on", "steps", "environment", "continue-on-error"))):
        issues.append("CI iOS host observer must call only the isolated read-only workflow after exact preflight")
    return issues


def ci_build_adb_source_transport_issues(text: str) -> list[str]:
    """Keep ordinary CI source imports isolated from dispatch and failed cache hits."""
    issue = "ADB ordinary source transport must be read-only, ancestry-aware, and fail closed"
    job = workflow_job_blocks(text).get("PrefetchAdbHelperSources")
    if job is None:
        return [issue]
    permissions = workflow_mapping_block(job, "permissions", 4)
    if (permissions is None or {key: value for key, (value, _) in permissions.items()}
            != {"contents": "read", "actions": "read"}):
        return [issue]
    steps = [workflow_step_fields(step) for step in
             workflow_job_steps(text).get("PrefetchAdbHelperSources", [])]
    checkouts = [children.get("with", {}) for fields, children in steps
                 if fields.get("uses", "").startswith("actions/checkout@")]
    prefetch = [(fields, children) for fields, children in steps
                if fields.get("name") == "Prefetch and hash immutable ADB sources"]
    if (checkouts != [{"persist-credentials": "false", "fetch-depth": "0"}]
            or len(prefetch) != 1):
        return [issue]
    fields, children = prefetch[0]
    environment = children.get("env", {})
    if (fields.get("shell") != "bash"
            or environment.get("GH_TOKEN") != "${{ github.token }}"
            or environment.get("KLOGG_ADB_SOURCE_EVENT") != "${{ github.event_name }}"):
        return [issue]
    script = active_script_content(fields.get("run", ""))
    required = (
        'if [[ "$KLOGG_ADB_SOURCE_CACHE_MATCHED_KEY" == "$KLOGG_ADB_SOURCE_CACHE_EXACT_KEY" ]]; then\n'
        'echo "::error::The exact ADB source cache failed verification; delete the immutable cache entry before retrying"\n'
        'exit 1\nfi',
        'if [[ "$cache_usable" != "true" ]]; then\n'
        'rm -rf "$adb_source_cache_root"\ntransport_status=2\n'
        'if [[ "$KLOGG_ADB_SOURCE_EVENT" == "pull_request" || "$KLOGG_ADB_SOURCE_EVENT" == "push" ]]; then\n'
        'if python3 scripts/ci_adb_source_transport.py \\\n'
        '--lock packaging/adb/adb-helper.lock.json \\\n'
        '--repo-root "$GITHUB_WORKSPACE" \\\n'
        '--download-root "$adb_source_cache_root"; then\n'
        'transport_status=0\nelse\ntransport_status=$?\nfi\n'
        'elif [[ "$KLOGG_ADB_SOURCE_EVENT" != "workflow_dispatch" ]]; then\n'
        'echo "::error::Unsupported ADB source prefetch event: $KLOGG_ADB_SOURCE_EVENT"\n'
        'exit 1\nfi\n'
        'if [[ "$transport_status" -eq 2 ]]; then\n'
        'python3 scripts/prefetch_adb_source_closure.py \\\n'
        '--lock packaging/adb/adb-helper.lock.json \\\n'
        '--download-root "$adb_source_cache_root" \\\n'
        '--workers 2 \\\n'
        '--max-cache-bytes "$KLOGG_ADB_SOURCE_CACHE_MAX_BYTES"\n'
        'elif [[ "$transport_status" -eq 0 ]]; then\n'
        'python3 scripts/prefetch_adb_helper_sources.py \\\n'
        '--lock packaging/adb/adb-helper.lock.json \\\n'
        '--download-root "$adb_source_cache_root" \\\n'
        '--offline \\\n'
        '--max-cache-bytes "$KLOGG_ADB_SOURCE_CACHE_MAX_BYTES"\n'
        'else\nexit "$transport_status"\nfi\nfi',
    )
    if (any(fragment not in script for fragment in required)
            or script.count("python3 scripts/ci_adb_source_transport.py") != 1
            or script.count("python3 scripts/prefetch_adb_helper_sources.py") != 2
            or script.count("python3 scripts/prefetch_adb_source_closure.py") != 1):
        return [issue]
    return []


def native_overlap_workflow_issues(text: str, job: str, *, platform: str = "macOS") -> list[str]:
    """Replace a scheduler dependency only with authenticated, gated finalization."""
    message = f"{job}: early compilation requires same-run native IDs and mandatory finalization before publication"
    profiles = {"macOS": {"MacPackages", "MacArmPackages"}, "Windows": {"WindowsPackages"}}
    if job not in profiles.get(platform, set()):
        return [message]
    windows = platform == "Windows"
    package_if = "${{ env.KLOGG_PACKAGE_ENABLED == 'true' }}"
    ready_command = ('python3 scripts/ci_native_rendezvous.py --platform Windows --architecture x86_64 '
                     '--receipt "$RUNNER_TEMP/native-ready.json"' if windows else
                     'python3 scripts/ci_native_rendezvous.py --architecture "$KLOGG_IOS_ARCHITECTURE" '
                     '--receipt "$RUNNER_TEMP/native-ready.json"')
    try:
        raw_steps = workflow_job_steps(text).get(job, [])
        if any(not workflow_step_direct_fields_are_unique(step) for step in raw_steps):
            return [message]
        rows = [workflow_step_fields(step) for step in raw_steps]
        builds = [(i, fields, children.get("with", {})) for i, (fields, children) in enumerate(rows)
                  if fields.get("uses") == "./.github/actions/agent-build"]
        ready = [(i, fields, children) for i, (fields, children) in enumerate(rows)
                 if fields.get("id") == "native-ready"]
        if len(builds) != 2 or len(ready) != 1:
            return [message]
        (prepare, first, first_options), (finalize, final, final_options) = builds
        wait, rendezvous, settings = ready[0]
        if (not prepare < wait < finalize or first.get("if") != package_if
                or first_options != {"phase": "prepare"}
                or rendezvous.get("if") != package_if or rendezvous.get("shell") != "bash"
                or settings.get("env") != {"GH_TOKEN": "${{ github.token }}"}
                or " ".join(active_script_content(rendezvous.get("run", "")).split()) != ready_command
                or final_options != {"phase": "${{ env.KLOGG_PACKAGE_ENABLED == 'true' && 'finalize' || 'full' }}",
                                     "native-receipt": "${{ runner.temp }}/native-ready.json"}
                or final.get("if") is not None
                or any("continue-on-error" in fields for fields in (first, rendezvous, final))):
            return [message]
        expected_ids = {"adb-artifact-id", "support-artifact-id"}
        if not windows:
            expected_ids.add("ios-artifact-id")
        downloads = []
        for i, (fields, children) in enumerate(rows):
            options = children.get("with", {})
            for name in expected_ids:
                if options.get("artifact-ids") == "${{ steps.native-ready.outputs." + name + " }}":
                    if (not wait < i < finalize or fields.get("if") != package_if
                            or fields.get("uses") != "actions/download-artifact@" + REVIEWED_ACTION_REVISIONS["actions/download-artifact"]
                            or options.get("merge-multiple") != "true" or "name" in options
                            or "continue-on-error" in fields):
                        return [message]
                    downloads.append(name)
        if len(downloads) != len(expected_ids) or set(downloads) != expected_ids:
            return [message]
        verifiers = [("Verify target-bound ADB helper checksum envelope and provenance", "scripts/verify_adb_helper_envelope.py")]
        if not windows:
            verifiers.append(("Verify target-bound iOS native checksum envelope and Mach-O closure", "scripts/verify_ios_native_stack.py"))
        for name, verifier in verifiers:
            checks = [(i, fields) for i, (fields, _) in enumerate(rows) if fields.get("name") == name]
            if (len(checks) != 1 or not wait < checks[0][0] < finalize
                    or checks[0][1].get("if") != package_if or "continue-on-error" in checks[0][1]
                    or (windows and checks[0][1].get("shell") != "bash")
                    or verifier not in active_script_content(checks[0][1].get("run", ""))):
                return [message]
            if windows:
                expected = (
                    'set -euo pipefail\n'
                    'artifact_root="${{ github.workspace }}/prefetch_artifacts/adb-helper"\n'
                    'python3 scripts/verify_adb_helper_envelope.py \\\n'
                    '--lock packaging/adb/adb-helper.lock.json \\\n'
                    '--artifact-root "$artifact_root" \\\n'
                    '--expected-target "${{ env.KLOGG_ADB_HELPER_TARGET }}"\n'
                    'if [ "$GITHUB_EVENT_NAME" != "pull_request" ]; then\n'
                    'gh attestation verify "$artifact_root/SHA256SUMS" \\\n'
                    '--repo "$GITHUB_REPOSITORY"\nfi')
                if " ".join(active_script_content(checks[0][1].get("run", "")).split()) != " ".join(expected.split()):
                    return [message]
        tests = [i for i, (fields, _) in enumerate(rows) if fields.get("uses") == "./.github/actions/agent-run-tests"]
        package_action = "./.github/actions/agent-package-win" if windows else "./.github/actions/agent-package-mac"
        package = [i for i, (fields, _) in enumerate(rows) if fields.get("uses") == package_action]
        expected_package_if = "${{ steps.run-tests.outcome == 'success' && env.KLOGG_PACKAGE_ENABLED == 'true' }}" if windows else package_if
        if (len(tests) != 1 or len(package) != 1 or not finalize < tests[0] < package[0]
                or rows[tests[0]][0].get("if") is not None
                or rows[package[0]][0].get("if") != expected_package_if
                or "continue-on-error" in rows[package[0]][0]):
            return [message]
        if windows:
            guards = [(i, fields) for i, (fields, _) in enumerate(rows) if fields.get("name") == "Verify Windows native overlap"]
            setups = [i for i, (fields, _) in enumerate(rows) if fields.get("uses") == "./.github/actions/setup-msvc"]
            caches = [i for i, (fields, _) in enumerate(rows) if fields.get("id") == "windows-cache"]
            activations = [i for i, (fields, _) in enumerate(rows) if fields.get("id") == "activate-windows-cache"]
            if (len(guards) != 1 or len(setups) != 1 or len(caches) != 1 or len(activations) != 1
                    or not setups[0] < guards[0][0] < caches[0] < activations[0] < prepare
                    or guards[0][1].get("shell") != "pwsh" or "if" in guards[0][1]
                    or "continue-on-error" in guards[0][1]
                    or guards[0][1].get("run", "").strip() !=
                       "python -I tests/scripts/test_ci_native_overlap.py WindowsNativeOverlapTests\nexit $LASTEXITCODE"):
                return [message]
            failure = [(i, fields) for i, (fields, _) in enumerate(rows) if fields.get("name") == "Fail when tests fail"]
            if (rows[tests[0]][0].get("id") != "run-tests"
                    or rows[tests[0]][0].get("continue-on-error") != "true"
                    or len(failure) != 1 or not tests[0] < failure[0][0] < package[0]
                    or failure[0][1].get("if") != "${{ always() && steps.run-tests.outcome == 'failure' }}"
                    or failure[0][1].get("run", "").strip() != "exit 1"
                    or "continue-on-error" in failure[0][1]):
                return [message]
        elif "continue-on-error" in rows[tests[0]][0]:
            return [message]
        native_phase_end = -1
        if job == "MacArmPackages":
            # The folded arm64 producers (checked by ci_build_arm64_fold_issues)
            # save their own verified native caches before the app build starts.
            handoffs = [i for i, (fields, _) in enumerate(rows) if fields.get("name") == CI_BUILD_ARM64_HANDOFF_STEP]
            if len(handoffs) != 1 or not handoffs[0] < prepare:
                return [message]
            native_phase_end = handoffs[0]
        for i, (fields, children) in enumerate(rows):
            uses = fields.get("uses", "")
            if (uses in {"./.github/actions/save-verified-compiler-cache", "./.github/actions/export-compiler-object-artifact",
                         "./.github/actions/upload-release-artifact"} and native_phase_end < i <= package[0]):
                return [message]
            if prepare < i < finalize and uses.startswith("actions/upload-artifact@"):
                return [message]
    except (KeyError, TypeError, ValueError):
        return [message]
    return []


def ci_build_arm64_fold_issues(text: str) -> list[str]:
    """Keep the folded macOS arm64 producers byte-identical to the shared anchors.

    GitHub frequently fails to acquire capacity-constrained macos-26 runners, so
    arm64 builds ADB + iOS (+ package in ordinary runs) in a single job. Both
    arm64 jobs must compose exactly the reviewed x86_64 producer and package
    steps, so no step can drift or be silently omitted.
    """
    issues: list[str] = []
    blocks = workflow_job_blocks(text)
    try:
        steps = workflow_job_steps(text)
    except ValueError as error:
        return [str(error)]
    adb = steps.get("BuildAdbMacX64", [])
    ios = steps.get("BuildIosNativeX64", [])
    mac = steps.get("MacPackages", [])
    if not adb or not ios or not mac:
        return ["CI arm64 fold requires the reviewed x86_64 ADB, iOS and package step lists"]
    native = blocks.get(CI_BUILD_ARM64_NATIVE_JOB, [])
    needs = workflow_job_needs(text)
    outputs = workflow_mapping_block(native, "outputs", 4)
    expected_outputs = {
        "adb_artifact_id": "${{ steps.upload_candidate.outputs.artifact-id }}",
        "adb_candidate_sha256": "${{ steps.candidate.outputs.candidate-sha256 }}",
        "adb_archive_sha256": "${{ steps.candidate.outputs.archive-sha256 }}",
        "adb_full_artifact_id": "${{ steps.upload_full.outputs.artifact-id }}",
        "ios_artifact_id": "${{ steps.ios_upload_candidate.outputs.artifact-id }}",
        "ios_candidate_sha256": "${{ steps.ios_candidate.outputs.candidate-sha256 }}",
        "ios_archive_sha256": "${{ steps.ios_candidate.outputs.archive-sha256 }}",
        "ios_full_artifact_id": "${{ steps.resolve_full_artifact.outputs.artifact-id }}",
    }
    if (workflow_job_direct_value(native, "if") != CI_BUILD_NATIVE_ONLY_IF
            or workflow_job_direct_value(native, "name") != CI_BUILD_NATIVE_NAME_PREFIX + CI_BUILD_ARM64_NATIVE_NAME
            or workflow_job_direct_value(native, "runs-on") != "macos-26"
            or workflow_job_direct_value(native, "permissions") != "*artifact_attestation_permissions"
            or needs.get(CI_BUILD_ARM64_NATIVE_JOB) != {"BuildAdbHelperLegalAssets", "SaveVersion", "PrefetchIosNativeSources"}
            or outputs is None
            or {key: value for key, (value, _) in outputs.items()} != expected_outputs
            or steps.get(CI_BUILD_ARM64_NATIVE_JOB) != adb + ios[1:]):
        issues.append("CI dependency-mode arm64 producers must run the exact shared ADB and iOS steps on one macos-26 runner")
    package = blocks.get("MacArmPackages", [])
    rows = steps.get("MacArmPackages", [])
    handoff = [index for index, step in enumerate(rows)
               if workflow_step_fields(step)[0].get("name") == CI_BUILD_ARM64_HANDOFF_STEP]
    folded = (len(handoff) == 1
              and rows[:handoff[0]] == mac[:1] + adb[1:] + ios[1:]
              and rows[handoff[0] + 1:] == mac[1:])
    if (not folded
            or workflow_job_direct_value(package, "runs-on") != "macos-26"
            or workflow_job_direct_value(package, "permissions") != "*artifact_attestation_permissions"
            or not {"BuildAdbHelperLegalAssets", "PrefetchIosNativeSources"} <= needs.get("MacArmPackages", set())):
        issues.append("CI MacArmPackages must fold the exact shared ADB and iOS producer steps before packaging")
    elif "KLOGG_IN_JOB_ADB_ARTIFACT_ID" not in "\n".join(rows[handoff[0]]):
        issues.append("CI MacArmPackages must hand exact in-job native artifact IDs to the rendezvous")
    return issues


def ci_build_workflow_issues(text: str) -> list[str]:
    issues: list[str] = []
    active = active_script_content(text)
    if (
        "env.KLOGG_PACKAGE_ENABLED != 'false'" in active
        or '"${{ env.KLOGG_PACKAGE_ENABLED }}" != "false"' in active
    ):
        issues.append("CI package enablement must fail closed on missing configuration")
    trigger_prefix = text.split("jobs:", 1)[0]
    push_section = trigger_prefix.partition("  push:")[2].partition("  pull_request:")[0]
    if any(
        strip_yaml_comment(line).startswith("paths-ignore:")
        for line in push_section.splitlines()
    ):
        issues.append("master pushes must not skip CI Build by path")
    if re.search(r"(?m)^\s*push:\s*\{[^}]*paths-ignore", trigger_prefix):
        issues.append("master pushes must not skip CI Build by path")
    needs = workflow_job_needs(text)
    expected_jobs = CI_BUILD_REQUIRED_JOBS | CI_BUILD_PRODUCER_JOBS
    missing_jobs = expected_jobs - set(needs)
    unexpected_jobs = set(needs) - expected_jobs
    for job in sorted(missing_jobs):
        issues.append(f"CI build workflow must define job {job}")
    if unexpected_jobs:
        issues.append(
            "CI build workflow contains unmodeled jobs outside the reviewed gate: "
            + ", ".join(sorted(unexpected_jobs))
        )

    if "PrefetchDeps" in needs:
        issues.append("CI build workflow must split the monolithic PrefetchDeps job")

    try:
        ancestors = {
            job: workflow_job_ancestors(needs, job)
            for job in needs
        }
    except ValueError as error:
        issues.append(str(error))
        return issues

    job_blocks = workflow_job_blocks(text)
    for job, expected in CI_BUILD_PACKAGE_ENABLEMENT.items():
        if job not in job_blocks:
            continue
        configured = workflow_job_condition_values(job_blocks[job]).get(
            "klogg_package_enabled"
        )
        if configured != {expected}:
            issues.append(
                f"CI job {job} must explicitly set KLOGG_PACKAGE_ENABLED to {expected}"
            )
    try:
        job_steps = workflow_job_steps(text)
    except ValueError as error:
        issues.append(str(error))
        return issues
    runtime_native_jobs = set()
    for job, platform in (("MacPackages", "macOS"), ("MacArmPackages", "macOS"), ("WindowsPackages", "Windows")):
        rows = [workflow_step_fields(step)[0] for step in job_steps.get(job, [])]
        if any(fields.get("id") == "native-ready" for fields in rows):
            overlap_issues = native_overlap_workflow_issues(text, job, platform=platform)
            issues.extend(overlap_issues)
            if not overlap_issues:
                runtime_native_jobs.add(job)
    for consumer, producers in CI_BUILD_REQUIRED_MOBILE_ANCESTORS.items():
        if consumer not in needs or consumer in runtime_native_jobs:
            continue
        missing_producers = producers - ancestors[consumer]
        for producer in sorted(missing_producers):
            issues.append(
                f"CI native artifact producer {producer} must be an ancestor of {consumer}"
            )
    for job in CI_BUILD_ROOT_JOBS & set(needs):
        if needs[job]:
            issues.append(
                f"CI early fan-out job {job} must remain a root parallel to "
                f"{RELEASE_QUALIFICATION_PREFLIGHT}"
            )

    for job, direct_dependencies in needs.items():
        block = "\n".join(job_blocks.get(job, []))
        output_dependencies = set(
            re.findall(r"needs\.([A-Za-z0-9_-]+)\.outputs\.", block)
        )
        for dependency in sorted(output_dependencies - direct_dependencies):
            issues.append(
                f"CI build job {job} references outputs from {dependency} without a direct need"
            )
        for dependency in direct_dependencies - output_dependencies:
            other_ancestors: set[str] = set()
            for other in direct_dependencies - {dependency}:
                other_ancestors.add(other)
                other_ancestors.update(ancestors.get(other, set()))
            if dependency in other_ancestors and job != "DependencyGate":
                issues.append(
                    f"CI build job {job} directly needs transitive ancestor {dependency}"
                )

    gate = "ci-gate"
    # The producer is an explicitly modeled alternate event branch, never an
    # ordinary validation ancestor or a replacement for its required gate.
    validation_jobs = set(needs) - {gate} - CI_BUILD_POST_GATE_JOBS - CI_BUILD_PRODUCER_JOBS
    if gate in needs:
        consumed_before_gate = {
            dependency
            for job, dependencies in needs.items()
            if job in validation_jobs
            for dependency in dependencies
        }
        terminal_jobs = validation_jobs - consumed_before_gate
        if needs[gate] != terminal_jobs:
            issues.append(
                "CI gate must directly need exactly terminal validation jobs, got "
                f"{sorted(needs[gate])}, expected {sorted(terminal_jobs)}"
            )
        missing_from_gate = validation_jobs - ancestors[gate]
        if missing_from_gate:
            issues.append(
                "CI gate does not cover jobs: " + ", ".join(sorted(missing_from_gate))
            )
    for job in CI_BUILD_POST_GATE_JOBS & set(needs):
        if needs[job] != {gate}:
            issues.append(f"CI post-gate job {job} must directly need only {gate}")
        if validation_jobs - ancestors[job]:
            issues.append(f"CI post-gate job {job} must run after the complete CI gate")

    try:
        artifact_records = workflow_artifact_records(text)
        artifacts = workflow_artifact_actions(text)
        issues.extend(windows_test_diagnostics_issues(text))
    except ValueError as error:
        issues.append(str(error))
        return issues
    # The reviewed rendezvous binds this logical artifact to an immutable ID.
    # Its exact ID expression, condition and verification order were checked above.
    for job in runtime_native_jobs:
        artifact = "adb-helper-package-support"
        artifacts[job]["downloads"].add(artifact)
        artifact_records.setdefault(job, []).append((
            "downloads", artifact, CI_BUILD_ARTIFACT_CONDITIONS[(job, "downloads", artifact)]))
    for artifact, producer in CI_BUILD_ARTIFACT_PRODUCERS.items():
        owners = {
            job
            for job, job_actions in artifacts.items()
            if artifact in job_actions["uploads"]
        }
        if owners - CI_BUILD_ALTERNATE_ARTIFACT_PRODUCERS.get(artifact, set()) != {producer}:
            issues.append(
                f"CI artifact {artifact} must be uploaded only by {producer}, got {sorted(owners)}"
            )

    for consumer, job_actions in artifacts.items():
        for artifact in job_actions["downloads"]:
            producer = CI_BUILD_ARTIFACT_PRODUCERS.get(artifact)
            if producer is None or producer not in needs or consumer not in needs:
                continue
            if (producer not in workflow_job_ancestors(needs, consumer)
                    and not (consumer in runtime_native_jobs and artifact == "adb-helper-package-support")):
                issues.append(
                    f"CI artifact {artifact} producer {producer} must be an ancestor of {consumer}"
                )

    for artifact, consumers in CI_BUILD_REQUIRED_ARTIFACT_CONSUMERS.items():
        for consumer in consumers:
            if artifact not in artifacts.get(consumer, {}).get("downloads", set()):
                issues.append(f"CI job {consumer} must download artifact {artifact}")
    for consumer, job_actions in artifacts.items():
        for artifact in job_actions["downloads"]:
            allowed_consumers = CI_BUILD_REQUIRED_ARTIFACT_CONSUMERS.get(artifact)
            if allowed_consumers is not None and consumer not in allowed_consumers:
                issues.append(
                    f"CI job {consumer} must not download artifact {artifact}"
                )

    expected_steps = {
        (producer, "uploads", artifact)
        for artifact, producer in CI_BUILD_ARTIFACT_PRODUCERS.items()
    }
    expected_steps.update(
        (producer, "uploads", artifact)
        for artifact, producers in CI_BUILD_ALTERNATE_ARTIFACT_PRODUCERS.items()
        for producer in producers
    )
    expected_steps.update(
        (consumer, "downloads", artifact)
        for artifact, consumers in CI_BUILD_REQUIRED_ARTIFACT_CONSUMERS.items()
        for consumer in consumers
    )
    for job, kind, artifact in expected_steps:
        conditions = [
            condition
            for record_kind, record_artifact, condition in artifact_records.get(job, [])
            if record_kind == kind and record_artifact == artifact
        ]
        expected_condition = CI_BUILD_ARTIFACT_CONDITIONS.get((job, kind, artifact))
        if conditions != [expected_condition]:
            issues.append(
                f"CI artifact step {job} {kind} {artifact} must use condition "
                f"{expected_condition!r}, got {conditions!r}"
            )

    job_blocks = workflow_job_blocks(text)
    if workflow_job_direct_value(job_blocks.get("ci-gate", []), "if") != CI_BUILD_ORDINARY_GATE_IF:
        issues.append("CI gate must run with if: always() for ordinary events only")
    issues.extend(ci_build_environment_mode_issues(text))
    issues.extend(ci_build_adb_source_transport_issues(text))
    issues.extend(ci_build_arm64_fold_issues(text))
    for job in WINDOWS_TEST_JOBS:
        environment = workflow_mapping_block(job_blocks.get(job, []), "env", 4)
        if environment is None or environment.get("KLOGG_CONFIG_ARCH", (None,))[0] != "x64":
            issues.append(f"Windows architecture must be explicitly x64 in {job}")
    for job in (
        "LinuxPackages",
        "LinuxSanitizers",
        "LinuxTsan",
        "MacPackages",
        "MacArmPackages",
        "MacSanitizers",
        "WindowsPackages",
        "WindowsAsan",
        "ci-gate",
    ):
        continue_on_error = workflow_job_direct_value(
            job_blocks.get(job, []), "continue-on-error"
        )
        if continue_on_error not in {None, "false"}:
            issues.append(f"CI build job {job} must not continue on error")

    adb_prefetch = job_blocks.get("PrefetchAdbHelperSources", [])
    adb_prefetch_active = "\n".join(
        active
        for line in adb_prefetch
        if (active := strip_yaml_comment(line))
    )
    if (
        "KLOGG_VERSION" in adb_prefetch_active
        or "build_adb_helper_legal_assets.py" in adb_prefetch_active
    ):
        issues.append("ADB source prefetch must not generate version-bound legal assets")

    ios_prefetch_count = sum(
        "prefetch_ios_native_sources.py" in run_block
        for block in job_blocks.values()
        for run_block in workflow_run_blocks("\n".join(block))
    )
    if ios_prefetch_count != 1:
        issues.append("iOS native sources must be prefetched exactly once")

    active_text = "\n".join(
        active for line in text.splitlines() if (active := strip_yaml_comment(line))
    )
    windows_block = job_blocks.get("WindowsPackages", [])
    windows_job_condition = workflow_job_direct_value(windows_block, "if") or ""
    if windows_job_condition == CI_BUILD_ORDINARY_IF:
        windows_job_condition = "!contains(github.event.head_commit.message, '[skip ci]')"
    windows_steps = workflow_job_steps(text).get("WindowsPackages", [])
    # Any of event_name / github.ref / inputs.qualification-mode in the
    # condition can suppress pull-request validation runs, so all three count
    # as gating here (PR #75 review: an event-only check missed ref gating).
    pr_suppression_tokens = ("github.event_name", "github.ref", "inputs.qualification-mode")
    validation_is_event_gated = any(
        token in windows_job_condition for token in pr_suppression_tokens
    )
    transport_is_publish_only = True
    saw_transport = False
    for step in windows_steps:
        fields, children = workflow_step_fields(step)
        uses = fields.get("uses", "")
        condition = fields.get("if", "")
        if uses == "./.github/actions/agent-package-win":
            validation_is_event_gated = validation_is_event_gated or any(
                token in condition for token in pr_suppression_tokens
            )
        upload = children.get("with", {})
        upload_name = upload.get("name", "")
        upload_path = upload.get("path", "").replace("\\", "/")
        is_package_upload = uses.startswith("actions/upload-artifact@") and (
            upload_name.startswith(("packages-", "symbols-"))
            or "/packages/" in upload_path
            or "/symbols/" in upload_path
        )
        if is_package_upload:
            saw_transport = True
            transport_is_publish_only = (
                transport_is_publish_only
                and artifact_condition_is_publish_only(condition)
            )
    if validation_is_event_gated:
        issues.append("Windows package preparation must run on pull requests")
    if saw_transport and not transport_is_publish_only:
        issues.append("Windows package artifact upload must skip pull requests")

    for package_job in ("LinuxPackages", "MacPackages"):
        for step in workflow_job_steps(text).get(package_job, []):
            fields, children = workflow_step_fields(step)
            uses = fields.get("uses", "")
            upload = children.get("with", {})
            upload_name = upload.get("name", "")
            upload_path = upload.get("path", "").replace("\\", "/")
            is_upload = (uses.startswith("actions/upload-artifact@")
                         or uses == "./.github/actions/upload-release-artifact")
            if not is_upload or not (
                upload_name.startswith(("packages-", "symbols-"))
                or "/packages/" in upload_path
                or "/symbols/" in upload_path
            ):
                continue
            if not artifact_condition_is_publish_only(fields.get("if", "")):
                issues.append(
                    f"{package_job} package artifact upload must run only for publishable events"
                )

    release_secret_re = re.compile(
        r"secrets\.(?:CODESIGN|NOTARIZATION|APPLE_DEVELOPER)"
    )
    release_mode_expression = (
        "qualification-mode: ${{ github.event_name == 'workflow_dispatch' && "
        "github.ref == 'refs/heads/master' && inputs.qualification-mode == "
        "'release' && 'release' || 'validation' }}"
    )
    active_lines = [
        active for line in text.splitlines() if (active := strip_yaml_comment(line))
    ]
    workflow_permissions: list[str] = []
    workflow_lines = text.splitlines()
    jobs_index = next(
        (
            index
            for index, line in enumerate(workflow_lines)
            if re.match(r"^jobs:\s*(?:#.*)?$", line)
        ),
        len(workflow_lines),
    )
    for index, line in enumerate(workflow_lines[:jobs_index]):
        entry = KEY_VALUE_RE.match(line)
        if (
            entry is None
            or entry.group("key") != "permissions"
            or len(entry.group("indent")) != 0
        ):
            continue
        for permission_line in workflow_lines[index + 1 : jobs_index]:
            active = strip_yaml_comment(permission_line)
            if not active:
                continue
            if len(permission_line) - len(permission_line.lstrip()) == 0:
                break
            workflow_permissions.append(active)
        break
    if "id-token: write" in workflow_permissions or "attestations: write" in workflow_permissions:
        issues.append("CI attestation write permissions must be scoped to producer jobs")

    workflow_lines = text.splitlines()
    cache_to_values = [
        yaml_value(
            workflow_lines,
            index,
            entry.group("value"),
            len(entry.group("indent")),
        )
        for index, line in enumerate(workflow_lines)
        if (entry := KEY_VALUE_RE.match(line)) is not None
        and entry.group("key") == "cache-to"
    ]
    # Ordinary CI consumes locked GHCR environments instead of building images,
    # so no BuildKit cache exports remain; any that reappear must be push-only.
    if any(
        re.match(
            r"^\$\{\{ github\.event_name == 'push' && "
            r"(?:env\.KLOGG_CACHE_WRITE == 'true'|matrix\.config\.cache_write) && ",
            value,
        )
        is None
        or not value.endswith(" || '' }}")
        or value.count("github.event_name") != 1
        or "pull_request" in value
        for value in cache_to_values
    ):
        issues.append("BuildKit cache exports must run only on default-branch pushes")
    if any(
        "env.KLOGG_CACHE_WRITE" not in value
        and "matrix.config.cache_write" not in value
        for value in cache_to_values
    ):
        issues.append("shared BuildKit scopes must have one designated exporter")

    has_release_dispatch_input = all(
        marker in active_text
        for marker in (
            "workflow_dispatch:",
            "qualification-mode:",
            "type: choice",
            "- validation",
            "- release",
        )
    )
    unsafe_release_secret = False
    for index, line in enumerate(active_lines):
        if release_secret_re.search(line) is None:
            continue
        context = "\n".join(active_lines[max(0, index - 12) : index + 1])
        mac_qualification_input = (
            "uses: ./.github/actions/agent-package-mac" in context
            and release_mode_expression in context
        )
        release_preflight_input = (
            "name: Verify release qualification inputs" in context
            and "inputs.qualification-mode == 'release'" in context
        )
        if not (mac_qualification_input or release_preflight_input):
            unsafe_release_secret = True
            break
    if release_secret_re.search(active_text) and (
        not has_release_dispatch_input or unsafe_release_secret
    ):
        issues.append(
            "required CI validation must not require signing or notarization secrets"
        )
    release_master_guard = 'test "$GITHUB_REF" = "refs/heads/master" || {'
    if (
        "Signed release qualification must run from master" not in active_text
        or shell_commands(text).count(release_master_guard) != 1
    ):
        issues.append("signed release qualification must reject non-master dispatches")

    dispatch = job_blocks.get("DispatchContinuous")
    dispatch_message = (
        "CI Continuous dispatch must be an exact successful trusted master post-gate job"
    )
    if dispatch is not None:
        expected_condition = (
            "${{ success() && needs.ci-gate.result == 'success' "
            "&& github.event_name == 'push' && github.ref == 'refs/heads/master' "
            "&& github.event.repository.full_name == github.repository }}"
        )
        permissions = workflow_mapping_block(dispatch, "permissions", 4)
        parsed_steps = [
            workflow_step_fields(step) for step in workflow_step_blocks(dispatch)
        ]
        valid_step = len(parsed_steps) == 1
        if valid_step:
            fields, children = parsed_steps[0]
            run_text = fields.get("run", "")
            active_run = "\n".join(
                active
                for line in run_text.splitlines()
                if (active := strip_yaml_comment(line))
            )
            env = children.get("env", {})
            valid_step = (
                fields.get("name") == "Dispatch Continuous publisher for current master"
                and fields.get("shell") == "bash"
                and env.get("GH_TOKEN") == "${{ github.token }}"
                and env.get("KLOGG_CI_RUN_ID") == "${{ github.run_id }}"
                and env.get("KLOGG_CI_RUN_SHA") == "${{ github.sha }}"
                and 'master_sha="$(gh api "/repos/${repo}/branches/master" --jq ".commit.sha")"'
                in active_run.replace("'", '"')
                and "gh workflow run ci-continuous.yml" in active_run
                and '--repo "$repo"' in active_run
                and "--ref master" in active_run
                and '-f ci-run-id="$KLOGG_CI_RUN_ID"' in active_run
                and '-f ci-run-sha="$KLOGG_CI_RUN_SHA"' in active_run
            )
        if (
            workflow_job_direct_value(dispatch, "if") != expected_condition
            or permissions is None
            or {key: value for key, (value, _) in permissions.items()}
            != {"actions": "write", "contents": "read"}
            or not valid_step
        ):
            issues.append(dispatch_message)

    if "CreatePreRelease" in job_blocks or "softprops/action-gh-release@" in active_text:
        issues.append("release publication must run outside the required CI workflow")

    mobile_jobs = {
        job
        for job in needs
        if job.startswith("BuildAdb") or job.startswith("BuildIos")
    }
    package_free_jobs = {
        job for job, enabled in CI_BUILD_PACKAGE_ENABLEMENT.items() if enabled == "false"
    }
    if any(
        workflow_job_ancestors(needs, job) & mobile_jobs
        for job in package_free_jobs & set(needs)
    ):
        issues.append("package-free CI legs must not depend on mobile artifact producers")

    if any(
        "github.run_id" in line and "ccache" in line.lower()
        for line in active_lines
    ):
        issues.append("ccache keys must be bounded and must not use github.run_id")

    if ".ccache" in active_text:
        issues.extend(ccache_workflow_issues(text))

    return issues


def ccache_workflow_issues(text: str) -> list[str]:
    """Verified caches survive upload outages without bypassing qualification."""
    issues = []
    jobs = workflow_job_steps(text)
    for job, test_action, package_action, platform in (
        ("LinuxPackages", "docker-run-tests", "docker-package", "Linux"),
        ("MacPackages", "agent-run-tests", "agent-package-mac", "macOS"),
    ):
        rows = [workflow_step_fields(step) for step in jobs.get(job, [])]
        names = {fields.get("name"): index for index, (fields, _) in enumerate(rows)}
        actions = {fields.get("uses"): index for index, (fields, _) in enumerate(rows)}
        prepare = names.get("Configure effective ccache budget")
        trim = names.get(f"Bound {platform} ccache before save")
        tests = actions.get("./.github/actions/" + test_action)
        package = actions.get("./.github/actions/" + package_action)
        build = actions.get("./.github/actions/" + ("docker-build" if platform == "Linux" else "agent-build"))
        uploads = [index for index, (_, children) in enumerate(rows)
                   if children.get("with", {}).get("name", "").startswith(("packages-", "symbols-"))]
        saves = [(index, fields) for index, (fields, children) in enumerate(rows)
                 if (fields.get("uses", "").startswith("actions/cache/save@")
                     or fields.get("uses") == "./.github/actions/save-verified-compiler-cache")
                 and children.get("with", {}).get("path", "").endswith("/.ccache")]
        message = f"{job}: ccache requires effective budgets and verified success-only saves between qualification and upload"
        if any(value is None for value in (prepare, trim, tests, package, build)) or not uploads or not saves:
            issues.append(message)
            continue
        expected_prepare = 'python3 scripts/ci_ccache.py prepare --label "$KLOGG_LABEL" --github-env "$GITHUB_ENV"'
        trim_lines = rows[trim][0].get("run", "").strip().splitlines()
        trim_command = 'python3 scripts/ci_ccache.py trim --label "$KLOGG_LABEL"'
        if platform == "Linux":
            trim_command = 'python3 /usr/local/scripts/ci_ccache.py trim --label "$KLOGG_LABEL"'
        allowed_save_conditions = {
            "Linux": {
                "${{ success() && env.KLOGG_SANITIZER != 'thread' && github.event_name == 'push' }}",
                "${{ success() && env.KLOGG_SANITIZER != 'thread' && github.event_name == 'pull_request' && steps.restore-pr-ccache.outcome == 'success' }}",
            },
            "macOS": {
                "${{ success() && github.event_name == 'push' }}",
                "${{ success() && github.event_name == 'pull_request' && steps.restore-pr-ccache.outcome == 'success' }}",
            },
        }
        if (rows[prepare][0].get("run", "").strip() != expected_prepare
                or not trim_lines or trim_lines[-1].strip() != trim_command
                or not prepare < build < tests < package < trim
                or "always()" in rows[trim][0].get("if", "")
                or any(not trim < index < min(uploads)
                       or fields.get("uses") != "./.github/actions/save-verified-compiler-cache"
                       or fields.get("if") not in allowed_save_conditions[platform]
                       or "continue-on-error" in fields for index, fields in saves)):
            issues.append(message)
    return issues


def has_open_shell_quote(value: str) -> bool:
    quote: str | None = None
    escaped = False
    for character in value:
        if escaped:
            escaped = False
            continue
        if quote == "'":
            if character == "'":
                quote = None
            continue
        if character == "\\":
            escaped = True
            continue
        if quote == '"':
            if character == '"':
                quote = None
            continue
        if character in "'\"":
            quote = character
    return quote is not None


def shell_commands(text: str) -> list[str]:
    commands: list[str] = []
    for block in workflow_run_blocks(text):
        continued: list[str] = []
        for line in block.splitlines():
            fragment = line.strip()
            line_continues = fragment.endswith("\\")
            if line_continues:
                fragment = fragment[:-1].rstrip()
            continued.append(fragment)
            command = " ".join(part for part in continued if part)
            if line_continues or has_open_shell_quote(command):
                continue
            if command:
                commands.append(command)
            continued = []
        if continued:
            commands.append(" ".join(part for part in continued if part))
    return commands


def literal_shell_invocations(script: str) -> list[list[str]]:
    """Extract literal simple commands, including executable $() substitutions.

    Keep quoting/escaping until command boundaries and reserved words have been
    classified. This is a lexical policy check, not an evaluator: expansions are
    opaque argument data, except for command substitutions which execute shell.
    """
    invocations: list[list[str]] = []
    index = 0

    def scan(nested: bool = False) -> None:
        nonlocal index
        arguments: list[str] = []
        case_states: list[str] = []

        def finish() -> None:
            if arguments:
                invocations.append(arguments.copy())
                arguments.clear()

        while index < len(script):
            char = script[index]
            if char in " \t\r":
                index += 1
                continue
            if char == "#":
                newline = script.find("\n", index)
                index = len(script) if newline < 0 else newline
                continue
            if char in ";&|\n()":
                if case_states and case_states[-1] == "pattern":
                    if char == ")":
                        case_states[-1] = "body"
                    index += 1
                    continue
                finish()
                if case_states and script.startswith((";;", ";&"), index):
                    case_states[-1] = "pattern"
                    index += 3 if script.startswith(";;&", index) else 2
                    continue
                index += 1
                if char == ")":
                    if not nested:
                        raise ValueError("unmatched shell parenthesis")
                    return
                if char == "(":
                    scan(nested=True)
                continue

            start = index
            word: list[str] = []
            quote: str | None = None
            literal = True
            while index < len(script):
                char = script[index]
                if quote is None and (char.isspace() or char in ";&|()"):
                    break
                if char == "\\" and quote != "'":
                    literal = False
                    index += 1
                    if index == len(script):
                        raise ValueError("trailing shell escape")
                    escaped = script[index]
                    if escaped != "\n":
                        if quote == '"' and escaped not in '$`"\\':
                            word.append("\\")
                        word.append(escaped)
                    index += 1
                    continue
                if char in "'\"" and (quote is None or quote == char):
                    literal = False
                    quote = char if quote is None else None
                    index += 1
                    continue
                if script.startswith("${{", index):
                    # GitHub expressions are substituted before shell execution.
                    # Keep their whitespace and operators opaque in one word.
                    end = script.find("}}", index + 3)
                    if end < 0:
                        raise ValueError("unterminated GitHub expression")
                    literal = False
                    word.append(script[index : end + 2])
                    index = end + 2
                    continue
                if quote != "'" and script.startswith("$(", index):
                    literal = False
                    index += 2
                    scan(nested=True)
                    # Never turn dynamically generated text into a literal
                    # command name, reserved word or flag.
                    word.append("${command-substitution}")
                    continue
                word.append(char)
                index += 1
            if quote is not None:
                raise ValueError("unterminated shell quote")
            value = "".join(word)
            if not value and script[start:index] == "\\\n":
                continue
            if case_states and case_states[-1] == "header":
                if literal and value == "in":
                    case_states[-1] = "pattern"
                continue
            if case_states and literal and value == "esac" and not arguments:
                case_states.pop()
                continue
            if case_states and case_states[-1] == "pattern":
                continue
            if not arguments:
                if literal and value == "case":
                    case_states.append("header")
                    continue
                if literal and value in ("if", "then", "elif", "else", "while", "until", "do", "!", "{", "}"):
                    continue
                if re.match(r"[A-Za-z_]\w*=", script[start:index]):
                    continue
            arguments.append(value)
        if nested or case_states:
            raise ValueError("unterminated shell compound command")
        finish()

    scan()
    return invocations


DOCKER_INIT_ACTION_STEPS = {
    "docker-build": ("configure", "build"),
    "docker-run-tests": ("test",),
}
DOCKER_INIT_MESSAGE = "Docker launch must have exactly one enabled --init before the image"


def docker_init_option_issue(arguments: list[str]) -> str | None:
    """Check only the run option prefix; values and container argv are not flags."""
    value_options = {
        "--pull", "--env", "--env-file", "--volume", "--mount", "--label",
        "--label-file", "--network", "--user", "--workdir", "--entrypoint",
        "--name", "--hostname", "--platform", "--security-opt", "--cap-add",
        "--cap-drop", "--device", "--tmpfs", "--memory", "--cpus",
        "-e", "-v", "-u", "-w", "-h",
    }
    boolean_options = {"--rm", "--privileged", "--read-only", "--interactive", "--tty", "--detach", "-i", "-t", "-d"}
    image_expression = "${{ env.KLOGG_CI_IMAGE_PREFIX }}${{ inputs.container-suffix }}"
    init_values: list[str] = []
    index = 0
    while index < len(arguments):
        argument = arguments[index]
        if argument == "--":
            index += 1
            break
        if not argument.startswith("-"):
            break
        option, separator, value = argument.partition("=")
        if option == "--init":
            init_values.append(value if separator else "true")
            if init_values[-1] != "true":
                return "init must be literal --init or --init=true"
        elif option in value_options:
            if separator:
                if not value:
                    return f"empty Docker option value for {option}"
            else:
                index += 1
                if index >= len(arguments) or not arguments[index]:
                    return f"missing Docker option value for {option}"
        elif argument[:2] in {"-e", "-v", "-u", "-w", "-h"} and len(argument) > 2:
            # Docker's attached short-option values are opaque too.
            pass
        elif option in boolean_options:
            if separator and value not in {"true", "false"}:
                return f"dynamic or malformed Docker option {option}"
        else:
            return f"unknown Docker option binding {argument!r}"
        index += 1
    if index >= len(arguments):
        return "missing Docker image after the option prefix"
    image = arguments[index]
    if image != image_expression:
        return "expected the shared-action image expression at the Docker option boundary"
    if init_values != ["true"]:
        return "missing or duplicate init option in the Docker option prefix"
    return None


def docker_init_action_issues(text: str, expected_steps: tuple[str, ...]) -> list[str]:
    """Bind the reaping prerequisite to every expected shared-action launch.

    This deliberately fails closed on ambiguous scoped routes, rather than
    growing a shell evaluator or policing unrelated packaging containers.
    """
    lines = text.splitlines()
    scalar_body_lines = yaml_scalar_body_lines(lines)
    quoted_control_key = re.compile(r'''^\s*(?:-\s*)?["'][^"']+["']\s*:''')
    if any(
        index not in scalar_body_lines and quoted_control_key.match(line)
        for index, line in enumerate(lines)
    ):
        return [f"{name}: {DOCKER_INIT_MESSAGE} (ambiguous quoted action fields)" for name in expected_steps]
    runs = workflow_mapping_block(lines, "runs", 0)
    if runs is None or runs.get("using", ("", []))[0] != "composite" or "steps" not in runs:
        return [f"{name}: {DOCKER_INIT_MESSAGE} (ambiguous composite runs/steps)" for name in expected_steps]
    steps = workflow_step_blocks(["runs:"] + runs["steps"][1])
    parsed = [(step, workflow_step_fields(step)[0]) for step in steps]
    issues: list[str] = []
    for name in expected_steps:
        matching = [(step, fields) for step, fields in parsed if fields.get("name") == name]
        reason = None
        if len(matching) != 1:
            reason = "missing or duplicate expected step"
        else:
            step, fields = matching[0]
            if (
                not workflow_step_direct_fields_are_unique(step)
                or fields.get("shell") not in {"sh", "bash"}
                or "run" not in fields
                or "uses" in fields
            ):
                reason = "ambiguous step fields, direct run or shell"
            else:
                blocks = workflow_run_blocks("\n".join(step))
                try:
                    if len(blocks) != 1:
                        raise ValueError("missing or ambiguous run block")
                    # The existing lexical scanner is not a heredoc/backtick
                    # evaluator. Such bindings cannot establish this contract.
                    if "<<" in blocks[0] or "`" in blocks[0]:
                        raise ValueError("unsupported heredoc/backtick launch binding")
                    if re.search(r"\b(?:function\s+)?[A-Za-z_]\w*\s*\(\s*\)\s*\{", blocks[0]):
                        raise ValueError("unsupported shell function launch binding")
                    invocations = literal_shell_invocations(blocks[0])
                    surrounding_commands = {"docker", "echo", "printf", "exit", "[", "test", "true", "false", "sleep", "nproc", "fi", "done"}
                    for tokens in invocations:
                        # The existing lexer also exposes the action's simple
                        # $((attempt + 1)) / $((attempt * 10)) expressions.
                        if tokens in (["attempt", "+", "1"], ["attempt", "*", "10"]):
                            continue
                        # Host identity capture does not hide a Docker launch;
                        # admit only the two literal numeric selector queries.
                        if tokens in (["id", "-u"], ["id", "-g"]):
                            continue
                        if tokens[0] not in surrounding_commands:
                            raise ValueError(f"unsupported launch binding {tokens[0]!r}")
                    docker = [tokens for tokens in invocations if tokens[0] == "docker"]
                    if len(docker) != 1 or docker[0][:2] != ["docker", "run"]:
                        raise ValueError("expected exactly one literal docker run invocation")
                    reason = docker_init_option_issue(docker[0][2:])
                except ValueError as error:
                    reason = str(error)
        if reason is not None:
            issues.append(f"{name}: {DOCKER_INIT_MESSAGE} ({reason})")
    return issues


def github_api_has_incompatible_flags(arguments: list[str]) -> bool:
    """Apply gh's option boundaries after shell syntax has been classified."""
    flags: list[str] = []
    skip_value = False
    for argument in arguments:
        if skip_value:
            skip_value = False
            continue
        if argument == "--":
            break
        if argument in ("-f", "--raw-field", "-F", "--field", "-H", "--header",
                        "--hostname", "--input", "-X", "--method", "--cache", "-p", "--preview"):
            skip_value = True
            continue
        flags.append(argument)
    return "--slurp" in flags and any(
        flag in ("--jq", "--template", "-q", "-t")
        or flag.startswith(("--jq=", "--template=", "-q", "-t"))
        for flag in flags
    )


def github_api_flag_issues(text: str) -> list[str]:
    """Check actual shell invocations, not comments or quoted example text."""
    message = "gh api --slurp cannot be combined with --jq/--template; filter the captured pages with external jq"
    for block in workflow_run_blocks(text):
        try:
            invocations = literal_shell_invocations(block)
        except ValueError:
            if re.search(r"\b(?:gh\s+api|gh_api_retry)\b", block) and "--slurp" in block:
                return [message + " (malformed command)"]
            continue
        for tokens in invocations:
            if tokens[0] == "gh_api_retry":
                arguments = tokens[1:]
            elif tokens[:2] == ["gh", "api"]:
                arguments = tokens[2:]
            else:
                continue
            if github_api_has_incompatible_flags(arguments):
                return [message]
    return []


def shell_tokens(command: str) -> list[str]:
    try:
        return shlex.split(command)
    except ValueError:
        return []


def cmake_cache_assignments(tokens: list[str], name: str) -> list[str]:
    assignments: list[str] = []
    for index, token in enumerate(tokens):
        candidate = None
        if token == "-D" and index + 1 < len(tokens):
            candidate = tokens[index + 1]
        elif token.startswith("-D"):
            candidate = token[2:]
        if candidate is None:
            continue
        match = re.fullmatch(rf"{re.escape(name)}(?::[^=]+)?=(.*)", candidate)
        if match is not None:
            assignments.append(match.group(1).upper())
    return assignments


def option_value(tokens: list[str], option: str) -> str | None:
    try:
        index = tokens.index(option)
    except ValueError:
        return None
    return tokens[index + 1] if index + 1 < len(tokens) else None


def unique_option_value(tokens: list[str], option: str) -> str | None:
    if tokens.count(option) != 1:
        return None
    return option_value(tokens, option)


def yaml_scalar_body_lines(lines: list[str]) -> set[int]:
    body: set[int] = set()
    for index, line in enumerate(lines):
        entry = KEY_VALUE_RE.match(line)
        if entry is None or re.fullmatch(
            r"[|>](?:[+-]?[1-9]?|[1-9][+-]?)", scalar(entry.group("value"))
        ) is None:
            continue
        indent = len(entry.group("indent"))
        for following in range(index + 1, len(lines)):
            candidate = lines[following]
            if not candidate.strip():
                body.add(following)
                continue
            candidate_indent = len(candidate) - len(candidate.lstrip())
            if candidate_indent <= indent:
                break
            body.add(following)
    return body


def workflow_action_refs(text: str) -> list[tuple[int, str]]:
    lines = text.splitlines()
    scalar_body = yaml_scalar_body_lines(lines)
    actions: list[tuple[int, str]] = []
    for index, line in enumerate(lines):
        if index in scalar_body:
            continue
        entry = KEY_VALUE_RE.match(line)
        if entry is None or entry.group("key") != "uses":
            continue
        value = yaml_value(lines, index, entry.group("value"), len(entry.group("indent")))
        value = value.strip()
        if value:
            actions.append((index + 1, value))
    return actions


def checkout_steps(text: str) -> list[tuple[int, str, str | None]]:
    lines = text.splitlines()
    checkouts: list[tuple[int, str, str | None]] = []
    for index, line in enumerate(lines):
        item = LIST_ITEM_RE.match(line)
        if item is None:
            continue
        item_indent = len(item.group("indent"))
        end = len(lines)
        for following in range(index + 1, len(lines)):
            next_item = LIST_ITEM_RE.match(lines[following])
            if next_item is not None and len(next_item.group("indent")) <= item_indent:
                end = following
                break

        block = lines[index:end]
        entries: list[tuple[int, str, str, int]] = []
        for offset, block_line in enumerate(block):
            entry = KEY_VALUE_RE.match(block_line)
            if entry is not None:
                entries.append(
                    (
                        offset,
                        entry.group("key"),
                        entry.group("value"),
                        len(entry.group("indent")),
                    )
                )

        uses: str | None = None
        uses_line = index + 1
        for offset, key, value, entry_indent in entries:
            if key == "uses":
                candidate = yaml_value(block, offset, value, entry_indent)
                if candidate.startswith("actions/checkout@"):
                    uses = candidate
                    uses_line = index + offset + 1
                    break
        if uses is None:
            continue

        credentials: str | None = None
        with_entries = [entry for entry in entries if entry[1] == "with"]
        if with_entries:
            with_offset, _, _, with_indent = with_entries[0]
            mapping_entries: list[tuple[str, str, int]] = []
            for offset in range(with_offset + 1, len(block)):
                block_line = block[offset]
                stripped = block_line.strip()
                if not stripped or stripped.startswith("#"):
                    continue
                indent = len(block_line) - len(block_line.lstrip())
                if indent <= with_indent:
                    break
                entry = KEY_VALUE_RE.match(block_line)
                if entry is not None:
                    mapping_entries.append(
                        (entry.group("key"), entry.group("value"), indent)
                    )
            if mapping_entries:
                child_indent = min(entry[2] for entry in mapping_entries)
                for key, value, indent in mapping_entries:
                    if key == "persist-credentials" and indent == child_indent:
                        credentials = scalar(value).lower()
                        break

        checkouts.append((uses_line, uses, credentials))
    return checkouts


def _flow_list_values(value: str) -> list[str] | None:
    return split_inline_yaml_sequence(value)


def _matrix_mapping_rows(
    block: list[str], start: int, parent_indent: int
) -> tuple[list[dict[str, str]], str | None]:
    rows: list[dict[str, str]] = []
    current: dict[str, str] | None = None
    for line in block[start:]:
        active = strip_yaml_comment(line)
        if not active:
            continue
        indent = len(line) - len(line.lstrip())
        if indent <= parent_indent:
            break
        item = LIST_ITEM_RE.match(line)
        if indent == parent_indent + 2 and item is not None:
            current = {}
            rows.append(current)
            remainder = line[item.end() :]
            if remainder.strip():
                entry = KEY_VALUE_RE.match(" " * (parent_indent + 4) + remainder)
                if entry is None:
                    return [], "matrix is malformed or unsupported"
                current[entry.group("key")] = scalar(entry.group("value"))
            continue
        entry = KEY_VALUE_RE.match(line)
        if indent == parent_indent + 4 and entry is not None and current is not None:
            key = entry.group("key")
            value = scalar(entry.group("value"))
            if key in current:
                return [], "matrix is malformed or unsupported"
            current[key] = value
            continue
        return [], "matrix is malformed or unsupported"
    if any(not row for row in rows):
        return [], "matrix is malformed or unsupported"
    return rows, None


MAX_STATIC_MATRIX_EXCLUSION_CHECKS = 4096


def static_matrix_cardinality(block: list[str]) -> tuple[int | None, str | None]:
    """Return static expansion count, None for no/dynamic matrix, and parse errors."""
    if not block:
        return None, None
    header = KEY_VALUE_RE.match(block[0])
    if header is None:
        return None, "matrix is malformed or unsupported"
    job_indent = len(header.group("indent"))
    strategy_entries: list[int] = []
    for index, line in enumerate(block[1:], start=1):
        entry = KEY_VALUE_RE.match(line)
        if (
            entry is not None
            and entry.group("key") == "strategy"
            and len(entry.group("indent")) == job_indent + 2
        ):
            strategy_entries.append(index)
    if not strategy_entries:
        return None, None
    if len(strategy_entries) != 1:
        return None, "matrix is malformed or unsupported"

    strategy_index = strategy_entries[0]
    matrix_entries: list[int] = []
    for index in range(strategy_index + 1, len(block)):
        line = block[index]
        active = strip_yaml_comment(line)
        if not active:
            continue
        indent = len(line) - len(line.lstrip())
        if indent <= job_indent + 2:
            break
        entry = KEY_VALUE_RE.match(line)
        if (
            entry is not None
            and entry.group("key") == "matrix"
            and indent == job_indent + 4
        ):
            matrix_entries.append(index)
    if not matrix_entries:
        return None, None
    if len(matrix_entries) != 1:
        return None, "matrix is malformed or unsupported"

    matrix_index = matrix_entries[0]
    matrix_entry = KEY_VALUE_RE.match(block[matrix_index])
    assert matrix_entry is not None
    matrix_indent = len(matrix_entry.group("indent"))
    matrix_value = scalar(matrix_entry.group("value"))
    if matrix_value:
        if re.fullmatch(r"\$\{\{\s*fromJSON\(.+\)\s*}}", matrix_value, re.IGNORECASE):
            return None, None
        return None, "matrix is malformed or unsupported"

    axes: dict[str, list[str] | list[dict[str, str]]] = {}
    axis_offsets: dict[str, tuple[int, int]] = {}
    end = len(block)
    for index in range(matrix_index + 1, len(block)):
        line = block[index]
        active = strip_yaml_comment(line)
        if not active:
            continue
        indent = len(line) - len(line.lstrip())
        if indent <= matrix_indent:
            end = index
            break
        entry = KEY_VALUE_RE.match(line)
        if indent == matrix_indent + 2 and entry is not None:
            key = entry.group("key")
            if key in axis_offsets:
                return None, "matrix is malformed or unsupported"
            axis_offsets[key] = (index, indent)

    if not axis_offsets:
        return None, "matrix is malformed or unsupported"
    ordered = sorted(axis_offsets.items(), key=lambda item: item[1][0])
    for position, (key, (index, indent)) in enumerate(ordered):
        axis_end = ordered[position + 1][1][0] if position + 1 < len(ordered) else end
        entry = KEY_VALUE_RE.match(block[index])
        assert entry is not None
        value = scalar(entry.group("value"))
        if value:
            parsed = _flow_list_values(value)
            if parsed is None:
                return None, "matrix is malformed or unsupported"
            axes[key] = parsed
            continue
        rows, error = _matrix_mapping_rows(block[:axis_end], index + 1, indent)
        if error is not None or not rows:
            return None, error or "matrix is malformed or unsupported"
        if all(set(row) == {"value"} for row in rows):
            axes[key] = [row["value"] for row in rows]
        else:
            axes[key] = rows

    include = axes.pop("include", [])
    exclude = axes.pop("exclude", [])
    if include and not isinstance(include[0], dict):
        return None, "matrix is malformed or unsupported"
    if exclude and not isinstance(exclude[0], dict):
        return None, "matrix is malformed or unsupported"

    if include and axes:
        # GitHub applies include rows to the original Cartesian product when
        # possible and creates new rows otherwise. A partial YAML evaluator
        # cannot safely infer that merge without implementing the full schema.
        return None, "matrix is malformed or unsupported"
    if not axes:
        if exclude:
            return None, "matrix is malformed or unsupported"
        return len(include), None

    axis_items = list(axes.items())
    combination_count = math.prod(len(values) for _, values in axis_items)
    if not exclude:
        return combination_count, None

    scalar_axes = {
        key
        for key, values in axis_items
        if all(not isinstance(value, dict) for value in values)
    }
    object_axis_names = {
        key
        for key, values in axis_items
        if any(isinstance(value, dict) for value in values)
    }
    object_row_fields = {
        field
        for _, values in axis_items
        for value in values
        if isinstance(value, dict)
        for field in value
    }
    excluded_keys = {key for row in exclude for key in row}
    if (excluded_keys - scalar_axes) & (object_axis_names | object_row_fields):
        # GitHub's object-valued matrix rows expose nested properties, but this
        # bounded evaluator deliberately models only scalar-axis exclusions.
        # Never guess whether an object-axis field exclusion removes a row.
        return None, "matrix is malformed or unsupported"

    if combination_count > MAX_STATIC_MATRIX_EXCLUSION_CHECKS:
        return None, "matrix is malformed or unsupported"

    active_count = 0
    for values in itertools.product(*(values for _, values in axis_items)):
        combination = {
            key: repr(sorted(value.items())) if isinstance(value, dict) else value
            for (key, _), value in zip(axis_items, values)
        }
        if any(
            all(combination.get(key) == value for key, value in excluded.items())
            for excluded in exclude
        ):
            continue
        active_count += 1
        if active_count >= 2:
            return active_count, None
    return active_count, None


def workflow_shape_issues(path: Path, text: str) -> list[str]:
    issues: list[str] = []
    path_text = path.as_posix()
    if "/actions/" in f"/{path_text}" and re.search(
        r"^\s*using:\s*['\"]?composite['\"]?\s*$", text, re.MULTILINE
    ):
        active = "\n".join(
            value for line in text.splitlines() if (value := strip_yaml_comment(line))
        )
        if re.search(r"\$\{\{[^}]*\bmatrix\.[A-Za-z0-9_.-]+", active):
            issues.append("local composite actions must not reference matrix.*")

    if "/workflows/" in f"/{path_text}":
        for job, block in workflow_job_blocks(text).items():
            cardinality, error = static_matrix_cardinality(block)
            if error is not None:
                issues.append(f"workflow job {job} {error}")
            elif cardinality is not None and cardinality < 2:
                issues.append(
                    f"workflow job {job} static matrix must fan out to at least two jobs"
                )

    if path_text.endswith(".github/workflows/ci-build.yml"):
        blocks = workflow_job_blocks(text)
        missing: list[str] = []
        for job, block in blocks.items():
            header = KEY_VALUE_RE.match(block[0])
            if header is None:
                missing.append(job)
                continue
            expected_indent = len(header.group("indent")) + 2
            names = [
                scalar(entry.group("value"))
                for line in block[1:]
                if (entry := KEY_VALUE_RE.match(line)) is not None
                and entry.group("key") == "name"
                and len(entry.group("indent")) == expected_indent
            ]
            if len(names) != 1 or not names[0]:
                missing.append(job)
        if missing:
            issues.append(
                "CI Build jobs must define explicit name values: "
                + ", ".join(sorted(missing))
            )
        gate = blocks.get("ci-gate")
        if gate is not None:
            header = KEY_VALUE_RE.match(gate[0])
            expected_indent = len(header.group("indent")) + 2 if header is not None else -1
            gate_names = [
                scalar(entry.group("value"))
                for line in gate[1:]
                if (entry := KEY_VALUE_RE.match(line)) is not None
                and entry.group("key") == "name"
                and len(entry.group("indent")) == expected_indent
            ]
            expected_gate_name = CI_BUILD_PRODUCER_NAME_PREFIX + "ci-gate" if "EnvironmentProducer" in blocks else "ci-gate"
            if gate_names != [expected_gate_name]:
                issues.append('CI Build job ci-gate must preserve its ordinary name and isolate producer-mode skips')
    return issues


def check_checkout_blocks(path: Path, text: str) -> list[str]:
    issues: list[str] = workflow_shape_issues(path, text)
    for line, uses, credentials in checkout_steps(text):
        if CHECKOUT_SHA_RE.fullmatch(uses) is None:
            issues.append(f"{path}:{line}: actions/checkout must use a reviewed 40-char SHA")
        if credentials != "false":
            issues.append(
                f"{path}:{line}: checkout must set with.persist-credentials to false"
            )

    for line, uses in workflow_action_refs(text):
        if uses.startswith("./") or uses.startswith("docker://"):
            continue
        if uses in KNOWN_NODE20_ACTION_REFS:
            issues.append(f"{path}:{line}: remote action uses a known Node20 action generation")
            continue
        pinned = REMOTE_ACTION_SHA_RE.fullmatch(uses)
        if uses.startswith("actions/checkout@") and pinned is None:
            continue
        if pinned is None:
            issues.append(
                f"{path}:{line}: remote actions must use a reviewed 40-char SHA"
            )
            continue
        action, sha = uses.rsplit("@", 1)
        repository = "/".join(action.split("/")[:2]).lower()
        expected = REVIEWED_ACTION_REVISIONS.get(repository)
        if expected is None or sha != expected:
            issues.append(
                f"{path}:{line}: remote action SHA is not the reviewed revision"
            )
    return issues


CODEQL_THIRDPARTY_TARGETS = {
    "simdutf",
    "roaring",
    "libuchardet",
    "streamvbyte",
    "klogg_karchive",
    "kdsingleapp",
    "xxhash",
    "whereami",
    "kdtoolbox",
    "efsw",
    "tbb",
    "tbbmalloc",
    "mimalloc-static",
    "maddy",
    "FastPFor",
}


def codeql_thirdparty_target_issues(text: str) -> list[str]:
    """Keep CodeQL's pre-init dependency target complete and non-spoofable."""
    active_lines = [line.partition("#")[0].strip() for line in text.splitlines()]
    active_text = "\n".join(line for line in active_lines if line)
    issues: list[str] = []
    if "add_custom_target(klogg_codeql_thirdparty)" not in active_text:
        issues.append("3rdparty must define the klogg_codeql_thirdparty target")

    match = re.search(
        r"set\(\s*klogg_codeql_thirdparty_targets\s+(?P<targets>.*?)\s*\)",
        active_text,
        re.DOTALL,
    )
    configured = set(match.group("targets").split()) if match is not None else set()
    for target in sorted(CODEQL_THIRDPARTY_TARGETS - configured):
        issues.append(
            f"klogg_codeql_thirdparty must prebuild vendored target {target}"
        )
    if "add_dependencies(klogg_codeql_thirdparty ${target})" not in active_text:
        issues.append(
            "klogg_codeql_thirdparty must depend on every configured vendored target"
        )
    return issues


def codeql_workflow_issues(text: str) -> list[str]:
    """Validate the fail-closed CodeQL job and its remote action revisions."""
    lines = text.splitlines()
    job_start: int | None = None
    job_indent = 0
    for index, line in enumerate(lines):
        match = re.match(r"^(?P<indent>\s*)analyze:\s*(?:#.*)?$", line)
        if match is not None:
            job_start = index
            job_indent = len(match.group("indent"))
            break

    if job_start is None:
        return ["CodeQL workflow must define the analyze job"]

    job_end = len(lines)
    for index in range(job_start + 1, len(lines)):
        line = lines[index]
        active = strip_yaml_comment(line)
        if not active:
            continue
        indent = len(line) - len(line.lstrip())
        if indent <= job_indent:
            job_end = index
            break

    job_lines = lines[job_start + 1 : job_end]
    direct_entries: list[tuple[str, str]] = []
    nested_entries: list[tuple[str, str]] = []
    child_indents = [
        len(line) - len(line.lstrip())
        for line in job_lines
        if strip_yaml_comment(line)
        and (len(line) - len(line.lstrip())) > job_indent
        and KEY_VALUE_RE.match(line) is not None
    ]
    direct_indent = min(child_indents) if child_indents else job_indent + 2

    for line in job_lines:
        entry = KEY_VALUE_RE.match(line)
        if entry is None:
            continue
        key = entry.group("key")
        value = scalar(entry.group("value"))
        indent = len(entry.group("indent"))
        nested_entries.append((key, value))
        if indent == direct_indent:
            direct_entries.append((key, value))

    issues: list[str] = []
    timeout_values = [value for key, value in direct_entries if key == "timeout-minutes"]
    if timeout_values != ["30"]:
        issues.append("CodeQL analyze job must set timeout-minutes: 30")

    if any(key == "continue-on-error" for key, _ in nested_entries):
        issues.append("CodeQL workflow must not use continue-on-error")

    permission_entries: list[tuple[str, str]] = []
    permission_blocks = []
    for index, line in enumerate(job_lines):
        entry = KEY_VALUE_RE.match(line)
        if (
            entry is not None
            and entry.group("key") == "permissions"
            and len(entry.group("indent")) == direct_indent
        ):
            permission_blocks.append(index)
    if len(permission_blocks) == 1:
        permission_index = permission_blocks[0]
        for line in job_lines[permission_index + 1 :]:
            active = strip_yaml_comment(line)
            if not active:
                continue
            indent = len(line) - len(line.lstrip())
            if indent <= direct_indent:
                break
            entry = KEY_VALUE_RE.match(line)
            if entry is not None and indent == direct_indent + 2:
                permission_entries.append(
                    (entry.group("key"), scalar(entry.group("value")).lower())
                )
    expected_permissions = {
        "contents": "read",
        "security-events": "write",
    }
    permission_issue = (
        "CodeQL analyze job must grant only contents: read and "
        "security-events: write permissions"
    )
    if (
        len(permission_blocks) != 1
        or len(permission_entries) != len(expected_permissions)
        or dict(permission_entries) != expected_permissions
    ):
        issues.append(permission_issue)

    jobs_position = next(
        (index for index, line in enumerate(lines) if re.match(r"^jobs:\s*(?:#.*)?$", line)),
        len(lines),
    )
    workflow_scoped_permissions = any(
        entry.group("key") == "permissions" and len(entry.group("indent")) == 0
        for line in lines[:jobs_position]
        if (entry := KEY_VALUE_RE.match(line)) is not None
    )
    if workflow_scoped_permissions and permission_issue not in issues:
        issues.append(permission_issue)

    trigger_text = "\n".join(
        f"{' ' * (len(line) - len(line.lstrip()))}{active}"
        for line in lines[:jobs_position]
        if (active := strip_yaml_comment(line))
    )
    master_branch_blocks = re.compile(
        r"(?m)^\s{2}(?P<trigger>push|pull_request):\s*$\n"
        r"(?P<body>(?:^\s{4,}.*$\n?)*)"
    )
    configured_branches = {
        match.group("trigger")
        for match in master_branch_blocks.finditer(trigger_text)
        if re.search(
            r"(?m)^\s{4}branches:\s*\[\s*master\s*\]\s*$",
            match.group("body"),
        )
    }
    if "push" not in configured_branches:
        issues.append("CodeQL workflow must run on pushes to master")
    if "pull_request" not in configured_branches:
        issues.append("CodeQL workflow must run on pull requests to master")
    if re.search(r"(?m)^\s{2}workflow_dispatch:\s*$", trigger_text) is None:
        issues.append("CodeQL workflow must support manual dispatch")

    action_refs: dict[str, list[str]] = {"init": [], "analyze": []}
    for key, value in nested_entries:
        if key != "uses" or not value.startswith("github/codeql-action/"):
            continue
        action = value.partition("github/codeql-action/")[2].partition("@")[0]
        if action in action_refs:
            action_refs[action].append(value)

    pinned_shas: dict[str, str] = {}
    for action in ("init", "analyze"):
        refs = action_refs[action]
        if len(refs) != 1:
            issues.append(f"CodeQL workflow must use exactly one {action} action")
            continue
        match = CODEQL_ACTION_SHA_RE.fullmatch(refs[0])
        if match is None:
            issues.append(f"CodeQL {action} must use a reviewed 40-char SHA")
            continue
        pinned_shas[action] = match.group("sha")

    matching_codeql_revision = (
        len(pinned_shas) == 2 and pinned_shas["init"] == pinned_shas["analyze"]
    )
    if len(pinned_shas) == 2 and not matching_codeql_revision:
        issues.append("CodeQL init and analyze must use the same reviewed SHA")
    if (
        matching_codeql_revision
        and pinned_shas["init"] != REVIEWED_ACTION_REVISIONS["github/codeql-action"]
    ):
        issues.append("CodeQL actions must use the current reviewed generation")

    job_block = lines[job_start:job_end]
    step_actions: list[tuple[str, list[str], int]] = []
    has_run_step = False
    for step in workflow_step_blocks(job_block):
        item = LIST_ITEM_RE.match(step[0])
        if item is None:
            continue
        item_indent = len(item.group("indent"))
        action = None
        with_indent = None
        for offset, line in enumerate(step):
            entry = KEY_VALUE_RE.match(line)
            if entry is None:
                continue
            key = entry.group("key")
            indent = len(entry.group("indent"))
            if key == "uses" and indent in {item_indent, item_indent + 2}:
                action = yaml_value(step, offset, entry.group("value"), indent)
            elif key == "run" and indent in {item_indent, item_indent + 2}:
                has_run_step = True
            elif key == "with" and indent == item_indent + 2:
                with_indent = indent
        if action is not None:
            step_actions.append((action, step, with_indent or -1))

    init_steps = [
        (step, with_indent)
        for action, step, with_indent in step_actions
        if action.startswith("github/codeql-action/init@")
    ]
    init_build_modes: list[str] = []
    if len(init_steps) == 1:
        init_step, with_indent = init_steps[0]
        for line in init_step:
            entry = KEY_VALUE_RE.match(line)
            if (
                entry is not None
                and entry.group("key") == "build-mode"
                and len(entry.group("indent")) == with_indent + 2
            ):
                init_build_modes.append(scalar(entry.group("value")).lower())
    if init_build_modes != ["manual"]:
        issues.append("CodeQL init must set build-mode: manual")

    configure_positions: list[int] = []
    init_positions: list[int] = []
    thirdparty_prebuild_positions: list[int] = []
    traced_plan_positions: list[int] = []
    application_build_positions: list[int] = []
    for step_index, step in enumerate(workflow_step_blocks(job_block)):
        fields, _ = workflow_step_fields(step)
        if fields.get("uses", "").startswith("github/codeql-action/init@"):
            init_positions.append(step_index)
        active_step = "\n".join(
            active
            for line in "\n".join(step).splitlines()
            if (active := strip_yaml_comment(line))
        )
        if (
            "cmake --build build -t klogg -- -n > /tmp/codeql-traced-plan.txt"
            in active_step
            and "grep -E 'cpm_cache|_deps|3rdparty/CMakeFiles'"
            in active_step
        ):
            traced_plan_positions.append(step_index)
        for command in shell_commands("\n".join(step)):
            tokens = shell_tokens(command)
            if not tokens or tokens[0] != "cmake":
                continue
            if "--build" not in tokens and "-P" not in tokens:
                configure_positions.append(step_index)
                continue
            if "--build" not in tokens:
                continue
            if "build" in tokens and "klogg_codeql_thirdparty" in tokens:
                thirdparty_prebuild_positions.append(step_index)
            if "build" in tokens and "klogg" in tokens and "-n" not in tokens:
                application_build_positions.append(step_index)

    prebuild_issue = "CodeQL must prebuild vendored targets before extractor initialization"
    if (
        len(configure_positions) != 1
        or len(init_positions) != 1
        or len(thirdparty_prebuild_positions) != 1
        or not (
            configure_positions[0]
            < thirdparty_prebuild_positions[0]
            < init_positions[0]
        )
    ):
        issues.append(prebuild_issue)
    traced_plan_issue = "CodeQL must verify that no vendored compile work remains"
    if (
        len(init_positions) != 1
        or len(thirdparty_prebuild_positions) != 1
        or len(traced_plan_positions) != 1
        or not (
            thirdparty_prebuild_positions[0]
            < traced_plan_positions[0]
            < init_positions[0]
        )
    ):
        issues.append(traced_plan_issue)
    if (
        len(init_positions) == 1
        and application_build_positions
        and any(position <= init_positions[0] for position in application_build_positions)
    ):
        issues.append("CodeQL application build must run after extractor initialization")

    job_active = "\n".join(
        active for line in job_lines if (active := strip_yaml_comment(line))
    )
    for marker in (
        'CODEQL_ACTION_OVERLAY_ANALYSIS: "false"',
        'CODEQL_ACTION_OVERLAY_ANALYSIS_CODE_SCANNING_CPP: "false"',
    ):
        if marker not in job_active:
            issues.append(
                "CodeQL traced build must explicitly disable overlay analysis"
            )
            break

    if (
        "name: Restore CPM cache" not in job_active
        or "uses: ./.github/actions/prefetch-cpm-cache" not in job_active
    ):
        issues.append("CodeQL manual build must restore the shared dependency closure")

    # The CodeQL CLI license forbids redistribution, so the locked environment
    # image cannot carry it. The job must instead feed init the official
    # bundle verified against the reviewed ci/environments/role-materials.json
    # pin; a default (floating) tool download is not acceptable.
    if "python3 scripts/fetch_codeql_bundle.py" not in job_active:
        issues.append("CodeQL init must consume the verified pinned official bundle")

    init_tools: list[str] = []
    if len(init_steps) == 1:
        init_step, with_indent = init_steps[0]
        for line in init_step:
            entry = KEY_VALUE_RE.match(line)
            if (
                entry is not None
                and entry.group("key") == "tools"
                and len(entry.group("indent")) == with_indent + 2
            ):
                init_tools.append(scalar(entry.group("value")))
    if init_tools != ["${{ steps.codeql-bundle.outputs.bundle }}"]:
        issues.append("CodeQL init must consume the verified pinned official bundle")

    cmake_configures = []
    has_application_build = False
    for command in shell_commands("\n".join(job_block)):
        tokens = shell_tokens(command)
        if not tokens or tokens[0] != "cmake":
            continue
        if "--build" in tokens:
            if "build" in tokens and "klogg" in tokens and "-n" not in tokens:
                has_application_build = True
            continue
        if "-P" not in tokens:
            cmake_configures.append(tokens)

    cpm_source_caches = [
        value
        for tokens in cmake_configures
        for value in cmake_cache_assignments(tokens, "CPM_SOURCE_CACHE")
    ]
    fully_disconnected = [
        value
        for tokens in cmake_configures
        for value in cmake_cache_assignments(
            tokens, "FETCHCONTENT_FULLY_DISCONNECTED"
        )
    ]
    if (
        cpm_source_caches != ["$GITHUB_WORKSPACE/CPM_CACHE"]
        or fully_disconnected != ["ON"]
    ):
        issues.append(
            "CodeQL configure must use the restored CPM source cache fully disconnected"
        )
    if not has_application_build:
        issues.append("CodeQL manual build must trace the klogg application target")

    return issues


def agent_setup_cpm_issues(text: str) -> list[str]:
    """Keep cache-only workflows independent of cross-workflow warm-up races."""
    restore_marker = "name: Restore CPM cache"
    prefetch_marker = "uses: ./.github/actions/prefetch-cpm-cache"
    restore_position = text.find(restore_marker)
    prefetch_position = text.find(prefetch_marker)
    required_condition = "if: ${{ env.KLOGG_REQUIRE_PREFETCHED_CPM != 'ON' }}"

    if (
        restore_position < 0
        or prefetch_position < 0
        or restore_position >= prefetch_position
        or text.count(prefetch_marker) != 1
    ):
        return ["agent setup must populate the CPM source cache after restore"]

    prefetch_block_start = text.rfind("\n    - ", restore_position, prefetch_position)
    if prefetch_block_start < 0:
        prefetch_block_start = restore_position
    prefetch_block_end = text.find("\n    - ", prefetch_position)
    if prefetch_block_end < 0:
        prefetch_block_end = len(text)
    prefetch_block = text[prefetch_block_start:prefetch_block_end]
    if (
        required_condition not in prefetch_block
        or "KLOGG_WORKSPACE: ${{ github.workspace }}" not in prefetch_block
    ):
        return ["agent setup must populate the CPM source cache after restore"]

    return []


def has_unsupported_macos_lsan(text: str) -> bool:
    return re.search(r"ASAN_OPTIONS=.*detect_leaks=1", text) is not None


def windows_package_action_issues(text: str) -> list[str]:
    active = "\n".join(
        line for line in text.splitlines() if strip_yaml_comment(line)
    )
    if "github.event_name" in active:
        return ["Windows package composite must remain event-neutral"]
    return []


SHARED_ANALYSIS_PHASE_MESSAGE = (
    "shared analysis phases must delegate with exact context and fail closed"
)

# Workflow-owned event resolution, not analyzer execution policy. The ratchet
# must run after the complete fail-closed resolver, never inside a branch.
COVERAGE_EVENT_RESOLVER = """\
set -euo pipefail
case "$EVENT_NAME" in
  pull_request) base_sha="$PR_BASE_SHA" ;;
  push) base_sha="$PUSH_BASE_SHA" ;;
  workflow_dispatch) base_sha=$(git rev-parse HEAD^ 2>/dev/null || true) ;;
  *) echo "::error::unsupported coverage ratchet event: $EVENT_NAME"; exit 1 ;;
esac
if [ -z "$base_sha" ] || [[ "$base_sha" =~ ^0+$ ]]; then
  echo "::error::coverage ratchet base is unavailable for $EVENT_NAME"
  exit 1
fi
if ! git cat-file -e "$base_sha^{commit}" 2>/dev/null; then
  git fetch --no-tags origin "$base_sha"
fi
if ! git cat-file -e "$base_sha^{commit}" 2>/dev/null; then
  echo "::error::coverage ratchet base commit $base_sha is unavailable"
  exit 1
fi
"""


def shared_analysis_phase_issues(text: str, role: str) -> list[str]:
    """Validate actual run-step commands against the ordinary adapter's phase API.

    Standalone delegation keeps failure propagation and ordering structural;
    analyzer options and execution policy belong to the adapter's parity tests.
    Report publication and event-base resolution have exact fail-closed command
    sequences, so additional shell control flow cannot skip or mask a phase.
    """
    common = {"--role": role, "--workspace": "$KLOGG_WORKSPACE",
              "--build-dir": "$KLOGG_BUILD_ROOT"}
    scope = {"--analysis-mode": "$KLOGG_ANALYSIS_MODE",
             "--analysis-base-sha": "${KLOGG_ANALYSIS_BASE:-}"}
    jobs = {"--jobs": "$(nproc)"}
    if role == "static":
        job = "static-analysis"
        phases = {
            "Configure (generate compile_commands.json)": ("configure", common),
            "Generate Qt UI headers for analysis": ("static-prepare", {**common, **jobs}),
            "Run clang-tidy": ("static-tidy", {**common, **scope, **jobs,
                                               "--clang-tidy-diff": "$CLANG_TIDY_DIFF"}),
            "Run cppcheck (warning+style over src/)": ("static-cppcheck", {**common, **scope}),
        }
    else:
        job = "coverage"
        phases = {
            "Configure (Debug + coverage)": ("configure", {**common,
                "--cpm-source-cache": "$KLOGG_CPM_SOURCE_CACHE"}),
            "Build tests": ("coverage-build", {**common, **jobs}),
            "Run tests": ("coverage-test", {**common, **jobs}),
            "Generate coverage report": ("coverage-report", {**common,
                "--report-dir": "$KLOGG_WORKSPACE/coverage_report"}),
            "Enforce coverage ratchet": ("coverage-ratchet", {
                "--role": role, "--workspace": "$GITHUB_WORKSPACE",
                "--report-dir": "$GITHUB_WORKSPACE/coverage_report",
                "--analysis-base-sha": "$base_sha"}),
        }
    failure = [SHARED_ANALYSIS_PHASE_MESSAGE]
    try:
        all_steps = workflow_job_steps(text)
    except ValueError:
        return failure
    job_block = workflow_job_blocks(text).get(job)
    if job_block is None:
        return failure
    job_indent = len(job_block[0]) - len(job_block[0].lstrip())
    if (workflow_mapping_block(job_block, job, job_indent) is None
            or workflow_job_direct_value(job_block, "if") is not None
            or workflow_job_direct_value(job_block, "continue-on-error") not in {None, "false"}):
        return failure
    seen = []
    runner = ["python3", "scripts/run_ci_analysis.py"]
    obsolete_tools = {"cmake", "ctest", "gcovr", "clang-tidy", "cppcheck"}
    obsolete_scripts = {"scripts/first_party_compile_units.py",
                        "scripts/filter_compile_database.py",
                        "scripts/run_changed_clang_tidy.py",
                        "scripts/enforce_coverage_ratchet.py"}
    for owner, steps in all_steps.items():
        for step in steps:
            fields, children = workflow_step_fields(step)
            name = fields.get("name")
            is_phase = owner == job and name in phases
            if not is_phase:
                if name == "Build first-party clang-tidy TU list":
                    return failure
                try:
                    invocations = literal_shell_invocations(fields.get("run", ""))
                except ValueError:
                    return failure
                for command in invocations:
                    if (command[:2] == runner
                            or (owner == job and (command[0] in obsolete_tools
                                or (command[0] == "python3" and len(command) > 1
                                    and command[1] in obsolete_scripts)))):
                        return failure
                continue
            phase, expected = phases[name]
            required_fields = {"name", "shell", "run"}
            if phase == "coverage-ratchet":
                required_fields.add("env")
                if children.get("env") != {
                    "EVENT_NAME": "${{ github.event_name }}",
                    "PR_BASE_SHA": "${{ github.event.pull_request.base.sha }}",
                    "PUSH_BASE_SHA": "${{ github.event.before }}",
                }:
                    return failure
            # Turn the list item's dash into indentation to reuse the strict
            # mapping parser: quoted keys and YAML merges must not hide an if,
            # error mask, or a duplicate field from the simple field reader.
            mapping = workflow_mapping_block(
                ["phase:", step[0].replace("-", " ", 1), *step[1:]], "phase", 0
            )
            if (mapping is None or set(mapping) != required_fields
                    or fields.get("shell") != "bash"):
                return failure
            commands = environment_shell_commands(step)
            if phase == "coverage-ratchet":
                resolver = environment_shell_commands(
                    ["- run: |"] + ["    " + line for line in COVERAGE_EVENT_RESOLVER.splitlines()]
                )
                if commands[:len(resolver)] != resolver:
                    return failure
                commands = commands[len(resolver):]
            elif phase == "coverage-report":
                if (not commands or commands[0] != ["set", "-euo", "pipefail"]
                        or commands[-1] != ["cp", "-R", "$KLOGG_WORKSPACE/coverage_report", "$GITHUB_WORKSPACE/"]):
                    return failure
                commands = commands[1:-1]
            elif commands and commands[0] == ["set", "-euo", "pipefail"]:
                commands = commands[1:]
            if len(commands) != 1 or commands[0][:3] != runner + [phase]:
                return failure
            arguments = commands[0][3:]
            if len(arguments) % 2:
                return failure
            options = dict(zip(arguments[::2], arguments[1::2]))
            if len(options) * 2 != len(arguments) or options != expected:
                return failure
            # POSIX shlex intentionally erases quotes. Preserve the original
            # words too: '$VAR' is literal data, and unquoted $VAR can split or
            # glob. Neither is the required single expanded context argument.
            raw_calls = [command for command in shell_commands("\n".join(step))
                         if shell_tokens(command)[:3] == runner + [phase]]
            if len(raw_calls) != 1:
                return failure
            try:
                raw_words = shlex.split(raw_calls[0], posix=False)
            except ValueError:
                return failure
            if len(raw_words) != len(commands[0]) or any(
                value.startswith("$") and raw_words[index] != f'"{value}"'
                for index, value in enumerate(commands[0])
            ):
                return failure
            seen.append(name)
    return [] if seen == list(phases) else failure


def static_analysis_workflow_issues(text: str) -> list[str]:
    issues = shared_analysis_phase_issues(text, "static")
    # Event policy remains in the workflow. Full audits must not cancel strict
    # PR/push qualification; only an explicit manual mode may report findings.
    if not all(marker in text for marker in (
        "group: ${{ github.workflow }}-${{ github.event_name }}-${{ github.event_name == 'workflow_dispatch' && github.run_id || github.ref }}",
        "cancel-in-progress: ${{ github.event_name != 'workflow_dispatch' }}",
        'if [ "$MANUAL_MODE" = "full-report" ]; then',
        'pull_request) base_sha="$PR_BASE_SHA"',
        'push) base_sha="$PUSH_BASE_SHA"',
        'MANUAL_BASE_SHA: ${{ inputs.base-sha }}',
        'git fetch --no-tags origin "$base_sha"',
    )):
        issues.append("clang-tidy findings must fail both pull requests and master pushes")
    return issues


def coverage_workflow_issues(text: str) -> list[str]:
    issues = shared_analysis_phase_issues(text, "coverage")
    if (
        "EVENT_NAME: ${{ github.event_name }}" not in text
        or 'git fetch --no-tags origin "$base_sha"' not in text
        or 'git cat-file -e "$base_sha^{commit}"' not in text
        or "coverage ratchet base commit" not in text
        or "base_sha=$(git rev-parse HEAD^ 2>/dev/null || true)" in text.replace(
            "workflow_dispatch) base_sha=$(git rev-parse HEAD^ 2>/dev/null || true)",
            "",
        )
    ):
        issues.append("coverage ratchet must fail closed on the event base commit")
    return issues


def coverage_floor(path: Path) -> float:
    value = float(path.read_text().strip())
    if not math.isfinite(value) or value <= 0 or value > 100:
        raise ValueError
    return value


def cppcheck_suppression_issues(text: str) -> list[str]:
    issues: list[str] = []
    for line_number, line in enumerate(text.splitlines(), start=1):
        entry = line.strip()
        if not entry:
            continue
        parts = entry.rsplit(":", 2)
        if len(parts) != 3 or not parts[1] or not parts[2].isdigit():
            issues.append(
                f"tests/cppcheck_suppressions.txt:{line_number}: "
                "cppcheck baselines must be qualified by path and line"
            )
    return issues


def workflow_display_name(text: str) -> str | None:
    lines = text.splitlines()
    for offset, line in enumerate(lines):
        entry = KEY_VALUE_RE.match(line)
        if entry is None or entry.group("indent") or entry.group("key") != "name":
            continue
        return yaml_value(lines, offset, entry.group("value"), 0)
    return None


def workflow_mapping_block(
    lines: list[str], parent_key: str, parent_indent: int
) -> dict[str, tuple[str, list[str]]] | None:
    """Parse one indentation-delimited mapping and reject ambiguous structure."""
    parent_offsets = []
    for offset, line in enumerate(lines):
        entry = KEY_VALUE_RE.match(line)
        if (
            entry is not None
            and entry.group("key") == parent_key
            and len(entry.group("indent")) == parent_indent
        ):
            parent_offsets.append(offset)
    if len(parent_offsets) != 1:
        return None
    parent_offset = parent_offsets[0]
    parent_entry = KEY_VALUE_RE.match(lines[parent_offset])
    if parent_entry is None or scalar(parent_entry.group("value")):
        return None

    end = len(lines)
    child_indent: int | None = None
    starts: list[tuple[int, str]] = []
    for offset in range(parent_offset + 1, len(lines)):
        line = lines[offset]
        active = strip_yaml_comment(line)
        if not active:
            continue
        if "\t" in line[: len(line) - len(line.lstrip())]:
            return None
        indent = len(line) - len(line.lstrip())
        if indent <= parent_indent:
            end = offset
            break
        entry = KEY_VALUE_RE.match(line)
        if child_indent is None:
            if entry is None:
                return None
            child_indent = indent
        if indent == child_indent:
            if entry is None:
                return None
            starts.append((offset, entry.group("key")))
    if child_indent is None or len({key for _, key in starts}) != len(starts):
        return None

    result: dict[str, tuple[str, list[str]]] = {}
    for index, (start, key) in enumerate(starts):
        stop = starts[index + 1][0] if index + 1 < len(starts) else end
        entry = KEY_VALUE_RE.match(lines[start])
        if entry is None:
            return None
        result[key] = (
            yaml_value(lines, start, entry.group("value"), child_indent),
            lines[start:stop],
        )
    return result


def workflow_trigger_mapping(text: str) -> dict[str, tuple[str, list[str]]] | None:
    return workflow_mapping_block(text.splitlines(), "on", 0)


WORKFLOW_EVENTS = frozenset(
    "branch_protection_rule check_run check_suite create delete deployment deployment_status "
    "discussion discussion_comment fork gollum issue_comment issues label merge_group milestone "
    "page_build public pull_request pull_request_review pull_request_review_comment "
    "pull_request_target push registry_package release repository_dispatch schedule status "
    "watch workflow_call workflow_dispatch workflow_run".split()
)


def workflow_schedule_issues(text: str) -> list[str]:
    """Forbid timers across every workflow, with bounded fail-closed parsing.

    Reuse the repository mapping/list helpers. Simple quoted keys and event
    scalar/lists are supported; aliases, flow mappings and unknown structures
    require an explicit parser review, never silently grant a timer bypass.
    Only the root on mapping is examined, not inputs/jobs/scalar text.
    """
    malformed = ["workflow on triggers are malformed or unsupported; cannot rule out schedule"]
    lines = text.splitlines()
    # An unrecognized root key can be an alternate spelling of a second `on`
    # (escaped YAML keys, aliases, documents). Do not ignore that ambiguity.
    root_keys: set[str] = set()
    for line in lines:
        if not strip_yaml_comment(line) or line[0].isspace():
            continue
        entry = re.match(r"^(?:([a-z_-]+)|'([a-z_-]+)'|\"([a-z_-]+)\"):(?=\s|$)", line)
        if entry is None:
            return malformed
        key = next(group for group in entry.groups() if group is not None)
        if key in root_keys or key not in {"name", "run-name", "on", "permissions", "env", "defaults", "concurrency", "jobs"}:
            return malformed
        root_keys.add(key)
    starts = [index for index, line in enumerate(lines)
              if re.match(r"^(?:on|'on'|\"on\"):\s*", line)]
    if len(starts) != 1:
        return malformed
    start = starts[0]
    end = next((index for index in range(start + 1, len(lines))
                if strip_yaml_comment(lines[index]) and not lines[index][0].isspace()), len(lines))
    block = [line for line in lines[start:end] if strip_yaml_comment(line)]
    if any("\t" in line[:len(line) - len(line.lstrip())] for line in block):
        return malformed
    value = strip_yaml_comment(block[0].split(":", 1)[1]).strip()
    event_scalar = r"(?:[a-z_]+|'[a-z_]+'|\"[a-z_]+\")"
    events: set[str]
    if value:
        if len(block) != 1:
            return malformed
        if re.fullmatch(event_scalar, value):
            events = {scalar(value)}
        elif re.fullmatch(rf"\[\s*{event_scalar}(?:\s*,\s*{event_scalar})*\s*\]", value):
            events = parse_inline_yaml_list(value) or set()
            if len(events) != len(value[1:-1].split(",")):
                return malformed
        else:
            return malformed
    elif len(block) > 1 and block[1].lstrip().startswith("-"):
        indent = len(block[1]) - len(block[1].lstrip())
        events = set()
        for line in block[1:]:
            if len(line) - len(line.lstrip()) != indent:
                return malformed
            item = re.fullmatch(rf"\s*-\s+({event_scalar})\s*", strip_yaml_comment(line))
            if item is None or scalar(item.group(1)) in events:
                return malformed
            events.add(scalar(item.group(1)))
    else:
        # Validate direct trigger headers before using the more permissive
        # existing mapping helper (which also parses step list entries).
        if len(block) < 2:
            return malformed
        indent = len(block[1]) - len(block[1].lstrip())
        for line in block[1:]:
            if len(line) - len(line.lstrip()) == indent and not re.match(rf"\s*{event_scalar}:(?=\s|$)", line):
                return malformed
        # Normalize only simple paired quoted keys, not scalar contents.
        normalized = [re.sub(r"^(\s*)(['\"])([a-z_]+)\2:", r"\1\3:", line) for line in block]
        mapping = workflow_mapping_block(normalized, "on", 0)
        if mapping is None:
            return malformed
        if any(len(line) - len(line.lstrip()) < indent for line in block[1:]):
            return malformed
        events = set(mapping)
        if "schedule" not in events and any(value not in ("", "{}", "null", "~") for value, _ in mapping.values()):
            return malformed
    if not events or not events <= WORKFLOW_EVENTS:
        return malformed
    if "schedule" in events:
        return ["workflow on.schedule triggers are forbidden; use workflow_dispatch instead"]
    return []


def shell_case_labels(run_text: str, selector: str) -> set[str] | None:
    lines = [
        active
        for line in run_text.splitlines()
        if (active := strip_yaml_comment(line))
    ]
    start_lines = {f'case "${{{selector}}}" in', f'case "${selector}" in'}
    starts = [index for index, line in enumerate(lines) if line in start_lines]
    if len(starts) != 1:
        return None
    start = starts[0]
    try:
        end = lines.index("esac", start + 1)
    except ValueError:
        return None
    labels = []
    for line in lines[start + 1 : end]:
        match = re.match(r"^([A-Za-z_][A-Za-z0-9_-]*|\*)\)(?:\s|$)", line)
        if match is not None:
            labels.append(match.group(1))
    return set(labels) if len(labels) == len(set(labels)) else None


RELEASE_PATCH_ENDPOINT_RE = re.compile(r'gh\s+api\s+-X\s+PATCH\s+"[^"]*/releases/')
RELEASE_PUBLISHER_TOKEN_DIRECTIVE = "${{ secrets.KLOGG_GITHUB_TOKEN }}"
RELEASE_PUBLISHER_TOKEN_GUARD = (
    'test -n "${GITHUB_TOKEN:-}" || { echo "::error::KLOGG_GITHUB_TOKEN secret'
    ' is missing or empty"; exit 1; }'
)


def release_publisher_token_issues(text: str) -> list[str]:
    """Reject release-API mutations executed with the Actions app token.

    GitHub's workflow-persistence protection requires workflow-modification
    authorization to create or update a release whose target commit adds or
    changes .github/workflows/** files, and the Actions app token can never
    hold that authorization, so such calls fail with 403 "Resource not
    accessible by integration" (continuous publisher run 33428615996, fixed
    by binding the mutating steps to the KLOGG_GITHUB_TOKEN PAT). Draft-only
    softprops uploads keep github.token because tag creation is deferred to
    the promotion PATCH, which must use the PAT.
    """
    issues: list[str] = []
    for job_name, job_block in workflow_job_blocks(text).items():
        for step in workflow_step_blocks(job_block):
            fields, children = workflow_step_fields(step)
            step_name = fields.get("name", "unnamed").strip("'\"") or "unnamed"
            run_text = fields.get("run", "")
            active_run = "\n".join(
                active
                for line in run_text.splitlines()
                if (active := strip_yaml_comment(line))
            )
            env_token = children.get("env", {}).get("GITHUB_TOKEN")
            action_token = children.get("with", {}).get("token")
            uses_pat = RELEASE_PUBLISHER_TOKEN_DIRECTIVE in {
                env_token,
                action_token,
            }
            if RELEASE_PATCH_ENDPOINT_RE.search(active_run) and not uses_pat:
                issues.append(
                    f"job {job_name} step {step_name!r}: release mutation must"
                    f" bind GITHUB_TOKEN to {RELEASE_PUBLISHER_TOKEN_DIRECTIVE}"
                    " because github.token can never modify releases whose"
                    " target commit changes .github/workflows/** files"
                )
            action = fields.get("uses", "")
            if action.startswith("softprops/action-gh-release@"):
                draft = children.get("with", {}).get("draft")
                if draft != "true" and not uses_pat:
                    issues.append(
                        f"job {job_name} step {step_name!r}: published"
                        " softprops release creation must use"
                        f" {RELEASE_PUBLISHER_TOKEN_DIRECTIVE} (draft creation"
                        " may defer tag creation to promotion)"
                    )
            if uses_pat and "run" in fields and RELEASE_PUBLISHER_TOKEN_GUARD not in active_run:
                issues.append(
                    f"job {job_name} step {step_name!r}: KLOGG_GITHUB_TOKEN"
                    " step must fail fast when the secret is empty"
                )
    return issues


RELEASE_BODY_MESSAGE = (
    "release body must be rendered from the verified publication manifest"
)
RELEASE_INVENTORY_MESSAGE = (
    "release publication must upload exactly 25 consolidated assets"
)
RELEASE_CANDIDATE_MESSAGE = "public promoted release name must not contain Candidate"
CONTINUOUS_CRITICAL_MESSAGE = (
    "continuous public release mutations must share one rollback-protected PAT critical section"
)
RELEASE_MALFORMED_MESSAGE = (
    "release publication workflow must fail closed when its structure is malformed"
)
STABLE_TRIGGER_MESSAGE = (
    "stable release workflow must support only workflow_dispatch publication"
)
CONTINUOUS_TRIGGER_MESSAGE = (
    "continuous release workflow must use only reviewed CI dispatch receipts"
)
STABLE_RUN_PROJECTION_MESSAGE = (
    "stable release must promote only the immutable live Continuous publication"
)


def stable_release_trigger_issues(text: str) -> list[str]:
    triggers = workflow_trigger_mapping(text)
    if triggers is None or set(triggers) != {"workflow_dispatch"}:
        return [STABLE_TRIGGER_MESSAGE]
    value, block = triggers["workflow_dispatch"]
    active = [line for line in block if strip_yaml_comment(line)]
    return [] if value == "" and len(active) == 1 else [STABLE_TRIGGER_MESSAGE]


def continuous_release_trigger_issues(text: str) -> list[str]:
    triggers = workflow_trigger_mapping(text)
    if triggers is None or set(triggers) != {"workflow_dispatch"}:
        return [CONTINUOUS_TRIGGER_MESSAGE]
    value, block = triggers["workflow_dispatch"]
    if value:
        return [CONTINUOUS_TRIGGER_MESSAGE]
    dispatch_fields = workflow_mapping_block(block, "workflow_dispatch", 2)
    if dispatch_fields is None or set(dispatch_fields) != {"inputs"}:
        return [CONTINUOUS_TRIGGER_MESSAGE]
    input_block = dispatch_fields["inputs"][1]
    inputs = workflow_mapping_block(input_block, "inputs", 4)
    if inputs is None or set(inputs) != {"ci-run-id", "ci-run-sha"}:
        return [CONTINUOUS_TRIGGER_MESSAGE]
    for input_name in ("ci-run-id", "ci-run-sha"):
        fields = workflow_mapping_block(input_block, input_name, 6)
        if fields is None or set(fields) != {"description", "required", "type"}:
            return [CONTINUOUS_TRIGGER_MESSAGE]
        values = {key: field[0] for key, field in fields.items()}
        if not values["description"] or values["required"] != "true" or values["type"] != "string":
            return [CONTINUOUS_TRIGGER_MESSAGE]
    return []


def stable_release_run_projection_issues(text: str) -> list[str]:
    release = workflow_job_blocks(text).get("release")
    if release is None:
        return [STABLE_RUN_PROJECTION_MESSAGE]
    steps = [workflow_step_fields(step) for step in workflow_step_blocks(release)]
    by_name: dict[str, list[tuple[dict[str, str], dict[str, dict[str, str]]]]] = {}
    for parsed in steps:
        by_name.setdefault(parsed[0].get("name", ""), []).append(parsed)
    required_names = (
        "Select live Continuous release snapshot",
        "Download immutable Continuous release assets",
        "Verify Continuous source publication and checkout",
        "Promote verified Continuous publication to Stable",
    )
    if any(len(by_name.get(name, [])) != 1 for name in required_names):
        return [STABLE_RUN_PROJECTION_MESSAGE]
    selection = by_name[required_names[0]][0][0].get("run", "")
    download = by_name[required_names[1]][0][0].get("run", "")
    verification = by_name[required_names[2]][0][0].get("run", "")
    promotion = by_name[required_names[3]][0][0].get("run", "")
    required_selection = (
        "/releases/tags/continuous",
        'release_draft="$(gh api',
        'release_prerelease="$(gh api',
        'test "$release_draft" = false',
        'test "$release_prerelease" = true',
        "/git/ref/tags/continuous",
        "/branches/master",
        "KLOGG_SOURCE_RELEASE_ID=",
        "KLOGG_SOURCE_COMMIT=",
    )
    selection_lines = {
        active
        for line in selection.splitlines()
        if (active := strip_yaml_comment(line))
    }
    required_selection_lines = {
        'test "$release_draft" = false || { echo "::error::Live Continuous release is still a draft"; exit 1; }',
        'test "$release_prerelease" = true || { echo "::error::Live Continuous release is not a pre-release"; exit 1; }',
    }
    required_download = (
        '/releases/${KLOGG_SOURCE_RELEASE_ID}/assets?per_page=100',
        "/releases/assets/${asset_id}",
        "len(records) != 25",
        '"metadata_kind": "klogg-continuous-publication-source"',
        '"source_release_id": release_id',
        '"source_tag_sha": tag_sha',
    )
    required_verification = (
        "verify_source_publication_manifest.py",
        "--expected-channel continuous",
        "--expected-evidence-level validation",
        "--expected-tag continuous",
        'test "$manifest_commit" = "$KLOGG_SOURCE_COMMIT"',
    )
    required_promotion = (
        "promote_release_publication.py",
        "--source-manifest continuous-publication/klogg-source-publication-manifest.json",
        "--source-assets-root continuous-publication",
        "--source-metadata continuous-source-metadata.json",
        "--output packages-publication",
    )
    if (
        any(marker not in selection for marker in required_selection)
        or not required_selection_lines.issubset(selection_lines)
        or any(marker not in download for marker in required_download)
        or any(marker not in verification for marker in required_verification)
        or any(marker not in promotion for marker in required_promotion)
    ):
        return [STABLE_RUN_PROJECTION_MESSAGE]
    forbidden = (
        "KLOGG_REQUESTED_CI_RUN_ID",
        "KLOGG_EVIDENCE_LEVEL",
        "action-download-artifact",
        "actions/workflows/ci-build.yml/runs",
        "sentry-cli",
        "--evidence-level signed",
    )
    if any(marker in text for marker in forbidden):
        return [STABLE_RUN_PROJECTION_MESSAGE]
    return []


def release_workflow_structure_is_malformed(text: str, job_name: str) -> bool:
    blocks = workflow_job_blocks(text)
    block = blocks.get(job_name)
    if block is None or not workflow_step_blocks(block):
        return True
    for line in block:
        entry = KEY_VALUE_RE.match(line)
        if entry is None or entry.group("key") != "steps":
            continue
        if scalar(entry.group("value")):
            return True
        return False
    return True


def release_download_workflow_issues(
    text: str, job_name: str, create_step_name: str, channel: str
) -> list[str]:
    issues: list[str] = []
    blocks = workflow_job_blocks(text)
    job = blocks.get(job_name)
    if job is None:
        return [RELEASE_MALFORMED_MESSAGE]
    parsed_steps = [workflow_step_fields(step) for step in workflow_step_blocks(job)]
    create_matches = [
        (fields, children)
        for fields, children in parsed_steps
        if fields.get("name") == create_step_name
    ]
    renderer_matches = []
    for fields, children in parsed_steps:
        run_text = fields.get("run", "")
        active_run = "\n".join(
            active
            for line in run_text.splitlines()
            if (active := strip_yaml_comment(line))
        )
        if (
            fields.get("name") == "Verify manifest and render release downloads"
            and re.search(
                r"(?:^|\n)python3 scripts/render_release_downloads\.py(?:\s|$)",
                active_run,
            )
            and re.search(
                r"(?:^|\n)python3 scripts/verify_source_publication_manifest\.py(?:\s|$)",
                active_run,
            )
        ):
            renderer_matches.append((fields, children, active_run))
    if len(create_matches) != 1 or len(renderer_matches) != 1:
        issues.append(RELEASE_BODY_MESSAGE)
    else:
        create_fields, create_children = create_matches[0]
        if (
            create_children.get("with", {}).get("body_path") != "release-body.md"
            or "body" in create_children.get("with", {})
        ):
            issues.append(RELEASE_BODY_MESSAGE)
        renderer_run = renderer_matches[0][2]
        if (
            "--manifest packages-publication/klogg-source-publication-manifest.json"
            not in renderer_run
            or "--assets-root packages-publication" not in renderer_run
            or "--changelog-file release-changelog.txt" not in renderer_run
            or "--output release-body.md" not in renderer_run
        ):
            issues.append(RELEASE_BODY_MESSAGE)
        upload = create_children.get("with", {}).get("files")
        if upload != "./packages-publication/*":
            issues.append(RELEASE_INVENTORY_MESSAGE)
        if channel == "continuous":
            public_name = create_children.get("with", {}).get("name", "")
            if (
                "Candidate" in public_name
                or public_name != "Continuous Build ${{ env.KLOGG_VERSION }}"
            ):
                issues.append(RELEASE_CANDIDATE_MESSAGE)
    if len(renderer_matches) != 1 or 'test "$asset_count" -eq 25' not in (
        renderer_matches[0][2] if renderer_matches else ""
    ):
        if RELEASE_INVENTORY_MESSAGE not in issues:
            issues.append(RELEASE_INVENTORY_MESSAGE)
    if re.search(r"packages-publication/[^\n]*\.sha256", text):
        if RELEASE_INVENTORY_MESSAGE not in issues:
            issues.append(RELEASE_INVENTORY_MESSAGE)
    return issues


def continuous_publication_critical_section_issues(text: str) -> list[str]:
    publish = workflow_job_blocks(text).get("publish")
    if publish is None:
        return [CONTINUOUS_CRITICAL_MESSAGE]
    matches = []
    for step in workflow_step_blocks(publish):
        fields, children = workflow_step_fields(step)
        if fields.get("name") == "Publish verified continuous release transaction":
            matches.append((fields, children))
    if len(matches) != 1:
        return [CONTINUOUS_CRITICAL_MESSAGE]
    fields, children = matches[0]
    active_run = "\n".join(
        active
        for line in fields.get("run", "").splitlines()
        if (active := strip_yaml_comment(line))
    )
    active_lines = set(active_run.splitlines())
    required_substrings = (
        '-f tag_name="$backup_tag" -F draft=true',
        'gh api -X DELETE "/repos/${repo}/git/refs/tags/continuous"',
        '-f tag_name=continuous -f name="Continuous Build ${KLOGG_VERSION}"',
    )
    if (
        children.get("env", {}).get("GITHUB_TOKEN")
        != RELEASE_PUBLISHER_TOKEN_DIRECTIVE
        or "rollback_continuous_promotion() {" not in active_lines
        or "trap rollback_continuous_promotion ERR" not in active_lines
        or any(marker not in active_run for marker in required_substrings)
    ):
        return [CONTINUOUS_CRITICAL_MESSAGE]
    return []


def stable_release_workflow_issues(text: str) -> list[str]:
    issues: list[str] = []
    issues.extend(stable_release_trigger_issues(text))
    issues.extend(stable_release_run_projection_issues(text))
    if release_workflow_structure_is_malformed(text, "release"):
        issues.append(RELEASE_MALFORMED_MESSAGE)
    if workflow_display_name(text) != "Publish Release (Stable)":
        issues.append('stable release workflow must be named "Publish Release (Stable)"')
    commands = shell_commands(text)
    master_guard = 'test "${GITHUB_REF}" = "refs/heads/master" || {'
    if commands.count(master_guard) != 1:
        issues.append("stable release dispatch must fail closed outside master")
    if "group: release-publisher" not in text or "queue: max" not in text:
        issues.append("release publishers must share one lossless serialized concurrency group")
    if text.count(".schema_version'") < 2 or text.count(')\" = 3') < 2:
        issues.append("stable release verification must require promotion manifest schema v3")
    snapshot_checks = text.count('/releases/tags/continuous" --jq \'.id\'')
    if snapshot_checks < 5 or text.count("/git/ref/tags/continuous") < 5:
        issues.append("stable release must revalidate the selected Continuous snapshot")
    draft_verification = text.partition(
        "- name: Verify stable source publication after upload"
    )[2].partition("- name: Recheck Continuous snapshot before stable promotion")[0]
    if "/git/ref/tags/" in draft_verification:
        issues.append("stable draft verification must not require an unpublished Git tag")
    draft_target_jq = re.search(r"--jq\s+'[^']*\.target_commitish", draft_verification)
    draft_target_test = re.search(
        r'test\s+"\$\{[A-Za-z_][A-Za-z0-9_]*\}"\s*=\s*"\$\{KLOGG_SOURCE_COMMIT\}"',
        draft_verification,
    )
    if draft_target_jq is None or draft_target_test is None:
        issues.append("stable draft verification must compare the candidate target commit")
    if (
        "rollback_stable_promotion" not in text
        or "trap rollback_stable_promotion ERR" not in text
        or "- name: Roll back failed or cancelled stable promotion" not in text
        or "if: ${{ failure() || cancelled() }}" not in text
    ):
        issues.append("stable release promotion must roll back failure and cancellation")
    if (
        '-f ref="refs/tags/${final_tag}" -f sha="$KLOGG_SOURCE_COMMIT"' not in text
        or "final_ref_owned=true" not in text
        or 'if [ "$final_ref_owned" = true ]' not in text
        or "KLOGG_STABLE_FINAL_REF_OWNED=true" not in text
    ):
        issues.append("stable release promotion must own the final ref before rollback")
    issues.extend(
        release_download_workflow_issues(
            text, "release", "Create GitHub Release", "stable"
        )
    )
    issues.extend(release_publisher_token_issues(text))
    return issues


def continuous_release_workflow_issues(text: str) -> list[str]:
    issues: list[str] = []
    issues.extend(continuous_release_trigger_issues(text))
    if release_workflow_structure_is_malformed(text, "publish"):
        issues.append(RELEASE_MALFORMED_MESSAGE)
    if workflow_display_name(text) != "Publish Release (Continuous)":
        issues.append(
            'continuous release workflow must be named "Publish Release (Continuous)"'
        )
    blocks = workflow_job_blocks(text)
    select = blocks.get("select")
    publish = blocks.get("publish")
    selection_message = (
        "continuous release selection must validate the dispatched successful master CI receipt"
    )
    selection_valid = select is not None and workflow_job_direct_value(select, "if") is None
    if selection_valid:
        env_fields = workflow_mapping_block(select, "env", 4)
        selection_steps = []
        for step in workflow_step_blocks(select):
            fields, children = workflow_step_fields(step)
            if fields.get("name") == "Verify dispatched CI run and current master tip":
                selection_steps.append((fields, children))
        selection_valid = env_fields is not None and len(selection_steps) == 1
    if selection_valid:
        env = {key: value for key, (value, _) in env_fields.items()}
        fields, _ = selection_steps[0]
        active_run = "\n".join(
            active
            for line in fields.get("run", "").splitlines()
            if (active := strip_yaml_comment(line))
        )
        required_markers = (
            "gh_api_retry() {",
            "GitHub API request failed after ${attempt} attempts",
            '[[ "$run_id" =~ ^[0-9]+$ ]]',
            '[[ "$run_sha" =~ ^[0-9a-f]{40}$ ]]',
            'test "$run_sha" = "$KLOGG_DISPATCH_SHA"',
            '".github/workflows/ci-build.yml"',
            '"master"',
            '"push"',
            'select(.name == "ci-gate")',
            'test "$gate_status" = "completed"',
            'test "$gate_conclusion" = "success"',
            'test "$run_conclusion" = "success"',
            'Timed out waiting for source CI run',
            '/branches/master',
            'echo "ci-run-id=${run_id}"',
            'echo "ci-run-sha=${run_sha}"',
            'echo "should-publish=true"',
        )
        selection_valid = (
            env.get("GITHUB_TOKEN") == "${{ github.token }}"
            and env.get("KLOGG_REQUESTED_CI_RUN_ID") == "${{ inputs.ci-run-id }}"
            and env.get("KLOGG_REQUESTED_CI_RUN_SHA") == "${{ inputs.ci-run-sha }}"
            and env.get("KLOGG_DISPATCH_SHA") == "${{ github.sha }}"
            and env.get("KLOGG_GH_API_RETRY_ATTEMPTS") == "4"
            and env.get("KLOGG_GH_API_RETRY_DELAY_SECONDS") == "2"
            and fields.get("shell") == "bash"
            and all(marker in active_run for marker in required_markers)
        )
    if not selection_valid or "github.event.workflow_run" in text:
        issues.append(selection_message)
    if (
        publish is None
        or workflow_job_direct_value(publish, "if")
        != "${{ needs.select.outputs.should-publish == 'true' }}"
        or "KLOGG_CI_RUN_ID: ${{ needs.select.outputs.ci-run-id }}" not in text
        or "KLOGG_CI_RUN_SHA: ${{ needs.select.outputs.ci-run-sha }}" not in text
        or "run-id: ${{ env.KLOGG_CI_RUN_ID }}" not in text
    ):
        issues.append("continuous release publication must require the verified selection output")
    if "group: release-publisher" not in text or "queue: max" not in text:
        issues.append("release publishers must share one lossless serialized concurrency group")
    if "cancel-in-progress: false" not in text:
        issues.append("continuous release transaction must not be canceled in progress")
    publish_steps = workflow_step_blocks(publish or [])
    parsed_steps = [workflow_step_fields(step) for step in publish_steps]
    preflights = [
        index for index, (fields, _) in enumerate(parsed_steps)
        if fields.get("name") == "Verify continuous publisher PAT"
    ]
    preflight_valid = preflights == [1]
    if preflight_valid:
        fields, children = parsed_steps[1]
        active_run = [
            active.strip() for line in fields.get("run", "").splitlines()
            if (active := strip_yaml_comment(line))
        ]
        # Exact executable statements keep comments, echo spoofs, and ignored
        # failures from satisfying this deliberately narrow authentication gate.
        preflight_valid = (
            parsed_steps[0][0].get("uses", "").startswith("actions/checkout@")
            and workflow_step_direct_fields_are_unique(publish_steps[1])
            and set(fields) == {"name", "shell", "env", "run"}
            and fields.get("shell") == "bash"
            and children == {"env": {"GITHUB_TOKEN": RELEASE_PUBLISHER_TOKEN_DIRECTIVE}}
            and active_run == [
                "set -euo pipefail",
                'echo "::notice::Continuous publishing requires KLOGG_GITHUB_TOKEN in repository Actions secrets: configure a valid PAT with repo and workflow scopes."',
                RELEASE_PUBLISHER_TOKEN_GUARD,
                "if ! gh api --method GET /user >/dev/null; then",
                'echo "::error::KLOGG_GITHUB_TOKEN authentication failed. Check or replace the repository Actions secret with a valid PAT with repo and workflow scopes."',
                "exit 1",
                "fi",
            ]
        )
    if not preflight_valid:
        issues.append(
            "continuous publisher must authenticate its PAT read-only immediately after checkout"
        )
    rollback_steps = [
        (step, fields) for step, (fields, _) in zip(publish_steps, parsed_steps)
        if fields.get("name") == "Roll back failed continuous promotion"
    ]
    candidate_steps = [
        fields for fields, _ in parsed_steps
        if fields.get("id") == "candidate_release"
    ]
    rollback_condition = (
        "${{ (failure() || cancelled()) && "
        "(steps.candidate_release.outcome == 'success' || "
        "steps.candidate_release.outcome == 'failure' || "
        "steps.candidate_release.outcome == 'cancelled') }}"
    )
    if (
        len(rollback_steps) != 1
        or not workflow_step_direct_fields_are_unique(rollback_steps[0][0])
        or rollback_steps[0][1].get("if") != rollback_condition
        or len(candidate_steps) != 1
        or candidate_steps[0].get("name") != "Create continuous candidate draft"
    ):
        issues.append(
            "continuous release rollback must cover failure and cancellation only after candidate creation was attempted"
        )
    rollback = text.partition("- name: Roll back failed continuous promotion")[2]
    if (
        "releases/tags/${candidate_tag}" not in rollback
        or "--jq '.draft'" not in rollback
    ):
        issues.append(
            "continuous rollback must reconcile a candidate created without an emitted id"
        )
    issues.extend(
        release_download_workflow_issues(
            text,
            "publish",
            "Create continuous candidate draft",
            "continuous",
        )
    )
    issues.extend(continuous_publication_critical_section_issues(text))
    issues.extend(release_publisher_token_issues(text))
    return issues


PLATFORM_FRAGILE_COMMAND = "python3 scripts/lint_platform_fragile.py"
SCOPED_PLATFORM_FRAGILE_COMMAND = "python3 scripts/lint_platform_fragile.py --paths src tests"
PLATFORM_FRAGILE_EVENTS = {"pull_request", "push", "workflow_dispatch"}
PLATFORM_FRAGILE_PREFLIGHT = "PlatformFragilePreflight"
RESOLVE_LINUX_ENVIRONMENT = "ResolveLinuxEnvironment"
ANALYSIS_ENVIRONMENT_FAMILY = "noble-qt693-analysis"
RELEASE_QUALIFICATION_PREFLIGHT = "ReleaseQualificationPreflight"
CI_PLATFORM_PREFLIGHT_MESSAGE = (
    "CI Build platform-fragile preflight must run in parallel with "
    "version/prefetch roots and precede every first-party application job"
)
EXPENSIVE_PLATFORM_PREFLIGHT_MESSAGE = (
    "CodeQL, Coverage, and Static analysis expensive jobs must depend on "
    "an exact scoped platform-fragile preflight and the locked environment resolver"
)
LOCKED_ANALYSIS_ENVIRONMENT_MESSAGE = (
    "CodeQL, Coverage, and Static analysis expensive jobs must run inside the "
    "verified locked analysis environment image"
)
CI_PLATFORM_PARALLEL_ROOTS = CI_BUILD_ROOT_JOBS
CI_PLATFORM_PREFLIGHT_APPLICATION_JOBS = set(CI_BUILD_PACKAGE_ENABLEMENT)


def direct_mapping_fields_are_unique(
    block: list[str], parent_indent: int, direct_indents: set[int]
) -> bool:
    keys = [
        entry.group("key")
        for line in block
        if (entry := KEY_VALUE_RE.match(line)) is not None
        and len(entry.group("indent")) in direct_indents
    ]
    return len(keys) == len(set(keys)) and all(
        len(line) - len(line.lstrip()) >= parent_indent
        for line in block
        if strip_yaml_comment(line)
    )


def workflow_job_direct_fields_are_unique(block: list[str]) -> bool:
    if not block or (header := KEY_VALUE_RE.match(block[0])) is None:
        return False
    job_indent = len(header.group("indent"))
    return direct_mapping_fields_are_unique(block[1:], job_indent, {job_indent + 2})


def workflow_step_direct_fields_are_unique(step: list[str]) -> bool:
    if not step or (item := LIST_ITEM_RE.match(step[0])) is None:
        return False
    item_indent = len(item.group("indent"))
    return direct_mapping_fields_are_unique(
        step, item_indent, {item_indent, item_indent + 2}
    )


def exact_platform_fragile_steps(
    block: list[str], *, release_qualification: bool
) -> bool:
    steps = workflow_step_blocks(block)
    if any(not workflow_step_direct_fields_are_unique(step) for step in steps):
        return False
    try:
        parsed = [workflow_step_fields(step) for step in steps]
    except ValueError:
        return False

    if any(
        fields.get("continue-on-error") not in {None, "false"}
        for fields, _ in parsed
    ):
        return False

    expected_setup = [
        (
            {
                "uses": "actions/checkout@"
                + REVIEWED_ACTION_REVISIONS["actions/checkout"]
            },
            {"with": {"persist-credentials": "false"}},
        ),
        (
            {
                "uses": "actions/setup-python@"
                + REVIEWED_ACTION_REVISIONS["actions/setup-python"]
            },
            {"with": {"python-version": "3.8"}},
        ),
        (
            {
                "name": "Run narrow platform-fragile lint",
                "run": (
                    PLATFORM_FRAGILE_COMMAND
                    if release_qualification
                    else SCOPED_PLATFORM_FRAGILE_COMMAND
                ),
            },
            {},
        ),
    ]
    if release_qualification:
        expected_setup.append((
            {
                "name": "Verify macOS upload and diagnostics contracts",
                "run": "python3 tests/scripts/test_ci_release_artifact_upload.py",
            },
            {},
        ))
    if len(parsed) != len(expected_setup) + int(release_qualification):
        return False
    for (fields, children), (required_fields, required_children) in zip(
        parsed, expected_setup
    ):
        direct_fields = {
            key: value for key, value in fields.items() if key not in children
        }
        if direct_fields != required_fields:
            return False
        if children != required_children:
            return False

    if not release_qualification:
        return True

    release_fields, release_children = parsed[-1]
    release_direct_fields = {
        key: value for key, value in release_fields.items() if key not in release_children
    }
    return (
        set(release_direct_fields) == {"name", "if", "shell", "run"}
        and set(release_children) == {"env"}
        and release_fields.get("name") == "Verify release qualification inputs"
        and release_fields.get("if")
        == "${{ github.event_name == 'workflow_dispatch' && inputs.qualification-mode == 'release' }}"
        and release_fields.get("shell") == "bash"
        and bool(release_fields.get("run"))
    )


def platform_fragile_preflight_issues(
    text: str, *, ci_build: bool, expensive_job: str | None = None
) -> list[str]:
    message = (
        CI_PLATFORM_PREFLIGHT_MESSAGE
        if ci_build
        else EXPENSIVE_PLATFORM_PREFLIGHT_MESSAGE
    )
    lines = text.splitlines()
    scalar_body_lines = yaml_scalar_body_lines(lines)
    quoted_control_key = re.compile(r'''^\s*["'][^"']+["']\s*:''')
    if any(
        index not in scalar_body_lines and quoted_control_key.match(line)
        for index, line in enumerate(lines)
    ):
        return [message]
    if any(
        (entry := KEY_VALUE_RE.match(line)) is not None
        and not entry.group("indent")
        and entry.group("key") == "defaults"
        for line in lines
    ):
        return [message]

    triggers = workflow_trigger_mapping(text)
    if triggers is None or set(triggers) != PLATFORM_FRAGILE_EVENTS:
        return [message]

    jobs_mapping = workflow_mapping_block(lines, "jobs", 0)
    blocks = workflow_job_blocks(text)
    needs = workflow_job_needs(text)
    if jobs_mapping is None or any(
        not workflow_job_direct_fields_are_unique(block)
        for block in blocks.values()
    ):
        return [message]
    preflight = (
        RELEASE_QUALIFICATION_PREFLIGHT
        if ci_build
        else PLATFORM_FRAGILE_PREFLIGHT
    )
    block = blocks.get(preflight)
    if block is None or (header := KEY_VALUE_RE.match(block[0])) is None:
        return [message]

    job_indent = len(header.group("indent"))
    direct_job_fields = {
        entry.group("key")
        for line in block[1:]
        if (entry := KEY_VALUE_RE.match(line)) is not None
        and len(entry.group("indent")) == job_indent + 2
    }
    expected_job_fields = {"name", "runs-on", "steps"}
    if ci_build:
        expected_job_fields.add("if")
    if direct_job_fields != expected_job_fields:
        return [message]

    expected_name = (
        CI_BUILD_PRODUCER_NAME_PREFIX + "Release and platform-fragile preflight"
        if ci_build
        else "Platform-fragile preflight"
    )
    if (
        workflow_job_direct_value(block, "name") != expected_name
        or workflow_job_direct_value(block, "runs-on") != "ubuntu-24.04"
        or workflow_job_direct_value(block, "continue-on-error")
        not in {None, "false"}
        or not exact_platform_fragile_steps(
            block, release_qualification=ci_build
        )
    ):
        return [message]

    condition = workflow_job_direct_value(block, "if")
    if ci_build:
        if condition != CI_BUILD_ORDINARY_IF:
            return [message]
    elif condition is not None:
        return [message]

    try:
        roots = {job for job, dependencies in needs.items() if not dependencies}
        ancestors = {
            job: workflow_job_ancestors(needs, job) for job in needs
        }
    except ValueError:
        return [message]

    if ci_build:
        protected_jobs = CI_PLATFORM_PREFLIGHT_APPLICATION_JOBS
        if roots != ({preflight, "EnvironmentModePreflight", "DependencyModePreflight"} | CI_PLATFORM_PARALLEL_ROOTS):
            return [message]
        if any(
            preflight not in ancestors.get(job, set()) for job in protected_jobs
        ):
            return [message]
    else:
        protected_jobs = (
            {expensive_job, RESOLVE_LINUX_ENVIRONMENT}
            if expensive_job is not None
            else set()
        )

    if any(
        (condition := workflow_job_direct_value(blocks[job], "if")) is not None
        and re.search(r"\b(?:always|failure|cancelled)\s*\(", condition)
        for job in protected_jobs
        if job in blocks
    ):
        return [message]

    if not ci_build and (
        expensive_job is None
        or set(needs) != {preflight, RESOLVE_LINUX_ENVIRONMENT, expensive_job}
        or roots != {preflight, RESOLVE_LINUX_ENVIRONMENT}
        or needs.get(expensive_job) != {preflight, RESOLVE_LINUX_ENVIRONMENT}
        or preflight not in ancestors[expensive_job]
    ):
        return [message]

    return []


def locked_analysis_environment_issues(text: str, *, expensive_job: str) -> list[str]:
    """Require analysis jobs to run inside the verified locked image.

    The resolver job verifies the reviewed lock, signed provenance and public
    registry identity before the expensive job starts; the expensive job then
    runs as a whole-job container on exactly that digest. Host provisioning
    (apt, agent-setup, floating tool downloads) must not reappear inside it.
    """
    message = LOCKED_ANALYSIS_ENVIRONMENT_MESSAGE
    blocks = workflow_job_blocks(text)
    resolver = blocks.get(RESOLVE_LINUX_ENVIRONMENT)
    job_block = blocks.get(expensive_job)
    if resolver is None or job_block is None:
        return [message]

    header = KEY_VALUE_RE.match(resolver[0])
    if header is None:
        return [message]
    resolver_indent = len(header.group("indent"))
    if (
        workflow_job_direct_value(resolver, "name") != "Resolve locked analysis environment"
        or workflow_job_direct_value(resolver, "runs-on") != "ubuntu-24.04"
        or workflow_job_direct_value(resolver, "if") is not None
    ):
        return [message]

    resolver_fields = {
        entry.group("key")
        for line in resolver[1:]
        if (entry := KEY_VALUE_RE.match(line)) is not None
        and len(entry.group("indent")) == resolver_indent + 2
    }
    if resolver_fields != {"name", "runs-on", "outputs", "steps"}:
        return [message]

    resolver_active = "\n".join(
        active for line in resolver if (active := strip_yaml_comment(line))
    )
    if (
        "outputs:" not in resolver_active
        or "image: ${{ steps.prepare.outputs.image }}" not in resolver_active
    ):
        return [message]

    steps = list(workflow_step_blocks(resolver))
    if len(steps) != 2:
        return [message]
    checkout_fields, checkout_with = workflow_step_fields(steps[0])
    if (
        checkout_fields.get("uses")
        != f"actions/checkout@{REVIEWED_ACTION_REVISIONS['actions/checkout']}"
        or checkout_with.get("with", {}).get("persist-credentials") != "false"
    ):
        return [message]
    prepare_fields, prepare_with = workflow_step_fields(steps[1])
    prepare_inputs = prepare_with.get("with", {})
    if (
        prepare_fields.get("id") != "prepare"
        or prepare_fields.get("uses") != "./.github/actions/prepare-linux-environment"
        or prepare_inputs.get("family") != ANALYSIS_ENVIRONMENT_FAMILY
        or prepare_inputs.get("pull") != "false"
        or prepare_inputs.get("retag") != "false"
    ):
        return [message]

    job_header = KEY_VALUE_RE.match(job_block[0])
    if job_header is None:
        return [message]
    job_indent = len(job_header.group("indent"))
    if any(
        len(line) - len(line.lstrip()) == job_indent + 2
        and re.match(r'''^\s*["'][^"']+["']\s*:''', line)
        for line in job_block[1:]
    ):
        return [message]
    container = workflow_mapping_block(job_block, "container", job_indent + 2)
    if container is None:
        return [message]
    for key, expected in (
        ("image", "${{ needs.ResolveLinuxEnvironment.outputs.image }}"),
        ("options", "--init"),
    ):
        value, lines = container.get(key, ("", []))
        entry = KEY_VALUE_RE.match(lines[0]) if lines else None
        if (
            value != expected
            or entry is None
            or len(entry.group("indent")) != job_indent + 4
            or scalar(entry.group("value")) != expected
            or any(strip_yaml_comment(line) for line in lines[1:])
        ):
            return [message]

    job_active = "\n".join(
        active for line in job_block if (active := strip_yaml_comment(line))
    )
    if (
        "apt-get" in job_active
        or "agent-setup" in job_active
        or "install-qt" in job_active
    ):
        return [message]
    if (
        "name: Restore CPM cache" not in job_active
        or "uses: ./.github/actions/prefetch-cpm-cache" not in job_active
    ):
        return [message]
    # Whole-job containers run as root while the mounted workspace stays owned
    # by the runner user; raw git commands fail closed (exit 128) without the
    # explicit safe.directory exception.
    if 'git config --global --add safe.directory "$GITHUB_WORKSPACE"' not in job_active:
        return [message]
    # Run steps without an explicit shell resolve to sh (not bash) in
    # whole-job containers, so bash-only scripts must declare shell: bash.
    for step in workflow_step_blocks(job_block):
        fields, _ = workflow_step_fields(step)
        if "run" in fields and fields.get("shell") != "bash":
            return [message]

    return []


def ci_manifests(root: Path) -> list[Path]:
    paths = set()
    for pattern in ("*.yml", "*.yaml"):
        paths.update((root / ".github" / "workflows").glob(pattern))
    for pattern in ("action.yml", "action.yaml"):
        paths.update((root / ".github" / "actions").glob(f"**/{pattern}"))
    return sorted(paths)


def native_macos_identity_issues(workflow: str, catalog: dict, adb_lock: dict,
                                 ios_toolchain_script: str) -> list[str]:
    """Keep selected Xcode and both native producer locks in one reviewed state."""
    issues = []
    developer_dir = "/Applications/Xcode_26.6.app/Contents/Developer"
    xcode = ["Xcode 26.6", "Build version 17F113"]
    sdk_path = developer_dir + "/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk"
    if (f"export DEVELOPER_DIR={developer_dir}" not in workflow
            or "Build version 17F113" not in workflow
            or f'DEVELOPER_DIR = "{developer_dir}"' not in ios_toolchain_script):
        issues.append("native macOS Xcode selection differs from the reviewed 26.6 build")
    jobs = workflow_job_blocks(workflow)
    try:
        targets = catalog["targets"]
        toolchains = adb_lock["toolchains"]
        for arch, runner, producer_jobs in (
                ("x86_64", "macos-26-intel", ("BuildAdbMacX64", "BuildIosNativeX64")),
                # Both arm64 producers share one capacity-constrained macos-26 runner.
                ("arm64", "macos-26", (CI_BUILD_ARM64_NATIVE_JOB, "MacArmPackages"))):
            for job in producer_jobs:
                if workflow_job_direct_value(jobs.get(job, []), "runs-on") != runner:
                    issues.append(f"{job}: native macOS runner differs from the reviewed lock")
            ios = targets["ios-" + arch]
            adb_target = targets["adb-macos-" + arch]
            adb = toolchains["macos-" + arch]
            if ios["runner"] != runner or adb_target["runner"] != runner:
                issues.append(f"{arch}: native catalog runner differs from the workflow")
            observed = ios["toolchain"]
            if (observed["xcode"] != xcode or observed["sdk_version"] != "26.5"
                    or observed["sdk_path"] != sdk_path):
                issues.append(f"{arch}: iOS Xcode/SDK lock differs from the selected toolchain")
            if (adb.get("runner_image") != runner or adb.get("hosted_image_family") != "macos26"
                    or adb.get("developer_dir") != developer_dir or adb.get("xcode") != xcode
                    or adb.get("sdk_version") != observed["sdk_version"]
                    or adb.get("sdk_path") != observed["sdk_path"]
                    or adb.get("clang_identity") != observed["clang"]
                    or adb.get("compiler_version") not in observed["clang"]):
                issues.append(f"{arch}: ADB Xcode/SDK/clang lock differs from the iOS producer")
    except (KeyError, TypeError, ValueError):
        issues.append("native macOS toolchain locks are missing required target identities")
    return issues


def check_repo(root: Path) -> list[str]:
    issues: list[str] = []
    workflows = root / ".github" / "workflows"
    for path in ci_manifests(root):
        text = path.read_text()
        issues.extend(check_checkout_blocks(path.relative_to(root), text))
        issues.extend(f"{path.relative_to(root)}: {issue}" for issue in github_api_flag_issues(text))
        if path.parent == workflows:
            issues.extend(f"{path.relative_to(root)}: {issue}" for issue in workflow_schedule_issues(text))
    for action, expected_steps in DOCKER_INIT_ACTION_STEPS.items():
        path = root / ".github" / "actions" / action / "action.yml"
        if not path.is_file():
            issues.append(f"{path.relative_to(root)}: {DOCKER_INIT_MESSAGE} (missing scoped action)")
            continue
        issues.extend(
            f"{path.relative_to(root)}: {issue}"
            for issue in docker_init_action_issues(path.read_text(), expected_steps)
        )
    for path in sorted((root / "scripts").glob("*.sh")):
        # Reuse the same run-block shell scanner for sibling release helpers.
        shell_block = "steps:\n  - run: |\n" + "\n".join("      " + line for line in path.read_text().splitlines())
        issues.extend(f"{path.relative_to(root)}: {issue}" for issue in github_api_flag_issues(shell_block))

    for path in sorted((root / "tests" / "sanitizers").glob("*_suppressions.txt")):
        text = path.read_text()
        for match in BROAD_SUPPRESSION_RE.finditer(text):
            line = text.count("\n", 0, match.start()) + 1
            issues.append(
                f"{path.relative_to(root)}:{line}: broad sanitizer suppression can hide first-party defects"
            )

    coverage_text = (workflows / "coverage.yml").read_text()
    issues.extend(
        f".github/workflows/coverage.yml: {issue}"
        for issue in coverage_workflow_issues(coverage_text)
    )
    issues.extend(
        f".github/workflows/coverage.yml: {issue}"
        for issue in platform_fragile_preflight_issues(
            coverage_text, ci_build=False, expensive_job="coverage"
        )
    )
    issues.extend(
        f".github/workflows/coverage.yml: {issue}"
        for issue in locked_analysis_environment_issues(
            coverage_text, expensive_job="coverage"
        )
    )
    if "actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a" not in coverage_text:
        issues.append(
            ".github/workflows/coverage.yml: coverage artifact upload must use a reviewed commit SHA"
        )

    codeql_text = (workflows / "codeql-analysis.yml").read_text()
    issues.extend(
        f".github/workflows/codeql-analysis.yml: {issue}"
        for issue in codeql_workflow_issues(codeql_text)
    )
    issues.extend(
        f".github/workflows/codeql-analysis.yml: {issue}"
        for issue in platform_fragile_preflight_issues(
            codeql_text, ci_build=False, expensive_job="analyze"
        )
    )
    issues.extend(
        f".github/workflows/codeql-analysis.yml: {issue}"
        for issue in locked_analysis_environment_issues(
            codeql_text, expensive_job="analyze"
        )
    )
    thirdparty_text = (root / "3rdparty" / "CMakeLists.txt").read_text()
    issues.extend(
        f"3rdparty/CMakeLists.txt: {issue}"
        for issue in codeql_thirdparty_target_issues(thirdparty_text)
    )
    agent_setup_path = (
        root / ".github" / "actions" / "agent-setup" / "action.yml"
    )
    issues.extend(
        f".github/actions/agent-setup/action.yml: {issue}"
        for issue in agent_setup_cpm_issues(agent_setup_path.read_text())
    )
    windows_package_path = (
        root / ".github" / "actions" / "agent-package-win" / "action.yml"
    )
    issues.extend(
        f".github/actions/agent-package-win/action.yml: {issue}"
        for issue in windows_package_action_issues(windows_package_path.read_text())
    )

    static_text = (workflows / "static-analysis.yml").read_text()
    issues.extend(
        f".github/workflows/static-analysis.yml: {issue}"
        for issue in static_analysis_workflow_issues(static_text)
    )
    issues.extend(
        f".github/workflows/static-analysis.yml: {issue}"
        for issue in platform_fragile_preflight_issues(
            static_text, ci_build=False, expensive_job="static-analysis"
        )
    )
    issues.extend(
        f".github/workflows/static-analysis.yml: {issue}"
        for issue in locked_analysis_environment_issues(
            static_text, expensive_job="static-analysis"
        )
    )
    changed_tidy_runner = (root / "scripts" / "run_changed_clang_tidy.py").read_text()
    for extension in (".cxx", ".hh", ".hxx"):
        if extension not in changed_tidy_runner:
            issues.append(
                f"scripts/run_changed_clang_tidy.py: static analysis must include {extension} files"
            )
    header_filter = (root / ".clang-tidy").read_text()
    if ".*/klogg/src/.*\\.(h|hh|hpp|hxx)$" not in header_filter:
        issues.append(
            ".clang-tidy: header filter must admit headers in new first-party modules"
        )
    issues.extend(
        cppcheck_suppression_issues(
            (root / "tests" / "cppcheck_suppressions.txt").read_text()
        )
    )

    stable_release_text = (workflows / "ci-release.yml").read_text()
    issues.extend(
        f".github/workflows/ci-release.yml: {issue}"
        for issue in stable_release_workflow_issues(stable_release_text)
    )
    continuous_release_text = (workflows / "ci-continuous.yml").read_text()
    issues.extend(
        f".github/workflows/ci-continuous.yml: {issue}"
        for issue in continuous_release_workflow_issues(continuous_release_text)
    )

    producer_path = workflows / "ci-environments.yml"
    if not producer_path.is_file():
        issues.append(".github/workflows/ci-environments.yml: explicit environment producer workflow is missing")
    else:
        issues.extend(f".github/workflows/ci-environments.yml: {issue}"
                      for issue in ci_environment_workflow_issues(producer_path.read_text()))

    ios_evidence_path = workflows / "ci-ios-host-evidence.yml"
    if not ios_evidence_path.is_file():
        issues.append(".github/workflows/ci-ios-host-evidence.yml: isolated iOS host diagnostic workflow is missing")
    else:
        issues.extend(f".github/workflows/ci-ios-host-evidence.yml: {issue}"
                      for issue in ci_ios_host_evidence_workflow_issues(ios_evidence_path.read_text()))

    dependency_path = workflows / "ci-dependencies.yml"
    if not dependency_path.is_file():
        issues.append(".github/workflows/ci-dependencies.yml: read-only native qualification workflow is missing")
    else:
        issues.extend(f".github/workflows/ci-dependencies.yml: {issue}"
                      for issue in ci_dependency_workflow_issues(dependency_path.read_text()))

    ci_text = (workflows / "ci-build.yml").read_text()
    issues.extend(
        f".github/workflows/ci-build.yml: {issue}"
        for issue in native_macos_identity_issues(
            ci_text,
            json.loads((root / "ci/dependencies/catalog.json").read_text()),
            json.loads((root / "packaging/adb/adb-helper.lock.json").read_text()),
            (root / "scripts/ci_dependency_toolchain.py").read_text(),
        )
    )
    issues.extend(
        f".github/workflows/ci-build.yml: {issue}"
        for issue in ci_build_workflow_issues(ci_text)
    )
    issues.extend(
        f".github/workflows/ci-build.yml: {issue}"
        for issue in platform_fragile_preflight_issues(
            ci_text, ci_build=True
        )
    )
    if not all(
        marker in ci_text
        for marker in (
            "github.event_name == 'workflow_dispatch' && github.run_id || github.ref",
            "inputs.qualification-mode == 'validation'",
        )
    ):
        issues.append(
            ".github/workflows/ci-build.yml: release qualification must use an isolated non-cancelable concurrency group"
        )
    for workflow_name in (
        "ci-build.yml",
        "lint.yml",
        "codeql-analysis.yml",
        "coverage.yml",
        "static-analysis.yml",
    ):
        workflow_path = workflows / workflow_name
        concurrency = workflow_mapping_block(
            workflow_path.read_text().splitlines(), "concurrency", 0
        )
        group = concurrency.get("group", ("",))[0] if concurrency else ""
        cancel = concurrency.get("cancel-in-progress", ("",))[0] if concurrency else ""
        if not group or not cancel or cancel.lower() == "false":
            issues.append(
                f".github/workflows/{workflow_name}: PR/push CI workflow must declare a "
                "concurrency group with cancel-in-progress enabled so new runs cancel superseded runners"
            )
    if "detect_container_overflow=0" in ci_text:
        issues.append(
            ".github/workflows/ci-build.yml: container-overflow detection must not be disabled globally"
        )
    mac_section = ci_text.partition("  MacPackages:")[2].partition("  WindowsPackages:")[0]
    if has_unsupported_macos_lsan(mac_section):
        issues.append(
            ".github/workflows/ci-build.yml: Apple ASan does not support detect_leaks=1"
        )

    for name in ("coverage-line.txt", "coverage-branch.txt"):
        path = root / ".github" / "baselines" / name
        try:
            coverage_floor(path)
        except (OSError, ValueError):
            issues.append(
                f"{path.relative_to(root)}: coverage floor must be a finite positive percentage no greater than 100"
            )

    issues.extend(script_test_posix_shell_pipefail_issues(root / "tests" / "scripts"))

    return issues


def script_test_posix_shell_pipefail_issues(tests_dir: Path) -> list[str]:
    """Reject tests/scripts/*.py that invoke /bin/sh with bash-only pipefail.

    On macOS /bin/sh accepts `set -o pipefail`, while on Ubuntu /bin/sh is dash
    and exits with `Illegal option -o pipefail`.
    """
    issues: list[str] = []
    if not tests_dir.is_dir():
        return issues
    sh_exec_re = re.compile(r"""\[\s*["']/bin/sh["']\s*,\s*["']-c["']""")
    for path in sorted(tests_dir.glob("*.py")):
        if path.name == "test_lint_ci_quality.py":
            continue
        text = path.read_text(encoding="utf-8")
        if sh_exec_re.search(text) and "pipefail" in text:
            issues.append(
                f"{path.name}: invokes ['/bin/sh', '-c', ...] with 'pipefail'; "
                "use ['bash', '-c', ...] because Ubuntu /bin/sh is dash"
            )
    return issues


def main() -> int:
    root = Path(__file__).resolve().parent.parent
    issues = check_repo(root)
    if issues:
        print("\n".join(issues))
        return 1
    print("OK: CI quality gates are not silently weakened.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
