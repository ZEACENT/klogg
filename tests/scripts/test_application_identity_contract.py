from __future__ import annotations

import os
import pathlib
import re
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


ROOT = pathlib.Path(__file__).parents[2]
PROJECT_CMAKE = ROOT / "CMakeLists.txt"
PREPARE_VERSION = ROOT / "cmake" / "prepare_version.cmake"
APP_CMAKE = ROOT / "src" / "app" / "CMakeLists.txt"
PLIST_TEMPLATE = ROOT / "cmake" / "MacOSXBundleInfo.plist.in"
DISTRIBUTION = ROOT / "packaging" / "osx" / "distribution.xml"
DISTRIBUTION_TEMPLATE = ROOT / "packaging" / "osx" / "distribution.xml.in"
CI_BUILD = ROOT / ".github" / "workflows" / "ci-build.yml"
CI_CONTAINER_SUFFIX_VALIDATOR = ROOT / "scripts" / "validate_ci_container_suffix.py"
CI_CONTAINER_CONSUMERS = (
    CI_BUILD,
    ROOT / ".github" / "actions" / "docker-build" / "action.yml",
    ROOT / ".github" / "actions" / "docker-run-tests" / "action.yml",
    ROOT / ".github" / "actions" / "docker-package" / "action.yml",
)
PERSISTENT_INFO = ROOT / "src" / "settings" / "src" / "persistentinfo.cpp"
DESKTOP_FILE = ROOT / "packaging" / "linux" / "klogg.desktop"

LEGACY_OWNER = "vari" + "ar"
CANONICAL_OWNER = "ZEACENT"
CANONICAL_OWNER_LOWER = CANONICAL_OWNER.lower()
CANONICAL_IMAGE_PREFIX = f"{CANONICAL_OWNER_LOWER}/klogg"
KNOWN_LEGACY_FORKS = {
    f"{LEGACY_OWNER}/maddy",
    f"{LEGACY_OWNER}/klogg_karchive",
    f"{LEGACY_OWNER}/KDSingleApplication",
    f"{LEGACY_OWNER}/klogg_exprtk",
    f"{LEGACY_OWNER}/oneTBB",
}
CI_IMAGE_ENV_EXPRESSION = (
    "${{ env.KLOGG_CI_IMAGE_PREFIX }}"
    "${{ env.KLOGG_CONTAINER_SUFFIX }}"
)
CI_IMAGE_INPUT_EXPRESSION = (
    "${{ env.KLOGG_CI_IMAGE_PREFIX }}"
    "${{ inputs.container-suffix }}"
)


def read(path: pathlib.Path) -> str:
    return path.read_text(encoding="utf-8")


GENERATED_ROOTS = {
    ".ccache",
    ".git",
    "build_root",
    "cpm_cache",
    "prefetch_artifacts",
    "ios-native-sources",
    "packages-all",
    "test_tmp",
}
GENERATED_PATHS = {("3rdparty", "boost")}


def is_generated_path(relative: pathlib.Path) -> bool:
    if not relative.parts:
        return False
    first = relative.parts[0]
    if first in GENERATED_ROOTS:
        return True
    # Out-of-tree build/cache directories inside the checkout: .gitignore
    # already anticipates the suffixed variants (/build_root_*/, /cpm_cache_*/),
    # so a developer building in-tree under a suffixed name must not fail
    # the source-inventory assertions. The underscore keeps ordinary tracked
    # directories that merely share the prefix (e.g. cpm_cache_tools/) inside
    # the contract's scope.
    if first.startswith("build_root_") or first.startswith("cpm_cache_"):
        return True
    return any(
        relative.parts[: len(prefix)] == prefix for prefix in GENERATED_PATHS
    )


def repository_files(root: pathlib.Path = ROOT) -> list[pathlib.Path]:
    root = root.resolve()
    if not root.is_dir() or not (root / "CMakeLists.txt").is_file():
        raise RuntimeError(f"invalid klogg source root: {root}")

    try:
        result = subprocess.run(
            [
                "git",
                "-C",
                str(root),
                "ls-files",
                "--cached",
                "--others",
                "--exclude-standard",
                "-z",
            ],
            check=False,
            capture_output=True,
        )
    except OSError:
        result = None

    if result is not None and result.returncode == 0:
        files = [
            pathlib.Path(relative.decode("utf-8"))
            for relative in result.stdout.split(b"\0")
            if relative
        ]
    else:
        files = []
        for directory, names, file_names in os.walk(root):
            relative_directory = pathlib.Path(directory).relative_to(root)
            names[:] = [
                name
                for name in names
                if not is_generated_path(relative_directory / name)
            ]
            files.extend(
                relative_directory / name
                for name in file_names
                if not is_generated_path(relative_directory / name)
            )

    files = [relative for relative in files if not is_generated_path(relative)]
    files = sorted(set(files), key=lambda path: path.as_posix())
    if not files:
        raise RuntimeError(f"source inventory is empty: {root}")
    return files


