#define _DEFAULT_SOURCE
#define _GNU_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/xattr.h>
#endif

#define KILO_TAB_STOP 8
#define KILO_QUIT_TIMES 3
#define OLLY_VERSION "1.1"

#define CTRL_KEY(k) ((k) & 0x1f)

#if defined(__GNUC__) || defined(__clang__)
#define PRINTF_LIKE(fmtpos, argpos) __attribute__((format(printf, fmtpos, argpos)))
#else
#define PRINTF_LIKE(fmtpos, argpos)
#endif

enum editorKey {
  BACKSPACE = 127,
  ARROW_LEFT = 1000,
  ARROW_RIGHT,
  ARROW_UP,
  ARROW_DOWN,
  DEL_KEY,
  HOME_KEY,
  END_KEY,
  PAGE_UP,
  PAGE_DOWN,
  WINCH_KEY,  /* not a real keystroke -- nothing to act on, but repaint */
  PASTE_KEY   /* a bracketed paste arrived and is waiting in paste_buf */
};

typedef struct erow {
  int size;
  int rsize;
  int rcap;
  char *chars;
  char *render;
  int crlf;       /* line terminator is CRLF (not LF) when written out */
} erow;

struct editorConfig {
  int cx, cy, rx;
  int rowoff;
  int coloff;
  int screenrows;
  int screencols;
  int numrows;
  int rowcap;         /* allocated capacity of row[], grown by doubling */
  int dirty;
  int sel_active;     /* a selection is in progress (anchor + cursor) */
  int sx, sy;         /* selection anchor; the cursor (cx,cy) is the far end */
  char *clipboard;    /* in-editor clipboard for Ctrl-C/X/V; kept across files */
  int clipsize;       /* bytes held in clipboard (not necessarily NUL-terminated) */
  int eol_crlf;       /* write \r\n line endings, as the loaded file used */
  int final_newline;  /* the file ended with a newline (so the save should) */
  int linenum;        /* line-number gutter shown (Ctrl-U toggles it) */
  int gutter_w;       /* gutter width in columns for this frame, 0 when off */
  erow *row;
  char *filename;
  char statusmsg[128];
  time_t statusmsg_time;
  struct termios orig_termios;
};

#define UC_INSERT 0
#define UC_DELETE 1
#define UC_JOIN 2
#define UC_SPLIT 3
#define UC_NEWROW 4

struct uchange {
  int kind;
  int row;
  int at;
  int back;
  char *text;
  size_t len;
  int cx0, cy0, cx1, cy1;
  int group;  /* 0 = standalone; otherwise shared id of a multi-edit group */
  /* For SPLIT/JOIN: line endings to restore. up_crlf is this row's own
   * terminator after a split; lo_crlf is the lower (new or merged) row's. */
  int up_crlf, lo_crlf;
};

struct undoState {
  struct uchange **undo;
  int undo_n, undo_cap;
  size_t undo_bytes;    /* retained payload, drives the cap */
  struct uchange **redo;
  int redo_n, redo_cap;
  size_t redo_bytes;
  int locked;
  int active_group;  /* group id new uchanges are stamped with, 0 = none */
  int group_seq;      /* last group id issued */
};

static struct editorConfig E;
static struct undoState U;

/* Width available for text once the line-number gutter takes its columns. The
 * horizontal scroll, the row draw budget and the cursor column are all measured
 * against this, not the raw screen width, so the text area simply becomes a
 * narrower window while the gutter is on and is byte-identical while it is off
 * (gutter_w is 0). */
#define TEXT_COLS() (E.screencols - E.gutter_w)

struct abuf {
  char *b;
  size_t len;
  size_t cap;
};

#define ABUF_INIT {NULL, 0, 0}

static _Noreturn void die(const char *s);
static void editor_set_status_message(const char *fmt, ...) PRINTF_LIKE(1, 2);
static void write_recovery_file(void);
static void sanitize_text(char *s);
static int write_all(int fd, const void *p0, size_t n);

/* Make room for `extra` more bytes. Capacity doubles, so a frame costs a few
 * reallocs in total; growing by exactly the appended length cost one realloc
 * per append, and the status bar appended its padding a byte at a time. */
static void ab_reserve(struct abuf *ab, size_t extra) {
  if (extra > SIZE_MAX - ab->len) die("ab_append");
  size_t need = ab->len + extra;
  if (ab->b != NULL && need <= ab->cap) return;
  size_t cap = ab->cap ? ab->cap : 4096;
  while (cap < need) cap = (cap > SIZE_MAX / 2) ? need : cap * 2;
  char *new = realloc(ab->b, cap);
  if (new == NULL) die("ab_append");
  ab->b = new;
  ab->cap = cap;
}

static void ab_append(struct abuf *ab, const char *s, int len) {
  if (len <= 0) return;
  ab_reserve(ab, (size_t)len);
  memcpy(&ab->b[ab->len], s, (size_t)len);
  ab->len += (size_t)len;
}

static void ab_append_fill(struct abuf *ab, char c, int n) {
  if (n <= 0) return;
  ab_reserve(ab, (size_t)n);
  memset(&ab->b[ab->len], c, (size_t)n);
  ab->len += (size_t)n;
}

/* The message can hold a file name, so it is cleaned like everything else bound
 * for the terminal. */
static _Noreturn void die_reason(const char *s, const char *why) {
  char shown[PATH_MAX];
  write_recovery_file();
  write_all(STDOUT_FILENO, "\x1b[2J", 4);
  write_all(STDOUT_FILENO, "\x1b[H", 3);
  snprintf(shown, sizeof(shown), "%s", s);
  sanitize_text(shown);
  fprintf(stderr, "%s: %s\n", shown, why);
  exit(1);
}

static _Noreturn void die(const char *s) {
  die_reason(s, strerror(errno));
}

/* A buffer that cannot be represented is refused rather than left to overflow
 * an int: row sizes, render sizes and cursor offsets are all ints. */
static _Noreturn void die_too_large(const char *what) {
  errno = EFBIG;
  die(what);
}

/* Room for `extra` more bytes on a row of `size`, plus its terminating NUL. */
static void row_size_check(int size, size_t extra) {
  if (extra >= (size_t)INT_MAX - (size_t)size) die_too_large("line too long");
}

/* Out of memory is fatal. Routing every allocation through these means it
 * exits through die(), restoring the terminal, rather than dereferencing
 * NULL a moment later. */
static void *xmalloc(size_t n) {
  void *p = malloc(n);
  if (p == NULL) die("malloc");
  return p;
}

static void *xrealloc(void *p, size_t n) {
  void *np = realloc(p, n);
  if (np == NULL) die("realloc");
  return np;
}

static char *xstrdup(const char *s) {
  char *p = strdup(s);
  if (p == NULL) die("strdup");
  return p;
}

/* --- UTF-8: the buffer holds raw bytes, but the cursor moves and deletes by
 * whole characters, so editing never splits a multibyte sequence and leaves
 * invalid bytes behind. On-screen column width for wide and combining glyphs
 * is modelled too (see olly_wcwidth below), so the cursor, horizontal scroll
 * and the row renderer all agree on where a character lands. --- */

static int utf8_is_cont(unsigned char c) { return (c & 0xC0) == 0x80; }

/* Bytes in the character starting at index i, validated: a lead byte whose
 * continuation bytes are missing or wrong is treated as a single byte. */
static int utf8_char_bytes(const char *s, int size, int i) {
  if (i < 0 || i >= size) return 1;
  unsigned char c = (unsigned char)s[i];
  int n;
  if (c >= 0xF0) n = 4;
  else if (c >= 0xE0) n = 3;
  else if (c >= 0xC0) n = 2;
  else return 1;
  if (i + n > size) return 1;
  int k;
  for (k = 1; k < n; k++)
    if (!utf8_is_cont((unsigned char)s[i + k])) return 1;
  return n;
}

/* Start index of the character before index i, seen the same way moving forward
 * sees it. A lead byte only counts if its sequence ends exactly at i. Anything
 * else is a stray byte, one character by itself. */
static int utf8_prev(const char *s, int i) {
  if (i <= 0) return 0;
  int j;
  for (j = i - 1; j >= 0 && j >= i - 4; j--) {
    if (utf8_is_cont((unsigned char)s[j])) continue;
    if (j + utf8_char_bytes(s, i, j) == i) return j;
    break;
  }
  return i - 1;
}

/* Decode the character at index i to a code point, and report its byte length.
 * An invalid or truncated sequence decodes as its single lead byte. */
static uint32_t utf8_decode(const char *s, int size, int i, int *nbytes) {
  int n = utf8_char_bytes(s, size, i);
  *nbytes = n;
  unsigned char c = (unsigned char)s[i];
  if (n == 1) return c;
  uint32_t cp = c & (0x7F >> n);
  int k;
  for (k = 1; k < n; k++)
    cp = (cp << 6) | ((unsigned char)s[i + k] & 0x3F);
  return cp;
}

/* Whether one decoded character is safe to send to a terminal as it stands.
 * Refused: the C0 controls and DEL, the C1 controls (a terminal can act on them
 * as CSI, OSC and so on, encoded or as raw high bytes), and anything that is not
 * well-formed UTF-8: stray bytes, overlong forms that hide a control behind a
 * longer encoding, surrogates, and values past U+10FFFF. */
static int utf8_is_printable(unsigned char lead, uint32_t cp, int n) {
  switch (n) {
    case 1: return cp >= 0x20 && cp < 0x7F;
    case 2: return cp >= 0xA0;
    case 3: return cp >= 0x800 && (cp < 0xD800 || cp > 0xDFFF);
    default: return lead <= 0xF4 && cp >= 0x10000 && cp <= 0x10FFFF;
  }
}

/* Replace in place everything utf8_is_printable refuses with '?'. For strings
 * bound for the terminal in places with no room for attributes: file names and
 * messages. A string only ever gets shorter. */
static void sanitize_text(char *s) {
  int len = (int)strlen(s);
  int i = 0, w = 0;
  while (i < len) {
    int nb;
    uint32_t cp = utf8_decode(s, len, i, &nb);
    if (utf8_is_printable((unsigned char)s[i], cp, nb)) {
      memmove(s + w, s + i, (size_t)nb);
      w += nb;
    } else {
      s[w++] = '?';
    }
    i += nb;
  }
  s[w] = '\0';
}

/* --- display width: how many terminal columns a code point occupies. Built
 * in rather than via wcwidth(), so it does not depend on the process locale
 * and the editor stays self-contained. Zero for combining marks, two for the
 * East Asian wide and fullwidth ranges, one otherwise. The interval tables
 * follow Markus Kuhn's reference wcwidth (public domain). --- */

struct interval { uint32_t first, last; };

static int in_table(uint32_t cp, const struct interval *t, int n) {
  int lo = 0, hi = n - 1;
  if (cp < t[0].first || cp > t[hi].last) return 0;
  while (lo <= hi) {
    int mid = (lo + hi) / 2;
    if (cp > t[mid].last) lo = mid + 1;
    else if (cp < t[mid].first) hi = mid - 1;
    else return 1;
  }
  return 0;
}

static int olly_wcwidth(uint32_t cp) {
  static const struct interval zero[] = {
    {0x0300, 0x036F}, {0x0483, 0x0489}, {0x0591, 0x05BD}, {0x0610, 0x061A},
    {0x064B, 0x065F}, {0x0670, 0x0670}, {0x06D6, 0x06DC}, {0x06DF, 0x06E4},
    {0x0711, 0x0711}, {0x0730, 0x074A}, {0x07A6, 0x07B0}, {0x07EB, 0x07F3},
    {0x0816, 0x0823}, {0x0900, 0x0903}, {0x093A, 0x094F}, {0x0951, 0x0957},
    {0x0E31, 0x0E31}, {0x0E34, 0x0E3A}, {0x0EB1, 0x0EB1}, {0x0EB4, 0x0EBC},
    {0x1AB0, 0x1AFF}, {0x1DC0, 0x1DFF}, {0x20D0, 0x20F0}, {0xFE20, 0xFE2F},
    {0x1F3FB, 0x1F3FF}, {0xE0100, 0xE01EF}
  };
  static const struct interval wide[] = {
    {0x1100, 0x115F}, {0x231A, 0x231B}, {0x2329, 0x232A}, {0x23E9, 0x23EC},
    {0x25FD, 0x25FE}, {0x2614, 0x2615}, {0x2648, 0x2653}, {0x267F, 0x267F},
    {0x2693, 0x2693}, {0x26A1, 0x26A1}, {0x26AA, 0x26AB}, {0x26BD, 0x26BE},
    {0x2753, 0x2755}, {0x2B1B, 0x2B1C}, {0x2B50, 0x2B50}, {0x2E80, 0x303E},
    {0x3041, 0x33FF}, {0x3400, 0x4DBF}, {0x4E00, 0x9FFF}, {0xA000, 0xA4CF},
    {0xAC00, 0xD7A3}, {0xF900, 0xFAFF}, {0xFE10, 0xFE19}, {0xFE30, 0xFE6F},
    {0xFF00, 0xFF60}, {0xFFE0, 0xFFE6}, {0x1F300, 0x1F64F}, {0x1F900, 0x1F9FF},
    {0x20000, 0x3FFFD}
  };
  if (in_table(cp, zero, (int)(sizeof(zero) / sizeof(zero[0])))) return 0;
  if (in_table(cp, wide, (int)(sizeof(wide) / sizeof(wide[0])))) return 2;
  return 1;
}

/* Display columns of the character at index i (tabs are the caller's job). A
 * character that cannot be printed is drawn as a one-column placeholder. */
static int utf8_char_cols(const char *s, int size, int i, int *nbytes) {
  uint32_t cp = utf8_decode(s, size, i, nbytes);
  if (!utf8_is_printable((unsigned char)s[i], cp, *nbytes)) return 1;
  return olly_wcwidth(cp);
}

/* --- saved-content snapshot: the buffer is only "modified" when it really
 * differs from what is on disk, so undoing back to the saved state clears
 * the dirty flag and the quit warning. --- */

static erow *saved_rows;
static int saved_numrows;

/* mtime of the file on disk as of the last open or successful save, used to
 * warn before a save would silently clobber a change made by something
 * else. No baseline exists for a buffer that isn't backed by an existing
 * file yet (a brand-new buffer, or one just given a name via Save As). */
static struct timespec on_disk_mtime;
static int have_disk_mtime;

static int mtime_eq(struct timespec a, struct timespec b) {
  return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
}

static void saved_snapshot_free(void) {
  int i;
  for (i = 0; i < saved_numrows; i++) {
    free(saved_rows[i].render);
    free(saved_rows[i].chars);
  }
  free(saved_rows);
  saved_rows = NULL;
  saved_numrows = 0;
}

static void saved_snapshot_take(void) {
  int i;
  saved_snapshot_free();
  if (E.numrows == 0) return;
  saved_rows = malloc(sizeof(erow) * (size_t)E.numrows);
  if (saved_rows == NULL) return;
  saved_numrows = E.numrows;
  for (i = 0; i < saved_numrows; i++) {
    saved_rows[i].size = E.row[i].size;
    saved_rows[i].crlf = E.row[i].crlf;
    saved_rows[i].chars = malloc((size_t)E.row[i].size + 1);
    if (saved_rows[i].chars != NULL) {
      memcpy(saved_rows[i].chars, E.row[i].chars, (size_t)E.row[i].size);
      saved_rows[i].chars[E.row[i].size] = '\0';
    } else {
      saved_rows[i].size = 0;
    }
    saved_rows[i].rsize = 0;
    saved_rows[i].render = NULL;
    saved_rows[i].rcap = 0;
  }
}

static int editor_matches_saved(void) {
  int i;
  if (E.numrows != saved_numrows) return 0;
  for (i = 0; i < E.numrows; i++) {
    if (saved_rows[i].chars == NULL) return 0;
    if (E.row[i].size != saved_rows[i].size) return 0;
    if (memcmp(E.row[i].chars, saved_rows[i].chars, (size_t)E.row[i].size) != 0)
      return 0;
  }
  return 1;
}

static void editor_recompute_dirty(void) {
  E.dirty = editor_matches_saved() ? 0 : 1;
}

/* --- partial screen refresh: rendered rows are cached per screen line, and
 * only lines whose content actually changed are re-emitted (positioned
 * explicitly). Full redraws happen only on start, resize, Ctrl-L or after
 * the help overlay. --- */

static char **cache_lines;
static int *cache_lens;
static int *cache_caps;
static int cache_alloc;
static int force_full;
static int last_wsrows;
static int last_wscols;
static char *welcome_buf;
static int welcome_cap;

static void cache_invalidate(void) {
  int i;
  for (i = 0; i < cache_alloc; i++) {
    free(cache_lines[i]);
    cache_lines[i] = NULL;
    cache_lens[i] = -1;
    cache_caps[i] = 0;
  }
}

static void cache_ensure(int y) {
  int i, na;
  char **nl;
  int *nlens, *ncaps;
  if (y < cache_alloc) return;
  na = cache_alloc ? cache_alloc * 2 : 32;
  if (na <= y) na = y + 1;
  nl = realloc(cache_lines, sizeof(char *) * (size_t)na);
  nlens = realloc(cache_lens, sizeof(int) * (size_t)na);
  ncaps = realloc(cache_caps, sizeof(int) * (size_t)na);
  if (nl == NULL || nlens == NULL || ncaps == NULL) die("cache_ensure");
  cache_lines = nl;
  cache_lens = nlens;
  cache_caps = ncaps;
  for (i = cache_alloc; i < na; i++) {
    cache_lines[i] = NULL;
    cache_lens[i] = -1;
    cache_caps[i] = 0;
  }
  cache_alloc = na;
}

static void cache_line_draw(struct abuf *ab, int y, const char *s, int len, int force) {
  char pos[32];
  char *nb;
  cache_ensure(y);
  if (!force && cache_lens[y] == len &&
      (len == 0 || memcmp(cache_lines[y], s, (size_t)len) == 0))
    return;
  {
    int plen = snprintf(pos, sizeof(pos), "\x1b[%d;1H", y + 1);
    ab_append(ab, pos, plen);
  }
  ab_append(ab, s, len);
  ab_append(ab, "\x1b[K", 3);
  if (cache_caps[y] < len + 1) {
    nb = realloc(cache_lines[y], (size_t)len + 1);
    if (nb == NULL) die("cache_line_draw");
    cache_lines[y] = nb;
    cache_caps[y] = len + 1;
  }
  if (len > 0) memcpy(cache_lines[y], s, (size_t)len);
  cache_lines[y][len] = '\0';
  cache_lens[y] = len;
}

/* --- robust full write: retries on EINTR and loops over partial writes --- */

static int write_all(int fd, const void *p0, size_t n) {
  const char *p = p0;
  while (n > 0) {
    ssize_t w = write(fd, p, n);
    if (w == -1) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (w == 0) return -1;
    p += w;
    n -= (size_t)w;
  }
  return 0;
}

/* --- crash recovery: when the editor is about to die with unsaved changes --
 * a fatal signal, or an out-of-memory exit through die() -- the buffer is
 * written to a side file so the work is not simply lost. The path is computed
 * ahead of time, in normal context, because the signal path may run only
 * async-signal-safe code. --- */

static char recovery_path[PATH_MAX + 64];
static char recovery_meta_path[PATH_MAX + 64];

