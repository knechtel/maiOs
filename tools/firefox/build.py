#!/usr/bin/env python3
"""Build an x86_64 maiOS package containing Mozilla Firefox and a Wayland bridge."""
import argparse
import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
APP = Path("apps/firefox")
VERSION = "161.0.1-1"
NEEDED = re.compile(r"^\s*(\S+)\s+=>\s+(/\S+)\s+\(", re.M)


def run(command, **kwargs):
    subprocess.run(command, check=True, **kwargs)


def stage_libraries(root: Path, binaries):
    library_dir = root / APP / "lib"
    library_dir.mkdir(parents=True, exist_ok=True)
    environment = dict(os.environ)
    environment["LD_LIBRARY_PATH"] = str(root / APP)
    pending = list(binaries)
    visited = set()
    while pending:
        binary = pending.pop()
        result = subprocess.run(["ldd", str(binary)], env=environment, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        for soname, filename in NEEDED.findall(result.stdout):
            source = Path(filename)
            if not source.is_file():
                continue
            resolved = source.resolve()
            if resolved in visited:
                continue
            visited.add(resolved)
            target = library_dir / soname
            if not target.exists():
                shutil.copy2(resolved, target)
            pending.append(resolved)


def package(archive: Path, output: Path):
    with tempfile.TemporaryDirectory(prefix="maios-firefox-") as temp_name:
        work = Path(temp_name)
        # Mozilla's current Linux download is xz-compressed despite some
        # local cache names still ending in .tar.bz2.
        run(["tar", "-xf", str(archive.resolve()), "-C", str(work)])
        source = work / "firefox"
        if not (source / "firefox-bin").is_file():
            raise RuntimeError("Mozilla archive must contain firefox/firefox-bin")
        package_root = work / "package"
        app_root = package_root / APP
        app_root.parent.mkdir(parents=True)
        shutil.copytree(source, app_root, symlinks=True)
        xkb_source = Path("/usr/share/X11/xkb")
        if not (xkb_source / "rules/evdev").is_file():
            raise RuntimeError("install the XKB keyboard configuration on the build host")
        shutil.copytree(xkb_source, app_root / "xkb")

        protocol_xml = Path("/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml")
        if not protocol_xml.is_file():
            raise RuntimeError("install wayland-protocols and wayland-scanner on the build host")
        generated = work / "generated"
        generated.mkdir()
        server_header = generated / "xdg-shell-server-protocol.h"
        protocol_code = generated / "xdg-shell-protocol.c"
        run(["wayland-scanner", "server-header", str(protocol_xml), str(server_header)])
        run(["wayland-scanner", "private-code", str(protocol_xml), str(protocol_code)])
        binary_dir = app_root / "bin"
        binary_dir.mkdir(exist_ok=True)
        compositor = binary_dir / "maios-wayland"
        cflags = subprocess.check_output(["pkg-config", "--cflags", "wayland-server", "xkbcommon"], text=True).split()
        libs = subprocess.check_output(["pkg-config", "--libs", "wayland-server", "xkbcommon"], text=True).split()
        run([os.environ.get("CC", "cc"), "-O2", "-Wall", "-Wextra", "-I" + str(generated),
             "-I" + str(ROOT / "src/linux"), *cflags,
             str(ROOT / "tools/firefox/maios_wayland.c"), str(protocol_code),
             "-Wl,-rpath,/apps/firefox/lib", "-o", str(compositor), *libs])

        executables = [p for p in app_root.rglob("*") if p.is_file() and
                       p.open("rb").read(4) == b"\x7fELF"]
        stage_libraries(package_root, [*executables, compositor])
        (package_root / ".PKGINFO").write_text(
            f"pkgname = firefox-maios\npkgver = {VERSION}\narch = x86_64\n"
            "pkgdesc = Mozilla Firefox with the maiOS framebuffer Wayland compositor\n"
        )
        output.parent.mkdir(parents=True, exist_ok=True)
        run(["tar", "--zstd", "-cf", str(output.resolve()), "-C", str(package_root),
             ".PKGINFO", "apps"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path, help="official Firefox Linux x86_64 tar.bz2")
    parser.add_argument("--output", type=Path,
                        default=ROOT / "build" / f"firefox-maios-{VERSION}-x86_64.pkg.tar.zst")
    args = parser.parse_args()
    package(args.archive, args.output)


if __name__ == "__main__":
    main()
