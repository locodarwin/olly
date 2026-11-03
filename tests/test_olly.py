#!/usr/bin/env python3
"""Regression tests for olly.

Run with:  make test        (or: python3 tests/test_olly.py ./olly)

Every test here pins down a bug that was actually reachable from the keyboard,
so a failure means a real regression rather than a style drift.
"""

import fcntl
import multiprocessing
import os
import pty
import re
import select
import shutil
import signal
import stat
import struct
import subprocess
import sys
import tempfile
import termios
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pty_harness import run, run_until_signal, status_lines, cursor_col

OLLY = None
SAVE = "\x13"
UNDO = "\x1a"
REDO = "\x19"
GOTO = "\x07"
TOGGLE_CASE = "\x14"
REPLACE = "\x12"
FAILURES = []
PASSED = 0

HOME, END = "\x1b[H", "\x1b[F"
UP, DOWN, RIGHT, LEFT = "\x1b[A", "\x1b[B", "\x1b[C", "\x1b[D"
# Shifted variants: CSI form "\x1b[1;2<final>" -- the ";2" is the Shift
# modifier. These are the keys that extend a selection.
SH_UP, SH_DOWN, SH_RIGHT, SH_LEFT = ("\x1b[1;2A", "\x1b[1;2B",
                                     "\x1b[1;2C", "\x1b[1;2D")
SH_HOME, SH_END = "\x1b[1;2H", "\x1b[1;2F"

# Clipboard keys (raw mode clears ISIG, so Ctrl-C reaches the editor as a byte).
COPY, CUT, PASTE = "\x03", "\x18", "\x16"


def recovery_path(path):
    path = os.path.realpath(path)
    h = 1469598103934665603
    for byte in os.fsencode(path):
        h ^= byte
        h = (h * 1099511628211) & ((1 << 64) - 1)
    return os.path.join(os.environ["OLLY_RECOVERY_DIR"],
                        "%s-%016x.olly-recover" %
                        (os.path.basename(path), h))


def run_interleaved(argv, before_keys, touch, after_keys, rows=24, cols=80):
    """Like pty_harness.run, but calls touch() between the two key batches --
    used to simulate another process modifying the file while olly still has
    it open, which is not expressible as a single flat key list."""
    pid, fd = pty.fork()
    if pid == 0:
        os.execve(argv[0], argv, dict(os.environ, TERM="xterm"))

    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
    out = b""
    time.sleep(0.3)

    def drain(timeout):
        nonlocal out
        while select.select([fd], [], [], timeout)[0]:
            try:
                chunk = os.read(fd, 1 << 20)
            except OSError:
                return
            if not chunk:
                return
            out += chunk

    def send(keys):
        for key in keys:
            if isinstance(key, float):
                time.sleep(key)
                continue
            try:
                os.write(fd, key.encode() if isinstance(key, str) else key)
            except OSError:
                break
            time.sleep(0.06)
            drain(0.02)

    send(before_keys)
    touch()
    send(after_keys)

    deadline = time.time() + 0.4
    while time.time() < deadline:
        drain(0.1)
    try:
        os.kill(pid, signal.SIGKILL)
    except OSError:
        pass
    os.waitpid(pid, 0)
    # run_interleaved force-kills the child after each scenario. A normal
    # crash leaves Olly's recovery checkpoint intentionally, but this helper
    # runs independent scenarios in one temporary directory, so remove the
    # checkpoint to keep one scenario from becoming the next one's input.
    if len(argv) > 1:
        try:
            os.unlink(recovery_path(argv[1]))
        except FileNotFoundError:
            pass
    try:
        os.close(fd)
    except OSError:
        pass
    return out


def check(label, got, want):
    global PASSED
    if got == want:
        PASSED += 1
        print("  pass  %s" % label)
    else:
        FAILURES.append(label)
        print("  FAIL  %s\n          want: %r\n          got:  %r"
              % (label, want, got))


def edit(tmpdir, original, keys, name="f.txt"):
    """Open a file with `original` in it, send `keys`, return it afterwards."""
    path = os.path.join(tmpdir, name)
    with open(path, "w") as fh:
        fh.write(original)
    run([OLLY, path], keys)
    with open(path) as fh:
        return fh.read()


def edit_bytes(tmpdir, original, keys, name="f.txt"):
    """Like edit(), but writes and reads raw bytes -- for content that is not
    valid text (CRLF endings, no trailing newline, multibyte characters)."""
    path = os.path.join(tmpdir, name)
    with open(path, "wb") as fh:
        fh.write(original)
    run([OLLY, path], keys)
    with open(path, "rb") as fh:
        return fh.read()


# --------------------------------------------------------------- input ----

def test_keys(tmpdir):
    print("\ninput: cursor keys move, they do not type")
    check("arrow right", edit(tmpdir, "ab\n", [RIGHT, "X", SAVE]), "aXb\n")
    check("arrow left", edit(tmpdir, "ab\n", [RIGHT, RIGHT, LEFT, "X", SAVE]),
          "aXb\n")
    check("arrow down", edit(tmpdir, "ab\ncd\n", [DOWN, "X", SAVE]),
          "ab\nXcd\n")
    check("arrow up", edit(tmpdir, "ab\ncd\n", [DOWN, UP, "X", SAVE]),
          "Xab\ncd\n")
    check("home", edit(tmpdir, "ab\n", [END, HOME, "X", SAVE]), "Xab\n")
    check("end", edit(tmpdir, "ab\n", [END, "X", SAVE]), "abX\n")
    check("home via \\x1b[1~",
          edit(tmpdir, "ab\n", [RIGHT, "\x1b[1~", "X", SAVE]), "Xab\n")
    check("end via \\x1b[4~", edit(tmpdir, "ab\n", ["\x1b[4~", "X", SAVE]),
          "abX\n")
    check("delete key", edit(tmpdir, "abc\n", ["\x1b[3~", SAVE]), "bc\n")
    check("page down", edit(tmpdir, "a\nb\nc\n", ["\x1b[6~", "X", SAVE]),
          "a\nb\nc\nX\n")
    check("page up",
          edit(tmpdir, "a\nb\nc\n", [DOWN, DOWN, "\x1b[5~", "X", SAVE]),
          "Xa\nb\nc\n")

    print("\ninput: SS3 (application cursor mode)")
    check("SS3 right", edit(tmpdir, "ab\n", ["\x1bOC", "X", SAVE]), "aXb\n")
    check("SS3 home", edit(tmpdir, "ab\n", [END, "\x1bOH", "X", SAVE]),
          "Xab\n")
    check("SS3 end", edit(tmpdir, "ab\n", ["\x1bOF", "X", SAVE]), "abX\n")

    # Regression: a partly-consumed escape sequence used to leave its tail in
    # the input stream, where it was inserted as ordinary text. Ctrl-Right
    # ("\x1b[1;5C") typed a literal "5C" into the file.
    print("\ninput: unmapped escape sequences are swallowed, never typed")
    for label, seq in [("ctrl-right", "\x1b[1;5C"),
                       ("shift-left", "\x1b[1;2D"),
                       ("ctrl-shift-up", "\x1b[1;6A"),
                       ("F5", "\x1b[15~"),
                       ("F12", "\x1b[24~"),
                       ("a stray paste end marker", "\x1b[201~"),
                       ("SGR mouse", "\x1b[<0;1;1M"),
                       ("private CSI", "\x1b[?1049h"),
                       ("bare ESC", "\x1b")]:
        check(label + " inserts nothing",
              edit(tmpdir, "ab\n", [seq, SAVE]), "ab\n")

    # Regression: the cursor can move down onto the phantom row past the
    # last line (typing there starts a new line), but Backspace did nothing
    # at all from that spot.
    print("\ninput: backspace from the phantom row past the last line")
    check("deletes the last character of the file",
          edit(tmpdir, "one\ntwo\n", [DOWN, DOWN, "\x7f", SAVE]), "one\ntw\n")
    check("works when the file has no trailing newline",
          edit(tmpdir, "one\ntwo", [DOWN, DOWN, "\x7f", SAVE]), "one\ntw")
    check("a run of them keeps deleting backwards",
          edit(tmpdir, "one\ntwo\n", [DOWN, DOWN, "\x7f\x7f", SAVE]), "one\nt\n")
    check("joins up when the last line is empty",
          edit(tmpdir, "one\n\n", [DOWN, DOWN, "\x7f", SAVE]), "one\n")
    check("undo restores what it deleted",
          edit(tmpdir, "one\ntwo\n", [DOWN, DOWN, "\x7f", UNDO, SAVE]),
          "one\ntwo\n")
    check("still does nothing in an empty buffer",
          edit(tmpdir, "", [DOWN, "\x7f", "X", SAVE]), "X\n")


def test_tab(tmpdir):
    print("\ninput: the Tab key types a tab")
    # Regression: Tab is a control character, and the keypress handler threw
    # away every control character it had no binding for, so a tab could not
    # be typed at all -- even though tabs already in a file displayed fine.
    check("tab at line start", edit(tmpdir, "ab\n", ["\t", SAVE]), "\tab\n")
    check("typing continues after the tab",
          edit(tmpdir, "ab\n", [RIGHT, "\t", "X", SAVE]), "a\tXb\n")
    check("tab undoes", edit(tmpdir, "ab\n", ["\t", "\x1a", SAVE]), "ab\n")
    check("unbound control characters are still not typed",
          edit(tmpdir, "ab\n", ["\x01\x02\x0b", SAVE]), "ab\n")


# -------------------------------------------------------------- search ----

def test_search(tmpdir):
    print("\nsearch: wraps all the way around, including the cursor's own row")
    path = os.path.join(tmpdir, "s.txt")

    def find(body, keys):
        with open(path, "w") as fh:
            fh.write(body)
        return (status_lines(run([OLLY, path], keys)) or [""])[-1]

    # Regression: the sweep used to visit the starting row once, scanning only
    # from the cursor forward, so a match earlier on that row was unreachable.
    check("match before cursor, single line",
          find("alpha beta\n", [END, "\x06", "alpha", "\r"]).startswith("Found"),
          True)
    check("match before cursor, multi line",
          find("alpha beta\nsecond line\n",
               [END, "\x06", "alpha", "\r"]).startswith("Found"),
          True)
    check("match after cursor still found",
          find("alpha beta\n", ["\x06", "beta", "\r"]).startswith("Found"),
          True)
    check("genuinely absent term reports not found",
          find("alpha beta\n", ["\x06", "zzzz", "\r"]).startswith("Not found"),
          True)
    check("search is case-insensitive",
          find("Alpha\n", [END, "\x06", "alpha", "\r"]).startswith("Found"),
          True)


def test_case_sensitive_search(tmpdir):
    print("\nsearch: Ctrl-T toggles case-sensitive matching")
    path = os.path.join(tmpdir, "cs.txt")

    def find(body, keys):
        with open(path, "w") as fh:
            fh.write(body)
        return (status_lines(run([OLLY, path], keys)) or [""])[-1]

    check("toggling on reports the new mode",
          find("Alpha\n", [TOGGLE_CASE]),
          "Search is now case-sensitive")
    check("toggling again reports insensitive",
          find("Alpha\n", [TOGGLE_CASE, TOGGLE_CASE]),
          "Search is now case-insensitive")
    check("case-sensitive search misses a differently-cased match",
          find("Alpha\n", [TOGGLE_CASE, HOME, "\x06", "alpha", "\r"])
              .startswith("Not found"),
          True)
    check("case-sensitive search still finds an exact-case match",
          find("Alpha\n", [TOGGLE_CASE, HOME, "\x06", "Alpha", "\r"])
              .startswith("Found"),
          True)


def test_char_aligned_search(tmpdir):
    print("\nsearch: a match may only span whole characters")
    path = os.path.join(tmpdir, "u8.txt")

    def find(body, keys):
        with open(path, "wb") as fh:
            fh.write(body)
        return (status_lines(run([OLLY, path], keys)) or [""])[-1]

    # Regression: search compared raw bytes, so a query made of UTF-8
    # continuation or lead bytes could match inside a multibyte character
    # and park the cursor (or cut a replace) in the middle of it.
    check("a query equal to a continuation byte finds nothing",
          find(b"caf\xc3\xa9\n", ["\x06", b"\xa9", "\r"]).startswith("Not found"),
          True)
    check("a query that ends mid-character finds nothing",
          find(b"a\xc3\xa9b\n", ["\x06", b"a\xc3", "\r"]).startswith("Not found"),
          True)
    check("a query that starts mid-character finds nothing",
          find(b"a\xc3\xa9b\n", ["\x06", b"\xa9b", "\r"]).startswith("Not found"),
          True)
    check("a whole multibyte character still matches",
          find(b"caf\xc3\xa9\n", ["\x06", b"\xc3\xa9", "\r"]).startswith("Found"),
          True)
    check("case folding covers ASCII letters only, never raw bytes",
          find(b"caf\xc3\xa9\n", ["\x06", b"CAF\xc3\x89", "\r"])
              .startswith("Not found"),
          True)
    check("ASCII case-insensitive matching is unaffected",
          find(b"ALPHA caf\xc3\xa9\n", ["\x06", "alpha", "\r"]).startswith("Found"),
          True)


# --------------------------------------------------------------- goto ----

