#!/bin/sh
set -eu

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
ln -s "$PWD/Makefile" "$PWD/src" "$PWD/tests" "$work/"

# Only the archive flags tell the compiler where to find this forced include.
mkdir "$work/include"
cat >"$work/include/filemote-build-test.h" <<'EOF'
#ifndef NDEBUG
#error Command-line CPPFLAGS were lost
#endif
EOF
"$MAKE" -C "$work" build/archive.o CPPFLAGS="-DNDEBUG -include filemote-build-test.h" \
    ARCHIVE_CFLAGS="-Iinclude $ARCHIVE_CFLAGS"

# The transfer test only needs GIO, even on a machine with GTK installed.
"$MAKE" -C "$work" build/test-transfer ARCHIVE_LIBS= GLIB_COMPILE_RESOURCES=missing \
    GTK_CFLAGS="-include missing-gtk.h" GTK_LIBS=-lmissing
