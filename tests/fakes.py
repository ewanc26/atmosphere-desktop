"""Test doubles with fault injection. FakeAccounts follows the real daemon's
rules as probed on accountsservice 23.13: it refuses real names containing
C0 controls, DEL, ',' or ':', refuses missing files and icons over 1 MiB,
and copies icon files into its own store."""

import struct
import zlib
from pathlib import Path

from atmosphere_desktop.accounts import MAX_ICON_BYTES, AccountsError
from atmosphere_desktop.atproto import AccountInactive, Identity, NetworkError, Profile

DID = "did:plc:aaaaaaaaaaaaaaaaaaaaaaaa"


def png(rgb=(255, 0, 0), w=4, h=4) -> bytes:
    """A valid, complete PNG."""
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    raw = b"".join(b"\x00" + bytes(rgb) * w for _ in range(h))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


IMG_A, IMG_B = png((255, 0, 0)), png((0, 0, 255))


class FakeClient:
    def __init__(self, name="Alice", cid="bafkreiaaaaaaaa", data=IMG_A, handle="alice.test"):
        self.name, self.cid, self.data, self.handle = name, cid, data, handle
        self.pds = "https://pds.test"
        self.avatar_fetches = 0
        self.fail_profile = None  # exception to raise from profile()
        self.fail_avatar = None

    def resolve_did(self, did):
        return Identity(did=did, handle=self.handle, pds=self.pds)

    def verified_handle(self, ident):
        return ident.handle

    def profile(self, ident):
        if self.fail_profile:
            raise self.fail_profile
        return Profile(ident, self.name, self.cid, "image/png" if self.cid else None)

    def avatar(self, prof):
        self.avatar_fetches += 1
        if self.fail_avatar:
            raise self.fail_avatar
        return self.data


class FakeAccounts:
    def __init__(self, root: Path, name=""):
        self.store = root / "icons" / "user"
        self.store.parent.mkdir(parents=True, exist_ok=True)
        self.name, self.icon = name, ""
        self.writes = []
        self.deny = set()  # methods that fail as if polkit refused them

    def _check(self, method):
        if method in self.deny:
            raise AccountsError(f"{method}: Not authorized")

    def real_name(self):
        self._check("RealName")
        return self.name

    def icon_file(self):
        self._check("IconFile")
        return self.icon

    def set_real_name(self, name):
        self._check("SetRealName")
        if any(ord(c) < 32 or c in ",:\x7f" for c in name):
            raise AccountsError(f"setting real name failed: {name!r} has invalid characters")
        self.writes.append(("name", name))
        self.name = name

    def set_icon_file(self, path):
        self._check("SetIconFile")
        if path:
            p = Path(path)
            if not p.is_file():
                raise AccountsError(f"file '{path}' is not a regular file")
            if p.stat().st_size > MAX_ICON_BYTES:
                raise AccountsError(f"file '{path}' is too large to be used as an icon")
            self.store.write_bytes(p.read_bytes())
            self.icon = str(self.store)
        else:
            self.store.unlink(missing_ok=True)
            self.icon = ""
        self.writes.append(("icon", path))


__all__ = ["DID", "IMG_A", "IMG_B", "png", "FakeClient", "FakeAccounts", "NetworkError", "AccountInactive"]
