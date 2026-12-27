import pathlib
import subprocess
import sys
import tempfile
import time
import unittest


ROOT = pathlib.Path(__file__).parents[2]
APPLY_SCRIPT = ROOT / "cmake" / "apply_git_patch.cmake"


class ApplyGitPatchTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self.temporary.name)
        self.repo = self.root / "source"
        self.repo.mkdir()
        subprocess.run(["git", "init", "-q", str(self.repo)], check=True)
        (self.repo / "value.txt").write_text("before\n")
        self.patch = self.root / "change.patch"
        self.patch.write_text(
            "diff --git a/value.txt b/value.txt\n"
            "index 90be1d2..af3bd91 100644\n"
            "--- a/value.txt\n"
            "+++ b/value.txt\n"
            "@@ -1 +1 @@\n"
            "-before\n"
            "+after\n"
        )

    def tearDown(self):
        self.temporary.cleanup()

    def apply_command(self):
        return [
            "cmake",
            f"-DREPO_DIR={self.repo}",
            f"-DPATCH_FILE={self.patch}",
            "-P",
            str(APPLY_SCRIPT),
        ]

    def test_waits_for_the_shared_source_cache_lock(self):
        lock_path = self.root / "klogg-patch.lock"
        ready = self.root / "ready"
        holder = self.root / "hold_lock.cmake"
        probe = self.root / "probe_lock.cmake"
        python_exe = pathlib.Path(sys.executable).as_posix()
        holder.write_text(
            f'file(LOCK "{lock_path.as_posix()}" GUARD PROCESS TIMEOUT 5)\n'
            f'file(WRITE "{ready.as_posix()}" "ready")\n'
            f'execute_process(COMMAND "{python_exe}" -c "import sys; sys.stdin.read()")\n'
        )
        probe.write_text(
            f'file(LOCK "{lock_path.as_posix()}" GUARD PROCESS RESULT_VARIABLE lock_rc TIMEOUT 0)\n'
            'if(NOT lock_rc EQUAL 0)\n'
            '  message(FATAL_ERROR "lock busy: ${lock_rc}")\n'
            'endif()\n'
        )
        process = subprocess.Popen(
            ["cmake", "-P", str(holder)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            deadline = time.monotonic() + 10
            while not ready.exists() and time.monotonic() < deadline:
                time.sleep(0.01)
            self.assertTrue(ready.exists())

            # Deterministically verify the shared lock is currently contended.
            contended = subprocess.run(
                ["cmake", "-P", str(probe)],
                check=False,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(contended.returncode, 0)
            self.assertIn("lock busy", contended.stderr)

            applier = subprocess.Popen(
                self.apply_command(),
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            # While the holder owns the lock, the patch must not have been applied yet.
            self.assertIsNone(applier.poll())
            self.assertEqual((self.repo / "value.txt").read_text(), "before\n")

            assert process.stdin is not None
            process.stdin.close()
            holder_out, holder_err = process.communicate(timeout=10)
            self.assertEqual(process.returncode, 0, holder_out + holder_err)

            applier_out, applier_err = applier.communicate(timeout=15)
            self.assertEqual(applier.returncode, 0, applier_out + applier_err)
            self.assertEqual((self.repo / "value.txt").read_text(), "after\n")
        finally:
            if process.poll() is None:
                if process.stdin and not process.stdin.closed:
                    process.stdin.close()
                process.kill()
                process.communicate(timeout=5)
            for stream in (process.stdin, process.stdout, process.stderr):
                if stream is not None and not stream.closed:
                    stream.close()

    def test_concurrent_invocations_are_idempotent(self):
        first = subprocess.Popen(self.apply_command(), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        second = subprocess.Popen(self.apply_command(), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        first_stdout, first_stderr = first.communicate(timeout=10)
        second_stdout, second_stderr = second.communicate(timeout=10)

        self.assertEqual(first.returncode, 0, first_stdout + first_stderr)
        self.assertEqual(second.returncode, 0, second_stdout + second_stderr)
        self.assertEqual((self.repo / "value.txt").read_text(), "after\n")
        reverse = subprocess.run(
            ["git", "apply", "--reverse", "--check", str(self.patch)],
            cwd=self.repo,
            check=False,
        )
        self.assertEqual(reverse.returncode, 0)


if __name__ == "__main__":
    unittest.main()