def test_goto_line(tmpdir):
    print("\ngoto: Ctrl-G moves the cursor to a line, clamped and validated")
    body = "one\ntwo\nthree\nfour\nfive\n"
    check("goes to an existing line",
          edit(tmpdir, body, [GOTO, "3", "\r", "X", SAVE]),
          "one\ntwo\nXthree\nfour\nfive\n")
    check("out-of-range input clamps to the last line",
          edit(tmpdir, body, [GOTO, "999", "\r", "X", SAVE]),
          "one\ntwo\nthree\nfour\nXfive\n")
    check("line 0 clamps to the first line",
          edit(tmpdir, body, [GOTO, "0", "\r", "X", SAVE]),
          "Xone\ntwo\nthree\nfour\nfive\n")
    check("a negative line clamps to the first line",
          edit(tmpdir, body, [GOTO, "-1", "\r", "X", SAVE]),
          "Xone\ntwo\nthree\nfour\nfive\n")
    # Regression: atoi() on non-numeric input silently returns 0, which (as
    # line - 1) sent the cursor to row -1 -- an out-of-bounds row access.
    # strtol-based validation rejects it outright instead.
    check("non-numeric input is rejected, cursor left unmoved",
          edit(tmpdir, body, [GOTO, "abc", "\r", "X", SAVE]),
          "Xone\ntwo\nthree\nfour\nfive\n")
    check("ESC cancels without moving the cursor",
          edit(tmpdir, body, [GOTO, "3", "\x1b", 0.15, "X", SAVE]),
          "Xone\ntwo\nthree\nfour\nfive\n")
    check("an empty buffer does not crash (E.cy == E.numrows == 0)",
          edit(tmpdir, "", [GOTO, "5", "\r", "X", SAVE]),
          "X\n")


# ------------------------------------------------------------- replace ----

def test_replace_ends_redo(tmpdir):
    print("\nreplace: an edit ends what could be redone")
    # Redo records written before a replace describe text that has since
    # changed. Replaying one left the cursor past the end of the row, and the
    # next redraw read out of bounds.
    shrink = [REPLACE, "abcdef", "\r", "z", "\r", "a", "\r", 0.1]
    check("replace-all discards redo",
          edit(tmpdir, "abcdef\n", [END, "X", UNDO] + shrink + [REDO, SAVE]),
          "z\n")
    check("and the keys after it still edit sensibly",
          edit(tmpdir, "abcdef\n",
               [END, "X", UNDO] + shrink + [REDO, "\x7f", "Q", SAVE]), "Q\n")
    check("replace-next discards redo too",
          edit(tmpdir, "abcdef\n",
               [END, "X", UNDO, HOME, REPLACE, "abcdef", "\r", "z", "\r", "n", "\r",
                0.1, REDO, SAVE]), "z\n")
    check("a replace that finds nothing leaves redo alone",
          edit(tmpdir, "abc\n",
               [END, "X", UNDO, REPLACE, "nope", "\r", "z", "\r", "a", "\r",
                0.1, REDO, SAVE]), "abcX\n")
    check("the replace itself can still be undone",
          edit(tmpdir, "abcdef\n",
               [END, "X", UNDO] + shrink + [UNDO, SAVE]), "abcdef\n")
    check("and redone",
          edit(tmpdir, "abcdef\n",
               [END, "X", UNDO] + shrink + [UNDO, REDO, SAVE]), "z\n")


def test_replace(tmpdir):
    print("\nreplace: Ctrl-R replaces the next match or every match")
    check("replace next only touches the first match",
          edit(tmpdir, "cat cat cat\n",
               [REPLACE, "cat", "\r", "dog", "\r", "n", "\r", SAVE]),
          "dog cat cat\n")
    check("replace all touches every match",
          edit(tmpdir, "cat cat cat\n",
               [REPLACE, "cat", "\r", "dog", "\r", "a", "\r", SAVE]),
          "dog dog dog\n")
    check("empty search term aborts, buffer untouched",
          edit(tmpdir, "cat\n", [REPLACE, "\r", SAVE]),
          "cat\n")
    check("ESC at the search prompt aborts",
          edit(tmpdir, "cat\n", [REPLACE, "\x1b", 0.15, "X", SAVE]),
          "Xcat\n")
    check("ESC at the replacement prompt aborts, nothing replaced",
          edit(tmpdir, "cat\n", [REPLACE, "cat", "\r", "\x1b", SAVE]),
          "cat\n")
    check("replace-all is case-insensitive by default",
          edit(tmpdir, "Cat cat CAT\n",
               [REPLACE, "cat", "\r", "dog", "\r", "a", "\r", SAVE]),
          "dog dog dog\n")
    check("the Ctrl-T case-sensitivity toggle is honored by replace",
          edit(tmpdir, "Cat cat CAT\n",
               [TOGGLE_CASE, REPLACE, "cat", "\r", "dog", "\r", "a", "\r",
                SAVE]),
          "Cat dog CAT\n")
    # Regression: replace-all must terminate even when the replacement text
    # contains the search term -- it must not keep re-matching its own
    # output.
    check("a replacement containing the search term still terminates",
          edit(tmpdir, "a a a\n",
               [REPLACE, "a", "\r", "aa", "\r", "a", "\r", SAVE]),
          "aa aa aa\n")
    # Regression: that guard only covered the cursor's own row -- the sweep
    # still wrapped around to earlier rows and rescanned them from column 0,
    # so on a multi-row file a replacement containing the search term was
    # re-matched forever (100% CPU, unbounded memory until the OOM killer).
    check("a replacement containing the search term terminates across rows",
          edit(tmpdir, "a\na\n",
               [REPLACE, "a", "\r", "ba", "\r", "a", "\r", SAVE]), "ba\nba\n")
    check("an identity replace-all of every match terminates",
          edit(tmpdir, "ab\nba\n",
               [REPLACE, "a", "\r", "a", "\r", "a", "\r", SAVE]), "ab\nba\n")
    check("one undo restores a self-referential multi-row replace-all",
          edit(tmpdir, "a\na\n",
               [REPLACE, "a", "\r", "ba", "\r", "a", "\r", UNDO, SAVE]),
          "a\na\n")
    # Replace-next must keep wrapping: it reaches matches on rows before
    # the cursor (the forward-only sweep is replace-all's, not its own).
    check("replace-next still wraps to earlier rows",
          edit(tmpdir, "a\nb\n",
               [DOWN, REPLACE, "a", "\r", "Q", "\r", "n", "\r", SAVE]),
          "Q\nb\n")

    print("\nreplace: a match spanning a tab-expanded region deletes the "
          "right bytes")
    # Regression: search matches against the tab-expanded render buffer, so
    # a match's length in render bytes is not always its length in
    # chars-space -- a tab is one byte in chars but up to KILO_TAB_STOP in
    # render. Naively deleting qlen chars-bytes here would try to delete 8
    # bytes from a 4-byte row (out of range -- editor_row_delete_n silently
    # no-ops) and leave the matched text in place instead of replacing it.
    check("replace across a tab spans the tab as a single character",
          edit(tmpdir, "ab\tc\n",
               [REPLACE, "b      c", "\r", "Q", "\r", "n", "\r", SAVE]),
          "aQ\n")

    print("\nreplace: replace-all undoes and redoes as a single step")
    check("one undo restores the original after replace-all",
          edit(tmpdir, "cat cat cat\n",
               [REPLACE, "cat", "\r", "dog", "\r", "a", "\r", UNDO, SAVE]),
          "cat cat cat\n")
    check("one redo re-applies the whole replace-all",
          edit(tmpdir, "cat cat cat\n",
               [REPLACE, "cat", "\r", "dog", "\r", "a", "\r",
                UNDO, REDO, SAVE]),
          "dog dog dog\n")


# ---------------------------------------------------------------- save ----

def test_save(tmpdir):
    print("\nsave: naming")
    # Regression: answering the "Save as" prompt with an empty line used to set
    # the filename to "", which could never be written and, being non-NULL,
    # suppressed the prompt forever -- stranding the buffer with no way out.
    work = tempfile.mkdtemp(dir=tmpdir)
    # Type, Ctrl-S, answer the prompt with an empty line, then Ctrl-S again:
    # the second Ctrl-S must re-prompt, so the named file ends up written.
    cwd = os.getcwd()
    os.chdir(work)
    try:
        run([OLLY], ["abc", SAVE, "\r", SAVE, "named.txt", "\r"])
        check("empty answer re-prompts instead of stranding the buffer",
              os.path.exists(os.path.join(work, "named.txt")), True)
        if os.path.exists(os.path.join(work, "named.txt")):
            with open(os.path.join(work, "named.txt")) as fh:
                check("re-prompted save wrote the buffer", fh.read(), "abc\n")
    finally:
        os.chdir(cwd)

    print("\nsave: the temp file must not collide with the user's own files")
    # Regression: the temp file was a fixed "<target>.tmp", unlinked without
    # looking, so saving notes.txt destroyed an unrelated notes.txt.tmp.
    d = tempfile.mkdtemp(dir=tmpdir)
    with open(os.path.join(d, "notes.txt"), "w") as fh:
        fh.write("data\n")
    with open(os.path.join(d, "notes.txt.tmp"), "w") as fh:
        fh.write("A REAL FILE\n")
    run([OLLY, os.path.join(d, "notes.txt")], ["X", SAVE])
    check("unrelated .tmp file survives",
          os.path.exists(os.path.join(d, "notes.txt.tmp")), True)
    with open(os.path.join(d, "notes.txt")) as fh:
        check("target still saved correctly", fh.read(), "Xdata\n")

    print("\nsave: metadata and fallbacks")
    d = tempfile.mkdtemp(dir=tmpdir)
    priv = os.path.join(d, "priv.txt")
    with open(priv, "w") as fh:
        fh.write("secret\n")
    os.chmod(priv, 0o600)
    run([OLLY, priv], ["X", SAVE])
    check("restrictive mode preserved", os.stat(priv).st_mode & 0o7777, 0o600)

    # A writable file inside a read-only directory has no room for a sibling
    # temp file; olly falls back to an in-place write rather than refusing.
    d = tempfile.mkdtemp(dir=tmpdir)
    rod = os.path.join(d, "rod")
    os.makedirs(rod)
    target = os.path.join(rod, "c.txt")
    with open(target, "w") as fh:
        fh.write("data\n")
    os.chmod(rod, 0o555)
    try:
        run([OLLY, target], ["X", SAVE])
        with open(target) as fh:
            check("writable file in read-only dir still saves",
                  fh.read(), "Xdata\n")
    finally:
        os.chmod(rod, 0o755)

    missing = os.path.join(d, "does-not-exist", "file.txt")
    out = run([OLLY, missing], ["X", SAVE])
    check("non-permission temp-file failure preserves target",
          os.path.exists(missing), False)
    check("non-permission temp-file failure is reported",
          any("Save failed" in m for m in status_lines(out)), True)

    print("\nsave: large files round-trip through the write buffer")
    # Save batches rows into a 64 KB buffer. Rows that exactly fill it, spill
    # one byte past it, and dwarf it take three different paths. Kept to a few
    # thousand rows: loading grows the row array one row at a time, which is
    # quadratic under allocators that always move on realloc (ASan's among
    # them), and the suite should stay usable with a sanitizer build.
    rows = ["line %d %s" % (i, "x" * (i % 97)) for i in range(3000)]
    rows[1000] = "a" * 65535
    rows[1001] = "b" * 65536
    rows[1002] = "c" * 200000
    body = "\n".join(rows) + "\n"
    check("rows at and past the buffer size save intact",
          edit(tmpdir, body, ["X", SAVE], name="big.txt") == "X" + body, True)

    print("\nsave: content round-trips")
    check("NUL bytes survive",
          edit(tmpdir, "ab\x00cd\n", [SAVE]), "ab\x00cd\n")
    check("empty buffer saves", edit(tmpdir, "", [SAVE]), "")


# ------------------------------------------------ external file change ----

def test_external_change(tmpdir):
    print("\nsave: warns before overwriting a file changed on disk")
    path = os.path.join(tmpdir, "ext.txt")

    def touched(new_content, delay=0.05):
        def touch():
            time.sleep(delay)
            with open(path, "w") as fh:
                fh.write(new_content)
        return touch

    with open(path, "w") as fh:
        fh.write("orig\n")
    out = run_interleaved([OLLY, path], ["X"], touched("external\n"),
                           [SAVE, "n", "\r"])
    msgs = status_lines(out)
    check("declining reports the save was aborted",
          any(m.startswith("Save aborted: file changed on disk")
              for m in msgs),
          True)
    with open(path) as fh:
        check("declining leaves the externally-written content on disk",
              fh.read(), "external\n")

    with open(path, "w") as fh:
        fh.write("orig\n")
    out = run_interleaved([OLLY, path], ["X"], touched("external\n"),
                           [SAVE, "y", "\r"])
    msgs = status_lines(out)
    check("confirming reports bytes written",
          any(m.endswith("bytes written") for m in msgs), True)
    with open(path) as fh:
        check("confirming overwrites with the editor's own content",
              fh.read(), "Xorig\n")

    result = edit(tmpdir, "orig\n", ["X", SAVE], name="ext.txt")
    check("no external change means no warning at all", result, "Xorig\n")


# ------------------------------------------------------------ security ----

def _attacker(stop, link_path, victim):
    while not stop.is_set():
        try:
            os.symlink(victim, link_path)
        except OSError:
            pass


