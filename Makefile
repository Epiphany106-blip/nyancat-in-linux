CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -std=c11
CFLAGS  += $(shell pkg-config --cflags libdrm)
LDLIBS  += $(shell pkg-config --libs libdrm) -lm

PREFIX  ?= /usr/local
DESTDIR ?=

.PHONY: all clean install uninstall

all: nyan_overlay

nyan_overlay: nyan_overlay.c nyan_sprite.h
	$(CC) $(CFLAGS) -o $@ nyan_overlay.c $(LDLIBS)

install: nyan_overlay
	install -Dm755 nyan_overlay $(DESTDIR)$(PREFIX)/bin/nyan_overlay

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/nyan_overlay

clean:
	rm -f nyan_overlay
