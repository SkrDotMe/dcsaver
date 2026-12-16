CC      ?= cc
CFLAGS  ?= -O2
PREFIX  ?= /usr/local

ALL_CFLAGS  = -std=gnu11 -Wall -Wextra -fstack-protector-strong $(CFLAGS)
ALL_LDFLAGS = -Wl,-z,relro,-z,now $(LDFLAGS)

dcsaver: dcsaver.c
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) $(ALL_LDFLAGS) -o $@ $<

# A binary that runs on any Linux with the same processor architecture.
static: LDFLAGS = -static -s
static: clean dcsaver

debug: CFLAGS = -O1 -g -fsanitize=address,undefined
debug: clean dcsaver

install: dcsaver
	install -Dm755 dcsaver $(DESTDIR)$(PREFIX)/bin/dcsaver

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/dcsaver

clean:
	rm -f dcsaver

.PHONY: static debug install uninstall clean
