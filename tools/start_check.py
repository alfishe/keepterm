#!/usr/bin/env python3
"""The start gate on Linux: `keepterm --start-check` under a display server of its own.

    start_check.py KEEPTERM --ws x11|wayland [--renderer NAME] [--allow-software-adapter]
                   [--expect-renderer NAME]
    start_check.py --ws x11|wayland --run CMD [ARGS...]

--run runs any command under the server instead (the window tests); its exit code is the
result, 77 (skipped) included. Python 3.6 or newer: the release jobs run it in almalinux 8.

x11 runs an Xvfb; wayland a headless weston, else a headless mutter on a private D-Bus. The
check passes when keepterm reports the first frame on screen on that window system (and, with
--expect-renderer, with that renderer). The servers die with this script (PR_SET_PDEATHSIG) and
everything lives in one folder under $TMPDIR, which is removed at the end; under ctest $TMPDIR
is scratch/t/tmp, which kt_test_sweep removes even after a crash.

Exit codes: 0 pass, 1 fail, 77 skipped (no server for that window system, or no Vulkan driver
for --expect-renderer vulkan). KT_REQUIRE_DISPLAY=x11,wayland (gate hosts, CI) turns a missing
server into a failure, so that a host without one cannot pass by skipping.
"""

import argparse
import ctypes
import glob
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time

SKIP = 77
SIZE = (1280, 800)


def pdeathsig():
    # The server must not outlive this script, whatever kills it.
    try:
        libc = ctypes.CDLL("libc.so.6", use_errno=True)
        libc.prctl(1, signal.SIGKILL)   # PR_SET_PDEATHSIG
    except OSError:
        pass


def start(argv, env, log):
    return subprocess.Popen(argv, env=env, stdout=log, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                            preexec_fn=pdeathsig, start_new_session=True)


