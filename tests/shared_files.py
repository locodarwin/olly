#!/usr/bin/env python3
"""Saving a file shared between users, tested with real, separate user IDs.

Run with:  make test          (or: python3 tests/shared_files.py ./olly)

The UIDs come from a private user namespace on a private tmpfs, so no privileges
are needed and nothing outside is touched. Where namespaces aren't available,
the checks are skipped, unless OLLY_REQUIRE_NAMESPACES is set, as it is in CI, so
that they can't quietly stop running there.
"""

import os
import shutil
import stat
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pty_harness import run

ROOT = "/mnt/olly"
ALICE, BOB, BOB_GROUP, TEAM, OUTSIDERS = 1000, 1001, 1001, 2000, 3000
SAVE = "\x13"
WAIT = 0.3
FAILURES = 0


def check(label, got, want):
    global FAILURES
    if got == want:
        print("  pass  %s" % label)
    else:
        FAILURES += 1
        print("  FAIL  %s\n          want: %r\n          got:  %r" % (label, want, got))


def owner(path):
    st = os.stat(path)
    return (st.st_uid, st.st_gid, stat.S_IMODE(st.st_mode))


def read(path):
    with open(path) as fh:
        return fh.read()


def make(path, uid, gid, mode):
    with open(path, "w") as fh:
        fh.write("data\n")
    os.chown(path, uid, gid)
    os.chmod(path, mode)
    return path


def scenarios(olly_source):
    subprocess.run(["mount", "-t", "tmpfs", "tmpfs", "/mnt"], check=True)
    os.chmod("/mnt", 0o755)
    os.makedirs(ROOT)
    os.chmod(ROOT, 0o755)
    olly = os.path.join(ROOT, "olly")
    shutil.copy(olly_source, olly)
    os.chmod(olly, 0o755)

    home = os.path.join(ROOT, "bob")
    os.makedirs(home, mode=0o700)
    os.chown(home, BOB, BOB_GROUP)
    env = {"HOME": home, "XDG_STATE_HOME": os.path.join(home, "state")}
    # Under a sanitizer, reports must go somewhere the other user can write.
    san_logs = None
    if "ASAN_OPTIONS" in os.environ:
        san_logs = os.path.join(ROOT, "sanitizer")
        os.makedirs(san_logs)
        os.chmod(san_logs, 0o1777)
        env["ASAN_OPTIONS"] = "detect_leaks=0:log_path=%s/asan" % san_logs
        env["UBSAN_OPTIONS"] = "print_stacktrace=1:log_path=%s/ubsan" % san_logs
    bob = ["/usr/bin/setpriv", "--reuid=%d" % BOB, "--regid=%d" % BOB_GROUP,
           "--groups=%d" % TEAM, olly]

    shared = os.path.join(ROOT, "shared")
    os.makedirs(shared)
    os.chown(shared, ALICE, TEAM)
    os.chmod(shared, 0o775)

    print("a teammate's group-writable file")
    p = make(os.path.join(shared, "team.txt"), ALICE, TEAM, 0o660)
    ino = os.stat(p).st_ino
    out = run(bob + [p], ["X", SAVE, WAIT], env=env)
    check("the edit is saved", read(p), "Xdata\n")
    check("owner, group and mode are unchanged", owner(p), (ALICE, TEAM, 0o660))
    check("it stays the same file", os.stat(p).st_ino, ino)
    check("the in-place write is reported", b"in place" in out, True)

    print("someone else's file we may not write, in a directory we may")
    p = make(os.path.join(shared, "alice.txt"), ALICE, TEAM, 0o644)
    out = run(bob + [p], ["X", SAVE, WAIT, "\x1b", WAIT], env=env)
    check("the file is not replaced", read(p), "data\n")
    check("owner, group and mode are unchanged", owner(p), (ALICE, TEAM, 0o644))
    check("the refusal says why", b"Permission denied" in out, True)
    copy = os.path.join(home, "mine.txt")
    run(bob + [p], ["X", SAVE, WAIT, copy, "\r", WAIT], env=env)
    check("the work can be saved elsewhere", read(copy), "Xdata\n")
    check("while the original stays as it was", read(p), "data\n")

    print("a group-writable file in a sticky directory")
    sticky = os.path.join(ROOT, "sticky")
    os.makedirs(sticky)
    os.chown(sticky, ALICE, TEAM)
    os.chmod(sticky, 0o1775)
    p = make(os.path.join(sticky, "team.txt"), ALICE, TEAM, 0o660)
    run(bob + [p], ["X", SAVE, WAIT], env=env)
    check("the edit is saved", read(p), "Xdata\n")
    check("owner, group and mode are unchanged", owner(p), (ALICE, TEAM, 0o660))

    print("our own file, in a group we belong to")
    p = make(os.path.join(shared, "own.txt"), BOB, TEAM, 0o640)
    ino = os.stat(p).st_ino
    out = run(bob + [p], ["X", SAVE, WAIT], env=env)
    check("the edit is saved", read(p), "Xdata\n")
    check("owner, group and mode are unchanged", owner(p), (BOB, TEAM, 0o640))
    check("the save is still atomic", os.stat(p).st_ino != ino, True)
    check("with no in-place warning", b"in place" in out, False)

    print("our own file, in a group we don't belong to")
    p = make(os.path.join(shared, "theirs.txt"), BOB, OUTSIDERS, 0o640)
    run(bob + [p], ["X", SAVE, WAIT], env=env)
    check("the edit is saved", read(p), "Xdata\n")
    check("the group is unchanged", owner(p), (BOB, OUTSIDERS, 0o640))

    if san_logs:
        reports = os.listdir(san_logs)
        check("no sanitizer reports", reports, [])
        for name in reports:
            print(read(os.path.join(san_logs, name)))

    print("\n%d failed" % FAILURES)
    return 1 if FAILURES else 0


def main():
    olly = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./olly")
    if os.environ.get("OLLY_IN_NAMESPACE"):
        return scenarios(olly)

    wrap = ["unshare", "--map-auto", "--map-root-user", "--mount"]
    try:
        probe = subprocess.run(wrap + ["mount", "-t", "tmpfs", "tmpfs", "/mnt"],
                               capture_output=True, text=True)
        problem = probe.stderr.strip() if probe.returncode != 0 else None
    except OSError as err:
        problem = str(err)
    if problem is None and not os.path.exists("/usr/bin/setpriv"):
        problem = "no /usr/bin/setpriv"
    if problem is not None:
        print("shared files: no user namespace with several UIDs here: %s" % problem)
        if os.environ.get("OLLY_REQUIRE_NAMESPACES"):
            print("shared files: FAILED, OLLY_REQUIRE_NAMESPACES is set")
            return 1
        print("shared files: skipped")
        return 0
    return subprocess.run(wrap + [sys.executable, os.path.abspath(__file__), olly],
                          env=dict(os.environ, OLLY_IN_NAMESPACE="1")).returncode


if __name__ == "__main__":
    sys.exit(main())
