# Per-user install by default; no root needed.
#   make install            -> ~/.local
#   sudo make install PREFIX=/usr/local UNITDIR=/usr/lib/systemd/user
PREFIX  ?= $(HOME)/.local
BINDIR  ?= $(PREFIX)/bin
LIBDIR  ?= $(PREFIX)/lib/atmosphere-desktop
DATADIR ?= $(PREFIX)/share
UNITDIR ?= $(HOME)/.config/systemd/user
# GNOME Shell only reads search providers from system data directories.
GNOME_SEARCH_DIR ?= /usr/local/share/gnome-shell/search-providers
PYTHON  ?= python3
# The C port is built with Meson in BUILDDIR; see meson.build.
MESON   ?= meson
BUILDDIR ?= builddir
# libwolfram, recorded in the launcher. Leave empty when ldconfig knows it.
WOLFRAM_LIB ?= $(or $(ATMOSPHERE_WOLFRAM_LIB),$(firstword $(wildcard \
	$(HOME)/.local/lib/libwolfram.so $(HOME)/.local/lib/*/libwolfram.so \
	$(HOME)/.local/lib64/libwolfram.so /usr/local/lib/libwolfram.so /usr/local/lib64/libwolfram.so \
	$(shell pkg-config --variable=libdir wolfram 2>/dev/null)/libwolfram.so)))

APP = uk.ewancroft.AtmosphereDesktop
SUBST = sed -e 's|@BINDIR@|$(BINDIR)|g' -e 's|@LIBDIR@|$(LIBDIR)|g' -e 's|@WOLFRAM_LIB@|$(WOLFRAM_LIB)|g'

.PHONY: all check check-python check-c build-c install uninstall enable disable install-gnome-search uninstall-gnome-search

all: check

check: check-python check-c

check-python:
	$(PYTHON) -m unittest discover -s tests -t .

check-c:
	@test -d $(BUILDDIR) || $(MESON) setup $(BUILDDIR)
	$(MESON) test -C $(BUILDDIR) --print-errorlogs

# The C program that install copies. Built first so a fresh clone can be installed.
build-c:
	@test -d $(BUILDDIR) || $(MESON) setup $(BUILDDIR)
	$(MESON) compile -C $(BUILDDIR)

install: build-c
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(LIBDIR)/atmosphere_desktop $(DESTDIR)$(UNITDIR) \
		$(DESTDIR)$(DATADIR)/applications $(DESTDIR)$(DATADIR)/dbus-1/services \
		$(DESTDIR)$(DATADIR)/krunner/dbusplugins $(DESTDIR)$(DATADIR)/kio/servicemenus \
		$(DESTDIR)$(DATADIR)/nautilus/scripts $(DESTDIR)$(DATADIR)/nemo/actions
	install -m 644 atmosphere_desktop/*.py $(DESTDIR)$(LIBDIR)/atmosphere_desktop/
	install -m 755 $(BUILDDIR)/atmosphere-desktop $(DESTDIR)$(BINDIR)/atmosphere-desktop
	@# The Python launcher, for the subcommands still in Python (sync, status, post, compose, daemon).
	$(SUBST) scripts/atmosphere-desktop-python.in > $(DESTDIR)$(LIBDIR)/atmosphere-desktop-python
	chmod 755 $(DESTDIR)$(LIBDIR)/atmosphere-desktop-python
	$(SUBST) systemd/atmosphere-desktop.service.in > $(DESTDIR)$(UNITDIR)/atmosphere-desktop.service
	$(SUBST) systemd/atmosphere-desktop-daemon.service.in > $(DESTDIR)$(UNITDIR)/atmosphere-desktop-daemon.service
	install -m 644 systemd/atmosphere-desktop.timer $(DESTDIR)$(UNITDIR)/
	$(SUBST) data/$(APP).desktop.in > $(DESTDIR)$(DATADIR)/applications/$(APP).desktop
	$(SUBST) data/$(APP).Open.desktop.in > $(DESTDIR)$(DATADIR)/applications/$(APP).Open.desktop
	$(SUBST) data/$(APP).service.in > $(DESTDIR)$(DATADIR)/dbus-1/services/$(APP).service
	install -m 644 data/$(APP).krunner.desktop $(DESTDIR)$(DATADIR)/krunner/dbusplugins/$(APP).desktop
	@# File manager "Post to Bluesky" actions (Dolphin wants service menus executable).
	$(SUBST) data/$(APP).servicemenu.desktop.in > $(DESTDIR)$(DATADIR)/kio/servicemenus/$(APP).desktop
	chmod 755 $(DESTDIR)$(DATADIR)/kio/servicemenus/$(APP).desktop
	$(SUBST) data/nautilus-script.in > "$(DESTDIR)$(DATADIR)/nautilus/scripts/Post to Bluesky"
	chmod 755 "$(DESTDIR)$(DATADIR)/nautilus/scripts/Post to Bluesky"
	$(SUBST) data/post-to-bluesky.nemo_action.in > $(DESTDIR)$(DATADIR)/nemo/actions/post-to-bluesky.nemo_action
	-[ -n "$(DESTDIR)" ] || update-desktop-database -q $(DATADIR)/applications 2>/dev/null
	-[ -n "$(DESTDIR)" ] || xdg-mime default $(APP).Open.desktop x-scheme-handler/at 2>/dev/null
	@ATMOSPHERE_WOLFRAM_LIB="$(WOLFRAM_LIB)" PYTHONDONTWRITEBYTECODE=1 $(PYTHON) -c \
		'from atmosphere_desktop import wolfram; r = wolfram.unavailable_reason(); r and print("WARNING: " + r + "; atmosphere-desktop will not run until libwolfram is installed (see README, Install)")'
	@echo "Installed. Next: atmosphere-desktop set <did> && make enable"
	@echo "GNOME search needs one system file: sudo make install-gnome-search"

install-gnome-search:
	install -d $(DESTDIR)$(GNOME_SEARCH_DIR)
	install -m 644 data/$(APP).search-provider.ini $(DESTDIR)$(GNOME_SEARCH_DIR)/

uninstall-gnome-search:
	rm -f $(DESTDIR)$(GNOME_SEARCH_DIR)/$(APP).search-provider.ini

enable:
	systemctl --user daemon-reload
	systemctl --user enable --now atmosphere-desktop.timer
	systemctl --user enable atmosphere-desktop-daemon.service
	-systemctl --user restart atmosphere-desktop-daemon.service

disable:
	-systemctl --user disable --now atmosphere-desktop.timer
	-systemctl --user disable --now atmosphere-desktop-daemon.service
	-systemctl --user disable --now atproto-user-sync.timer
	-systemctl --user disable --now atproto-user-sync-daemon.service

# Leaves your config, sync state, keyring entry and current name/picture in place.
uninstall: disable
	rm -f $(DESTDIR)$(BINDIR)/atmosphere-desktop $(DESTDIR)$(BINDIR)/atproto-user-sync
	rm -rf $(DESTDIR)$(LIBDIR) $(DESTDIR)$(PREFIX)/lib/atproto-user-sync
	rm -f $(DESTDIR)$(UNITDIR)/atmosphere-desktop.service $(DESTDIR)$(UNITDIR)/atmosphere-desktop.timer \
		$(DESTDIR)$(UNITDIR)/atmosphere-desktop-daemon.service \
		$(DESTDIR)$(UNITDIR)/atproto-user-sync.service $(DESTDIR)$(UNITDIR)/atproto-user-sync.timer \
		$(DESTDIR)$(UNITDIR)/atproto-user-sync-daemon.service
	rm -f $(DESTDIR)$(DATADIR)/applications/$(APP).desktop $(DESTDIR)$(DATADIR)/applications/$(APP).Open.desktop \
		$(DESTDIR)$(DATADIR)/dbus-1/services/$(APP).service \
		$(DESTDIR)$(DATADIR)/krunner/dbusplugins/$(APP).desktop \
		$(DESTDIR)$(DATADIR)/kio/servicemenus/$(APP).desktop "$(DESTDIR)$(DATADIR)/nautilus/scripts/Post to Bluesky" \
		$(DESTDIR)$(DATADIR)/nemo/actions/post-to-bluesky.nemo_action
	-[ -n "$(DESTDIR)" ] || update-desktop-database -q $(DATADIR)/applications 2>/dev/null
	-systemctl --user daemon-reload
