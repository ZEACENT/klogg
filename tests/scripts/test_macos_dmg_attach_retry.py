from __future__ import annotations

import os
import pathlib
import stat
import subprocess
import tempfile
import textwrap
import unittest


ROOT = pathlib.Path(__file__).parents[2]
ACTION = ROOT / ".github" / "actions" / "agent-package-mac" / "action.yml"


def extract_attach_snippet(action_text: str, marker: str) -> str:
    section_start = action_text.index(marker)
    block_start = action_text.index("mount_dir=$(mktemp -d)", section_start)
    block_end = action_text.index('test -n "$mounted_device"', block_start)
    line_end = action_text.index("\n", block_end)
    return textwrap.dedent(action_text[block_start:line_end])


def make_executable(path: pathlib.Path, content: str) -> None:
    path.write_text(content, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)


class MacosDmgAttachRetryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.action_text = ACTION.read_text(encoding="utf-8")

    def test_both_validation_steps_retry_transient_hdiutil_attach_errors(self):
        for step_name in (
            "- name: Validate unsigned macOS disk image",
            "- name: Notarize staple and validate macOS disk image",
        ):
            with self.subTest(step=step_name):
                snippet = extract_attach_snippet(self.action_text, step_name)
                self.assertIn("for attempt in 1 2 3; do", snippet)
                self.assertIn("Resource temporarily unavailable|Resource busy", snippet)
                self.assertIn("trap cleanup_mounted_dmg EXIT", snippet)
                self.assertIn('rm -f "${attach_err}"', snippet)
                self.assertIn("hdiutil detach", snippet)
                self.assertIn("hdiutil attach", snippet)
                self.assertIn("mounted_device=", snippet)
                self.assertIn('test -n "$mounted_device"', snippet)

        # Ensure downstream safety verifiers remain intact.
        for verifier in (
            "verify_macos_qt_bundle.py",
            "verify_ios_native_stack.py",
            "smoke_adb_helper.py",
            "verify_adb_helper_artifact.py",
        ):
            self.assertGreaterEqual(self.action_text.count(verifier), 2, verifier)

    def _run_snippet(self, step_name: str, hdiutil_outcomes: list[tuple[int, str, str]]):
        snippet = extract_attach_snippet(self.action_text, step_name)
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            bin_dir = tmp_path / "bin"
            bin_dir.mkdir()
            calls_log = tmp_path / "calls.log"
            count_file = tmp_path / "count.txt"
            err_tracker = tmp_path / "err_path.txt"
            count_file.write_text("0", encoding="utf-8")

            outcomes_dir = tmp_path / "outcomes"
            outcomes_dir.mkdir()
            for idx, (code, stdout, stderr) in enumerate(hdiutil_outcomes, start=1):
                (outcomes_dir / f"{idx}.code").write_text(str(code), encoding="utf-8")
                (outcomes_dir / f"{idx}.out").write_text(stdout, encoding="utf-8")
                (outcomes_dir / f"{idx}.err").write_text(stderr, encoding="utf-8")

            make_executable(
                bin_dir / "hdiutil",
                textwrap.dedent(
                    f"""\
                    #!/bin/sh
                    echo "hdiutil $*" >> "{calls_log}"
                    if [ "$1" = "detach" ]; then
                      exit 0
                    fi
                    count=$(cat "{count_file}")
                    count=$((count + 1))
                    echo "$count" > "{count_file}"
                    code=$(cat "{outcomes_dir}/$count.code")
                    cat "{outcomes_dir}/$count.out"
                    cat "{outcomes_dir}/$count.err" >&2
                    exit "$code"
                    """
                ),
            )
            make_executable(
                bin_dir / "sleep",
                f'#!/bin/sh\necho "sleep $*" >> "{calls_log}"\n',
            )
            make_executable(
                bin_dir / "pgrep",
                f'#!/bin/sh\necho "pgrep $*" >> "{calls_log}"\nexit 0\n',
            )
            make_executable(
                bin_dir / "killall",
                f'#!/bin/sh\necho "killall $*" >> "{calls_log}"\nexit 0\n',
            )
            make_executable(
                bin_dir / "mount",
                "#!/bin/sh\nexit 0\n",
            )

            script = (
                "set -euo pipefail\n"
                f'dmg="{tmp_path}/fake.dmg"\n'
                f"{snippet}\n"
                f'printf "%s" "$attach_err" > "{err_tracker}"\n'
            )
            env = os.environ.copy()
            env["PATH"] = f"{bin_dir}:{env.get('PATH', '')}"
            proc = subprocess.run(
                ["/bin/sh", "-c", script],
                env=env,
                capture_output=True,
                text=True,
                check=False,
            )
            attach_calls = int(count_file.read_text(encoding="utf-8").strip())
            calls = calls_log.read_text(encoding="utf-8") if calls_log.exists() else ""
            tracked_err = (
                pathlib.Path(err_tracker.read_text(encoding="utf-8"))
                if err_tracker.exists()
                else None
            )
            err_cleaned = tracked_err is None or not tracked_err.exists()
            return proc, attach_calls, calls, err_cleaned

    def test_attach_retry_behavioral_matrix(self):
        step_names = (
            "- name: Validate unsigned macOS disk image",
            "- name: Notarize staple and validate macOS disk image",
        )
        ok_out = "/dev/disk9s1\tApple_HFS\t/tmp/mount\n"
        unavailable_err = "hdiutil: attach failed - Resource temporarily unavailable\n"
        busy_err = "hdiutil: attach failed - Resource busy\n"
        corrupt_err = "hdiutil: attach failed - no mountable file systems\n"

        for step_name in step_names:
            with self.subTest(step=step_name, case="immediate_success"):
                proc, calls_count, calls, err_cleaned = self._run_snippet(
                    step_name, [(0, ok_out, "")]
                )
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertEqual(calls_count, 1)
                self.assertIn("hdiutil detach /dev/disk9s1 -force", calls)
                self.assertTrue(err_cleaned)

            with self.subTest(step=step_name, case="recovers_on_attempt_2"):
                proc, calls_count, calls, err_cleaned = self._run_snippet(
                    step_name, [(1, "", unavailable_err), (0, ok_out, "")]
                )
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertEqual(calls_count, 2)
                self.assertIn("killall diskimages-helper", calls)
                self.assertTrue(err_cleaned)

            with self.subTest(step=step_name, case="recovers_on_attempt_3"):
                proc, calls_count, _calls, err_cleaned = self._run_snippet(
                    step_name,
                    [(1, "", unavailable_err), (1, "", busy_err), (0, ok_out, "")],
                )
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertEqual(calls_count, 3)
                self.assertTrue(err_cleaned)

            with self.subTest(step=step_name, case="fail_fast_non_transient"):
                proc, calls_count, calls, err_cleaned = self._run_snippet(
                    step_name, [(1, "", corrupt_err)]
                )
                self.assertNotEqual(proc.returncode, 0)
                self.assertEqual(calls_count, 1)
                self.assertNotIn("killall diskimages-helper", calls)
                self.assertIn("no mountable file systems", proc.stderr)
                self.assertTrue(err_cleaned)

            with self.subTest(step=step_name, case="fails_after_3_transient"):
                proc, calls_count, _calls, err_cleaned = self._run_snippet(
                    step_name,
                    [
                        (1, "", unavailable_err),
                        (1, "", busy_err),
                        (1, "", unavailable_err),
                    ],
                )
                self.assertNotEqual(proc.returncode, 0)
                self.assertEqual(calls_count, 3)
                self.assertTrue(err_cleaned)


if __name__ == "__main__":
    unittest.main()
