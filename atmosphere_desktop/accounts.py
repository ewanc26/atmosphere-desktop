"""Write the local account picture and real name through AccountsService.

AccountsService (org.freedesktop.Accounts on the system bus) is what GNOME,
KDE Plasma, Cinnamon, MATE, Budgie and most display managers read for the
user list and account picture, so one write covers them all. ~/.face is
written as well for software that still reads it directly.
"""

from __future__ import annotations

import os

BUS_NAME = "org.freedesktop.Accounts"
ROOT_PATH = "/org/freedesktop/Accounts"
USER_IFACE = "org.freedesktop.Accounts.User"

# accountsservice refuses icon files larger than this (MAX_FILE_SIZE in user.c).
MAX_ICON_BYTES = 1048576


class AccountsError(Exception):
    pass


class AccountsUnavailable(AccountsError):
    """AccountsService is not installed or not running (e.g. a bare window manager)."""


_ABSENT = ("org.freedesktop.DBus.Error.ServiceUnknown", "org.freedesktop.DBus.Error.NameHasNoOwner",
           "org.freedesktop.DBus.Error.SpawnFailed", "org.freedesktop.systemd1.NoSuchUnit",
           "org.freedesktop.systemd1.UnitMasked")


class AccountsService:
    """Thin wrapper over the AccountsService D-Bus API for one user."""

    def __init__(self, uid: int | None = None):
        try:
            import gi

            gi.require_version("Gio", "2.0")
            from gi.repository import Gio, GLib
        except (ImportError, ValueError) as e:
            raise AccountsError(
                "PyGObject is required (Debian/Ubuntu: python3-gi, Fedora: python3-gobject)"
            ) from e
        self._Gio, self._GLib = Gio, GLib
        uid = os.getuid() if uid is None else uid
        try:
            self._bus = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)
            (path,) = self._call(ROOT_PATH, "org.freedesktop.Accounts", "FindUserById",
                                 GLib.Variant("(x)", (uid,)), "(o)")
        except GLib.Error as e:
            remote = Gio.DBusError.get_remote_error(e) or ""
            if remote in _ABSENT or "masked" in e.message or "not provided by any" in e.message:
                raise AccountsUnavailable(f"AccountsService is not available: {e.message}") from e
            raise AccountsError(f"AccountsService: {e.message}") from e
        self._path = path

    def _call(self, path, iface, method, args, reply):
        return self._bus.call_sync(
            BUS_NAME, path, iface, method, args,
            self._GLib.VariantType(reply) if reply else None,
            self._Gio.DBusCallFlags.ALLOW_INTERACTIVE_AUTHORIZATION, -1, None,
        ).unpack()

    def _get(self, prop: str):
        try:
            (value,) = self._call(self._path, "org.freedesktop.DBus.Properties", "Get",
                                  self._GLib.Variant("(ss)", (USER_IFACE, prop)), "(v)")
        except self._GLib.Error as e:
            raise AccountsError(f"reading {prop}: {e.message}") from e
        return value

    def _set(self, method: str, value: str) -> None:
        try:
            self._call(self._path, USER_IFACE, method, self._GLib.Variant("(s)", (value,)), None)
        except self._GLib.Error as e:
            raise AccountsError(f"{method}: {e.message}") from e

    def real_name(self) -> str:
        return self._get("RealName")

    def icon_file(self) -> str:
        return self._get("IconFile")

    def set_real_name(self, name: str) -> None:
        self._set("SetRealName", name)

    def set_icon_file(self, path: str) -> None:
        """Set the picture. AccountsService copies the file; "" clears it."""
        self._set("SetIconFile", path)
