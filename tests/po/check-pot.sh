#!/bin/sh
# po/atmosphere-desktop.pot must match a fresh extraction (`meson compile atmosphere-desktop-pot`).
# The POT-Creation-Date line changes on every run, so it is left out of the comparison.
# Usage: check-pot.sh SOURCE_ROOT BUILD_ROOT MESON
set -eu
src=$1
build=$2
meson=$3
pot=$src/po/atmosphere-desktop.pot
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cp "$pot" "$tmp/committed.pot"
(cd "$build" && "$meson" compile atmosphere-desktop-pot) >/dev/null
# Both sides are normalised with msgcat --no-wrap: xgettext versions wrap long msgids at
# different columns, and the content must match, not the line breaks.
norm () {
  msgcat --no-wrap -o - "$1" | grep -v '^"POT-Creation-Date:'
}
norm "$tmp/committed.pot" > "$tmp/committed"
norm "$pot" > "$tmp/fresh"
if diff -u "$tmp/committed" "$tmp/fresh"; then
  # Up to date: put the committed file back so the check leaves the tree as it found it.
  cp "$tmp/committed.pot" "$pot"
  echo "ok: $pot is up to date"
else
  echo "FAIL: $pot is out of date. Run: meson compile -C BUILDDIR atmosphere-desktop-pot, then commit it" >&2
  exit 1
fi
