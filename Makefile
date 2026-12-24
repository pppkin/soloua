# Makefile for Soloua.
# POSIX make compatible; dependencies come from pkg-config.

CC ?= cc
PREFIX ?= /usr/local
BINDIR ?=
DIR ?=

# Homebrew's readline is keg-only on macOS, so its .pc is not on the default path.
READLINE_PC := $(shell pkg-config --exists readline 2>/dev/null || brew --prefix readline 2>/dev/null)/lib/pkgconfig
ifneq ($(wildcard $(READLINE_PC)/readline.pc),)
PKG_CONFIG_PATH := $(READLINE_PC)$(if $(PKG_CONFIG_PATH),:$(PKG_CONFIG_PATH))
endif
PKGS = libcurl json-c readline luajit
PKG_CONFIG = $(if $(PKG_CONFIG_PATH),PKG_CONFIG_PATH="$(PKG_CONFIG_PATH)" )pkg-config
PKG_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(PKGS))
PKG_LIBS := $(shell $(PKG_CONFIG) --libs $(PKGS)) -lm

UNAME_S := $(shell uname -s)
ifneq ($(UNAME_S),Darwin)
PLUGIN_LIBS := -ldl
endif

CFLAGS ?= -Wall -Wextra -O2 -std=c99 -march=native
CPPFLAGS += $(PKG_CFLAGS)
LDLIBS += $(PKG_LIBS) $(PLUGIN_LIBS)

TARGET = soloua
SRCS = main.c util.c tools.c codemode.c tuck.c mcp.c plugin.c
OBJS = $(SRCS:.c=.o)
DEBUG_CFLAGS ?= -Wall -Wextra -O0 -g -std=c99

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
plugin.o: plugin.c soloua.h soloua_plugin.h

.c.o:
	$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<

test: $(TARGET)
	sh test.sh

debug: $(TARGET)-debug

$(TARGET)-debug: $(SRCS) soloua.h soloua_plugin.h
	$(CC) $(DEBUG_CFLAGS) $(CPPFLAGS) $(LDFLAGS) -o $(TARGET)-debug $(SRCS) $(LDLIBS)

valgrind: debug
	python3 tests/valgrind.py ./$(TARGET)-debug

install: $(TARGET)
	@d="$(if $(DIR),$(DIR),$(if $(BINDIR),$(BINDIR),$(PREFIX)/bin))"; \
	mkdir -p "$(DESTDIR)$$d" && install -m 0755 $(TARGET) "$(DESTDIR)$$d/$(TARGET)"

installdir:
	@printf '%s\n' "$(if $(DIR),$(DIR),$(if $(BINDIR),$(BINDIR),$(PREFIX)/bin))"

uninstall:
	@d="$(if $(DIR),$(DIR),$(if $(BINDIR),$(BINDIR),$(PREFIX)/bin))"; \
	rm -f "$(DESTDIR)$$d/$(TARGET)"

clean:
	rm -f $(TARGET) $(TARGET).new $(TARGET)-debug $(OBJS)

.PHONY: all test debug valgrind install installdir uninstall clean
