CC ?= cc
BUILD ?= build
VERSION := $(strip $(file <VERSION))
PREFIX ?= /usr/local
LIBDIR ?= $(PREFIX)/lib
DESTDIR ?=
DOCDIR := $(DESTDIR)$(PREFIX)/share/doc/cyllene
LICENSEDIR := $(DESTDIR)$(PREFIX)/share/licenses/cyllene
DOCS := README.md CHANGELOG.md CONTRIBUTING.md
GUIDES := docs/GUIDE.md docs/API.md docs/TESTING.md

PACKAGES := 'gio-unix-2.0 >= 2.76' 'json-glib-1.0 >= 1.10' 'libzmq >= 4.3'
CPPFLAGS += -DGLIB_VERSION_MIN_REQUIRED=GLIB_VERSION_2_76 -DGLIB_VERSION_MAX_ALLOWED=GLIB_VERSION_2_76
CPPFLAGS += -D_GNU_SOURCE -Iinclude -Isrc $(shell pkg-config --cflags $(PACKAGES))
CFLAGS ?= -O2 -g
CFLAGS += -std=c23 -fPIC -Wall -Wextra -Wpedantic -Wformat=2 -MMD -MP
LDLIBS += $(shell pkg-config --libs $(PACKAGES))
ifneq ($(SANITIZE),)
CFLAGS += -fsanitize=$(SANITIZE) -fno-omit-frame-pointer
LDFLAGS += -fsanitize=$(SANITIZE)
endif

ENGINE := $(addprefix $(BUILD)/,spec.o process.o wire.o kernel.o editor.o history.o input.o comm.o session.o)
SONAME := libcyllene.so.0
LIB := $(BUILD)/libcyllene.so
CLI := $(BUILD)/cyllene
INSTALL_CLI := $(BUILD)/cyllene-install
PC := $(BUILD)/cyllene.pc
CLI_RUNPATH ?= -Wl,-rpath,'$$ORIGIN'
TEST := $(BUILD)/test-engine

.PHONY: all install uninstall check drivers probe live live-comm live-n7 live-python-isolated load sanitize clean
all: $(CLI) $(INSTALL_CLI) $(PC) compile_flags.txt

$(BUILD)/cli.o $(BUILD)/test-engine.o compile_flags.txt: private CPPFLAGS += -DCYLLENE_VERSION='"$(VERSION)"'
$(BUILD)/cli.o $(BUILD)/test-engine.o compile_flags.txt: VERSION

# Let clangd see the same include paths and C dialect as the compiler.
compile_flags.txt: Makefile
	@printf '%s\n' $(CPPFLAGS) $(filter -std=%,$(CFLAGS)) > $@

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: src/%.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BUILD)/$(SONAME): $(ENGINE) src/cyllene.map
	$(CC) $(LDFLAGS) -shared -Wl,-soname,$(SONAME),-z,defs,--version-script=src/cyllene.map -o $@ $(ENGINE) $(LDLIBS)

$(LIB): $(BUILD)/$(SONAME)
	ln -sf $(SONAME) $@

# Never install the build-tree executable with its $ORIGIN search path.
$(INSTALL_CLI): private override CLI_RUNPATH :=
$(CLI) $(INSTALL_CLI): $(BUILD)/cli.o $(LIB)
	$(CC) $(LDFLAGS) -o $@ $< -L$(BUILD) -lcyllene $(CLI_RUNPATH) $(LDLIBS)

# The install layout can change between invocations without a clean build.
.PHONY: $(PC)
$(PC): cyllene.pc.in VERSION | $(BUILD)
	sed -e 's|@PREFIX@|$(PREFIX)|g' -e 's|@LIBDIR@|$(LIBDIR)|g' \
	    -e 's|@VERSION@|$(VERSION)|g' $< > $@

install: $(INSTALL_CLI) $(PC)
	install -Dm755 $(BUILD)/$(SONAME) "$(DESTDIR)$(LIBDIR)/$(SONAME)"
	ln -sfn $(SONAME) "$(DESTDIR)$(LIBDIR)/libcyllene.so"
	install -Dm755 $(INSTALL_CLI) "$(DESTDIR)$(PREFIX)/bin/cyllene"
	install -Dm644 include/cyllene/cyllene.h "$(DESTDIR)$(PREFIX)/include/cyllene/cyllene.h"
	install -Dm644 $(PC) "$(DESTDIR)$(LIBDIR)/pkgconfig/cyllene.pc"
	install -Dm644 -t "$(DOCDIR)" $(DOCS)
	install -Dm644 -t "$(DOCDIR)/docs" $(GUIDES)
	install -Dm644 -t "$(DOCDIR)/packaging" packaging/README.md
	install -Dm644 -t "$(LICENSEDIR)" LICENSE docs/GPL-3.0.txt
	ln -sfn ../../licenses/cyllene/LICENSE "$(DOCDIR)/LICENSE"
	ln -sfn ../../../licenses/cyllene/GPL-3.0.txt "$(DOCDIR)/docs/GPL-3.0.txt"

