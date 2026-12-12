#!/usr/bin/env python3
"""Unit tests for the zero-Homebrew pinned macOS iOS host tools installer."""

from __future__ import annotations

import hashlib
import io
import json
import os
import pathlib
import stat
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))

import install_macos_ios_host_tools as MODULE


class InstallMacosIosHostToolsTest(unittest.TestCase):
    def test_checked_in_lock_file_is_valid_and_complete(self):
        lock, digest = MODULE.load_lock(MODULE.DEFAULT_LOCK)
        self.assertEqual(len(digest), 64)
        names = [entry["name"] for entry in lock["tools"]]
        self.assertEqual(names, ["m4", "autoconf", "automake", "libtool", "pkgconf"])
        for entry in lock["tools"]:
            self.assertGreaterEqual(len(entry["urls"]), 2)
            self.assertTrue(all(url.startswith("https://") for url in entry["urls"]))

    def test_download_verified_falls_back_to_second_mirror_and_rejects_bad_hash(self):
        payload = b"verified-tarball-payload"
        digest = hashlib.sha256(payload).hexdigest()

        class FakeResponse:
            def __init__(self, data: bytes):
                self._buf = io.BytesIO(data)

            def read(self, n: int = -1) -> bytes:
                return self._buf.read(n)

            def __enter__(self):
                return self

            def __exit__(self, *_):
                return False

        calls: list[str] = []

        def fake_urlopen(request, timeout=0):
            calls.append(request.full_url)
            if "mirror1.example" in request.full_url:
                raise OSError("connection timed out")
            return FakeResponse(payload)

        with tempfile.TemporaryDirectory() as tmp:
            dest = pathlib.Path(tmp) / "tool.tar.xz"
            with mock.patch.object(MODULE.urllib.request, "urlopen", side_effect=fake_urlopen), \
                 mock.patch.object(MODULE.time, "sleep"):
                MODULE.download_verified(
                    ["https://mirror1.example/tool.tar.xz", "https://mirror2.example/tool.tar.xz"],
                    dest,
                    expected_sha256=digest,
                    max_bytes=1024,
                    attempts_per_url=1,
                )
            self.assertEqual(dest.read_bytes(), payload)
            self.assertEqual(
                calls,
                ["https://mirror1.example/tool.tar.xz", "https://mirror2.example/tool.tar.xz"],
            )

            bad_dest = pathlib.Path(tmp) / "bad.tar.xz"
            with mock.patch.object(
                MODULE.urllib.request, "urlopen", return_value=FakeResponse(b"tampered")
            ), mock.patch.object(MODULE.time, "sleep"):
                with self.assertRaises(MODULE.InstallError):
                    MODULE.download_verified(
                        ["https://mirror2.example/tool.tar.xz"],
                        bad_dest,
                        expected_sha256=digest,
                        max_bytes=1024,
                        attempts_per_url=1,
                    )
            self.assertFalse(bad_dest.exists())

    def test_safe_extract_tar_rejects_traversal_and_absolute_symlinks(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            traversal = tmp_path / "traversal.tar"
            with tarfile.open(traversal, "w") as tar:
                info = tarfile.TarInfo("../escape.txt")
                info.size = 3
                tar.addfile(info, io.BytesIO(b"bad"))
            with self.assertRaises(MODULE.InstallError):
                MODULE.safe_extract_tar(traversal, tmp_path / "out1")

            abs_link = tmp_path / "abslink.tar"
            with tarfile.open(abs_link, "w") as tar:
                info = tarfile.TarInfo("pkg/link")
                info.type = tarfile.SYMTYPE
                info.linkname = "/etc/passwd"
                tar.addfile(info)
            with self.assertRaises(MODULE.InstallError):
                MODULE.safe_extract_tar(abs_link, tmp_path / "out2")

    def test_verify_installed_prefix_accepts_valid_cache_and_rejects_stale_lock(self):
        with tempfile.TemporaryDirectory() as tmp:
            prefix = pathlib.Path(tmp) / "prefix"
            bin_dir = prefix / "bin"
            aclocal_dir = prefix / "share/aclocal"
            bin_dir.mkdir(parents=True)
            aclocal_dir.mkdir(parents=True)

            for macro in MODULE.REQUIRED_ACLOCAL_MACROS:
                (aclocal_dir / macro).write_text("# macro\n", encoding="utf-8")
            for tool in MODULE.REQUIRED_TOOLS:
                script = bin_dir / tool
                script.write_text("#!/bin/sh\necho ok\n", encoding="utf-8")
                script.chmod(script.stat().st_mode | stat.S_IXUSR)

            lock_sha = "a" * 64
            receipt = {
                "schema_version": 1,
                "lock_sha256": lock_sha,
                "host_arch": "x86_64",
                "prefix": str(prefix.resolve()),
                "tools": {},
            }
            (prefix / MODULE.RECEIPT_NAME).write_text(json.dumps(receipt), encoding="utf-8")

            self.assertTrue(
                MODULE.verify_installed_prefix(
                    prefix, expected_lock_sha256=lock_sha, expected_arch="x86_64"
                )
            )
            self.assertFalse(
                MODULE.verify_installed_prefix(
                    prefix, expected_lock_sha256="b" * 64, expected_arch="x86_64"
                )
            )
            self.assertFalse(
                MODULE.verify_installed_prefix(
                    prefix, expected_lock_sha256=lock_sha, expected_arch="arm64"
                )
            )


if __name__ == "__main__":
    unittest.main()
