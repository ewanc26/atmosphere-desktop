"""Show new AT Protocol notifications as desktop notifications.

Notifications are read with app.bsky.notification.listNotifications (through
the PDS's AppView proxy) and shown with org.freedesktop.Notifications, which
every mainstream desktop implements. Nothing is marked as read on the
account: the desktop only ever reads.

A cursor in the state directory (the newest indexedAt already shown) means
restarts never repeat a notification. The first run only sets the cursor, so
signing in does not flood the screen with old notifications.
"""

from __future__ import annotations

import html
import json
from dataclasses import dataclass
from pathlib import Path

from .links import DEFAULT_WEB_CLIENT, profile_url, web_url

MAX_INDIVIDUAL = 4
EPOCH = "1970-01-01T00:00:00.000Z"  # more new notifications than this are shown as one summary

REASONS = {
    "like": "liked your post",
    "repost": "reposted your post",
    "follow": "followed you",
    "mention": "mentioned you",
    "reply": "replied to you",
    "quote": "quoted your post",
    "starterpack-joined": "joined via your starter pack",
    "like-via-repost": "liked your repost",
    "repost-via-repost": "reposted your repost",
    "verified": "verified your account",
    "unverified": "removed your verification",
    "subscribed-post": "posted",
}


@dataclass(frozen=True)
class Item:
    summary: str
    body: str
    url: str | None
    indexed_at: str
    icon_url: str | None = None


def describe(n: dict, web_client: str = DEFAULT_WEB_CLIENT) -> Item | None:
    author = n.get("author") if isinstance(n.get("author"), dict) else {}
    handle = author.get("handle") if isinstance(author.get("handle"), str) else None
    name = author.get("displayName") if isinstance(author.get("displayName"), str) else None
    who = (name or "").strip() or (f"@{handle}" if handle else "Someone")
    reason = n.get("reason")
    indexed = n.get("indexedAt")
    if not isinstance(reason, str) or not isinstance(indexed, str):
        return None
    record = n.get("record") if isinstance(n.get("record"), dict) else {}
    text = record.get("text") if isinstance(record.get("text"), str) else ""
    body = text if reason in ("mention", "reply", "quote", "subscribed-post") else ""
    target = n.get("uri") if reason in ("mention", "reply", "quote", "subscribed-post") else n.get("reasonSubject")
    url = None
    try:
        if reason in ("follow", "verified", "unverified", "starterpack-joined") and isinstance(author.get("did"), str):
            url = profile_url(author["did"], web_client)
        elif isinstance(target, str):
            url = web_url(target, web_client)
    except ValueError:
        url = None
    avatar = author.get("avatar") if isinstance(author.get("avatar"), str) else None
    return Item(summary=f"{who} {REASONS.get(reason, reason)}", body=body[:300], url=url,
                indexed_at=indexed, icon_url=avatar if avatar and avatar.startswith("https://") else None)


def new_items(notifications: list, cursor: str | None, web_client: str = DEFAULT_WEB_CLIENT) -> list[Item]:
    """Notifications newer than the cursor, oldest first.

    isRead is not used: AppViews derive it from a seenAt that some report as
    simply the newest notification, which would hide everything older. The
    cursor alone decides what is new."""
    items = []
    for n in notifications:
        if not isinstance(n, dict):
            continue
        item = describe(n, web_client)
        if item and (cursor is None or item.indexed_at > cursor):
            items.append(item)
    return sorted(items, key=lambda i: i.indexed_at)


def newest(notifications: list) -> str | None:
    stamps = [n["indexedAt"] for n in notifications
              if isinstance(n, dict) and isinstance(n.get("indexedAt"), str)]
    return max(stamps) if stamps else None


class Cursor:
    def __init__(self, path: Path):
        self.path = path

    def load(self) -> str | None:
        try:
            value = json.loads(self.path.read_text()).get("notified_until")
            return value if isinstance(value, str) else None
        except (OSError, ValueError, AttributeError):
            return None

    def save(self, value: str) -> None:
        from .sync import atomic_write

        atomic_write(self.path, json.dumps({"notified_until": value}).encode(), 0o600)


