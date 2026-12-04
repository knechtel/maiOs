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
    environment["LD_LIBRARY_PATH"] = f"{library_dir}:{root / APP}"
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


def build_pixbuf(archive: Path, work: Path, app_root: Path):
    # GTK loads its bundled PNGs before showing the first window.
    # The guest can decode them in-process without the host's Glycin helpers.
    run(["tar", "-xf", str(archive.resolve()), "-C", str(work)])
    source = work / "gdk-pixbuf-2.44.8"
    build = work / "pixbuf"
    generators = {name: shutil.which(name) for name in ("glib-genmarshal", "glib-mkenums")}
    if not all(generators.values()):
        raise RuntimeError("put glib-genmarshal and glib-mkenums from the GLib development package on PATH")
    native_file = work / "pixbuf-native.ini"
    native_file.write_text("[binaries]\n" + "".join(
        f"{name} = {str(Path(path).resolve())!r}\n" for name, path in generators.items()
    ))
    run(["meson", "setup", str(build), str(source), "--wrap-mode=nofallback",
         "--native-file", str(native_file),
         "-Dglycin=disabled", "-Dpng=enabled", "-Dbuiltin_loaders=png", "-Dgio_sniffing=false",
         "-Dtiff=disabled", "-Djpeg=disabled", "-Dgif=disabled", "-Dtests=false",
         "-Dinstalled_tests=false", "-Dman=false", "-Dintrospection=disabled",
         "-Dthumbnailer=disabled"])
    run(["meson", "compile", "-C", str(build), "gdk_pixbuf-2.0"])
    (app_root / "lib").mkdir(exist_ok=True)
    shutil.copy2(build / "gdk-pixbuf/libgdk_pixbuf-2.0.so.0",
                 app_root / "lib/libgdk_pixbuf-2.0.so.0")


def package(archive: Path, pixbuf_archive: Path, output: Path):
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
        defaults = app_root / "defaults/pref"
        defaults.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / "tools/firefox/maios.js", defaults / "maios.js")
        build_pixbuf(pixbuf_archive, work, app_root)
        fonts = app_root / "fonts"
        fonts.mkdir(exist_ok=True)
        for name in ("DejaVuSans.ttf", "DejaVuSans-Bold.ttf",
                     "DejaVuSansMono.ttf", "DejaVuSerif.ttf"):
            font = Path("/usr/share/fonts/TTF") / name
            if not font.is_file():
                raise RuntimeError("install the DejaVu TrueType fonts on the build host")
            shutil.copy2(font, fonts / name)
        shutil.copy2("/usr/share/licenses/ttf-dejavu/LICENSE", fonts / "DejaVu-LICENSE")
        xkb_source = Path("/usr/share/X11/xkb")
        if not (xkb_source / "rules/evdev").is_file():
            raise RuntimeError("install the XKB keyboard configuration on the build host")
        shutil.copytree(xkb_source, app_root / "xkb")
        shutil.copy2(ROOT / "tools/firefox/fonts.conf", app_root / "fonts.conf")
        schema_dir = app_root / "schemas"
        schema_dir.mkdir()
        shutil.copy2(ROOT / "tools/firefox/org.gnome.desktop.interface.gschema.xml",
                     schema_dir / "org.gnome.desktop.interface.gschema.xml")
        run(["glib-compile-schemas", str(schema_dir)])
        cursor_source = Path("/usr/share/icons/Adwaita/cursors")
        if not cursor_source.is_dir():
            raise RuntimeError("install the Adwaita cursor theme on the build host")
        cursor_dir = app_root / "icons/Adwaita/cursors"
        shutil.copytree(cursor_source, cursor_dir)
        (cursor_dir.parent / "index.theme").write_text(
            "[Icon Theme]\nName=Adwaita\nComment=Adwaita cursors\n"
        )
        default_cursor_dir = app_root / "icons/default/cursors"
        shutil.copytree(cursor_source, default_cursor_dir)
        (default_cursor_dir.parent / "index.theme").write_text(
            "[Icon Theme]\nName=default\nInherits=Adwaita\n"
        )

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
    parser.add_argument("--pixbuf-archive", type=Path,
                        default=ROOT / "build" / "gdk-pixbuf-2.44.8.tar.xz")
    parser.add_argument("--output", type=Path,
                        default=ROOT / "build" / f"firefox-maios-{VERSION}-x86_64.pkg.tar.zst")
    args = parser.parse_args()
    package(args.archive, args.pixbuf_archive, args.output)


if __name__ == "__main__":
    main()