def test_symlink_race(tmpdir):
    print("\nsecurity: the save temp file must not be hijackable")
    # Regression: the temp file had a predictable name and was opened without
    # O_EXCL after an unlink. A local attacker who could create files in the
    # directory could win the race between unlink and open, redirecting the
    # write through a symlink -- an arbitrary file overwrite as the editing
    # user, and the attacker's symlink then got renamed over the real file.
    d = tempfile.mkdtemp(dir=tmpdir)
    doc = os.path.join(d, "doc.txt")
    victim = os.path.join(d, "victim.txt")
    link = os.path.join(d, "doc.txt.tmp")
    with open(doc, "w") as fh:
        fh.write("data\n")
    with open(victim, "w") as fh:
        fh.write("SECRET-ORIGINAL\n")

    stop = multiprocessing.Event()
    procs = [multiprocessing.Process(target=_attacker, args=(stop, link, victim))
             for _ in range(4)]
    for p in procs:
        p.start()
    keys = []
    for _ in range(25):
        keys += ["Z", SAVE, 0.05]
    try:
        run([OLLY, doc], keys, settle=1.0)
    finally:
        stop.set()
        for p in procs:
            p.join(timeout=2)
            if p.is_alive():
                p.terminate()

    with open(victim) as fh:
        check("attacker cannot redirect the write", fh.read(),
              "SECRET-ORIGINAL\n")
    check("attacker cannot replace the real file with a symlink",
          os.path.islink(doc), False)


# ------------------------------------------------------------- signals ----

def test_signals(tmpdir):
    print("\nsignals: a killed editor hands back a usable terminal")
    # Regression: a fatal signal skips atexit, so closing the terminal window
    # or a plain `kill` left the terminal in raw mode -- no echo, no line
    # editing -- until the user blindly typed `reset`.
    path = os.path.join(tmpdir, "sig.txt")
    with open(path, "w") as fh:
        fh.write("data\n")
    for name in ("SIGTERM", "SIGHUP", "SIGINT"):
        sig = getattr(signal, name)
        before, during, after, st = run_until_signal([OLLY, path], sig)
        check(name + ": the editor had switched the terminal to raw mode",
              during != before, True)
        check(name + ": terminal modes restored", after, before)
        check(name + ": still exits by the signal",
              os.WIFSIGNALED(st) and os.WTERMSIG(st) == sig, True)


# ---------------------------------------------------------------- utf-8 ----

def test_utf8(tmpdir):
    print("\nutf-8: editing steps over whole characters")
    cafe = "café\n".encode("utf-8")  # é is two bytes
    # Regression: backspace/delete used to remove a single byte, leaving an
    # invalid UTF-8 sequence behind (café -> "caf\xc3").
    check("backspace removes a whole multibyte char",
          edit_bytes(tmpdir, cafe, [END, "\x7f", SAVE]), b"caf\n")
    check("forward delete removes a whole multibyte char",
          edit_bytes(tmpdir, cafe, [HOME, RIGHT, RIGHT, RIGHT, "\x1b[3~", SAVE]),
          b"caf\n")
    check("right arrow crosses a multibyte char in one step",
          edit_bytes(tmpdir, "aéb\n".encode(), [HOME, RIGHT, RIGHT, "X", SAVE]),
          "aéXb\n".encode())
    check("undo restores a deleted multibyte char",
          edit_bytes(tmpdir, cafe, [END, "\x7f", "\x1a", SAVE]), cafe)

    path = os.path.join(tmpdir, "col.txt")
    with open(path, "wb") as fh:
        fh.write(cafe)
    # café is four columns but five bytes; the status bar's Col reports the
    # display column (5 at end of line), never the byte position (6).
    out = run([OLLY, path], [END])
    check("column reflects display position, not bytes",
          b"Col 5" in out and b"Col 6" not in out, True)
    found = (status_lines(run([OLLY, path], [HOME, "\x06", "é", "\r"]))
             or [""])[-1]
    check("a multibyte search term is accepted and found",
          found.startswith("Found"), True)


def test_stray_utf8_movement(tmpdir):
    print("\nutf-8: stray bytes are one character each, in both directions")
    runs = b"\x80\x80a\n"
    check("Right moves past stray bytes",
          edit_bytes(tmpdir, runs, [RIGHT, RIGHT, "X", SAVE]), b"\x80\x80Xa\n")
    check("Right moves past one at a time",
          edit_bytes(tmpdir, runs, [RIGHT, "X", SAVE]), b"\x80X\x80a\n")
    check("Left moves back one at a time",
          edit_bytes(tmpdir, runs, [END, LEFT, LEFT, "X", SAVE]), b"\x80X\x80a\n")
    check("Backspace removes one stray byte",
          edit_bytes(tmpdir, b"a\x80\x80\n", [END, "\x7f", SAVE]), b"a\x80\n")
    check("Delete removes one stray byte",
          edit_bytes(tmpdir, b"\x80\x80a\n", ["\x1b[3~", SAVE]), b"\x80a\n")
    check("a truncated character is single bytes going back",
          edit_bytes(tmpdir, b"\xe3\x81\n", [END, LEFT, "X", SAVE]), b"\xe3X\x81\n")
    check("and going forward",
          edit_bytes(tmpdir, b"\xe3\x81\n", [RIGHT, "X", SAVE]), b"\xe3X\x81\n")
    mixed = "é".encode() + b"\x80\n"
    check("a stray byte after a real character stays separate going back",
          edit_bytes(tmpdir, mixed, [END, LEFT, "X", SAVE]),
          "é".encode() + b"X\x80\n")
    check("and the real character is still whole",
          edit_bytes(tmpdir, mixed, [END, LEFT, LEFT, "X", SAVE]),
          b"X" + mixed)
    check("real characters still move whole",
          edit_bytes(tmpdir, "aあb\n".encode(), [END, LEFT, LEFT, "X", SAVE]),
          "aXあb\n".encode())
    check("moving down still lands on a character boundary",
          edit_bytes(tmpdir, "ab\nあ\n".encode(), [RIGHT, DOWN, "X", SAVE]),
          "ab\nXあ\n".encode())


# ------------------------------------------------- wide-char rendering ----

def test_wide(tmpdir):
    print("\nwide chars: the cursor column tracks display width, not bytes")

    def cursor_after(body, keys):
        path = os.path.join(tmpdir, "w.txt")
        with open(path, "wb") as fh:
            fh.write(body.encode("utf-8"))
        return cursor_col(run([OLLY, path], keys))

    # A wide glyph (U+3042, HIRAGANA A) occupies two columns but three bytes.
    # End of "aあb" is at display column 4, so the cursor sits at screen col 5
    # -- byte counting would wrongly place it at 6.
    check("wide glyph counts as two columns",
          cursor_after("aあb\n", [END]), 5)
    # A combining mark (U+0301) adds no column: "e" + acute is one column wide.
    check("combining mark counts as zero columns",
          cursor_after("é\n", [END]), 2)
    # Stepping onto a wide glyph lands the cursor past its full width.
    check("cursor steps across a wide glyph by two columns",
          cursor_after("あい\n", [HOME, RIGHT]), 3)
    # In a narrow window full of wide glyphs the cursor never runs off the
    # right edge (a split glyph is dropped, not half-drawn).
    col = cursor_after("あ" * 40 + "\n", [END], )
    check("cursor stays within a narrow window of wide glyphs",
          col is not None and col <= 80, True)


def test_status_col(tmpdir):
    print("\nstatus bar: Col reports the character column, not the display "
          "column")

    def status_col(body, keys):
        path = os.path.join(tmpdir, "sc.txt")
        with open(path, "wb") as fh:
            fh.write(body.encode("utf-8"))
        text = run([OLLY, path], keys).decode("utf-8", "replace")
        m = re.findall(r"Ln \d+, Col (\d+)", text)
        return int(m[-1]) if m else None

    # Col is the 1-based index of the Nth character in the line -- a tab or a
    # double-width glyph is one character, regardless of how many terminal
    # columns it occupies on screen. It intentionally does NOT match the
    # cursor's on-screen column on a line with a tab or a wide glyph (that
    # number is tracked separately, internally, as the render column).
    check("plain ASCII end of line", status_col("hello\n", [END]), 6)
    check("a leading tab is one character",
          status_col("\thello\n", [END]), 7)
    check("a tab mid-line is one character",
          status_col("a\tb\n", [END]), 4)
    check("a wide glyph is one character",
          status_col("aあb\n", [END]), 4)
    check("home is always column 1", status_col("\thello\n", [END, HOME]), 1)


# ---------------------------------------------------------- selection ----

def test_selection(tmpdir):
    print("\nselection: Shift+arrow extends a selection (status-bar byte count)")

    def sel(body, keys, name="sel.txt"):
        path = os.path.join(tmpdir, name)
        with open(path, "wb") as fh:
            fh.write(body.encode("utf-8"))
        text = run([OLLY, path], keys).decode("utf-8", "replace")
        # The status bar is the reverse-video line at row `rows-1`; take its
        # last frame so earlier frames' "Sel" text cannot mask a clear.
        ms = re.findall(r"\x1b\[%d;1H\x1b\[7m([^\x1b]*)" % 23, text)
        if not ms:
            return None
        m = re.search(r"Sel (\d+)", ms[-1])
        return int(m.group(1)) if m else None

    # Extending right counts bytes to the right of the anchor.
    check("shift-right x2 selects 2", sel("abcd\n", [SH_RIGHT, SH_RIGHT]), 2)
    check("shift-right x3 selects 3",
          sel("abcd\n", [SH_RIGHT, SH_RIGHT, SH_RIGHT]), 3)
    check("shift-end selects to end of line", sel("abcd\n", [RIGHT, SH_END]), 3)
    check("shift-left selects backwards",
          sel("abcd\n", [END, SH_LEFT, SH_LEFT]), 2)
    # Crossing one line break adds one byte for that break.
    check("shift-down spans the first row plus a break", sel("ab\ncd\n", [SH_DOWN]), 3)

    # A plain move, or an edit, drops the selection (no "Sel" in the bar).
    check("a plain arrow clears the selection",
          sel("abcd\n", [SH_RIGHT, SH_RIGHT, RIGHT]), None)
    check("typing clears the selection", sel("abcd\n", [SH_RIGHT, "X"]), None)

    # Shifted keys must never type into the buffer nor corrupt it.
    check("shifted keys type nothing",
          edit(tmpdir, "abcd\n", [SH_RIGHT, SH_RIGHT, SH_LEFT, SAVE]), "abcd\n")


# -------------------------------------------------------- clipboard ----

def test_selection_on_stray_bytes(tmpdir):
    print("\nselection: deleting removes exactly what is selected, even when it "
          "starts on a stray UTF-8 byte")
    # Typing in front of a stray continuation byte leaves the cursor on it, so a
    # selection can start there. Stepping back a character at a time jumped over
    # that spot, then ate the text above and hung at the top of the file.
    stray = b"\x80\n"
    check("backspace removes the selection only",
          edit_bytes(tmpdir, stray, ["a", SH_END, "\x7f", SAVE]), b"a\n")
    check("delete removes the selection only",
          edit_bytes(tmpdir, stray, ["a", SH_END, "\x1b[3~", SAVE]), b"a\n")
    check("typing replaces the selection only",
          edit_bytes(tmpdir, stray, ["a", SH_END, "Z", SAVE]), b"aZ\n")
    check("cut removes the selection only",
          edit_bytes(tmpdir, stray, ["a", SH_END, CUT, SAVE]), b"a\n")
    check("the rows above are left alone",
          edit_bytes(tmpdir, b"keep1\nkeep2\n\x80\n",
                     [DOWN, DOWN, "a", SH_END, "\x7f", SAVE]),
          b"keep1\nkeep2\na\n")
    check("across rows, it stops at the anchor",
          edit_bytes(tmpdir, b"\x80xx\nyy\n",
                     ["a", SH_DOWN, "\x7f", SAVE]), b"ay\n")
    check("undo restores it",
          edit_bytes(tmpdir, stray, ["a", SH_END, "\x7f", UNDO, SAVE]),
          b"a\x80\n")
    check("redo removes it again",
          edit_bytes(tmpdir, stray, ["a", SH_END, "\x7f", UNDO, REDO, SAVE]),
          b"a\n")
    check("the deletion is one undo step across rows",
          edit_bytes(tmpdir, b"one\ntwo\nthree\n",
                     [RIGHT, SH_DOWN, SH_DOWN, "\x7f", UNDO, SAVE]),
          b"one\ntwo\nthree\n")
    check("ordinary multibyte text is still removed whole",
          edit_bytes(tmpdir, "aéb\n".encode(),
                     [RIGHT, SH_RIGHT, "\x7f", SAVE]), b"ab\n")
    check("selecting off the end of the file works",
          edit_bytes(tmpdir, b"one\ntwo\n",
                     [DOWN, SH_DOWN, "\x7f", SAVE]), b"one\n\n")


