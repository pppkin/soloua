# Copyright (C) 2026 Soloua authors
# SPDX-License-Identifier: LGPL-3.0-or-later

# Makefile for Soloua.
# POSIX make compatible; dependencies come from pkg-config.

CC ?= cc
PREFIX ?= /usr/local
BINDIR ?=
LIBDIR ?=
INCDIR ?=
DIR ?=

# Homebrew's readline is keg-only on macOS, so its .pc is not on the default path.
READLINE_PC := $(shell pkg-config --exists readline 2>/dev/null || brew --prefix readline 2>/dev/null)/lib/pkgconfig
ifneq ($(wildcard $(READLINE_PC)/readline.pc),)
PKG_CONFIG_PATH := $(READLINE_PC)$(if $(PKG_CONFIG_PATH),:$(PKG_CONFIG_PATH))
endif
ENGINE_PKGS = libcurl json-c luajit
PKGS = $(ENGINE_PKGS) readline
PKG_CONFIG = $(if $(PKG_CONFIG_PATH),PKG_CONFIG_PATH="$(PKG_CONFIG_PATH)" )pkg-config
PKG_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(PKGS))

UNAME_S := $(shell uname -s)
ifneq ($(UNAME_S),Darwin)
PLUGIN_LIBS := -ldl
endif

ENGINE_LIBS = $(shell $(PKG_CONFIG) --libs $(ENGINE_PKGS)) -lm $(PLUGIN_LIBS)
CLI_LIBS = $(ENGINE_LIBS) $(shell $(PKG_CONFIG) --libs readline)

CFLAGS ?= -Wall -Wextra -Wstrict-prototypes -Wmissing-prototypes -Wformat=2 -Wundef -Wshadow -O2 -std=c99 -march=native
CPPFLAGS += $(PKG_CFLAGS)
LDLIBS += $(CLI_LIBS)

VERSION := $(shell sed -n 's/^#define SOLOUA_VERSION "\(.*\)"/\1/p' libsoloua.h)
LIB_MAJOR = 0
TARGET = soloua
LIB = libsoloua.a
LIB_SO = libsoloua.so.$(VERSION)
LIB_FLAGS = -fPIC -fvisibility=hidden
# In-tree runs find the library next to the binary; installed runs use ../lib.
RPATH = -Wl,-rpath,'$$ORIGIN:$$ORIGIN/../lib' 
SRCS = main.c engine.c config.c provider.c session.c skills.c agent.c ops.c \
       util.c tools.c codemode.c tuck.c mcp.c plugin.c
LIB_SRCS = $(filter-out main.c,$(SRCS))
LIB_OBJS = $(LIB_SRCS:.c=.o)
OBJS = main.o $(LIB_OBJS)
DEBUG_CFLAGS ?= -Wall -Wextra -Wstrict-prototypes -Wmissing-prototypes -Wformat=2 -Wundef -Wshadow -O0 -g -std=c99
SAN_CFLAGS ?= -Wall -Wextra -O1 -g -std=c99 -fsanitize=address,undefined -fno-omit-frame-pointer
COV_CFLAGS ?= -Wall -Wextra -Wstrict-prototypes -Wmissing-prototypes -Wformat=2 -Wundef -Wshadow -O0 -g -std=c99 --coverage -DSOLOUA_COVERAGE

all: $(TARGET) $(LIB)

$(LIB): $(LIB_OBJS)
	rm -f $(LIB)
	ar rcs $(LIB) $(LIB_OBJS)

$(LIB_SO): $(LIB_OBJS)
	$(CC) $(CFLAGS) $(LIB_FLAGS) $(LDFLAGS) -shared \
	  -Wl,-soname,libsoloua.so.$(LIB_MAJOR) -o $@ $(LIB_OBJS) $(ENGINE_LIBS)
	ln -sf $@ libsoloua.so.$(LIB_MAJOR)
	ln -sf $@ libsoloua.so

$(TARGET): main.o $(LIB_SO)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $(TARGET).new main.o -L. -lsoloua $(RPATH) $(CLI_LIBS)
	mv $(TARGET).new $(TARGET)

