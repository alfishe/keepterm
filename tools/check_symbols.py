#!/usr/bin/env python3
"""The symbols package of a release belongs to its binaries: a crash of the packaged keepterm
writes a report, and tools/symbolicate.py turns its frames into keepterm's functions with the
symbols package.

    check_symbols.py KEEPTERM SYMBOLS_DIR

KEEPTERM: the keepterm binary as unpacked from the package (stripped). SYMBOLS_DIR: the
unpacked keepterm-<os>-<arch>-symbols. cmake/VerifyPackage.cmake runs it with SYMBOLS=.

Linux, macOS: keepterm --pty-run is ended with SIGSEGV from outside (no core dump); a copy in the
temporary folder crashes, the same build: apport records crashes of packaged binaries such as an
installed /usr/bin/keepterm and would offer to send this one, and macOS shows its "quit
unexpectedly" dialog for a binary inside an app bundle such as an installed keepterm.app (a
Report there finds nothing: this crash's .ips is removed). Its report must name pty_run and main
once symbolicated. Windows: a thread started at an unmapped address
crashes keepterm (report and minidump in its state folder's logs), and the entry point of the
packaged image resolves through the PDB of the symbols package (the image must be the same).
Exit code 0 when all holds. Python 3.6 or newer.
"""
import glob
import hashlib
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
WIN = sys.platform == "win32"
sys.path.insert(0, HERE)
import symbolicate  # noqa: E402


def no_core():
    try:
        import resource
        resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    except (ImportError, ValueError, OSError):
        pass


def remove_os_report(pid, since):
    # macOS: ReportCrash writes ~/Library/Logs/DiagnosticReports/<name>-<time>.ips for the crash
    # (within a minute); this one's goes.
    if sys.platform != "darwin":
        return
    d = os.path.expanduser("~/Library/Logs/DiagnosticReports")
    deadline = time.time() + 30
    while time.time() < deadline:
        for f in glob.glob(os.path.join(d, "*.ips")):
            try:
                if os.path.getmtime(f) < since - 5:
                    continue
                with open(f, errors="replace") as h:
                    m = re.search(r'"pid" : (\d+)', h.read(200000))
            except OSError:
                continue
            if m and int(m.group(1)) == pid:
                os.remove(f)
                return
        time.sleep(1)


class Output:
    """Reads a process's stdout on a thread (pipes have no select on Windows): wait() for a
    marker, text() for everything once it ended."""
    def __init__(self, p):
        import threading
        self.p, self.buf, self.cond = p, b"", threading.Condition()
        self.t = threading.Thread(target=self._read, daemon=True)
        self.t.start()

    def _read(self):
        while True:
            chunk = self.p.stdout.read1(4096) if hasattr(self.p.stdout, "read1") else self.p.stdout.read(1)
            with self.cond:
                if not chunk:
                    self.cond.notify_all()
                    return
                self.buf += chunk
                self.cond.notify_all()

    def wait(self, marker, timeout):
        end = time.time() + timeout
        with self.cond:
            while marker not in self.buf and self.t.is_alive() and time.time() < end:
                self.cond.wait(0.2)
            return marker in self.buf

    def text(self, timeout=60):
        self.t.join(timeout)
        return self.buf.decode(errors="replace")


def crash(keepterm, state):
    env = dict(os.environ, KEEPTERM_STATE_DIR=state, KEEPTERM_RUNTIME_DIR=os.path.join(state, "run"))
    # The crash comes when the program's marker arrives through the PTY: keepterm runs and its
    # crash handler is in (a fixed wait raced a slow start under load: no report then).
    sleeper = [sys.executable, "-c", "import time; print('kt-crash-ready', flush=True); time.sleep(60)"]
    started = time.time()
    p = subprocess.Popen([keepterm, "--pty-run"] + sleeper, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, preexec_fn=None if WIN else no_core)
    o = Output(p)
    if not o.wait(b"kt-crash-ready", 120):
        p.kill()
        p.wait()
        return -1, "its program did not start within 120 s:\n" + o.text(), []
    if WIN:
        import ctypes
        from ctypes import wintypes
        k = ctypes.WinDLL("kernel32", use_last_error=True)
        k.OpenProcess.restype = wintypes.HANDLE
        k.CreateRemoteThread.restype = wintypes.HANDLE
        k.CreateRemoteThread.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p,
                                         ctypes.c_void_p, wintypes.DWORD, ctypes.c_void_p]
        h = k.OpenProcess(0x1FFFFF, False, p.pid)
        t = k.CreateRemoteThread(h, None, 0, ctypes.c_void_p(0x10), None, 0, None) if h else None
        if t:
            k.CloseHandle(t)
        if h:
            k.CloseHandle(h)
    else:
        os.kill(p.pid, signal.SIGSEGV)
    try:
        p.wait(timeout=60)
    except subprocess.TimeoutExpired:
        p.kill()
        p.wait()
    out = o.text()
    remove_os_report(p.pid, started)
    return p.returncode, out, glob.glob(os.path.join(state, "logs", "crashes", "crash-*"))


