"""Unit tests for the hash-pinned macOS ccache installer."""
from __future__ import annotations

import hashlib
import io
import json
import pathlib
import stat
import sys
import tarfile
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
SCRIPTS_DIR = ROOT / "scripts"
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import install_macos_ccache as installer  # noqa: E402


def build_tarball(member_name: str, payload: bytes) -> bytes:
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w:gz") as archive:
        info = tarfile.TarInfo(name=member_name)
        info.size = len(payload)
        info.mode = 0o755
        archive.addfile(info, io.BytesIO(payload))
    return buffer.getvalue()


class InstallMacosCcacheTest(unittest.TestCase):
    def test_repo_lock_file_is_valid(self):
        lock = installer.load_lock()
        self.assertEqual(lock["schema_version"], 1)
        self.assertEqual(lock["member"], f"ccache-{lock['version']}-darwin/ccache")

    def test_load_lock_rejects_unpinned_or_tampered_entries(self):
        base = installer.load_lock()
        bad_variants = [
            {**base, "schema_version": 2},
            {**base, "version": "latest"},
            {**base, "archive_url": "https://example.invalid/ccache.tar.gz"},
            {**base, "member": "../ccache"},
            {**base, "archive_sha256": "not-a-sha"},
        ]
        with tempfile.TemporaryDirectory() as directory:
            for idx, variant in enumerate(bad_variants):
                lock_path = pathlib.Path(directory) / f"lock-{idx}.json"
                lock_path.write_text(json.dumps(variant), encoding="utf-8")
                with self.assertRaises(ValueError):
                    installer.load_lock(lock_path)

    def test_install_verifies_sha256_macho_magic_and_permissions(self):
        payload = b"\xca\xfe\xba\xbe" + b"\x00" * 64
        member = "ccache-4.14.4-darwin/ccache"
        archive_bytes = build_tarball(member, payload)
        lock = {
            "schema_version": 1,
            "version": "4.14.4",
            "archive_url": "https://github.com/ccache/ccache/releases/download/v4.14.4/ccache-4.14.4-darwin.tar.gz",
            "archive_sha256": hashlib.sha256(archive_bytes).hexdigest(),
            "member": member,
        }

        def fake_download(_url: str, target: pathlib.Path) -> None:
            target.write_bytes(archive_bytes)

        with tempfile.TemporaryDirectory() as directory:
            exe = installer.install(
                lock,
                pathlib.Path(directory),
                downloader=fake_download,
                verify_exec=False,
            )
            self.assertTrue(exe.is_file())
            self.assertEqual(exe.read_bytes(), payload)
            self.assertTrue(bool(exe.stat().st_mode & stat.S_IXUSR))

    def test_install_rejects_sha_mismatch_and_non_macho(self):
        good_payload = b"\xca\xfe\xba\xbe" + b"\x00" * 16
        bad_payload = b"not-a-macho-binary"
        member = "ccache-4.14.4-darwin/ccache"

        with tempfile.TemporaryDirectory() as directory:
            archive_good = build_tarball(member, good_payload)
            bad_sha_lock = {
                "schema_version": 1,
                "version": "4.14.4",
                "archive_url": "https://github.com/ccache/ccache/releases/download/v4.14.4/ccache-4.14.4-darwin.tar.gz",
                "archive_sha256": "0" * 64,
                "member": member,
            }
            with self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):
                installer.install(
                    bad_sha_lock,
                    pathlib.Path(directory),
                    downloader=lambda _u, p: p.write_bytes(archive_good),
                    verify_exec=False,
                )

            archive_bad_magic = build_tarball(member, bad_payload)
            bad_magic_lock = {
                **bad_sha_lock,
                "archive_sha256": hashlib.sha256(archive_bad_magic).hexdigest(),
            }
            with self.assertRaisesRegex(ValueError, "Mach-O"):
                installer.install(
                    bad_magic_lock,
                    pathlib.Path(directory),
                    downloader=lambda _u, p: p.write_bytes(archive_bad_magic),
                    verify_exec=False,
                )


if __name__ == "__main__":
    unittest.main()
