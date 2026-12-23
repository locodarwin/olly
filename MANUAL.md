# Olly — A Command-Line Text Editor

Olly is a small, dependency-free text editor for the terminal, written in C.
It provides modaless editing in the style of tools like nano: type to insert,
the arrow keys move around, and the `Ctrl` combinations do the work.

## Table of Contents

- [Building](#building)
- [Installing](#installing)
- [Getting Started](#getting-started)
- [Editing](#editing)
- [Moving Around](#moving-around)
- [Help Screen](#help-screen)
- [Line Numbers](#line-numbers)
- [Selecting Text](#selecting-text)
- [Searching](#searching)
- [Search and Replace](#search-and-replace)
- [Undo and Redo](#undo-and-redo)
- [Opening Another File](#opening-another-file)
- [Saving and Quitting](#saving-and-quitting)
- [Keys At a Glance](#keys-at-a-glance)
- [File Format Notes](#file-format-notes)

## Building

Olly builds with any C11 compiler and has no external dependencies.

    make

This produces the `olly` binary in the current directory.

## Installing

The quick way, which needs only a C compiler and `make`:

    curl -fsSL https://raw.githubusercontent.com/locodarwin/olly/main/install.sh | sh

The script downloads the source, compiles it, installs `olly` to `~/.local/bin`
(or `/usr/local/bin` when run as root) and, if that directory isn't on your
`PATH` yet, adds it in your shell's startup file (bash, zsh, fish, or
`~/.profile` for any other shell). It never runs `sudo`; if a tool it needs is
missing, it prints the command that installs it. Run it again to update.

Options go after `sh -s --`:

- `--prefix DIR` installs to `DIR/bin`.
- `--ref REF` builds that branch, tag or commit instead of `main`.
- `--no-path` leaves the startup files alone.

To remove a copy installed this way, delete `~/.local/bin/olly`.

From a copy of the source, after `make`:

    make install

The default install location is `/usr/local/bin`. If that directory is not
writable by your user (a common situation), `make install` detects it and
**automatically falls back to** `~/.local/bin`, which is usually already on
your `PATH` — no `sudo` required.

You can control where the binary goes:

- `make install PREFIX=/some/dir` installs to `/some/dir/bin`.
- `make install DESTDIR=/wherever` installs into a staging directory instead,
  useful for packaging.

To remove the installed binary:

    make uninstall

## Getting Started

    olly                      # start with an unnamed buffer
    olly file.txt             # open an existing file
    olly brand-new.txt        # open a file that does not exist yet (created
                              # empty; saved only when you save it)
    olly file.txt +42         # open with the cursor on line 42 (the number
                              # may also come before the file name, and a
                              # line past the end clamps to the last line)
    olly --version            # print the version and exit (-v works too)

Only one file is edited at a time; any further file arguments are ignored,
and the status bar says so rather than dropping them silently. To change
files from inside Olly, use `Ctrl-O` (see
[Opening Another File](#opening-another-file)).

If the file does not exist, Olly opens an empty buffer rather than failing.
A path that exists but cannot be read in full — a directory, for example — is
refused with an error instead of being opened as an empty or partial buffer
that a later save would write back over the original.
The status bar (the highlighted line at the bottom) shows the file name, the
number of lines, whether the buffer is modified, and the cursor position as
`Ln <line>, Col <column>`.

## Editing

Olly is modeless: whatever you type is inserted at the cursor.

| Key | Action |
| --- | --- |
| Any character | Insert at the cursor |
| `Tab` | Insert a tab character |
| `Enter` | Split the line / insert a new line |
| `Backspace` | Delete the character before the cursor |
| `Delete` | Delete the character at the cursor |

If the cursor is on the empty row below the last line of text, typing creates
that row for you automatically. If the cursor is at the very start of a line,
`Backspace` joins the current line onto the previous one; `Delete` at the very
end of a line joins the next line onto it.

Pasting from your terminal inserts the text as plain data, in one undo step. Line
breaks and tabs are kept, and other control characters are dropped, so a paste
can't save, quit or run any other command. In a prompt, a paste only fills in the
text: pressing `Enter` is left to you. This relies on the terminal's bracketed
paste mode, which Olly switches on while it runs. A terminal without it delivers
a paste as ordinary typing, control characters included.

## Moving Around

| Key | Action |
| --- | --- |
| `←` `↑` `↓` `→` | Move the cursor |
| `Home` | Go to the start of the line |
| `End` | Go to the end of the line |
| `PgUp` / `PgDn` | Move up / down a screenful |
| `Ctrl-G` | Go to a line number |
| `Ctrl-L` | Repaint the screen |
| `Ctrl-U` | Toggle the line-number gutter |

Hold `Shift` while using the arrows, `Home`/`End`, or `PgUp`/`PgDn` to move the
cursor and select text along the way — see [Selecting Text](#selecting-text).

`Ctrl-G` prompts for a line number and moves the cursor to the start of that
line. A number past the last line goes to the last line instead; a number
below 1 goes to the first line. Anything that is not a valid number leaves
the cursor where it was.

The terminal can also be resized freely while Olly is running — the display
adjusts to the new size as it happens, without needing a keypress first.

## Help Screen

`Ctrl-?` opens a keyboard reference. It lays out in two columns on a wide
terminal and drops to a single column when the window is narrower, scrolling
with the arrows, `PgUp`/`PgDn`, `Home`/`End` when the content is taller than the
screen. Resizing the terminal **while the help screen is open** reflows it live —
it re-reads the size and switches between the one- and two-column layouts to
match, without leaving the screen. Press any other key to return to the editor.

## Line Numbers

`Ctrl-U` toggles a line-number gutter (off by default). Each line is prefixed
with its number, right-aligned in a field as wide as the largest line number in
the file, followed by a gray vertical separator: `123 │ text`. The field width
is that number's digits plus the separator, so the column stays stable while
you type and only widens when the file crosses the next power of ten. The
separator is a continuous gray line: it runs through every row, including the
blank `~` rows below the end of the file and the welcome screen.

The gutter is drawn from the text area, not on top of it: showing it narrows the
usable text width, and the cursor, horizontal scrolling and the wide-character
alignment all shift to match. Toggling it repaints the whole screen. If the
window is too narrow to leave even one text column, the gutter is suppressed for
that frame rather than squeezing the text away.

## Selecting Text

Hold `Shift` and use the movement keys to select a region between the anchor
(where the selection started) and the cursor. The selected text is shown in
reverse video as you extend it, and the status bar shows a `Sel <bytes>` count
while a selection is active.

| Key | Action |
| --- | --- |
| `Shift` + `←` `↑` `↓` `→` | Extend or shrink the selection |
| `Shift` + `Home` / `End` | Select to the start / end of the line |
| `Shift` + `PgUp` / `PgDn` | Extend the selection up / down a screenful |
| `Ctrl-C` | Copy the selection to the clipboard |
| `Ctrl-X` | Cut the selection (copy, then delete it) |
| `Ctrl-V` | Paste the clipboard at the cursor |

A selection is a rectangular-free, character-wise range: it always grows and
shrinks on whole character boundaries, so it never splits a multi-byte (UTF-8)
character. Pressing any movement key **without** `Shift`, or clicking/editing
elsewhere, clears the selection first.

Editing replaces the selection in one step: typing a character, `Enter`,
`Backspace` or `Delete` deletes the selected range and then does its normal
thing. `Ctrl-C` deliberately leaves the selection in place so you can copy the
same range again.

Pasting inserts the clipboard at the cursor (replacing any current selection);
embedded newlines split lines. A cut and a paste each undo (and redo) as a
single step with `Ctrl-Z` / `Ctrl-Y`.

Copying and cutting also push the selection to your **system (terminal)
clipboard** with the OSC 52 escape sequence, so it can be pasted into other
applications — and pasted back into Olly with the terminal's own paste binding
(right-click, `Ctrl-Shift-V`, …), which is handy when a terminal intercepts
`Ctrl-V` and would otherwise paste an unrelated application's clipboard. This
depends on your terminal honouring OSC 52 (some disable it by default for
security); where it is off, Olly's own `Ctrl-V` still pastes its internal
buffer. Olly does not *read* the system clipboard — `Ctrl-V` pastes only what
Olly last copied or cut.

## Searching

`Ctrl-F` starts a search. Type your query and press `Enter`. Matching begins
from the current cursor position, and whenever the search wraps around the
end of the file, Olly just keeps going.

| Key | Action |
| --- | --- |
| `Ctrl-F` | Start a search; `Enter` finds the first match |
| `Ctrl-F` `Enter` (empty query) | Repeat the last search forward |
| `Ctrl-N` | Find the next instance of the search term |
| `Ctrl-P` | Find the previous instance of the search term |
| `Ctrl-T` | Toggle case-sensitive search |
| `Esc` | Cancel the search prompt |

The same term is remembered for the whole session, so you can keep tapping
`Ctrl-N` / `Ctrl-P` to step through every occurrence. If there is no previous
search, Olly tells you and asks you to press `Ctrl-F` again.

Matching is case-insensitive by default. `Ctrl-T` toggles case-sensitive
matching on or off at any time (not just while a search prompt is open); the
status bar reports which mode is now active. The setting applies to `Ctrl-F`,
`Ctrl-N`, `Ctrl-P`, and search-and-replace alike. The case-insensitive fold
covers ASCII `a`-`z` only — every other byte is compared as-is, so accented
letters match only themselves. A match always spans whole characters: a
query that would begin or end inside a UTF-8 character — or partway through
the on-screen blanks a `Tab` expands to — never matches. This keeps every
match anchored to real characters, so a replace can never splice a character
in half or consume only part of a tab.

## Search and Replace

`Ctrl-R` prompts for a search term, then a replacement, then asks whether to
replace just the next match (`n`) or every match in the file (`a`).

- **Next** replaces the first match found from the cursor position forward
  and stops there.
- **All** replaces every match in the file, from the start, and reports how
  many occurrences it changed.

A replace-all undoes and redoes as a single step, no matter how many
occurrences it touched — one `Ctrl-Z` puts the whole file back exactly as it
was. Replacement respects the current case-sensitivity setting (`Ctrl-T`).

## Undo and Redo

| Key | Action |
| --- | --- |
| `Ctrl-Z` | Undo the last change |
| `Ctrl-Y` | Redo an undone change |

Consecutive typing of characters (and consecutive partial deletions) are
grouped into a single change, so undoing a whole typed word is one press.
Undoing a change puts it back onto the redo stack, so `Ctrl-Y` replays it.

The history is bounded: once a stack holds more than 32,768 entries or
16 MB of stored text, Olly forgets its oldest entries. A long session can
therefore only limit how far back `Ctrl-Z` reaches — it can never exhaust
memory on history alone. (The step limit can be lowered through the
`OLLY_UNDO_STEPS` environment variable, which is how the test suite
exercises the eviction.)

Changes are aggregated this way:

- A run of typed characters undoes as one step.
- A run of backspaces undoes as one step.
- Line splits, line joins, and row insertions likewise undo as one step.
- A replace-all (see [Search and Replace](#search-and-replace)) undoes and
  redoes as one step, however many occurrences it changed.
- A cut (`Ctrl-X`) and a paste (`Ctrl-V`) each undo and redo as one step,
  however many characters or lines they span.

Typing a character on a brand-new auto-created row records two changes (the
row itself, then the character), so it takes two `Ctrl-Z` presses to fully
undo it. Any edit made after an undo clears the redo history — a fresh
`Ctrl-Y` will not resurrect changes replaced by newer ones.

## Opening Another File

`Ctrl-O` opens a file browser. It starts in Olly's working directory — the
directory you started it from — so `cd` wherever you like and browse from
there.

    Ctrl-O                 Open the file browser
    Up/Down, Ctrl-P/Ctrl-N Move one entry
    PgUp/PgDn, Home/End    Jump around the list
    Enter                  Enter a directory, or open the selected file
    Esc                    Cancel and return to the buffer

Directories are listed before files, each group alphabetically, with a
trailing `/` on directory names. Every list offers `..` at the top as the way
back up; other dot-files are hidden.

The browser replaces the buffer, so it refuses to run while there are unsaved
changes — save first, and the status bar tells you so. Olly still edits one
file at a time: opening another file discards the previous buffer along with
its undo history, and touches nothing on disk.

Only regular files can be opened. If you pick a FIFO, a device or a file you
can't read, the status bar says why and your current buffer stays as it was. Named
on the command line, such a file makes Olly exit with the reason.

## Saving and Quitting

| Key | Action |
| --- | --- |
| `Ctrl-S` | Save the file |
| `Ctrl-Q` | Quit |

If the buffer has no file name yet, `Ctrl-S` first asks where to save. An
empty answer cancels the save rather than being taken as a file name, so the
buffer keeps its unnamed state and `Ctrl-S` will ask again next time. If a file
already exists under the name you give, Olly asks before overwriting it. A name
only sticks once a save to it has succeeded.

### How a save is written

Olly does not write over your file directly. It creates a uniquely named
temporary file beside the target, writes the buffer there, flushes it to disk,
and only then renames it into place. A save that is interrupted — by a crash,
a full disk, or the power going out — therefore leaves the original file
untouched rather than half-written. The temporary name is unpredictable and
created exclusively, so it can never collide with a file of your own and
cannot be redirected by anything else in the directory.

Some files can't be replaced that way without losing something, so Olly rewrites
them in place instead and says `written (in place, not atomic)`. Your work is
saved and everything about the file stays as it was, but that particular write
has no crash protection. This happens when:

- the file's **directory** isn't writable
- the file belongs to **someone else**, or to a group you can't assign, since a
  replacement would belong to you and your group
- the file has **hard links**, which would otherwise keep the old contents
- the file has **ACLs or extended attributes**, or an SELinux label its
  replacement wouldn't get

**Permissions are respected.** If you own a read-only file, Olly asks before
replacing it, and answering `n` aborts the save. If you don't own it, or the file
system is read-only, the save is refused. Olly won't replace a FIFO or device
either, and a replaced file loses any set-user-ID or set-group-ID bit. When a save
is refused or a temporary file can't be created, Olly offers to save under another
name, so your work isn't stuck. `Esc` cancels.

When the file name is a symbolic link, Olly follows it and replaces the file
it points at, leaving the link itself alone.

If the file has changed on disk since Olly opened it (or since the last
save) — another process wrote to it in the meantime — `Ctrl-S` asks before
overwriting that change, rather than silently discarding it. Answering `n`
aborts the save; `y` proceeds and overwrites it as normal.

Olly protects you from losing work: when there are unsaved changes, the first
few presses of `Ctrl-Q` only confirm that you really want to quit, and a
warning shows how many more presses are needed. A clean buffer quits on the
first `Ctrl-Q`.

If Olly is stopped from outside instead — its terminal window is closed, or it
receives `SIGTERM`, `SIGHUP`, `SIGINT` or `SIGQUIT` — it puts your terminal's
settings back on the way out, so the shell you return to echoes and edits
normally.

### Recovery of unsaved work

If Olly is killed by one of those signals, or exits because it ran out of
memory, and the buffer had unsaved changes, it writes what was in the buffer
to a recovery file before it goes. Recovery files are kept in
`$XDG_STATE_HOME/olly/recovery`, or `~/.local/state/olly/recovery` if that isn't
set, readable only by you. An unnamed buffer's file is `olly-<pid>.recover`. A
file you were editing gets `olly-<hash>.recover`, plus a `.meta` file holding the
path it belongs to.

Olly creates those directories itself, and both must be yours with no access for
anyone else. If they aren't, or there is no `HOME`, recovery is off and the status
bar says so when Olly starts.

The next time you open that file, Olly notices the recovery file and asks:

    Unsaved changes from a crashed session. R = restore | any key = skip

`R` loads the recovered contents over the buffer and marks them unsaved, so
`Ctrl-S` keeps them; until you save, the buffer holds the recovered data, not
what is on disk. Any other key continues with the file as it is on disk.
Either way the recovery file is then removed by the first successful save or
`Ctrl-Q` quit, so decide at the prompt — after that the data is gone. (This
prompt only covers named files; for an unnamed buffer, inspect the
`olly-<pid>.recover` file yourself and rename it over whatever it belongs to.)

After saving, the undo history is kept, but the dirty flag is cleared.

## Keyboard Shortcuts

    Ctrl-S   Save file
    Ctrl-O   Open a file (directory browser)
    Ctrl-Q   Quit (asks several times if there are unsaved changes)
    Ctrl-F   Search forward (case-insensitive by default)
    Ctrl-N   Find next instance of the search
    Ctrl-P   Find previous instance of the search
    Ctrl-T   Toggle case-sensitive search
    Ctrl-R   Search and replace (next or all)
    Ctrl-G   Go to line
    Ctrl-C   Copy the selection
    Ctrl-X   Cut the selection
    Ctrl-V   Paste the clipboard at the cursor
    Ctrl-Z   Undo the last change
    Ctrl-Y   Redo an undone change
    Ctrl-?   Show this help screen
    Ctrl-L   Repaint the screen
    Ctrl-U   Toggle the line-number gutter
    Shift    Hold with arrows / Home / End / PgUp / PgDn to select
    Esc      Cancel the current prompt

## File Format Notes

- Line endings are preserved per line. A file loaded with Windows `CRLF`
  endings is saved back with `CRLF`; a Unix `LF` file stays `LF`; and a file
  that mixes the two keeps each line's own ending rather than being
  normalised to one style. Line breaks you add while editing follow the
  file's first line, and a brand-new file uses `LF`.
- A trailing newline is preserved too: if the file you opened ended without
  one, the save leaves it without one. A brand-new file is given a trailing
  newline.
- Text is stored and saved as raw bytes, so UTF-8 (and any other encoding)
  round-trips unchanged. The cursor, `Backspace` and `Delete` operate on whole
  UTF-8 characters rather than individual bytes, and the `Col` indicator counts
  characters. Display width is honoured: East Asian wide characters take two
  columns, combining marks take none, so the cursor and horizontal scrolling
  stay aligned with what the terminal actually shows.
- Control characters and malformed UTF-8 are never sent to the terminal, which
  could act on them as commands. Each shows as a `?` in reverse video, one column
  wide, and the file keeps its real bytes. File names get the same treatment,
  shown as a plain `?`. Files in other encodings display this way too: Olly's
  display is UTF-8, though saving still preserves them exactly.
- A line longer than about 2 GB can't be edited, and a run of tabs counts for
  what it expands to on screen. Olly refuses such a file with `line too long`
  and leaves it untouched. On screen, a character shows up to 32 combining marks.
- The status bar shows the file name capped at 20 characters.