def test_clipboard(tmpdir):
    print("\nclipboard: Ctrl-C/X/V copy, cut and paste the selection")
    sel_ab = [SH_RIGHT, SH_RIGHT]      # select "ab" from column 0

    check("copy then paste", edit(tmpdir, "abcd\n", sel_ab + [COPY, END, PASTE, SAVE]),
          "abcdab\n")
    check("cut removes the selection",
          edit(tmpdir, "abcd\n", sel_ab + [CUT, SAVE]), "cd\n")
    check("cut then paste at another spot",
          edit(tmpdir, "abcd\nef\n", sel_ab + [CUT, DOWN, END, PASTE, SAVE]),
          "cd\nefab\n")
    check("multi-line copy and paste",
          edit(tmpdir, "ab\ncd\n", [SH_DOWN, SH_RIGHT, SH_RIGHT, COPY, DOWN, PASTE, SAVE]),
          "ab\ncd\nab\ncd\n")

    # Editing keys consume the selection (replace-on-type).
    check("typing replaces selection",
          edit(tmpdir, "hello\n", [SH_RIGHT] * 5 + ["X", SAVE]), "X\n")
    check("backspace deletes selection",
          edit(tmpdir, "hello\n", [SH_RIGHT] * 5 + ["\x1b[3~", SAVE]), "\n")
    check("enter replaces selection",
          edit(tmpdir, "hello\n", [SH_RIGHT] * 5 + ["\r", SAVE]), "\n\n")

    # Copy keeps the selection alive, so the next edit still replaces it.
    check("copy keeps the selection",
          edit(tmpdir, "abcd\n", sel_ab + [COPY, "Z", SAVE]), "Zcd\n")

    # Each is a single undo step.
    check("cut undoes as one step",
          edit(tmpdir, "hello world\n", [SH_RIGHT] * 5 + [CUT, UNDO, SAVE]),
          "hello world\n")
    check("paste undoes as one step",
          edit(tmpdir, "ab\n", sel_ab + [COPY, END, PASTE, UNDO, SAVE]), "ab\n")

    # Pasting with an empty clipboard is a no-op, not a crash.
    check("paste of empty clipboard", edit(tmpdir, "hello\n", [PASTE, SAVE]),
          "hello\n")


# ------------------------------------------------- selection highlight ----

def test_selection_highlight(tmpdir):
    print("\nselection highlight: selected text is drawn in reverse video")

    def raw(body, keys, name="hl.txt"):
        path = os.path.join(tmpdir, name)
        with open(path, "wb") as fh:
            fh.write(body.encode("utf-8"))
        return run([OLLY, path], keys).decode("utf-8", "replace")

    # The status bar paints in reverse video too, but resets with ESC[m, so
    # ESC[27m -- which only the row highlight emits -- uniquely marks selected
    # buffer text. Selecting "abc" must wrap exactly those glyphs.
    sel = raw("abcd\n", [SH_RIGHT, SH_RIGHT, SH_RIGHT])
    check("selected glyphs are highlighted", "\x1b[7mabc\x1b[27m" in sel, True)
    check("highlight ends with a reverse-video reset", "\x1b[27m" in sel, True)
    check("unselected tail stays outside the highlight",
          "\x1b[7mabc\x1b[27md" in sel, True)

    # With no selection there is no reverse-video reset anywhere in the stream.
    plain = raw("abcd\n", ["\x0c"])  # Ctrl-L = full repaint
    check("no highlight without a selection", "\x1b[27m" in plain, False)

    # A multi-line selection highlights the top row's tail and the next row's
    # head as two independent reverse-video runs.
    multi = raw("abcd\nefgh\n", [SH_RIGHT, SH_DOWN, SH_RIGHT])
    check("multi-line: top row tail highlighted",
          "\x1b[7mabcd\x1b[27m" in multi, True)
    check("multi-line: next row head highlighted",
          "\x1b[7mef\x1b[27mgh" in multi, True)


# ------------------------------------------------------- osc 52 clipboard ----

def test_osc52_clipboard(tmpdir):
    print("\nosc52: copy/cut also set the system clipboard; paste is literal")

    def raw(body, keys, name="osc.txt"):
        path = os.path.join(tmpdir, name)
        with open(path, "wb") as fh:
            fh.write(body.encode("utf-8"))
        return run([OLLY, path], keys).decode("latin-1")

    # OSC 52 wraps the base64 of the clipboard: ESC ] 52 ; c ; <b64> BEL.
    # base64("ab") == "YWI=". Selecting the first two chars and copying must
    # push exactly that, so a terminal-native paste yields what was copied.
    o = raw("abcd\n", [SH_RIGHT, SH_RIGHT, COPY])
    check("copy emits an OSC 52 clipboard set", "\x1b]52;c;YWI=\x07" in o, True)

    # Cut pushes it too (and still deletes the selection).
    oc = raw("abcd\n", [SH_RIGHT, SH_RIGHT, CUT])
    check("cut emits an OSC 52 clipboard set", "\x1b]52;c;YWI=\x07" in oc, True)

    # A copy must not touch the buffer, and copy+paste still round-trips.
    check("copy leaves the buffer intact",
          edit(tmpdir, "abcd\n", [SH_RIGHT, SH_RIGHT, COPY, SAVE]), "abcd\n")
    check("copy then paste is unaffected",
          edit(tmpdir, "abcd\n", [SH_RIGHT, SH_RIGHT, COPY, END, PASTE, SAVE]),
          "abcdab\n")



# ------------------------------------------------------------- gutter ----

LINENUM = "\x15"  # Ctrl-U toggles the line-number gutter

# The gutter prefix as bytes: SGR-dimmed number, a space, the U+2502 bar and
# a reset. Output is decoded latin-1, so the bar is its three raw UTF-8 bytes.
GRAY, SEP, RST = "\x1b[90m", "\xe2\x94\x82", "\x1b[m"

def bracketed(text):
    return "\x1b[200~" + text + "\x1b[201~"


def test_paste(tmpdir):
    print("\npaste: pasted text is data, never commands")
    wait = 0.2

    def path_of(name, body=None):
        path = os.path.join(tmpdir, name)
        if body is not None:
            with open(path, "w") as fh:
                fh.write(body)
        return path

    def read(path):
        with open(path) as fh:
            return fh.read()

    # The mode is switched on, and always switched back off.
    path = path_of("paste-mode.txt", "x\n")
    check("bracketed paste is turned on", b"\x1b[?2004h" in run([OLLY, path], []), True)
    check("and off again on quit",
          b"\x1b[?2004l" in run([OLLY, path], ["\x11"]), True)
    pid, fd = pty.fork()
    if pid == 0:
        os.execve(OLLY, [OLLY, path], dict(os.environ, TERM="xterm"))
    time.sleep(0.3)
    os.kill(pid, signal.SIGTERM)
    out = b""
    while select.select([fd], [], [], 1.0)[0]:
        try:
            chunk = os.read(fd, 1 << 16)
        except OSError:
            break
        if not chunk:
            break
        out += chunk
    os.waitpid(pid, 0)
    os.close(fd)
    check("and off again on a fatal signal", b"\x1b[?2004l" in out, True)

    # What a paste puts in the buffer.
    check("text goes in at the cursor",
          edit(tmpdir, "ab\n", [RIGHT, bracketed("XY"), SAVE]), "aXYb\n")
    check("line breaks split lines",
          edit(tmpdir, "ab\n", [RIGHT, bracketed("1\n2\n3"), SAVE]), "a1\n2\n3b\n")
    check("CRLF is one line break",
          edit(tmpdir, "", [bracketed("1\r\n2"), SAVE]), "1\n2\n")
    check("CR alone is a line break",
          edit(tmpdir, "", [bracketed("1\r2"), SAVE]), "1\n2\n")
    check("tabs stay", edit(tmpdir, "", [bracketed("a\tb"), SAVE]), "a\tb\n")
    check("UTF-8 stays", edit(tmpdir, "", [bracketed("café あ"), SAVE]), "café あ\n")
    check("keys after it are keys again",
          edit(tmpdir, "", [bracketed("a") + "b", SAVE]), "ab\n")
    check("at the phantom row",
          edit(tmpdir, "ab\n", [DOWN, bracketed("c"), SAVE]), "ab\nc\n")
    check("it replaces a selection",
          edit(tmpdir, "abcd\n", [SH_RIGHT, SH_RIGHT, bracketed("Z"), SAVE]), "Zcd\n")
    check("it undoes as one step",
          edit(tmpdir, "ab\n", [bracketed("1\n2\n3"), UNDO, SAVE]), "ab\n")
    check("and redoes as one step",
          edit(tmpdir, "ab\n", [bracketed("1\n2\n3"), UNDO, REDO, SAVE]), "1\n2\n3ab\n")
    check("an empty paste does nothing",
          edit(tmpdir, "ab\n", [bracketed(""), SAVE]), "ab\n")
    long_line = "x" * 200000
    check("a very long line goes in quickly",
          edit(tmpdir, "", [bracketed(long_line), 0.5, SAVE]), long_line + "\n")

    # The end marker can arrive in pieces, or be merely imitated.
    check("an end marker split across reads still ends it",
          edit(tmpdir, "", ["\x1b[200~ab", 0.2, "cd\x1b[2", 0.2, "01~", "e", SAVE]),
          "abcde\n")
    check("something only like an end marker is data, without its ESC",
          edit(tmpdir, "", [bracketed("a\x1b[20xb"), SAVE]), "a[20xb\n")
    check("a paste whose end never comes gives the keyboard back",
          edit(tmpdir, "", ["\x1b[200~ab", 2.5, "c", SAVE]), "abc\n")

    # Control bytes can't act.
    path = path_of("paste-keys.txt", "original\n")
    out = run([OLLY, path], [bracketed("a\x13b\x11c\x1ad"), wait])
    check("Ctrl-S in a paste doesn't save", read(path), "original\n")
    check("and the drop is reported", b"dropped 3 control characters" in out, True)
    check("the rest of the text goes in",
          edit(tmpdir, "", [bracketed("a\x13b\x11c\x1ad"), SAVE]), "abcd\n")
    victim = path_of("victim.txt", "original\n")
    run([OLLY], [bracketed("payload" + SAVE + victim + "\r"), wait])
    check("a paste can't run Save As", read(victim), "original\n")

    # A paste only ever fills a prompt: it can't press Enter.
    path = path_of("paste-prompt.txt", "one two\n")
    out = run([OLLY, path], ["\x06", bracketed("two\r"), wait])
    check("a pasted Enter doesn't run a search",
          any(m.startswith("Found") for m in status_lines(out)), False)
    out = run([OLLY, path], ["\x06", bracketed("two\r"), wait, "\r", wait])
    check("the pasted text is the search term",
          any(m.startswith("Found") for m in status_lines(out)), True)
    target = path_of("named-by-paste.txt")
    run([OLLY], ["x", SAVE, bracketed(target + "\r"), wait])
    check("a pasted file name doesn't save", os.path.exists(target), False)
    run([OLLY], ["x", SAVE, bracketed(target + "\r"), wait, "\r", wait])
    check("until Enter is pressed", read(target), "x\n")
    existing = path_of("paste-existing.txt", "precious\n")
    run([OLLY], ["x", SAVE, existing, "\r", wait, bracketed("y\r"), wait])
    check("a paste can't answer an overwrite question",
          read(existing), "precious\n")

    # Nor does it decide anything or dismiss anything.
    path = path_of("paste-recovery.txt", "on disk\n")
    rec = recovery_path(path)
    with open(rec, "w") as fh:
        fh.write("rescued\n")
    out = run([OLLY, path], [bracketed("x"), wait])
    check("a paste doesn't dismiss the recovery prompt",
          b"Recovery skipped" in out, False)
    os.remove(rec)
    path = path_of("paste-dialog.txt", "x\n")
    out = run([OLLY, path], ["\x0f", wait, bracketed("x\r"), wait])
    check("a paste doesn't pick from the open dialog",
          b"Opened" in out, False)

    print("\nterminal replies: read whole, never typed")
    for label, reply in [("an OSC ended by BEL", "\x1b]10;rgb:1/2/3\x07"),
                         ("an OSC ended by ST", "\x1b]10;rgb:1/2/3\x1b\\"),
                         ("a DCS", "\x1bP1$r0m\x1b\\"),
                         ("an APC", "\x1b_data\x1b\\"),
                         ("a PM", "\x1b^data\x1b\\"),
                         ("an SOS", "\x1bXdata\x1b\\")]:
        check("%s inserts nothing" % label,
              edit(tmpdir, "ab\n", [reply, "X", SAVE]), "Xab\n")
    path = path_of("reply-keys.txt", "original\n")
    run([OLLY, path], ["X", "\x1b]l\x13\x11\x11\x11\x11\x07", wait])
    check("control bytes in a reply run nothing", read(path), "original\n")
    path = path_of("reply-prompt.txt", "one two\n")
    out = run([OLLY, path], ["\x06", "\x1b]10;rgb:1/2/3\x07", "two", "\r", wait])
    check("a reply doesn't cancel a prompt",
          any(m.startswith("Found") for m in status_lines(out)), True)
    check("a pause ends a string that never finishes",
          edit(tmpdir, "ab\n", ["\x1b]", 0.3, "X", SAVE]), "Xab\n")


