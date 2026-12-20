#!/bin/sh
# Synthetic relink verification only; these development tools are not runtime requirements.
set -eu
umask 077
export PYTHONDONTWRITEBYTECODE=1
root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
executable=$1
work=$(mktemp -d "${TMPDIR:-/tmp}/portable-relink.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
cp -R "$root/relink" "$work/relink"
sh "$work/relink/relink.sh"
export SESHPEEK_SOURCE_DIR="$root/source/application"
export PYTHONPATH="$root/source/verification${PYTHONPATH:+:$PYTHONPATH}"
cxx=${CXX:-c++}
"$cxx" -std=c++17 -D_GNU_SOURCE -O2 -I "$root/source/application/tests" \
  "$root/source/application/tests/test_cli.cpp" \
  $(pkg-config --cflags --libs sqlite3 liblz4 jansson openssl) -pthread -lutil \
  -o "$work/test-integration"
"$work/test-integration" "$work/relink/$executable"
library=$(find "$work/relink/inputs" -name libglib-2.0.a)
test -n "$library"
member=$(nm -A "$library" | sed -n 's/.*:\([^:]*\):[0-9a-f]* T g_get_monotonic_time$/\1/p')
test -n "$member"
mkdir "$work/modify"
cd "$work/modify"
ar x "$library" "$member"
objcopy --redefine-sym g_get_monotonic_time=modified_glib_original_time "$member"
printf '%s\n' 'extern long modified_glib_original_time(void);' \
  'long g_get_monotonic_time(void) { return modified_glib_original_time(); }' > modified.c
"${CC:-cc}" -O2 -fno-stack-protector -ffreestanding -c modified.c -o modified.o
ar r "$library" "$member" modified.o
sh "$work/relink/relink.sh"
nm "$work/relink/$executable" | grep ' T modified_glib_original_time$'
"$work/test-integration" "$work/relink/$executable"
echo 'Pristine and modified GLib archive relinks: PASS'
