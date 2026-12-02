#!/usr/bin/env python3
"""Build the NetSurf 3.11 framebuffer port and package it for maiOS pacman."""

import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
APP = "/apps/netsurf"
SOURCE_HASH = "4dea880ff3c2f698bfd62c982b259340f9abcd7f67e6c8eb2b32c61f71644b7b"
ARCHIVE = "netsurf-maios-3.11-1-x86_64.pkg.tar.zst"


def run(args, cwd=None, env=None):
    subprocess.run(args, cwd=cwd, env=env, check=True)


def replace(path, original, replacement):
    text = path.read_text()
    if text.count(original) != 1:
        raise RuntimeError(f"Unexpected NetSurf source in {path}: {original}")
    path.write_text(text.replace(original, replacement))


def add_surface(source):
    surface = source / "libnsfb/src/surface"
    shutil.copyfile(Path(__file__).with_name("maios_surface.c"), surface / "maios.c")
    shutil.copyfile(ROOT / "src/linux/maios_display.h", surface / "maios_display.h")
    replace(
        surface / "Makefile",
        "SURFACE_HANDLER_yes := surface.c ram.c",
        "SURFACE_HANDLER_yes := surface.c ram.c maios.c",
    )


def add_resolver(source):
    fetch = source / "netsurf/content/fetchers/curl.c"
    shutil.copyfile(Path(__file__).with_name("maios_resolve.h"), fetch.with_name("maios_resolve.h"))
    shutil.copyfile(ROOT / "src/linux/maios_display.h", fetch.with_name("maios_display.h"))
    replace(fetch, '#include "content/urldb.h"', '#include "content/urldb.h"\n#include "maios_resolve.h"')
    replace(fetch, "struct curl_slist *headers;", "struct curl_slist *resolved;\n\tstruct curl_slist *headers;")
    replace(fetch, "fetch->headers = NULL;",
            "fetch->resolved = NULL;\n\tfetch->headers = NULL;")
    replace(fetch, "SETOPT(CURLOPT_URL, nsurl_access(f->url));", """SETOPT(CURLOPT_URL, nsurl_access(f->url));
	if (f->resolved == NULL) {
		f->resolved = maios_resolve(f->url, lwc_string_data(f->host));
		if (f->resolved == NULL) return CURLE_COULDNT_RESOLVE_HOST;
	}
	SETOPT(CURLOPT_RESOLVE, f->resolved);
	SETOPT(CURLOPT_FORBID_REUSE, 1L);
	SETOPT(CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);""")
    replace(fetch, "fetch_curl_free_postdata(f->postdata);",
            "curl_slist_free_all(f->resolved);\n\tfetch_curl_free_postdata(f->postdata);")
    replace(
        source / "netsurf/frontends/framebuffer/gui.c",
        "/* Set defaults for absent option strings */",
        """nsoption_set_int(max_fetchers, 1);
	nsoption_set_int(max_fetchers_per_host, 1);
	nsoption_set_int(max_cached_fetch_handles, 1);
	nsoption_setnull_charp(ca_bundle, strdup("/apps/netsurf/share/netsurf/ca-bundle.txt"));
	/* Set defaults for absent option strings */""",
    )


