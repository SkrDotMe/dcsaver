CC      ?= cc
CFLAGS  ?= -O2
PREFIX  ?= /usr/local
MANDIR  ?= $(PREFIX)/share/man
BASHDIR ?= $(PREFIX)/share/bash-completion/completions

ALL_CFLAGS  = -std=gnu11 -Wall -Wextra -fstack-protector-strong $(CFLAGS)
ALL_LDFLAGS = -Wl,-z,relro,-z,now $(LDFLAGS)

dcsaver: dcsaver.c dckit.h
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) $(ALL_LDFLAGS) -o $@ $<

# A binary that runs on any Linux with the same processor architecture.
static: LDFLAGS = -static -s
static: clean dcsaver

debug: CFLAGS = -O1 -g -fsanitize=address,undefined
debug: clean dcsaver

# Needs Python 3.
test: dcsaver
	python3 tests/test.py ./dcsaver

install: dcsaver
	install -Dm755 dcsaver $(DESTDIR)$(PREFIX)/bin/dcsaver
	install -Dm644 dcsaver.1 $(DESTDIR)$(MANDIR)/man1/dcsaver.1
	install -Dm644 completions/dcsaver.bash $(DESTDIR)$(BASHDIR)/dcsaver

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/dcsaver
	rm -f $(DESTDIR)$(MANDIR)/man1/dcsaver.1
	rm -f $(DESTDIR)$(BASHDIR)/dcsaver

clean:
	rm -f dcsaver

.PHONY: static debug test install uninstall clean
