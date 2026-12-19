#!/usr/bin/env python3
"""
Audit MacPorts runtime .dylib/.so closure for Mach-O minos versions exceeding
the requested MACOSX_DEPLOYMENT_TARGET, and print the deduplicated list of
MacPorts port names that need to be rebuilt from source (`port upgrade --force -s`).
"""
import glob
import os
import re
import subprocess
import sys


def parse_ver(s):
    parts = [int(x) for x in s.split(".")]
    while len(parts) < 2:
        parts.append(0)
    return tuple(parts[:2])


def otool_deps(path, prefix):
    try:
        out = subprocess.check_output(
            ["/usr/bin/otool", "-L", path], text=True, stderr=subprocess.DEVNULL
        )
    except Exception:
        return []
    res = []
    for line in out.splitlines()[1:]:
        m = re.match(r"^\s+(.+?)\s+\(compatibility version", line)
        if m and m.group(1).startswith(prefix + "/"):
            res.append(m.group(1))
    return res


def otool_minos(path):
    try:
        out = subprocess.check_output(
            ["/usr/bin/otool", "-l", path], text=True, stderr=subprocess.DEVNULL
        )
    except Exception:
        return None
    m = re.search(r"cmd LC_BUILD_VERSION.*?minos\s+([0-9.]+)", out, re.S)
    if m:
        return m.group(1)
    m = re.search(r"cmd LC_VERSION_MIN_MACOSX.*?version\s+([0-9.]+)", out, re.S)
    if m:
        return m.group(1)
    return None


def main():
    if len(sys.argv) < 2:
        sys.stderr.write("Usage: audit_macports_minos.py <target_macos_ver> [prefix]\n")
        sys.exit(2)

    target_str = sys.argv[1]
    target = parse_ver(target_str)
    prefix = sys.argv[2] if len(sys.argv) > 2 else "/opt/local"

    root_patterns = [
        f"{prefix}/lib/libgtk-3*.dylib",
        f"{prefix}/lib/libgtkmacintegration-gtk3*.dylib",
        f"{prefix}/lib/librsvg-2*.dylib",
        f"{prefix}/lib/liblcms2*.dylib",
        f"{prefix}/lib/libexiv2*.dylib",
        f"{prefix}/lib/liblensfun*.dylib",
        f"{prefix}/lib/libpugixml*.dylib",
        f"{prefix}/lib/libjson-glib-1.0*.dylib",
        f"{prefix}/lib/libraw*.dylib",
        f"{prefix}/lib/libomp/libomp.dylib",
        f"{prefix}/lib/libOpenEXR*.dylib",
        f"{prefix}/lib/libImath*.dylib",
        f"{prefix}/lib/libpotrace*.dylib",
        f"{prefix}/lib/libjpeg*.dylib",
        f"{prefix}/lib/libpng16*.dylib",
        f"{prefix}/lib/libtiff*.dylib",
        f"{prefix}/lib/libwebp*.dylib",
        f"{prefix}/lib/libarchive*.dylib",
        f"{prefix}/lib/libsqlite3*.dylib",
        f"{prefix}/lib/libcurl*.dylib",
        f"{prefix}/lib/libicu*.dylib",
        f"{prefix}/lib/gtk-3.0/**/*.so",
        f"{prefix}/lib/gdk-pixbuf-2.0/**/*.so",
        f"{prefix}/lib/gio/modules/*.so",
    ]

    roots = []
    for pat in root_patterns:
        roots.extend(glob.glob(pat, recursive=True))

    seen = set()
    queue = []
    for r in roots:
        if os.path.exists(r):
            rp = os.path.realpath(r)
            if rp not in seen:
                seen.add(rp)
                queue.append(rp)

    while queue:
        cur = queue.pop(0)
        for d in otool_deps(cur, prefix):
            rp = os.path.realpath(d)
            if os.path.exists(rp) and rp not in seen:
                seen.add(rp)
                queue.append(rp)

    bad_libs = []
    for p in sorted(seen):
        mv = otool_minos(p)
        if mv and parse_ver(mv) > target:
            bad_libs.append((p, mv))

    ports = set()
    for p, mv in bad_libs:
        sys.stderr.write(f"  [audit] exceeds {target_str}: {p} (minos={mv})\n")
        try:
            # Do NOT pass -q: quiet mode strips "is provided by:" in MacPorts.
            out = subprocess.check_output(
                [f"{prefix}/bin/port", "provides", p],
                text=True,
                stderr=subprocess.DEVNULL,
            )
            matched = False
            for line in out.splitlines():
                if "is provided by:" in line:
                    ports.add(line.split("is provided by:")[-1].strip())
                    matched = True
            if not matched:
                for line in out.splitlines():
                    tok = line.strip()
                    if tok and " " not in tok:
                        ports.add(tok)
        except Exception as e:
            sys.stderr.write(f"  [audit] port provides failed for {p}: {e}\n")

    # Never rebuild massive build-only compilers/interpreters
    ports -= {"rust", "cargo", "cmake", "python311", "python312", "python313", "python314", "perl5.34", "perl5.36"}
    if bad_libs and not ports:
        sys.stderr.write(f"ERROR: Found {len(bad_libs)} dylibs exceeding {target_str} but failed to resolve owning ports!\n")
        sys.exit(1)
    print(" ".join(sorted(ports)))


if __name__ == "__main__":
    main()
