#!/usr/bin/env python3
"""Install the hash-pinned universal macOS ccache release binary for CI."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import re
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[1]
LOCK = ROOT / "ci/tools/ccache-macos.json"
MAX_ARCHIVE_BYTES = 32 * 1024 * 1024
MAX_EXE_BYTES = 32 * 1024 * 1024
MACHO_MAGICS = (
    b"\xca\xfe\xba\xbe",  # Universal Mach-O (fat binary, big-endian)
    b"\xbe\xba\xfe\xca",  # Universal Mach-O (fat binary, little-endian)
    b"\xcf\xfa\xed\xfe",  # 64-bit Mach-O (little-endian)
    b"\xfe\xed\xfa\xcf",  # 64-bit Mach-O (big-endian)
)


def digest(path: pathlib.Path) -> str:
    hasher = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            hasher.update(chunk)
    return hasher.hexdigest()


def load_lock(path: pathlib.Path = LOCK) -> dict:
    lock = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(lock, dict):
        raise ValueError("invalid macOS ccache lock")
    version = lock.get("version", "")
    stem = f"ccache-{version}-darwin"
    expected_url = (
        f"https://github.com/ccache/ccache/releases/download/v{version}/{stem}.tar.gz"
    )
    if (
        lock.get("schema_version") != 1
        or not isinstance(version, str)
        or not re.fullmatch(r"\d+\.\d+\.\d+", version)
        or lock.get("archive_url") != expected_url
        or lock.get("member") != f"{stem}/ccache"
        or not isinstance(lock.get("archive_sha256"), str)
        or not re.fullmatch(r"[0-9a-f]{64}", lock["archive_sha256"])
    ):
        raise ValueError("invalid macOS ccache lock")
    return lock


def _download_archive(url: str, target_path: pathlib.Path, attempts: int = 3) -> None:
    last_error: Exception | None = None
    for attempt in range(1, attempts + 1):
        try:
            request = urllib.request.Request(
                url, headers={"User-Agent": "klogg-ci-cache/1"}
            )
            with urllib.request.urlopen(request, timeout=30) as response, target_path.open(
                "wb"
            ) as target:
                total = 0
                while True:
                    chunk = response.read(
                        min(1024 * 1024, MAX_ARCHIVE_BYTES - total + 1)
                    )
                    if not chunk:
                        break
                    total += len(chunk)
                    if total > MAX_ARCHIVE_BYTES:
                        raise ValueError("ccache download exceeds byte limit")
                    target.write(chunk)
            return
        except (urllib.error.URLError, TimeoutError, OSError) as err:
            last_error = err
            if target_path.exists():
                target_path.unlink()
            if attempt < attempts:
                time.sleep(min(2 * attempt, 5))
    raise RuntimeError(f"failed to download ccache archive: {last_error}") from last_error


def install(
    lock: dict,
    install_root: pathlib.Path,
    *,
    downloader=_download_archive,
    verify_exec: bool = True,
) -> pathlib.Path:
    install_root.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(
        prefix="ccache-download-", dir=str(install_root)
    ) as directory:
        archive = pathlib.Path(directory) / "ccache.tar.gz"
        downloader(lock["archive_url"], archive)
        actual_sha = digest(archive)
        if actual_sha != lock["archive_sha256"]:
            raise ValueError(
                f"ccache archive SHA-256 mismatch: expected {lock['archive_sha256']}, got {actual_sha}"
            )
        with tarfile.open(archive, "r:gz") as source:
            selected = [
                entry
                for entry in source.getmembers()
                if entry.name == lock["member"] and entry.isfile()
            ]
            if len(selected) != 1 or selected[0].size > MAX_EXE_BYTES:
                raise ValueError("invalid ccache executable member")
            extracted = source.extractfile(selected[0])
            if extracted is None:
                raise ValueError("cannot extract ccache executable member")
            data = extracted.read(MAX_EXE_BYTES + 1)
            if len(data) > MAX_EXE_BYTES:
                raise ValueError("ccache executable exceeds byte limit")
            if data[:4] not in MACHO_MAGICS:
                raise ValueError("ccache executable is not a Mach-O image")

        destination = pathlib.Path(
            tempfile.mkdtemp(prefix="ccache-tool-", dir=str(install_root))
        )
        executable = destination / "ccache"
        executable.write_bytes(data)
        executable.chmod(0o755)

    if verify_exec:
        result = subprocess.run(
            [str(executable), "--version"],
            check=True,
            capture_output=True,
            text=True,
            timeout=15,
        )
        first_line = (result.stdout or "").splitlines()[0] if result.stdout else ""
        if lock["version"] not in first_line:
            raise ValueError(
                f"unexpected ccache version output: {first_line!r} (expected {lock['version']})"
            )
    return executable


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lock", type=pathlib.Path, default=LOCK)
    parser.add_argument(
        "--install-root",
        type=pathlib.Path,
        default=pathlib.Path(os.environ.get("RUNNER_TEMP") or tempfile.gettempdir()),
    )
    parser.add_argument("--github-path", type=pathlib.Path, default=None)
    args = parser.parse_args(argv)

    lock = load_lock(args.lock)
    executable = install(lock, args.install_root)
    if args.github_path is not None:
        with args.github_path.open("a", encoding="utf-8") as handle:
            handle.write(f"{executable.parent}\n")
    print(f"Installed pinned ccache {lock['version']} at {executable}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
