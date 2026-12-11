#!/usr/bin/env python3
"""Build or reuse the hash-pinned macOS iOS host autotools/pkgconf closure without Homebrew."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import platform
import posixpath
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.request

DEFAULT_LOCK = pathlib.Path(__file__).resolve().parents[1] / "ci/tools/ios-host-tools.json"
DEFAULT_PREFIX = pathlib.Path.home() / ".klogg-ios-host-tools/v1"
RECEIPT_NAME = ".klogg-ios-host-tools-receipt.json"
REQUIRED_TOOLS = (
    "m4",
    "autoconf",
    "autoreconf",
    "automake",
    "aclocal",
    "glibtool",
    "glibtoolize",
    "pkgconf",
    "pkg-config",
)
REQUIRED_ACLOCAL_MACROS = ("libtool.m4", "pkg.m4")
SAFE_SYSTEM_PATH = "/usr/bin:/bin:/usr/sbin:/sbin"


class InstallError(RuntimeError):
    """Raised when the pinned iOS host tools cannot be verified or built."""


def normalized_host_arch() -> str:
    machine = platform.machine()
    return {"AMD64": "x86_64", "x86_64": "x86_64", "arm64": "arm64"}.get(machine, machine)


def sha256_file(path: pathlib.Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def load_lock(lock_path: pathlib.Path) -> tuple[dict, str]:
    try:
        raw = lock_path.read_bytes()
        data = json.loads(raw.decode("utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise InstallError(f"failed to load lock file {lock_path}: {error}") from error
    if not isinstance(data, dict) or data.get("schema_version") != 1:
        raise InstallError("ios host tools lock must declare schema_version 1")
    tools = data.get("tools")
    if not isinstance(tools, list) or not tools:
        raise InstallError("ios host tools lock must contain a non-empty tools list")
    seen_names: set[str] = set()
    for entry in tools:
        if not isinstance(entry, dict):
            raise InstallError("lock tool entry must be an object")
        name = entry.get("name")
        version = entry.get("version")
        filename = entry.get("filename")
        sha256 = entry.get("sha256")
        max_bytes = entry.get("max_bytes")
        urls = entry.get("urls")
        configure_args = entry.get("configure_args", [])
        if not isinstance(name, str) or not re.fullmatch(r"[a-z0-9_.-]+", name) or name in seen_names:
            raise InstallError(f"invalid or duplicate tool name: {name!r}")
        seen_names.add(name)
        if not isinstance(version, str) or not version.strip():
            raise InstallError(f"invalid version for {name}")
        if not isinstance(filename, str) or "/" in filename or "\\" in filename or not filename:
            raise InstallError(f"invalid filename for {name}: {filename!r}")
        if not isinstance(sha256, str) or not re.fullmatch(r"[0-9a-f]{64}", sha256):
            raise InstallError(f"invalid sha256 for {name}")
        if not isinstance(max_bytes, int) or max_bytes <= 0:
            raise InstallError(f"invalid max_bytes for {name}")
        if (not isinstance(urls, list) or not urls
                or not all(isinstance(url, str) and url.startswith("https://") for url in urls)):
            raise InstallError(f"invalid HTTPS mirror list for {name}")
        if (not isinstance(configure_args, list)
                or not all(isinstance(arg, str) for arg in configure_args)):
            raise InstallError(f"invalid configure_args for {name}")
    return data, hashlib.sha256(raw).hexdigest()


def download_verified(urls: list[str], destination: pathlib.Path, *,
                      expected_sha256: str, max_bytes: int,
                      attempts_per_url: int = 2, timeout_seconds: int = 45) -> None:
    last_error: Exception | None = None
    for url in urls:
        for attempt in range(1, attempts_per_url + 1):
            tmp_path = destination.with_suffix(destination.suffix + ".part")
            try:
                request = urllib.request.Request(
                    url,
                    headers={"User-Agent": "klogg-ci-ios-host-tools/1"},
                )
                digest = hashlib.sha256()
                total = 0
                with urllib.request.urlopen(request, timeout=timeout_seconds) as response:
                    with tmp_path.open("wb") as handle:
                        while True:
                            chunk = response.read(65536)
                            if not chunk:
                                break
                            total += len(chunk)
                            if total > max_bytes:
                                raise InstallError(
                                    f"download from {url} exceeded {max_bytes} bytes"
                                )
                            digest.update(chunk)
                            handle.write(chunk)
                actual = digest.hexdigest()
                if actual != expected_sha256:
                    raise InstallError(
                        f"sha256 mismatch for {url}: expected {expected_sha256}, got {actual}"
                    )
                os.replace(tmp_path, destination)
                return
            except (OSError, urllib.error.URLError, InstallError) as error:
                last_error = error
                tmp_path.unlink(missing_ok=True)
                if attempt < attempts_per_url:
                    time.sleep(attempt)
    raise InstallError(f"failed to download verified archive {destination.name}: {last_error}")


def safe_extract_tar(archive: pathlib.Path, destination: pathlib.Path) -> pathlib.Path:
    destination.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive, "r:*") as tar:
        members = tar.getmembers()
        for member in members:
            relative = pathlib.PurePosixPath(member.name)
            if relative.is_absolute() or not relative.parts or ".." in relative.parts:
                raise InstallError(f"unsafe archive member path: {member.name}")
            if member.issym() or member.islnk():
                target = member.linkname
                if target.startswith("/"):
                    raise InstallError(f"unsafe absolute link target in {archive.name}: {target}")
                base = posixpath.dirname(member.name) if member.issym() else ""
                normalized = posixpath.normpath(posixpath.join(base, target))
                if normalized == ".." or normalized.startswith("../"):
                    raise InstallError(f"escaping link target in {archive.name}: {target}")
            elif not (member.isfile() or member.isdir()):
                raise InstallError(f"unsupported archive member type: {member.name}")
        tar.extractall(destination)
    roots = [entry for entry in destination.iterdir() if entry.is_dir()]
    if len(roots) != 1:
        raise InstallError(f"expected single top-level directory in {archive.name}, got {len(roots)}")
    return roots[0]


def verify_installed_prefix(prefix: pathlib.Path, *, expected_lock_sha256: str,
                            expected_arch: str, run_command=subprocess.run) -> bool:
    receipt_path = prefix / RECEIPT_NAME
    if not receipt_path.is_file():
        return False
    try:
        receipt = json.loads(receipt_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return False
    if (receipt.get("schema_version") != 1
            or receipt.get("lock_sha256") != expected_lock_sha256
            or receipt.get("host_arch") != expected_arch
            or receipt.get("prefix") != str(prefix.resolve())):
        return False
    bin_dir = prefix / "bin"
    aclocal_dir = prefix / "share/aclocal"
    for macro in REQUIRED_ACLOCAL_MACROS:
        if not (aclocal_dir / macro).is_file():
            return False
    env = {
        **os.environ,
        "PATH": f"{bin_dir}:{SAFE_SYSTEM_PATH}",
        "M4": str(bin_dir / "m4"),
        "PERL": "/usr/bin/perl",
    }
    for tool in REQUIRED_TOOLS:
        executable = bin_dir / tool
        if not executable.is_file() or not os.access(executable, os.X_OK):
            return False
        try:
            result = run_command(
                [str(executable), "--version"],
                check=True,
                capture_output=True,
                text=True,
                timeout=30,
                env=env,
            )
        except (OSError, subprocess.SubprocessError):
            return False
        if not result.stdout.strip():
            return False
    return True


def run_build_step(command: list[str], *, cwd: pathlib.Path, env: dict[str, str]) -> None:
    print("+", " ".join(command), flush=True)
    result = subprocess.run(command, cwd=cwd, env=env, text=True, capture_output=True, check=False)
    if result.returncode != 0:
        if result.stdout:
            print(result.stdout, file=sys.stderr, end="")
        if result.stderr:
            print(result.stderr, file=sys.stderr, end="")
        raise InstallError(f"command failed ({result.returncode}): {' '.join(command)}")


def build_prefix(lock: dict, lock_sha256: str, prefix: pathlib.Path, *,
                 archive_cache_dir: pathlib.Path | None, parallel: int,
                 host_arch: str) -> None:
    shutil.rmtree(prefix, ignore_errors=True)
    prefix.mkdir(parents=True, exist_ok=True)
    resolved_prefix = prefix.resolve()
    bin_dir = resolved_prefix / "bin"

    base_env = os.environ.copy()
    # Keep Homebrew and /usr/local off PATH while building so the cached tool
    # closure binds solely to Xcode/system tools and its own prefix.
    base_env["PATH"] = f"{bin_dir}:{SAFE_SYSTEM_PATH}"
    base_env["PERL"] = "/usr/bin/perl"
    base_env["CC"] = "clang"
    base_env["CXX"] = "clang++"

    with tempfile.TemporaryDirectory(prefix="klogg-ios-host-tools-") as tmp:
        work_root = pathlib.Path(tmp)
        archives_dir = archive_cache_dir if archive_cache_dir is not None else (work_root / "archives")
        archives_dir.mkdir(parents=True, exist_ok=True)

        for entry in lock["tools"]:
            name = entry["name"]
            archive = archives_dir / entry["filename"]
            if not (archive.is_file() and sha256_file(archive) == entry["sha256"]):
                download_verified(
                    entry["urls"],
                    archive,
                    expected_sha256=entry["sha256"],
                    max_bytes=entry["max_bytes"],
                )
            source_dir = safe_extract_tar(archive, work_root / f"src-{name}")
            build_dir = work_root / f"build-{name}"
            build_dir.mkdir(parents=True, exist_ok=True)
            env = base_env.copy()
            if (bin_dir / "m4").is_file():
                env["M4"] = str(bin_dir / "m4")
            configure_cmd = [
                str(source_dir / "configure"),
                f"--prefix={resolved_prefix}",
                *entry.get("configure_args", []),
            ]
            run_build_step(configure_cmd, cwd=build_dir, env=env)
            run_build_step(["make", f"-j{parallel}"], cwd=build_dir, env=env)
            run_build_step(["make", "install"], cwd=build_dir, env=env)

    pkg_config = bin_dir / "pkg-config"
    if not pkg_config.exists():
        pkg_config.symlink_to("pkgconf")

    receipt = {
        "schema_version": 1,
        "lock_sha256": lock_sha256,
        "host_arch": host_arch,
        "prefix": str(resolved_prefix),
        "tools": {entry["name"]: entry["version"] for entry in lock["tools"]},
    }
    (resolved_prefix / RECEIPT_NAME).write_text(
        json.dumps(receipt, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
    )

    if not verify_installed_prefix(
        resolved_prefix,
        expected_lock_sha256=lock_sha256,
        expected_arch=host_arch,
    ):
        raise InstallError("built iOS host tools prefix failed post-install verification")


def export_github_path(github_path: pathlib.Path, bin_dir: pathlib.Path) -> None:
    with github_path.open("a", encoding="utf-8") as handle:
        handle.write(f"{bin_dir.resolve()}\n")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lock", type=pathlib.Path, default=DEFAULT_LOCK)
    parser.add_argument("--prefix", type=pathlib.Path, default=DEFAULT_PREFIX)
    parser.add_argument("--archive-cache-dir", type=pathlib.Path, default=None)
    parser.add_argument("--github-path", type=pathlib.Path, default=None)
    parser.add_argument("--parallel", type=int, default=max(1, os.cpu_count() or 2))
    args = parser.parse_args(argv)

    lock, lock_sha256 = load_lock(args.lock)
    host_arch = normalized_host_arch()
    prefix = args.prefix.expanduser()

    if verify_installed_prefix(
        prefix,
        expected_lock_sha256=lock_sha256,
        expected_arch=host_arch,
    ):
        print(f"Reusing verified cached iOS host tools at {prefix.resolve()}")
    else:
        print(f"Building hash-pinned iOS host tools into {prefix.resolve()} ({host_arch})")
        build_prefix(
            lock,
            lock_sha256,
            prefix,
            archive_cache_dir=args.archive_cache_dir,
            parallel=max(1, args.parallel),
            host_arch=host_arch,
        )

    bin_dir = prefix.resolve() / "bin"
    if args.github_path is not None:
        export_github_path(args.github_path, bin_dir)
    print(f"Verified iOS host tools bin: {bin_dir}")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except InstallError as error:
        print(f"error: {error}", file=sys.stderr)
        raise SystemExit(1)
