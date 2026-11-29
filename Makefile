CC      ?= cc
CFLAGS  ?= -std=c11 -O2 -Wall -Wextra -Wpedantic
PREFIX  ?= $(HOME)/.local
BINDIR  ?= $(PREFIX)/bin

.PHONY: all install uninstall clean

all: fzb

fzb: fzb.c
	$(CC) $(CFLAGS) fzb.c -o fzb

install: fzb
	mkdir -p "$(BINDIR)"
	install -m 755 fzb "$(BINDIR)/fzb"

uninstall:
	rm -f "$(BINDIR)/fzb"

clean:
	rm -f fzb
