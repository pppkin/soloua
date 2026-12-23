# Makefile for Soloua.
# POSIX make compatible; dependencies come from pkg-config.

CC ?= cc
PREFIX ?= /usr/local
BINDIR ?=
DIR ?=

PKGS = libcurl json-c readline luajit
PKG_CFLAGS := $(shell pkg-config --cflags $(PKGS))
PKG_LIBS := $(shell pkg-config --libs $(PKGS)) -lm

CFLAGS ?= -Wall -Wextra -O2 -std=c99 -march=native
CPPFLAGS += $(PKG_CFLAGS)
LDLIBS += $(PKG_LIBS)

TARGET = soloua
OBJS = main.o util.o tools.o codemode.o tuck.o mcp.o

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $(TARGET).new $(OBJS) $(LDLIBS)
	mv $(TARGET).new $(TARGET)

main.o: main.c soloua.h
util.o: util.c soloua.h
tools.o: tools.c soloua.h
codemode.o: codemode.c soloua.h
tuck.o: tuck.c soloua.h
mcp.o: mcp.c soloua.h

.c.o:
	$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<

test: $(TARGET)
	sh test.sh

install: $(TARGET)
	@d="$(if $(DIR),$(DIR),$(if $(BINDIR),$(BINDIR),$(PREFIX)/bin))"; \
	mkdir -p "$(DESTDIR)$$d" && install -m 0755 $(TARGET) "$(DESTDIR)$$d/$(TARGET)"

installdir:
	@printf '%s\n' "$(if $(DIR),$(DIR),$(if $(BINDIR),$(BINDIR),$(PREFIX)/bin))"

uninstall:
	@d="$(if $(DIR),$(DIR),$(if $(BINDIR),$(BINDIR),$(PREFIX)/bin))"; \
	rm -f "$(DESTDIR)$$d/$(TARGET)"

clean:
	rm -f $(TARGET) $(TARGET).new $(OBJS)

.PHONY: all test install installdir uninstall clean
