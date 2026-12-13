CC ?= cc
PKG_CONFIG ?= pkg-config
GLIB_COMPILE_RESOURCES ?= glib-compile-resources
CFLAGS ?= -std=c11 -O2 -Wall -Wextra
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
DATADIR ?= $(PREFIX)/share
DESTDIR ?=
BUILD_DIR := build
BINARY := filemote
APP_ID := io.github.filemote.Filemote

# Cache each pkg-config query on first use so standalone tests only probe their own dependencies.
pkg_flags = $(eval $(1) := $$(shell $$(PKG_CONFIG) $(2) 2>/dev/null))$($(1))
GIO_CFLAGS = $(call pkg_flags,GIO_CFLAGS,--cflags gio-unix-2.0)
GIO_LIBS = $(call pkg_flags,GIO_LIBS,--libs gio-unix-2.0)
GTK_CFLAGS = $(call pkg_flags,GTK_CFLAGS,--cflags gtk4 gio-unix-2.0)
GTK_LIBS = $(call pkg_flags,GTK_LIBS,--libs gtk4 gio-unix-2.0)
ARCHIVE_CFLAGS ?= $(call pkg_flags,ARCHIVE_CFLAGS,--cflags libarchive zlib)
ARCHIVE_LIBS ?= $(call pkg_flags,ARCHIVE_LIBS,--libs libarchive zlib)

TRANSFER_OBJECTS := $(BUILD_DIR)/transfer.o $(BUILD_DIR)/uri.o
ARCHIVE_OBJECTS := $(BUILD_DIR)/archive.o $(TRANSFER_OBJECTS)
FILE_OBJECTS := $(BUILD_DIR)/files.o $(ARCHIVE_OBJECTS)
GIO_OBJECTS := $(TRANSFER_OBJECTS) $(BUILD_DIR)/device-format.o
GTK_OBJECTS := $(addprefix $(BUILD_DIR)/,main.o inspector.o places.o widgets.o tab-strip.o pane.o \
               drag.o columns.o session.o settings.o files.o actions.o)
OBJECTS := $(GTK_OBJECTS) $(GIO_OBJECTS) $(BUILD_DIR)/archive.o $(BUILD_DIR)/resources.o

all: $(BINARY)

check-gio:
	@$(PKG_CONFIG) --exists gio-unix-2.0 || { echo 'Install the GLib development packages with GIO Unix support.' >&2; exit 1; }

check-gtk:
	@$(PKG_CONFIG) --exists 'gtk4 >= 4.12' gio-unix-2.0 || { echo 'Install the GTK 4.12 or newer and GLib development packages.' >&2; exit 1; }

check-archive:
	@test -n "$(ARCHIVE_LIBS)" || { echo 'Install the libarchive and zlib development packages.' >&2; exit 1; }

check-resources:
	@command -v $(GLIB_COMPILE_RESOURCES) >/dev/null || { echo 'Install glib-compile-resources from the GLib development tools.' >&2; exit 1; }

check-deps: check-gio check-gtk check-archive check-resources

$(BINARY): $(OBJECTS)
	$(CC) $(LDFLAGS) -o $@ $^ $(GTK_LIBS) $(ARCHIVE_LIBS) $(LDLIBS)

$(GTK_OBJECTS): | check-gtk
$(GTK_OBJECTS): private DEP_CFLAGS = $(GTK_CFLAGS)
$(GIO_OBJECTS) $(BUILD_DIR)/resources.o: | check-gio
$(GIO_OBJECTS) $(BUILD_DIR)/resources.o: private DEP_CFLAGS = $(GIO_CFLAGS)
$(BUILD_DIR)/archive.o: | check-gio check-archive
$(BUILD_DIR)/archive.o: private DEP_CFLAGS = $(GIO_CFLAGS) $(ARCHIVE_CFLAGS)

$(BUILD_DIR)/%.o: src/%.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DEP_CFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR)/resources.c: data/resources.xml data/style.css data/$(APP_ID).svg | check-resources
	@mkdir -p $(BUILD_DIR)
	$(GLIB_COMPILE_RESOURCES) --sourcedir=data --generate-source --target=$@ $<

