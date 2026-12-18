#!/bin/sh
# Every po/*.po must compile with msgfmt --check. Usage: check-po.sh SOURCE_ROOT MSGFMT
set -eu
src=$1
msgfmt=$2
fail=0
for po in "$src"/po/*.po; do
  [ -e "$po" ] || { echo "no .po files under $src/po" >&2; exit 1; }
  if "$msgfmt" --check --output-file=/dev/null "$po"; then
    echo "ok: $po"
  else
    echo "FAIL: $po does not compile" >&2
    fail=1
  fi
done
exit "$fail"
