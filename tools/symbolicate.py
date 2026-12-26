#!/usr/bin/env python3
"""Turns the frames of a keepterm crash report into functions, files and lines.

    symbolicate.py REPORT --symbols DIR [--tool llvm-symbolizer|addr2line|atos]

REPORT is a crash-<time>-<pid>.txt from the crashes folder of keepterm's logs. DIR holds the
symbols of that exact build: the release asset keepterm-<os>-<arch>-symbols, unpacked (Linux:
<binary>.debug, macOS: <binary>.dSYM, Windows: <binary>.exe with its .pdb), or a build tree
with unstripped binaries. Every module of the report is matched by its id (GNU build id,
Mach-O UUID, PDB GUID and age): symbols of another build are not used. Frames of other modules
(system libraries) stay as they are.

Prints the report with each resolved frame followed by its functions (inlined ones first) and
"file:line". Exit code 1 when no frame could be resolved.

Tools, the first found: llvm-symbolizer (every platform), else addr2line (ELF) or atos (Mach-O).
Python 3.6 or newer.
"""
import argparse
import os
import re
import shutil
import struct
import subprocess
import sys

FRAME = re.compile(r"^\s+#(\d+)\s+0x([0-9a-f]+)(?:\s+(\S+)\+0x([0-9a-f]+))?\s*$")
MODULE = re.compile(r"^\s+0x([0-9a-f]+)\s+0x[0-9a-f]+-0x[0-9a-f]+\s+(\S+)(?:\s+(\S+\.pdb))?\s+(.+)$")


# --- ids of symbol files -------------------------------------------------------------------

def elf_build_id(path):
    try:
        with open(path, "rb") as f:
            data = f.read()
    except OSError:
        return None
    if data[:4] != b"\x7fELF":
        return None
    is64 = data[4] == 2
    end = "<" if data[5] == 1 else ">"
    if is64:
        shoff, = struct.unpack_from(end + "Q", data, 0x28)
        shentsize, shnum = struct.unpack_from(end + "HH", data, 0x3A)
    else:
        shoff, = struct.unpack_from(end + "I", data, 0x20)
        shentsize, shnum = struct.unpack_from(end + "HH", data, 0x2E)
    for i in range(shnum):
        o = shoff + i * shentsize
        if is64:
            sh_type, = struct.unpack_from(end + "I", data, o + 4)
            off, size = struct.unpack_from(end + "QQ", data, o + 0x18)
        else:
            sh_type, = struct.unpack_from(end + "I", data, o + 4)
            off, size = struct.unpack_from(end + "II", data, o + 0x10)
        if sh_type != 7:   # SHT_NOTE
            continue
        p = off
        while p + 12 <= off + size:
            namesz, descsz, ntype = struct.unpack_from(end + "III", data, p)
            name = data[p + 12:p + 12 + namesz]
            desc_at = p + 12 + ((namesz + 3) & ~3)
            if ntype == 3 and name.rstrip(b"\0") == b"GNU":
                return data[desc_at:desc_at + descsz].hex()
            p = desc_at + ((descsz + 3) & ~3)
    return None


def macho_uuid(path):
    try:
        with open(path, "rb") as f:
            data = f.read()
    except OSError:
        return None
    magic, = struct.unpack_from("<I", data, 0) if len(data) >= 4 else (0,)
    if magic == 0xFEEDFACF:
        ncmds, = struct.unpack_from("<I", data, 16)
        p = 32
        for _ in range(ncmds):
            cmd, size = struct.unpack_from("<II", data, p)
            if cmd == 0x1B:   # LC_UUID
                return data[p + 8:p + 24].hex()
            p += size
    elif magic in (0xBEBAFECA, 0xCAFEBABE):   # fat: the ids of every slice
        n, = struct.unpack_from(">I", data, 4)
        ids = []
        for i in range(n):
            off, = struct.unpack_from(">I", data, 8 + i * 20 + 8)
            sub = data[off:]
            if struct.unpack_from("<I", sub, 0)[0] == 0xFEEDFACF:
                ncmds, = struct.unpack_from("<I", sub, 16)
                p = 32
                for _ in range(ncmds):
                    cmd, size = struct.unpack_from("<II", sub, p)
                    if cmd == 0x1B:
                        ids.append(sub[p + 8:p + 24].hex())
                    p += size
        return ids
    return None


