#!/usr/bin/env python3
"""Fails when a Linux build compiled against a system header that is not the C library's.

    check_header_deps.py BUILD_DIR [NINJA]

keepterm builds against vendored headers only (third_party/: X11, Wayland, xkbcommon, Vulkan,
FreeType, ...) and opens the libraries at run time. A vendored tree that lacks a header one of
its headers includes still builds on a machine with that library's -dev package, because the
compiler takes the system copy; the release build in a clean container then fails. keepterm
0.4.2's first release build failed that way (xkbcommon.h includes xkbcommon-compat.h, which was
not vendored), after every test host had built it.

The check reads the build's dependency information (`ninja -t deps`, else the compilers' .d
files) and fails on any header under /usr/include or /usr/local/include that is neither the C
library's, the kernel's nor the compiler's: every subdirectory except those of glibc, the kernel
and libstdc++ (X11/, xkbcommon/, fontconfig/, freetype2/, ...), and every top-level file named
like a vendored header (wayland-*.h, zstd.h, ...). A build without dependency information fails
too: a check that saw nothing proved nothing. Exit code 0 when clean, 1 otherwise.
"""
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
THIRD = os.path.join(ROOT, "third_party")
SYSTEM_ROOTS = ("/usr/include/", "/usr/local/include/")
# Subdirectories of /usr/include that belong to glibc, the Linux kernel headers or libstdc++.
LIBC_DIRS = {
    "c++", "linux", "asm", "asm-generic", "sys", "bits", "gnu", "arpa", "net", "netinet",
    "netpacket", "netash", "netatalk", "netax25", "neteconet", "netipx", "netiucv", "netrom",
    "netrose", "nfs", "protocols", "rpc", "rpcsvc", "scsi", "mtd", "sound", "video", "misc",
    "drm", "rdma", "xen", "finclude",
}
MULTIARCH = re.compile(r"^[a-z0-9_]+-(linux|redhat-linux|pc-linux)(-[a-z0-9_]+)*$")


def vendored_names():
    """Top-level header names and name prefixes of the vendored include trees."""
    names, prefixes = set(), set()
    for entry in os.listdir(THIRD):
        base = os.path.join(THIRD, entry)
        if not os.path.isdir(base):
            continue
        for sub in ("include", "generated", "lib", "src", ""):
            root = os.path.join(base, sub) if sub else base
            if not os.path.isdir(root):
                continue
            for name in os.listdir(root):
                if name.endswith((".h", ".hpp")) and os.path.isfile(os.path.join(root, name)):
                    names.add(name)
                    if "-" in name:
                        prefixes.add(name.split("-", 1)[0] + "-")
    return names, prefixes


def deps_ninja(build, ninja):
    out = subprocess.run([ninja, "-C", build, "-t", "deps"], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                         universal_newlines=True, check=True).stdout
    target = None
    for line in out.splitlines():
        if not line.strip():
            continue
        if not line.startswith((" ", "\t")):
            target = line.split(":", 1)[0]
        else:
            yield target, line.strip()


def deps_make(build):
    for dirpath, _, filenames in os.walk(build):
        for name in filenames:
            if not name.endswith(".d"):
                continue
            with open(os.path.join(dirpath, name), encoding="utf-8", errors="replace") as f:
                text = f.read().replace("\\\n", " ")
            for rule in text.splitlines():
                if ":" not in rule:
                    continue
                target, _, rest = rule.partition(": ")
                for dep in rest.split():
                    yield target, dep


def offending(path, names, prefixes):
    for root in SYSTEM_ROOTS:
        if path.startswith(root):
            rel = path[len(root):]
            break
    else:
        return False   # the compiler's own headers (/usr/lib/gcc, clang's resource dir)
    first, _, rest = rel.partition("/")
    if rest:
        return first not in LIBC_DIRS and not MULTIARCH.match(first)
    return rel in names or any(rel.startswith(p) for p in prefixes)


def main():
    if len(sys.argv) not in (2, 3):
        print(__doc__.strip())
        return 2
    build = os.path.abspath(sys.argv[1])
    ninja = sys.argv[2] if len(sys.argv) == 3 else "ninja"
    names, prefixes = vendored_names()
    if os.path.isfile(os.path.join(build, "build.ninja")):
        deps = deps_ninja(build, ninja)
    else:
        deps = deps_make(build)
    targets, system, bad = set(), set(), {}
    for target, dep in deps:
        targets.add(target)
        path = os.path.normpath(dep if os.path.isabs(dep) else os.path.join(build, dep))
        if path.startswith((ROOT + os.sep, build + os.sep)):
            continue
        system.add(path)
        if offending(path, names, prefixes):
            bad.setdefault(path, set()).add(target)
    if not targets:
        print("FAIL: no dependency information in %s (build it first)" % build)
        return 1
    for path, users in sorted(bad.items()):
        for target in sorted(users):
            print("FAIL: %s used %s" % (target, path))
    if bad:
        print("Vendor the header into third_party/ (or open the library at run time without its "
              "header). An object built before the header was vendored keeps the system copy: "
              "delete the objects above and build again.")
        return 1
    print("ok: %d objects, %d system headers, all from the C library, the kernel and the compiler"
          % (len(targets), len(system)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