def main():
    keepterm, symbols = sys.argv[1], sys.argv[2]
    failures = []
    root = tempfile.mkdtemp(prefix="kt-sym-", dir=os.environ.get("TMPDIR"))
    try:
        target = keepterm
        if not WIN:
            # Never the installed binary itself: the OS would offer the user to report this crash.
            target = os.path.join(root, os.path.basename(keepterm))
            shutil.copy2(keepterm, target)
            if ".app/" in os.path.realpath(target):
                failures.append("the temporary folder %s is inside an app bundle" % root)
        rc, out, files = crash(target, os.path.join(root, "state"))
        reports = [f for f in files if f.endswith(".txt")]
        if len(reports) != 1:
            failures.append("the crashed keepterm (exit code %d) left %d reports:\n%s" % (rc, len(reports), out[-3000:]))
        elif WIN:
            if not [f for f in files if f.endswith(".dmp") and os.path.getsize(f) > 0]:
                failures.append("no minidump beside the report")
            # The PDB of the symbols package must be the packaged image's.
            exe = os.path.join(symbols, os.path.basename(keepterm))
            if not os.path.exists(exe):
                failures.append("%s is not in the symbols package" % os.path.basename(keepterm))
            else:
                def digest(p):
                    with open(p, "rb") as f:
                        return hashlib.sha256(f.read()).hexdigest()
                if digest(exe) != digest(keepterm):
                    failures.append("the symbols package's %s is not the packaged one" % os.path.basename(exe))
                key, base = symbolicate.pe_info(exe)
                with open(reports[0], errors="replace") as f:
                    text = f.read()
                if not key or key not in text:
                    failures.append("the report's PDB id of %s is not the symbols package's (%s)" % (os.path.basename(exe), key))
                tool = shutil.which("llvm-symbolizer")
                if not tool:
                    failures.append("no llvm-symbolizer to check the PDB")
                else:
                    with open(exe, "rb") as f:
                        data = f.read()
                    pe = int.from_bytes(data[0x3C:0x40], "little")
                    entry = int.from_bytes(data[pe + 24 + 16:pe + 24 + 20], "little")
                    r = subprocess.run([tool, "--obj=" + exe, "0x%x" % (base + entry)], stdout=subprocess.PIPE,
                                       stderr=subprocess.STDOUT, universal_newlines=True, timeout=120)
                    first = r.stdout.strip().splitlines()[0] if r.stdout.strip() else "??"
                    if first.startswith("??"):
                        failures.append("the entry point of %s does not resolve through its PDB:\n%s" % (exe, r.stdout))
                    else:
                        print("entry point: " + first)
        else:
            with open(reports[0], errors="replace") as f:
                m = re.search(r"^executable: (.+)$", f.read(), re.M)
            crashed = m.group(1).strip() if m else ""
            if not crashed:
                failures.append("the report names no executable")
            elif os.path.realpath(crashed) == os.path.realpath(keepterm):
                failures.append("the given keepterm crashed itself (%s), not a copy: the OS offers the user to report it"
                                % crashed)
            r = subprocess.run([sys.executable, "-B", os.path.join(HERE, "symbolicate.py"), reports[0], "--symbols", symbols],
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True, timeout=300)
            frames = r.stdout.split("\nstack:\n", 1)[-1].split("\nmodules:\n", 1)[0]
            print(frames)
            for fn in ("pty_run", "main"):
                if not re.search(r"\b" + fn + r"\b", frames):
                    failures.append("the symbolicated report does not name %s (exit code %d):\n%s" % (fn, r.returncode, r.stdout[-4000:]))
    finally:
        shutil.rmtree(root, ignore_errors=True)
    for f in failures:
        print("FAIL: " + f)
    if not failures:
        print("symbols: ok")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