def pe_info(path):
    """(pdb key, image base) of a PE image: the key as in the report (GUID, age)."""
    try:
        with open(path, "rb") as f:
            data = f.read()
    except OSError:
        return None, None
    if data[:2] != b"MZ":
        return None, None
    pe, = struct.unpack_from("<I", data, 0x3C)
    if data[pe:pe + 4] != b"PE\0\0":
        return None, None
    nsect, = struct.unpack_from("<H", data, pe + 6)
    optsize, = struct.unpack_from("<H", data, pe + 20)
    opt = pe + 24
    magic, = struct.unpack_from("<H", data, opt)
    if magic == 0x20B:
        base, = struct.unpack_from("<Q", data, opt + 24)
        dd = opt + 112
    else:
        base, = struct.unpack_from("<I", data, opt + 28)
        dd = opt + 96
    dbg_rva, dbg_size = struct.unpack_from("<II", data, dd + 6 * 8)
    sects = []
    for i in range(nsect):
        s = opt + optsize + i * 40
        vsize, va, rawsize, raw = struct.unpack_from("<IIII", data, s + 8)
        sects.append((va, max(vsize, rawsize), raw))

    def at(rva):
        for va, size, raw in sects:
            if va <= rva < va + size:
                return raw + rva - va
        return None

    o = at(dbg_rva) if dbg_rva else None
    if o is None:
        return None, base
    for i in range(dbg_size // 28):
        typ, = struct.unpack_from("<I", data, o + i * 28 + 12)
        if typ != 2:   # CODEVIEW
            continue
        raw, = struct.unpack_from("<I", data, o + i * 28 + 24)
        if data[raw:raw + 4] != b"RSDS":
            continue
        g = data[raw + 4:raw + 20]
        age, = struct.unpack_from("<I", data, raw + 20)
        key = bytes([g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6]]).hex() + g[8:16].hex() + "%x" % age
        return key, base
    return None, base


def index_symbols(root):
    """id -> (path, kind, extra): every symbol file under root."""
    found = {}
    for d, dirs, files in os.walk(root):
        for f in files:
            p = os.path.join(d, f)
            bid = elf_build_id(p)
            if bid:
                found.setdefault(bid, (p, "elf", None))
                continue
            u = macho_uuid(p)
            if u:
                for one in (u if isinstance(u, list) else [u]):
                    # A dSYM's DWARF file is better than the binary.
                    if one not in found or ".dSYM" in p:
                        found[one] = (p, "macho", None)
                continue
            if f.lower().endswith((".exe", ".dll")):
                key, base = pe_info(p)
                if key:
                    found.setdefault(key, (p, "pe", base))
    return found


# --- symbolizers ---------------------------------------------------------------------------

def run_tool(argv):
    try:
        return subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, universal_newlines=True,
                              timeout=120).stdout
    except (OSError, subprocess.TimeoutExpired):
        return ""


def macho_text_vmaddr(path):
    try:
        with open(path, "rb") as f:
            data = f.read(65536)
    except OSError:
        return 0x100000000
    if struct.unpack_from("<I", data, 0)[0] != 0xFEEDFACF:
        return 0x100000000
    ncmds, = struct.unpack_from("<I", data, 16)
    p = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, p)
        if cmd == 0x19 and data[p + 8:p + 24].rstrip(b"\0") == b"__TEXT":
            return struct.unpack_from("<Q", data, p + 24)[0]
        p += size
    return 0x100000000


def symbolize(tool, path, kind, extra, base, frames):
    """frames: [(pc, offset)] -> [[lines]] per frame."""
    if kind == "elf":
        addrs = ["0x%x" % off for _, off in frames]
    elif kind == "macho":
        vm = macho_text_vmaddr(path)
        addrs = ["0x%x" % (vm + off) for _, off in frames]
    else:
        addrs = ["0x%x" % (extra + off) for _, off in frames]
    if tool == "atos":
        vm = macho_text_vmaddr(path)
        out = run_tool(["atos", "-i", "-o", path, "-l", "0x%x" % vm] + addrs)
        blocks, cur = [], []
        # atos -i: the inlined frames of one address, then an empty line.
        for line in out.splitlines():
            if not line.strip():
                if cur:
                    blocks.append(cur)
                    cur = []
                continue
            cur.append(line.strip())
        if cur:
            blocks.append(cur)
        if len(blocks) != len(addrs):   # older atos without -i blocks: one line each
            blocks = [[l.strip()] for l in out.splitlines() if l.strip()]
        return blocks
    if tool == "addr2line":
        out = run_tool(["addr2line", "-C", "-f", "-i", "-p", "-a", "-e", path] + addrs)
        blocks = []
        for line in out.splitlines():
            if re.match(r"^0x[0-9a-f]+: ", line):
                blocks.append([line.split(": ", 1)[1]])
            elif blocks and line.strip().startswith("(inlined by)"):
                blocks[-1].append(line.strip()[len("(inlined by) "):])
        return blocks
    out = run_tool([tool, "--obj=" + path, "--inlines", "--demangle", "--output-style=GNU", "-p"] + addrs)
    blocks = []
    for line in out.splitlines():
        if not line.strip():
            continue
        if line.startswith(" (inlined by) ") and blocks:
            blocks[-1].append(line.strip()[len("(inlined by) "):])
        else:
            blocks.append([line.strip()])
    return blocks


