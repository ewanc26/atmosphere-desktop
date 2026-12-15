# Per-user install by default; no root needed.
#   make install            -> ~/.local
#   sudo make install PREFIX=/usr/local UNITDIR=/usr/lib/systemd/user
PREFIX  ?= $(HOME)/.local
BINDIR  ?= $(PREFIX)/bin
LIBDIR  ?= $(PREFIX)/lib/atproto-user-sync
DATADIR ?= $(PREFIX)/share
UNITDIR ?= $(HOME)/.config/systemd/user
# GNOME Shell only reads search providers from system data directories.
GNOME_SEARCH_DIR ?= /usr/local/share/gnome-shell/search-providers
PYTHON  ?= python3

APP = uk.ewancroft.AtprotoUserSync
SUBST = sed -e 's|@BINDIR@|$(BINDIR)|g' -e 's|@LIBDIR@|$(LIBDIR)|g'

.PHONY: all check install uninstall enable disable install-gnome-search uninstall-gnome-search

all: check

check:
	$(PYTHON) -m unittest discover -s tests -t .

install:
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(LIBDIR)/atproto_user_sync $(DESTDIR)$(UNITDIR) \
		$(DESTDIR)$(DATADIR)/applications $(DESTDIR)$(DATADIR)/dbus-1/services \
		$(DESTDIR)$(DATADIR)/krunner/dbusplugins $(DESTDIR)$(DATADIR)/kio/servicemenus \
		$(DESTDIR)$(DATADIR)/nautilus/scripts $(DESTDIR)$(DATADIR)/nemo/actions
	install -m 644 atproto_user_sync/*.py $(DESTDIR)$(LIBDIR)/atproto_user_sync/
	$(SUBST) scripts/atproto-user-sync.in > $(DESTDIR)$(BINDIR)/atproto-user-sync
	chmod 755 $(DESTDIR)$(BINDIR)/atproto-user-sync
	$(SUBST) systemd/atproto-user-sync.service.in > $(DESTDIR)$(UNITDIR)/atproto-user-sync.service
	$(SUBST) systemd/atproto-user-sync-daemon.service.in > $(DESTDIR)$(UNITDIR)/atproto-user-sync-daemon.service
	install -m 644 systemd/atproto-user-sync.timer $(DESTDIR)$(UNITDIR)/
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
	@echo "Installed. Next: atproto-user-sync set <did> && make enable"
	@echo "GNOME search needs one system file: sudo make install-gnome-search"

install-gnome-search:
	install -d $(DESTDIR)$(GNOME_SEARCH_DIR)
	install -m 644 data/$(APP).search-provider.ini $(DESTDIR)$(GNOME_SEARCH_DIR)/

uninstall-gnome-search:
	rm -f $(DESTDIR)$(GNOME_SEARCH_DIR)/$(APP).search-provider.ini

enable:
	systemctl --user daemon-reload
	systemctl --user enable --now atproto-user-sync.timer
	systemctl --user enable atproto-user-sync-daemon.service
	-systemctl --user restart atproto-user-sync-daemon.service

disable:
	-systemctl --user disable --now atproto-user-sync.timer
	-systemctl --user disable --now atproto-user-sync-daemon.service

# Leaves your config, sync state, keyring entry and current name/picture in place.
uninstall: disable
	rm -f $(DESTDIR)$(BINDIR)/atproto-user-sync
	rm -rf $(DESTDIR)$(LIBDIR)
	rm -f $(DESTDIR)$(UNITDIR)/atproto-user-sync.service $(DESTDIR)$(UNITDIR)/atproto-user-sync.timer \
		$(DESTDIR)$(UNITDIR)/atproto-user-sync-daemon.service
	rm -f $(DESTDIR)$(DATADIR)/applications/$(APP).desktop $(DESTDIR)$(DATADIR)/applications/$(APP).Open.desktop \
		$(DESTDIR)$(DATADIR)/dbus-1/services/$(APP).service \
		$(DESTDIR)$(DATADIR)/krunner/dbusplugins/$(APP).desktop \
		$(DESTDIR)$(DATADIR)/kio/servicemenus/$(APP).desktop "$(DESTDIR)$(DATADIR)/nautilus/scripts/Post to Bluesky" \
		$(DESTDIR)$(DATADIR)/nemo/actions/post-to-bluesky.nemo_action
	-[ -n "$(DESTDIR)" ] || update-desktop-database -q $(DATADIR)/applications 2>/dev/null
	-systemctl --user daemon-reload
