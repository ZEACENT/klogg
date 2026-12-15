import hashlib
import importlib.util
import json
import pathlib
import re
import unittest
from unittest import mock


ROOT = pathlib.Path(__file__).parents[2]
LOCK = ROOT / "packaging" / "adb" / "adb-helper.lock.json"
ADB_CMAKE = ROOT / "packaging" / "adb" / "CMakeLists.txt"
ADB_SUPERBUILD = ROOT / "packaging" / "adb" / "superbuild" / "CMakeLists.txt"
ADB_BUILD_SCRIPT = ROOT / "scripts" / "build_adb_helper.py"
ROOT_CMAKE = ROOT / "CMakeLists.txt"
APP_CMAKE = ROOT / "src" / "app" / "CMakeLists.txt"
NOTICE = ROOT / "NOTICE"
BUILD_ACTION = ROOT / ".github" / "actions" / "build-adb-helper" / "action.yml"
CI_BUILD = ROOT / ".github" / "workflows" / "ci-build.yml"
CI_CONTINUOUS = ROOT / ".github" / "workflows" / "ci-continuous.yml"
CI_RELEASE = ROOT / ".github" / "workflows" / "ci-release.yml"
DOCKER_PACKAGE = ROOT / ".github" / "actions" / "docker-package" / "action.yml"
MAC_PACKAGE = ROOT / ".github" / "actions" / "agent-package-mac" / "action.yml"
WIN_PACKAGE = ROOT / ".github" / "actions" / "agent-package-win" / "action.yml"
APPIMAGE_SCRIPT = ROOT / "packaging" / "linux" / "appimage" / "generate_appimage.sh"
WIN_PREPARE = ROOT / "packaging" / "windows" / "prepare_release.cmd"
NSIS = ROOT / "packaging" / "windows" / "klogg.nsi"
VERIFY_SCRIPT = ROOT / "scripts" / "verify_adb_helper_artifact.py"
SMOKE_SCRIPT = ROOT / "scripts" / "smoke_adb_helper.py"
TOOLCHAIN_SCRIPT = ROOT / "scripts" / "verify_adb_helper_toolchain.py"
_CI_SPEC = importlib.util.spec_from_file_location(
    "adb_release_ci_quality", ROOT / "scripts" / "lint_ci_quality.py"
)
assert _CI_SPEC is not None and _CI_SPEC.loader is not None
CI_MODULE = importlib.util.module_from_spec(_CI_SPEC)
_CI_SPEC.loader.exec_module(CI_MODULE)
_TOOLCHAIN_SPEC = importlib.util.spec_from_file_location("adb_toolchain", TOOLCHAIN_SCRIPT)
assert _TOOLCHAIN_SPEC is not None and _TOOLCHAIN_SPEC.loader is not None
ADB_TOOLCHAIN = importlib.util.module_from_spec(_TOOLCHAIN_SPEC)
_TOOLCHAIN_SPEC.loader.exec_module(ADB_TOOLCHAIN)

HEX40 = re.compile(r"[0-9a-f]{40}")
HEX64 = re.compile(r"[0-9a-f]{64}")

EXPECTED_SOURCES = {
    "aosp-manifest": {
        "commit": "5bc9a7ce1cd78dd53613bbfd0ebf506e1e4adb0f",
        "tag": "android-17.0.0_r1",
        "repository": "platform/manifest",
    },
    "aosp-adb": {
        "commit": "9084198a2d4b0f6a0f174260fb42da33485b684d",
        "repository": "platform/packages/modules/adb",
    },
    "android-tools-release": {
        "commit": "0c15591afc76852efea2f46f29f94b60aac44750",
        "repository": "nmeum/android-tools",
        "archive_sha256": "2725d09f892a3a38e534429f47a321f58ecf6a3169caa42c915fb2cb7d46be0e",
    },
    "aosp-libusb": {
        "commit": "70460fc2b43c3948f9caae1fd4eacd2d666a872b",
        "repository": "platform/external/libusb",
    },
    "windows-platform-development": {
        "commit": "4dafd114fab3c3d9543a5aff0ad097f479915176",
        "repository": "platform/development",
    },
}

EXPECTED_TARGETS = {
    "linux-x86_64": ("linux", "x86_64"),
    "linux-arm64": ("linux", "arm64"),
    "windows-x86_64": ("windows", "x86_64"),
    "macos-x86_64": ("macos", "x86_64"),
    "macos-arm64": ("macos", "arm64"),
}

EXPECTED_INSTALL_PATHS = {
    "app-linux": "output/helpers/adb",
    "app-windows": "output/helpers/adb.exe",
    "app-macos": "output/klogg.app/Contents/MacOS/helpers/adb",
    "deb": "usr/bin/helpers/adb",
    "appimage": "usr/bin/helpers/adb",
    "dmg": "klogg.app/Contents/MacOS/helpers/adb",
    "nsis": "helpers/adb.exe",
    "7z": "helpers/adb.exe",
}

REQUIRED_RELEASE_ASSET_KINDS = {
    "source-archive",
    "licenses",
    "notices",
    "sbom",
    "source-offer",
    "source-manifest",
    "source-set-receipt",
    "overlay-receipt",
}


def normalized(value: str) -> str:
    return re.sub(r"[^a-z0-9]+", "", value.lower())