def stop(procs):
    for p in reversed(procs):
        if p.poll() is None:
            try:
                os.killpg(p.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
    deadline = time.monotonic() + 5
    for p in reversed(procs):
        try:
            p.wait(timeout=max(0.1, deadline - time.monotonic()))
        except subprocess.TimeoutExpired:
            try:
                os.killpg(p.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            p.wait()


def leftovers(runtime):
    # This user's processes that still run with this run's runtime folder: keepterm's session hosts
    # (they outlive the window by design) and their shells. Linux only, as this tool.
    found = []
    me = os.getuid()
    for d in os.listdir("/proc"):
        if not d.isdigit() or int(d) == os.getpid():
            continue
        try:
            if os.stat("/proc/" + d).st_uid != me:
                continue
            with open("/proc/%s/environ" % d, "rb") as f:
                env = f.read().split(b"\0")
            if ("XDG_RUNTIME_DIR=" + runtime).encode() not in env:
                continue
            with open("/proc/%s/cmdline" % d, "rb") as f:
                cmd = f.read().replace(b"\0", b" ").decode(errors="replace").strip()
            found.append((int(d), cmd))
        except OSError:
            continue
    return found


def end_leftovers(runtime):
    # Ends what leftovers() finds (TERM, then KILL) and returns one line per process.
    found = leftovers(runtime)
    for pid, _ in found:
        try:
            os.kill(pid, signal.SIGTERM)
        except OSError:
            pass
    deadline = time.monotonic() + 3
    while time.monotonic() < deadline and leftovers(runtime):
        time.sleep(0.1)
    for pid, _ in leftovers(runtime):
        try:
            os.kill(pid, signal.SIGKILL)
        except OSError:
            pass
    lines = ["%d %s" % (pid, cmd[:160]) for pid, cmd in found]
    # FUSE mounts under the run's folders (gvfsd-fuse, the document portal): unmounted lazily, else
    # the folders cannot be removed.
    root = os.path.dirname(runtime)
    try:
        with open("/proc/self/mountinfo") as f:
            mounts = [l.split()[4] for l in f]
    except OSError:
        mounts = []
    for m in sorted((m for m in mounts if m == root or m.startswith(root + "/")), reverse=True):
        for tool in ("fusermount3", "fusermount"):
            if shutil.which(tool) and subprocess.call([tool, "-u", "-z", m], stdout=subprocess.DEVNULL,
                                                      stderr=subprocess.DEVNULL) == 0:
                break
        lines.append("mount " + m)
    return lines


def wait_for(path, procs, seconds=20):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if os.path.exists(path):
            return True
        if any(p.poll() is not None for p in procs):
            return False
        time.sleep(0.05)
    return False


def private_bus(env, procs, log):
    # A session bus of this run: without one libdbus autolaunches dbus-launch (X11), which then
    # outlives the run; the user's bus stays out (portals, the user's services). mutter needs one.
    dbus = shutil.which("dbus-daemon")
    if not dbus:
        env["DBUS_SESSION_BUS_ADDRESS"] = "disabled:"   # no bus, and no autolaunch either
        return False
    # No service folders: nothing is activated on it (the portals keepterm asks for the theme
    # started xdg-document-portal and its FUSE mount, which outlived the run); keepterm runs as on
    # a system without portals. mutter owns its names itself.
    conf = os.path.join(env["XDG_RUNTIME_DIR"], "bus.conf")
    with open(conf, "w") as f:
        f.write('<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"\n'
                ' "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">\n'
                '<busconfig><type>session</type><listen>unix:dir=%s</listen><auth>EXTERNAL</auth>'
                '<policy context="default"><allow send_destination="*" eavesdrop="true"/>'
                '<allow eavesdrop="true"/><allow own="*"/></policy></busconfig>\n' % env["XDG_RUNTIME_DIR"])
    bus = subprocess.Popen([dbus, "--config-file=" + conf, "--nofork", "--print-address=1"], env=env,
                           stdout=subprocess.PIPE, stderr=log, stdin=subprocess.DEVNULL, preexec_fn=pdeathsig,
                           start_new_session=True)
    procs.append(bus)
    addr = bus.stdout.readline().decode().strip()
    if not addr:
        env["DBUS_SESSION_BUS_ADDRESS"] = "disabled:"
        return False
    env["DBUS_SESSION_BUS_ADDRESS"] = addr
    return True


def x11_server(root, env, procs, log):
    xvfb = shutil.which("Xvfb")
    if not xvfb:
        return None, "no Xvfb"
    r, w = os.pipe()
    p = subprocess.Popen([xvfb, "-displayfd", str(w), "-screen", "0", "%dx%dx24" % SIZE, "-nolisten", "tcp", "-noreset"],
                         env=env, stdout=log, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, pass_fds=(w,),
                         preexec_fn=pdeathsig, start_new_session=True)
    procs.append(p)
    os.close(w)
    data = b""
    end = time.monotonic() + 20
    while time.monotonic() < end and not data.endswith(b"\n"):
        chunk = os.read(r, 16)
        if not chunk:
            break
        data += chunk
    os.close(r)
    if not data.strip():
        return None, "Xvfb did not start"
    env["DISPLAY"] = ":" + data.decode().strip()
    env.pop("WAYLAND_DISPLAY", None)
    env.pop("WAYLAND_SOCKET", None)
    return "Xvfb " + env["DISPLAY"], None


def wayland_server(root, env, procs, log):
    runtime = env["XDG_RUNTIME_DIR"]   # the private one main() made
    env.pop("DISPLAY", None)
    env.pop("WAYLAND_SOCKET", None)
    name = "kt-wl-%d" % os.getpid()
    sock = os.path.join(runtime, name)
    want = os.environ.get("KT_WL_SERVER", "")   # weston | mutter | gnome-shell; empty: the first found
    weston = shutil.which("weston") if want in ("", "weston") else None
    if weston:
        w = start([weston, "--backend=headless-backend.so", "--socket=" + name, "--idle-time=0",
                   "--width=%d" % SIZE[0], "--height=%d" % SIZE[1]], env, log)
        procs.append(w)
        if wait_for(sock, procs):
            env["WAYLAND_DISPLAY"] = name
            return "weston (headless) " + name, None
        stop([w])   # weston only; the bus stays
        procs.remove(w)
    mutter = shutil.which("gnome-shell" if want == "gnome-shell" else "mutter") if want != "weston" else None
    if mutter and env.get("DBUS_SESSION_BUS_ADDRESS", "disabled:") != "disabled:":   # main()'s private bus
        procs.append(start([mutter, "--headless", "--wayland", "--no-x11", "--virtual-monitor", "%dx%d" % SIZE,
                            "--wayland-display", name], env, log))
        if wait_for(sock, procs):
            env["WAYLAND_DISPLAY"] = name
            return "%s (headless) %s" % (os.path.basename(mutter), name), None
        return None, os.path.basename(mutter) + " did not start"
    return None, "no weston and no mutter"


def vulkan_driver_present():
    for d in ("/usr/share/vulkan/icd.d", "/etc/vulkan/icd.d", "/usr/local/share/vulkan/icd.d"):
        if glob.glob(os.path.join(d, "*.json")):
            return True
    return False


def check(argv_all):
    argv = argv_all
    run = None
    if "--run" in argv:
        i = argv.index("--run")
        argv, run = argv[:i], argv[i + 1:]
        if not run:
            print("--run needs a command")
            return 2
    ap = argparse.ArgumentParser()
    ap.add_argument("keepterm", nargs="?" if run else None)
    ap.add_argument("--ws", choices=("x11", "wayland"), required=True)
    ap.add_argument("--renderer")
    ap.add_argument("--allow-software-adapter", action="store_true")
    ap.add_argument("--expect-renderer")
    a = ap.parse_args(argv)

    required = a.ws in [w.strip() for w in os.environ.get("KT_REQUIRE_DISPLAY", "").split(",")]
    if a.expect_renderer == "vulkan" and not vulkan_driver_present():
        print("skipped: no Vulkan driver (ICD) installed")
        return SKIP

    root = tempfile.mkdtemp(prefix="kt-", dir=os.environ.get("TMPDIR"))
    runtime = os.path.join(root, "r")
    # The owner (pid, start time): a test sweep can end the session hosts of a root whose owner
    # is gone (this script killed before its own sweep).
    try:
        with open("/proc/self/stat") as f:
            st = f.read()
        start_ticks = st[st.rfind(")") + 2:].split()[19]
        with open(os.path.join(root, "owner"), "w") as f:
            f.write("%d %s\n" % (os.getpid(), start_ticks))
    except (OSError, IndexError):
        pass
    procs = []
    log_path = os.path.join(root, "server.log")
    try:
        env = dict(os.environ)
        # The user's config and state stay out: an empty home.
        home = os.path.join(root, "home")
        os.mkdir(home, 0o700)
        env["HOME"] = home
        for v, sub in (("XDG_CONFIG_HOME", ".config"), ("XDG_STATE_HOME", ".local/state"), ("XDG_DATA_HOME", ".local/share"),
                       ("XDG_CACHE_HOME", ".cache")):
            env[v] = os.path.join(home, sub)
        env.pop("KEEPTERM_WS", None)
        # Nothing of the user's session: a runtime folder of its own (keepterm's control and
        # session sockets: the test keepterm handed over to the user's running one and the CLI
        # read its sessions) and no session bus (portals); the Wayland server brings its own bus.
        # Short: sockets live under it (sun_path holds 108 bytes) - keepterm's session sockets too.
        runtime = os.path.join(root, "r")
        os.mkdir(runtime, 0o700)
        # keepterm falls back to /tmp/keepterm-<uid> when its session sockets do not fit: shared
        # with every other run then. Fail instead.
        if len(runtime + "/keepterm/sessions/0123456789abcdef.int.sock") >= 108:
            print("FAIL: the runtime folder %s is too long for keepterm's sockets: set a shorter TMPDIR" % runtime)
            return 1
        env["XDG_RUNTIME_DIR"] = runtime
        for v in ("DBUS_SESSION_BUS_ADDRESS", "KEEPTERM_RUNTIME_DIR", "KEEPTERM_STATE_DIR", "KEEPTERM_PROFILE",
                  "KEEPTERM_CONTROL", "KEEPTERM_PANE"):
            env.pop(v, None)
        with open(log_path, "wb") as log:
            private_bus(env, procs, log)
            server, why = (x11_server if a.ws == "x11" else wayland_server)(root, env, procs, log)
            if not server:
                print("%s: %s" % ("FAIL" if required else "skipped", why))
                return 1 if required else SKIP
            print("server: " + server)
            if run:
                sys.stdout.flush()
                env["KEEPTERM_WS"] = a.ws   # the platform the command opens: this server's
                try:
                    r = subprocess.run(run, env=env, stdin=subprocess.DEVNULL, timeout=600)
                except subprocess.TimeoutExpired:
                    print("FAIL: %s did not end within 600 s" % run[0])
                    return 1
                if r.returncode not in (0, SKIP):
                    with open(log_path, "rb") as f:
                        print("--- server log ---\n" + f.read()[-4000:].decode(errors="replace"))
                return r.returncode
            gpu = a.renderer if a.renderer not in (None, "auto", "software") else None
            if gpu:
                # The renderer's own probe under this server first (keepterm's auto-detection runs
                # it too): a compositor that cannot take this GPU's buffers (a headless mutter and
                # dmabufs it cannot import) is this machine, not keepterm. A skip, unless the GPU
                # is required here.
                pargv = [a.keepterm, "--probe-renderer", gpu] + (["--allow-software-adapter"] if a.allow_software_adapter else [])
                try:
                    pr = subprocess.run(pargv, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, timeout=60)
                    pout = pr.stdout.decode(errors="replace").strip()
                    prc = pr.returncode
                except subprocess.TimeoutExpired:
                    pout, prc = "the probe did not end within 60 s", -1
                if prc != 0:
                    gpu_required = gpu in [w.strip() for w in os.environ.get("KT_TEST_GPU_REQUIRED", "").split(",")]
                    print("%s: the %s probe failed here (exit code %d): %s" % ("FAIL" if gpu_required else "skipped", gpu, prc,
                                                                          pout.splitlines()[-1] if pout else ""))
                    return 1 if gpu_required else SKIP
            argv = [a.keepterm, "--start-check", "--ws", a.ws]
            if a.renderer:
                argv += ["--renderer", a.renderer]
            if a.allow_software_adapter:
                argv.append("--allow-software-adapter")
            try:
                r = subprocess.run(argv, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, timeout=90)
            except subprocess.TimeoutExpired as e:
                sys.stdout.write((e.stdout or b"").decode(errors="replace"))
                sys.stdout.write((e.stderr or b"").decode(errors="replace"))
                print("FAIL: keepterm --start-check did not end within 90 s")
                return 1
        out = r.stdout.decode(errors="replace")
        err = r.stderr.decode(errors="replace")
        sys.stdout.write(out)
        sys.stdout.write(err)
        failures = []
        if r.returncode != 0:
            failures.append("exit code %d" % r.returncode)
        if "start check: ok" not in out:
            failures.append("no 'start check: ok'")
        if ("window system: %s\n" % a.ws) not in out:
            failures.append("not on %s" % a.ws)
        if a.expect_renderer and ("renderer: %s " % a.expect_renderer) not in out:
            failures.append("not rendered by %s" % a.expect_renderer)
        if failures:
            with open(log_path, "rb") as f:
                tail = f.read()[-4000:].decode(errors="replace")
            print("--- server log ---\n" + tail)
            print("FAIL: " + ", ".join(failures))
            return 1
        print("PASS")
        return 0
    finally:
        stop(procs)
        left = end_leftovers(runtime)
        shutil.rmtree(root, ignore_errors=True)
        if left:
            # A finally that returns overrides the result: a leak fails even a passing run.
            for line in left:
                print("left running: " + line)
            print("FAIL: %d process(es) or mount(s) of this run were still there after it (ended now)" % len(left))
            return 1


def main():
    return check(sys.argv[1:])


if __name__ == "__main__":
    sys.exit(main())
