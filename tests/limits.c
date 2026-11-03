/* Checks for size limits that would take gigabytes of real text to reach. The
 * rows here claim sizes they have no memory for, which is safe because every
 * check must trip before anything is copied.
 *
 * Run with:  make test-limits
 */
#define _GNU_SOURCE
#define main olly_program_main
#include "../olly.c"
#undef main

#include <sys/wait.h>

static int failures;

static void check(const char *label, int ok) {
  printf("  %s  %s\n", ok ? "pass" : "FAIL", label);
  if (!ok) failures++;
}

static void check_clean(const char *in, const char *want) {
  char buf[64];
  snprintf(buf, sizeof(buf), "%s", in);
  sanitize_text(buf);
  check(want, strcmp(buf, want) == 0);
}

/* Run fn in a child; it must end through die_too_large, not a crash. */
static void check_refused(const char *label, void (*fn)(erow *), int size) {
  fflush(stdout);
  pid_t pid = fork();
  if (pid == 0) {
    int null = open("/dev/null", O_WRONLY);
    dup2(null, STDOUT_FILENO);
    dup2(null, STDERR_FILENO);
    erow r;
    memset(&r, 0, sizeof(r));
    r.size = size;
    fn(&r);
    _exit(0);  /* it should not have come back */
  }
  int st = 0;
  waitpid(pid, &st, 0);
  check(label, WIFEXITED(st) && WEXITSTATUS(st) == 1);
}

static void grow_by_char(erow *r) { editor_row_insert_char(r, 0, 'x'); }
static void grow_by_insert(erow *r) { editor_row_insert_n(r, 0, "xy", 2); }
static void grow_by_append(erow *r) {
  char s[] = "xy";
  editor_row_append_string(r, s, 2);
}

int main(void) {
  puts("row growth past the int limit is refused");
  check_refused("a typed character", grow_by_char, INT_MAX - 1);
  check_refused("an inserted string", grow_by_insert, INT_MAX - 2);
  check_refused("a joined line", grow_by_append, INT_MAX - 2);

  puts("selections too large to copy");
  /* Two lines this long plus their breaks come to exactly 2^32, which an int
   * count wrapped to 0: a tiny allocation, then a copy of all of it. */
  erow rows[3];
  memset(rows, 0, sizeof(rows));
  rows[0].size = INT_MAX;
  rows[1].size = INT_MAX;
  E.row = rows;
  E.numrows = 3;
  E.sel_active = 1;
  E.sy = 0;
  E.sx = 0;
  E.cy = 2;
  E.cx = 0;
  int n = 0;
  char *s = selection_dup(&n);
  check("reported as too large, not wrapped", s == NULL && n == -1);
  check("the status-bar count does not wrap", selection_bytes() > (size_t)INT_MAX);

  char keep[] = "keep";
  E.clipboard = keep;
  E.clipsize = 4;
  n = 0;
  check("copying one is refused", selection_copy(&n) == 0);
  check("and leaves the clipboard alone", E.clipboard == keep && E.clipsize == 4);
  E.clipboard = NULL;
  E.clipsize = 0;
  E.row = NULL;
  E.numrows = 0;
  E.sel_active = 0;

  puts("undo history counts each record once");
  /* Below the 16 MB cap on every pass, unless moving a record between stacks
   * counts it again. */
  size_t big_len = 5u * 1024 * 1024;
  char *big = xmalloc(big_len);
  memset(big, 'x', big_len);
  editor_insert_row(0, "", 0);
  E.cy = 0;
  E.cx = 0;
  editor_insert_char('a');
  U.locked = 1;
  editor_insert_char('b');
  struct uchange *bigu = uc_new(UC_INSERT, 0, E.cx, big, big_len);
  bigu->cx0 = E.cx;
  bigu->cx1 = E.cx + (int)big_len;
  undo_push(bigu);
  editor_row_insert_n(&E.row[0], E.cx, big, big_len);
  E.cx += (int)big_len;
  free(big);
  int steps = U.undo_n;
  size_t bytes = U.undo_bytes;
  int cycle;
  for (cycle = 0; cycle < 10; cycle++) {
    editor_undo();
    editor_redo();
  }
  check("no step is evicted by undo and redo", U.undo_n == steps);
  check("the undo count is unchanged", U.undo_bytes == bytes);
  check("the redo count is back to zero", U.redo_n == 0 && U.redo_bytes == 0);
  editor_free_undo_redo();
  editor_free_row(&E.row[0]);
  free(E.row);
  E.row = NULL;
  E.numrows = 0;
  E.rowcap = 0;
  E.cx = 0;
  E.cy = 0;

  puts("text bound for the terminal");
  check_clean("plain", "plain");
  check_clean("caf\xc3\xa9 \xe3\x81\x82 \xf0\x9f\x98\x80",
              "caf\xc3\xa9 \xe3\x81\x82 \xf0\x9f\x98\x80");
  check_clean("a\x1b]0;x\x07z", "a?]0;x?z");
  check_clean("a\x7f" "b", "a?b");
  check_clean("C1 \xc2\x9b", "C1 ?");             /* encoded CSI */
  check_clean("raw \x9b", "raw ?");               /* bare CSI byte */
  check_clean("over \xc0\x9b", "over ?");         /* overlong ESC */
  check_clean("sur \xed\xa0\x80", "sur ?");       /* surrogate */
  check_clean("big \xf4\x90\x80\x80", "big ?");   /* past U+10FFFF */
  check_clean("lead \xf8\x90\x80\x80", "lead ?"); /* not a real lead byte */
  check_clean("cut \xe3\x81", "cut ??");          /* truncated character */

  printf("\n%d failed\n", failures);
  return failures ? 1 : 0;
}
