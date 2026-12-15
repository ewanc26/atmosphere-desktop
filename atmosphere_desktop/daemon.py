"""The per-user background service: desktop search and notifications.

Owns uk.ewancroft.AtmosphereDesktop on the session bus. It is started by D-Bus
activation when a desktop search provider is first used, or by its systemd
user unit at login when notifications are turned on. Method calls that touch
the network run in worker threads so the bus never stalls.
"""

from __future__ import annotations

import sys
import threading

from .atproto import ProfileError, TemporaryError
from .links import DEFAULT_WEB_CLIENT, open_url, profile_url
from .search import GNOME_XML, KRUNNER_XML, Searcher, query_from, subtitle, title

BUS_NAME = "uk.ewancroft.AtmosphereDesktop"
GNOME_PATH = "/uk/ewancroft/AtmosphereDesktop/SearchProvider"
KRUNNER_PATH = "/uk/ewancroft/AtmosphereDesktop/krunner"
MIN_POLL, MAX_POLL = 60, 1800
IDLE_EXIT_SECONDS = 300  # with notifications off, quit when search has been idle this long


def log(msg: str) -> None:
    print(f"atmosphere-desktop daemon: {msg}", file=sys.stderr, flush=True)


class Daemon:
    def __init__(self, searcher: Searcher, web_client: str = DEFAULT_WEB_CLIENT,
                 notifier_factory=None, poll_seconds: int = 120):
        import gi

        gi.require_version("Gio", "2.0")
        from gi.repository import Gio, GLib

        self.Gio, self.GLib = Gio, GLib
        self.searcher, self.web_client = searcher, web_client
        self.notifier_factory, self.poll_seconds = notifier_factory, max(MIN_POLL, poll_seconds)
        self.loop = GLib.MainLoop()
        self._idle_source = None

    # -- bus ---------------------------------------------------------------

    def run(self) -> int:
        Gio = self.Gio
        self._owner = Gio.bus_own_name(Gio.BusType.SESSION, BUS_NAME, Gio.BusNameOwnerFlags.NONE,
                                       self._on_bus, None, self._on_lost)
        if self.notifier_factory:
            self.GLib.idle_add(self._start_notifications)
        else:
            self._touch()
        self.loop.run()
        return 0

    def _on_bus(self, conn, _name):
        gnome = self.Gio.DBusNodeInfo.new_for_xml(GNOME_XML()).interfaces[0]
        krunner = self.Gio.DBusNodeInfo.new_for_xml(KRUNNER_XML()).interfaces[0]
        conn.register_object(GNOME_PATH, gnome, self._gnome_call, None, None)
        conn.register_object(KRUNNER_PATH, krunner, self._krunner_call, None, None)

    def _on_lost(self, _conn, _name):
        log(f"could not own {BUS_NAME} (already running?)")
        self.loop.quit()

    def _touch(self):
        """Reset the idle timer used when only search is in use."""
        if self.notifier_factory:
            return
        if self._idle_source:
            self.GLib.source_remove(self._idle_source)
        self._idle_source = self.GLib.timeout_add_seconds(IDLE_EXIT_SECONDS, self._idle_quit)

    def _idle_quit(self):
        self.loop.quit()
        return False

    def _in_thread(self, invocation, fn):
        def work():
            try:
                invocation.return_value(fn())
            except Exception as e:  # report to the caller rather than killing the thread
                invocation.return_dbus_error("org.freedesktop.DBus.Error.Failed", str(e))
        threading.Thread(target=work, daemon=True).start()

    # -- GNOME Shell -------------------------------------------------------

    def _gnome_call(self, _conn, _sender, _path, _iface, method, params, invocation):
        GLib = self.GLib
        self._touch()
        args = params.unpack()
        if method in ("GetInitialResultSet", "GetSubsearchResultSet"):
            terms = args[-1]
            self._in_thread(invocation, lambda: GLib.Variant("(as)", (self._ids(terms),)))
        elif method == "GetResultMetas":
            metas = []
            for did in args[0]:
                a = self.searcher.cache.get(did)
                if a:
                    metas.append({"id": GLib.Variant("s", did), "name": GLib.Variant("s", title(a)),
                                  "description": GLib.Variant("s", subtitle(a))})
            invocation.return_value(GLib.Variant("(aa{sv})", (metas,)))
        elif method == "ActivateResult":
            open_url(profile_url(args[0], self.web_client))
            invocation.return_value(None)
        elif method == "LaunchSearch":
            q = query_from(args[0])
            if q:
                open_url(f"{self.web_client.rstrip('/')}/search?q={GLib.uri_escape_string(q, None, False)}")
            invocation.return_value(None)

    def _ids(self, terms) -> list[str]:
        q = query_from(terms)
        return [a["did"] for a in self.searcher.search(q)] if q else []

    # -- KRunner -----------------------------------------------------------

    def _krunner_call(self, _conn, _sender, _path, _iface, method, params, invocation):
        GLib = self.GLib
        self._touch()
        if method == "Actions":
            invocation.return_value(GLib.Variant("(a(sss))", ([],)))
        elif method == "Match":
            (query,) = params.unpack()

            def match():
                q = query_from(query)
                rows = []
                for i, a in enumerate(self.searcher.search(q) if q else []):
                    rows.append((a["did"], title(a), "im-user", 30, 0.9 - i * 0.05,
                                 {"subtext": GLib.Variant("s", subtitle(a))}))
                return GLib.Variant("(a(sssida{sv}))", (rows,))
            self._in_thread(invocation, match)
        elif method == "Run":
            did, _action = params.unpack()
            open_url(profile_url(did, self.web_client))
            invocation.return_value(None)

    # -- notifications -----------------------------------------------------

    def _start_notifications(self):
        self._backoff = self.poll_seconds
        self._poll()
        return False

    def _poll(self):
        def work():
            delay = self.poll_seconds
            try:
                n = self.notifier_factory()
                if n:
                    log(f"{n} new notification(s)")
            except TemporaryError as e:
                self._backoff = min(MAX_POLL, self._backoff * 2)
                delay = self._backoff
                log(f"will retry in {delay}s: {e}")
            except ProfileError as e:
                delay = MAX_POLL
                log(f"notifications: {e}")
            except Exception as e:  # never let the poll loop die
                delay = MAX_POLL
                log(f"notifications: unexpected {type(e).__name__}: {e}")
            else:
                self._backoff = self.poll_seconds
            self.GLib.timeout_add_seconds(delay, self._poll)
        threading.Thread(target=work, daemon=True).start()
        return False