def test_gutter(tmpdir):
    print("\ngutter: Ctrl-U shows a right-aligned line-number gutter behind a "
          "gray separator and shifts the text area right by its width")

    def raw(body, keys, name="g.txt", **kw):
        path = os.path.join(tmpdir, name)
        with open(path, "wb") as fh:
            fh.write(body.encode("utf-8"))
        return run([OLLY, path], keys, **kw).decode("latin-1")

    # Default off: text starts at screen column 1, no leading number.
    off = raw("alpha\nbeta\ngamma\n", [])
    check("off by default (row 1 is the text itself)", "\x1b[1;1Halpha" in off, True)
    check("off by default (no gutter number)", "\x1b[1;1H1 " in off, False)
    check("off by default (no gutter separator)", SEP in off, False)

    # The below-EOF tilde is tinted gray even with the gutter off, matching
    # the tilde drawn inside the gutter.
    off_t = raw("one\n", [])
    check("tilde is gray in no-gutter mode",
          "\x1b[2;1H" + GRAY + "~" + RST in off_t, True)

    # Toggle on: each row is prefixed by the line number right-aligned to the
    # digits of the largest line number, then " │ ": "1 │ alpha". The whole
    # gutter is gray and reset before the text.
    on = raw("alpha\nbeta\ngamma\n", [LINENUM])
    pre = GRAY + "%d " + SEP + " " + RST
    check("row 1 numbered", "\x1b[1;1H" + (pre % 1) + "alpha" in on, True)
    check("row 2 numbered", "\x1b[2;1H" + (pre % 2) + "beta" in on, True)
    check("row 3 numbered", "\x1b[3;1H" + (pre % 3) + "gamma" in on, True)

    # Toggling again reverts: the final paint has text at column 1 again.
    off2 = raw("alpha\nbeta\ngamma\n", [LINENUM, LINENUM])
    check("toggle back to off", "\x1b[1;1Halpha" in off2, True)

    # Two-digit line numbers widen the field and stay right-aligned (numrows
    # 12 -> a 2-digit field). Line 3 is padded with a leading space; line 10 is
    # not.
    body12 = "".join("A%02d\n" % i for i in range(1, 13))
    two = raw(body12, [LINENUM])
    check("single digit right-aligned in 2-wide field",
          "\x1b[3;1H" + GRAY + " 3 " + SEP + " " + RST + "A03" in two, True)
    check("double digit fills the field",
          "\x1b[10;1H" + GRAY + "10 " + SEP + " " + RST + "A10" in two, True)

    # The separator continues through the blank rows below EOF: a gray blank
    # field, the bar and the tilde, then reset.
    tilde = raw("one\n", [LINENUM])
    check("separator continues through below-EOF rows",
          "\x1b[2;1H" + GRAY + "  " + SEP + " ~" + RST in tilde, True)

    # ...and through the welcome screen: the separator row carries the tilde
    # and the centered banner follows in the text area (row 24 - 2 status rows,
    # screenrows/3 + 1 = 8).
    wel = raw("", [LINENUM])
    welrow = wel[wel.rfind("\x1b[8;1H") + len("\x1b[8;1H"):]
    check("separator continues through the welcome screen",
          welrow.startswith(GRAY + "  " + SEP + " ~" + RST), True)
    check("welcome banner follows the separator", "Olly editor" in welrow, True)

    # The cursor is pushed right by exactly the gutter width (digit + " │ ").
    a = cursor_col(run([OLLY, _gpath(tmpdir, "hello\n", "c1.txt")], [END]))
    b = cursor_col(run([OLLY, _gpath(tmpdir, "hello\n", "c2.txt")],
                       [LINENUM, END]))
    check("cursor shifted by gutter width", b - a, 4)

    # Wide glyphs still count as two columns *plus* the gutter offset, so the
    # cursor lands past the full display width and the gutter (not the byte
    # count) -- the two width adjustments compose.
    w = cursor_col(run([OLLY, _gpath(tmpdir, "\u3042\u3042\n", "c3.txt")],
                       [LINENUM, END]))
    check("gutter + wide-glyph width compose on the cursor", w, 9)

    # A selection highlight composes with the gutter: the gray number and its
    # separator precede the reverse-video run, which is emitted from the text
    # columns exactly as when the gutter is off.
    sel = raw("abcd\n", [LINENUM, SH_RIGHT, SH_RIGHT])
    check("gutter and selection highlight coexist",
          "\x1b[1;1H" + (pre % 1) + "\x1b[7mab\x1b[27mcd" in sel, True)


def _gpath(tmpdir, body, name):
    path = os.path.join(tmpdir, name)
    with open(path, "wb") as fh:
        fh.write(body.encode("utf-8"))
    return path


# --------------------------------------------------------------- help ----

HELP = "\x1f"  # Ctrl-?

def test_help(tmpdir):
    print("\nhelp: documents every keybind; two columns wide, one narrow")
    path = os.path.join(tmpdir, "help.txt")
    with open(path, "w") as fh:
        fh.write("x\n")

    def out(cols, rows=40, keys=(HELP,)):
        return run([OLLY, path], list(keys), rows=rows, cols=cols).decode("utf-8", "replace")

    wide = out(cols=80)
    check("help has a title", "Keyboard Reference" in wide, True)
    # Every keybinding and group heading must be documented somewhere.
    for token in ["FILES", "MOVEMENT", "SELECTION", "EDITING",
                  "FIND & REPLACE", "CLIPBOARD", "HISTORY", "VIEW",
                  "Ctrl-S", "Ctrl-Q", "Ctrl-?", "Ctrl-G", "Ctrl-F", "Ctrl-N",
                  "Ctrl-P", "Ctrl-T", "Ctrl-R", "Ctrl-Z", "Ctrl-Y", "Ctrl-C",
                  "Ctrl-X", "Ctrl-V", "Ctrl-L", "Ctrl-U", "Shift+Arrows", "PgUp/PgDn",
                  "Home/End", "Bksp/Ctrl-H", "Enter accepts", "Esc cancels"]:
        check("help lists %s" % token, token in wide, True)

    # Wide screens use the two-column layout; narrow ones fall back to one.
    check("wide uses two columns", "FILES" in wide and "CLIPBOARD" in wide, True)
    narrow = out(cols=48)
    check("narrow still shows everything",
          "FILES" in narrow and "Ctrl-V" in narrow, True)

    # A short screen gains a scroll hint (content taller than the screen).
    short = out(cols=80, rows=8)
    check("short screen offers scrolling", "scroll" in short, True)

    # Two-column means a single physical row carries a left and a right group
    # title together; one-column never does. help_row composes each row into one
    # write, so splitting the stream at every row-set cursor move isolates one
    # physical row per fragment.
    def two_col(text):
        return any("FILES" in seg and "FIND & REPLACE" in seg
                   for seg in re.split(r"\x1b\[\d+;\d+H", text))

    check("wide help is two columns", two_col(wide), True)
    check("narrow help is one column", two_col(narrow), False)

    # Resizing while help is open must reflow it live, not keep the size it
    # opened at. Open wide, then shrink below the two-column threshold; the last
    # repaint (taken after the final full-screen clear) is the post-resize one.
    live = run([OLLY, path], [HELP, (24, 40)],
               rows=24, cols=100).decode("utf-8", "replace")
    check("live resize: two columns while wide", two_col(live), True)
    last = live.rsplit("\x1b[2J", 1)[-1]
    check("live resize: still help after the resize",
          "Keyboard Reference" in last, True)
    check("live resize: reflowed to one column when narrow",
          two_col(last), False)
    check("live resize: content survives the reflow", "FILES" in last, True)


# ---------------------------------------------------------- file format ----

def test_line_endings(tmpdir):
    print("\nfile format: line endings and final newline are preserved")
    # Regression: CRLF was rewritten to LF, and a missing final newline was
    # added, so a Windows-origin file showed as entirely modified in git.
    check("a CRLF file stays CRLF",
          edit_bytes(tmpdir, b"one\r\ntwo\r\n", [SAVE]), b"one\r\ntwo\r\n")
    check("editing a CRLF file keeps CRLF",
          edit_bytes(tmpdir, b"one\r\ntwo\r\n", ["X", SAVE]),
          b"Xone\r\ntwo\r\n")
    check("a missing final newline stays missing",
          edit_bytes(tmpdir, b"no newline", [SAVE]), b"no newline")
    check("an LF file stays LF", edit_bytes(tmpdir, b"a\nb\n", [SAVE]),
          b"a\nb\n")
    for label, body in [("an extra CR before CRLF", b"abc\r\r\n"),
                        ("several", b"abc\r\r\r\nnext\n"),
                        ("a CR before LF on one line of many", b"a\nb\r\nc\n"),
                        ("a CR at the end with no newline", b"end\r"),
                        ("a line of only CRs", b"\r\r\n\r\n"),
                        ("CRs within a line", b"a\rb\rc\n")]:
        check("%s survives a save" % label,
              edit_bytes(tmpdir, body, ["Z", "\x7f", SAVE]), body)

    work = tempfile.mkdtemp(dir=tmpdir)
    cwd = os.getcwd()
    os.chdir(work)
    try:
        run([OLLY, "new.txt"], ["hi", SAVE])
        with open(os.path.join(work, "new.txt"), "rb") as fh:
            check("a brand-new file is saved with LF and a trailing newline",
                  fh.read(), b"hi\n")
    finally:
        os.chdir(cwd)


# ------------------------------------------------------------ recovery ----

def test_signal_while_waiting(tmpdir):
    print("\nsignals: a prompt or dialog can't hold up a fatal signal")
    rec_dir = os.path.realpath(tempfile.mkdtemp(dir=tmpdir))
    os.chmod(rec_dir, 0o700)
    path = os.path.join(tmpdir, "waiting.txt")

    def hang_up(argv, keys):
        """Close the terminal, as closing its window does. Returns the wait
        status, or None if the program was still running 3 seconds later."""
        pid, fd = pty.fork()
        if pid == 0:
            os.execve(argv[0], argv, dict(os.environ, TERM="xterm"))
        fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 80, 0, 0))

        def drain():
            while select.select([fd], [], [], 0.05)[0]:
                try:
                    if not os.read(fd, 1 << 20):
                        return
                except OSError:
                    return
        time.sleep(0.3)
        drain()
        for key in keys:
            os.write(fd, key.encode())
            time.sleep(0.06)
            drain()
        os.close(fd)
        deadline = time.time() + 3
        while time.time() < deadline:
            done, wstatus = os.waitpid(pid, os.WNOHANG)
            if done:
                return wstatus
            time.sleep(0.05)
        os.kill(pid, signal.SIGKILL)
        os.waitpid(pid, 0)
        return None

    def recovered():
        found = [f for f in os.listdir(rec_dir) if not f.endswith(".meta")]
        body = None
        if found:
            with open(os.path.join(rec_dir, found[0])) as fh:
                body = fh.read()
        for name in os.listdir(rec_dir):
            os.remove(os.path.join(rec_dir, name))
        return body

    def killed_by(wstatus, sig):
        return (wstatus is not None and os.WIFSIGNALED(wstatus)
                and os.WTERMSIG(wstatus) == sig)

    def ended_by_hangup(wstatus):
        # Usually SIGHUP. Under load a read can fail with EIO just before it
        # lands, which exits through die() and saves the work the same way.
        return killed_by(wstatus, signal.SIGHUP) or (
            wstatus is not None and os.WIFEXITED(wstatus)
            and os.WEXITSTATUS(wstatus) == 1)

    saved_dir = os.environ["OLLY_RECOVERY_DIR"]
    os.environ["OLLY_RECOVERY_DIR"] = rec_dir
    try:
        for label, argv_name, keys, want in [
                ("the search prompt", True, ["dirty", "\x06"], "dirtyoriginal\n"),
                ("the go-to-line prompt", True, ["dirty", GOTO], "dirtyoriginal\n"),
                ("the replace prompt", True, ["dirty", REPLACE], "dirtyoriginal\n"),
                ("a half-typed prompt", True, ["dirty", "\x06", "abc"],
                 "dirtyoriginal\n"),
                ("the Save As prompt", False, ["dirty", SAVE], "dirty\n"),
                ("no prompt at all", True, ["dirty"], "dirtyoriginal\n")]:
            argv = [OLLY, path] if argv_name else [OLLY]
            with open(path, "w") as fh:
                fh.write("original\n")
            st = hang_up(argv, keys)
            check("closing the terminal in %s ends Olly" % label,
                  ended_by_hangup(st), True)
            check("and keeps the work", recovered(), want)
            st = run_until_signal(argv, signal.SIGTERM, keys=keys)[3]
            check("SIGTERM in %s ends Olly" % label,
                  killed_by(st, signal.SIGTERM), True)
            check("and keeps the work", recovered(), want)

        # These need a clean buffer or none, so there is nothing to recover.
        with open(path, "w") as fh:
            fh.write("original\n")
        for label, keys in [("the open dialog", ["\x0f"]),
                            ("the help screen", ["\x1f"])]:
            check("closing the terminal in %s ends Olly" % label,
                  ended_by_hangup(hang_up([OLLY, path], keys)), True)
            st = run_until_signal([OLLY, path], signal.SIGTERM, keys=keys)[3]
            check("SIGTERM in %s ends Olly" % label,
                  killed_by(st, signal.SIGTERM), True)
    finally:
        os.environ["OLLY_RECOVERY_DIR"] = saved_dir