def package(source, destdir, output):
    app = destdir / APP.lstrip("/")
    executable = app / "bin/nsfb"
    (app / "bin/netsurf-fb").rename(executable)
    run(["strip", "--strip-unneeded", str(executable)])
    shutil.copyfile("/etc/ssl/certs/ca-certificates.crt", app / "share/netsurf/ca-bundle.txt")
    libraries = app / "lib"
    libraries.mkdir()
    dependencies = subprocess.check_output(["ldd", str(executable)], text=True)
    for line in dependencies.splitlines():
        fields = line.split()
        if len(fields) > 2 and fields[1] == "=>":
            if not fields[2].startswith("/"):
                raise RuntimeError(f"Missing runtime dependency: {line}")
            shutil.copyfile(fields[2], libraries / Path(fields[0]).name)
    loader = Path("/usr/lib/ld-linux-x86-64.so.2")
    if not loader.is_file():
        loader = Path("/lib64/ld-linux-x86-64.so.2")
    shutil.copyfile(loader, libraries / loader.name)
    codecs = libraries / "gconv"
    codecs.mkdir()
    system_codecs = loader.parent.resolve() / "gconv"
    if not system_codecs.is_dir():
        system_codecs = Path("/usr/lib/gconv")
    module_config = (system_codecs / "gconv-modules").read_text()
    modules = {"CP1252", "ISO8859-1", "UTF-16", "UTF-32"}
    entries = [line for line in module_config.splitlines()
               if line.split() and any(module in line.split()[1:] or
                  module + "//" in line.split()[1:] for module in modules)]
    (codecs / "gconv-modules").write_text("\n".join(entries) + "\n")
    for module in sorted(modules):
        shutil.copyfile(system_codecs / f"{module}.so", codecs / f"{module}.so")
    shutil.copyfile(source / "netsurf/COPYING", app / "COPYING")
    (destdir / ".PKGINFO").write_text("pkgname = netsurf-maios\npkgver = 3.11-1\narch = x86_64\n")
    output.parent.mkdir(parents=True, exist_ok=True)
    run(["tar", "--zstd", "-cf", str(output), "-C", str(destdir), ".PKGINFO", "apps"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="Official netsurf-all-3.11.tar.gz")
    parser.add_argument("--output", type=Path, default=ROOT / "build" / ARCHIVE)
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()
    with args.source.open("rb") as source_archive:
        if hashlib.file_digest(source_archive, "sha256").hexdigest() != SOURCE_HASH:
            parser.error("expected the official NetSurf 3.11 source archive")
    with tempfile.TemporaryDirectory(prefix="maios-netsurf-") as temporary:
        work = Path(temporary)
        run(["tar", "-xzf", str(args.source.resolve()), "-C", str(work)])
        source = work / "netsurf-all-3.11"
        add_surface(source)
        replace(source / "libparserutils/Makefile.config",
                "# CFLAGS := $(CFLAGS) -DWITHOUT_ICONV_FILTER",
                "CFLAGS := $(CFLAGS) -DWITHOUT_ICONV_FILTER")
        add_resolver(source)
        replace(source / "netsurf/frontends/framebuffer/gui.c",
                "ret = netsurf_register(&framebuffer_table);",
                'setenv("GCONV_PATH", "/apps/netsurf/lib/gconv", 1);\n'
                "\tret = netsurf_register(&framebuffer_table);")
        replace(source / "netsurf/content/fetchers/file/file.c",
                "PROT_READ, MAP_SHARED, fd, 0", "PROT_READ, MAP_PRIVATE, fd, 0")
        (source / "netsurf/Makefile.config").write_text(
            "LDFLAGS += -Wl,--dynamic-linker=/apps/netsurf/lib/ld-linux-x86-64.so.2\n"
            "LDFLAGS += -Wl,--disable-new-dtags,-rpath,/apps/netsurf/lib\n"
            "NETSURF_USE_JPEGXL := NO\nNETSURF_USE_WEBP := NO\nNETSURF_USE_DUKTAPE := NO\n"
        )
        options = [
            "TARGET=framebuffer",
            "NSFB_SDL_AVAILABLE=no",
            "NSFB_XCB_AVAILABLE=no",
            "NSFB_VNC_AVAILABLE=no",
            "NSFB_WLD_AVAILABLE=no",
            "NETSURF_FRAMEBUFFER_RESOURCES=/apps/netsurf/share/netsurf",
            "WARNFLAGS=-Wall -W -Wno-error",
        ]
        run(["make", "-j", str(args.jobs), *options], cwd=source)
        destdir = work / "package"
        env = dict(os.environ)
        env["PKG_CONFIG_PATH"] = os.pathsep.join(filter(None, [
            str(source / "inst-framebuffer/lib/pkgconfig"), env.get("PKG_CONFIG_PATH"),
        ]))
        run(["make", "install", *options, f"PREFIX={APP}", f"DESTDIR={destdir}"],
            cwd=source / "netsurf", env=env)
        package(source, destdir, args.output.resolve())


if __name__ == "__main__":
    main()