/* Create whatever is missing on the way to dir. Directories that already exist
 * are not ours to judge: ~/.local/state is usually 755, and requiring it to be
 * private turned recovery off without a word. The privacy that matters is on the
 * directories holding the recovery files themselves. */
static int make_parent_dirs(const char *dir) {
  char path[PATH_MAX];
  struct stat st;
  char *p;
  if (snprintf(path, sizeof(path), "%s", dir) >= (int)sizeof(path)) return -1;
  for (p = path + 1; *p != '\0'; p++) {
    if (*p != '/') continue;
    *p = '\0';
    if (stat(path, &st) == -1 && mkdir(path, 0700) == -1 && errno != EEXIST)
      return -1;
    *p = '/';
  }
  return 0;
}

static int ensure_private_dir(const char *dir) {
  struct stat st;
  if (stat(dir, &st) == 0)
    return S_ISDIR(st.st_mode) && st.st_uid == getuid() &&
        (st.st_mode & 0077) == 0 ? 0 : -1;
  if (errno != ENOENT) return -1;

  if (make_parent_dirs(dir) == -1) return -1;
  if (mkdir(dir, 0700) == -1 && errno != EEXIST) return -1;
  if (stat(dir, &st) == -1 || !S_ISDIR(st.st_mode)) return -1;
  return st.st_uid == getuid() && (st.st_mode & 0077) == 0 ? 0 : -1;
}

/* The file this buffer's recovery data belongs to, as a resolved absolute path.
 * Going by the name as typed made notes.txt in one directory and notes.txt in
 * another the same file: one's unsaved text was offered to the other, and saving
 * the other deleted it. Resolved once in normal context, so the fatal paths that
 * write it need no allocation. */
static char recovery_target[PATH_MAX * 2 + 2];  /* a directory, '/' and a name */

static void recovery_resolve_target(const char *name) {
  char resolved[PATH_MAX], dir[PATH_MAX];
  if (realpath(name, resolved) != NULL) {
    snprintf(recovery_target, sizeof(recovery_target), "%s", resolved);
    return;
  }

  /* A file that doesn't exist yet still has a directory that can be resolved. */
  const char *base = name;
  snprintf(dir, sizeof(dir), "%s", name);
  char *slash = strrchr(dir, '/');
  if (slash == NULL) {
    snprintf(dir, sizeof(dir), ".");
  } else {
    base = name + (slash - dir) + 1;
    if (slash == dir) slash[1] = '\0';
    else *slash = '\0';
  }
  if (realpath(dir, resolved) != NULL) {
    snprintf(recovery_target, sizeof(recovery_target), "%s%s%s", resolved,
        strcmp(resolved, "/") == 0 ? "" : "/", base);
    return;
  }

  /* Nor does its directory. The name is the best there is, anchored here. */
  if (name[0] != '/' && getcwd(dir, sizeof(dir)) != NULL)
    snprintf(recovery_target, sizeof(recovery_target), "%s/%s", dir, name);
  else
    snprintf(recovery_target, sizeof(recovery_target), "%s", name);
}

static uint64_t recovery_hash(const char *s) {
  uint64_t h = UINT64_C(1469598103934665603);
  while (*s != '\0') {
    h ^= (unsigned char)*s++;
    h *= UINT64_C(1099511628211);
  }
  return h;
}

static void recovery_set_meta_path(void) {
  if (recovery_path[0] == '\0') {
    recovery_meta_path[0] = '\0';
    return;
  }
  snprintf(recovery_meta_path, sizeof(recovery_meta_path), "%s.meta",
      recovery_path);
}

/* Why recovery_path is empty, for the warning shown at startup: the directory
 * that could not be used, or empty if there was nowhere to look. */
static char recovery_unusable_dir[PATH_MAX];

static void build_recovery_path(void) {
  recovery_path[0] = '\0';
  recovery_meta_path[0] = '\0';
  recovery_unusable_dir[0] = '\0';
  recovery_target[0] = '\0';
  if (E.filename != NULL) recovery_resolve_target(E.filename);
  const char *test_dir = getenv("OLLY_RECOVERY_DIR");
  if (test_dir != NULL && *test_dir != '\0') {
    /* Test isolation hook: callers provide a private temporary directory,
     * while retaining the historical basename so existing recovery tests can
     * inspect the file directly. Production never uses this branch. */
    if (ensure_private_dir(test_dir) == -1) {
      snprintf(recovery_unusable_dir, sizeof(recovery_unusable_dir), "%s", test_dir);
      return;
    }
    const char *name = E.filename ? strrchr(recovery_target, '/') : NULL;
    name = name ? name + 1 : "anonymous";
    uint64_t hash = recovery_hash(E.filename ? recovery_target : "anonymous");
    snprintf(recovery_path, sizeof(recovery_path),
        "%s/%s-%016" PRIx64 ".olly-recover", test_dir, name, hash);
    recovery_set_meta_path();
    return;
  }

  char dir[PATH_MAX];
  const char *state = getenv("XDG_STATE_HOME");
  const char *home = getenv("HOME");
  if (state != NULL && *state != '\0')
    snprintf(dir, sizeof(dir), "%s/olly/recovery", state);
  else if (home != NULL && *home != '\0')
    snprintf(dir, sizeof(dir), "%s/.local/state/olly/recovery", home);
  else {
    return;
  }

  char parent[PATH_MAX];
  snprintf(parent, sizeof(parent), "%s", dir);
  char *slash = strrchr(parent, '/');
  if (slash != NULL) {
    *slash = '\0';
    if (ensure_private_dir(parent) == -1) {
      snprintf(recovery_unusable_dir, sizeof(recovery_unusable_dir), "%s", parent);
      return;
    }
  }
  if (ensure_private_dir(dir) == -1) {
    snprintf(recovery_unusable_dir, sizeof(recovery_unusable_dir), "%s", dir);
    return;
  }

  uint64_t hash = recovery_hash(E.filename ? recovery_target : "anonymous");
  if (E.filename != NULL)
    snprintf(recovery_path, sizeof(recovery_path), "%s/olly-%016" PRIx64 ".recover",
        dir, hash);
  else
    snprintf(recovery_path, sizeof(recovery_path), "%s/olly-%ld.recover",
        dir, (long)getpid());
  recovery_set_meta_path();
}

static void clear_recovery_files(void) {
  if (recovery_path[0] != '\0') unlink(recovery_path);
  if (recovery_meta_path[0] != '\0') unlink(recovery_meta_path);
}

/* Set while rows are being read in. Each row loaded marks the buffer dirty, but
 * nothing has been typed yet, so a failure then has no work to save. Writing a
 * checkpoint would store a partial file and overwrite any real recovery data. */
static int loading_rows;