def tracked_text_lines(root: pathlib.Path = ROOT):
    for relative in repository_files(root):
        path = root / relative
        if not path.is_file():
            continue
        data = path.read_bytes()
        if b"\0" in data:
            continue
        try:
            text = data.decode("utf-8")
        except UnicodeDecodeError:
            continue
        for line_number, line in enumerate(text.splitlines(), 1):
            yield relative.as_posix(), line_number, line


def cmake_sources(root: pathlib.Path = ROOT) -> dict[str, str]:
    return {
        relative.as_posix(): read(root / relative)
        for relative in repository_files(root)
        if relative.name == "CMakeLists.txt" or relative.suffix == ".cmake"
    }


def unexpected_legacy_owner_references(root: pathlib.Path = ROOT):
    legacy_pattern = re.compile(re.escape(LEGACY_OWNER), re.IGNORECASE)
    commit_url = re.compile(
        rf"https://github\.com/{re.escape(LEGACY_OWNER)}/klogg/commit/[0-9a-f]+",
        re.IGNORECASE,
    )
    markdown_link = re.compile(r"\[[^\]\r\n]*\]\((https://github\.com/[^\s)]+)\)")
    upstream_url = f"https://github.com/{LEGACY_OWNER}/klogg"
    documented_links = {
        "README.md": {upstream_url, f"https://github.com/{LEGACY_OWNER}"},
        "CONTRIBUTING.md": {upstream_url},
        "docs/TECHNICAL_DOCUMENTATION.md": {upstream_url},
        "website/content/_index.md": {upstream_url},
        "docs/DEPENDENCIES.md": {
            f"https://github.com/{fork}" for fork in KNOWN_LEGACY_FORKS
        },
    }

    unexpected = []
    for relative, line_number, line in tracked_text_lines(root):
        if legacy_pattern.search(line) is None:
            continue

        remainder = line
        if relative == "CHANGELOG.md":
            remainder = commit_url.sub("", remainder)
        elif relative in documented_links:
            remainder = markdown_link.sub(
                lambda match: "" if match[1] in documented_links[relative] else match[0],
                remainder,
            )
        elif relative == "3rdparty/CMakeLists.txt":
            if line.strip() in KNOWN_LEGACY_FORKS:
                remainder = ""
        elif relative == "cmake/prefetch_cpm/CMakeLists.txt":
            if line.strip() in {
                f"GITHUB_REPOSITORY {fork}" for fork in KNOWN_LEGACY_FORKS
            }:
                remainder = ""

        if legacy_pattern.search(remainder) is not None:
            unexpected.append(f"{relative}:{line_number}: {line.strip()}")

    return unexpected


