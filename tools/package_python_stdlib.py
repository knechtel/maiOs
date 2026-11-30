#!/usr/bin/env python3
"""Build an uncompressed CPython/Django import archive for the maiOs ext4."""

from __future__ import annotations

import argparse
import gzip
import hashlib
import importlib.util
import pathlib
import sys
import zipfile
from importlib._bootstrap_external import _code_to_hash_pyc


EXCLUDED_PARTS = {"__pycache__", "test", "tests", "idlelib", "tkinter", "turtledemo"}
TARGET_MAGIC = b"\xa7\x0d\x0d\x0a"  # CPython 3.11 bytecode format.


def archive_info(name: str) -> zipfile.ZipInfo:
    info = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
    info.compress_type = zipfile.ZIP_STORED
    info.external_attr = 0o100644 << 16
    return info


def add_source(archive: zipfile.ZipFile, name: str, source: bytes) -> None:
    archive.writestr(archive_info(name), source)
    code = compile(source, "/python311.zip/" + name, "exec", dont_inherit=True)
    bytecode = _code_to_hash_pyc(
        code, importlib.util.source_hash(source), checked=False)
    archive.writestr(archive_info(name + "c"), bytecode)


def add_stdlib(archive: zipfile.ZipFile, root: pathlib.Path, overlay: pathlib.Path | None) -> None:
    for path in sorted(root.rglob("*")):
        if not path.is_file() or any(part in EXCLUDED_PARTS for part in path.relative_to(root).parts):
            continue
        if overlay is not None and path.relative_to(root).as_posix() == "socket.py":
            continue
        if path.suffix in {".pyc", ".pyo"}:
            continue
        name = path.relative_to(root).as_posix()
        source = path.read_bytes()
        if path.suffix == ".py":
            add_source(archive, name, source)
        else:
            archive.writestr(archive_info(name), source)


def add_overlay(archive: zipfile.ZipFile, root: pathlib.Path) -> None:
    for path in sorted(root.rglob("*")):
        if path.is_file() and path.suffix not in {".pyc", ".pyo"}:
            name = path.relative_to(root).as_posix()
            source = path.read_bytes()
            if path.suffix == ".py":
                add_source(archive, name, source)
            else:
                archive.writestr(archive_info(name), source)


def add_wheel(archive: zipfile.ZipFile, wheel: pathlib.Path) -> None:
    with zipfile.ZipFile(wheel) as source:
        for name in sorted(source.namelist()):
            if name.endswith("/") or ".dist-info/" in name or "__pycache__" in name:
                continue
            if name.endswith((".pyc", ".pyo")):
                continue
            contents = source.read(name)
            if name.endswith(".py"):
                add_source(archive, name, contents)
            else:
                archive.writestr(archive_info(name), contents)
            if name == "django/contrib/auth/common-passwords.txt.gz":
                archive.writestr(
                    archive_info("django/contrib/auth/common-passwords.txt"),
                    gzip.decompress(contents),
                )


def main() -> None:
    if sys.version_info[:2] != (3, 11) or importlib.util.MAGIC_NUMBER != TARGET_MAGIC:
        raise SystemExit("package_python_stdlib.py requires a CPython 3.11 bytecode compiler")
    parser = argparse.ArgumentParser()
    parser.add_argument("stdlib", type=pathlib.Path)
    parser.add_argument("output", type=pathlib.Path)
    parser.add_argument("wheels", nargs="+", type=pathlib.Path)
    parser.add_argument("--overlay", type=pathlib.Path)
    args = parser.parse_args()

    args.output.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(args.output, "w", allowZip64=True) as archive:
        add_stdlib(archive, args.stdlib, args.overlay)
        if args.overlay:
            add_overlay(archive, args.overlay)
        for wheel in args.wheels:
            add_wheel(archive, wheel)
        fingerprint = hashlib.sha256(b"maios-django-resources-v1")
        for wheel in args.wheels:
            fingerprint.update(wheel.name.encode("utf-8"))
            with wheel.open("rb") as source:
                for chunk in iter(lambda: source.read(1024 * 1024), b""):
                    fingerprint.update(chunk)
        add_source(archive, "_maios_resource_id.py",
                   ("RESOURCE_ID = %r\n" % fingerprint.hexdigest()).encode("ascii"))


if __name__ == "__main__":
    main()