/* Best effort recovery checkpoint. */
static void write_recovery_file(void) {
  if (!E.dirty || loading_rows || recovery_path[0] == '\0') return;
  int fd = open(recovery_path,
      O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd == -1) return;
  int j;
  for (j = 0; j < E.numrows; j++) {
    if (write_all(fd, E.row[j].chars, (size_t)E.row[j].size) == -1) break;
    if (write_all(fd, "\n", 1) == -1) break;
  }
  fsync(fd);
  close(fd);
  if (E.filename != NULL && recovery_meta_path[0] != '\0') {
    int meta = open(recovery_meta_path,
        O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (meta != -1) {
      if (write_all(meta, recovery_target, strlen(recovery_target)) == -1 ||
          write_all(meta, "\n", 1) == -1) {
        unlink(recovery_meta_path);
      }
      fsync(meta);
      close(meta);
    }
  }
}

/* Runs from atexit, where die() -- which calls exit() again -- would be
 * undefined behaviour. If the terminal is already gone there is nothing left
 * to restore anyway. */
static void disable_raw_mode(void) {
  write_all(STDOUT_FILENO, "\x1b[?2004l", 8);
  tcsetattr(STDIN_FILENO, TCSAFLUSH, &E.orig_termios);
}

/* A fatal signal bypasses atexit, so closing the terminal window or a plain
 * `kill` used to leave the terminal in raw mode, with no echo and no line
 * editing. Restore it, then re-raise so the process still dies by the signal.
 * Only async-signal-safe calls belong here. */
static volatile sig_atomic_t fatal_signal = 0;

static void handle_fatal_signal(int sig) {
  static const char reset[] = "\x1b[?2004l\x1b[?25h\x1b[2J\x1b[H";
  /* Recovery is completed in normal context after this handler returns.
   * Calling the serializer here would run open(), fsync(), and application
   * code from a signal handler, which is not async-signal-safe and can
   * deadlock if the signal interrupted libc or a mutation. */
  fatal_signal = sig;
  ssize_t ignored = write(STDOUT_FILENO, reset, sizeof(reset) - 1);
  (void)ignored;  /* nothing to do if the terminal is already gone */
}

static void finish_fatal_signal(void) {
  int sig = fatal_signal;
  if (sig == 0) return;
  fatal_signal = 0;
  disable_raw_mode();
  write_recovery_file();
  signal(sig, SIG_DFL);
  raise(sig);
}

/* Set from handle_winch, read from editor_read_key's poll loop. Only a flag
 * write, so it is safe from a signal handler; the actual resize (which
 * reallocates the render cache) happens back in normal context. */
static volatile sig_atomic_t got_winch = 0;

static void handle_winch(int sig) {
  (void)sig;
  got_winch = 1;
}

static void install_signal_handlers(void) {
  static const int sigs[] = {SIGHUP, SIGINT, SIGQUIT, SIGTERM};
  struct sigaction sa;
  size_t i;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = handle_fatal_signal;
  sigemptyset(&sa.sa_mask);
  /* The handler is reset to the default on entry, so the raise() in it ends
   * the process with the signal's normal action. */
  sa.sa_flags = (int)SA_RESETHAND;
  for (i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
    sigaction(sigs[i], &sa, NULL);

  /* SA_RESTART: a SIGWINCH landing mid-read transparently restarts the read
   * instead of failing it with EINTR, which editor_read_key would otherwise
   * treat as a fatal error. */
  struct sigaction wsa;
  memset(&wsa, 0, sizeof(wsa));
  wsa.sa_handler = handle_winch;
  sigemptyset(&wsa.sa_mask);
  wsa.sa_flags = SA_RESTART;
  sigaction(SIGWINCH, &wsa, NULL);
}

static void enable_raw_mode(void) {
  if (tcgetattr(STDIN_FILENO, &E.orig_termios) == -1) die("tcgetattr");
  atexit(disable_raw_mode);
  install_signal_handlers();

  struct termios raw = E.orig_termios;
  raw.c_iflag &= (tcflag_t)~(tcflag_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
  raw.c_oflag &= (tcflag_t)~(tcflag_t)OPOST;
  raw.c_cflag |= (tcflag_t)CS8;
  raw.c_lflag &= (tcflag_t)~(tcflag_t)(ECHO | ICANON | IEXTEN | ISIG);
  raw.c_cc[VMIN] = 0;
  raw.c_cc[VTIME] = 1;

  if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == -1) die("tcsetattr");

  /* Have the terminal mark pastes. Without this a paste is indistinguishable
   * from typing, so any control bytes in it run as commands: text copied from a
   * web page could save over a file with Ctrl-S, a path and Enter. */
  write_all(STDOUT_FILENO, "\x1b[?2004h", 8);
}

static int read_byte(unsigned char *c) {
  return read(STDIN_FILENO, c, 1) == 1;
}

/* --- bracketed paste: the terminal wraps a paste in \x1b[200~ ... \x1b[201~, and
 * everything between is data, read here in one go and acted on by whoever asked
 * for the key. --- */

#define PASTE_MAX (256 * 1024 * 1024)
/* Reads time out every 100ms. A paste whose end never comes must not swallow the
 * keyboard forever, but a slow link can pause mid-paste, and ending too soon
 * would turn the rest of it back into keystrokes. So be generous. */
#define PASTE_IDLE_TICKS 20

static char *paste_buf;
static size_t paste_len;
static size_t paste_cap;
static int paste_truncated;

static void paste_append(char c) {
  if (paste_len == PASTE_MAX) {
    paste_truncated = 1;
    return;
  }
  if (paste_len == paste_cap) {
    paste_cap = paste_cap ? paste_cap * 2 : 4096;
    paste_buf = xrealloc(paste_buf, paste_cap);
  }
  paste_buf[paste_len++] = c;
}

static void read_paste(void) {
  static const char end[] = "\x1b[201~";
  const size_t end_len = sizeof(end) - 1;
  size_t matched = 0;
  int idle = 0;
  paste_len = 0;
  paste_truncated = 0;
  for (;;) {
    unsigned char c;
    ssize_t n = read(STDIN_FILENO, &c, 1);
    if (fatal_signal) finish_fatal_signal();
    if (n != 1) {
      if (n == -1 && errno != EAGAIN && errno != EINTR) die("read");
      if (++idle >= PASTE_IDLE_TICKS) return;
      continue;
    }
    idle = 0;
    if ((char)c == end[matched]) {
      if (++matched == end_len) return;
      continue;
    }
    /* What looked like the end marker wasn't, so it's data after all. */
    size_t i;
    for (i = 0; i < matched; i++) paste_append(end[i]);
    matched = 0;
    if ((char)c == end[0]) matched = 1;
    else paste_append((char)c);
  }
}

/* Read a string the terminal sent (an OSC, DCS, SOS, PM or APC) through to its
 * terminator and discard it, given that its opening two bytes are gone. These
 * only arrive as replies to queries. Left unread, the contents became keystrokes,
 * typing into the buffer, and any control bytes in them ran as commands. ST ends
 * all of them, and BEL also ends an OSC. A pause means it isn't coming. */
static void skip_terminal_string(int is_osc) {
  unsigned char b;
  while (read_byte(&b)) {
    if (is_osc && b == 0x07) return;
    if (b == 0x1b) {
      read_byte(&b);  /* the '\\' of an ST */
      return;
    }
  }
}

/* Escape sequences are consumed in full, to their terminating byte, even when
 * the result is a key we do not map. A sequence that was only partly consumed
 * used to leave its tail in the input stream, where it arrived as ordinary
 * characters and was inserted into the buffer -- pressing Ctrl-Right, for
 * example, typed a literal "5C" into the file. */
/* Set by editor_read_key when the key just returned arrived with the Shift
 * modifier (CSI form, e.g. Shift+Right is "\x1b[1;2C"). Read by
 * editor_process_keypress to extend a selection; smuggled out-of-band like
 * WINCH_KEY so the key enum stays a plain int. Reset on every call. */
static int last_key_shift = 0;

static int editor_read_key(void) {
  ssize_t nread;
  unsigned char c;
  last_key_shift = 0;
  /* A fatal signal is finished here rather than handed back as a key. Every wait
   * for input passes through this function, and a prompt or dialog that didn't
   * recognize such a key would carry on: closing the terminal then left Olly
   * spinning with the work unsaved. Rows are never mid-change while reading a
   * key, so the buffer is safe to write out. */
  if (fatal_signal) finish_fatal_signal();
  while ((nread = read(STDIN_FILENO, &c, 1)) != 1) {
    if (fatal_signal) finish_fatal_signal();
    if (nread == -1 && errno != EAGAIN) die("read");
    /* VMIN=0/VTIME=1 already wakes this loop roughly every 100ms even with
     * no key pressed; piggyback on that wakeup to notice a resize instead of
     * waiting for the next real keystroke to redraw at the new size. */
    if (got_winch) {
      got_winch = 0;
      return WINCH_KEY;
    }
  }

  if (c != '\x1b') return c;

  unsigned char b;
  if (!read_byte(&b)) return '\x1b';

  if (b == ']' || b == 'P' || b == 'X' || b == '^' || b == '_') {
    skip_terminal_string(b == ']');
    return WINCH_KEY;
  }

  if (b == '[') {
    /* CSI: parameter bytes 0x30-0x3f, intermediates 0x20-0x2f, then a final
     * byte in 0x40-0x7e. Modifiers ride in the parameters (Ctrl-Right is
     * "\x1b[1;5C"), so the final byte alone selects the key. */
    char params[24];
    size_t n = 0;
    unsigned char final;
    for (;;) {
      if (!read_byte(&b)) return '\x1b';
      if (b >= 0x40 && b <= 0x7e) { final = b; break; }
      if (n < sizeof(params) - 1) params[n++] = (char)b;
    }
    params[n] = '\0';

    /* The modifier, if any, rides after the ';' in the parameters ("\x1b[1;2C"
     * = Shift+Right). The value is one more than a bitfield (shift=1, alt=2,
     * ctrl=4), so a set low bit means Shift was held. Only consumed as a
     * side signal; the returned key is still selected by `final`, and the
     * sequence is always read to its terminator so nothing leaks to the
     * buffer regardless. */
    char *semi = strchr(params, ';');
    if (semi != NULL) {
      int mod = atoi(semi + 1);
      if (mod >= 2) last_key_shift = (mod - 1) & 0x01;
    }

    switch (final) {
      case 'A': return ARROW_UP;
      case 'B': return ARROW_DOWN;
      case 'C': return ARROW_RIGHT;
      case 'D': return ARROW_LEFT;
      case 'H': return HOME_KEY;
      case 'F': return END_KEY;
      case '~':
        switch (atoi(params)) {
          case 1: return HOME_KEY;
          case 3: return DEL_KEY;
          case 4: return END_KEY;
          case 5: return PAGE_UP;
          case 6: return PAGE_DOWN;
          case 7: return HOME_KEY;
          case 8: return END_KEY;
          case 200: read_paste(); return PASTE_KEY;
          case 201: return WINCH_KEY;  /* an end marker with no paste to end */
        }
        break;
    }
    return '\x1b';
  }

  if (b == 'O') {
    /* SS3, sent for the cursor keys in application mode. */
    if (!read_byte(&b)) return '\x1b';
    switch (b) {
      case 'A': return ARROW_UP;
      case 'B': return ARROW_DOWN;
      case 'C': return ARROW_RIGHT;
      case 'D': return ARROW_LEFT;
      case 'H': return HOME_KEY;
      case 'F': return END_KEY;
    }
  }

  return '\x1b';
}

static int get_cursor_position(int *rows, int *cols) {
  char buf[32];
  unsigned int i = 0;

  if (write(STDOUT_FILENO, "\x1b[6n", 4) != 4) return -1;

  while (i < sizeof(buf) - 1) {
    if (read(STDIN_FILENO, &buf[i], 1) != 1) break;
    if (buf[i] == 'R') break;
    i++;
  }
  buf[i] = '\0';

  if (buf[0] != '\x1b' || buf[1] != '[') return -1;
  if (sscanf(&buf[2], "%d;%d", rows, cols) != 2) return -1;
  return 0;
}

static int get_window_size(int *rows, int *cols) {
  struct winsize ws;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == -1 || ws.ws_col == 0) {
    if (write(STDOUT_FILENO, "\x1b[999C\x1b[999B", 12) != 12) return -1;
    return get_cursor_position(rows, cols);
  } else {
    *cols = ws.ws_col;
    *rows = ws.ws_row;
    return 0;
  }
}

static void editor_update_row(erow *row) {
  int tabs = 0;
  int j;

  for (j = 0; j < row->size; j++)
    if (row->chars[j] == '\t') tabs++;

  /* With no tabs, render is byte-for-byte chars, so alias it rather than keep
   * a second copy of every line. rcap > 0 marks an owned render buffer (always
   * a distinct allocation); rcap == 0 marks an alias to chars -- or a stale
   * pointer to a chars block a mutator just reallocated, which is why the
   * alias case must never free it. editor_free_row keys off rcap the same way. */
  if (tabs == 0) {
    if (row->rcap > 0) free(row->render);
    row->render = row->chars;
    row->rsize = row->size;
    row->rcap = 0;
    return;
  }

  if (row->rcap == 0) row->render = NULL;
  {
    /* 64-bit: a long run of tabs would overflow an int here, and the wrapped
     * size then undersized the buffer filled below. */
    int64_t need = (int64_t)row->size + (int64_t)tabs * (KILO_TAB_STOP - 1) + 1;
    if (need > INT_MAX) die_too_large("line too long");
    if (row->rcap < (int)need) {
      row->render = xrealloc(row->render, (size_t)need);
      row->rcap = (int)need;
    }
  }

  int idx = 0;
  for (j = 0; j < row->size; j++) {
    if (row->chars[j] == '\t') {
      row->render[idx++] = ' ';
      while (idx % KILO_TAB_STOP != 0) row->render[idx++] = ' ';
    } else {
      row->render[idx++] = row->chars[j];
    }
  }
  row->render[idx] = '\0';
  row->rsize = idx;
}

static void editor_insert_row(int at, char *s, size_t len) {
  if (at < 0 || at > E.numrows) return;
  row_size_check(0, len);
  /* Build the new row completely before touching the array. The memmove below
   * duplicates each shifted row's pointers into the next slot for an instant;
   * if an allocation failed after that and died, editor_cleanup would free
   * the duplicated pointer twice. Doing every step that can fail first means a
   * failure here dies with the array still consistent. */
  erow nr;
  nr.size = (int)len;
  nr.chars = xmalloc(len + 1);
  memcpy(nr.chars, s, len);
  nr.chars[len] = '\0';
  nr.rsize = 0;
  nr.render = NULL;
  nr.rcap = 0;
  nr.crlf = E.eol_crlf;  /* default; loaders and splitters override it */
  editor_update_row(&nr);

  /* Double the capacity when full, so loading an n-line file costs O(log n)
   * reallocations rather than one per line. */
  if (E.numrows == E.rowcap) {
    if (E.rowcap > INT_MAX / 2) die_too_large("too many lines");
    E.rowcap = E.rowcap ? E.rowcap * 2 : 32;
    E.row = xrealloc(E.row, sizeof(erow) * (size_t)E.rowcap);
  }
  memmove(&E.row[at + 1], &E.row[at],
      sizeof(erow) * (size_t)(E.numrows - at));

  E.row[at] = nr;

  E.numrows++;
  E.dirty++;
}

static void editor_free_row(erow *row) {
  if (row->rcap > 0) free(row->render);  /* rcap > 0 => render is owned */
  free(row->chars);
}

static void editor_delete_row(int at) {
  if (at < 0 || at >= E.numrows) return;
  editor_free_row(&E.row[at]);
  memmove(&E.row[at], &E.row[at + 1],
      sizeof(erow) * (size_t)(E.numrows - at - 1));
  E.numrows--;
  E.dirty++;
}

static void editor_row_insert_char(erow *row, int at, int c) {
  if (at < 0 || at > row->size) at = row->size;
  row_size_check(row->size, 1);
  row->chars = xrealloc(row->chars, (size_t)row->size + 2);
  memmove(&row->chars[at + 1], &row->chars[at],
      (size_t)(row->size - at + 1));
  row->size++;
  row->chars[at] = (char)c;
  editor_update_row(row);
  E.dirty++;
}

static void editor_row_append_string(erow *row, char *s, size_t len) {
  row_size_check(row->size, len);
  row->chars = xrealloc(row->chars, (size_t)row->size + len + 1);
  memcpy(&row->chars[row->size], s, len);
  row->size += (int)len;
  row->chars[row->size] = '\0';
  editor_update_row(row);
}

static void editor_row_insert_n(erow *row, int at, const char *s, size_t n) {
  if (at < 0 || at > row->size) at = row->size;
  row_size_check(row->size, n);
  row->chars = xrealloc(row->chars, (size_t)row->size + n + 1);
  memmove(&row->chars[(size_t)at + n], &row->chars[at],
      (size_t)(row->size - at + 1));
  memcpy(&row->chars[at], s, n);
  row->size += (int)n;
  editor_update_row(row);
  E.dirty++;
}

static void editor_row_delete_n(erow *row, int at, int n) {
  if (at < 0 || at + n > row->size) return;
  memmove(&row->chars[at], &row->chars[at + n],
      (size_t)(row->size - at - n));
  row->size -= n;
  row->chars[row->size] = '\0';
  editor_update_row(row);
  E.dirty++;
}

static struct uchange *uc_new(int kind, int row, int at, const char *text, size_t len) {
  struct uchange *u = xmalloc(sizeof(struct uchange));
  u->kind = kind;
  u->row = row;
  u->at = at;
  u->back = 0;
  u->len = len;
  u->text = xmalloc(len + 1);
  if (len) memcpy(u->text, text, len);
  u->text[len] = '\0';
  u->cx0 = 0;
  u->cy0 = 0;
  u->cx1 = 0;
  u->cy1 = 0;
  u->up_crlf = 0;
  u->lo_crlf = 0;
  u->group = U.active_group;
  return u;
}

/* --- history caps ----------------------------------------------------------
 * Both stacks evict their oldest entries past the caps, so an editing bug
 * (or a pathological session) that pushes forever can degrade undo depth
 * but never consume unbounded memory. The step cap can be lowered through
 * OLLY_UNDO_STEPS for testing. */
#define UNDO_MAX_STEPS 32768
#define UNDO_MAX_BYTES (16 * 1024 * 1024)
static int undo_max_steps = UNDO_MAX_STEPS;

static void undo_stack_trim(struct uchange **s, int *n, size_t *bytes);
static void uc_free(struct uchange *u);

static void undo_push(struct uchange *u) {
  if (U.undo_n == U.undo_cap) {
    U.undo_cap = U.undo_cap ? U.undo_cap * 2 : 32;
    U.undo = xrealloc(U.undo, sizeof(struct uchange *) * (size_t)U.undo_cap);
  }
  U.undo[U.undo_n++] = u;
  U.undo_bytes += u->len + sizeof(struct uchange);
  undo_stack_trim(U.undo, &U.undo_n, &U.undo_bytes);
}

static void redo_push(struct uchange *u) {
  if (U.redo_n == U.redo_cap) {
    U.redo_cap = U.redo_cap ? U.redo_cap * 2 : 32;
    U.redo = xrealloc(U.redo, sizeof(struct uchange *) * (size_t)U.redo_cap);
  }
  U.redo[U.redo_n++] = u;
  U.redo_bytes += u->len + sizeof(struct uchange);
  undo_stack_trim(U.redo, &U.redo_n, &U.redo_bytes);
}

/* Take the top record off a stack. It leaves that stack's byte count too: a count
 * that only ever grew would hit the cap after enough undo and redo, and history
 * would be evicted that was well within it. */
static struct uchange *undo_pop(void) {
  struct uchange *u = U.undo[--U.undo_n];
  U.undo_bytes -= u->len + sizeof(struct uchange);
  return u;
}

static struct uchange *redo_pop(void) {
  struct uchange *u = U.redo[--U.redo_n];
  U.redo_bytes -= u->len + sizeof(struct uchange);
  return u;
}

static void clear_redo(void) {
  int i;
  for (i = 0; i < U.redo_n; i++) {
    free(U.redo[i]->text);
    free(U.redo[i]);
  }
  U.redo_n = 0;
  U.redo_bytes = 0;
}

/* Multi-edit operations (replace-all) push several uchanges that must undo
 * and redo as one step. Every uchange created between begin/end is stamped
 * with the same group id (in uc_new); editor_undo/editor_redo then pop the
 * whole run in one call instead of stopping after the first entry. The undo
 * and redo stacks are LIFO, so popping the undo stack already visits a
 * group in the reverse of its push order -- and pushing those same popped
 * entries onto the redo stack, in that same pop order, leaves the redo
 * stack ready to replay the group in its original forward order. No extra
 * bookkeeping is needed for either direction. */
static void undo_group_begin(void) {
  U.group_seq++;
  U.active_group = U.group_seq;
}

static void undo_group_end(void) {
  U.active_group = 0;
  /* Without this, the next typed character could coalesce into the group's
   * trailing insert (see the !U.locked check in editor_insert_char),
   * silently pulling an unrelated keystroke inside the group's undo step. */
  U.locked = 1;
}

static void editor_free_undo_redo(void) {
  int i;
  for (i = 0; i < U.undo_n; i++) {
    free(U.undo[i]->text);
    free(U.undo[i]);
  }
  for (i = 0; i < U.redo_n; i++) {
    free(U.redo[i]->text);
    free(U.redo[i]);
  }
  free(U.undo);
  free(U.redo);
  U.undo = NULL;
  U.redo = NULL;
  U.undo_n = 0;
  U.undo_cap = 0;
  U.undo_bytes = 0;
  U.redo_n = 0;
  U.redo_cap = 0;
  U.redo_bytes = 0;
  U.locked = 0;
}

static void uc_free(struct uchange *u) {
  free(u->text);
  free(u);
}

/* Evict oldest entries until both caps hold again. Dropping the bottom of
 * the stack can only truncate the oldest undo step (possibly the tail of a
 * group); the group walk on undo already stops at the stack bottom, so a
 * truncated group simply undoes fewer changes and stays consistent. */
static void undo_stack_trim(struct uchange **s, int *n, size_t *bytes) {
  while (*n > 1 && (*n > undo_max_steps || *bytes > UNDO_MAX_BYTES)) {
    *bytes -= s[0]->len + sizeof(struct uchange);
    uc_free(s[0]);
    memmove(s, s + 1, sizeof(struct uchange *) * (size_t)(*n - 1));
    (*n)--;
  }
}

static void uc_do_insert(struct uchange *u) {
  editor_row_insert_n(&E.row[u->row], u->at, u->text, u->len);
}

static void uc_do_delete(struct uchange *u) {
  editor_row_delete_n(&E.row[u->row], u->at, (int)u->len);
}

static void uc_do_join(struct uchange *u) {
  editor_row_append_string(&E.row[u->row], E.row[u->row + 1].chars,
      (size_t)E.row[u->row + 1].size);
  editor_delete_row(u->row + 1);
  E.row[u->row].crlf = u->lo_crlf;  /* merged line keeps the lower ending */
}

static void uc_do_split(struct uchange *u) {
  erow *row = &E.row[u->row];
  editor_insert_row(u->row + 1, row->chars + u->at,
      (size_t)(row->size - u->at));
  row = &E.row[u->row];
  row->size = u->at;
  row->chars[row->size] = '\0';
  row->crlf = u->up_crlf;
  E.row[u->row + 1].crlf = u->lo_crlf;
  editor_update_row(row);
}

static void uc_do_newrow(struct uchange *u) {
  editor_insert_row(u->row, "", 0);
}

static void uc_do_delrow(struct uchange *u) {
  editor_delete_row(u->row);
}

static void uc_apply(struct uchange *u, int redo) {
  if (redo) {
    switch (u->kind) {
      case UC_INSERT: uc_do_insert(u); break;
      case UC_DELETE: uc_do_delete(u); break;
      case UC_JOIN: uc_do_join(u); break;
      case UC_SPLIT: uc_do_split(u); break;
      case UC_NEWROW: uc_do_newrow(u); break;
    }
    E.cx = u->cx1;
    E.cy = u->cy1;
  } else {
    switch (u->kind) {
      case UC_INSERT: uc_do_delete(u); break;
      case UC_DELETE: uc_do_insert(u); break;
      case UC_JOIN: uc_do_split(u); break;
      case UC_SPLIT: uc_do_join(u); break;
      case UC_NEWROW: uc_do_delrow(u); break;
    }
    E.cx = u->cx0;
    E.cy = u->cy0;
  }
  editor_recompute_dirty();
}

static void editor_undo(void) {
  if (U.undo_n == 0) {
    editor_set_status_message("Nothing to undo");
    return;
  }
  struct uchange *u = undo_pop();
  int group = u->group;
  uc_apply(u, 0);
  redo_push(u);
  /* Keep popping while the top of the stack belongs to the same group --
   * already in reverse push order, since both stacks are LIFO. */
  while (group != 0 && U.undo_n > 0 && U.undo[U.undo_n - 1]->group == group) {
    u = undo_pop();
    uc_apply(u, 0);
    redo_push(u);
  }
  U.locked = 1;
  editor_set_status_message("Undo");
}

static void editor_redo(void) {
  if (U.redo_n == 0) {
    editor_set_status_message("Nothing to redo");
    return;
  }
  struct uchange *u = redo_pop();
  int group = u->group;
  uc_apply(u, 1);
  undo_push(u);
  while (group != 0 && U.redo_n > 0 && U.redo[U.redo_n - 1]->group == group) {
    u = redo_pop();
    uc_apply(u, 1);
    undo_push(u);
  }
  U.locked = 1;
  editor_set_status_message("Redo");
}

/* Display column of the cursor at byte offset cx: tabs advance to the next
 * tab stop, other characters advance by their display width (0 for combining
 * marks, 2 for wide glyphs). This is what positions the on-screen cursor and
 * drives horizontal scrolling. */
static int editor_row_cx_to_rx(erow *row, int cx) {
  int rx = 0, j = 0;
  while (j < cx) {
    if (row->chars[j] == '\t') {
      rx += KILO_TAB_STOP - (rx % KILO_TAB_STOP);
      j++;
    } else {
      int nb;
      rx += utf8_char_cols(row->chars, row->size, j, &nb);
      j += nb;
    }
  }
  return rx;
}

/* Character index of the cursor at byte offset cx: the count of whole
 * characters before it, regardless of how wide any of them render (a tab or
 * a double-width glyph is one character, not eight or two). This is what
 * the status bar reports as "Col" -- a tab-stop- or wide-glyph-aware display
 * column would jump around in a way that doesn't match "the Nth character
 * in the line," which is what most editors and tools mean by column. */
static int editor_row_cx_to_charcol(erow *row, int cx) {
  int col = 0, j = 0;
  while (j < cx) {
    j += utf8_char_bytes(row->chars, row->size, j);
    col++;
  }
  return col;
}

/* Byte offset of the cursor within render (tabs expand to spaces there). The
 * search matches on render bytes, so it needs the cursor as a render byte
 * offset, not as a display column. */
static int editor_row_cx_to_rbyte(erow *row, int cx) {
  int rb = 0, j = 0;
  while (j < cx) {
    if (row->chars[j] == '\t') {
      rb += KILO_TAB_STOP - (rb % KILO_TAB_STOP);
      j++;
    } else {
      int nb = utf8_char_bytes(row->chars, row->size, j);
      rb += nb;
      j += nb;
    }
  }
  return rb;
}

/* Inverse of the above: map a render byte offset (where a search matched) back
 * to a byte offset in chars. */
static int editor_render_byte_to_cx(erow *row, int rbyte) {
  int rb = 0, cx = 0;
  while (cx < row->size) {
    int nb;
    if (row->chars[cx] == '\t') {
      rb += KILO_TAB_STOP - (rb % KILO_TAB_STOP);
      nb = 1;
    } else {
      nb = utf8_char_bytes(row->chars, row->size, cx);
      rb += nb;
    }
    if (rb > rbyte) return cx;
    cx += nb;
  }
  return row->size;
}

static void editor_insert_char(int c) {
  int pre_cx = E.cx, pre_cy = E.cy;
  if (E.cy == E.numrows) {
    editor_insert_row(E.numrows, "", 0);
    struct uchange *ur = uc_new(UC_NEWROW, E.cy, 0, "", 0);
    ur->cx0 = pre_cx;
    ur->cy0 = pre_cy;
    ur->cx1 = pre_cx;
    ur->cy1 = pre_cy;
    undo_push(ur);
  }
  editor_row_insert_char(&E.row[E.cy], E.cx, c);
  E.cx++;

  struct uchange *top = U.undo_n ? U.undo[U.undo_n - 1] : NULL;
  if (!U.locked && top && top->kind == UC_INSERT && top->row == E.cy &&
      top->at + (int)top->len == E.cx - 1) {
    top->text = xrealloc(top->text, top->len + 2);
    top->text[top->len++] = (char)c;
    top->text[top->len] = '\0';
    U.undo_bytes++;
    top->cx1 = E.cx;
    top->cy1 = E.cy;
  } else {
    char ch = (char)c;
    struct uchange *u = uc_new(UC_INSERT, E.cy, E.cx - 1, &ch, 1);
    u->cx0 = pre_cx;
    u->cy0 = pre_cy;
    u->cx1 = E.cx;
    u->cy1 = E.cy;
    undo_push(u);
    clear_redo();
  }
  U.locked = 0;
}

static void editor_insert_newline(void) {
  if (E.cx == 0) {
    struct uchange *u = uc_new(UC_NEWROW, E.cy, 0, "", 0);
    u->cx0 = 0;
    u->cy0 = E.cy;
    u->cx1 = 0;
    u->cy1 = E.cy + 1;
    undo_push(u);
    editor_insert_row(E.cy, "", 0);
  } else {
    erow *row = &E.row[E.cy];
    int old_crlf = row->crlf;
    struct uchange *u =
        uc_new(UC_SPLIT, E.cy, E.cx, row->chars + E.cx,
            (size_t)(row->size - E.cx));
    u->cx0 = E.cx;
    u->cy0 = E.cy;
    u->cx1 = 0;
    u->cy1 = E.cy + 1;
    u->up_crlf = E.eol_crlf;  /* the freshly created break */
    u->lo_crlf = old_crlf;    /* moved-down tail keeps the old terminator */
    undo_push(u);
    editor_insert_row(E.cy + 1, &row->chars[E.cx],
        (size_t)(row->size - E.cx));
    row = &E.row[E.cy];
    row->size = E.cx;
    row->chars[row->size] = '\0';
    row->crlf = E.eol_crlf;
    E.row[E.cy + 1].crlf = old_crlf;
    editor_update_row(row);
  }
  E.cy++;
  E.cx = 0;
  clear_redo();
  U.locked = 0;
}

static void editor_delete_char(void) {
  if (E.cy > E.numrows) return;
  int pre_cx = E.cx, pre_cy = E.cy;

  /* The cursor rests on the phantom row past the last line (where typing
   * starts a new line): backspace deletes from the end of the real last
   * line instead. The undo record still restores the phantom position. */
  if (E.cy == E.numrows) {
    if (E.numrows == 0) return;
    E.cy = E.numrows - 1;
    E.cx = E.row[E.cy].size;
  }
  if (E.cx == 0 && E.cy == 0) return;

  erow *row = &E.row[E.cy];
  if (E.cx > 0) {
    int at = utf8_prev(row->chars, E.cx);
    int nbytes = E.cx - at;
    struct uchange *top = U.undo_n ? U.undo[U.undo_n - 1] : NULL;
    /* A run of single-byte backspaces coalesces into one undo step. A
     * multibyte character is deleted as its own step -- simpler, and rare
     * enough that grouping it buys little. */
    if (nbytes == 1 && !U.locked && top && top->kind == UC_DELETE &&
        top->row == E.cy && top->at == E.cx && top->back) {
      char *nt = xmalloc(top->len + 2);
      nt[0] = row->chars[at];
      memcpy(nt + 1, top->text, top->len);
      nt[top->len + 1] = '\0';
      free(top->text);
      top->text = nt;
      top->len++;
      U.undo_bytes++;
      top->at--;
      top->cx1 = at;
      top->cy1 = E.cy;
    } else {
      struct uchange *u = uc_new(UC_DELETE, E.cy, at, row->chars + at,
                                 (size_t)nbytes);
      u->back = 1;
      u->cx0 = pre_cx;
      u->cy0 = pre_cy;
      u->cx1 = at;
      u->cy1 = E.cy;
      undo_push(u);
      clear_redo();
    }
    editor_row_delete_n(row, at, nbytes);
    E.cx = at;
  } else {
    erow *prev = &E.row[E.cy - 1];
    int lo = row->crlf;  /* the line pulled up carries the surviving ending */
    struct uchange *u =
        uc_new(UC_JOIN, E.cy - 1, prev->size, row->chars,
            (size_t)row->size);
    u->cx0 = pre_cx;
    u->cy0 = pre_cy;
    u->cx1 = prev->size;
    u->cy1 = E.cy - 1;
    u->up_crlf = prev->crlf;
    u->lo_crlf = lo;
    undo_push(u);
    clear_redo();
    E.cx = prev->size;
    editor_row_append_string(prev, row->chars, (size_t)row->size);
    editor_delete_row(E.cy);
    E.cy--;
    E.row[E.cy].crlf = lo;
  }
  U.locked = 0;
}

static void editor_del_char(void) {
  if (E.cy >= E.numrows) return;
  int pre_cx = E.cx, pre_cy = E.cy;
  erow *row = &E.row[E.cy];
  if (E.cx < row->size) {
    int nbytes = utf8_char_bytes(row->chars, row->size, E.cx);
    struct uchange *top = U.undo_n ? U.undo[U.undo_n - 1] : NULL;
    if (nbytes == 1 && !U.locked && top && top->kind == UC_DELETE &&
        top->row == E.cy && top->at == E.cx && !top->back) {
      size_t at = (size_t)E.cx;
      size_t l = top->len;
      top->text = xrealloc(top->text, l + 2);
      top->text[l] = row->chars[at];
      top->text[l + 1] = '\0';
      top->len++;
      U.undo_bytes++;
      top->cx1 = E.cx;
      top->cy1 = E.cy;
    } else {
      struct uchange *u = uc_new(UC_DELETE, E.cy, E.cx, row->chars + E.cx,
                                 (size_t)nbytes);
      u->back = 0;
      u->cx0 = pre_cx;
      u->cy0 = pre_cy;
      u->cx1 = E.cx;
      u->cy1 = E.cy;
      undo_push(u);
      clear_redo();
    }
    editor_row_delete_n(row, E.cx, nbytes);
  } else if (E.cy < E.numrows - 1) {
    int lo = E.row[E.cy + 1].crlf;  /* lower line's terminator survives */
    struct uchange *u =
        uc_new(UC_JOIN, E.cy, row->size, E.row[E.cy + 1].chars,
            (size_t)E.row[E.cy + 1].size);
    u->cx0 = pre_cx;
    u->cy0 = pre_cy;
    u->cx1 = row->size;
    u->cy1 = E.cy;
    u->up_crlf = row->crlf;
    u->lo_crlf = lo;
    undo_push(u);
    clear_redo();
    editor_row_append_string(row, E.row[E.cy + 1].chars,
        (size_t)E.row[E.cy + 1].size);
    editor_delete_row(E.cy + 1);
    row->crlf = lo;
  }
  U.locked = 0;
}

static void editor_move_cursor(int key) {
  erow *row = (E.cy >= E.numrows) ? NULL : &E.row[E.cy];

  switch (key) {
    case ARROW_LEFT:
      if (E.cx != 0) {
        E.cx = utf8_prev(row->chars, E.cx);
      } else if (E.cy > 0) {
        E.cy--;
        E.cx = E.row[E.cy].size;
      }
      break;
    case ARROW_RIGHT:
      if (row && E.cx < row->size) {
        E.cx += utf8_char_bytes(row->chars, row->size, E.cx);
      } else if (row && E.cx == row->size) {
        E.cy++;
        E.cx = 0;
      }
      break;
    case ARROW_UP:
      if (E.cy != 0) E.cy--;
      break;
    case ARROW_DOWN:
      if (E.cy < E.numrows) E.cy++;
      break;
  }

  row = (E.cy >= E.numrows) ? NULL : &E.row[E.cy];
  if (row) {
    if (E.cx > row->size) E.cx = row->size;
    /* A vertical move can land the byte offset inside a character on the new
     * line; step back to the character boundary. Only a vertical move: a move
     * along the line is already on a boundary, even on a stray byte, and stepping
     * back from one left Right stuck there. */
    if (key == ARROW_UP || key == ARROW_DOWN)
      while (E.cx > 0 && E.cx < row->size &&
             utf8_is_cont((unsigned char)row->chars[E.cx]))
        E.cx = utf8_prev(row->chars, E.cx);
  } else {
    E.cx = 0;
  }
}

static void editor_scroll(void) {
  E.rx = 0;
  if (E.cy < E.numrows) {
    E.rx = editor_row_cx_to_rx(&E.row[E.cy], E.cx);
  }

  if (E.cy < E.rowoff) E.rowoff = E.cy;
  if (E.cy >= E.rowoff + E.screenrows) E.rowoff = E.cy - E.screenrows + 1;
  if (E.rx < E.coloff) E.coloff = E.rx;
  if (E.rx >= E.coloff + TEXT_COLS()) E.coloff = E.rx - TEXT_COLS() + 1;
}

/* --- selection: an anchor (sx,sy) plus the live cursor (cx,cy). Movement with
 * Shift held extends it (setting the anchor on the first shifted move); any
 * other key drops it. The covered text is highlighted in reverse video by
 * editor_draw_text_row(), and the byte count is surfaced in the status bar. --- */

static void selection_clear(void) {
  E.sel_active = 0;
}

/* Order the anchor and cursor into a top-left / bottom-right pair, clamped to
 * valid rows so the phantom line past the last row never indexes out of
 * bounds. Returns 0 (leaving the outputs undefined) when no selection. */
static int selection_range(int *ax, int *ay, int *bx, int *by) {
  if (!E.sel_active) return 0;
  int y0 = E.sy, y1 = E.cy, x0 = E.sx, x1 = E.cx;
  if (y0 > y1 || (y0 == y1 && x0 > x1)) {
    int ty = y0, tx = x0;
    y0 = y1; x0 = x1; y1 = ty; x1 = tx;
  }
  if (y0 < 0) y0 = 0;
  if (y1 > E.numrows) y1 = E.numrows;
  *ay = y0; *ax = x0; *by = y1; *bx = x1;
  /* The phantom line past the last row has no characters, so a selection that
   * runs off the end of the buffer always ends at column 0 of it. */
  if (*by == E.numrows) *bx = 0;
  return 1;
}

/* Bytes spanned by the selection, counting one per internal line break. Used
 * only for the status-bar count, so whether a line break is "one byte" is a
 * display choice rather than a correctness one. */
static size_t selection_bytes(void) {
  int ax, ay, bx, by;
  if (!selection_range(&ax, &ay, &bx, &by)) return 0;
  if (ay == by) {
    int sz = (ay < E.numrows) ? E.row[ay].size : 0;
    if (ax < 0) ax = 0;
    if (bx > sz) bx = sz;
    return (bx > ax) ? (size_t)(bx - ax) : 0;
  }
  size_t total = 0;
  if (ay < E.numrows) total += (size_t)(E.row[ay].size - ax);
  int i;
  for (i = ay + 1; i < by && i < E.numrows; i++) total += (size_t)E.row[i].size;
  total += (size_t)bx;
  total += (size_t)(by - ay);
  return total;
}

/* The selected display-column range on row 'filerow' as absolute columns
 * [out0, out1); out1 <= out0 when no text on this row is selected. Selection
 * endpoints are byte offsets into row->chars, mapped through
 * editor_row_cx_to_rx() so the highlight lands on the rendered glyphs (tab
 * stops and wide glyphs already accounted for). The whole interior span of a
 * multi-line selection is covered; the top row starts at the anchor and the
 * bottom row ends at the far edge. */
static void selection_row_rx(int filerow, int *out0, int *out1) {
  *out0 = 0;
  *out1 = 0;
  int ax, ay, bx, by;
  if (!selection_range(&ax, &ay, &bx, &by)) return;
  if (filerow < ay || filerow > by || filerow >= E.numrows) return;
  erow *r = &E.row[filerow];
  if (ay == by) {
    if (bx > ax) {
      *out0 = editor_row_cx_to_rx(r, ax);
      *out1 = editor_row_cx_to_rx(r, bx);
    }
  } else if (filerow == ay) {
    *out0 = editor_row_cx_to_rx(r, ax);
    *out1 = editor_row_cx_to_rx(r, r->size);
  } else if (filerow == by) {
    *out1 = editor_row_cx_to_rx(r, bx);
  } else {
    *out1 = editor_row_cx_to_rx(r, r->size);
  }
  if (*out1 < *out0) *out1 = *out0;
}

/* Copy the selected bytes into a freshly allocated, NUL-terminated buffer
 * (internal line breaks become '\n'), matching selection_bytes()'s count. The
 * caller frees it. Returns NULL with *outlen 0 when the selection is empty, and
 * NULL with *outlen -1 when it is too large for the clipboard's int size. */
static char *selection_dup(int *outlen) {
  int ax, ay, bx, by;
  *outlen = 0;
  if (!selection_range(&ax, &ay, &bx, &by)) return NULL;
  if (ay == by && ax == bx) return NULL;

  size_t size;
  if (ay == by) {
    size = (size_t)(bx - ax);
  } else {
    size = (size_t)(E.row[ay].size - ax) + 1;  /* tail of the top row + newline */
    int i;
    for (i = ay + 1; i < by && i < E.numrows; i++)
      size += (size_t)E.row[i].size + 1;
    size += (size_t)bx;                        /* head of the bottom row */
  }
  if (size > (size_t)INT_MAX - 1) {
    *outlen = -1;
    return NULL;
  }
  char *buf = xmalloc(size + 1);
  int pos = 0;
  if (ay == by) {
    memcpy(buf + pos, E.row[ay].chars + ax, (size_t)(bx - ax));
    pos += bx - ax;
  } else {
    memcpy(buf + pos, E.row[ay].chars + ax, (size_t)(E.row[ay].size - ax));
    pos += E.row[ay].size - ax;
    buf[pos++] = '\n';
    int i;
    for (i = ay + 1; i < by && i < E.numrows; i++) {
      memcpy(buf + pos, E.row[i].chars, (size_t)E.row[i].size);
      pos += E.row[i].size;
      buf[pos++] = '\n';
    }
    if (by < E.numrows) {
      memcpy(buf + pos, E.row[by].chars, (size_t)bx);
      pos += bx;
    }
  }
  buf[pos] = '\0';
  *outlen = pos;
  return buf;
}

/* Replace the clipboard contents. Allocate before releasing the old buffer:
 * if the allocation failed after the free, die()'s atexit cleanup would free
 * the stale E.clipboard a second time. Allocating first means a failure dies
 * with the clipboard still intact. */
static void clipboard_set(const char *s, int len) {
  char *buf = (len > 0) ? xmalloc((size_t)len) : NULL;
  if (len > 0) memcpy(buf, s, (size_t)len);
  free(E.clipboard);
  E.clipboard = buf;
  E.clipsize = (len > 0) ? len : 0;
}

/* Delete the bytes [from, E.cx) of the cursor's row, leaving the cursor at from. */
static void delete_to_cursor(int from) {
  if (from >= E.cx) return;
  erow *row = &E.row[E.cy];
  struct uchange *u = uc_new(UC_DELETE, E.cy, from, row->chars + from,
                             (size_t)(E.cx - from));
  u->back = 1;
  u->cx0 = E.cx;
  u->cy0 = E.cy;
  u->cx1 = from;
  u->cy1 = E.cy;
  undo_push(u);
  clear_redo();
  editor_row_delete_n(row, from, E.cx - from);
  E.cx = from;
}

/* Delete the selected range, leaving the cursor at its start. The whole run is
 * one undo step. No-op (just clears the selection) when it is empty.
 *
 * It removes exact byte ranges rather than stepping back a character at a time
 * until it reaches the anchor. With malformed UTF-8 the anchor can sit on a stray
 * continuation byte, which such a step jumps straight over: the walk then ate the
 * text before the selection, and spun forever at the top of the file. */
static void selection_delete(void) {
  int ax, ay, bx, by;
  if (!selection_range(&ax, &ay, &bx, &by)) return;
  selection_clear();
  if (ay == by && ax == bx) return;

  undo_group_begin();
  if (by == E.numrows) {
    if (E.numrows == 0) { undo_group_end(); return; }
    E.cy = E.numrows - 1;
    E.cx = E.row[E.numrows - 1].size;
  } else {
    E.cy = by;
    E.cx = bx;
  }
  while (E.cy > ay) {
    delete_to_cursor(0);
    editor_delete_char();  /* at column 0, this joins the row to the one above */
  }
  delete_to_cursor(ax);
  undo_group_end();
}

/* Insert the clipboard at the cursor as one undo step; embedded newlines split
 * lines. An active selection is replaced. */
static void editor_paste(void) {
  if (E.clipsize == 0) {
    editor_set_status_message("Clipboard is empty");
    return;
  }
  selection_delete();
  undo_group_begin();
  int i;
  for (i = 0; i < E.clipsize; i++) {
    if (E.clipboard[i] == '\n') editor_insert_newline();
    else editor_insert_char(E.clipboard[i]);
  }
  undo_group_end();
  editor_set_status_message("Pasted %d bytes", E.clipsize);
}

/* Insert one line's worth of pasted bytes at the cursor. A run at a time, not a
 * byte at a time: every insert rescans the row for tabs, so bytes would make a
 * long pasted line quadratic. */
static void paste_insert_run(const char *s, size_t n) {
  if (n == 0) return;
  int pre_cx = E.cx, pre_cy = E.cy;
  if (E.cy == E.numrows) {
    editor_insert_row(E.numrows, "", 0);
    struct uchange *ur = uc_new(UC_NEWROW, E.cy, 0, "", 0);
    ur->cx0 = pre_cx;
    ur->cy0 = pre_cy;
    ur->cx1 = pre_cx;
    ur->cy1 = pre_cy;
    undo_push(ur);
  }
  row_size_check(E.row[E.cy].size, n);
  struct uchange *u = uc_new(UC_INSERT, E.cy, E.cx, s, n);
  u->cx0 = pre_cx;
  u->cy0 = pre_cy;
  u->cx1 = E.cx + (int)n;
  u->cy1 = E.cy;
  undo_push(u);
  clear_redo();
  editor_row_insert_n(&E.row[E.cy], E.cx, s, n);
  E.cx += (int)n;
}

/* Insert the waiting bracketed paste as one undo step. It is data: line endings
 * become line breaks and tabs stay, but no other control byte goes in. */
static void editor_insert_paste(void) {
  size_t i, run = 0, dropped = 0;
  if (paste_len == 0) return;
  undo_group_begin();
  for (i = 0; i < paste_len; i++) {
    unsigned char c = (unsigned char)paste_buf[i];
    if (c == '\r' || c == '\n') {
      paste_insert_run(paste_buf + run, i - run);
      if (c == '\r' && i + 1 < paste_len && paste_buf[i + 1] == '\n') i++;
      editor_insert_newline();
      run = i + 1;
    } else if ((c < 0x20 && c != '\t') || c == 0x7f) {
      paste_insert_run(paste_buf + run, i - run);
      dropped++;
      run = i + 1;
    }
  }
  paste_insert_run(paste_buf + run, paste_len - run);
  undo_group_end();
  if (paste_truncated)
    editor_set_status_message("Paste too large: kept the first %d MiB",
        PASTE_MAX / (1024 * 1024));
  else if (dropped > 0)
    editor_set_status_message("Pasted %zu bytes, dropped %zu control characters",
        paste_len - dropped, dropped);
  else
    editor_set_status_message("Pasted %zu bytes", paste_len);
}

/* Push the clipboard to the terminal's *system* clipboard with OSC 52, so a
 * terminal-native paste (or a Ctrl-V that the terminal intercepts and serves
 * from the system clipboard itself) yields exactly what Olly copied, and what
 * Olly copied can be pasted into other applications too. Without this the
 * in-editor clipboard is invisible to the terminal, so a paste shows whatever
 * an unrelated application last left on the system clipboard.
 *
 * Written straight to the terminal in fixed chunks: it allocates nothing, so a
 * failed copy can never die here after the in-editor clipboard already landed.
 * Strictly best-effort -- terminals that ignore OSC 52 (or have it disabled)
 * just keep their own clipboard, and Olly's own Ctrl-V still pastes the
 * internal buffer. */
static void clipboard_sync_system(void) {
  static const char tbl[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  static const char hdr[] = "\x1b]52;c;";
  const unsigned char *in = (const unsigned char *)E.clipboard;
  int len = E.clipsize;
  if (len <= 0) return;
  write_all(STDOUT_FILENO, hdr, sizeof(hdr) - 1);

  char chunk[512];
  int c = 0, i = 0;
  while (i + 3 <= len) {
    unsigned v = ((unsigned)in[i] << 16) | ((unsigned)in[i + 1] << 8) | in[i + 2];
    chunk[c++] = tbl[(v >> 18) & 63];
    chunk[c++] = tbl[(v >> 12) & 63];
    chunk[c++] = tbl[(v >> 6) & 63];
    chunk[c++] = tbl[v & 63];
    i += 3;
    if (c + 4 > (int)sizeof(chunk)) {  /* room for one more group, else flush */
      write_all(STDOUT_FILENO, chunk, (size_t)c);
      c = 0;
    }
  }
  if (i < len) {
    int rem = len - i;
    unsigned v = (unsigned)in[i] << 16;
    if (rem > 1) v |= (unsigned)in[i + 1] << 8;
    chunk[c++] = tbl[(v >> 18) & 63];
    chunk[c++] = tbl[(v >> 12) & 63];
    chunk[c++] = rem > 1 ? tbl[(v >> 6) & 63] : '=';
    chunk[c++] = '=';
  }
  if (c) write_all(STDOUT_FILENO, chunk, (size_t)c);
  write_all(STDOUT_FILENO, "\x07", 1);  /* BEL terminator (widely accepted) */
}

/* Copy the selection to the clipboard, in the editor and on the system. On a
 * selection too large to hold, say so, leave the clipboard as it was and return
 * 0, so a cut knows not to delete text it never copied. */
static int selection_copy(int *n) {
  char *s = selection_dup(n);
  if (*n < 0) {
    editor_set_status_message("Selection too large to copy");
    return 0;
  }
  clipboard_set(s, *n);
  free(s);
  clipboard_sync_system();
  return 1;
}

/* Scratch buffer for the bytes of one drawn row (a horizontal slice, possibly
 * with a leading pad space where a wide glyph is cut by the scroll edge). */
static char *drawbuf;
static int drawbuf_cap;

static void drawbuf_ensure(int n) {
  if (drawbuf_cap >= n) return;
  drawbuf_cap = drawbuf_cap ? drawbuf_cap * 2 : 256;
  if (drawbuf_cap < n) drawbuf_cap = n;
  drawbuf = xrealloc(drawbuf, (size_t)drawbuf_cap);
}

/* Width of the line-number gutter for this frame: 0 when the toggle is off,
 * else the digits of the largest line number plus the three-column " │ "
 * separator ("123 │ text"). Sized from numrows so it stays put while typing
 * and only widens when the buffer grows past the next power of ten. Collapses
 * to 0 when the window is too narrow to leave even one text column, so a
 * 3-column terminal never asks the row renderer to fit text into a
 * non-positive width. */
static int gutter_width(void) {
  if (!E.linenum) return 0;
  int digits = 1, n = E.numrows;
  while (n >= 10) { n /= 10; digits++; }
  int w = digits + 3;
  if (E.screencols - w < 1) return 0;
  return w;
}

/* The gutter prefix, dimmed gray (SGR 90) and reset at the end so text and
 * selections keep the terminal default. The escape sequences and the three-
 * byte UTF-8 U+2502 bar occupy no display columns, so the prefix is wider in
 * bytes than the gutter_w columns it fills; both builders return the byte
 * length written (0 when the gutter is off), and the caller tracks byte
 * offsets with that length rather than with gutter_w. */
#define GUTTER_GRAY "\x1b[90m"
#define GUTTER_SEP "\xe2\x94\x82"
#define GUTTER_RESET "\x1b[m"

/* Text row: the line number right-aligned to gutter_w-3 columns, the " │ "
 * separator, then the trailing separator space: "123 │ ". dst must hold at
 * least gutter_w + 11 bytes. */
static int gutter_number_str(int filerow, char *dst, int gutter_w) {
  if (gutter_w <= 0) return 0;
  return snprintf(dst, (size_t)gutter_w + 11,
                  GUTTER_GRAY "%*d " GUTTER_SEP " " GUTTER_RESET,
                  gutter_w - 3, filerow + 1);
}

/* Below-EOF row: a blank number field, the separator and the gray tilde:
 * "   │ ~", occupying gutter_w + 1 display columns. dst must hold at least
 * gutter_w + 12 bytes. */
static int gutter_tilde_str(char *dst, int gutter_w) {
  if (gutter_w <= 0) return 0;
  return snprintf(dst, (size_t)gutter_w + 12,
                  GUTTER_GRAY "%*s " GUTTER_SEP " ~" GUTTER_RESET,
                  gutter_w - 3, "");
}

/* Zero-width marks kept on one cell. They cost no columns, so without a limit one
 * long line of them would put its whole length into every frame. Thirty is the
 * most that Unicode's stream-safe text format ever stacks, so real text fits. */
#define DRAW_MAX_ZERO_WIDTH 32

/* What a file's control byte or malformed sequence is drawn as: a '?' in the
 * opposite video to its surroundings. The file's bytes must never reach the
 * terminal, which would act on them: moving the cursor, repainting the screen,
 * setting the title or the system clipboard. One column wide, so the alignment
 * below holds, and the buffer itself keeps the real bytes. */
#define CTRL_MARK "\x1b[7m?\x1b[27m"
#define CTRL_MARK_SELECTED "\x1b[27m?\x1b[7m"
#define CTRL_MARK_BYTES 10

/* Draw one text row, honouring display width: horizontal scroll (coloff) and
 * the screen width are measured in columns, so a slice starts and ends on
 * character boundaries. A wide glyph split by either edge is dropped and the
 * gap shown as a space, keeping every following column aligned.
 *
 * Characters whose display-column range overlaps [sel0, sel1) are wrapped in
 * reverse video. The escape codes occupy no display columns, so they never
 * disturb alignment, and because they live in the cached drawbuf a change of
 * selection changes the row's bytes and forces just that row to redraw. When
 * there is no selection the emitted bytes are identical to before. */
static void editor_draw_text_row(struct abuf *ab, int y, erow *row,
                                 int sel0, int sel1) {
  const char *r = row->render;
  int rs = row->rsize;
  int col = 0, i = 0;

  /* Skip whole characters that lie entirely left of the viewport. */
  while (i < rs && col < E.coloff) {
    int nb, w = utf8_char_cols(r, rs, i, &nb);
    if (col + w > E.coloff) break;
    col += w;
    i += nb;
  }
  /* A wide glyph straddling the left edge is dropped; its visible right half
   * becomes that many leading spaces. */
  int left_pad = 0;
  if (i < rs && col < E.coloff) {
    int nb, w = utf8_char_cols(r, rs, i, &nb);
    left_pad = (col + w) - E.coloff;
    i += nb;
    col += w;
  }

  /* Emit the visible slice, toggling reverse video at the selection edges. The
   * buffer grows as it fills: the output depends on the visible width, not on
   * the length of the line, however long that is. */
  int has_sel = (sel1 > sel0);
  int gw = E.gutter_w;
  int text_cols = TEXT_COLS();
  char gnum[32];
  int gbytes = gutter_number_str(y + E.rowoff, gnum, gw);
  drawbuf_ensure(gbytes + left_pad + 64);
  int p = 0;
  if (gbytes) {
    memcpy(drawbuf + p, gnum, (size_t)gbytes);
    p += gbytes;
  }
  while (p < gbytes + left_pad) drawbuf[p++] = ' ';

  int dcol = col;      /* absolute display column of the character at i */
  int vis = left_pad;  /* visible columns emitted so far */
  int in_sel = 0;
  int zero_run = 0;    /* zero-width marks emitted on the current cell */
  while (i < rs && vis < text_cols) {
    int nb;
    uint32_t cp = utf8_decode(r, rs, i, &nb);
    int printable = utf8_is_printable((unsigned char)r[i], cp, nb);
    int w = printable ? olly_wcwidth(cp) : 1;
    if (vis + w > text_cols) break;  /* would overflow the right edge */
    if (w == 0) {
      if (zero_run >= DRAW_MAX_ZERO_WIDTH) { i += nb; continue; }
      zero_run++;
    } else {
      zero_run = 0;
    }
    /* A character, its mark and both selection toggles, and the final toggle
     * after the loop. */
    drawbuf_ensure(p + nb + CTRL_MARK_BYTES + 10);
    int sel = has_sel && dcol >= sel0 && dcol < sel1;
    if (sel != in_sel) {
      if (sel) { memcpy(drawbuf + p, "\x1b[7m", 4); p += 4; }
      else { memcpy(drawbuf + p, "\x1b[27m", 5); p += 5; }
      in_sel = sel;
    }
    if (printable) {
      memcpy(drawbuf + p, r + i, (size_t)nb);
      p += nb;
    } else {
      memcpy(drawbuf + p, sel ? CTRL_MARK_SELECTED : CTRL_MARK, CTRL_MARK_BYTES);
      p += CTRL_MARK_BYTES;
    }
    vis += w;
    dcol += w;
    i += nb;
  }
  if (in_sel) { memcpy(drawbuf + p, "\x1b[27m", 5); p += 5; }

  cache_line_draw(ab, y, drawbuf, p, 0);
}

static void editor_draw_rows(struct abuf *ab) {
  int y;
  int gw = E.gutter_w;
  int text_cols = TEXT_COLS();
  for (y = 0; y < E.screenrows; y++) {
    int filerow = y + E.rowoff;
    if (filerow >= E.numrows) {
      if (E.numrows == 0 && y == E.screenrows / 3) {
        char text[96];
        int welcomelen = snprintf(text, sizeof(text),
                                  "Olly editor -- version %s", OLLY_VERSION);
        if (welcomelen > text_cols) welcomelen = text_cols;
        int pad = (text_cols - welcomelen) / 2;
        if (pad > 0) {
          int need = gw + pad + welcomelen + 14;
          if (welcome_cap < need) {
            char *nb = realloc(welcome_buf, (size_t)need);
            if (nb == NULL) {
              cache_line_draw(ab, y, text, welcomelen, 1);
              continue;
            }
            welcome_buf = nb;
            welcome_cap = need;
          }
          {
            int n;
            if (gw) {
              n = gutter_tilde_str(welcome_buf, gw);
            } else {
              memcpy(welcome_buf, GUTTER_GRAY "~" GUTTER_RESET, 9);
              n = 9;
            }
            int base = n;  /* bytes of prefix; the pad follows in columns */
            while (n < base + pad) welcome_buf[n++] = ' ';
            memcpy(welcome_buf + n, text, (size_t)welcomelen);
            n += welcomelen;
            cache_line_draw(ab, y, welcome_buf, n, 1);
          }
        } else {
          cache_line_draw(ab, y, text, welcomelen, 1);
        }
      } else if (gw) {
        char blank[32];
        int n = gutter_tilde_str(blank, gw);
        cache_line_draw(ab, y, blank, n, 0);
      } else {
        cache_line_draw(ab, y, GUTTER_GRAY "~" GUTTER_RESET, 9, 0);
      }
    } else {
      int s0, s1;
      selection_row_rx(filerow, &s0, &s1);
      editor_draw_text_row(ab, y, &E.row[filerow], s0, s1);
    }
  }
}

static void editor_draw_status_bar(struct abuf *ab) {
  char rp[32];
  int rplen = snprintf(rp, sizeof(rp), "\x1b[%d;1H", E.screenrows + 1);
  ab_append(ab, rp, rplen);
  ab_append(ab, "\x1b[7m", 4);
  char status[80], rstatus[80];
  /* The name is capped at 20 bytes, backing off so as not to split a character. */
  const char *shown_name = E.filename ? E.filename : "[No Name]";
  int name_bytes = (int)strnlen(shown_name, 21);
  if (name_bytes > 20) {
    name_bytes = 20;
    while (name_bytes > 0 && utf8_is_cont((unsigned char)shown_name[name_bytes]))
      name_bytes--;
  }
  snprintf(status, sizeof(status), "%.*s - %d lines %s", name_bytes, shown_name,
      E.numrows, E.dirty ? "(modified)" : "");
  sanitize_text(status);
  int len = (int)strlen(status);
  /* The character column: the Nth character in the line, not E.rx's
   * tab-stop- and glyph-width-aware display column, which jumps around
   * (a leading tab alone puts the display column at 9) and doesn't match
   * what "column" means in most editors and tools. E.cy == E.numrows is
   * the phantom line past the last row, which has no erow to index. */
  int charcol = (E.cy < E.numrows)
      ? editor_row_cx_to_charcol(&E.row[E.cy], E.cx) : 0;
  int rlen = E.sel_active
      ? snprintf(rstatus, sizeof(rstatus), "Ln %d, Col %d  Sel %zu",
          E.cy + 1, charcol + 1, selection_bytes())
      : snprintf(rstatus, sizeof(rstatus), "Ln %d, Col %d",
          E.cy + 1, charcol + 1);
  if (len > E.screencols) len = E.screencols;
  ab_append(ab, status, len);
  /* Right-align the cursor position when it fits; otherwise pad to the edge. */
  if (E.screencols - len >= rlen) {
    ab_append_fill(ab, ' ', E.screencols - len - rlen);
    ab_append(ab, rstatus, rlen);
  } else {
    ab_append_fill(ab, ' ', E.screencols - len);
  }
  ab_append(ab, "\x1b[K", 3);
  ab_append(ab, "\x1b[m", 3);
}

static void editor_draw_message_bar(struct abuf *ab) {
  char rp[32];
  int rplen = snprintf(rp, sizeof(rp), "\x1b[%d;1H", E.screenrows + 2);
  ab_append(ab, rp, rplen);
  ab_append(ab, "\x1b[K", 3);
  int msglen = (int)strlen(E.statusmsg);
  if (msglen > E.screencols) msglen = E.screencols;
  if (msglen && time(NULL) - E.statusmsg_time < 5)
    ab_append(ab, E.statusmsg, msglen);
}

static void editor_refresh_screen(void) {
  int wsrows, wscols;
  /* On a failed size query, keep drawing at the last known size rather than
   * with whatever half-set values the query left behind. */
  if (get_window_size(&wsrows, &wscols) == -1) {
    wsrows = last_wsrows;
    wscols = last_wscols;
  }
  if (wsrows != last_wsrows || wscols != last_wscols) {
    last_wsrows = wsrows;
    last_wscols = wscols;
    force_full = 1;
  }
  E.screenrows = wsrows - 2;
  if (E.screenrows < 1) E.screenrows = 1;
  E.screencols = wscols;
  E.gutter_w = gutter_width();
  editor_scroll();

  struct abuf ab = ABUF_INIT;
  ab_append(&ab, "\x1b[?25l", 6);
  if (force_full) {
    cache_invalidate();
    ab_append(&ab, "\x1b[2J", 4);
    ab_append(&ab, "\x1b[H", 3);
    force_full = 0;
  } else {
    /* The status bar and message bar live just past the last text row, so they
     * are invalidated here rather than through cache_line_draw. Nothing above
     * has grown the cache that far: the draw path below only ever reaches
     * cache_ensure(y) for y < screenrows, and cache_ensure doubles from 32, so
     * in a terminal exactly 32 (or 64, 128, ...) text rows tall -- or one row
     * short of one -- these two slots were being written past the end of all
     * three arrays. Ensure the capacity before indexing them. */
    cache_ensure(E.screenrows + 1);
    cache_lines[E.screenrows] = NULL;
    cache_lens[E.screenrows] = -1;
    cache_caps[E.screenrows] = 0;
    cache_lines[E.screenrows + 1] = NULL;
    cache_lens[E.screenrows + 1] = -1;
    cache_caps[E.screenrows + 1] = 0;
  }

  editor_draw_rows(&ab);
  editor_draw_status_bar(&ab);
  editor_draw_message_bar(&ab);

  char buf[32];
  snprintf(buf, sizeof(buf), "\x1b[%d;%dH",
      (E.cy - E.rowoff) + 1, (E.rx - E.coloff) + 1 + E.gutter_w);
  ab_append(&ab, buf, (int)strlen(buf));

  ab_append(&ab, "\x1b[?25h", 6);
  write_all(STDOUT_FILENO, ab.b, (size_t)ab.len);
  free(ab.b);
}

static void editor_set_status_message(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(E.statusmsg, sizeof(E.statusmsg), fmt, ap);
  va_end(ap);
  /* Messages can quote file names and whatever was typed at a prompt. */
  sanitize_text(E.statusmsg);
  E.statusmsg_time = time(NULL);
}

static void prompt_append(char **buf, size_t *bufsize, size_t *buflen, char c) {
  if (*buflen == *bufsize - 1) {
    *bufsize *= 2;
    *buf = xrealloc(*buf, *bufsize);
  }
  (*buf)[(*buflen)++] = c;
  (*buf)[*buflen] = '\0';
}

static char *editor_prompt(char *prompt, void (*callback)(char *, int)) {
  size_t bufsize = 128;
  char *buf = xmalloc(bufsize);
  size_t buflen = 0;
  buf[0] = '\0';

  while (1) {
    const char *slot = strstr(prompt, "%s");
    if (slot != NULL) {
      char rendered[sizeof(E.statusmsg)];
      int prefix = (int)(slot - prompt);
      snprintf(rendered, sizeof(rendered), "%.*s%s%s", prefix, prompt,
          buf, slot + 2);
      editor_set_status_message("%s", rendered);
    } else {
      editor_set_status_message("%s", prompt);
    }
    editor_refresh_screen();

    int c = editor_read_key();

    if (c == DEL_KEY || c == CTRL_KEY('h') || c == BACKSPACE) {
      if (buflen != 0) {
        buflen = (size_t)utf8_prev(buf, (int)buflen);
        buf[buflen] = '\0';
      }
    } else if (c == '\x1b') {
      editor_set_status_message("%s", "");
      if (callback) callback(buf, c);
      free(buf);
      return NULL;
    } else if (c == '\r') {
      if (callback) callback(buf, c);
      return buf;
    } else if (c >= 32 && c != 127 && c < 256) {
      /* Any byte that is not a control code or one of the >=1000 key codes,
       * so a pasted or typed UTF-8 character enters the prompt intact. */
      prompt_append(&buf, &bufsize, &buflen, (char)c);
    } else if (c == PASTE_KEY) {
      /* Pasted text only ever fills the prompt. Enter stays with the user, so a
       * paste can't accept a file name or answer a question. */
      size_t i;
      for (i = 0; i < paste_len; i++) {
        unsigned char p = (unsigned char)paste_buf[i];
        if (p >= 32 && p != 127)
          prompt_append(&buf, &bufsize, &buflen, (char)p);
      }
    }

    if (callback) callback(buf, c);
  }
}

static char *last_query = NULL;

/* Off by default, matching the search behavior this project already
 * shipped; toggled globally with Ctrl-T rather than per-prompt, since
 * editor_prompt's format string is fixed for the life of the prompt and
 * has no channel back to the caller besides the typed buffer. */
static int search_case_sensitive = 0;

static void editor_set_last_query(const char *q) {
  if (last_query) free(last_query);
  last_query = q ? xstrdup(q) : NULL;
}

/* Explicit ASCII case folding. Deliberately not strncasecmp: that folds
 * according to the current locale, so the same query would match differently
 * under, say, a Turkish locale, and it folds non-ASCII bytes in ways Olly
 * does not control. Olly compares raw bytes everywhere else, so the case
 * insensitive fold folds exactly A-Z/a-z and compares every other byte
 * as-is; non-ASCII letters are never case-folded. */
static int ascii_fold(unsigned char c) {
  return (c >= 'a' && c <= 'z') ? (unsigned char)(c - ('a' - 'A')) : c;
}

static int render_match(const char *hay, const char *needle, int n) {
  int i;

  if (search_case_sensitive)
    return strncmp(hay, needle, (size_t)n) == 0;
  for (i = 0; i < n; i++)
    if (ascii_fold((unsigned char)hay[i]) !=
        ascii_fold((unsigned char)needle[i]))
      return 0;
  return 1;
}

/* A match is only accepted when it spans whole characters: its first byte
 * must not be a UTF-8 continuation byte (otherwise the cursor would land
 * inside a character), and the byte just past it must not be one either
 * (otherwise the match ends mid-character and a replace would splice a
 * character in half). render is NUL-terminated, so hay[n] is in bounds and
 * reads as a non-continuation byte at end of row. */
static int match_is_char_aligned(const char *hay, int n) {
  return !utf8_is_cont((unsigned char)hay[0]) &&
         !utf8_is_cont((unsigned char)hay[n]);
}

/* Reject a match that begins or ends inside a tab's on-screen expansion.
 * Search scans the tab-expanded render buffer, so a query of spaces could
 * otherwise match the blanks a tab paints; that "match" maps back to a
 * zero-width slice of real characters, so a replace deletes nothing and --
 * under replace-all -- the untouched tab repaints a fresh match at the
 * advanced cursor, spinning forever. Requiring both ends to land on real
 * character boundaries keeps every match anchored to actual bytes. */
static int match_tab_aligned(erow *row, int col, int qlen) {
  int cxs = editor_render_byte_to_cx(row, col);
  int cxe = editor_render_byte_to_cx(row, col + qlen);
  return editor_row_cx_to_rbyte(row, cxs) == col &&
         editor_row_cx_to_rbyte(row, cxe) == col + qlen;
}

/* How far the sweep may run before giving up. */
enum search_sweep {
  SEARCH_WRAP,      /* full circle, starting row revisited from its start */
  SEARCH_ONE_PASS,  /* every row once, the starting row only from the cursor */
  SEARCH_NO_WRAP    /* from the cursor to the last row only, never backward */
};

/* dir = 1 search forward, -1 search backward. exclude_current causes the
 * search to skip a match exactly at the cursor. The sweep mode decides the
 * reach: SEARCH_WRAP wraps (plain find, so a term before the cursor is
 * reachable), SEARCH_ONE_PASS visits each row once, and SEARCH_NO_WRAP
 * never moves past the cursor toward the start of the file -- replace-all
 * needs that stronger guarantee: with a weaker sweep the wrap can revisit
 * an earlier row from column 0 and re-match a replacement that contains
 * the search term, looping forever as the row grows without bound. */
static int editor_search_string(const char *query, int qlen, int dir,
    int exclude_current, enum search_sweep sweep) {
  int saved_cx = E.cx;
  int saved_cy = E.cy;
  int saved_coloff = E.coloff;
  int saved_rowoff = E.rowoff;

  int n = E.numrows;
  int k;
  if (n == 0) return 0;
  /* The cursor may sit on the phantom line past the last row; anchor the
   * sweep to a real row in that case. */
  int cur = (E.cy >= n) ? 0 : E.cy;
  /* The cursor's position as a render byte offset -- render is what the
   * search scans, and the cursor's display column (E.rx) is no longer the
   * same thing once a line holds wide or combining characters. */
  int cur_rb = editor_row_cx_to_rbyte(&E.row[cur], E.cx);
  /* SEARCH_WRAP runs k to n inclusive, so the starting row is visited a
   * second time at the end of the wrap. Only then is it scanned from its
   * beginning, which is what makes a match earlier on the cursor's own row
   * reachable. SEARCH_ONE_PASS drops that extra pass, and SEARCH_NO_WRAP
   * additionally stops the sweep at the end of the file (or at row 0 when
   * searching backward), so no row behind the cursor is ever scanned. */
  int kmax;
  if (sweep == SEARCH_NO_WRAP)
    kmax = dir > 0 ? n - 1 - cur : cur;
  else if (sweep == SEARCH_ONE_PASS)
    kmax = n - 1;
  else
    kmax = n;
  for (k = 0; k <= kmax; k++) {
    int i = dir > 0 ? (cur + k) % n : ((cur - k) % n + n) % n;
    erow *row = &E.row[i];
    int maxstart = row->rsize - qlen;
    int on_start_row = (i == E.cy) && (k == 0);
    if (dir > 0) {
      int start = on_start_row ? (exclude_current ? cur_rb + 1 : cur_rb) : 0;
      int col;
      for (col = start; col <= maxstart; col++) {
        if (render_match(row->render + col, query, qlen) &&
            match_is_char_aligned(row->render + col, qlen) &&
            match_tab_aligned(row, col, qlen)) {
          E.cy = i;
          E.cx = editor_render_byte_to_cx(row, col);
          return 1;
        }
      }
    } else {
      int start = on_start_row ? (exclude_current ? cur_rb - 1 : cur_rb)
                               : maxstart;
      if (start > maxstart) start = maxstart;
      int col;
      for (col = start; col >= 0; col--) {
        if (render_match(row->render + col, query, qlen) &&
            match_is_char_aligned(row->render + col, qlen) &&
            match_tab_aligned(row, col, qlen)) {
          E.cy = i;
          E.cx = editor_render_byte_to_cx(row, col);
          return 1;
        }
      }
    }
  }

  E.cx = saved_cx;
  E.cy = saved_cy;
  E.coloff = saved_coloff;
  E.rowoff = saved_rowoff;
  return 0;
}

static void editor_find(void) {
  char *query = editor_prompt("Search: %s (ESC to cancel, Enter to find)", NULL);
  if (query == NULL) return;

  if (query[0] != '\0') {
    editor_set_last_query(query);
  } else if (last_query == NULL) {
    editor_set_status_message("No previous search. Type a term to search");
    free(query);
    return;
  }

  const char *term = query[0] != '\0' ? query : last_query;
  int excl = (query[0] == '\0');
  if (editor_search_string(term, (int)strlen(term), 1, excl, SEARCH_WRAP))
    editor_set_status_message("Found");
  else
    editor_set_status_message("Not found. Press Ctrl-N to search again");
  free(query);
}

static void editor_find_next(void) {
  if (last_query == NULL) {
    editor_set_status_message("No previous search. Press Ctrl-F to search");
    return;
  }
  if (editor_search_string(last_query, (int)strlen(last_query), 1, 1, SEARCH_WRAP))
    editor_set_status_message("Found (next)");
  else
    editor_set_status_message("Not found. Press Ctrl-P to search backward");
}

static void editor_find_prev(void) {
  if (last_query == NULL) {
    editor_set_status_message("No previous search. Press Ctrl-F to search");
    return;
  }
  if (editor_search_string(last_query, (int)strlen(last_query), -1, 1, SEARCH_WRAP))
    editor_set_status_message("Found (previous)");
  else
    editor_set_status_message("Not found. Press Ctrl-N to search forward");
}

static void editor_toggle_case_sensitive(void) {
  search_case_sensitive = !search_case_sensitive;
  editor_set_status_message("Search is now case-%s",
      search_case_sensitive ? "sensitive" : "insensitive");
}

/* Length, in chars-space bytes, of a match that started at cx in row and is
 * qlen bytes long in render-space. The two spaces diverge whenever a tab is
 * in play (one byte in chars, up to KILO_TAB_STOP in render), so the match
 * length cannot simply be reused as the delete length -- it must be
 * remeasured through the same rbyte<->cx mapping search itself uses. */
static int editor_match_char_len(erow *row, int cx, int qlen) {
  int rb = editor_row_cx_to_rbyte(row, cx);
  int cx_end = editor_render_byte_to_cx(row, rb + qlen);
  return cx_end - cx;
}

static void editor_goto_line(void) {
  char *input = editor_prompt("Go to line: %s (ESC to cancel)", NULL);
  if (input == NULL) return;

  char *end;
  long line = strtol(input, &end, 10);
  int valid = (end != input) && (*end == '\0');
  free(input);
  if (!valid) {
    editor_set_status_message("Go to line: not a number");
    return;
  }

  /* Clamp into the file's real rows, not the phantom line past the last
   * row (E.cy == E.numrows) that an unclamped high value would otherwise
   * be allowed to land on for an empty request like "line 999999". */
  int max_cy = (E.numrows > 0) ? E.numrows - 1 : 0;
  int target = (int)line - 1;
  if (target < 0) target = 0;
  if (target > max_cy) target = max_cy;
  E.cy = target;
  E.cx = 0;
  editor_set_status_message("Ln %d", E.cy + 1);
}

static void editor_replace(void) {
  char *query = editor_prompt("Replace - search: %s (ESC to cancel)", NULL);
  if (query == NULL) return;
  if (query[0] == '\0') {
    editor_set_status_message("Replace aborted: empty search term");
    free(query);
    return;
  }

  char *repl = editor_prompt("Replace with: %s (ESC to cancel)", NULL);
  if (repl == NULL) {
    free(query);
    editor_set_status_message("Replace aborted");
    return;
  }

  char *mode = editor_prompt("Replace: (n)ext or (a)ll? %s", NULL);
  int all = (mode != NULL && (mode[0] == 'a' || mode[0] == 'A'));
  free(mode);

  int qlen = (int)strlen(query);
  size_t rlen = strlen(repl);
  int count = 0;
  int grouped = 0;

  if (all) {
    E.cy = 0;
    E.cx = 0;
  }

  /* replace-all sweeps with SEARCH_NO_WRAP: the cursor only ever moves
   * forward and the scan restarts strictly behind it, so the replacement
   * text -- even when it contains the search term -- can never be matched
   * again, and with only finitely many rows ahead of the cursor the loop
   * provably terminates. The cursor reset to (0, 0) above makes that
   * forward-only sweep cover the whole file. replace-next keeps the
   * one-pass wrap, so it reaches matches on the rows before the cursor. */
  const enum search_sweep sweep = all ? SEARCH_NO_WRAP : SEARCH_ONE_PASS;
  while (editor_search_string(query, qlen, 1, 0, sweep)) {
    if (!grouped) {
      undo_group_begin();
      /* Like any edit, this ends what could be redone: those records describe
       * text that is about to change, and replaying them would put the cursor
       * past the end of a row. */
      clear_redo();
      grouped = 1;
    }

    erow *row = &E.row[E.cy];
    int cx_start = E.cx;
    int mlen = editor_match_char_len(row, cx_start, qlen);

    struct uchange *ud = uc_new(UC_DELETE, E.cy, cx_start,
        row->chars + cx_start, (size_t)mlen);
    ud->back = 0;
    ud->cx0 = cx_start;
    ud->cy0 = E.cy;
    ud->cx1 = cx_start;
    ud->cy1 = E.cy;
    undo_push(ud);
    editor_row_delete_n(row, cx_start, mlen);

    struct uchange *ui = uc_new(UC_INSERT, E.cy, cx_start, repl, rlen);
    ui->cx0 = cx_start;
    ui->cy0 = E.cy;
    ui->cx1 = cx_start + (int)rlen;
    ui->cy1 = E.cy;
    undo_push(ui);
    editor_row_insert_n(row, cx_start, repl, rlen);

    count++;
    E.cx = cx_start + (int)rlen;

    if (!all) break;
  }
  if (grouped) undo_group_end();

  free(query);
  free(repl);

  if (count == 0)
    editor_set_status_message("No matches");
  else
    editor_set_status_message("Replaced %d occurrence%s", count,
        count == 1 ? "" : "s");
}

/* Write every row to an already-open descriptor, ending each with the line
 * ending the file was loaded with (LF, or CRLF), and omitting the final one
 * if the file had no trailing newline. Rows are gathered into a 64 KB buffer
 * and written a chunk at a time: writing each row and then its newline cost
 * two syscalls per line, 100,000 of them for a 50,000-line file. */
static int editor_write_rows(int fd, size_t *total) {
  static char buf[65536];
  size_t used = 0, n = 0;
  int j;
  for (j = 0; j < E.numrows; j++) {
    size_t len = (size_t)E.row[j].size;
    const char *eol = E.row[j].crlf ? "\r\n" : "\n";
    size_t elen = E.row[j].crlf ? 2 : 1;
    if (j == E.numrows - 1 && !E.final_newline) elen = 0;
    if (used + len + elen > sizeof(buf)) {
      if (write_all(fd, buf, used) == -1) return -1;
      used = 0;
    }
    if (len + elen > sizeof(buf)) {
      /* Longer than the whole buffer: it was flushed above, so write the
       * row straight through. */
      if (write_all(fd, E.row[j].chars, len) == -1) return -1;
      if (elen && write_all(fd, eol, elen) == -1) return -1;
    } else {
      memcpy(buf + used, E.row[j].chars, len);
      if (elen) memcpy(buf + used + len, eol, elen);
      used += len + elen;
    }
    n += len + elen;
  }
  if (used > 0 && write_all(fd, buf, used) == -1) return -1;
  *total = n;
  return 0;
}

/* A rename is only durable once the directory entry itself is on disk. */
static void fsync_parent_dir(const char *path) {
  char *copy = strdup(path);
  if (copy == NULL) return;

  char *slash = strrchr(copy, '/');
  const char *dir;
  if (slash == NULL) dir = ".";
  else if (slash == copy) dir = "/";
  else { *slash = '\0'; dir = copy; }

  int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dfd != -1) {
    fsync(dfd);
    close(dfd);
  }
  free(copy);
}

/* The mode a newly created file should end up with, honouring the umask. */
static mode_t default_file_mode(void) {
  mode_t um = umask(0);
  umask(um);
  return 0666 & ~um;
}

/* How a save attempt ended. A refused one can still go to another name. */
enum save_result { SAVE_OK, SAVE_FAILED, SAVE_ABORTED, SAVE_REFUSED };

static int save_confirm(char *prompt) {
  char *ans = editor_prompt(prompt, NULL);
  int yes = ans != NULL && (ans[0] == 'y' || ans[0] == 'Y');
  free(ans);
  return yes;
}

/* The bookkeeping shared by every way a save can complete. */
static void save_finish(int have_after, const struct stat *st_after) {
  E.dirty = 0;
  saved_snapshot_take();
  have_disk_mtime = have_after;
  if (have_after) on_disk_mtime = st_after->st_mtim;
  clear_recovery_files();
}

/* Rewrite the file where it stands. The inode survives, so its owner, group,
 * mode, hard links, ACLs and extended attributes all stay as they were, but a
 * crash partway through leaves it incomplete, so the message says so. */
static enum save_result save_in_place(const char *target, mode_t mode,
    char *why, size_t whysz) {
  size_t total = 0;
  int direct = open(target, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC |
                            O_NOFOLLOW, mode);
  if (direct == -1) {
    int open_errno = errno;
    if (open_errno == EACCES || open_errno == EPERM || open_errno == EROFS) {
      snprintf(why, whysz, "%s", strerror(open_errno));
      return SAVE_REFUSED;
    }
    editor_set_status_message("Save failed: %s", strerror(open_errno));
    return SAVE_FAILED;
  }
  int dok = (editor_write_rows(direct, &total) == 0);
  if (dok && fsync(direct) == -1) dok = 0;
  struct stat st_after;
  int have_after = dok && (fstat(direct, &st_after) == 0);
  if (close(direct) == -1) dok = 0;
  if (!dok) {
    editor_set_status_message("Save failed: %s", strerror(errno));
    return SAVE_FAILED;
  }
  editor_set_status_message("%zu bytes written (in place, not atomic)", total);
  save_finish(have_after, &st_after);
  return SAVE_OK;
}

/* Whether the temp file carries everything extended attributes hold on the
 * target. ACLs and user attributes are lost by a rename, so any present rules
 * it out. Every file on an SELinux system has a label, which only matters if the
 * temp file got a different one from its directory. */
static int xattrs_carry_over(const char *target, int fd) {
#ifdef __linux__
  ssize_t n = listxattr(target, NULL, 0);
  if (n == 0) return 1;
  if (n < 0) return errno == ENOTSUP || errno == ENOSYS;
  char *names = malloc((size_t)n);
  if (names == NULL) return 0;
  n = listxattr(target, names, (size_t)n);
  int ok = (n >= 0);
  ssize_t i;
  for (i = 0; ok && i < n; i += (ssize_t)strlen(names + i) + 1) {
    char a[256], b[256];
    ssize_t la, lb;
    if (strcmp(names + i, "security.selinux") != 0) ok = 0;
    else {
      la = getxattr(target, names + i, a, sizeof(a));
      lb = fgetxattr(fd, names + i, b, sizeof(b));
      ok = la >= 0 && la == lb && memcmp(a, b, (size_t)la) == 0;
    }
  }
  free(names);
  return ok;
#else
  (void)target;
  (void)fd;
  return 1;
#endif
}

/* Can the temp file stand in for the target with nothing lost? If it couldn't
 * take the target's owner and group, renaming it over would hand the file to
 * whoever is saving and open it to their group. A second hard link would be left
 * holding the old contents. */
static int temp_can_replace(int fd, const char *target, const struct stat *st) {
  struct stat ts;
  if (fstat(fd, &ts) == -1) return 0;
  return ts.st_uid == st->st_uid && ts.st_gid == st->st_gid &&
      st->st_nlink == 1 && xattrs_carry_over(target, fd);
}

/* Write the buffer to name. is_new means the name was just given rather than
 * being the file this buffer came from, so an existing file there is someone
 * else's work. On SAVE_REFUSED, why says what to tell the user. */
static enum save_result save_to(const char *name, int is_new,
    char *why, size_t whysz) {
  /* If the name is a symlink, write past it to the real target so atomic
   * rename replaces the file contents rather than the link itself. */
  const char *target = name;
  char *resolved = NULL;
  struct stat st;
  if (lstat(name, &st) == 0 && S_ISLNK(st.st_mode)) {
    resolved = realpath(name, NULL);
    if (resolved == NULL) {
      editor_set_status_message("Save failed: %s", strerror(errno));
      return SAVE_FAILED;
    }
    target = resolved;
  }

  int target_exists = (stat(target, &st) == 0);

  /* A rename would swap a FIFO or device for a regular file. */
  if (target_exists && !S_ISREG(st.st_mode)) {
    snprintf(why, whysz, "Not a regular file");
    free(resolved);
    return SAVE_REFUSED;
  }

  if (is_new && target_exists &&
      !save_confirm("File exists. Overwrite it? (y/N): %s")) {
    editor_set_status_message("Save aborted: file exists");
    free(resolved);
    return SAVE_ABORTED;
  }

  /* Someone else may have written the file since it was opened (or last
   * saved). Ask before overwriting their change -- only meaningful when
   * there's a prior on-disk version to compare against and to lose. */
  if (!is_new && have_disk_mtime && target_exists &&
      !mtime_eq(st.st_mtim, on_disk_mtime) &&
      !save_confirm("File changed on disk since opened. Save anyway? (y/N): %s")) {
    editor_set_status_message("Save aborted: file changed on disk");
    free(resolved);
    return SAVE_ABORTED;
  }

  /* A rename only needs a writable directory, so it would replace a file its
   * permissions say we may not write. The owner can change those anyway, so is
   * asked. Anyone else is refused. */
  if (target_exists && access(target, W_OK) == -1 &&
      (errno == EACCES || errno == EPERM || errno == EROFS)) {
    int access_errno = errno;
    if (access_errno == EROFS || st.st_uid != geteuid()) {
      snprintf(why, whysz, "%s", strerror(access_errno));
      free(resolved);
      return SAVE_REFUSED;
    }
    if (!save_confirm("File is read-only. Replace it anyway? (y/N): %s")) {
      editor_set_status_message("Save aborted: file is read-only");
      free(resolved);
      return SAVE_ABORTED;
    }
  }

  mode_t mode = target_exists ? (st.st_mode & 07777) : default_file_mode();

  /* Write to a unique temp file next to the target, then rename over it, so
   * an interrupted save never leaves the real file truncated or empty.
   * mkstemp creates the file exclusively under a name nobody can predict:
   * a fixed "<target>.tmp" both clobbered any real file of that name and
   * let a local attacker win the race between unlink and open, redirecting
   * the write through a symlink of their choosing. */
  size_t tlen = strlen(target);
  char *tmp = malloc(tlen + sizeof(".XXXXXX"));
  if (tmp == NULL) {
    editor_set_status_message("Save failed: out of memory");
    free(resolved);
    return SAVE_FAILED;
  }
  memcpy(tmp, target, tlen);
  memcpy(tmp + tlen, ".XXXXXX", sizeof(".XXXXXX"));

  size_t total = 0;
  int fd = mkstemp(tmp);
  enum save_result result;

  if (fd == -1) {
    int temp_errno = errno;
    free(tmp);
    /* Only use the historical in-place fallback when the directory itself
     * prevents a sibling temp file. Resource exhaustion, I/O errors, and
     * unknown failures must preserve the target rather than truncating it. */
    if (temp_errno != EACCES && temp_errno != EROFS) {
      snprintf(why, whysz, "%s", strerror(temp_errno));
      result = SAVE_REFUSED;
    } else {
      /* No room to create a sibling temp file -- typically a writable file in
       * a read-only directory. */
      result = save_in_place(target, mode, why, whysz);
    }
    free(resolved);
    return result;
  }

  /* The owner comes first: if it can't be matched, the temp file goes before
   * it ever holds any content. */
  if (target_exists) {
    /* The result doesn't decide anything: temp_can_replace looks at the owner
     * the file actually ended up with. */
    int chown_result = fchown(fd, st.st_uid, st.st_gid);
    (void)chown_result;
    if (!temp_can_replace(fd, target, &st)) {
      close(fd);
      unlink(tmp);
      free(tmp);
      result = save_in_place(target, mode, why, whysz);
      free(resolved);
      return result;
    }
  }

  int ok = 1;
  /* Not fatal if it fails: the file is saved either way, only its mode is off.
   * mkstemp creates at 0600, so the content is never briefly world-readable.
   * Set-user-ID and set-group-ID are dropped, as the kernel drops them when an
   * ordinary user writes to such a file. */
  (void)fchmod(fd, mode & (mode_t)~(mode_t)(S_ISUID | S_ISGID));

  if (editor_write_rows(fd, &total) == -1) {
    ok = 0;
    editor_set_status_message("Save failed: %s", strerror(errno));
  }

  if (ok && fsync(fd) == -1) {
    ok = 0;
    editor_set_status_message("Save failed: fsync");
  }
  /* Captured from the still-open fd, before close/rename: rename() doesn't
   * change the file's mtime (same inode), but re-stating the target path
   * afterward would be both an extra syscall and a needless race window. */
  struct stat st_after;
  int have_after = ok && (fstat(fd, &st_after) == 0);
  if (close(fd) == -1 && ok) {
    ok = 0;
    editor_set_status_message("Save failed: %s", strerror(errno));
  }

  if (ok && rename(tmp, target) == -1) {
    ok = 0;
    editor_set_status_message("Save failed: %s", strerror(errno));
  }

  if (ok) fsync_parent_dir(target);
  else unlink(tmp);

  free(tmp);
  free(resolved);

  if (!ok) return SAVE_FAILED;

  editor_set_status_message("%zu bytes written", total);
  save_finish(have_after, &st_after);
  return SAVE_OK;
}

/* A name typed here only becomes the buffer's name once a save to it succeeds.
 * Taking it sooner stranded the buffer on a bad name, since a named buffer is
 * never asked again and there is no other way to rename it. When a save is
 * refused, offering another name is what stops that being a dead end too. */
static void editor_save(void) {
  char *name = NULL;
  if (E.filename == NULL) {
    name = editor_prompt("Save as: %s (ESC to cancel)", NULL);
    if (name == NULL) {
      editor_set_status_message("Save aborted");
      return;
    }
  }

  for (;;) {
    /* An empty answer must not become the file name: it can never be saved
     * to. */
    if (name != NULL && name[0] == '\0') {
      free(name);
      editor_set_status_message("Save aborted: no file name given");
      return;
    }

    char why[64];
    enum save_result r =
        save_to(name != NULL ? name : E.filename, name != NULL, why, sizeof(why));
    if (r == SAVE_OK && name != NULL) {
      free(E.filename);
      E.filename = name;
      build_recovery_path();
      clear_recovery_files();
      return;
    }
    if (r != SAVE_REFUSED) {
      free(name);
      return;
    }

    char prompt[128];
    snprintf(prompt, sizeof(prompt),
        "Save failed: %s. Save as: %%s (ESC to cancel)", why);
    free(name);
    name = editor_prompt(prompt, NULL);
    if (name == NULL) {
      editor_set_status_message("Save aborted: %s", why);
      return;
    }
  }
}

/* Read every line of fp into the (already empty) buffer and set the end-of-
 * line style flags from what was seen. Returns -1 if the stream ended in a
 * read error rather than at end of file. */
static int editor_fill_rows(FILE *fp) {
  char *line = NULL;
  size_t linecap = 0;
  ssize_t linelen;
  int any = 0, had_final_nl = 1, default_crlf = 0, have_default = 0;
  loading_rows = 1;
  while ((linelen = getline(&line, &linecap, fp)) != -1) {
    any = 1;
    /* Whether this line -- so, once the loop ends, the last line -- carried a
     * trailing newline. Preserved on save instead of being silently added. */
    had_final_nl = (linelen > 0 && line[linelen - 1] == '\n');
    /* Per-line ending: CRLF only when this line really ended in "\r\n". Kept
     * per row (set below) so a file of mixed endings is written back
     * byte-for-byte rather than normalised to a single style. */
    int line_crlf = (linelen >= 2 && line[linelen - 1] == '\n' &&
                     line[linelen - 2] == '\r');
    /* Exactly one line ending comes off. Any other carriage return is the file's
     * data, and removing it would change bytes the user never touched. */
    if (linelen > 0 && line[linelen - 1] == '\n') linelen--;
    if (line_crlf) linelen--;
    if (had_final_nl && !have_default) {
      default_crlf = line_crlf;  /* style for breaks added later by editing */
      have_default = 1;
    }
    editor_insert_row(E.numrows, line, (size_t)linelen);
    E.row[E.numrows - 1].crlf = line_crlf;
  }
  free(line);
  loading_rows = 0;
  /* getline returns -1 for a read error as well as at end of file. Taking an
   * error for the end would present a partial buffer as the whole file, and
   * the next save would truncate the file on disk. */
  if (!feof(fp)) return -1;
  if (any) {
    E.eol_crlf = default_crlf;
    E.final_newline = had_final_nl;
  }
  return 0;
}

/* Open a file for reading into the buffer. Returns NULL with *why NULL for a
 * file that doesn't exist, and NULL with *why set for one that can't be edited.
 *
 * Only regular files qualify. O_NONBLOCK is what makes it safe to find out:
 * opening a FIFO with no writer otherwise blocks forever, with Ctrl-C disabled.
 * A device could have no end to read. */
static FILE *editor_open_file(const char *filename, const char **why) {
  *why = NULL;
  int fd = open(filename, O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
  if (fd == -1) {
    if (errno != ENOENT) *why = strerror(errno);
    return NULL;
  }
  struct stat st;
  if (fstat(fd, &st) == -1) *why = strerror(errno);
  else if (S_ISDIR(st.st_mode)) *why = strerror(EISDIR);
  else if (!S_ISREG(st.st_mode)) *why = "Not a regular file";
  else if (fcntl(fd, F_SETFL, 0) == -1) *why = strerror(errno);
  FILE *fp = NULL;
  if (*why == NULL) {
    fp = fdopen(fd, "r");
    if (fp == NULL) *why = strerror(errno);
  }
  if (fp == NULL) close(fd);
  return fp;
}

/* Make filename this buffer's file, reading it from fp. A NULL fp is a file that
 * doesn't exist yet, which opens as an empty clean buffer. */
static void editor_take_file(const char *filename, FILE *fp) {
  char *name = xstrdup(filename);
  free(E.filename);
  E.filename = name;
  build_recovery_path();
  have_disk_mtime = 0;

  if (fp == NULL) {
    /* The dirty/snapshot reset matters from mid-session too: after switching
     * files the stale snapshot of the previous buffer must not leak into this
     * one. */
    E.dirty = 0;
    saved_snapshot_take();
    return;
  }
  if (editor_fill_rows(fp) == -1) die(filename);
  /* fstat on the still-open descriptor, not a path-based stat after close:
   * the file could otherwise be replaced between the two calls, baselining
   * the wrong content's mtime. */
  struct stat ost;
  if (fstat(fileno(fp), &ost) == 0) {
    on_disk_mtime = ost.st_mtim;
    have_disk_mtime = 1;
  }
  fclose(fp);
  E.dirty = 0;
  saved_snapshot_take();
}

/* The file named at startup. If it can't be edited there is nothing to fall back
 * on, so it ends the program. */
static void editor_open(const char *filename) {
  const char *why;
  FILE *fp = editor_open_file(filename, &why);
  if (why != NULL) die_reason(filename, why);
  editor_take_file(filename, fp);
}

static int recovery_target_matches(void) {
  if (E.filename == NULL || recovery_meta_path[0] == '\0') return 1;
  FILE *meta = fopen(recovery_meta_path, "r");
  if (meta == NULL) return errno == ENOENT;
  char target[sizeof(recovery_target)];
  if (fgets(target, sizeof(target), meta) == NULL) {
    fclose(meta);
    return 0;
  }
  fclose(meta);
  target[strcspn(target, "\n")] = '\0';
  return strcmp(target, recovery_target) == 0;
}

/* Startup recovery UX: when the file being opened has a recovery file left by
 * a crashed session, offer its contents before this session's own save/quit
 * cleanup removes it. R replaces the buffer with the recovered contents and
 * marks them dirty, so an accidental Ctrl-S cannot silently drop them; the
 * file on disk, its mtime baseline and the saved snapshot are deliberately
 * left alone, because what is saved is still what is on disk. Any other key
 * continues with the on-disk file, and the stale recovery file is cleaned up
 * by the usual save/quit unlink exactly as it was before this prompt existed.
 * Only files named on the command line are offered: an anonymous buffer's
 * recovery file (olly-PID.recover) has no obvious owner to prompt for. */
static void editor_check_recovery(void) {
  if (E.filename == NULL || recovery_path[0] == '\0') return;
  struct stat st;
  if (stat(recovery_path, &st) == -1 || !S_ISREG(st.st_mode) ||
      !recovery_target_matches()) return;

  editor_set_status_message(
      "Unsaved changes from a crashed session. R = restore | any key = skip");
  editor_refresh_screen();
  int c;
  do {
    c = editor_read_key();
  } while (c == WINCH_KEY || c == PASTE_KEY);
  if (c != 'r' && c != 'R') {
    editor_set_status_message("Recovery skipped: deleted when you save or quit");
    return;
  }

  FILE *fp = fopen(recovery_path, "r");
  if (fp == NULL) {
    editor_set_status_message("Restore failed: %s", strerror(errno));
    return;
  }
  int i;
  for (i = 0; i < E.numrows; i++) editor_free_row(&E.row[i]);
  E.numrows = 0;
  E.cx = 0;
  E.rx = 0;
  E.cy = 0;
  E.rowoff = 0;
  E.coloff = 0;
  E.sel_active = 0;
  if (editor_fill_rows(fp) == -1) {
    /* Only reachable if the file turns unreadable between the stat and the
     * read; the buffer is left holding whatever was salvaged. */
    fclose(fp);
    editor_set_status_message("Restore failed: recovery file unreadable");
    return;
  }
  fclose(fp);
  E.dirty = 1;
  editor_set_status_message("Restored unsaved changes (Ctrl-S to keep them)");
}

/* ---- help screen: data + layout --------------------------------------- *
 * Every keybinding lives here, grouped by function. The renderer drops to a
 * single column when the terminal is narrow and scrolls when the content is
 * taller than the screen, so nothing is ever clipped. */
struct help_item { const char *key; const char *desc; };
struct help_group { const char *title; const struct help_item *items; };

static const struct help_item help_items_files[] = {
  {"Ctrl-S",   "Save file"},
  {"Ctrl-O",   "Open a file"},
  {"Ctrl-Q",   "Quit"},
  {"Ctrl-?",   "This help screen"},
  {NULL, NULL}
};
static const struct help_item help_items_movement[] = {
  {"Arrows",       "Move cursor"},
  {"PgUp/PgDn",    "Page up / down"},
  {"Home/End",     "Line start / end"},
  {"Ctrl-G",       "Go to line"},
  {NULL, NULL}
};
static const struct help_item help_items_selection[] = {
  {"Shift+Arrows",   "Extend selection"},
  {"Shift+Home/End", "To line edge"},
  {"Shift+PgUp/Dn",  "Extend by page"},
  {NULL, NULL}
};
static const struct help_item help_items_editing[] = {
  {"Enter",      "Insert new line"},
  {"Tab",        "Insert tab"},
  {"Bksp/Ctrl-H","Delete before"},
  {"Del",        "Delete at cursor"},
  {NULL, NULL}
};
static const struct help_item help_items_find[] = {
  {"Ctrl-F", "Find forward"},
  {"Ctrl-N", "Find next"},
  {"Ctrl-P", "Find previous"},
  {"Ctrl-T", "Case sensitivity"},
  {"Ctrl-R", "Find & replace"},
  {NULL, NULL}
};
static const struct help_item help_items_clip[] = {
  {"Ctrl-C", "Copy selection"},
  {"Ctrl-X", "Cut selection"},
  {"Ctrl-V", "Paste at cursor"},
  {NULL, NULL}
};
static const struct help_item help_items_history[] = {
  {"Ctrl-Z", "Undo"},
  {"Ctrl-Y", "Redo"},
  {NULL, NULL}
};
static const struct help_item help_items_view[] = {
  {"Ctrl-L", "Redraw screen"},
  {"Ctrl-U", "Line numbers"},
  {NULL, NULL}
};

/* Order matters: the two-column split takes the first half vs the second. */
static const struct help_group help_groups[] = {
  {"FILES",          help_items_files},
  {"MOVEMENT",       help_items_movement},
  {"SELECTION",      help_items_selection},
  {"EDITING",        help_items_editing},
  {"FIND & REPLACE", help_items_find},
  {"CLIPBOARD",      help_items_clip},
  {"HISTORY",        help_items_history},
  {"VIEW",           help_items_view},
};

#define HELP_WIDE 80      /* two columns at or above this width */
#define HELP_GAP 4        /* blank columns between the two columns */
#define HELP_KEYW 14      /* width reserved for the key name */
#define HELP_MAXROWS 48
#define HELP_MAXW 512

static char help_lcol[HELP_MAXROWS][HELP_MAXW];
static char help_rcol[HELP_MAXROWS][HELP_MAXW];
static char help_line[HELP_MAXW];

static void help_build_col(char col[HELP_MAXROWS][HELP_MAXW], int *rn,
                           int g0, int g1, int keyw, int descw) {
  int r = 0, g;
  for (g = g0; g <= g1 && r < HELP_MAXROWS - 1; g++) {
    if (g > g0) { col[r][0] = '\0'; r++; }
    snprintf(col[r], HELP_MAXW, "%s", help_groups[g].title);
    r++;
    const struct help_item *it;
    for (it = help_groups[g].items; it->key && r < HELP_MAXROWS - 1; it++) {
      snprintf(col[r], HELP_MAXW, "  %-*.*s %.*s",
               keyw, keyw, it->key, descw, it->desc);
      r++;
    }
  }
  *rn = r;
}

/* One composed screen row: left field padded to colw, a gap, then the right
 * field truncated to whatever width remains. All help text is ASCII, so this
 * byte-wise truncation can never split a multibyte character. */
static void help_row(char *dst, int dstsz, const char *left, const char *right,
                     int colw, int gap, int total) {
  int rightw = total - colw - gap;
  if (rightw < 0) rightw = 0;
  snprintf(dst, (size_t)dstsz, "%-*.*s%*s%.*s",
           colw, colw, left, gap, "", rightw, right);
}

static void help_centered(struct abuf *ab, const char *text, int row) {
  char pos[32];
  int pad = (E.screencols - (int)strlen(text)) / 2;
  if (pad < 0) pad = 0;
  snprintf(pos, sizeof(pos), "\x1b[%d;%dH", row, pad + 1);
  ab_append(ab, pos, (int)strlen(pos));
  int len = (int)strlen(text);
  if (len > E.screencols) len = E.screencols;
  ab_append(ab, text, len);
  ab_append(ab, "\x1b[K", 3);
}

/* Re-read the terminal size into E.screenrows/E.screencols while help is shown.
 * The editor's own refresh does this between keypresses, but help runs its own
 * loop, so without this it would keep drawing at whatever size was current when
 * it opened. Mirrors editor_refresh_screen's fallback to the last known size. */
static void help_refresh_size(void) {
  int wsrows, wscols;
  if (get_window_size(&wsrows, &wscols) == -1) {
    wsrows = last_wsrows;
    wscols = last_wscols;
  }
  last_wsrows = wsrows;
  last_wscols = wscols;
  E.screenrows = wsrows - 2;
  if (E.screenrows < 1) E.screenrows = 1;
  E.screencols = wscols;
}

static void editor_help(void) {
  int scroll = 0;
  for (;;) {
    /* Recompute the whole layout from the live terminal size on every pass, so
     * a resize (surfaced as WINCH_KEY) reflows one-column vs two-column, recent
     * the title, and recomputes the scroll extent to match the new window. */
    help_refresh_size();

    int wide = (E.screencols >= HELP_WIDE);
    int gap = wide ? HELP_GAP : 0;
    int colw = wide ? (E.screencols - gap) / 2 : E.screencols;
    if (colw < 1) colw = 1;
    int keyw = HELP_KEYW;
    if (keyw > colw - 3) keyw = (colw > 3) ? colw - 3 : 1;
    int descw = colw - 3 - keyw;
    if (descw < 1) descw = 1;

    int ngroups = (int)(sizeof(help_groups) / sizeof(help_groups[0]));
    int nl, nr;
    if (wide) {
      int mid = ngroups / 2;
      help_build_col(help_lcol, &nl, 0, mid - 1, keyw, descw);
      help_build_col(help_rcol, &nr, mid, ngroups - 1, keyw, descw);
    } else {
      help_build_col(help_lcol, &nl, 0, ngroups - 1, keyw, descw);
      nr = 0;
    }
    int content = (nl > nr) ? nl : nr;

    int content_top = 3;                 /* row 1 title, row 2 blank */
    int view_h = E.screenrows - (content_top - 1) - 2; /* 2 footer rows */
    if (view_h < 1) view_h = 1;
    int maxscroll = content - view_h;
    if (maxscroll < 0) maxscroll = 0;
    if (scroll > maxscroll) scroll = maxscroll;
    if (scroll < 0) scroll = 0;

    struct abuf ab = ABUF_INIT;
    ab_append(&ab, "\x1b[2J", 4);
    ab_append(&ab, "\x1b[?25l", 6);
    char pos[32];

    help_centered(&ab, "Olly - Keyboard Reference", 1);

    int k;
    for (k = 0; k < view_h; k++) {
      int idx = scroll + k;
      if (idx >= nl && idx >= nr) break;
      const char *L = (idx < nl) ? help_lcol[idx] : "";
      const char *R = (idx < nr) ? help_rcol[idx] : "";
      help_row(help_line, sizeof(help_line), L, R, colw, gap, E.screencols);
      snprintf(pos, sizeof(pos), "\x1b[%d;1H", content_top + k);
      ab_append(&ab, pos, (int)strlen(pos));
      ab_append(&ab, help_line, (int)strlen(help_line));
      ab_append(&ab, "\x1b[K", 3);
    }

    help_centered(&ab, "In prompts: Enter accepts   Esc cancels",
                  E.screenrows - 1);
    help_centered(&ab,
        maxscroll > 0 ? "PgUp/PgDn scroll   any other key returns"
                      : "Press any key to return to the editor",
        E.screenrows);

    write_all(STDOUT_FILENO, ab.b, (size_t)ab.len);
    free(ab.b);

    int c = editor_read_key();
    /* A resize is not a dismiss: fall through to the top of the loop, which
     * re-reads the size and re-lays the screen out at the new dimensions. */
    if (c == WINCH_KEY || c == PASTE_KEY) continue;
    if (maxscroll == 0) break;
    int ns;
    if (c == ARROW_DOWN) ns = scroll + 1;
    else if (c == ARROW_UP) ns = scroll - 1;
    else if (c == PAGE_DOWN) ns = scroll + view_h;
    else if (c == PAGE_UP) ns = scroll - view_h;
    else if (c == HOME_KEY) ns = 0;
    else if (c == END_KEY) ns = maxscroll;
    else break;
    if (ns < 0) ns = 0;
    if (ns > maxscroll) ns = maxscroll;
    scroll = ns;
  }
  force_full = 1;
}

/* ---- open-file dialog -------------------------------------------------- *
 * A modal read-only directory browser: Ctrl-O opens it in the working
 * directory, the arrows move through the list, Enter descends into a
 * directory or picks a file, Esc cancels. Directories sort before files,
 * each half alphabetically; dotfiles are hidden, with ".." kept as the way
 * back up. Only readdir/stat are used: the dialog never writes anything. */

struct browser_entry {
  char *name;
  int is_dir;
};

static int browser_cmp(const void *a, const void *b) {
  const struct browser_entry *ea = a, *eb = b;
  if (ea->is_dir != eb->is_dir) return eb->is_dir - ea->is_dir;
  return strcmp(ea->name, eb->name);
}

static void browser_free(struct browser_entry *ents, int n) {
  int i;
  for (i = 0; i < n; i++) free(ents[i].name);
  free(ents);
}

/* Read one directory into a freshly allocated, sorted entry array. Returns
 * the entry count, or -1 if the directory cannot be opened (it may have
 * been removed since we listed its parent). */
static int browser_load(const char *dir, struct browser_entry **out) {
  DIR *dp = opendir(dir);
  if (dp == NULL) return -1;
  struct browser_entry *ents = NULL;
  int n = 0, cap = 0;
  struct dirent *de;
  while ((de = readdir(dp)) != NULL) {
    if (de->d_name[0] == '.' && strcmp(de->d_name, "..") != 0) continue;
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
    struct stat st;
    int is_dir = (stat(path, &st) == 0 && S_ISDIR(st.st_mode));
    if (n == cap) {
      cap = cap ? cap * 2 : 32;
      struct browser_entry *ne = realloc(ents, sizeof(*ents) * (size_t)cap);
      if (ne == NULL) die("browser_load");
      ents = ne;
    }
    ents[n].name = xstrdup(de->d_name);
    ents[n].is_dir = is_dir;
    n++;
  }
  closedir(dp);
  if (n > 1) qsort(ents, (size_t)n, sizeof(*ents), browser_cmp);
  *out = ents;
  return n;
}

/* Truncate a name to fit a table cell without splitting a UTF-8 sequence:
 * a file name is arbitrary bytes and the box has fixed columns. */
static void browser_fit(const char *s, int w, char *dst, size_t dsz) {
  int n = 0;
  while (s[n] != '\0' && n < w) n++;
  while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
  snprintf(dst, dsz, "%.*s", n, s);
}

/* The dialog itself: returns a malloc'd path to open, or NULL if the user
 * cancelled. Like the help screen it owns the terminal until dismissed, so
 * it re-reads the window size itself and repaints the whole frame per pass. */
static char *editor_open_dialog(void) {
  char dir[PATH_MAX];
  if (getcwd(dir, sizeof(dir)) == NULL) snprintf(dir, sizeof(dir), ".");

  struct browser_entry *ents;
  int n = browser_load(dir, &ents);
  if (n == -1) {
    snprintf(dir, sizeof(dir), ".");
    n = browser_load(dir, &ents);
    if (n == -1) return NULL;
  }

  int sel = 0, top = 0;
  const char *msg = "";
  for (;;) {
    help_refresh_size();
    int view_h = E.screenrows - 4;   /* title, dir line, two footer rows */
    if (view_h < 1) view_h = 1;
    if (sel >= n) sel = (n > 0) ? n - 1 : 0;
    if (sel < top) top = sel;
    if (sel >= top + view_h) top = sel - view_h + 1;

    struct abuf ab = ABUF_INIT;
    ab_append(&ab, "\x1b[2J", 4);
    ab_append(&ab, "\x1b[?25l", 6);
    char pos[32];
    help_centered(&ab, "Olly - Open File", 1);

    /* Current directory on row 2; if it does not fit, the tail still shows
     * which corner of the tree we are in, cut only at a UTF-8 boundary. */
    int dl = (int)strlen(dir);
    int wmax = E.screencols - 2;
    if (wmax < 1) wmax = 1;
    const char *dshow = dir;
    if (dl > wmax) {
      dshow = dir + dl - wmax;
      while (*dshow != '\0' && ((unsigned char)*dshow & 0xC0) == 0x80)
        dshow++;
    }
    char shown_dir[PATH_MAX];
    snprintf(shown_dir, sizeof(shown_dir), "%s", dshow);
    sanitize_text(shown_dir);
    snprintf(pos, sizeof(pos), "\x1b[2;2H");
    ab_append(&ab, pos, (int)strlen(pos));
    ab_append(&ab, shown_dir, (int)strlen(shown_dir));
    ab_append(&ab, "\x1b[K", 3);

    int k;
    for (k = 0; k < view_h && top + k < n; k++) {
      struct browser_entry *e = &ents[top + k];
      char name[PATH_MAX];
      browser_fit(e->name, E.screencols - 2, name, sizeof(name));
      sanitize_text(name);
      snprintf(pos, sizeof(pos), "\x1b[%d;2H%s", 4 + k,
               e == &ents[sel] ? "\x1b[7m" : "");
      ab_append(&ab, pos, (int)strlen(pos));
      if (e->is_dir) {
        ab_append(&ab, name, (int)strlen(name));
        ab_append(&ab, "/", 1);
      } else {
        ab_append(&ab, name, (int)strlen(name));
      }
      ab_append(&ab, e == &ents[sel] ? "\x1b[27m\x1b[K" : "\x1b[K",
                e == &ents[sel] ? 8 : 3);
    }
    if (n == 0) {
      help_centered(&ab, "(empty directory)", 4);
    }

    help_centered(&ab,
        "Arrows/PgUp/PgDn move  Enter select  Esc cancel",
        E.screenrows - 1);
    help_centered(&ab, msg, E.screenrows);

    write_all(STDOUT_FILENO, ab.b, (size_t)ab.len);
    free(ab.b);
    msg = "";

    int c = editor_read_key();
    if (c == WINCH_KEY) continue;
    int ns;
    if (c == ARROW_DOWN || c == CTRL_KEY('n')) ns = sel + 1;
    else if (c == ARROW_UP || c == CTRL_KEY('p')) ns = sel - 1;
    else if (c == PAGE_DOWN) ns = sel + view_h;
    else if (c == PAGE_UP) ns = sel - view_h;
    else if (c == HOME_KEY) ns = 0;
    else if (c == END_KEY) ns = n - 1;
    else if (c == '\r') {
      if (n == 0) continue;
      char path[PATH_MAX];
      snprintf(path, sizeof(path), "%s/%s", dir, ents[sel].name);
      if (!ents[sel].is_dir) {
        browser_free(ents, n);
        return xstrdup(path);
      }
      struct browser_entry *ne;
      int nn = browser_load(path, &ne);
      if (nn == -1) {
        msg = "Cannot enter that directory";
        continue;
      }
      browser_free(ents, n);
      ents = ne;
      n = nn;
      snprintf(dir, sizeof(dir), "%s", path);
      sel = 0;
      top = 0;
      continue;
    } else if (c == 27 || c == CTRL_KEY('c')) {
      break;
    } else {
      continue;
    }
    if (ns < 0) ns = 0;
    if (ns > n - 1) ns = (n > 0) ? n - 1 : 0;
    sel = ns;
  }
  browser_free(ents, n);
  force_full = 1;
  return NULL;
}

/* Replace the whole buffer with another file: the point of the dialog. The
 * editor only ever edits one file, so everything that belonged to the old
 * one -- rows, cursor, selection, undo history, line-ending flags -- goes
 * with it. The caller guarantees no unsaved changes. */
static void editor_switch_file(char *path) {
  /* Open it before letting go of anything, so that a file picked but not usable
   * leaves the current buffer in place rather than ending the session. */
  const char *why;
  FILE *fp = editor_open_file(path, &why);
  if (why != NULL) {
    const char *base = strrchr(path, '/');
    editor_set_status_message("Can't open %s: %s", base ? base + 1 : path, why);
    free(path);
    return;
  }

  int i;
  for (i = 0; i < E.numrows; i++) editor_free_row(&E.row[i]);
  E.numrows = 0;
  E.cx = 0;
  E.rx = 0;
  E.cy = 0;
  E.rowoff = 0;
  E.coloff = 0;
  E.sel_active = 0;
  editor_free_undo_redo();
  E.eol_crlf = 0;
  E.final_newline = 1;
  editor_take_file(path, fp);
  free(path);
  const char *display_name = E.filename ? strrchr(E.filename, '/') : NULL;
  display_name = display_name ? display_name + 1 :
      (E.filename ? E.filename : "(unnamed)");
  editor_set_status_message("Opened %s - %d lines", display_name, E.numrows);
}

static void editor_process_keypress(void) {
  static int quit_times = KILO_QUIT_TIMES;
  int c = editor_read_key();
  int shift = last_key_shift;
  int pre_cx = E.cx, pre_cy = E.cy;
  int sel_move = (c == ARROW_UP || c == ARROW_DOWN || c == ARROW_LEFT ||
      c == ARROW_RIGHT || c == HOME_KEY || c == END_KEY ||
      c == PAGE_UP || c == PAGE_DOWN);

  switch (c) {
    case '\r':
      if (E.sel_active) selection_delete();
      editor_insert_newline();
      break;

    case CTRL_KEY('q'):
      if (E.dirty && quit_times > 0) {
        editor_set_status_message(
            "WARNING!!! File has unsaved changes. Press Ctrl-Q %d more times to quit.",
            quit_times);
        quit_times--;
        return;
      }
      write_all(STDOUT_FILENO, "\x1b[2J", 4);
      write_all(STDOUT_FILENO, "\x1b[H", 3);
      clear_recovery_files();
      exit(0);
      break;

    case CTRL_KEY('s'):
      editor_save();
      break;

    case CTRL_KEY('o'): {
      /* One buffer, one file: the open dialog replaces the buffer, so it
       * is refused while there is unsaved work rather than silently
       * discarding it. */
      if (E.dirty) {
        editor_set_status_message(
            "Open aborted: file has unsaved changes (Ctrl-S first)");
        break;
      }
      char *path = editor_open_dialog();
      force_full = 1;
      if (path != NULL) editor_switch_file(path);
      break;
    }

    case CTRL_KEY('z'):
      editor_undo();
      break;

    case CTRL_KEY('y'):
      editor_redo();
      break;

    case CTRL_KEY('c'): {
      /* Copy: selection to clipboard, selection kept (see the clear guard
       * below). Ctrl-C only reaches here because raw mode clears ISIG. */
      if (E.sel_active) {
        int n = 0;
        if (selection_copy(&n))
          editor_set_status_message("Copied %d bytes", n);
      }
      break;
    }

    case CTRL_KEY('x'):
      /* Cut: copy then delete the selection (one undo step). */
      if (E.sel_active) {
        int n = 0;
        if (selection_copy(&n)) {
          selection_delete();
          editor_set_status_message("Cut %d bytes", n);
        }
      }
      break;

    case CTRL_KEY('v'):
      editor_paste();
      break;

    case PASTE_KEY:
      if (E.sel_active) selection_delete();
      editor_insert_paste();
      break;

    case CTRL_KEY('f'):
      editor_find();
      break;

    case CTRL_KEY('n'):
      editor_find_next();
      break;

    case CTRL_KEY('p'):
      editor_find_prev();
      break;

    case CTRL_KEY('t'):
      editor_toggle_case_sensitive();
      break;

    case CTRL_KEY('r'):
      editor_replace();
      break;

    case CTRL_KEY('g'):
      editor_goto_line();
      break;

    case CTRL_KEY('?'):
      editor_help();
      break;

    case HOME_KEY:
      E.cx = 0;
      break;

    case END_KEY:
      if (E.cy < E.numrows) E.cx = E.row[E.cy].size;
      break;

    case BACKSPACE:
    case CTRL_KEY('h'):
    case DEL_KEY:
      if (E.sel_active) {
        selection_delete();
      } else if (c == DEL_KEY) {
        editor_del_char();
      } else {
        editor_delete_char();
      }
      break;

    case PAGE_UP:
    case PAGE_DOWN:
      {
        int times = E.screenrows;
        while (times--)
          editor_move_cursor(c == PAGE_UP ? ARROW_UP : ARROW_DOWN);
      }
      break;

    case ARROW_UP:
    case ARROW_DOWN:
    case ARROW_LEFT:
    case ARROW_RIGHT:
      editor_move_cursor(c);
      break;

    case CTRL_KEY('l'):
      force_full = 1;
      break;

    case CTRL_KEY('u'):
      E.linenum = !E.linenum;
      /* The gutter widens or shrinks the text area, shifting every column, so
       * repaint the whole screen rather than trust per-row diffing. */
      force_full = 1;
      editor_set_status_message("Line numbers: %s", E.linenum ? "on" : "off");
      break;

    case WINCH_KEY:
      /* Not a keystroke -- just loop back so the next editor_refresh_screen
       * picks up the new terminal size. Return rather than break, so this
       * doesn't reset the Ctrl-Q quit-confirmation countdown. */
      return;

    case '\x1b':
      break;

    default:
      /* Tab is a control character, so testing iscntrl() alone threw it
       * away and a tab could not be typed at all. Key codes of 1000 and up
       * are outside iscntrl()'s domain and must not reach it. */
      if (c == '\t' || (c < 256 && !iscntrl(c))) {
        if (E.sel_active) selection_delete();
        editor_insert_char(c);
      }
      break;
  }

  /* A shifted movement extends the selection (seeding the anchor on the first
   * one from a resting cursor). Copying keeps the selection; every other
   * plain move, edit, or command drops it. Edits that need the selected text
   * first consume it via selection_delete() above. */
  if (sel_move && shift) {
    if (!E.sel_active) {
      E.sx = pre_cx;
      E.sy = pre_cy;
      E.sel_active = 1;
    }
  } else if (c != CTRL_KEY('c')) {
    selection_clear();
  }

  quit_times = KILO_QUIT_TIMES;
}

static void editor_cleanup(void) {
  int i;
  for (i = 0; i < E.numrows; i++) editor_free_row(&E.row[i]);
  free(E.row);
  E.row = NULL;
  E.numrows = 0;
  E.rowcap = 0;
  free(E.clipboard);
  E.clipboard = NULL;
  E.clipsize = 0;
  saved_snapshot_free();
  cache_invalidate();
  free(cache_lines);
  free(cache_lens);
  free(cache_caps);
  cache_lines = NULL;
  cache_lens = NULL;
  cache_caps = NULL;
  cache_alloc = 0;
  free(welcome_buf);
  welcome_buf = NULL;
  welcome_cap = 0;
  free(drawbuf);
  drawbuf = NULL;
  drawbuf_cap = 0;
  free(last_query);
  last_query = NULL;
  free(paste_buf);
  paste_buf = NULL;
  paste_len = 0;
  paste_cap = 0;
  editor_free_undo_redo();
  free(E.filename);
  E.filename = NULL;
}

static void init_editor(void) {
  E.cx = 0;
  E.cy = 0;
  E.rx = 0;
  E.rowoff = 0;
  E.coloff = 0;
  E.numrows = 0;
  E.rowcap = 0;
  E.row = NULL;
  E.filename = NULL;
  E.statusmsg[0] = '\0';
  E.statusmsg_time = 0;
  E.dirty = 0;
  E.sel_active = 0;
  E.sx = 0;
  E.sy = 0;
  E.clipboard = NULL;
  E.clipsize = 0;
  E.eol_crlf = 0;
  E.final_newline = 1;
  build_recovery_path();

  /* Test hook (documented in MANUAL.md): shrink the undo cap so history
   * eviction is reachable without editing for an hour. */
  {
    const char *cap = getenv("OLLY_UNDO_STEPS");
    if (cap && *cap) {
      long v = strtol(cap, NULL, 10);
      if (v > 0) undo_max_steps = (v > 1000000000L) ? 1000000000 : (int)v;
    }
  }

  if (get_window_size(&E.screenrows, &E.screencols) == -1)
    die("get_window_size");
  E.screenrows -= 2;
  if (E.screenrows < 1) E.screenrows = 1;
  last_wsrows = E.screenrows + 2;
  last_wscols = E.screencols;
  force_full = 1;
}

/* Is this argument a "+N" start-line request? Digits only after the plus:
 * an argument like "+foo" is treated as a (peculiar) file name instead, so
 * files whose names begin with a plus stay reachable. */
static int arg_is_line(const char *s, long *out) {
  if (s[0] != '+') return 0;
  const char *p;
  for (p = s + 1; *p != '\0'; p++)
    if (*p < '0' || *p > '9') return 0;
  if (p == s + 1) return 0;
  long v = strtol(s + 1, NULL, 10);
  *out = (v > 1000000000L) ? 1000000000L : v;
  return 1;
}

/* olly [--version | -v] [file] [+line] ...
 * The file is the first argument that is not a flag or a line request;
 * anything past that is reported on the status bar and ignored. */
int main(int argc, char *argv[]) {
  char *filename = NULL;
  long startline = 0;
  int have_line = 0;
  char *first_extra = NULL;
  int num_extra = 0;
  int i;
  for (i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (strcmp(a, "--version") == 0 || strcmp(a, "-v") == 0 ||
        strcmp(a, "-V") == 0) {
      printf("olly %s\n", OLLY_VERSION);
      return 0;
    }
    long n;
    if (arg_is_line(a, &n)) {
      startline = n;
      have_line = 1;
      continue;
    }
    if (filename == NULL) {
      filename = (char *)a;
      continue;
    }
    if (first_extra == NULL) first_extra = (char *)a;
    num_extra++;
  }

  enable_raw_mode();
  atexit(editor_cleanup);
  init_editor();
  if (filename != NULL) editor_open(filename);

  if (have_line) {
    /* Same clamping as Ctrl-G: land on a real row, never on the phantom
     * row past the last one; the refresh scrolls it into view. */
    int max_cy = (E.numrows > 0) ? E.numrows - 1 : 0;
    int target = (int)startline - 1;
    if (target < 0) target = 0;
    if (target > max_cy) target = max_cy;
    E.cy = target;
    E.rx = 0;
    E.cx = 0;
  }

  editor_set_status_message(
      "HELP: Ctrl-S = save | Ctrl-Q = quit | Ctrl-F = find | Ctrl-N = next | Ctrl-? = help");

  /* Losing the safety net is worth more than the key reminder. */
  if (recovery_path[0] == '\0') {
    if (recovery_unusable_dir[0] != '\0')
      editor_set_status_message("Crash recovery off, needs mode 700: %s",
          recovery_unusable_dir);
    else
      editor_set_status_message("Crash recovery off: no HOME or XDG_STATE_HOME");
  }

  /* May replace the HELP message and paint its own frame while it waits for
   * an answer. */
  editor_check_recovery();

  if (num_extra > 0) {
    const char *extra_name = strrchr(first_extra, '/');
    extra_name = extra_name ? extra_name + 1 : first_extra;
    editor_set_status_message(
        "Warning: ignored %d extra argument%s (e.g. %s)",
        num_extra, num_extra > 1 ? "s" : "", extra_name);
  }

  /* Paint the first frame up front. The loop below reads a key before it
   * paints, so without this the screen stayed blank until the first
   * keystroke. */
  editor_refresh_screen();

  while (1) {
    editor_process_keypress();
    if (fatal_signal) finish_fatal_signal();
    editor_refresh_screen();
  }

  return 0;
}