def test_recovery(tmpdir):
    print("\nrecovery: a signal with unsaved changes writes a recovery file")
    path = os.path.join(tmpdir, "doc.txt")
    with open(path, "w") as fh:
        fh.write("original\n")
    rec = recovery_path(path)

    # Regression/feature: work used to vanish when a signal killed the editor.
    run_until_signal([OLLY, path], signal.SIGTERM, keys=["HELLO"])
    check("recovery file is created", os.path.exists(rec), True)
    if os.path.exists(rec):
        with open(rec) as fh:
            check("recovery file holds the unsaved buffer",
                  fh.read(), "HELLOoriginal\n")
        with open(rec + ".meta") as fh:
            check("recovery metadata names the target", fh.read(),
                  os.path.realpath(path) + "\n")
        os.remove(rec)
        os.remove(rec + ".meta")

    with open(rec, "w") as fh:
        fh.write("stale\n")
    run([OLLY, path], ["X", SAVE])
    check("a successful save clears the recovery file",
          os.path.exists(rec), False)

    run_until_signal([OLLY, path], signal.SIGTERM)
    check("no recovery file when nothing is unsaved",
          os.path.exists(rec), False)


def test_recovery_prompt(tmpdir):
    print("\nrecovery: startup offers to restore data left by a crash")
    path = os.path.join(tmpdir, "doc.txt")
    rec = recovery_path(path)

    def setup():
        with open(path, "w") as fh:
            fh.write("on disk\n")
        with open(rec, "w") as fh:
            fh.write("rescued\n")

    setup()
    out, _ = run([OLLY, path], [], status=True)
    check("a leftover recovery file triggers a restore prompt",
          any("R = restore" in m for m in status_lines(out)), True)
    check("the recovered data is visible to no keystroke yet",
          b"rescued" in out, False)

    os.remove(rec)
    out, _ = run([OLLY, path], [], status=True)
    check("no prompt when there is no recovery file",
          any("restore" in m for m in status_lines(out)), False)
    setup()

    # Any other key continues with the on-disk file; the recovery file then
    # disappears on quit exactly as it always did.
    out = run([OLLY, path], [DOWN, "\x11"])
    check("dismissing the prompt keeps the on-disk buffer",
          b"on disk" in out, True)
    check("and says when the recovery data goes",
          b"Recovery skipped: deleted when you save or quit" in out, True)
    check("a dismissed recovery file is removed on quit",
          os.path.exists(rec), False)

    setup()
    with open(rec + ".meta", "w") as fh:
        fh.write(os.path.join(tmpdir, "other.txt") + "\n")
    out = run([OLLY, path], [], status=True)[0]
    check("mismatched recovery metadata is ignored",
          any("R = restore" in m for m in status_lines(out)), False)
    os.remove(rec)
    os.remove(rec + ".meta")

    setup()
    out = run([OLLY, path], ["r", SAVE, "\x11"])
    with open(path) as fh:
        body = fh.read()
    check("R loads the recovered data and Ctrl-S saves it",
          body, "rescued\n")
    check("saving after a restore removes the recovery file",
          os.path.exists(rec), False)
    check("the restore announces itself in the status bar",
          any("Restored unsaved changes" in m for m in status_lines(out)),
          True)

    setup()
    out = run([OLLY, path], ["r", "\x11"])
    check("a restored buffer counts as unsaved work (quit warns)",
          any("unsaved" in m.lower() for m in status_lines(out)), True)

    setup()
    run([OLLY, path], ["r", "\x11", "\x11", "\x11", "\x11"])
    check("quitting a restored buffer without saving cleans up anyway",
          os.path.exists(rec), False)

    # The on-disk file having vanished since the crash must not stop the
    # restore: the recovery data is all that is left of it.
    os.remove(path)
    with open(rec, "w") as fh:
        fh.write("rescued\n")
    run([OLLY, path], ["r", SAVE, "\x11"])
    with open(path) as fh:
        body = fh.read()
    check("restore recreates a file that no longer exists",
          body, "rescued\n")


def test_recovery_location(tmpdir):
    print("\nrecovery: the real location, without the test override")
    base = tempfile.mkdtemp(dir=tmpdir)

    def with_env(home, state, fn):
        saved = {k: os.environ.get(k)
                 for k in ("HOME", "XDG_STATE_HOME", "OLLY_RECOVERY_DIR")}
        os.environ.update(HOME=home, XDG_STATE_HOME=state, OLLY_RECOVERY_DIR="")
        try:
            return fn()
        finally:
            for key, value in saved.items():
                if value is None:
                    os.environ.pop(key, None)
                else:
                    os.environ[key] = value

    def files_under(root):
        return sorted(os.path.relpath(os.path.join(r, f), root)
                      for r, _, fs in os.walk(root) for f in fs)

    def mode(path):
        return os.stat(path).st_mode & 0o777

    def crash_and_restore(label, home, state, root, rel_dir):
        path = os.path.join(base, label + ".txt")
        with open(path, "w") as fh:
            fh.write("on disk\n")

        def go():
            run_until_signal([OLLY, path], signal.SIGTERM, keys=["SAVED-"])
            found = files_under(root)
            check("%s: a crash leaves recovery files" % label,
                  [os.path.dirname(f) for f in found], [rel_dir, rel_dir])
            if found:
                rec = os.path.join(root, found[0])
                check("%s: the recovery file is private" % label, mode(rec), 0o600)
                check("%s: its directory is private" % label,
                      mode(os.path.dirname(rec)), 0o700)
            out = run([OLLY, path], ["r", 0.1, SAVE, 0.2])
            check("%s: the next open offers it" % label, b"R = restore" in out, True)
            with open(path) as fh:
                check("%s: restoring brings the work back" % label,
                      fh.read(), "SAVED-on disk\n")
            check("%s: saving clears it" % label, files_under(root), [])
        with_env(home, state, go)

    recovery_rel = os.path.join(".local", "state", "olly", "recovery")

    # The usual setup, and what used to turn recovery off.
    home = os.path.join(base, "h755")
    os.makedirs(os.path.join(home, ".local", "state"))
    os.chmod(home, 0o700)
    os.chmod(os.path.join(home, ".local"), 0o755)
    os.chmod(os.path.join(home, ".local", "state"), 0o755)
    crash_and_restore("state755", home, "", home, recovery_rel)
    check("an existing parent directory keeps its mode",
          mode(os.path.join(home, ".local", "state")), 0o755)

    # Nothing there yet, under a home that isn't private itself.
    home = os.path.join(base, "fresh")
    os.makedirs(home)
    os.chmod(home, 0o755)
    crash_and_restore("fresh", home, "", home, recovery_rel)
    check("a home directory keeps its mode", mode(home), 0o755)

    state = os.path.join(base, "xdg")
    os.makedirs(state)
    os.chmod(state, 0o755)
    crash_and_restore("xdg", os.path.join(base, "unused"), state, state,
                      os.path.join("olly", "recovery"))

    # Olly's own directories must still be private, and not silently.
    home = os.path.join(base, "public")
    public = os.path.join(home, ".local", "state", "olly")
    os.makedirs(public)
    os.chmod(public, 0o755)
    path = os.path.join(base, "public.txt")
    with open(path, "w") as fh:
        fh.write("x\n")

    def public_dir():
        out = run([OLLY, path], [])
        check("a non-private recovery directory is reported",
              b"Crash recovery off, needs mode 700" in out, True)
        run_until_signal([OLLY, path], signal.SIGTERM, keys=["X"])
        check("and is not written to", files_under(home), [])
        check("or changed", mode(public), 0o755)
    with_env(home, "", public_dir)

    def nowhere():
        out = run([OLLY, path], [])
        check("having nowhere to keep recovery files is reported",
              b"Crash recovery off: no HOME" in out, True)
    with_env("", "", nowhere)

    home = os.path.join(base, "normal")
    os.makedirs(home)

    def normal():
        out = run([OLLY, path], [])
        check("no warning when recovery works",
              b"Crash recovery off" in out, False)
        check("and the usual help line shows", b"HELP:" in out, True)
    with_env(home, "", normal)


def test_recovery_identity(tmpdir):
    print("\nrecovery: data belongs to one file, however it was named")
    base = os.path.realpath(tempfile.mkdtemp(dir=tmpdir))
    rec_dir = os.path.join(base, "rec")
    os.makedirs(rec_dir, mode=0o700)
    a_dir, b_dir = os.path.join(base, "a"), os.path.join(base, "b")
    os.makedirs(a_dir)
    os.makedirs(b_dir)
    a, b = os.path.join(a_dir, "notes.txt"), os.path.join(b_dir, "notes.txt")

    def setup():
        for name in os.listdir(rec_dir):
            os.remove(os.path.join(rec_dir, name))
        for path, body in ((a, "secret\n"), (b, "public\n")):
            with open(path, "w") as fh:
                fh.write(body)

    def recovery_files():
        return sorted(f for f in os.listdir(rec_dir) if not f.endswith(".meta"))

    def offered(where, name):
        os.chdir(where)
        return b"R = restore" in run([OLLY, name], [])

    def crash(where, name, keys):
        os.chdir(where)
        run_until_signal([OLLY, name], signal.SIGTERM, keys=keys)

    def read(path):
        with open(path) as fh:
            return fh.read()

    cwd = os.getcwd()
    saved_dir = os.environ["OLLY_RECOVERY_DIR"]
    os.environ["OLLY_RECOVERY_DIR"] = rec_dir
    try:
        # The same name in two directories is two files.
        setup()
        crash(a_dir, "notes.txt", ["TYPED-"])
        check("a crash leaves one recovery file", len(recovery_files()), 1)
        with open(os.path.join(rec_dir, recovery_files()[0] + ".meta")) as fh:
            check("its metadata holds the absolute path", fh.read(), a + "\n")
        check("the same name elsewhere is not offered it",
              offered(b_dir, "notes.txt"), False)

        os.chdir(b_dir)
        run([OLLY, "notes.txt"], ["X", SAVE, 0.2, "\x11"])
        check("saving that other file keeps the recovery data",
              len(recovery_files()), 1)
        check("and it gets none of the text", read(b), "Xpublic\n")
        run_until_signal([OLLY, "notes.txt"], signal.SIGTERM, keys=["B-"])
        check("a crash there gets its own recovery file",
              len(recovery_files()), 2)

        os.chdir(a_dir)
        run([OLLY, "notes.txt"], ["r", 0.1, SAVE, 0.2])
        check("the right file still restores", read(a), "TYPED-secret\n")
        os.chdir(b_dir)
        run([OLLY, "notes.txt"], ["r", 0.1, SAVE, 0.2])
        check("and so does the other", read(b), "B-Xpublic\n")
        check("each save clears its own", recovery_files(), [])

        # One file is one file, however it is spelled.
        setup()
        crash(a_dir, "notes.txt", ["TYPED-"])
        link = os.path.join(base, "link.txt")
        os.symlink(a, link)
        for label, where, name in (
                ("an absolute path", b_dir, a),
                ("a relative path from elsewhere", base, os.path.join("a", "notes.txt")),
                ("a path through ..", b_dir, os.path.join("..", "a", "notes.txt")),
                ("a symlink", base, "link.txt")):
            check("the recovery data is offered through %s" % label,
                  offered(where, name), True)

        # Files that don't exist yet.
        setup()
        crash(a_dir, "brand-new.txt", ["N"])
        check("a new file's data is found by its absolute path",
              offered(b_dir, os.path.join(a_dir, "brand-new.txt")), True)
        check("but not by the same name elsewhere",
              offered(b_dir, "brand-new.txt"), False)

        setup()
        missing = os.path.join("no", "such", "x.txt")
        crash(a_dir, missing, ["N"])
        check("a missing directory is still found from the same place",
              offered(a_dir, missing), True)
        check("but not from another", offered(b_dir, missing), False)

        setup()
        crash(a_dir, "/no-such-olly-test-file", ["N"])
        with open(os.path.join(rec_dir, recovery_files()[0] + ".meta")) as fh:
            check("a new file at the root gets a clean path", fh.read(),
                  "/no-such-olly-test-file\n")
    finally:
        os.environ["OLLY_RECOVERY_DIR"] = saved_dir
        os.chdir(cwd)


# ------------------------------------------------------------ command ----

def test_cli_args(tmpdir):
    print("\ncommand line: --version, +line, and ignored extra arguments")
    path = os.path.join(tmpdir, "five.txt")
    with open(path, "w") as fh:
        fh.write("one\ntwo\nthree\nfour\nfive\n")

    def cursor_row(out):
        text = out.decode("latin-1")
        m = re.findall(r"\x1b\[(\d+);(\d+)H", text)
        return int(m[-1][0]) if m else None

    out, st = run([OLLY, "--version"], [], status=True)
    check("--version prints the version and exits cleanly",
          out.strip().decode().startswith("olly 1."), True)
    check("--version exits with status 0", os.WIFEXITED(st)
          and os.WEXITSTATUS(st) == 0, True)
    out, _ = run([OLLY, "-v"], [], status=True)
    check("-v is the short form", out.strip().decode().startswith("olly "),
          True)

    check("+N opens with the cursor on that line",
          cursor_row(run([OLLY, path, "+3"], [])), 3)
    check("+N also works before the file name",
          cursor_row(run([OLLY, "+2", path], [])), 2)
    check("+1 lands on the first line",
          cursor_row(run([OLLY, path, "+1"], [])), 1)
    check("a line past the end clamps to the last row",
          cursor_row(run([OLLY, path, "+999"], [])), 5)
    check("a high line scrolls the last row into view",
          b"five" in run([OLLY, path, "+999"], []), True)
    # "+x" is not a line request: as the file it opens, as an extra it warns.
    out, _ = run([OLLY, path, "+x"], [], status=True)
    check("+x is not swallowed as a line request",
          any("+x" in m for m in status_lines(out)), True)

    # An argument beyond the file is reported rather than silently dropped.
    extra = os.path.join(tmpdir, "other.txt")
    out, _ = run([OLLY, path, extra], [], status=True)
    msgs = status_lines(out)
    check("an extra argument warns on the status bar",
          any("extra argument" in m for m in msgs), True)
    check("the warning names the ignored argument",
          any("other.txt" in m for m in msgs), True)
    out, _ = run([OLLY, path, extra, extra, extra], [], status=True)
    check("several extras are counted",
          any("3 extra arguments" in m for m in status_lines(out)), True)

    # With no file at all, +N just starts an empty buffer at the top.
    out, _ = run([OLLY, "+50"], [], status=True)
    check("+N with no file opens an empty buffer without complaint",
           any("Warning" in m for m in status_lines(out)), False)