class AdbHelperReleaseContractTest(unittest.TestCase):
    def required_text(self, path: pathlib.Path) -> str:
        self.assertTrue(path.is_file(), f"required ADB helper contract file is missing: {path}")
        return path.read_text(encoding="utf-8")

    def lock(self) -> dict:
        source = self.required_text(LOCK)
        try:
            document = json.loads(source)
        except json.JSONDecodeError as error:
            self.fail(f"ADB helper lock is not valid JSON: {error}")
        self.assertIsInstance(document, dict)
        return document

    def source_map(self, document: dict) -> dict:
        sources = document.get("sources")
        self.assertIsInstance(sources, list, "lock.sources must be a JSON array")
        result = {}
        for source in sources:
            self.assertIsInstance(source, dict)
            source_id = source.get("id")
            self.assertIsInstance(source_id, str)
            self.assertNotIn(source_id, result, f"duplicate locked source id: {source_id}")
            result[source_id] = source
        return result

    def test_lock_records_exact_upstream_baseline_and_immutable_archives(self):
        document = self.lock()
        self.assertEqual(document.get("schema_version"), 2)
        sources = self.source_map(document)
        self.assertEqual(set(sources), set(EXPECTED_SOURCES))

        for source_id, expected in EXPECTED_SOURCES.items():
            with self.subTest(source=source_id):
                source = sources[source_id]
                commit = source.get("commit")
                self.assertEqual(commit, expected["commit"])
                self.assertRegex(commit, HEX40)
                if "tag" in expected:
                    self.assertEqual(source.get("tag"), expected["tag"])

                repository_url = source.get("repository_url", "")
                archive_url = source.get("archive_url", "")
                archive_sha256 = source.get("archive_sha256", "")
                self.assertIn(expected["repository"], repository_url)
                self.assertTrue(repository_url.startswith("https://"))
                self.assertTrue(archive_url.startswith("https://"))
                self.assertIn(commit, archive_url, "archive URL must name the immutable commit")
                self.assertRegex(archive_sha256, HEX64)
                self.assertNotEqual(archive_sha256, "0" * 64)
                self.assertNotRegex(
                    archive_url.lower(),
                    r"(?:refs/heads|/(?:main|master|latest|stable)(?:[/.]|$)|platform-tools-latest)",
                )
                if "archive_sha256" in expected:
                    self.assertEqual(archive_sha256, expected["archive_sha256"])

    def test_lock_hashes_every_patch_and_identifies_every_toolchain(self):
        document = self.lock()
        patches = document.get("patches")
        self.assertIsInstance(patches, list)
        self.assertTrue(patches, "the source-build patch series must be explicitly locked")
        for patch in patches:
            with self.subTest(patch=patch):
                relative_path = patch.get("path", "")
                expected_hash = patch.get("sha256", "")
                self.assertRegex(expected_hash, HEX64)
                patch_path = ROOT / relative_path
                self.assertTrue(patch_path.is_file(), f"locked patch does not exist: {relative_path}")
                actual_hash = hashlib.sha256(patch_path.read_bytes()).hexdigest()
                self.assertEqual(actual_hash, expected_hash)
                if patch.get("apply", True) is not False:
                    self.assertEqual(
                        patch.get("apply_tool"),
                        "gnu-patch",
                        "tarball source patches must not inherit an enclosing Git repository",
                    )

        adb_patch = self.required_text(
            ROOT / "packaging/adb/patches/0001-klogg-adb-only-private-usb.patch"
        )
        link_block = adb_patch.split(
            "@@ -217,16 +232,22 @@ target_link_libraries(adb", 1
        )[1].split("@@", 1)[0]
        self.assertLess(link_block.index("\tPkgConfig::libbrotlidec"), link_block.index("\tPkgConfig::libbrotlienc"))
        self.assertLess(
            link_block.index("\tPkgConfig::libbrotlienc"),
            link_block.index("+\tPkgConfig::libbrotlicommon"),
        )

        toolchains = document.get("toolchains")
        self.assertIsInstance(toolchains, dict)
        self.assertEqual(set(toolchains), set(EXPECTED_TARGETS))
        for target, toolchain in toolchains.items():
            with self.subTest(target=target):
                identity_fields = [
                    "identifier",
                    "compiler",
                    "compiler_version",
                    "cmake_version",
                    "cmake_generator",
                    "runner_image",
                ]
                if target.startswith("linux-"):
                    identity_fields.extend(("container_image", "container_digest"))
                else:
                    identity_fields.extend(("hosted_image_family", "ninja_version"))
                    if target.startswith("macos-"):
                        identity_fields.extend(("developer_dir", "sdk_version", "sdk_path", "clang_identity"))
                        self.assertEqual(toolchain.get("xcode"), ["Xcode 26.6", "Build version 17F113"])
                        self.assertEqual(toolchain.get("runner_image"),
                                         "macos-26-intel" if target == "macos-x86_64" else "macos-26")
                    self.assertNotIn(
                        "runner_image_revision",
                        toolchain,
                        "hosted image revisions rotate independently; lock the stable family and exact tools",
                    )
                for field in identity_fields:
                    self.assertIsInstance(toolchain.get(field), str)
                    self.assertTrue(toolchain[field].strip(), f"{target} lacks locked {field}")
                locked_identity = " ".join(toolchain[field] for field in identity_fields)
                self.assertNotRegex(
                    locked_identity.lower(),
                    r"\b(?:latest|current|stable|rolling)\b",
                )

    def test_locked_patch_support_files_have_canonical_checkout_bytes(self):
        attributes = self.required_text(ROOT / ".gitattributes")
        self.assertIn("**/patches/**/*.def text eol=lf", attributes)

    def test_native_toolchains_bind_stable_hosted_families_not_ephemeral_revisions(self):
        script = self.required_text(TOOLCHAIN_SCRIPT)
        workflow = self.required_text(CI_BUILD)
        self.assertIn("verify_hosted_image_family(expected, image_os)", script)
        self.assertNotIn('image_version != expected["runner_image_revision"]', script)
        self.assertIn('command_text(["cl", "/Bv"]', script)
        self.assertIn("lukka/get-cmake@fffaaafeea488556c2c12dad60690008bc1caacb", workflow)
        self.assertIn("cmakeVersion: 3.31.6", workflow)
        self.assertIn("ninjaVersion: 1.12.1", workflow)
        for family in ("macos26", "win22"):
            self.assertIn(f'"hosted_image_family": "{family}"', LOCK.read_text())

    def test_macos_toolchain_requires_selected_xcode_sdk_and_exact_clang(self):
        developer_dir = "/Applications/Xcode_26.6.app/Contents/Developer"
        expected = {
            "developer_dir": developer_dir,
            "xcode": ["Xcode 26.6", "Build version 17F113"],
            "sdk_version": "26.5",
            "sdk_path": developer_dir + "/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk",
            "clang_identity": "Apple clang version 99.0.0 (synthetic test identity)",
        }
        outputs = {
            ("xcodebuild", "-version"): "Xcode 26.6\nBuild version 17F113\n",
            ("xcrun", "--show-sdk-version"): "26.5",
            ("xcrun", "--show-sdk-path"): expected["sdk_path"],
        }

        def fake_command(command):
            return outputs[tuple(command)]

        with mock.patch.dict("os.environ", {"DEVELOPER_DIR": developer_dir}), \
                mock.patch.object(ADB_TOOLCHAIN, "command_text", side_effect=fake_command):
            ADB_TOOLCHAIN.verify_apple_toolchain(expected, expected["clang_identity"])
            for field, value in (("xcode", ["Xcode 26.5", "Build version 17F113"]),
                                 ("sdk_version", "26.4"),
                                 ("sdk_path", "/tmp/unreviewed.sdk"),
                                 ("clang_identity", "unreviewed clang"),
                                 ("developer_dir", "/Applications/Xcode.app/Contents/Developer")):
                with self.subTest(field=field), self.assertRaises(RuntimeError):
                    ADB_TOOLCHAIN.verify_apple_toolchain({**expected, field: value},
                                                         expected["clang_identity"])
            for field in expected:
                with self.subTest(missing=field), self.assertRaises(RuntimeError):
                    ADB_TOOLCHAIN.verify_apple_toolchain(
                        {key: value for key, value in expected.items() if key != field},
                        expected["clang_identity"])
            with self.assertRaises(RuntimeError):
                ADB_TOOLCHAIN.verify_apple_toolchain(expected, "different Apple clang")
            outputs[("xcodebuild", "-version")] = "Xcode 26.6\nBuild version 17F114\n"
            with self.assertRaises(RuntimeError):
                ADB_TOOLCHAIN.verify_apple_toolchain(expected, expected["clang_identity"])

    def test_windows_build_selects_the_msys2_gnu_patch_binary_explicitly(self):
        workflow = self.required_text(BUILD_ACTION)
        windows_build = workflow.split(
            "- name: Build native Windows helper from prefetched sources", 1
        )[1].split("- name: Smoke and verify source-built ADB artifact", 1)[0]
        self.assertIn(
            'KLOGG_ADB_PATCH_EXECUTABLE="$(cygpath -w /usr/bin/patch.exe)"',
            windows_build,
        )

    def test_windows_hosted_toolchain_locks_the_serviced_msvc_release_family(self):
        toolchain = self.lock()["toolchains"]["windows-x86_64"]
        compiler_version = toolchain.get("compiler_version", "")
        self.assertRegex(
            compiler_version,
            r"^\d+\.\d+$",
            "windows-2022 services MSVC patch binaries in place; lock the stable "
            "major.minor release family rather than an ephemeral patch build",
        )
        self.assertIn(compiler_version, toolchain.get("identifier", ""))

    def test_windows_superbuild_uses_native_zlib_name_and_dll_definitions(self):
        superbuild = self.required_text(ADB_SUPERBUILD)
        self.assertIn(
            'set(_zlib_static_library "${KLOGG_ADB_INSTALL_PREFIX}/lib/libzlibstatic.a")',
            superbuild,
        )
        self.assertIn("-DZLIB_LIBRARY=${_zlib_static_library}", superbuild)
        self.assertIn(
            "find_program(KLOGG_ADB_NASM_EXECUTABLE NAMES nasm.exe REQUIRED)", superbuild
        )
        self.assertIn(
            "-DCMAKE_ASM_NASM_COMPILER=${KLOGG_ADB_NASM_EXECUTABLE}", superbuild
        )

        windows_patch = self.required_text(
            ROOT / "packaging/adb/patches/0006-platform-development-adbwinapi-cmake.patch"
        )
        self.assertGreaterEqual(windows_patch.count("_WINDLL"), 2)

    def test_lock_forbids_prebuilt_sdk_path_runtime_and_system_fallbacks(self):
        document = self.lock()
        policy = document.get("release_policy")
        self.assertIsInstance(policy, dict)
        expected_false = {
            "allow_google_platform_tools_prebuilt",
            "allow_path_adb",
            "allow_android_sdk_adb",
            "allow_runtime_download",
            "allow_floating_revisions",
            "allow_system_dependency_substitution",
        }
        self.assertTrue(expected_false.issubset(policy))
        for key in expected_false:
            self.assertIs(policy[key], False, f"release policy must set {key}=false")
        self.assertIs(policy.get("source_build_required"), True)
        self.assertIs(policy.get("fail_closed_on_missing_helper"), True)

    def test_lock_describes_a_complete_adb_and_platform_usb_contract(self):
        document = self.lock()
        helper = document.get("helper")
        self.assertIsInstance(helper, dict)
        self.assertEqual(helper.get("product"), "adb")
        self.assertEqual(helper.get("kind"), "complete-adb-executable")
        self.assertIs(helper.get("source_built"), True)
        self.assertIs(helper.get("server_only_fork"), False)
        self.assertIn("version", helper.get("required_client_commands", []))
        self.assertIn("help", helper.get("required_client_commands", []))
        self.assertIn("server", helper.get("required_roles", []))
        self.assertIn("client", helper.get("required_roles", []))

        targets = document.get("targets")
        self.assertIsInstance(targets, dict)
        self.assertEqual(set(targets), set(EXPECTED_TARGETS))
        for target, (expected_os, expected_arch) in EXPECTED_TARGETS.items():
            with self.subTest(target=target):
                plan = targets[target]
                self.assertEqual(plan.get("os"), expected_os)
                self.assertEqual(plan.get("arch"), expected_arch)
                self.assertEqual(plan.get("toolchain"), target)
                usb = plan.get("usb")
                self.assertIsInstance(usb, dict)
                if plan.get("source_build_status"):
                    self.assertIs(
                        plan.get("qualified"),
                        False,
                        f"incomplete target {target} must not claim release qualification",
                    )
                else:
                    self.assertIs(plan.get("qualified"), True)
                if expected_os == "linux":
                    self.assertRegex(plan.get("glibc_baseline", ""), r"^\d+\.\d+$")
                    loader = (
                        "ld-linux-x86-64.so.2"
                        if expected_arch == "x86_64"
                        else "ld-linux-aarch64.so.1"
                    )
                    self.assertIn(loader, plan.get("allowed_dynamic_imports", []))
                if expected_os in ("linux", "windows"):
                    self.assertEqual(usb.get("backend"), "dynamic-libusb")
                    self.assertEqual(usb.get("linkage"), "shared")
                    self.assertTrue(usb.get("required_imports"))
                    self.assertTrue(usb.get("runtime_files"))
                    if expected_os == "linux":
                        self.assertEqual(
                            set(usb.get("required_imports", [])),
                            set(usb.get("runtime_files", [])),
                        )
                        self.assertEqual(usb.get("required_delayed_runtime_loads", []), [])
                    else:
                        self.assertTrue(
                            set(usb.get("required_imports", [])).issubset(
                                set(usb.get("runtime_files", []))
                            )
                        )
                        self.assertTrue(usb.get("required_delayed_runtime_loads"))
                    self.assertIs(usb.get("replacement_probe_required"), True)
                else:
                    self.assertEqual(usb.get("backend"), "native-iokit")
                    self.assertIn("IOKit", usb.get("frameworks", []))
                    self.assertIn("CoreFoundation", usb.get("frameworks", []))
                    self.assertIn("libusb", usb.get("forbidden_imports", []))
                    self.assertIn(
                        "/usr/lib/libc++.1.dylib",
                        plan.get("allowed_dynamic_imports", []),
                    )

    def test_lock_install_layout_matches_adb_live_services_resolver(self):
        document = self.lock()
        self.assertEqual(document.get("install_paths"), EXPECTED_INSTALL_PATHS)

        resolver = self.required_text(ROOT / "src" / "ui" / "src" / "adbliveservices.cpp")
        self.assertIn('QStringLiteral( "helpers/%1" )', resolver)
        self.assertIn('QStringLiteral( "adb.exe" )', resolver)
        self.assertIn('QStringLiteral( "adb" )', resolver)

    def test_lock_requires_reproducibility_legal_and_source_offer_assets(self):
        document = self.lock()
        assets = document.get("release_assets")
        self.assertIsInstance(assets, list)
        kinds = {asset.get("kind") for asset in assets if isinstance(asset, dict)}
        self.assertTrue(REQUIRED_RELEASE_ASSET_KINDS.issubset(kinds))
        for asset in assets:
            with self.subTest(asset=asset):
                self.assertIs(asset.get("required"), True)
                self.assertIsInstance(asset.get("file_name"), str)
                self.assertTrue(asset["file_name"])
                self.assertIsInstance(asset.get("sha256_file"), str)
                self.assertTrue(asset["sha256_file"])

        sources = self.source_map(document)
        for source_id, source in sources.items():
            with self.subTest(source=source_id):
                legal = source.get("legal")
                self.assertIsInstance(legal, dict)
                self.assertTrue(legal.get("licenses"))
                self.assertTrue(legal.get("notices"))
                self.assertIsInstance(legal.get("source_offer_label"), str)
                self.assertTrue(legal["source_offer_label"])

    def test_lock_assigns_package_and_release_distribution_to_every_external_asset(self):
        assets = self.lock().get("release_assets")
        self.assertIsInstance(assets, list)
        by_kind = {
            asset.get("kind"): asset for asset in assets if isinstance(asset, dict)
        }
        self.assertEqual(set(by_kind), REQUIRED_RELEASE_ASSET_KINDS)
        for kind, asset in by_kind.items():
            with self.subTest(kind=kind):
                self.assertIs(asset.get("required"), True)
                # The versioned source offer and its overlay receipt are the
                # only assets allowed to change with the application version.
                self.assertEqual(
                    asset.get("ownership"),
                    "overlay" if kind in ("source-offer", "overlay-receipt") else "core",
                    f"unexpected ownership for {kind}",
                )
                distribution = asset.get("distribution")
                self.assertIsInstance(
                    distribution, dict, f"{kind} must declare package/release distribution"
                )
                self.assertIs(distribution.get("release_required"), True)
                self.assertIs(
                    distribution.get("package_required"),
                    kind != "source-archive",
                    f"unexpected package scope for {kind}",
                )

    def test_cmake_builds_and_installs_the_locked_helper_fail_closed(self):
        root_cmake = self.required_text(ROOT_CMAKE)
        adb_cmake = self.required_text(ADB_CMAKE)
        app_cmake = self.required_text(APP_CMAKE)
        combined = "\n".join((root_cmake, adb_cmake, app_cmake))

        self.assertRegex(root_cmake, r"add_subdirectory\(\s*packaging/adb\s*\)")
        for target in (
            "klogg_adb_helper",
            "klogg_adb_helper_source_archive",
            "klogg_adb_helper_licenses",
            "klogg_adb_helper_notices",
            "klogg_adb_helper_sbom",
            "klogg_adb_helper_source_offer",
            "klogg_adb_helper_verify",
            "klogg_adb_helper_smoke",
        ):
            self.assertIn(target, adb_cmake)

        self.assertRegex(combined, r"add_dependencies\(\s*klogg\s+klogg_adb_helper")
        self.assertRegex(
            app_cmake,
            r"add_custom_target\(\s*klogg_stage_adb_helpers\s+ALL",
            "incremental builds must restage a changed verified helper even when klogg does not relink",
        )
        self.assertRegex(
            app_cmake,
            r"add_dependencies\(\s*ci_build\s+klogg_stage_adb_helpers",
        )
        self.assertNotRegex(
            adb_cmake,
            r"set\(\s*FETCHCONTENT_FULLY_DISCONNECTED\b",
            "application packaging glue must not disable FetchContent globally for third-party dependencies",
        )
        superbuild = self.required_text(ROOT / "packaging" / "adb" / "superbuild" / "CMakeLists.txt")
        common_args = re.search(r"set\(_common_args(?P<body>.*?)\n\)", superbuild, re.DOTALL)
        self.assertIsNotNone(common_args)
        self.assertIn("-DFETCHCONTENT_FULLY_DISCONNECTED=ON", common_args.group("body"))
        self.assertIn("-DFETCHCONTENT_UPDATES_DISCONNECTED=ON", common_args.group("body"))
        self.assertIn(
            "-DZLIB_LIBRARY=${_zlib_static_library}", superbuild
        )
        self.assertIn("adb-helper.lock.json", adb_cmake)
        self.assertRegex(adb_cmake, r"install\(\s*PROGRAMS[^)]+helpers", re.DOTALL)
        self.assertRegex(
            adb_cmake,
            re.compile(
                r"if\(NOT APPLE\).*?install\(\s*PROGRAMS[^)]+helpers.*?endif\(\)",
                re.DOTALL,
            ),
            "macOS must carry the helper only inside the signed app bundle",
        )
        self.assertRegex(adb_cmake, r"FATAL_ERROR[^\n]*(?:missing|not found)")
        self.assertNotRegex(adb_cmake, r"find_program\([^)]*\badb\b")
        self.assertNotRegex(adb_cmake, r"(?:find_package|pkg_check_modules|find_library)\([^)]*libusb")

    def test_cmake_package_verification_requires_the_exact_binary_smoke_receipt(self):
        adb_cmake = self.required_text(ADB_CMAKE)
        verification_commands = re.findall(
            r'COMMAND "\$\{Python3_EXECUTABLE\}" "\$\{_klogg_adb_verify\}"(?P<body>.*?)'
            r'(?:RESULT_VARIABLE|DEPENDS klogg_adb_helper)',
            adb_cmake,
            re.DOTALL,
        )
        self.assertEqual(len(verification_commands), 2)
        self.assertIn(
            '--binary-smoke-receipt "${_klogg_adb_artifact_package_smoke}"',
            verification_commands[0],
        )
        self.assertIn(
            '--binary-smoke-receipt "${_klogg_adb_stage}/package-smoke.json"',
            verification_commands[1],
        )

    def test_windows_installer_runs_makensis_directly_and_fail_closed(self):
        action = self.required_text(WIN_PACKAGE)
        installer = action.split("    - name: Win installer", 1)[1].split(
            "    - name: Win package", 1
        )[0]
        self.assertNotIn("joncloud/makensis-action", installer)
        for marker in (
            "makensis.exe",
            "/DVERSION=$env:KLOGG_VERSION",
            "/DPLATFORM=$env:KLOGG_ARCH",
            "/DQT_MAJOR=$env:KLOGG_QT",
            "klogg.nsi",
            "$LASTEXITCODE",
        ):
            self.assertIn(marker, installer)

    def test_windows_runtime_staging_uses_package_architecture_and_fails_closed(self):
        prepare = self.required_text(WIN_PREPARE)
        runtime_section = prepare.split('echo "Copying vc runtime..."', 1)[1].split(
            'echo "Copying ssl..."', 1
        )[0]

        self.assertIn(
            r"%VCToolsRedistDir%%KLOGG_ARCH%\Microsoft.VC143.CRT",
            runtime_section,
        )
        self.assertNotIn("%platform%", runtime_section)
        installer = self.required_text(NSIS)
        for runtime in (
            "msvcp140.dll",
            "msvcp140_1.dll",
            "msvcp140_2.dll",
            "vcruntime140.dll",
            "vcruntime140_1.dll",
        ):
            self.assertIn(runtime, runtime_section)
            self.assertIn(f"File release\\{runtime}", installer)
            self.assertIn(f'Delete "$INSTDIR\\{runtime}"', installer)
        self.assertRegex(
            runtime_section,
            re.compile(
                r"for\s+%%R\s+in\s*\([^)]*\)\s+do\s*\(.*?"
                r'if\s+not\s+exist\s+"%KLOGG_VC_RUNTIME_DIR%\\%%R".*?'
                r'xcopy\s+"%KLOGG_VC_RUNTIME_DIR%\\%%R".*?'
                r"if\s+errorlevel\s+1.*?"
                r'if\s+not\s+exist\s+"%KLOGG_WORKSPACE%\\release\\%%R"',
                re.DOTALL | re.IGNORECASE,
            ),
        )

    def test_windows_runtime_component_is_required_and_describes_local_deployment(self):
        installer = self.required_text(NSIS)
        runtime_section = installer.split(
            'Section "MSVC Runtime libraries" vcruntime', 1
        )[1].split("SectionEnd", 1)[0]
        self.assertRegex(runtime_section, r"(?m)^\s*SectionIn RO\s*$")
        description = installer.split(
            "!insertmacro MUI_DESCRIPTION_TEXT ${vcruntime}", 1
        )[1].split("!insertmacro", 1)[0]
        self.assertIn("application directory", description)
        self.assertIn("required", description.lower())
        self.assertNotIn("2017 Redistributable", description)

    def test_windows_final_packages_verify_runtime_before_launch(self):
        action = self.required_text(WIN_PACKAGE)
        runs = ["runs:", *action.split("runs:\n", 1)[1].splitlines()]
        fields = [CI_MODULE.workflow_step_fields(step)[0]
                  for step in CI_MODULE.workflow_step_blocks(runs)]
        steps = {step.get("name"): step for step in fields}
        for step_name, root, smoke in (
            ("Verify Windows portable archive layout", "$portableRoot", "$portableSmoke"),
            ("Verify Windows installer layout", "$installRoot", "$installedSmoke"),
        ):
            with self.subTest(step=step_name):
                step = steps[step_name]
                self.assertEqual(step["shell"], "pwsh")
                self.assertNotIn("if", step)
                commands = "\n".join(
                    line.strip() for line in step["run"].replace("`\n", "").splitlines()
                    if not line.lstrip().startswith("#")
                )
                invocation = (
                    r"(?m)^python -I scripts/verify_windows_runtime\.py\s+"
                    + re.escape(f'--package-root "{root}"') + r"\s+"
                    + re.escape('--staged-root "$env:KLOGG_WORKSPACE/release"')
                    + r"\s+" + re.escape("--arch $env:KLOGG_ARCH") + r"\n"
                    + re.escape("if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }")
                    + r"$"
                )
                self.assertRegex(commands, invocation)
                self.assertLess(commands.index("verify_windows_runtime.py"),
                                commands.index(smoke))

    def test_package_definitions_stage_exact_resolver_paths_and_verify_first(self):
        files = {
            "linux-cpack": self.required_text(ROOT_CMAKE),
            "linux-package-action": self.required_text(DOCKER_PACKAGE),
            "appimage": self.required_text(APPIMAGE_SCRIPT),
            "mac-dmg": self.required_text(MAC_PACKAGE),
            "windows-package-action": self.required_text(WIN_PACKAGE),
            "windows-prepare": self.required_text(WIN_PREPARE),
            "windows-nsis": self.required_text(NSIS),
        }

        self.assertRegex(files["linux-cpack"], r"DESTINATION[^\n]*bin/helpers")
        self.assertIn("appdir/usr/bin/helpers/adb", files["appimage"])
        self.assertRegex(files["appimage"], r"test\s+-x[^\n]*usr/bin/helpers/adb")
        self.assertIn("--maximum-glibc-version 2.31", files["appimage"])
        self.assertIn("--maximum-glibc-version 2.31", files["appimage"])
        self.assertIn("$KLOGG_MAC_APP/Contents/MacOS/helpers/adb", files["mac-dmg"])
        self.assertIn(
            'cp -a "$KLOGG_BUILD_ROOT/output/klogg.app" "$KLOGG_MAC_APP"',
            files["mac-dmg"],
        )
        self.assertRegex(files["windows-prepare"], r"output\\helpers\\adb\.exe")
        self.assertRegex(files["windows-prepare"], r"release\\helpers\\adb\.exe")
        self.assertRegex(files["windows-prepare"], r"if\s+not\s+exist[^\n]*adb\.exe")
        self.assertRegex(files["windows-prepare"], r"if\s+not\s+exist[^\n]*libusb-1\.0\.dll")
        self.assertRegex(files["windows-nsis"], r"SetOutPath\s+\$INSTDIR\\helpers")
        self.assertRegex(files["windows-nsis"], r"File\s+release\\helpers\\adb\.exe")
        self.assertRegex(files["windows-nsis"], r"File\s+release\\helpers\\libusb-1\.0\.dll")
        self.assertNotRegex(
            files["windows-nsis"], r"File\s+/nonfatal\s+release\\helpers\\libusb-1\.0\.dll"
        )
        self.assertIn('pushd "%KLOGG_WORKSPACE%\\release"', files["windows-prepare"])
        self.assertIn("7z a -r", files["windows-prepare"])
        self.assertIn(r".\* -x!klogg.exe", files["windows-prepare"])

        for package in ("linux-package-action", "mac-dmg", "windows-package-action"):
            with self.subTest(package=package):
                self.assertIn("verify_adb_helper_artifact", files[package])
                self.assertIn("smoke_adb_helper", files[package])

    def test_windows_portable_archive_preserves_runtime_layout_and_is_smoke_tested(self):
        prepare = self.required_text(WIN_PREPARE)
        package_action = self.required_text(WIN_PACKAGE)

        self.assertIn('if exist "%KLOGG_WORKSPACE%\\release" rmdir /s /q', prepare)
        self.assertIn('if exist "%KLOGG_PORTABLE_ZIP%" del /q', prepare)
        self.assertIn('pushd "%KLOGG_WORKSPACE%\\release"', prepare)
        self.assertIn("7z a -r", prepare)
        self.assertIn(r".\* -x!klogg.exe", prepare)
        self.assertNotIn("7z_klogg_listfile.txt", prepare)
        self.assertIn('if not "%KLOGG_7Z_RESULT%"=="0"', prepare)
        self.assertNotIn("LEQ 1", prepare)
        self.assertIn("Verify Windows portable archive layout", package_action)
        self.assertIn("Verify Windows installer layout", package_action)
        self.assertIn("portable-check\\helpers\\adb.exe", package_action)
        self.assertIn('Join-Path $env:GITHUB_WORKSPACE "$env:KLOGG_BUILD_ROOT\\installer-check"', package_action)
        self.assertIn('Join-Path $installRoot "helpers\\adb.exe"', package_action)
        self.assertIn("adb-helper-windows-installer-smoke.json", package_action)
        self.assertIn("adb-helper-windows-portable-verification.json", package_action)
        self.assertIn("adb-helper-windows-installer-verification.json", package_action)
        self.assertIn("content_verifications", package_action)
        self.assertIn('$portableDocument["package_sha256"] = $null', package_action)
        self.assertIn("portable-check\\klogg_portable.exe", package_action)
        self.assertIn("portable-check\\adb-helper-assets", package_action)
        self.assertIn("source-built ADB helper leaked to portable archive root", package_action)
        self.assertIn("smoke_adb_helper.py", package_action)

    def test_dependency_producer_keeps_legal_ids_and_propagates_current_version(self):
        workflow = self.required_text(CI_BUILD)
        legal = CI_MODULE.workflow_job_blocks(workflow)["BuildAdbHelperLegalAssets"]
        outputs = CI_MODULE.workflow_mapping_block(legal, "outputs", 4)
        self.assertIsNotNone(outputs)
        self.assertEqual({key: value for key, (value, _) in outputs.items()}, {
            "support_artifact_id": "${{ steps.upload_adb_support.outputs.artifact-id }}",
            "full_release_artifact_id": "${{ steps.upload_adb_release.outputs.artifact-id }}",
            "klogg_version": "${{ needs.SaveVersion.outputs.klogg_version }}",
        })
        steps = [CI_MODULE.workflow_step_fields(step) for step in
                 CI_MODULE.workflow_job_steps(workflow)["BuildAdbHelperLegalAssets"]]
        uploads = {fields.get("id"): (fields, children.get("with", {}))
                   for fields, children in steps if fields.get("id", "").startswith("upload_adb_")}
        self.assertEqual(set(uploads), {"upload_adb_support", "upload_adb_release"})
        self.assertEqual(uploads["upload_adb_support"][1]["name"], "adb-helper-package-support")
        self.assertEqual(uploads["upload_adb_release"][1]["name"], "adb-helper-legal-assets")
        condition = uploads["upload_adb_release"][0].get("if", "")
        for marker in ("inputs.dependency-mode == 'qualify'",
                       "inputs.dependency-mode == 'publish'",
                       "github.repository == 'ZEACENT/klogg'", "github.ref_type == 'branch'",
                       "inputs.environment-mode == 'off'",
                       "inputs.qualification-mode == 'validation'"):
            self.assertIn(marker, condition)

    def assert_authenticated_package_support_download(self, workflow, job):
        steps = [CI_MODULE.workflow_step_fields(step)
                 for step in CI_MODULE.workflow_job_steps(workflow)[job]]
        guard = "${{ env.KLOGG_PACKAGE_ENABLED == 'true' }}"
        ready_steps = [(index, fields, children) for index, (fields, children) in enumerate(steps)
                       if fields.get("id") == "native-ready"]
        self.assertEqual(len(ready_steps), 1)
        ready_index, ready, ready_children = ready_steps[0]
        self.assertEqual(ready.get("if"), guard)
        self.assertEqual(ready_children.get("env", {}).get("GH_TOKEN"), "${{ github.token }}")
        profile = '--platform Windows --architecture x86_64' if job == "WindowsPackages" else '--architecture "$KLOGG_IOS_ARCHITECTURE"'
        self.assertEqual(
            " ".join(CI_MODULE.active_script_content(ready.get("run", "")).split()),
            'python3 scripts/ci_native_rendezvous.py ' + profile + ' --receipt "$RUNNER_TEMP/native-ready.json"',
        )
        downloads = [(index, fields, children["with"]) for index, (fields, children) in enumerate(steps)
                     if fields.get("uses", "").startswith("actions/download-artifact@")
                     and children.get("with", {}).get("artifact-ids") ==
                     "${{ steps.native-ready.outputs.support-artifact-id }}"]
        self.assertEqual(len(downloads), 1)
        download_index, download, settings = downloads[0]
        self.assertGreater(download_index, ready_index)
        self.assertEqual(download.get("if"), guard)
        self.assertNotIn("name", settings)
        self.assertEqual(settings.get("path"), "${{ github.workspace }}/prefetch_artifacts/adb-helper/release")
        finalizers = [(index, children["with"]) for index, (fields, children) in enumerate(steps)
                      if fields.get("uses") == "./.github/actions/agent-build"
                      and "finalize" in children.get("with", {}).get("phase", "")]
        self.assertEqual(len(finalizers), 1)
        self.assertGreater(finalizers[0][0], download_index)
        self.assertEqual(finalizers[0][1].get("native-receipt"), "${{ runner.temp }}/native-ready.json")

    def test_authenticated_support_download_rejects_unbound_or_unguarded_mutations(self):
        workflow = self.required_text(CI_BUILD)
        mutations = (
            workflow.replace("steps.native-ready.outputs.support-artifact-id", "steps.native-ready.outputs.full-release-artifact-id"),
            workflow.replace("if: ${{ env.KLOGG_PACKAGE_ENABLED == 'true' }}", "if: ${{ always() }}"),
            workflow.replace("python3 scripts/ci_native_rendezvous.py", "# python3 scripts/ci_native_rendezvous.py"),
            workflow.replace("artifact-ids: ${{ steps.native-ready.outputs.support-artifact-id }}",
                             "artifact-ids: ${{ steps.native-ready.outputs.support-artifact-id }}\n          name: adb-helper-release-assets"),
            workflow.replace("native-receipt: ${{ runner.temp }}/native-ready.json", "native-receipt: unbound.json"),
        )
        for job in ("MacPackages", "MacArmPackages", "WindowsPackages"):
            self.assert_authenticated_package_support_download(workflow, job)
            for changed in mutations:
                with self.subTest(job=job, mutation=changed[:40]), self.assertRaises(AssertionError):
                    self.assert_authenticated_package_support_download(changed, job)

    def test_adb_package_support_and_full_release_artifacts_have_distinct_ownership(self):
        workflow = self.required_text(CI_BUILD)
        records = CI_MODULE.workflow_artifact_records(workflow)
        package_support = "adb-helper-package-support"
        full_release = "adb-helper-legal-assets"
        full_release_condition = (
            "${{ (github.event_name == 'push' && github.ref == 'refs/heads/master') || "
            "(github.event_name == 'workflow_dispatch' && ((github.ref == 'refs/heads/master' && "
            "inputs.qualification-mode == 'release') || (github.repository == 'ZEACENT/klogg' && "
            "github.ref_type == 'branch' && inputs.qualification-mode == 'validation' && "
            "inputs.environment-mode == 'off' && (inputs.dependency-mode == 'qualify' || "
            "inputs.dependency-mode == 'publish')))) }}"
        ).lower()

        legal_records = records.get("BuildAdbHelperLegalAssets", [])
        self.assertCountEqual(
            [
                record
                for record in legal_records
                if record[1] in {package_support, full_release}
            ],
            [
                ("uploads", package_support, None),
                ("uploads", full_release, full_release_condition),
            ],
        )

        blocks = CI_MODULE.workflow_job_blocks(workflow)
        legal_block = blocks["BuildAdbHelperLegalAssets"]
        # Dependency dispatch needs the same legal support as ordinary jobs;
        # environment production must continue to skip this independent lane.
        self.assertEqual(
            CI_MODULE.workflow_job_direct_value(legal_block, "if"),
            "${{ ((github.event_name != 'workflow_dispatch' || "
            "(inputs.environment-mode == 'off' && inputs.dependency-mode == 'off')) || "
            "(github.event_name == 'workflow_dispatch' && "
            "(inputs.dependency-mode == 'qualify' || inputs.dependency-mode == 'publish'))) "
            "&& !contains(github.event.head_commit.message, '[skip ci]') }}",
            "the unconditional package-support upload is useless if its job is event-gated",
        )
        uploads = {}
        for step in CI_MODULE.workflow_job_steps(workflow)["BuildAdbHelperLegalAssets"]:
            fields, children = CI_MODULE.workflow_step_fields(step)
            if not fields.get("uses", "").startswith("actions/upload-artifact@"):
                continue
            settings = children.get("with", {})
            if settings.get("name") in {package_support, full_release}:
                self.assertNotIn(settings["name"], uploads)
                uploads[settings["name"]] = settings
        self.assertEqual(set(uploads), {package_support, full_release})
        support_path = CI_MODULE.active_script_content(
            uploads[package_support].get("path", "")
        )
        self.assertEqual(
            support_path.strip().strip("'\""),
            "prefetch_artifacts/adb-helper-package-support/*",
            "the workflow must upload the generator-owned package-support projection",
        )
        self.assertEqual(uploads[package_support].get("if-no-files-found"), "error")

        full_release_path = CI_MODULE.active_script_content(
            uploads[full_release].get("path", "")
        )
        self.assertEqual(
            full_release_path.strip().strip("'\""),
            "prefetch_artifacts/adb-helper-release/*",
            "the release-only artifact must publish the complete legal staging root",
        )
        self.assertEqual(uploads[full_release].get("if-no-files-found"), "error")

        helper_jobs = {
            "BuildAdbLinuxX64",
            "BuildAdbLinuxArm64",
            "BuildAdbWindowsX64",
            "BuildAdbMacX64",
            "BuildNativeMacArm64",
            "MacArmPackages",
        }
        for job in helper_jobs:
            with self.subTest(helper=job):
                downloads = {
                    (artifact, condition)
                    for kind, artifact, condition in records.get(job, [])
                    if kind == "downloads"
                }
                self.assertIn(("adb-helper-package-core", None), downloads)
                self.assertNotIn(package_support, {artifact for artifact, _ in downloads})
                self.assertNotIn(full_release, {artifact for artifact, _ in downloads})

        package_jobs = {
            job: "${{ env.klogg_package_enabled == 'true' }}"
            for job in (
                "LinuxPackages",
                "MacPackages",
                "MacArmPackages",
                "WindowsPackages",
            )
        }
        for job, expected_condition in package_jobs.items():
            with self.subTest(package=job):
                downloads = {
                    (artifact, condition)
                    for kind, artifact, condition in records.get(job, [])
                    if kind == "downloads"
                }
                if job in {"MacPackages", "MacArmPackages", "WindowsPackages"}:
                    self.assert_authenticated_package_support_download(workflow, job)
                    self.assertNotIn(package_support, {artifact for artifact, _ in downloads})
                else:
                    self.assertIn((package_support, expected_condition), downloads)
                self.assertNotIn(full_release, {artifact for artifact, _ in downloads})

        continuous = self.required_text(CI_CONTINUOUS)
        continuous_records = CI_MODULE.workflow_artifact_records(continuous)
        publish_downloads = {
            artifact
            for kind, artifact, _ in continuous_records.get("publish", [])
            if kind == "downloads"
        }
        self.assertIn(full_release, publish_downloads)
        self.assertNotIn(package_support, publish_downloads)

    def test_adb_helper_build_consumes_package_support_scope_only(self):
        build_action = self.required_text(BUILD_ACTION)
        build_script = self.required_text(ADB_BUILD_SCRIPT)
        workflow = self.required_text(CI_BUILD)

        self.assertIn("package-support-root:", build_action)
        self.assertNotIn("release-assets-root:", build_action)
        self.assertIn('--package-support-root "${{ inputs.package-core-root }}"', build_action)
        self.assertIn("--asset-scope package", build_action)
        self.assertIn(
            '--source-assets-root "${{ inputs.package-support-root }}"', build_action
        )
        self.assertIn('parser.add_argument("--package-support-root"', build_script)
        self.assertNotIn('parser.add_argument("--release-assets-root"', build_script)
        self.assertIn(
            "package-support-root: ${{ runner.temp }}/adb-helper-package-support",
            workflow,
        )

    def test_ordinary_adb_builders_assemble_package_overlay_after_original_receipt(self):
        workflow = self.required_text(CI_BUILD)
        jobs = CI_MODULE.workflow_job_steps(workflow)
        legal_steps = [CI_MODULE.workflow_step_fields(step) for step in jobs["BuildAdbHelperLegalAssets"]]
        legal_build = next(fields["run"] for fields, _ in legal_steps
                           if fields.get("name") == "Verify source closure and build legal assets")
        self.assertIn("--package-core-output prefetch_artifacts/adb-helper-package-core", legal_build)
        self.assertEqual(legal_build.count("python3 scripts/build_adb_helper_legal_assets.py"), 1)
        core_uploads = [(fields, children["with"]) for fields, children in legal_steps
                        if children.get("with", {}).get("name") == "adb-helper-package-core"]
        self.assertEqual(len(core_uploads), 1)
        fields, upload = core_uploads[0]
        self.assertNotIn("if", fields)
        self.assertEqual(upload["path"], "prefetch_artifacts/adb-helper-package-core/*")
        self.assertEqual(upload["if-no-files-found"], "error")
        self.assertEqual(upload["compression-level"], "0")

        for job in ("BuildAdbLinuxX64", "BuildAdbLinuxArm64", "BuildAdbWindowsX64",
                    "BuildAdbMacX64", "BuildNativeMacArm64", "MacArmPackages"):
            with self.subTest(job=job):
                steps = [CI_MODULE.workflow_step_fields(step) for step in jobs[job]]
                build_index, (_, children) = next(
                    (index, entry) for index, entry in enumerate(steps)
                    if entry[0].get("uses") == "./.github/actions/build-adb-helper"
                )
                options = children["with"]
                self.assertEqual(options["package-core-root"], "${{ runner.temp }}/adb-helper-package-core")
                self.assertEqual(options["package-support-root"], "${{ runner.temp }}/adb-helper-package-support")
                self.assertEqual(options["version"], "${{ needs.BuildAdbHelperLegalAssets.outputs.klogg_version }}")
                self.assertTrue(any(
                    children.get("with", {}).get("name") == "adb-helper-package-core"
                    and children["with"].get("path") == options["package-core-root"]
                    for _, children in steps[:build_index]
                ))

        action = self.required_text(BUILD_ACTION)
        body = action.split("  steps:\n", 1)[1]
        projected = "jobs:\n  Build:\n    steps:\n" + "\n".join("  " + line for line in body.splitlines())
        steps = [CI_MODULE.workflow_step_fields(step) for step in
                 CI_MODULE.workflow_job_steps(projected)["Build"]]
        overlays = [(index, fields) for index, (fields, _) in enumerate(steps)
                    if "--package-overlay-only" in fields.get("run", "")]
        self.assertEqual(len(overlays), 1)
        overlay_index, overlay = overlays[0]
        self.assertEqual(overlay["shell"], "bash")
        self.assertNotIn("if", overlay)
        self.assertNotIn("continue-on-error", overlay)
        script = overlay["run"]
        for marker in ('--core-root "$core_root"', '--build-receipt "$receipt"',
                       '--source-set-sha256 "$(receipt_sha256 "$core_root/adb-helper-source-set-receipt.json")"',
                       '--build-receipt-sha256 "$(receipt_sha256 "$receipt")"',
                       '--version "${{ inputs.version }}"',
                       '--output "${{ inputs.package-support-root }}"',
                       'core_root="${{ inputs.package-core-root }}"',
                       'receipt="${{ inputs.artifact-root }}/receipt.json"',
                       "hashlib.sha256(pathlib.Path(sys.argv[1]).read_bytes()).hexdigest()"):
            self.assertIn(marker, script)
        self.assertNotIn("--archive-root", script)
        self.assertNotIn("--repository-root", script)
        raw_builds = [(index, fields) for index, (fields, _) in enumerate(steps)
                      if "scripts/build_adb_helper.py" in fields.get("run", "")]
        self.assertEqual(len(raw_builds), 3)
        for index, fields in raw_builds:
            self.assertLess(index, overlay_index)
            self.assertIn('--package-support-root "${{ inputs.package-core-root }}"', fields["run"])
        verify_index = next(index for index, (fields, _) in enumerate(steps)
                            if fields.get("name") == "Smoke and verify source-built ADB artifact")
        self.assertLess(overlay_index, verify_index)
        self.assertIn('--source-assets-root "${{ inputs.package-support-root }}"', steps[verify_index][0]["run"])

    def test_adb_artifact_event_projection_keeps_package_validation_on_every_ci_event(self):
        workflow = self.required_text(CI_BUILD)
        records = CI_MODULE.workflow_artifact_records(workflow)
        package_support = "adb-helper-package-support"
        full_release = "adb-helper-legal-assets"
        producers = {
            artifact: condition
            for kind, artifact, condition in records.get(
                "BuildAdbHelperLegalAssets", []
            )
            if kind == "uploads" and artifact in {package_support, full_release}
        }
        self.assertEqual(set(producers), {package_support, full_release})
        self.assertIsNone(producers[package_support])
        full_release_condition = (
            "${{ (github.event_name == 'push' && github.ref == 'refs/heads/master') || "
            "(github.event_name == 'workflow_dispatch' && ((github.ref == 'refs/heads/master' && "
            "inputs.qualification-mode == 'release') || (github.repository == 'ZEACENT/klogg' && "
            "github.ref_type == 'branch' && inputs.qualification-mode == 'validation' && "
            "inputs.environment-mode == 'off' && (inputs.dependency-mode == 'qualify' || "
            "inputs.dependency-mode == 'publish')))) }}"
        ).lower()
        self.assertEqual(producers.get(full_release), full_release_condition)

        for event, ref, qualification_mode, environment_mode, dependency_mode, repository, full_release_expected in (
            ("pull_request", "refs/pull/1/merge", "validation", "off", "off", "ZEACENT/klogg", False),
            ("push", "refs/heads/master", "validation", "off", "off", "ZEACENT/klogg", True),
            ("push", "refs/heads/topic", "validation", "off", "off", "ZEACENT/klogg", False),
            ("workflow_dispatch", "refs/heads/master", "validation", "off", "off", "ZEACENT/klogg", False),
            ("workflow_dispatch", "refs/heads/master", "release", "off", "off", "ZEACENT/klogg", True),
            ("workflow_dispatch", "refs/heads/topic", "release", "off", "off", "ZEACENT/klogg", False),
            ("workflow_dispatch", "refs/heads/topic", "validation", "off", "qualify", "ZEACENT/klogg", True),
            ("workflow_dispatch", "refs/heads/topic", "validation", "off", "publish", "ZEACENT/klogg", True),
            ("workflow_dispatch", "refs/heads/topic", "validation", "qualify", "publish", "ZEACENT/klogg", False),
            ("workflow_dispatch", "refs/heads/topic", "validation", "off", "publish", "fork/klogg", False),
            ("workflow_dispatch", "refs/tags/v1", "validation", "off", "publish", "ZEACENT/klogg", False),
        ):
            with self.subTest(event=event, ref=ref, dependency_mode=dependency_mode):
                self.assertIsNone(producers.get(package_support))
                full_release_runs = (
                    event == "push" and ref == "refs/heads/master"
                ) or (
                    event == "workflow_dispatch"
                    and ((ref == "refs/heads/master" and qualification_mode == "release")
                         or (repository == "ZEACENT/klogg" and ref.startswith("refs/heads/")
                             and qualification_mode == "validation" and environment_mode == "off"
                             and dependency_mode in {"qualify", "publish"}))
                )
                self.assertEqual(full_release_runs, full_release_expected)

        trigger_mapping = CI_MODULE.workflow_trigger_mapping(workflow)
        self.assertIsNotNone(trigger_mapping)
        self.assertTrue(
            {"pull_request", "push", "workflow_dispatch"}
            <= set(trigger_mapping)
        )

    def test_release_matrix_builds_every_target_and_publishes_source_assets(self):
        build_action = self.required_text(BUILD_ACTION)
        ci_build = self.required_text(CI_BUILD)
        ci_continuous = self.required_text(CI_CONTINUOUS)
        ci_release = self.required_text(CI_RELEASE)
        combined = "\n".join((build_action, ci_build, ci_continuous, ci_release))

        for target in EXPECTED_TARGETS:
            self.assertIn(target, combined)
        for required in (
            "adb-helper.lock.json",
            "verify_adb_helper_artifact.py",
            "smoke_adb_helper.py",
            "FETCHCONTENT_FULLY_DISCONNECTED=ON",
        ):
            self.assertIn(required, combined)
        self.assertNotRegex(
            ci_build,
            re.compile(r"tar\s+-x[^\n]*adb-helper-source-cache", re.IGNORECASE),
            "the cross-job source cache must not be extracted by raw tar before member validation",
        )
        self.assertIn("--require-lock-binding", build_action)
        self.assertIn("/opt/python/cp311-cp311/bin/python3", build_action)
        superbuild = self.required_text(ADB_SUPERBUILD)
        build_script = self.required_text(ADB_BUILD_SCRIPT)
        self.assertIn('CMAKE_GENERATOR "${CMAKE_GENERATOR}"', superbuild)
        self.assertIn('-G "${CMAKE_GENERATOR}"', superbuild)
        self.assertIn("--enable-new-dtags", superbuild)
        self.assertIn("CMAKE_BUILD_PARALLEL_LEVEL", build_script)

        for marker in (
            "prepare_source_publication.py",
            "--adb-source-root adb-helper-legal-assets",
            "klogg-source-publication-manifest.json",
            "packages-publication/SHA256SUMS",
            "./packages-publication/*",
        ):
            self.assertIn(marker, ci_continuous)
        self.assertIn("promote_release_publication.py", ci_release)
        self.assertIn("continuous-publication", ci_release)
        self.assertIn("./packages-publication/*", ci_release)

    def test_release_paths_do_not_use_prebuilt_sdk_path_or_floating_adb(self):
        paths = (
            ADB_CMAKE,
            BUILD_ACTION,
            CI_BUILD,
            CI_CONTINUOUS,
            CI_RELEASE,
            DOCKER_PACKAGE,
            MAC_PACKAGE,
            WIN_PACKAGE,
            APPIMAGE_SCRIPT,
            WIN_PREPARE,
        )
        normalized_sources = []
        for path in paths:
            lines = []
            for line in self.required_text(path).splitlines():
                if (
                    "GITHUB_REF" in line
                    or "github.ref == 'refs/heads/master'" in line
                    or "Stable releases must be dispatched from refs/heads/master" in line
                    or "Signed release qualification must run from master" in line
                ):
                    line = line.replace("refs/heads/master", "trusted-master-ref")
                    line = line.replace("refs/heads/main", "trusted-main-ref")
                if "startswith('refs/heads/')" in line:
                    # Producer preflight validates the dispatch ref shape; it is
                    # not a floating source revision for helper materials.
                    line = line.replace("refs/heads/", "trusted-branch-prefix/")
                lines.append(line)
            normalized_sources.append("\n".join(lines))
        combined = "\n".join(normalized_sources)
        forbidden = {
            "Google platform-tools prebuilt": r"dl\.google\.com/[^\s'\"]*platform-tools|platform-tools-latest",
            "PATH adb lookup": r"(?:which|where|command\s+-v)\s+adb\b",
            "Android SDK adb": r"(?:ANDROID_HOME|ANDROID_SDK_ROOT|platform-tools[/\\]adb)",
            "floating source revision": r"(?:refs/heads|/archive/(?:main|master|latest|stable)|@(?:main|master|latest|stable)\b)",
            "runtime helper download": r"(?:curl|wget|Invoke-WebRequest)[^\n]*(?:platform-tools|\badb(?:\.exe)?\b)",
            "system libusb substitution": r"(?:find_package|pkg_check_modules|find_library)[^\n]*libusb",
        }
        for label, pattern in forbidden.items():
            with self.subTest(policy=label):
                self.assertNotRegex(combined, re.compile(pattern, re.IGNORECASE))

    def test_notice_and_source_manifest_cover_every_locked_material(self):
        document = self.lock()
        notice = normalized(self.required_text(NOTICE))
        source_manifest_asset = next(
            (
                asset
                for asset in document.get("release_assets", [])
                if asset.get("kind") == "source-manifest"
            ),
            None,
        )
        self.assertIsNotNone(source_manifest_asset)

        missing = []
        for source_id, source in self.source_map(document).items():
            labels = [source_id, source.get("repository_url", "")]
            legal = source.get("legal", {})
            labels.append(legal.get("notice_label", ""))
            if not any(label and normalized(label) in notice for label in labels):
                missing.append(source_id)
        self.assertEqual(missing, [], "NOTICE lacks locked ADB source coverage: " + ", ".join(missing))

    def test_shared_verifier_and_smoke_are_registered_with_ctest(self):
        tests_cmake = self.required_text(ROOT / "tests" / "CMakeLists.txt")
        self.assertTrue(VERIFY_SCRIPT.is_file(), f"missing shared artifact verifier: {VERIFY_SCRIPT}")
        self.assertTrue(SMOKE_SCRIPT.is_file(), f"missing shared package smoke probe: {SMOKE_SCRIPT}")
        self.assertIn("adb_helper_release_contract", tests_cmake)
        self.assertIn("test_adb_helper_release_contract.py", tests_cmake)
        self.assertIn("test_adb_helper_verifier_contract.py", tests_cmake)


if __name__ == "__main__":
    unittest.main()