$(BUILD_DIR)/resources.o: $(BUILD_DIR)/resources.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DEP_CFLAGS) -MMD -MP -c $< -o $@

-include $(OBJECTS:.o=.d)

run: $(BINARY)
	./$(BINARY)

$(BUILD_DIR)/test-transfer: tests/test-transfer.c $(TRANSFER_OBJECTS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(GIO_CFLAGS) -Isrc $(LDFLAGS) -Wl,--wrap=fsync -Wl,--wrap=renameat2 -Wl,--wrap=fchmod -Wl,--wrap=linkat \
		-Wl,--wrap=statx -Wl,--wrap=ioctl -Wl,--wrap=write -Wl,--wrap=close -Wl,--wrap=g_file_delete -o $@ $^ $(GIO_LIBS) $(LDLIBS)

$(BUILD_DIR)/test-archive: tests/test-archive.c $(ARCHIVE_OBJECTS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(GIO_CFLAGS) $(ARCHIVE_CFLAGS) -Isrc $(LDFLAGS) -Wl,--wrap=fstatvfs -o $@ $^ $(GIO_LIBS) $(ARCHIVE_LIBS) $(LDLIBS)

$(BUILD_DIR)/test-files: tests/test-files.c $(FILE_OBJECTS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(GTK_CFLAGS) -Isrc $(LDFLAGS) -Wl,--wrap=g_file_trash -Wl,--wrap=renameat2 \
		-Wl,--wrap=g_file_enumerator_next_file -Wl,--wrap=g_file_build_attribute_list_for_copy \
		-o $@ $^ $(GTK_LIBS) $(ARCHIVE_LIBS) $(LDLIBS)

$(BUILD_DIR)/test-settings: tests/test-settings.c $(BUILD_DIR)/settings.o $(BUILD_DIR)/session.o $(BUILD_DIR)/columns.o $(FILE_OBJECTS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(GTK_CFLAGS) -Isrc $(LDFLAGS) -o $@ $^ $(GTK_LIBS) $(ARCHIVE_LIBS) $(LDLIBS)

$(BUILD_DIR)/test-columns: tests/test-columns.c $(BUILD_DIR)/columns.o $(FILE_OBJECTS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(GTK_CFLAGS) -Isrc $(LDFLAGS) -o $@ $^ $(GTK_LIBS) $(ARCHIVE_LIBS) $(LDLIBS)

$(BUILD_DIR)/test-device-format: tests/test-device-format.c $(BUILD_DIR)/device-format.o
	$(CC) $(CPPFLAGS) $(CFLAGS) $(GIO_CFLAGS) -Isrc $(LDFLAGS) -Wl,--wrap=stat -Wl,--wrap=realpath \
		-Wl,--wrap=g_bus_get_sync -Wl,--wrap=g_dbus_connection_call_sync -o $@ $^ $(GIO_LIBS) $(LDLIBS)

check-build:
	@MAKE="$(MAKE)" ARCHIVE_CFLAGS="$(ARCHIVE_CFLAGS)" sh tests/test-build.sh

check: $(addprefix $(BUILD_DIR)/test-,transfer archive files settings device-format columns)
	FILEMOTE_TEST_DEST_ROOT="$(abspath $(BUILD_DIR))" ./$(BUILD_DIR)/test-transfer
	./$(BUILD_DIR)/test-archive
	./$(BUILD_DIR)/test-files
	./$(BUILD_DIR)/test-settings
	./$(BUILD_DIR)/test-device-format
	./$(BUILD_DIR)/test-columns

$(BUILD_DIR)/test-navigation: tests/test-navigation.c $(OBJECTS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(GTK_CFLAGS) -Isrc $(LDFLAGS) -Wl,--wrap=main -Wl,--wrap=fm_pane_new -Wl,--wrap=g_volume_monitor_get_volumes \
		-Wl,--wrap=fm_actions_transfer -Wl,--wrap=fm_actions_paste -Wl,--wrap=fm_archive_extract -Wl,--wrap=g_utf8_casefold \
		-Wl,--wrap=g_task_run_in_thread -Wl,--wrap=gdk_clipboard_read_async -Wl,--wrap=gdk_clipboard_read_finish \
		-o $@ $^ $(GTK_LIBS) $(ARCHIVE_LIBS) $(LDLIBS)

$(BUILD_DIR)/test-actions: tests/test-actions.c $(BUILD_DIR)/actions.o $(FILE_OBJECTS) $(BUILD_DIR)/device-format.o
	$(CC) $(CPPFLAGS) $(CFLAGS) $(GTK_CFLAGS) -Isrc $(LDFLAGS) -Wl,--wrap=gdk_clipboard_get_content \
		-Wl,--wrap=gdk_clipboard_set_content -Wl,--wrap=fm_transfer_file -o $@ $^ $(GTK_LIBS) $(ARCHIVE_LIBS) $(LDLIBS)

$(BUILD_DIR)/test-widgets: tests/test-widgets.c $(BUILD_DIR)/drag.o $(BUILD_DIR)/columns.o $(FILE_OBJECTS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(GTK_CFLAGS) -Isrc $(LDFLAGS) -Wl,--wrap=gtk_drop_target_get_current_drop \
		-Wl,--wrap=gdk_drop_get_actions -Wl,--wrap=gdk_drop_get_drag -Wl,--wrap=gdk_drag_get_content \
		-Wl,--wrap=gdk_drop_get_device -Wl,--wrap=gdk_drop_get_surface -Wl,--wrap=gdk_surface_get_device_position \
		-o $@ $^ $(GTK_LIBS) $(ARCHIVE_LIBS) $(LDLIBS)

# Isolated GTK tests still need the system SVG loader on Glycin-based desktops.
check-ui: export GLYCIN_DATA_DIR ?= /usr/share
check-ui: $(addprefix $(BUILD_DIR)/test-,navigation actions widgets)
	GTK_A11Y=none GIO_USE_VFS=local ./$(BUILD_DIR)/test-navigation
	GTK_A11Y=none GIO_USE_VFS=local ./$(BUILD_DIR)/test-actions
	GTK_A11Y=none GIO_USE_VFS=local ./$(BUILD_DIR)/test-widgets

# Keep instrumented and release objects separate, including generated resources.
PROFILE_GOALS := all check $(if $(filter 1,$(CHECK_UI)),check-ui)
check-strict:
	$(MAKE) BUILD_DIR=build/strict BINARY=build/strict/filemote CFLAGS="$(CFLAGS) -Werror" $(PROFILE_GOALS)

check-sanitize:
	GIO_USE_VFS=local UBSAN_OPTIONS=halt_on_error=1 ASAN_OPTIONS=detect_leaks=$(if $(filter 1,$(CHECK_UI)),0,1) \
		$(MAKE) BUILD_DIR=build/sanitize BINARY=build/sanitize/filemote \
		CFLAGS="$(CFLAGS) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" \
		LDFLAGS="$(LDFLAGS) -fsanitize=address,undefined" $(PROFILE_GOALS)

coverage:
	$(RM) build/coverage/*.gcda
	$(MAKE) BUILD_DIR=build/coverage BINARY=build/coverage/filemote CC=gcc \
		CFLAGS="$(CFLAGS) -O0 -g --coverage -fprofile-update=atomic" LDFLAGS="$(LDFLAGS) --coverage" $(PROFILE_GOALS)
	gcov -b -r -n build/coverage/*.gcda

install: $(BINARY)
	install -Dm755 $(BINARY) "$(DESTDIR)$(BINDIR)/filemote"
	install -Dm644 data/$(APP_ID).desktop "$(DESTDIR)$(DATADIR)/applications/$(APP_ID).desktop"
	install -Dm644 data/$(APP_ID).svg "$(DESTDIR)$(DATADIR)/icons/hicolor/scalable/apps/$(APP_ID).svg"

clean:
	rm -rf build filemote

.PHONY: all check-gio check-gtk check-archive check-resources check-deps run check-build check check-ui check-strict check-sanitize coverage install clean
