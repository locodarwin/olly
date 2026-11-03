#!/bin/sh
# Run the regression tests against a sanitizer build, failing on any report.
#
# Reports go to files because the binary's stderr is the test's pty: a report
# there only counts if some check happens to notice the crash. Leak checking is
# off because Olly leaves on purpose by re-raising signals and being killed by
# the test harness, neither of which frees anything.
set -u
binary=$1
logs=$(mktemp -d)
trap 'rm -rf "$logs"' EXIT
ASAN_OPTIONS="detect_leaks=0:log_path=$logs/asan"
UBSAN_OPTIONS="print_stacktrace=1:log_path=$logs/ubsan"
export ASAN_OPTIONS UBSAN_OPTIONS

status=0
python3 tests/test_olly.py "$binary" || status=1
python3 tests/shared_files.py "$binary" || status=1
for report in "$logs"/*; do
  [ -e "$report" ] || continue
  cat "$report"
  status=1
done
exit "$status"