# ---------------------------------------------------------------- open ----

def test_open_dialog(tmpdir):
    print("\nopen dialog: Ctrl-O browses from the working directory")
    OPEN = "\x0f"
    cwd = os.getcwd()
    # A private directory: the browser lists its cwd, so leftover files from
    # other tests in the shared tmpdir would shift the list positions.
    d = tempfile.mkdtemp(dir=tmpdir)
    try:
        os.chdir(d)
        os.mkdir(os.path.join(d, "sub"))
        with open(os.path.join(d, "sub", "inner.txt"), "w") as fh:
            fh.write("inner body\n")
        alpha = os.path.join(d, "alpha.txt")
        zeta = os.path.join(d, "zeta.txt")
        with open(alpha, "w") as fh:
            fh.write("alpha body\n")
        with open(zeta, "w") as fh:
            fh.write("zeta body\n")

        # List order: ".." first, then the directory, then files.
        out = run([OLLY], [OPEN])
        check("Ctrl-O opens the file browser", b"Open File" in out, True)
        check("the browser starts in the working directory",
              d.encode() in out, True)
        check("directories are marked and files listed",
              b"sub/" in out and b"alpha.txt" in out, True)
        check("the directory sorts before the files",
              out.find(b"sub") < out.find(b"alpha.txt"), True)
        check("'..' is offered as the way back up", b"../" in out, True)

        out = run([OLLY], [OPEN, DOWN, DOWN, "\r"])
        check("Enter on a file opens it", b"alpha body" in out, True)
        check("the status bar reports the opened file",
              any("Opened" in m and "alpha.txt" in m
                  for m in status_lines(out)), True)

        out = run([OLLY], [OPEN, DOWN, "\r"])
        check("Enter on a directory descends into it",
              b"inner.txt" in out, True)
        out = run([OLLY], [OPEN, DOWN, "\r", "\r"])
        check("'..' climbs back out", b"alpha.txt" in out, True)
        out = run([OLLY], [OPEN, DOWN, "\r", DOWN, "\r"])
        check("a file two levels deep opens", b"inner body" in out, True)

        out = run([OLLY, zeta], [OPEN, "\x1b"])
        check("Esc closes the dialog without opening anything",
              any("Opened" in m for m in status_lines(out)), False)
        check("the original buffer survives the cancel",
              b"zeta body" in out, True)

        out = run([OLLY, zeta], ["X", OPEN])
        check("unsaved changes refuse the dialog outright",
              any("Open aborted" in m and "unsaved" in m
                  for m in status_lines(out)), True)
        check("and the browser never opens", b"Open File" in out, False)

        # After the switch, writes and history belong to the new file.
        run([OLLY, alpha], [OPEN, DOWN, DOWN, DOWN, "\r", "!", SAVE,
                            "\x11"])
        with open(alpha) as fh:
            check("the switch leaves the old file alone",
                  fh.read(), "alpha body\n")
        with open(zeta) as fh:
            check("the new file takes the edit", fh.read(), "!zeta body\n")

        # A pristine target, so the expected undo result is unambiguous.
        beta = os.path.join(d, "beta.txt")
        with open(beta, "w") as fh:
            fh.write("beta body\n")
        # beta is list index 3: "..", sub/, alpha.txt, beta.txt.
        run([OLLY, alpha], [OPEN, DOWN, DOWN, DOWN, "\r", "!", UNDO, SAVE,
                            "\x11"])
        with open(beta) as fh:
            check("undo does not cross the switch back to the old buffer",
                  fh.read(), "beta body\n")
    finally:
        os.chdir(cwd)


# --------------------------------------------------------- robustness ----

def test_directory_refused(tmpdir):
    print("\nrobustness: a directory is refused, not opened as a buffer")
    d = tempfile.mkdtemp(dir=tmpdir)
    _, st = run([OLLY, d], [SAVE, "\x11\x11\x11\x11"], status=True)
    check("opening a directory exits with an error",
          os.WIFEXITED(st) and os.WEXITSTATUS(st) == 1, True)

    print("\nrobustness: only regular files open")
    wait = 0.2

    def exits_with_error(argv_file):
        out, st = run([OLLY, argv_file], [wait], status=True, settle=0.2)
        return os.WIFEXITED(st) and os.WEXITSTATUS(st) == 1, out

    fifo = os.path.join(d, "afifo")
    os.mkfifo(fifo)
    ended, out = exits_with_error(fifo)
    check("a FIFO is refused instead of hanging", ended, True)
    check("and says why", b"Not a regular file" in out, True)
    link = os.path.join(d, "alink")
    os.symlink(fifo, link)
    check("so is a symlink to one", exits_with_error(link)[0], True)
    check("so is an endless device", exits_with_error("/dev/zero")[0], True)
    check("so is an empty one", exits_with_error("/dev/null")[0], True)

    good = os.path.join(d, "real.txt")
    with open(good, "w") as fh:
        fh.write("real body\n")
    os.symlink(good, os.path.join(d, "goodlink"))
    out, st = run([OLLY, os.path.join(d, "goodlink")], [], status=True)
    check("a symlink to a regular file still opens", b"real body" in out, True)

    # Picking one in the dialog keeps the session and the current buffer.
    browse = tempfile.mkdtemp(dir=tmpdir)
    os.mkfifo(os.path.join(browse, "afifo"))
    secret = os.path.join(browse, "noperm")
    with open(secret, "w") as fh:
        fh.write("x\n")
    os.chmod(secret, 0)
    OPEN = "\x0f"
    cwd = os.getcwd()
    os.chdir(browse)
    try:
        for label, keys, want in [
                ("a FIFO", [OPEN, wait, DOWN, "\r", wait], b"Not a regular file"),
                ("an unreadable file", [OPEN, wait, DOWN, DOWN, "\r", wait],
                 b"Permission denied")]:
            if label == "an unreadable file" and os.geteuid() == 0:
                continue
            out, st = run([OLLY, good], keys, status=True)
            check("%s in the dialog doesn't end the session" % label,
                  os.WIFSIGNALED(st), True)
            check("and says why", b"Can't open" in out and want in out, True)
            check("and the buffer stays", b"real body" in out, True)
            run([OLLY, good], keys + ["X", SAVE, wait])
            with open(good) as fh:
                check("and saves go to the same file", fh.read(), "Xreal body\n")
            with open(good, "w") as fh:
                fh.write("real body\n")
    finally:
        os.chdir(cwd)

    if os.geteuid() != 0:
        ended, out = exits_with_error(secret)
        check("an unreadable file named at startup is refused", ended, True)
        check("and says why", b"Permission denied" in out, True)


# ---------------------------------------------------------------- undo ----

def test_undo(tmpdir):
    print("\nundo: a buffer undone to the start matches the original")
    undo = "\x1a"
    cases = [
        ("typed run undoes as one step", "hello world\n", ["abc"], 1),
        ("enter at column 0", "hello world\n", ["\r"], 1),
        ("enter mid-line", "hello world\n", [RIGHT * 3, "\r"], 1),
        ("backspace joining lines", "one\ntwo\n", [DOWN, "\x7f"], 1),
        ("delete joining lines", "one\ntwo\n", [END, "\x1b[3~"], 1),
        ("backspace run", "hello\n", [END, "\x7f\x7f\x7f"], 1),
        ("mixed edits", "abc\ndef\n", ["x", "\r", "y", DOWN, "z"], 5),
    ]
    for label, original, keys, undos in cases:
        check(label, edit(tmpdir, original, keys + [undo] * undos + [SAVE]),
              original)


def test_undo_cap(tmpdir):
    print("\nundo: history evicts its oldest steps past the cap")
    path = os.path.join(tmpdir, "cap.txt")
    once = [REPLACE, "x", "\r", "Q", "\r", "n", "\r"]

    def play(keys, env=None):
        with open(path, "wb") as fh:
            fh.write(b"x x x\n")
        run([OLLY, path], keys, env=env)
        with open(path, "rb") as fh:
            return fh.read()

    # Each replace-next stores two entries, so OLLY_UNDO_STEPS=2 keeps only
    # the last replacement. Reaching past the cap reports exhaustion instead
    # of undoing, and everything the cap evicted stays applied.
    capped = {"OLLY_UNDO_STEPS": "2"}
    check("capped history undoes only the kept steps",
          play(once * 3 + [UNDO, UNDO, SAVE], capped), b"Q Q x\n")
    check("undoing past the cap reports nothing left",
          play(once * 3 + [UNDO, UNDO, UNDO, SAVE], capped), b"Q Q x\n")
    check("uncapped, the same session undoes every step",
          play(once * 3 + [UNDO, UNDO, UNDO, SAVE]), b"x x x\n")


# ------------------------------------------------ control bytes on screen ----

CTRL_MARK = b"\x1b[7m?\x1b[27m"


def test_control_bytes(tmpdir):
    print("\ncontrol bytes: a file can never send commands to the terminal")

    def shown(body, keys=()):
        path = os.path.join(tmpdir, "ctl.txt")
        with open(path, "wb") as fh:
            fh.write(body)
        return run([OLLY, path], list(keys))

    def col_at_end(body):
        path = os.path.join(tmpdir, "ctlcol.txt")
        with open(path, "wb") as fh:
            fh.write(body)
        return cursor_col(run([OLLY, path], [END]))

    for label, body, forbidden in [
            ("window title", b"a\x1b]0;PWNED\x07b\n", b"\x1b]0;"),
            ("system clipboard", b"a\x1b]52;c;UFdORUQ=\x07b\n", b"\x1b]52"),
            ("cursor move", b"a\x1b[5;5Hfake\n", b"\x1b[5;5H"),
            ("terminal query", b"a\x1b[6nb\n", b"\x1b[6n"),
            ("device control string", b"a\x1bP$qm\x1b\\b\n", b"\x1bP"),
            ("bell", b"a\x07b\n", b"\x07"),
            ("backspace", b"abc\x08\x08xy\n", b"\x08"),
            ("carriage return", b"abc\rdef\n", b"abc\rdef"),
            ("encoded C1 CSI", b"a\xc2\x9b31mb\n", b"\xc2\x9b"),
            ("raw C1 CSI byte", b"a\x9b31mb\n", b"\x9b"),
            ("overlong ESC", b"a\xc0\x9b[2Jb\n", b"\xc0\x9b"),
            ("invalid lead hiding a C1 byte", b"a\xf8\x9b\x80\x80b\n", b"\xf8"),
            ("DEL", b"a\x7fb\n", b"\x7f")]:
        out = shown(body)
        check("%s stays off the terminal" % label, forbidden in out, False)
        check("%s is drawn as a mark" % label, CTRL_MARK in out, True)

    check("a control byte shows as a one-cell mark in place",
          b"a" + CTRL_MARK + b"b" in shown(b"a\x01b\n"), True)
    check("a mark inside a selection is drawn in the opposite video",
          b"\x1b[7ma\x1b[27m?\x1b[7m\x1b[27mb"
          in shown(b"a\x01b\n", [SH_RIGHT, SH_RIGHT]), True)
    check("no marks on ordinary text",
          CTRL_MARK in shown("café あ é\tx\n".encode()), False)
    check("ordinary UTF-8 reaches the terminal unchanged",
          "café あ é".encode() in shown("café あ é\n".encode()), True)

    # The cursor must line up with what is drawn: one column per mark.
    check("cursor counts ESC as one column", col_at_end(b"a\x1b[31mb\n"), 8)
    check("cursor counts NUL as one column", col_at_end(b"a\x00b\n"), 4)
    check("cursor counts an overlong mark as one column",
          col_at_end(b"a\xe0\x8c\x81b\n"), 4)
    check("cursor counts stray bytes one column each",
          col_at_end(b"a\xff\xfeb\n"), 5)

    # Only the display changes: the file keeps every byte.
    every_byte = bytes(b for b in range(256) if b != 10) + b"\n"
    check("every byte value survives an edit and save",
          edit_bytes(tmpdir, every_byte, ["Z", "\x7f", SAVE]), every_byte)

    # File names are as hostile as file contents.
    wd = os.path.join(tmpdir, "ctlnames")
    subdir_name = "d\x1b]0;DIR\x07"
    os.makedirs(os.path.join(wd, subdir_name))
    name = "x\x1b]0;NAME\x07y"
    with open(os.path.join(wd, name), "w") as fh:
        fh.write("a\n")
    with open(os.path.join(wd, subdir_name, "inner"), "w") as fh:
        fh.write("a\n")
    cwd = os.getcwd()
    os.chdir(wd)
    try:
        status_bar = run([OLLY, name], [])
        extra_arg = run([OLLY, "plain", name], [])
        dialog = run([OLLY, "plain"], ["\x0f", 0.2])
        into_dir = run([OLLY, "plain"], ["\x0f", 0.2, DOWN, "\r", 0.2])
        opened = run([OLLY, "plain"], ["\x0f", 0.2, DOWN, DOWN, "\r", 0.2])
        refused_dir = run([OLLY, subdir_name], [])
    finally:
        os.chdir(cwd)
    check("a file name stays off the terminal in the status bar",
          b"\x1b]0;" in status_bar, False)
    check("the rest of that name still shows", b"x?]0;NAME?y" in status_bar, True)
    check("a file name stays off the terminal in a warning",
          b"\x1b]0;" in extra_arg, False)
    check("file names stay off the terminal in the open dialog",
          b"\x1b]0;" in dialog, False)
    check("the open dialog still lists that name",
          b"x?]0;NAME?y" in dialog, True)
    check("a directory path stays off the terminal in the open dialog",
          b"\x1b]0;" in into_dir, False)
    check("the opened-file message stays clean", b"\x1b]0;" in opened, False)
    check("a fatal error stays clean", b"\x1b]0;" in refused_dir, False)

    # What is typed at a prompt is echoed on the message bar.
    check("a prompt does not echo a C1 control",
          b"\xc2\x9b" in shown(b"x\n", ["\x06", b"\xc2\x9b", 0.1]), False)


