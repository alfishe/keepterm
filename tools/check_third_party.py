#!/usr/bin/env python3
"""Checks third_party/ against third_party/MANIFEST.toml.

    check_third_party.py [--third-party DIR]  check every entry (DIR: another tree, for tests)
    check_third_party.py --print PATH         print the tree_sha256 of PATH (relative to third_party/)

Every entry's tree_sha256 must match the vendored files as they are now (the algorithm is in
the MANIFEST header), and every directory in third_party/ must have an entry. A vendored file
that was edited, added or removed without its entry being updated fails here. An entry whose
path lies outside third_party/ (test data) is skipped when that path is not in this tree.
Exit code 0 when everything matches, 1 otherwise.
"""
import hashlib
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
THIRD = os.path.join(ROOT, "third_party")
IGNORED = {".DS_Store", "__pycache__"}


def tree_sha256(path):
    lines = []
    for dirpath, dirnames, filenames in os.walk(path):
        dirnames[:] = sorted(d for d in dirnames if d not in IGNORED)
        for name in filenames:
            if name in IGNORED or name.endswith(".pyc"):
                continue
            full = os.path.join(dirpath, name)
            rel = os.path.relpath(full, path).replace(os.sep, "/")
            with open(full, "rb") as f:
                digest = hashlib.sha256(f.read()).hexdigest()
            lines.append(rel.encode("utf-8") + b"\0" + digest.encode("ascii") + b"\n")
    lines.sort()
    return hashlib.sha256(b"".join(lines)).hexdigest()


def entries():
    """(name, path, tree_sha256) per [section]; a plain parser, so no TOML module is needed."""
    out, name, fields = [], None, {}
    with open(os.path.join(THIRD, "MANIFEST.toml"), encoding="utf-8") as f:
        for line in f:
            m = re.match(r"^\[([^\]]+)\]\s*$", line)
            if m:
                if name:
                    out.append((name, fields.get("path"), fields.get("tree_sha256")))
                name, fields = m.group(1), {}
                continue
            m = re.match(r'^(path|tree_sha256)\s*=\s*"([^"]*)"', line)
            if m and name:
                fields[m.group(1)] = m.group(2)
    if name:
        out.append((name, fields.get("path"), fields.get("tree_sha256")))
    return out


def main():
    global THIRD
    if len(sys.argv) == 3 and sys.argv[1] == "--print":
        print(tree_sha256(os.path.join(THIRD, sys.argv[2])))
        return 0
    if len(sys.argv) == 3 and sys.argv[1] == "--third-party":
        THIRD = os.path.abspath(sys.argv[2])
    elif len(sys.argv) != 1:
        print(__doc__.strip())
        return 2
    bad, listed, checked = [], set(), 0
    for name, path, want in entries():
        if not path or not want:
            bad.append("%s: no path or no tree_sha256" % name)
            continue
        full = os.path.normpath(os.path.join(THIRD, path))
        if os.path.dirname(full) == THIRD:
            listed.add(os.path.basename(full))
        if not os.path.isdir(full):
            if path.startswith("../"):
                print("skipped %s: %s is not in this tree" % (name, path))
                continue
            bad.append("%s: %s is missing" % (name, path))
            continue
        got = tree_sha256(full)
        checked += 1
        if got != want:
            bad.append("%s: tree_sha256 is %s, the MANIFEST says %s (a vendored file changed; "
                       "update the entry and its Kept/Added notes)" % (name, got, want))
    for d in sorted(os.listdir(THIRD)):
        if os.path.isdir(os.path.join(THIRD, d)) and d not in IGNORED and d not in listed:
            bad.append("third_party/%s has no MANIFEST.toml entry" % d)
    for b in bad:
        print("FAIL: " + b)
    if bad:
        return 1
    print("ok: %d vendored trees match third_party/MANIFEST.toml" % checked)
    return 0


if __name__ == "__main__":
    sys.exit(main())
