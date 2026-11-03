CC      ?= cc
CFLAGS  ?= -Wall -Wextra -O2 -std=c11
INSTALL ?= install

PREFIX  ?= /usr/local
BINDIR   = $(PREFIX)/bin
LOCALBIN = $(HOME)/.local/bin

olly: olly.c
	$(CC) $(CFLAGS) olly.c -o olly

install: olly
	@if [ -n "$(DESTDIR)" ]; then \
		$(INSTALL) -d $(DESTDIR)$(BINDIR); \
		$(INSTALL) -m 0755 olly $(DESTDIR)$(BINDIR)/olly; \
		echo "Installed $(DESTDIR)$(BINDIR)/olly"; \
	elif mkdir -p "$(BINDIR)" 2>/dev/null && [ -w "$(BINDIR)" ]; then \
		$(INSTALL) -m 0755 olly "$(BINDIR)/olly"; \
		echo "Installed $(BINDIR)/olly"; \
	else \
		echo "*** $(BINDIR) is not writable; falling back to"; \
		echo "***   $(LOCALBIN)"; \
		mkdir -p "$(LOCALBIN)"; \
		$(INSTALL) -m 0755 olly "$(LOCALBIN)/olly"; \
		echo "Installed $(LOCALBIN)/olly"; \
	fi

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/olly $(LOCALBIN)/olly

test: olly test-limits
	python3 tests/test_olly.py ./olly
	python3 tests/fuzz_replace.py ./olly
	python3 tests/shared_files.py ./olly

test-limits:
	$(CC) $(CFLAGS) tests/limits.c -o tests/limits
	tests/limits

test-oom: olly
	python3 tests/oom_sweep.py ./olly

test-io: olly
	python3 tests/io_failure.py ./olly

strict:
	$(MAKE) clean
	$(MAKE) CC=clang CFLAGS='-Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes -O2 -std=c11 -g'

bench-core:
	$(CC) $(CFLAGS) tests/bench_core.c -o tests/bench_core
	tests/bench_core

bench: olly
	python3 tests/bench_olly.py ./olly

clean:
	rm -f olly editor tests/limits

.PHONY: clean install uninstall test test-limits test-oom test-io strict bench-core bench