class RepositoryInventoryFallbackTest(unittest.TestCase):
    def make_root(self) -> pathlib.Path:
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = pathlib.Path(temporary.name)
        (root / "CMakeLists.txt").write_text("project(klogg)\n", encoding="utf-8")
        return root

    def unavailable_git(self):
        return mock.patch.object(
            subprocess,
            "run",
            return_value=subprocess.CompletedProcess(
                args=["git"], returncode=128, stdout=b"", stderr=b"not a repository"
            ),
        )

    def test_git_inventory_excludes_generated_artifact_roots(self):
        root = self.make_root()
        generated = root / "prefetch_artifacts" / "large-source.txt"
        generated.parent.mkdir()
        generated.write_text(f"generated {LEGACY_OWNER}\n", encoding="utf-8")
        source = root / "future-component" / "nested.txt"
        source.parent.mkdir()
        source.write_text("first-party\n", encoding="utf-8")
        inventory = b"CMakeLists.txt\0prefetch_artifacts/large-source.txt\0future-component/nested.txt\0"

        with mock.patch.object(
            subprocess,
            "run",
            return_value=subprocess.CompletedProcess(
                args=["git"], returncode=0, stdout=inventory, stderr=b""
            ),
        ):
            files = repository_files(root)

        self.assertEqual(files, [pathlib.Path("CMakeLists.txt"), pathlib.Path("future-component/nested.txt")])

    def test_gitless_inventory_audits_unknown_first_party_roots(self):
        root = self.make_root()
        source = root / "future-component" / "nested.txt"
        source.parent.mkdir(parents=True)
        source.write_text(f"unexpected {LEGACY_OWNER} owner\n", encoding="utf-8")

        with self.unavailable_git():
            failures = unexpected_legacy_owner_references(root)

        self.assertEqual(
            failures,
            [f"future-component/nested.txt:1: unexpected {LEGACY_OWNER} owner"],
        )

    def test_documented_upstream_links_survive_documentation_reorganization(self):
        root = self.make_root()
        examples = {
            "README.md": f"Built on [{LEGACY_OWNER}/klogg](https://github.com/{LEGACY_OWNER}/klogg).",
            "CONTRIBUTING.md": f"Upstream: [klogg](https://github.com/{LEGACY_OWNER}/klogg).",
            "docs/TECHNICAL_DOCUMENTATION.md": f"Fork of [klogg](https://github.com/{LEGACY_OWNER}/klogg).",
            "website/content/_index.md": f"Based on [klogg](https://github.com/{LEGACY_OWNER}/klogg).",
            "docs/DEPENDENCIES.md": "\n".join(
                f"| [{fork}](https://github.com/{fork}) | pinned source |"
                for fork in sorted(KNOWN_LEGACY_FORKS)
            ),
        }
        for relative, content in examples.items():
            path = root / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content + "\n", encoding="utf-8")
        with self.unavailable_git():
            self.assertEqual(unexpected_legacy_owner_references(root), [])

    def test_upstream_link_allowance_does_not_hide_other_legacy_identity(self):
        cases = (
            ("docs/DEPENDENCIES.md", f"[download](https://github.com/{LEGACY_OWNER}/klogg/releases)"),
            ("docs/DEPENDENCIES.md", f"[unknown](https://github.com/{LEGACY_OWNER}/unknown)"),
            ("docs/DEPENDENCIES.md", f"[maddy](https://github.com/{LEGACY_OWNER}/maddy-extra)"),
            ("docs/DEPENDENCIES.md", f"[maddy](https://github.com/{LEGACY_OWNER}/maddy"),
            ("README.md", f"[upstream](https://github.com/{LEGACY_OWNER}/klogg) image={LEGACY_OWNER}/klogg"),
            ("src/app/main.cpp", f"// [upstream](https://github.com/{LEGACY_OWNER}/klogg)"),
            ("docs/new-guide.md", f"[upstream](https://github.com/{LEGACY_OWNER}/klogg)"),
            (".github/FUNDING.yml", f"github: {LEGACY_OWNER}"),
        )
        for relative, content in cases:
            with self.subTest(relative=relative, content=content):
                root = self.make_root()
                path = root / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content + "\n", encoding="utf-8")
                with self.unavailable_git():
                    failures = unexpected_legacy_owner_references(root)
                self.assertEqual(failures, [f"{relative}:1: {content}"])

    def test_gitless_cmake_inventory_uses_the_same_complete_file_set(self):
        root = self.make_root()
        policy = root / "future-component" / "policy.cmake"
        policy.parent.mkdir(parents=True)
        policy.write_text("set(FUTURE_COMPONENT ON)\n", encoding="utf-8")

        with self.unavailable_git():
            sources = cmake_sources(root)

        self.assertEqual(
            set(sources), {"CMakeLists.txt", "future-component/policy.cmake"}
        )

    def test_gitless_inventory_excludes_only_generated_workspace_roots(self):
        root = self.make_root()
        for relative in (
            "build_root/generated.txt",
            "cpm_cache/dependency.txt",
            "3rdparty/boost/generated.txt",
        ):
            path = root / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(f"generated {LEGACY_OWNER}\n", encoding="utf-8")
        source = root / "new-first-party" / "source.txt"
        source.parent.mkdir()
        source.write_text(f"first-party {LEGACY_OWNER}\n", encoding="utf-8")

        with self.unavailable_git():
            failures = unexpected_legacy_owner_references(root)

        self.assertEqual(
            failures,
            [f"new-first-party/source.txt:1: first-party {LEGACY_OWNER}"],
        )

    def test_gitless_inventory_fails_closed_without_source_sentinel(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        with self.unavailable_git(), self.assertRaisesRegex(
            RuntimeError, "invalid klogg source root"
        ):
            repository_files(pathlib.Path(temporary.name))


class ApplicationIdentityContractTest(unittest.TestCase):
    def test_cmake_defines_one_canonical_identity_source(self):
        sources = cmake_sources()
        combined = "\n".join(sources.values())
        project = read(PROJECT_CMAKE)
        failures = []

        owner_declarations = re.findall(
            r"set\(\s*KLOGG_REPOSITORY_OWNER\s+\"?([^\s\)\"]+)\"?\s*\)",
            combined,
            re.IGNORECASE,
        )
        if owner_declarations != [CANONICAL_OWNER]:
            failures.append(
                "expected exactly one CMake KLOGG_REPOSITORY_OWNER declaration "
                f"equal to {CANONICAL_OWNER}, found {owner_declarations}"
            )

        lower_derivations = re.findall(
            r"string\(\s*TOLOWER\s+\"?\$\{KLOGG_REPOSITORY_OWNER\}\"?\s+"
            r"([A-Za-z_][A-Za-z0-9_]*)\s*\)",
            combined,
            re.IGNORECASE,
        )
        if len(lower_derivations) != 1:
            failures.append(
                "lowercase repository owner must be derived exactly once with "
                "string(TOLOWER ${KLOGG_REPOSITORY_OWNER} <variable>)"
            )
            lower_owner = "KLOGG_REPOSITORY_OWNER_LOWER"
        else:
            lower_owner = lower_derivations[0]
            if re.search(rf"set\(\s*{re.escape(lower_owner)}\b", combined, re.IGNORECASE):
                failures.append(
                    f"{lower_owner} must be derived with string(TOLOWER), not set as another literal"
                )

        if re.search(
            r"set\(\s*PROJECT_HOMEPAGE_URL\s+"
            r"\"https://github\.com/\$\{KLOGG_REPOSITORY_OWNER\}/\$\{PROJECT_NAME\}\"\s*\)",
            project,
            re.IGNORECASE,
        ) is None:
            failures.append(
                "PROJECT_HOMEPAGE_URL must derive from KLOGG_REPOSITORY_OWNER and PROJECT_NAME"
            )

        application_id_pattern = re.compile(
            rf"set\(\s*KLOGG_APPLICATION_ID\s+\"com\.github\.\$\{{{re.escape(lower_owner)}\}}\."
            r"\$\{PROJECT_NAME\}\"\s*\)",
            re.IGNORECASE,
        )
        if application_id_pattern.search(project) is None:
            failures.append(
                "KLOGG_APPLICATION_ID must derive as "
                f"com.github.${{{lower_owner}}}.${{PROJECT_NAME}}"
            )

        generic_identifier_uses = []
        for relative, source in sources.items():
            if re.search(r"set\(\s*IDENTIFIER\b|\$\{IDENTIFIER\}", source):
                generic_identifier_uses.append(relative)
        if generic_identifier_uses:
            failures.append(
                "generic CMake IDENTIFIER remains in " + ", ".join(generic_identifier_uses)
            )

        company_declarations = re.findall(
            r"set\(\s*COMPANY\s+\"([^\"]+)\"\s*\)", combined
        )
        if company_declarations != ["Anton Filimonov"]:
            failures.append(
                "expected exactly one COMPANY declaration retaining publisher compatibility"
            )
        if re.search(r"KLOGG_PUBLISHER", combined):
            failures.append("publisher metadata must not gain an identity-specific abstraction")
        if "${COMPANY}" not in read(PREPARE_VERSION):
            failures.append("prepare_version.cmake no longer consumes COMPANY")
        if re.search(
            r"set\(\s*CPACK_PACKAGE_VENDOR\s+\$\{COMPANY\}\s*\)", project
        ) is None:
            failures.append("CPack vendor no longer consumes COMPANY")

        self.assertEqual(failures, [], "\n".join(failures))

    def test_macos_bundle_and_distribution_share_the_application_id(self):
        app_cmake = read(APP_CMAKE)
        plist = read(PLIST_TEMPLATE)
        project_sources = cmake_sources()
        failures = []

        if re.search(
            r"set\(\s*MACOSX_BUNDLE_GUI_IDENTIFIER\s+\$\{KLOGG_APPLICATION_ID\}\s*\)",
            app_cmake,
        ) is None:
            failures.append(
                "src/app must set MACOSX_BUNDLE_GUI_IDENTIFIER from KLOGG_APPLICATION_ID; "
                "the old generic or literal bundle ID is still wired"
            )
        if "${MACOSX_BUNDLE_GUI_IDENTIFIER}" not in plist:
            failures.append("plist template no longer delegates CFBundleIdentifier to CMake")
        owner_literals = "|".join(
            (r"com\.github\.", re.escape(CANONICAL_OWNER), re.escape(LEGACY_OWNER))
        )
        if re.search(owner_literals, plist, re.IGNORECASE):
            failures.append("plist template contains a literal owner or application ID")

        if DISTRIBUTION.exists():
            failures.append(
                "packaging/osx/distribution.xml must be renamed to distribution.xml.in"
            )
        if not DISTRIBUTION_TEMPLATE.exists():
            failures.append("packaging/osx/distribution.xml.in is missing")
        distribution_source = ""
        if DISTRIBUTION_TEMPLATE.exists():
            distribution_source = read(DISTRIBUTION_TEMPLATE)
        elif DISTRIBUTION.exists():
            distribution_source = read(DISTRIBUTION)

        legacy_ids = re.findall(
            rf"com\.github\.{re.escape(LEGACY_OWNER)}\.klogg",
            distribution_source,
            re.IGNORECASE,
        )
        if legacy_ids:
            failures.append(
                "macOS distribution still contains old bundle/package IDs: "
                + ", ".join(sorted(set(legacy_ids)))
            )
        if distribution_source.count("@KLOGG_APPLICATION_ID@") != 5:
            failures.append(
                "distribution template must use @KLOGG_APPLICATION_ID@ for all five package IDs"
            )
        for placeholder in ("%klogg_version%", "%klogg_pkg%"):
            if placeholder not in distribution_source:
                failures.append(f"distribution template lost {placeholder}")

        configure_calls = []
        for relative, source in project_sources.items():
            for body in re.findall(r"configure_file\((.*?)\)", source, re.DOTALL | re.IGNORECASE):
                if "packaging/osx/distribution.xml.in" in body:
                    configure_calls.append((relative, body))
        if len(configure_calls) != 1:
            failures.append(
                "CMake must configure distribution.xml.in to exactly one generated distribution.xml"
            )
        else:
            _, configure_body = configure_calls[0]
            if not re.search(r"\$\{CMAKE_[A-Z_]*BINARY_DIR\}[^\s\)]*/distribution\.xml", configure_body):
                failures.append("configured distribution.xml must be written under a CMake binary directory")
            if "@ONLY" not in configure_body:
                failures.append(
                    "distribution configure_file must use @ONLY so %klogg_version%/%klogg_pkg% survive"
                )

        self.assertEqual(failures, [], "\n".join(failures))

    def test_deb_and_rpm_reuse_the_project_homepage(self):
        project = read(PROJECT_CMAKE)
        failures = []
        for variable in (
            "CPACK_DEBIAN_PACKAGE_HOMEPAGE",
            "CPACK_RPM_PACKAGE_URL",
        ):
            assignments = re.findall(
                rf"set\(\s*{variable}\s+([^\)]+)\)", project, re.IGNORECASE
            )
            if assignments != ["${PROJECT_HOMEPAGE_URL}"]:
                failures.append(
                    f"{variable} must directly reuse ${{PROJECT_HOMEPAGE_URL}}; "
                    f"found duplicated literal/value {assignments}"
                )
        self.assertEqual(failures, [], "\n".join(failures))

    def test_first_party_ci_images_use_one_prefix_and_matrix_suffixes(self):
        workflow = read(CI_BUILD)
        failures = []

        prefix_declarations = re.findall(
            r"^\s*KLOGG_CI_IMAGE_PREFIX:\s*([^\s#]+)", workflow, re.MULTILINE
        )
        if prefix_declarations != [CANONICAL_IMAGE_PREFIX]:
            failures.append(
                "workflow must define exactly one lowercase KLOGG_CI_IMAGE_PREFIX "
                f"equal to {CANONICAL_IMAGE_PREFIX}; found {prefix_declarations}"
            )
        workflow_env_pattern = re.compile(
            rf"^env:\s*\n(?:  .*\n)*?  KLOGG_CI_IMAGE_PREFIX:\s*"
            rf"{re.escape(CANONICAL_IMAGE_PREFIX)}\s*$",
            re.MULTILINE,
        )
        if workflow_env_pattern.search(workflow) is None:
            failures.append("KLOGG_CI_IMAGE_PREFIX must be declared in workflow-level env")

        suffixes = re.findall(
            r"^\s*(?:container_suffix|KLOGG_CONTAINER_SUFFIX):\s*([^\s#]+)",
            workflow,
            re.MULTILINE,
        )
        expected_suffixes = {
            "_ubuntu20.04",
            "_ubuntu22.04",
            "_ubuntu22.04-tsan",
            "_ubuntu24.04",
            "_ubuntu26.04",
        }
        if not expected_suffixes.issubset(set(suffixes)):
            failures.append(
                "Linux matrix must keep first-party image suffixes; missing "
                + ", ".join(sorted(expected_suffixes - set(suffixes)))
            )
        literal_suffixes = [
            suffix for suffix in suffixes if not suffix.startswith("${{")
        ]
        invalid_suffixes = sorted(
            suffix
            for suffix in literal_suffixes
            if re.fullmatch(r"_[a-z0-9.-]+", suffix) is None
        )
        if invalid_suffixes:
            failures.append(
                "matrix image suffixes contain full tags or invalid values: "
                + ", ".join(invalid_suffixes)
            )

        repeated_tag_pattern = re.compile(
            rf"(?:{re.escape(LEGACY_OWNER)}/klogg|"
            rf"{re.escape(CANONICAL_IMAGE_PREFIX)})_",
            re.IGNORECASE,
        )
        repeated_tag_lines = [
            f"{line_number}: {line.strip()}"
            for line_number, line in enumerate(workflow.splitlines(), 1)
            if repeated_tag_pattern.search(line)
        ]
        if repeated_tag_lines:
            failures.append(
                "repeated first-party CI image tags remain instead of prefix + suffix: "
                + "; ".join(repeated_tag_lines)
            )

        for consumer in CI_CONTAINER_CONSUMERS:
            source = read(consumer)
            relative = consumer.relative_to(ROOT).as_posix()
            if re.search(r"matrix\.config\.container(?![A-Za-z0-9_])", source):
                failures.append(f"{relative} still consumes the old matrix.config.container full tag")
            image_expression = (
                CI_IMAGE_ENV_EXPRESSION
                if consumer == CI_BUILD
                else CI_IMAGE_INPUT_EXPRESSION
            )
            if image_expression not in source:
                failures.append(
                    f"{relative} does not resolve the active image from "
                    "KLOGG_CI_IMAGE_PREFIX + its explicit container suffix"
                )
            unprefixed_lines = [
                line.strip()
                for line in source.splitlines()
                if (
                    "${{ env.KLOGG_CONTAINER_SUFFIX }}" in line
                    or "${{ inputs.container-suffix }}" in line
                )
                and any(token in line for token in ("docker run", "tags:", "image:"))
                and image_expression not in line
            ]
            if unprefixed_lines:
                failures.append(
                    f"{relative} consumes the image suffix without the unified prefix: "
                    + "; ".join(unprefixed_lines)
                )

        for external_image in (
            "check_container: ubuntu:22.04",
            "check_container: ubuntu:24.04",
            "check_container: ubuntu:26.04",
            "quay.io/pypa/manylinux2014_x86_64@sha256:",
            "quay.io/pypa/manylinux2014_aarch64@sha256:",
        ):
            if external_image not in workflow:
                failures.append(f"external image was changed or removed: {external_image}")

        self.assertEqual(failures, [], "\n".join(failures))

    def test_ci_container_suffix_validator_is_shared_and_fail_closed(self):
        for suffix in ("_ubuntu22.04", "_ubuntu22.04-tsan"):
            with self.subTest(valid=suffix):
                result = subprocess.run(
                    [
                        sys.executable,
                        str(CI_CONTAINER_SUFFIX_VALIDATOR),
                        "--suffix",
                        suffix,
                    ],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertEqual(result.returncode, 0, result.stderr)
        for suffix in ("", "ubuntu22.04", "_Ubuntu22.04", "_ubuntu/22.04"):
            with self.subTest(invalid=suffix):
                result = subprocess.run(
                    [
                        sys.executable,
                        str(CI_CONTAINER_SUFFIX_VALIDATOR),
                        "--suffix",
                        suffix,
                    ],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertNotEqual(result.returncode, 0)

        for action in CI_CONTAINER_CONSUMERS[1:]:
            source = read(action)
            self.assertIn("scripts/validate_ci_container_suffix.py", source)

    def test_legacy_owner_occurrences_are_confined_to_explicit_history_and_forks(self):
        failures = unexpected_legacy_owner_references()
        dependency_forks = {}
        for relative in (
            "3rdparty/CMakeLists.txt",
            "cmake/prefetch_cpm/CMakeLists.txt",
        ):
            repositories = set(
                re.findall(
                    r"GITHUB_REPOSITORY\s+([^\s\)]+)",
                    read(ROOT / relative),
                    re.IGNORECASE,
                )
            )
            dependency_forks[relative] = {
                repository
                for repository in repositories
                if repository.lower().startswith(f"{LEGACY_OWNER.lower()}/")
            }
            if dependency_forks[relative] != KNOWN_LEGACY_FORKS:
                failures.append(
                    f"{relative} legacy fork allowlist differs from the known forks: "
                    f"{sorted(dependency_forks[relative])}"
                )
        if len(set(map(frozenset, dependency_forks.values()))) != 1:
            failures.append("3rdparty and prefetch legacy fork sets do not match")

        self.assertEqual(
            failures,
            [],
            "legacy owner appears outside CHANGELOG commit links, explicit documentation "
            "source/author links, or known matching dependency forks",
        )

    def test_funding_uses_canonical_github_sponsors_only(self):
        funding_lines = [
            line.strip()
            for line in read(ROOT / ".github" / "FUNDING.yml").splitlines()
            if line.strip() and not line.lstrip().startswith("#")
        ]
        self.assertEqual(funding_lines, [f"github: {CANONICAL_OWNER}"])

        sidebar_after = read(
            ROOT
            / "website"
            / "themes"
            / "hugo-book"
            / "layouts"
            / "partials"
            / "docs"
            / "inject"
            / "menu-after.html"
        )
        for forbidden in ("paypal.com/donate", "ko-fi.com", "Support development"):
            self.assertNotIn(forbidden, sidebar_after)

    def test_compatibility_identities_and_urls_remain_unchanged(self):
        project = read(PROJECT_CMAKE)
        persistent = read(PERSISTENT_INFO)
        desktop = read(DESKTOP_FILE)
        failures = []

        if re.search(r"project\(\s*klogg\b", project, re.IGNORECASE) is None:
            failures.append("CMake project/package name klogg changed")
        for setting_identity in (
            'ApplicationSessionFile[] = "klogg"',
            'SessionSettingsFile[] = "klogg_session"',
            'QSettings>( format, QSettings::UserScope, "klogg"',
        ):
            if setting_identity not in persistent:
                failures.append(f"QSettings compatibility identity changed: {setting_identity}")
        for desktop_entry in ("Name=klogg", "Exec=klogg %F", "Icon=klogg"):
            if desktop_entry not in desktop:
                failures.append(f"klogg.desktop compatibility entry changed: {desktop_entry}")

        preserved_package_ids = {
            "packaging/windows/chocolatey/klogg.nuspec": "<id>klogg</id>",
            "packaging/windows/klogg.nsi": 'InstallDirRegKey HKLM Software\\klogg ""',
            "packaging/linux/arch/PKGBUILD": "pkgname=klogg",
        }
        for relative, package_id in preserved_package_ids.items():
            if package_id not in read(ROOT / relative):
                failures.append(f"package identity changed in {relative}: {package_id}")

        preserved_urls = {
            "packaging/windows/klogg.nsi": "https://klogg.filimonov.dev/",
            "packaging/windows/scoop/klogg.json": "https://klogg.filimonov.dev",
            "packaging/windows/chocolatey/klogg.nuspec": "https://klogg.filimonov.dev",
            "packaging/linux/gentoo/klogg-22.06.0.1289.ebuild": "https://klogg.filimonov.dev",
            "packaging/linux/arch/PKGBUILD": "https://klogg.filimonov.dev",
            "website/config.toml": "https://klogg.filimonov.dev/",
            "src/crash_handler/src/crashhandler.cpp": (
                "https://klogg.filimonov.dev/docs/privacy_policy"
            ),
        }
        for relative, url in preserved_urls.items():
            if url not in read(ROOT / relative):
                failures.append(f"legacy website/privacy URL changed in {relative}: {url}")

        self.assertEqual(failures, [], "\n".join(failures))


if __name__ == "__main__":
    unittest.main()
