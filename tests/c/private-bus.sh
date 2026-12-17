#!/bin/sh
# Run a C test on a private session bus, so it never touches the user's session
# bus, accounts or keyring. Usage: private-bus.sh [--keyring] TEST_PROGRAM [ARGS]
#
# The test runs under dbus-run-session with the system bus address pointed at the
# same private bus, and with HOME and XDG_* in a throwaway directory. XDG_DATA_DIRS
# and XDG_CONFIG_DIRS point at throwaway directories too, so a test does not see the
# desktop files of a copy of this program installed under /usr/local. /usr/share stays
# in XDG_DATA_DIRS: GIO and gdk-pixbuf read the shared MIME database there, and image
# decoding fails without it. A package installed under /usr/share is still visible. With
# --keyring it also starts gnome-keyring-daemon on that bus, with an empty
# password, so the Secret Service has a throwaway login collection.
set -eu

if [ -z "${AM_TEST_PRIVATE_BUS_WRAPPED:-}" ]; then
  tmp=$(mktemp -d)
  trap 'rm -rf "$tmp"' EXIT
  mkdir -m 700 "$tmp/run"
  status=0
  AM_TEST_PRIVATE_BUS_WRAPPED=1 \
    HOME="$tmp/home" XDG_DATA_HOME="$tmp/data" XDG_CONFIG_HOME="$tmp/config" \
    XDG_CACHE_HOME="$tmp/cache" XDG_RUNTIME_DIR="$tmp/run" \
    XDG_DATA_DIRS="$tmp/system-data:/usr/share" XDG_CONFIG_DIRS="$tmp/system-config" \
    dbus-run-session -- "$0" "$@" || status=$?
  exit "$status"
fi

keyring=0
if [ "${1:-}" = "--keyring" ]; then
  keyring=1
  shift
fi

# GIO takes the system bus from this variable, so accounts code talks to the
# private bus, never the host's system bus.
DBUS_SYSTEM_BUS_ADDRESS="$DBUS_SESSION_BUS_ADDRESS"
export DBUS_SYSTEM_BUS_ADDRESS
AM_TEST_PRIVATE_BUS=1
export AM_TEST_PRIVATE_BUS

if [ "$keyring" -eq 1 ]; then
  # --login creates the login collection in $XDG_DATA_HOME from the password it
  # reads on stdin. --unlock does not create it. The password is random and kept
  # in the throwaway HOME's pipe only, never in argv or a file.
  head -c 24 /dev/urandom | base64 | gnome-keyring-daemon --login --components=secrets >/dev/null
  AM_TEST_PRIVATE_KEYRING=1
  export AM_TEST_PRIVATE_KEYRING
fi

exec "$@"
