# Per-user install by default; no root needed.
#   make install            -> ~/.local
#   sudo make install PREFIX=/usr/local UNITDIR=/usr/lib/systemd/user
PREFIX  ?= $(HOME)/.local
BINDIR  ?= $(PREFIX)/bin
LIBDIR  ?= $(PREFIX)/lib/atproto-user-sync
UNITDIR ?= $(HOME)/.config/systemd/user
PYTHON  ?= python3

.PHONY: all check install uninstall enable disable

all: check

check:
	$(PYTHON) -m unittest discover -s tests -t .

install:
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(LIBDIR)/atproto_user_sync $(DESTDIR)$(UNITDIR)
	install -m 644 atproto_user_sync/*.py $(DESTDIR)$(LIBDIR)/atproto_user_sync/
	sed 's|@LIBDIR@|$(LIBDIR)|' scripts/atproto-user-sync.in > $(DESTDIR)$(BINDIR)/atproto-user-sync
	chmod 755 $(DESTDIR)$(BINDIR)/atproto-user-sync
	sed 's|@BINDIR@|$(BINDIR)|' systemd/atproto-user-sync.service.in > $(DESTDIR)$(UNITDIR)/atproto-user-sync.service
	install -m 644 systemd/atproto-user-sync.timer $(DESTDIR)$(UNITDIR)/
	@echo "Installed. Next: atproto-user-sync set <handle> && make enable"

enable:
	systemctl --user daemon-reload
	systemctl --user enable --now atproto-user-sync.timer

disable:
	-systemctl --user disable --now atproto-user-sync.timer

# Leaves your config, sync state and current name/picture in place.
uninstall: disable
	rm -f $(DESTDIR)$(BINDIR)/atproto-user-sync
	rm -rf $(DESTDIR)$(LIBDIR)
	rm -f $(DESTDIR)$(UNITDIR)/atproto-user-sync.service $(DESTDIR)$(UNITDIR)/atproto-user-sync.timer
	-systemctl --user daemon-reload
