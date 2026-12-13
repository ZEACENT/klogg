#!/usr/bin/env python3
"""Verify the catalog-pinned Boost source archive before installing its tree."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import sys
import tarfile
import tempfile

from prefetch_adb_helper_sources import (
    download as download_source,
    safe_extract,
    validated_archive_members,
)

ROOT = pathlib.Path(__file__).resolve().parents[1]
MANIFEST = ROOT / "ci/environments/materials.json"
EXPECTED_VERSION = 108600
# Compressed archive budget, separate from the expanded source-tree size.
MAX_ARCHIVE_BYTES = 256 * 1024 * 1024
RECEIPT_NAME = ".klogg-boost-receipt.json"


def boost_asset(manifest: pathlib.Path) -> tuple[str, str]:
    document = json.loads(manifest.read_text(encoding="utf-8"))
    if document.get("schema_version") != 1 or not isinstance(document.get("assets"), dict):
        raise RuntimeError("invalid Boost materials catalog")
    asset = document["assets"].get("boost1860")
    if not isinstance(asset, dict):
        raise RuntimeError("Boost source is missing from materials catalog")
    url, digest = asset.get("url"), asset.get("sha256")
    if (not isinstance(url, str) or not url.startswith("https://archives.boost.io/")
            or not isinstance(digest, str) or not re.fullmatch(r"[0-9a-f]{64}", digest)):
        raise RuntimeError("Boost source must use the official HTTPS archive and SHA-256")
    return url, digest


def check_archive(archive: pathlib.Path, digest: str) -> None:
    if archive.is_symlink() or not archive.is_file():
        raise RuntimeError(f"prefetched Boost archive is missing or not a regular file: {archive}")
    if archive.stat().st_size > MAX_ARCHIVE_BYTES:
        raise RuntimeError(f"Boost archive exceeds size limit: {archive}")
    actual = hashlib.sha256()
    with archive.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            actual.update(chunk)
    if actual.hexdigest() != digest:
        raise RuntimeError(f"Boost archive SHA-256 mismatch: {archive}")


def _version_header_matches(root: pathlib.Path) -> bool:
    version = root / "boost/version.hpp"
    if not version.is_file() or version.is_symlink():
        return False
    return re.search(
        rf"^\s*#\s*define\s+BOOST_VERSION\s+{EXPECTED_VERSION}\b",
        version.read_text(encoding="utf-8"),
        re.MULTILINE,
    ) is not None


def _verified_cached_tree(
    destination: pathlib.Path, *, digest: str, headers_only: bool
) -> bool:
    if destination.is_symlink() or not destination.is_dir():
        return False
    receipt_path = destination / RECEIPT_NAME
    if receipt_path.is_symlink() or not receipt_path.is_file():
        return False
    try:
        receipt = json.loads(receipt_path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError):
        return False
    if (
        not isinstance(receipt, dict)
        or receipt.get("schema_version") != 1
        or receipt.get("archive_sha256") != digest
        or receipt.get("headers_only") is not headers_only
    ):
        return False
    try:
        return _version_header_matches(destination)
    except (OSError, UnicodeDecodeError):
        return False


def _extract_headers_only(archive: pathlib.Path, destination: pathlib.Path) -> None:
    destination.mkdir(parents=True, exist_ok=True)
    if destination.is_symlink() or any(destination.iterdir()):
        raise RuntimeError(f"archive extraction destination must be an empty directory: {destination}")
    with tarfile.open(archive, "r:*") as tar:
        # Validate every archive member (including non-header entries) for path
        # traversal and escaping symlinks before writing any header files.
        by_name, _, explicit_root = validated_archive_members(
            tar,
            None,
            omit_excluded_symlinks=True,
            validate_symlink_targets=True,
        )
        top_levels = {parts[0] for parts in by_name if parts}
        strip_root = not explicit_root and len(top_levels) == 1
        header_items = []
        for parts, member in by_name.items():
            relative = parts[1:] if strip_root else parts
            if relative and relative[0] == "boost":
                header_items.append((relative, member))
        directories = sorted(
            ((parts, member) for parts, member in header_items if member.isdir()),
            key=lambda item: len(item[0]),
        )
        regular_files = [
            (parts, member) for parts, member in header_items if member.isfile()
        ]
        symlinks = [(parts, member) for parts, member in header_items if member.issym()]
        for parts, member in directories:
            path = destination.joinpath(*parts)
            path.mkdir(parents=True, exist_ok=True)
            os.chmod(path, member.mode & 0o777)
        for parts, member in regular_files:
            path = destination.joinpath(*parts)
            path.parent.mkdir(parents=True, exist_ok=True)
            source = tar.extractfile(member)
            if source is None:
                raise RuntimeError(f"unable to extract archive member: {member.name}")
            with source, path.open("wb") as handle:
                shutil.copyfileobj(source, handle)
            os.chmod(path, member.mode & 0o777)
        for parts, member in symlinks:
            path = destination.joinpath(*parts)
            path.parent.mkdir(parents=True, exist_ok=True)
            os.symlink(member.linkname, path)


def materialize(
    archive: pathlib.Path,
    destination: pathlib.Path,
    manifest: pathlib.Path = MANIFEST,
    *,
    require_prefetched: bool = False,
    verify_only: bool = False,
    headers_only: bool = False,
    downloader=None,
) -> None:
    archive, destination = pathlib.Path(archive), pathlib.Path(destination)
    url, digest = boost_asset(pathlib.Path(manifest))
    if not archive.exists() and not archive.is_symlink():
        if require_prefetched:
            raise RuntimeError(f"prefetched Boost archive is required but missing: {archive}")
        archive.parent.mkdir(parents=True, exist_ok=True)
        # Only publish verified bytes; never leave a partially downloaded cache entry.
        with tempfile.TemporaryDirectory(prefix="boost-download-", dir=archive.parent) as temporary:
            candidate = pathlib.Path(temporary) / "source.tar.bz2"
            (downloader or download_source)(url, candidate, max_bytes=MAX_ARCHIVE_BYTES)
            check_archive(candidate, digest)
            candidate.replace(archive)
    check_archive(archive, digest)  # A cache hit is not proof of integrity.
    if verify_only:
        return
    if destination.is_symlink():
        raise RuntimeError(f"Boost destination must not be a symlink: {destination}")
    if _verified_cached_tree(destination, digest=digest, headers_only=headers_only):
        return
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="boost-extract-", dir=destination.parent) as temporary:
        extracted = pathlib.Path(temporary) / "source"
        if headers_only:
            _extract_headers_only(archive, extracted)
        else:
            safe_extract(archive, extracted)
        if not _version_header_matches(extracted):
            raise RuntimeError("Boost source version does not match the pinned release")
        (extracted / RECEIPT_NAME).write_text(
            json.dumps(
                {
                    "schema_version": 1,
                    "archive_sha256": digest,
                    "headers_only": headers_only,
                },
                sort_keys=True,
                indent=2,
            )
            + "\n",
            encoding="utf-8",
        )
        if destination.exists():
            if not destination.is_dir():
                raise RuntimeError(f"Boost destination must be a directory: {destination}")
            shutil.rmtree(destination)
        extracted.replace(destination)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=pathlib.Path, required=True)
    parser.add_argument("--destination", type=pathlib.Path)
    parser.add_argument("--require-prefetched", action="store_true")
    parser.add_argument("--verify-only", action="store_true")
    parser.add_argument("--headers-only", action="store_true")
    args = parser.parse_args()
    if not args.verify_only and args.destination is None:
        parser.error("--destination is required unless --verify-only is set")
    try:
        materialize(
            args.archive,
            args.destination or ROOT / "3rdparty/boost",
            require_prefetched=args.require_prefetched,
            verify_only=args.verify_only,
            headers_only=args.headers_only,
        )
    except (OSError, ValueError, RuntimeError) as error:
        print(f"Boost materialization failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
