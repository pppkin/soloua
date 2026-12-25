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

CFLAGS ?= -Wall -Wextra -Wstrict-prototypes -Wmissing-prototypes -Wformat=2 -Wundef -Wshadow -O2 -std=c99 -march=native
CPPFLAGS += $(PKG_CFLAGS)
LDLIBS += $(PKG_LIBS) $(PLUGIN_LIBS)

TARGET = soloua
SRCS = main.c util.c tools.c codemode.c tuck.c mcp.c plugin.c
OBJS = $(SRCS:.c=.o)
DEBUG_CFLAGS ?= -Wall -Wextra -Wstrict-prototypes -Wmissing-prototypes -Wformat=2 -Wundef -Wshadow -O0 -g -std=c99
SAN_CFLAGS ?= -Wall -Wextra -O1 -g -std=c99 -fsanitize=address,undefined -fno-omit-frame-pointer
COV_CFLAGS ?= -Wall -Wextra -Wstrict-prototypes -Wmissing-prototypes -Wformat=2 -Wundef -Wshadow -O0 -g -std=c99 --coverage -DSOLOUA_COVERAGE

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

# LeakSanitizer needs ptrace and fails in restricted containers; Valgrind covers leaks.
sanitize: $(SRCS) soloua.h soloua_plugin.h
	$(CC) $(SAN_CFLAGS) $(CPPFLAGS) $(LDFLAGS) -o $(TARGET)-asan $(SRCS) $(LDLIBS)
	ASAN_OPTIONS='detect_leaks=0:abort_on_error=1:strict_string_checks=1' \
	UBSAN_OPTIONS='print_stacktrace=1:halt_on_error=1' \
	python3 tests/soloua_tests.py ./$(TARGET)-asan

coverage:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(COV_CFLAGS)" test
	python3 tests/coverage.py

debug: $(TARGET)-debug

$(TARGET)-debug: $(SRCS) soloua.h soloua_plugin.h
	$(CC) $(DEBUG_CFLAGS) $(CPPFLAGS) $(LDFLAGS) -o $(TARGET)-debug $(SRCS) $(LDLIBS)

valgrind: debug
	python3 tests/valgrind.py ./$(TARGET)-debug

valgrind-full: debug
	python3 tests/valgrind.py --full ./$(TARGET)-debug

install: $(TARGET)
	@d="$(if $(DIR),$(DIR),$(if $(BINDIR),$(BINDIR),$(PREFIX)/bin))"; \
	mkdir -p "$(DESTDIR)$$d" && install -m 0755 $(TARGET) "$(DESTDIR)$$d/$(TARGET)"

installdir:
	@printf '%s\n' "$(if $(DIR),$(DIR),$(if $(BINDIR),$(BINDIR),$(PREFIX)/bin))"

uninstall:
	@d="$(if $(DIR),$(DIR),$(if $(BINDIR),$(BINDIR),$(PREFIX)/bin))"; \
	rm -f "$(DESTDIR)$$d/$(TARGET)"

clean:
	rm -f $(TARGET) $(TARGET).new $(TARGET)-debug $(TARGET)-asan $(OBJS) *.gcda *.gcno *.gcov *.gcov.json.gz

.PHONY: all test sanitize coverage debug valgrind valgrind-full install installdir uninstall clean
