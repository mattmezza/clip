PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
MANDIR ?= $(PREFIX)/share/man
ZSHDIR ?= $(PREFIX)/share/zsh/site-functions
PKG_CONFIG ?= pkg-config
VERSION := $(shell cat VERSION)
PKGS = x11 xfixes sqlite3
BUILD ?= build

CPPFLAGS += -D_GNU_SOURCE -DCLIP_VERSION='"$(VERSION)"' $(shell $(PKG_CONFIG) --cflags $(PKGS))
CFLAGS ?= -O2
CFLAGS += -std=c11 -Wall -Wextra -Wpedantic
LDLIBS += $(shell $(PKG_CONFIG) $(if $(filter 1,$(STATIC)),--static) --libs $(PKGS))
ifeq ($(STATIC),1)
LDFLAGS += -static
endif

SRC = common config protocol store x11 daemon main
OBJ = $(SRC:%=$(BUILD)/%.o)

.PHONY: all clean install check release
all: $(BUILD)/clip

$(BUILD)/clip: $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)

$(BUILD)/%.o: src/%.c VERSION Makefile
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

-include $(OBJ:.o=.d)

install: $(BUILD)/clip
	install -d "$(DESTDIR)$(BINDIR)" "$(DESTDIR)$(MANDIR)/man1" "$(DESTDIR)$(MANDIR)/man5" \
		"$(DESTDIR)$(ZSHDIR)"
	install -m 755 $(BUILD)/clip "$(DESTDIR)$(BINDIR)/clip"
	install -m 755 tools/clip-launch "$(DESTDIR)$(BINDIR)/clip-launch"
	install -m 644 man/clip.1 "$(DESTDIR)$(MANDIR)/man1/"
	install -m 644 man/clip.ini.5 "$(DESTDIR)$(MANDIR)/man5/"
	install -m 644 completions/_clip "$(DESTDIR)$(ZSHDIR)/"

$(BUILD)/x11-fixture: tests/x11-fixture.c
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $< $(shell $(PKG_CONFIG) --libs x11)

check: $(BUILD)/clip $(BUILD)/x11-fixture
	xvfb-run -a python3 tests/integration.py $(BUILD)/clip $(BUILD)/x11-fixture

release: export name := $(name)
release:
	sh tools/release.sh

clean:
	rm -rf -- "$(BUILD)"

# Keep a combined clean/install invocation ordered even when MAKEFLAGS contains -j.
ifneq ($(filter clean,$(MAKECMDGOALS)),)
.NOTPARALLEL:
endif