# ------------------------------------------------------- very long lines ----

def write_line(path, prefix, unit, count):
    """A one-line file holding `count` copies of `unit`, written in blocks."""
    block = unit * (1 << 20)
    with open(path, "wb") as fh:
        fh.write(prefix)
        while count >= 1 << 20:
            fh.write(block)
            count -= 1 << 20
        fh.write(unit * count)
        fh.write(b"\n")


def run_until(argv, keys, needle, timeout=120):
    """Run under a pty until `needle` appears, however long that takes: loading
    a file this size is slow under a sanitizer on a busy machine, so a fixed wait
    fails for no good reason. Returns (output, wait status), where a status of
    None means it was still running and has been killed."""
    pid, fd = pty.fork()
    if pid == 0:
        os.execve(argv[0], argv, dict(os.environ, TERM="xterm"))
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 80, 0, 0))
    time.sleep(0.3)
    for key in keys:
        os.write(fd, key.encode())
    out = b""
    deadline = time.time() + timeout
    open_fd = True
    while needle not in out and open_fd and time.time() < deadline:
        if select.select([fd], [], [], 0.1)[0]:
            try:
                chunk = os.read(fd, 1 << 20)
            except OSError:
                chunk = b""
            open_fd = bool(chunk)
            out += chunk
    # A moment for anything else in the same frame, or for it to exit.
    settle = time.time() + 1.0
    done, wstatus = 0, None
    while time.time() < settle and not done:
        if open_fd and select.select([fd], [], [], 0.05)[0]:
            try:
                chunk = os.read(fd, 1 << 20)
            except OSError:
                chunk = b""
            open_fd = bool(chunk)
            out += chunk
        else:
            done, wstatus = os.waitpid(pid, os.WNOHANG)
    if not done:
        os.kill(pid, signal.SIGKILL)
        os.waitpid(pid, 0)
        wstatus = None
    os.close(fd)
    return out, wstatus


def test_huge_lines(tmpdir):
    print("\nvery long lines: sizes that overflow an int are handled, not "
          "written past")
    path = os.path.join(tmpdir, "huge.txt")

    # 171 MiB of combining marks: the row buffer's old size, 12 bytes for each
    # byte in the line, passed INT_MAX and the marks went past its end.
    write_line(path, b"x\n", b"\xcc\x80", 178956970 // 2)
    size = os.path.getsize(path)
    out, st = run_until([OLLY, path], [], b"2 lines")
    check("a huge line of marks opens without crashing", st, None)
    check("the status bar draws", b"2 lines" in out, True)
    check("marks drawn on one cell are capped",
          out.count(b"\xcc\x80"), 32)
    out, st = run_until([OLLY, path], ["X", SAVE], b"bytes written")
    check("that file saves in full, with the edit", os.path.getsize(path), size + 1)

    # Tabs whose expanded size wraps to a tiny positive number. Chosen bytes
    # come first, because they used to be the bytes written past the allocation.
    recovery = recovery_path(path)
    write_line(path, b"AAAAAAAA", b"\t", (2 ** 32 - 8) // 8)
    size = os.path.getsize(path)
    with open(recovery, "wb") as fh:
        fh.write(b"unsaved work\n")
    out, st = run_until([OLLY, path], [], b"line too long")
    check("tabs wrapping the render size are refused",
          st is not None and os.WIFEXITED(st) and os.WEXITSTATUS(st), 1)
    check("the refusal says why", b"line too long" in out, True)
    check("the file is left alone", os.path.getsize(path), size)
    with open(recovery, "rb") as fh:
        check("existing recovery data is not overwritten", fh.read(),
              b"unsaved work\n")
    os.unlink(recovery)

    # Fewer tabs, where the size went negative instead and render stayed NULL.
    write_line(path, b"", b"\t", 1 << 28)
    out, st = run_until([OLLY, path], [], b"line too long")
    check("tabs turning the render size negative are refused",
          st is not None and os.WIFEXITED(st) and os.WEXITSTATUS(st), 1)
    check("a refused load writes no recovery file",
          os.path.exists(recovery), False)
    os.unlink(path)


# ---------------------------------------------- what a save must not lose ----

def test_save_respects_file(tmpdir):
    print("\nsave: permissions and metadata are respected")
    d = tempfile.mkdtemp(dir=tmpdir)
    wait = 0.2

    def make(name, body="data\n", mode=None):
        path = os.path.join(d, name)
        with open(path, "w") as fh:
            fh.write(body)
        if mode is not None:
            os.chmod(path, mode)
        return path

    def read(path):
        with open(path) as fh:
            return fh.read()

    # Ordinary files still get the atomic rename.
    p = make("plain.txt")
    ino = os.stat(p).st_ino
    out = run([OLLY, p], ["X", SAVE, wait])
    check("an ordinary file is replaced atomically", os.stat(p).st_ino != ino, True)
    check("and no in-place warning appears", b"in place" in out, False)

    if os.geteuid() != 0:
        p = make("ro.txt", mode=0o444)
        out = run([OLLY, p], ["X", SAVE, wait, "n\r", wait])
        check("answering n leaves a read-only file alone", read(p), "data\n")
        check("the refusal says why", b"file is read-only" in out, True)
        run([OLLY, p], ["X", SAVE, wait, "\x1b", wait])
        check("Esc leaves a read-only file alone", read(p), "data\n")
        run([OLLY, p], ["X", SAVE, wait, "y\r", wait])
        check("answering y replaces a read-only file", read(p), "Xdata\n")
        check("which stays read-only", os.stat(p).st_mode & 0o7777, 0o444)

        ro_dir = os.path.join(d, "rodir")
        os.makedirs(ro_dir, mode=0o555)
        good = os.path.join(d, "from-rodir.txt")
        missing = os.path.join(ro_dir, "new.txt")
        try:
            run([OLLY, missing], ["X", SAVE, wait, good, "\r", wait])
        finally:
            os.chmod(ro_dir, 0o755)
        check("a directory we can't write offers another name", read(good), "X\n")

    # Everything a rename would lose keeps the inode instead.
    a = make("linked.txt")
    b = os.path.join(d, "other-name.txt")
    os.link(a, b)
    ino = os.stat(a).st_ino
    out = run([OLLY, a], ["X", SAVE, wait])
    check("a hard link sees the save", read(b), "Xdata\n")
    check("and both names stay one file", os.stat(a).st_ino, ino)
    check("the in-place write is reported", b"in place" in out, True)

    p = make("acl.txt", mode=0o600)
    if shutil.which("setfacl") and subprocess.run(
            ["setfacl", "-m", "u:65534:rw", p], capture_output=True).returncode == 0:
        run([OLLY, p], ["X", SAVE, wait])
        acl = subprocess.run(["getfacl", "-c", "-n", p], capture_output=True,
                             text=True).stdout
        check("an ACL survives a save", "user:65534:rw-" in acl, True)
        check("the owning group gains nothing", "group::---" in acl, True)
    else:
        print("  skip  ACLs are not available here")

    p = make("xattr.txt")
    try:
        os.setxattr(p, "user.olly.test", b"1")
    except OSError:
        print("  skip  extended attributes are not available here")
    else:
        run([OLLY, p], ["X", SAVE, wait])
        check("an extended attribute survives a save",
              os.getxattr(p, "user.olly.test"), b"1")

    p = make("suid.txt", mode=0o4755)
    run([OLLY, p], ["X", SAVE, wait])
    check("a replaced file loses its set-user-ID bit",
          os.stat(p).st_mode & 0o7777, 0o755)

    # Things that are not ordinary files are never swapped for one.
    fifo = os.path.join(d, "pipe")
    os.mkfifo(fifo)
    good = os.path.join(d, "instead.txt")
    out = run([OLLY], ["data", SAVE, fifo, "\r", wait, "\x1b", wait])
    check("a FIFO survives Save As", stat.S_ISFIFO(os.stat(fifo).st_mode), True)
    check("the refusal says why", b"Not a regular file" in out, True)
    run([OLLY], ["data", SAVE, fifo, "\r", wait, good, "\r", wait,
                 "x", SAVE, wait])
    check("a refused save can go to another name, which sticks",
          read(good), "datax\n")
    link = os.path.join(d, "pipe-link")
    os.symlink(fifo, link)
    out = run([OLLY], ["data", SAVE, link, "\r", wait, "\x1b", wait])
    check("a FIFO behind a symlink survives too",
          stat.S_ISFIFO(os.stat(fifo).st_mode), True)

    # Save As: an existing file is somebody's work, and a bad name doesn't stick.
    p = make("existing.txt", "precious\n")
    good = os.path.join(d, "after-decline.txt")
    out = run([OLLY], ["new", SAVE, p, "\r", wait, "n\r", wait,
                       SAVE, wait, good, "\r", wait])
    check("declining keeps the existing file", read(p), "precious\n")
    check("and the next save asks for a name again", read(good), "new\n")
    run([OLLY], ["new", SAVE, p, "\r", wait, "y\r", wait])
    check("confirming overwrites it", read(p), "new\n")

    good = os.path.join(d, "after-bad-name.txt")
    run([OLLY], ["work", SAVE, os.path.join(d, "no", "such", "dir"), "\r", wait,
                 good, "\r", wait])
    check("a bad Save As name offers another", read(good), "work\n")
    good = os.path.join(d, "after-missing-dir.txt")
    missing = os.path.join(d, "no", "such", "file.txt")
    run([OLLY, missing], ["X", SAVE, wait, good, "\r", wait])
    check("so does a named file in a missing directory", read(good), "X\n")

    # Text pasted with control bytes in it can't quietly overwrite a file.
    p = make("victim.txt", "original\n")
    run([OLLY], ["payload" + SAVE + p + "\r", wait])
    check("a pasted Save As doesn't overwrite without an answer",
          read(p), "original\n")


def main():
    global OLLY
    OLLY = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./olly")
    if not os.path.exists(OLLY):
        sys.exit("no olly binary at %s -- run make first" % OLLY)

    tmpdir = tempfile.mkdtemp(prefix="olly-tests-")
    os.environ["OLLY_RECOVERY_DIR"] = tmpdir
    try:
        test_keys(tmpdir)
        test_tab(tmpdir)
        test_utf8(tmpdir)
        test_stray_utf8_movement(tmpdir)
        test_wide(tmpdir)
        test_control_bytes(tmpdir)
        test_huge_lines(tmpdir)
        test_status_col(tmpdir)
        test_selection(tmpdir)
        test_selection_on_stray_bytes(tmpdir)
        test_clipboard(tmpdir)
        test_selection_highlight(tmpdir)
        test_osc52_clipboard(tmpdir)
        test_paste(tmpdir)
        test_gutter(tmpdir)
        test_help(tmpdir)
        test_search(tmpdir)
        test_case_sensitive_search(tmpdir)
        test_char_aligned_search(tmpdir)
        test_goto_line(tmpdir)
        test_replace(tmpdir)
        test_replace_ends_redo(tmpdir)
        test_save(tmpdir)
        test_save_respects_file(tmpdir)
        test_external_change(tmpdir)
        test_line_endings(tmpdir)
        test_symlink_race(tmpdir)
        test_signals(tmpdir)
        test_signal_while_waiting(tmpdir)
        test_recovery(tmpdir)
        test_recovery_prompt(tmpdir)
        test_recovery_location(tmpdir)
        test_recovery_identity(tmpdir)
        test_cli_args(tmpdir)
        test_open_dialog(tmpdir)
        test_directory_refused(tmpdir)
        test_undo(tmpdir)
        test_undo_cap(tmpdir)
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)

    print("\n%d passed, %d failed" % (PASSED, len(FAILURES)))
    for f in FAILURES:
        print("  failed: %s" % f)
    return 1 if FAILURES else 0


if __name__ == "__main__":
    sys.exit(main())