def elf_symbol_table(path):
    """[(address, name)] of the functions in an ELF symbol table, sorted (nm)."""
    if not shutil.which("nm"):
        return []
    out = run_tool(["nm", "-C", "--defined-only", path])
    syms = []
    for line in out.splitlines():
        parts = line.split(" ", 2)
        if len(parts) == 3 and parts[1] in ("T", "t", "W", "w"):
            try:
                syms.append((int(parts[0], 16), parts[2]))
            except ValueError:
                pass
    syms.sort()
    return syms


def nearest(syms, addr):
    lo, hi = 0, len(syms) - 1
    best = None
    while lo <= hi:
        mid = (lo + hi) // 2
        if syms[mid][0] <= addr:
            best = syms[mid]
            lo = mid + 1
        else:
            hi = mid - 1
    return best


def pick_tool(want, kinds):
    if want:
        return want if shutil.which(want) else None
    for t in ("llvm-symbolizer",):
        if shutil.which(t):
            return t
    if "macho" in kinds and shutil.which("atos"):
        return "atos"
    if "elf" in kinds and shutil.which("addr2line"):
        return "addr2line"
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("report")
    ap.add_argument("--symbols", required=True, help="folder with the symbols of the build")
    ap.add_argument("--tool", help="llvm-symbolizer, addr2line or atos")
    a = ap.parse_args()
    with open(a.report, errors="replace") as f:
        lines = f.read().splitlines()

    modules = {}   # basename -> (base, id, path)
    section = None
    for line in lines:
        if line in ("stack:", "modules:", "registers:"):
            section = line[:-1]
            continue
        if section == "modules":
            m = MODULE.match(line)
            if m:
                base, mid, _pdb, path = int(m.group(1), 16), m.group(2), m.group(3), m.group(4).strip()
                modules.setdefault(os.path.basename(path.replace("\\", "/")), (base, mid, path))
    syms = index_symbols(a.symbols)

    # Frames per module that has matching symbols.
    want = {}
    for i, line in enumerate(lines):
        m = FRAME.match(line)
        if not m or not m.group(3):
            continue
        name = m.group(3)
        mod = modules.get(name)
        if not mod or mod[1] not in syms:
            continue
        want.setdefault(name, []).append((i, int(m.group(2), 16), int(m.group(4), 16)))
    kinds = {syms[modules[n][1]][1] for n in want}
    tool = pick_tool(a.tool, kinds)
    if want and not tool:
        print("symbolicate: no llvm-symbolizer, addr2line or atos found", file=sys.stderr)
        return 2
    extra_lines = {}
    for name, frames in want.items():
        base, mid, _ = modules[name]
        path, kind, extra = syms[mid]
        use = tool
        if kind != "macho" and use == "atos":
            continue
        if kind != "elf" and use == "addr2line":
            continue
        blocks = symbolize(use, path, kind, extra, base, [(pc, off) for _, pc, off in frames])
        table = None
        blocks = list(blocks) + [[]] * max(0, len(frames) - len(blocks))
        for (idx, _, off), block in zip(frames, blocks):
            good = [b for b in block if b and not b.startswith("??")]
            if not good and kind == "elf":
                # No line tables (a build without -g): the function from the symbol table.
                if table is None:
                    table = elf_symbol_table(path)
                hit = nearest(table, off)
                if hit:
                    good = ["%s+0x%x (symbol table)" % (hit[1], off - hit[0])]
            if good:
                extra_lines[idx] = good
    # keepterm's own modules in the stack without symbols of this build (system libraries never
    # come with them).
    in_stack = {FRAME.match(l).group(3) for l in lines if FRAME.match(l) and FRAME.match(l).group(3)}
    unmatched = sorted(n for n, (b, mid, p) in modules.items()
                       if mid not in syms and n in in_stack and n.lower().startswith("keepterm"))
    for i, line in enumerate(lines):
        print(line)
        for e in extra_lines.get(i, []):
            print("        " + e)
    if unmatched:
        print("\nsymbolicate: no symbols of this build for: " + ", ".join(unmatched), file=sys.stderr)
    if not extra_lines:
        print("symbolicate: no frame could be resolved", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