uninstall:
	$(RM) "$(DESTDIR)$(PREFIX)/bin/cyllene" "$(DESTDIR)$(PREFIX)/include/cyllene/cyllene.h" \
	      "$(DESTDIR)$(LIBDIR)/$(SONAME)" "$(DESTDIR)$(LIBDIR)/libcyllene.so" \
	      "$(DESTDIR)$(LIBDIR)/pkgconfig/cyllene.pc" \
	      "$(LICENSEDIR)/LICENSE" "$(LICENSEDIR)/GPL-3.0.txt" \
	      $(addprefix "$(DOCDIR)/",$(DOCS) $(GUIDES) packaging/README.md LICENSE docs/GPL-3.0.txt)
	rmdir "$(DESTDIR)$(PREFIX)/include/cyllene" "$(DOCDIR)/packaging" "$(DOCDIR)/docs" "$(DOCDIR)" \
	      "$(LICENSEDIR)" 2>/dev/null || :

$(BUILD)/test-engine.o: tests/test-engine.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BUILD)/synthetic-kernel: tests/synthetic-kernel.c $(BUILD)/wire.o
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(TEST): $(BUILD)/test-engine.o $(ENGINE) | $(BUILD)/synthetic-kernel $(CLI)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

check: $(TEST) $(CLI)
	$(TEST)

LIVE_TESTS := $(addprefix $(BUILD)/test-,live editor-live comm-live n7-live load)
$(LIVE_TESTS): $(BUILD)/test-%: tests/test-%.c $(LIB) include/cyllene/cyllene.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< -L$(BUILD) -lcyllene $(CLI_RUNPATH) $(LDLIBS)

DRIVERS := $(addprefix $(BUILD)/,live load n7-live probe)
DRIVER_OBJECTS := $(addsuffix .o,$(DRIVERS)) $(BUILD)/cell.o $(BUILD)/driver.o
$(DRIVER_OBJECTS): $(BUILD)/%.o: tests/%.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BUILD)/load.o: private CPPFLAGS += $(shell pkg-config --cflags sqlite3)
$(BUILD)/load: private LDLIBS += $(shell pkg-config --libs sqlite3)
$(BUILD)/live $(BUILD)/probe: $(BUILD)/cell.o
$(DRIVERS): $(BUILD)/%: $(BUILD)/%.o $(BUILD)/driver.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# Build only. No live kernel starts without a separate explicit invocation.
drivers: $(DRIVERS) $(LIVE_TESTS) $(CLI)
probe: $(BUILD)/probe $(CLI)

SUITE ?= python
LIVE_API := $(if $(filter python all,$(SUITE)),$(BUILD)/test-live)
LIVE_EDITOR := $(if $(filter python all wolfram,$(SUITE)),$(BUILD)/test-editor-live)
live: $(BUILD)/live $(CLI) $(LIVE_API) $(LIVE_EDITOR)
	$< $(CLI) $(SUITE) $(if $(TRANSPORT),--transport $(TRANSPORT)) \
		$(if $(LIVE_API),--api $(LIVE_API)) $(if $(LIVE_EDITOR),--editor $(LIVE_EDITOR))

live-comm: $(BUILD)/live $(CLI) $(BUILD)/test-comm-live
	$< $(CLI) $(SUITE) $(if $(TRANSPORT),--transport $(TRANSPORT)) --comm $(BUILD)/test-comm-live

live-n7: $(BUILD)/n7-live $(BUILD)/test-n7-live
	$< --live-python3 $(BUILD)/test-n7-live

live-python-isolated: $(BUILD)/n7-live $(BUILD)/live $(CLI) $(BUILD)/test-live $(BUILD)/test-editor-live $(BUILD)/test-comm-live
	$< --regression $(or $(TRANSPORT),tcp) $(CLI) $(BUILD)/test-live $(BUILD)/test-editor-live $(BUILD)/test-comm-live

load: $(BUILD)/load $(BUILD)/test-load
	$< $(BUILD)/test-load $(if $(TRANSPORT),--transport $(TRANSPORT))

sanitize:
	$(MAKE) BUILD=build/sanitize SANITIZE=address,undefined check

clean:
	rm -rf build compile_flags.txt

-include $(ENGINE:.o=.d) $(BUILD)/cli.d $(BUILD)/test-engine.d $(DRIVER_OBJECTS:.o=.d)

DIST_NAME := cyllene
include packaging/release.mk