main.o: main.c libsoloua.h util.h
$(LIB_OBJS): soloua.h util.h libsoloua.h engine.h
plugin.o: soloua_plugin.h

$(LIB_OBJS): %.o: %.c
	$(CC) $(CFLAGS) $(LIB_FLAGS) $(CPPFLAGS) -c -o $@ $<

.c.o:
	$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<

test: $(TARGET) $(LIB)
	sh test.sh

# LeakSanitizer needs ptrace and fails in restricted containers; Valgrind covers leaks.
sanitize: $(SRCS) soloua.h util.h libsoloua.h soloua_plugin.h $(LIB_SO) $(LIB)
	$(CC) $(SAN_CFLAGS) $(CPPFLAGS) $(LDFLAGS) -o $(TARGET)-asan $(SRCS) $(LDLIBS)
	ASAN_OPTIONS='detect_leaks=0:abort_on_error=1:strict_string_checks=1' \
	UBSAN_OPTIONS='print_stacktrace=1:halt_on_error=1' \
	python3 tests/soloua_tests.py ./$(TARGET)-asan

coverage:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(COV_CFLAGS)" test
	python3 tests/coverage.py

debug: $(TARGET)-debug

$(TARGET)-debug: $(SRCS) soloua.h util.h libsoloua.h soloua_plugin.h $(LIB_SO) $(LIB)
	$(CC) $(DEBUG_CFLAGS) $(CPPFLAGS) $(LDFLAGS) -o $(TARGET)-debug $(SRCS) $(LDLIBS)

valgrind: debug
	python3 tests/valgrind.py ./$(TARGET)-debug

valgrind-full: debug
	python3 tests/valgrind.py --full ./$(TARGET)-debug

install: $(TARGET) $(LIB) $(LIB_SO)
	@d="$(if $(DIR),$(DIR),$(if $(BINDIR),$(BINDIR),$(PREFIX)/bin))"; \
	mkdir -p "$(DESTDIR)$$d" && install -m 0755 $(TARGET) "$(DESTDIR)$$d/$(TARGET)"
	@l="$(if $(LIBDIR),$(LIBDIR),$(PREFIX)/lib)"; \
	mkdir -p "$(DESTDIR)$$l" && install -m 0755 $(LIB_SO) "$(DESTDIR)$$l/$(LIB_SO)" && \
	ln -sf $(LIB_SO) "$(DESTDIR)$$l/libsoloua.so.$(LIB_MAJOR)" && \
	ln -sf $(LIB_SO) "$(DESTDIR)$$l/libsoloua.so" && \
	install -m 0644 $(LIB) "$(DESTDIR)$$l/$(LIB)"
	@i="$(if $(INCDIR),$(INCDIR),$(PREFIX)/include)"; \
	mkdir -p "$(DESTDIR)$$i" && install -m 0644 libsoloua.h "$(DESTDIR)$$i/libsoloua.h"

installdir:
	@printf '%s\n' "$(if $(DIR),$(DIR),$(if $(BINDIR),$(BINDIR),$(PREFIX)/bin))"

uninstall:
	@d="$(if $(DIR),$(DIR),$(if $(BINDIR),$(BINDIR),$(PREFIX)/bin))"; \
	rm -f "$(DESTDIR)$$d/$(TARGET)"
	@l="$(if $(LIBDIR),$(LIBDIR),$(PREFIX)/lib)"; \
	rm -f "$(DESTDIR)$$l/$(LIB_SO)" "$(DESTDIR)$$l/libsoloua.so.$(LIB_MAJOR)" \
	  "$(DESTDIR)$$l/libsoloua.so" "$(DESTDIR)$$l/$(LIB)"
	@i="$(if $(INCDIR),$(INCDIR),$(PREFIX)/include)"; \
	rm -f "$(DESTDIR)$$i/libsoloua.h"

clean:
	rm -f $(TARGET) $(TARGET).new $(TARGET)-debug $(TARGET)-asan $(LIB) \
	  $(LIB_SO) libsoloua.so.$(LIB_MAJOR) libsoloua.so $(OBJS) \
	  *.gcda *.gcno *.gcov *.gcov.json.gz

.PHONY: all test sanitize coverage debug valgrind valgrind-full install installdir uninstall clean
