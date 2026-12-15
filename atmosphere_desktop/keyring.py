"""Credential storage in the desktop keyring (freedesktop Secret Service).

GNOME Keyring, KWallet (5.97 and later) and KeePassXC all provide the
Secret Service API, so one code path covers the common desktops. libsecret's
GObject bindings are used; they are a distribution package, not a pip one.

There is deliberately no plain-file fallback: if no keyring is available,
signing in fails with a clear message.
"""

from __future__ import annotations

import json

SCHEMA_NAME = "uk.ewancroft.AtmosphereDesktop"
# Renamed from atproto-user-sync: existing entries are read from the old
# schema and written back under the new one on the next save.
LEGACY_SCHEMA_NAME = "uk.ewancroft.AtprotoUserSync"


class KeyringError(Exception):
    pass


class KeyringUnavailable(KeyringError):
    """No Secret Service provider, or libsecret's bindings are missing."""


class SecretServiceStore:
    """Stores one JSON secret per DID."""

    def __init__(self):
        try:
            import gi

            gi.require_version("Secret", "1")
            from gi.repository import GLib, Secret
        except (ImportError, ValueError) as e:
            raise KeyringUnavailable(
                "libsecret's GObject bindings are required to sign in "
                "(Debian/Ubuntu: gir1.2-secret-1, Fedora: libsecret)"
            ) from e
        self._Secret, self._GLib = Secret, GLib
        self._schema = self._make_schema(SCHEMA_NAME)
        self._legacy_schema = self._make_schema(LEGACY_SCHEMA_NAME)

    def _make_schema(self, name):
        return self._Secret.Schema.new(
            name, self._Secret.SchemaFlags.NONE,
            {"did": self._Secret.SchemaAttributeType.STRING},
        )

    def _wrap(self, what: str, fn):
        try:
            return fn()
        except self._GLib.Error as e:
            raise KeyringUnavailable(f"keyring: {what}: {e.message}") from e

    def load(self, did: str) -> dict | None:
        raw = self._wrap("lookup", lambda: self._Secret.password_lookup_sync(self._schema, {"did": did}, None))
        if not raw:
            raw = self._wrap(
                "lookup",
                lambda: self._Secret.password_lookup_sync(self._legacy_schema, {"did": did}, None),
            )
        if not raw:
            return None
        try:
            data = json.loads(raw)
        except ValueError:
            return None
        return data if isinstance(data, dict) else None

    def save(self, did: str, data: dict) -> None:
        self._wrap("store", lambda: self._Secret.password_store_sync(
            self._schema, {"did": did}, self._Secret.COLLECTION_DEFAULT,
            f"AT Protocol app password for {did}", json.dumps(data), None))

    def clear(self, did: str) -> None:
        self._wrap("clear", lambda: self._Secret.password_clear_sync(self._schema, {"did": did}, None))
        self._wrap(
            "clear",
            lambda: self._Secret.password_clear_sync(self._legacy_schema, {"did": did}, None),
        )


class MemoryStore:
    """In-memory store for tests."""

    def __init__(self):
        self.items: dict[str, dict] = {}

    def load(self, did):
        return dict(self.items[did]) if did in self.items else None

    def save(self, did, data):
        self.items[did] = dict(data)

    def clear(self, did):
        self.items.pop(did, None)
