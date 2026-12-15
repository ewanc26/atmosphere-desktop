"""Show new AT Protocol notifications as desktop notifications.

Notifications are read with app.bsky.notification.listNotifications (through
the PDS's AppView proxy) and shown with org.freedesktop.Notifications, which
every mainstream desktop implements. Nothing is marked as read on the
account: the desktop only ever reads.

A cursor in the state directory (the newest indexedAt already dealt with)
means restarts never repeat a notification. The first run only sets the cursor,
so signing in does not flood the screen with old notifications.

During Do Not Disturb or quiet hours new notifications are held in the same
state file and released as one summary afterwards, or dropped if the user
prefers. Either way this is local: the server never learns of it.
"""

from __future__ import annotations

import html
import json
import subprocess
from dataclasses import asdict, dataclass
from datetime import datetime, time as dtime
from pathlib import Path

from .links import DEFAULT_WEB_CLIENT, profile_url, web_url

MAX_INDIVIDUAL = 4  # more new notifications than this are shown as one summary
EPOCH = "1970-01-01T00:00:00.000Z"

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

# User-facing notification type names (config keys) and the reasons they cover.
TYPE_REASONS = {
    "replies": {"reply"},
    "mentions": {"mention"},
    "quotes": {"quote"},
    "likes": {"like", "like-via-repost"},
    "reposts": {"repost", "repost-via-repost"},
    "follows": {"follow", "starterpack-joined"},
    "posts": {"subscribed-post"},
    "verification": {"verified", "unverified"},
}

# Aimed at you, so shown with normal urgency; everything else is low.
NORMAL_URGENCY_REASONS = {"mention", "reply", "quote"}


@dataclass(frozen=True)
class Item:
    summary: str
    body: str
    url: str | None
    indexed_at: str
    reason: str = ""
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
                indexed_at=indexed, reason=reason,
                icon_url=avatar if avatar and avatar.startswith("https://") else None)


def new_items(notifications: list, cursor: str | None, web_client: str = DEFAULT_WEB_CLIENT,
              muted: frozenset[str] = frozenset()) -> list[Item]:
    """Notifications newer than the cursor, oldest first.

    isRead is not used: AppViews derive it from a seenAt that some report as
    simply the newest notification, which would hide everything older. The
    cursor alone decides what is new."""
    items = []
    for n in notifications:
        if not isinstance(n, dict):
            continue
        item = describe(n, web_client)
        if item and item.reason not in muted and (cursor is None or item.indexed_at > cursor):
            items.append(item)
    return sorted(items, key=lambda i: i.indexed_at)


def newest(notifications: list) -> str | None:
    stamps = [n["indexedAt"] for n in notifications
              if isinstance(n, dict) and isinstance(n.get("indexedAt"), str)]
    return max(stamps) if stamps else None


class Cursor:
    """The state file: how far we have got, and what is waiting to be shown."""

    def __init__(self, path: Path):
        self.path = path

    def _read(self) -> dict:
        try:
            data = json.loads(self.path.read_text())
        except (OSError, ValueError):
            return {}
        return data if isinstance(data, dict) else {}

    def _write(self, data: dict) -> None:
        from .sync import atomic_write

        atomic_write(self.path, json.dumps(data).encode(), 0o600)

    def load(self) -> str | None:
        value = self._read().get("notified_until")
        return value if isinstance(value, str) else None

    def save(self, value: str, held: tuple[int, list[Item]] | None = None) -> None:
        """Move the cursor. `held` (count, latest items) replaces what is
        waiting in the same write; (0, []) forgets it."""
        data = self._read()
        data["notified_until"] = value
        if held is not None:
            count, items = held
            data.pop("held", None)
            if count:
                data["held"] = {"count": count, "items": [asdict(i) for i in items]}
        self._write(data)

    def load_held(self) -> tuple[int, list[Item]]:
        """How many notifications are waiting, and the latest few of them."""
        held = self._read().get("held")
        if not isinstance(held, dict):
            return 0, []
        try:
            items = [Item(**i) for i in held["items"]]
            return (max(int(held["count"]), len(items)), items) if items else (0, [])
        except (KeyError, TypeError, ValueError):
            return 0, []

    def clear_held(self) -> None:
        data = self._read()
        if data.pop("held", None) is not None:
            self._write(data)


def summary_item(items: list[Item], web_client: str = DEFAULT_WEB_CLIENT,
                 count: int | None = None, reason: str = "") -> Item:
    """One notification standing for several. `count` may exceed len(items)."""
    count = len(items) if count is None else count
    return Item(summary=f"{count} new notifications",
                body=", ".join(dict.fromkeys(i.summary for i in items[-3:])) + "…",
                url=f"{web_client.rstrip('/')}/notifications",
                indexed_at=items[-1].indexed_at, reason=reason)


def urgency_for(reason: str) -> int:
    """freedesktop urgency: 0 low, 1 normal."""
    return 1 if reason in NORMAL_URGENCY_REASONS else 0