def poll(session, cursor: Cursor, show, web_client: str = DEFAULT_WEB_CLIENT) -> int:
    """Fetch, show anything new through show(Item), advance the cursor. Returns how many were new."""
    res = session.call("app.bsky.notification.listNotifications", {"limit": 50}, appview=True)
    notes = res.get("notifications") if isinstance(res.get("notifications"), list) else []
    last = cursor.load()
    top = newest(notes)
    if last is None:
        # First run: start from the newest existing notification. An account
        # with none yet starts from the beginning, not the local clock, so its
        # first real notifications are shown even if this clock runs fast.
        cursor.save(top or EPOCH)
        return 0
    items = new_items(notes, last, web_client)
    if len(items) > MAX_INDIVIDUAL:
        show(Item(summary=f"{len(items)} new notifications", body=", ".join(
            dict.fromkeys(i.summary for i in items[-3:])) + "…", url=f"{web_client.rstrip('/')}/notifications",
            indexed_at=items[-1].indexed_at))
    else:
        for item in items:
            show(item)
            # Advance as each one is shown, so a notification server that fails
            # part-way through never causes the earlier ones to repeat.
            cursor.save(item.indexed_at)
    if top and top > last:
        cursor.save(top)
    return len(items)


class DesktopNotifier:
    """org.freedesktop.Notifications client. Clicking a notification opens its link.

    Actions need a running GLib main loop (the daemon); without one, the
    notification still shows but clicking does nothing.
    """

    BUS, PATH, IFACE = "org.freedesktop.Notifications", "/org/freedesktop/Notifications", "org.freedesktop.Notifications"

    def __init__(self, open_url, app_name: str = "AT Protocol"):
        import gi

        gi.require_version("Gio", "2.0")
        from gi.repository import Gio, GLib

        self._Gio, self._GLib = Gio, GLib
        self._bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        self._open, self._app = open_url, app_name
        self._urls: dict[int, str] = {}
        self._markup = "body-markup" in self._capabilities()
        self._bus.signal_subscribe(self.BUS, self.IFACE, "ActionInvoked", self.PATH, None,
                                   Gio.DBusSignalFlags.NONE, self._on_action)
        self._bus.signal_subscribe(self.BUS, self.IFACE, "NotificationClosed", self.PATH, None,
                                   Gio.DBusSignalFlags.NONE, self._on_closed)

    def _capabilities(self) -> list[str]:
        try:
            (caps,) = self._bus.call_sync(self.BUS, self.PATH, self.IFACE, "GetCapabilities", None,
                                          self._GLib.VariantType("(as)"), 0, 5000, None).unpack()
            return caps
        except self._GLib.Error:
            return []

    def __call__(self, item: Item) -> None:
        GLib = self._GLib
        body = html.escape(item.body, quote=False) if self._markup else item.body
        actions = ["default", "Open"] if item.url else []
        hints = {"desktop-entry": GLib.Variant("s", "uk.ewancroft.AtmosphereDesktop"),
                 "category": GLib.Variant("s", "im.received")}
        (nid,) = self._bus.call_sync(
            self.BUS, self.PATH, self.IFACE, "Notify",
            GLib.Variant("(susssasa{sv}i)", (self._app, 0, "", item.summary, body, actions, hints, -1)),
            GLib.VariantType("(u)"), 0, 10000, None).unpack()
        if item.url:
            self._urls[nid] = item.url

    def _on_action(self, _conn, _sender, _path, _iface, _signal, params):
        nid, action = params.unpack()
        url = self._urls.pop(nid, None)
        if url and action == "default":
            self._open(url)

    def _on_closed(self, _conn, _sender, _path, _iface, _signal, params):
        nid, _reason = params.unpack()
        self._urls.pop(nid, None)