def muted_reasons(cfg: dict) -> frozenset[str]:
    """Notification reasons the user turned off. Only a JSON false turns a type
    off, and reasons this version does not know are always shown."""
    types = cfg.get("notification_types")
    if not isinstance(types, dict):
        return frozenset()
    return frozenset(r for name, reasons in TYPE_REASONS.items() if types.get(name) is False for r in reasons)


def _parse_hhmm(value) -> dtime | None:
    if not isinstance(value, str):
        return None
    try:
        hour, minute = value.split(":")
        return dtime(int(hour), int(minute))
    except ValueError:
        return None


def quiet_hours(cfg: dict) -> tuple[dtime, dtime] | None:
    """The configured (start, end), or None when off or unusable."""
    qh = cfg.get("quiet_hours")
    if not isinstance(qh, dict) or qh.get("enabled") is False:
        return None
    start, end = _parse_hhmm(qh.get("start")), _parse_hhmm(qh.get("end"))
    if start is None or end is None or start == end:
        return None
    return start, end


def in_quiet_hours(cfg: dict, now: datetime | None = None) -> bool:
    hours = quiet_hours(cfg)
    if not hours:
        return False
    start, end = hours
    now_t = (now or datetime.now()).time()  # local wall-clock time
    if start < end:
        return start <= now_t < end
    return now_t >= start or now_t < end  # crosses midnight


def _gsettings_bool(schema: str, key: str) -> bool | None:
    try:
        out = subprocess.run(["gsettings", "get", schema, key], capture_output=True, text=True, timeout=5)
    except (OSError, subprocess.SubprocessError):
        return None
    if out.returncode != 0:
        return None
    return {"true": True, "false": False}.get(out.stdout.strip())


def desktop_dnd(inhibited: bool | None, server_name: str | None, server_vendor: str | None = None) -> bool:
    """Whether Do Not Disturb is on; False when it cannot be told.

    `inhibited` is the notification server's Inhibited property (KDE Plasma and
    others implementing version 1.2 of the specification). GNOME Shell has none,
    so its own setting is read, and only when it is the server: the GNOME schema
    is often installed on other desktops, where it says nothing."""
    if inhibited is not None:
        return inhibited
    if "gnome-shell" in (server_name, server_vendor) or server_vendor == "GNOME":
        return _gsettings_bool("org.gnome.desktop.notifications", "show-banners") is False
    return False


def poll(session, cursor: Cursor, show, web_client: str = DEFAULT_WEB_CLIENT,
         muted: frozenset[str] = frozenset(), hold: bool = False, drop: bool = False) -> int:
    """Fetch, show anything new through show(Item), advance the cursor.

    `muted` reasons are never shown. With `hold`, nothing is shown: new items
    wait in the state file (or are discarded, with `drop`) and the next call
    without `hold` shows everything waiting as one notification. Returns how
    many were shown or, while holding, newly held or dropped."""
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
    items = new_items(notes, last, web_client, muted)
    newest_seen = top if top and top > last else last
    count, waiting = cursor.load_held()
    if hold:
        total = 0 if drop else count + len(items)
        latest = [] if drop else (waiting + items)[-3:]
        if newest_seen != last or total != count:
            cursor.save(newest_seen, held=(total, latest))
        return len(items)

    total = count + len(items)
    waiting += items
    if count and total > 1:
        # However few, what was held comes out as a single quiet notification.
        show(summary_item(waiting, web_client, total))
    elif total > MAX_INDIVIDUAL:
        urgent = next((i.reason for i in waiting if i.reason in NORMAL_URGENCY_REASONS), "")
        show(summary_item(waiting, web_client, total, urgent))
    else:
        for item in waiting:
            show(item)
            # Advance as each one is shown, so a notification server that fails
            # part-way through never causes the earlier ones to repeat.
            if not count:
                cursor.save(item.indexed_at)
    # Only now, so a failed show keeps what was held for the next try.
    if count:
        cursor.save(newest_seen, held=(0, []))
    elif newest_seen != last:
        cursor.save(newest_seen)
    return total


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

    def do_not_disturb(self) -> bool:
        def call(interface: str, method: str, args, reply: str):
            try:
                return self._bus.call_sync(self.BUS, self.PATH, interface, method, args,
                                           self._GLib.VariantType(reply), 0, 5000, None).unpack()
            except self._GLib.Error:
                return None

        inhibited = call("org.freedesktop.DBus.Properties", "Get",
                         self._GLib.Variant("(ss)", (self.IFACE, "Inhibited")), "(v)")
        if inhibited is not None:
            return desktop_dnd(bool(inhibited[0]), None)
        info = call(self.IFACE, "GetServerInformation", None, "(ssss)")
        return desktop_dnd(None, *info[:2]) if info else False

    def __call__(self, item: Item) -> None:
        GLib = self._GLib
        body = html.escape(item.body, quote=False) if self._markup else item.body
        actions = ["default", "Open"] if item.url else []
        hints = {"desktop-entry": GLib.Variant("s", "uk.ewancroft.AtmosphereDesktop"),
                 "category": GLib.Variant("s", "im.received"),
                 "urgency": GLib.Variant("y", urgency_for(item.reason))}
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
