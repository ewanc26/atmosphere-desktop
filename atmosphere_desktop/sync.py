"""One-way sync: public AT Protocol profile -> local account.

Rules:
- The DID is the identity. The handle is only a label and is re-read each run.
- The profile is the source of truth: if the local name or picture drifts,
  the next sync puts the profile's value back. Nothing is ever sent upstream.
- Nothing is written when nothing differs.
- An empty display name leaves the local real name alone.
- The picture is only cleared when the profile positively has no avatar and
  the local picture is still the one this tool set. Errors, deactivated
  accounts and migrations never clear anything.
- The name and the picture are applied independently: one failing does not
  stop the other.
"""

from __future__ import annotations

import errno
import fcntl
import hashlib
import json
import os
import re
import tempfile
import unicodedata
from dataclasses import dataclass, field
from pathlib import Path

from .accounts import MAX_ICON_BYTES, AccountsError
from .atproto import TemporaryError

JPEG, PNG = b"\xff\xd8\xff", b"\x89PNG\r\n\x1a\n"
MAX_DIMENSION = 512

# Bidirectional overrides and isolates can make a name display as something else.
_BIDI = dict.fromkeys(map(ord, "‪‫‬‭‮⁦⁧⁨⁩‎‏"))


class SyncError(Exception):
    pass


class LocalWriteError(SyncError):
    """A local file could not be written (read-only home, disk full...)."""


@dataclass
class Paths:
    state_dir: Path
    home: Path

    @classmethod
    def default(cls) -> "Paths":
        home = Path.home()
        xdg = os.environ.get("XDG_STATE_HOME") or str(home / ".local" / "state")
        state_dir = Path(xdg) / "atmosphere-desktop"
        # Renamed from atproto-user-sync: keep existing state in place.
        legacy = Path(xdg) / "atproto-user-sync"
        if not state_dir.exists() and legacy.exists():
            state_dir = legacy
        return cls(state_dir=state_dir, home=home)

    @property
    def state_file(self) -> Path:
        return self.state_dir / "state.json"

    @property
    def avatar_file(self) -> Path:
        return self.state_dir / "avatar"

    @property
    def lock_file(self) -> Path:
        return self.state_dir / "lock"

    @property
    def face(self) -> Path:
        return self.home / ".face"

    @property
    def face_icon(self) -> Path:
        return self.home / ".face.icon"


@dataclass
class Result:
    changes: list[str] = field(default_factory=list)
    errors: list[Exception] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)
    handle: str | None = None


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


MISSING = "missing"  # file_sha256 result for a file that does not exist


def file_sha256(path: str | Path) -> str | None:
    """Hash of a file; MISSING if it does not exist; None if it cannot be read."""
    try:
        return sha256(Path(path).read_bytes())
    except FileNotFoundError:
        return MISSING
    except OSError:
        return None


def atomic_write(path: Path, data: bytes, mode: int = 0o644) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=path.parent, prefix=f".{path.name}.")
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        os.chmod(tmp, mode)
        os.replace(tmp, path)
    except BaseException:
        try:
            os.unlink(tmp)
        except FileNotFoundError:
            pass
        raise


def load_state(paths: Paths) -> dict:
    try:
        data = json.loads(paths.state_file.read_text())
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}  # missing or corrupt: start afresh, which is always safe


def save_state(paths: Paths, state: dict) -> None:
    atomic_write(paths.state_file, (json.dumps(state, indent=2, sort_keys=True) + "\n").encode(), 0o600)


def normalise_name(name: str | None) -> str | None:
    """Make a display name acceptable as a GECOS real name.

    AccountsService refuses control characters, ',' and ':' (they would break
    /etc/passwd). Line breaks and other controls become spaces, bidi overrides
    are removed, ',' and ':' become spaces, and runs of whitespace collapse.
    """
    if not name:
        return None
    name = unicodedata.normalize("NFC", name).translate(_BIDI)
    name = "".join(" " if unicodedata.category(c) in ("Cc", "Zl", "Zp") else c for c in name)
    name = name.replace(",", " ").replace(":", " ")
    name = re.sub(r"\s+", " ", name).strip()
    return name or None


def prepare_image(data: bytes) -> bytes:
    """Return image bytes AccountsService and desktops can use, or raise SyncError.

    With GdkPixbuf the whole image is decoded, so truncated or corrupt files
    are caught, and other formats (WebP, GIF...) or oversized images are
    converted to PNG. Without it, only complete-looking JPEG/PNG is accepted.
    """
    _check_complete(data)  # GdkPixbuf accepts a PNG or JPEG missing its tail
    try:
        import gi

        gi.require_version("GdkPixbuf", "2.0")
        from gi.repository import GdkPixbuf, GLib
    except (ImportError, ValueError):
        return _check_without_pixbuf(data)
    try:
        loader = GdkPixbuf.PixbufLoader()
        loader.write(data)
        loader.close()  # raises on truncated or corrupt data
        pix = loader.get_pixbuf()
    except GLib.Error as e:
        raise SyncError(f"avatar could not be decoded: {e.message}") from e
    if pix is None:
        raise SyncError("avatar could not be decoded")
    if data.startswith((JPEG, PNG)) and len(data) <= MAX_ICON_BYTES:
        return data  # already fine; keep the original bytes
    w, h = pix.get_width(), pix.get_height()
    scale = MAX_DIMENSION / max(w, h)
    if scale < 1:  # keep the aspect ratio; avatars are not guaranteed square
        pix = pix.scale_simple(max(1, round(w * scale)), max(1, round(h * scale)),
                               GdkPixbuf.InterpType.BILINEAR)
    try:
        ok, out = pix.save_to_bufferv("png", [], [])
    except GLib.Error as e:
        raise SyncError(f"could not convert avatar: {e.message}") from e
    if not ok or len(out) > MAX_ICON_BYTES:
        raise SyncError("could not make the avatar small enough for AccountsService")
    return bytes(out)


def _check_complete(data: bytes) -> None:
    # Some encoders pad or append a little after the end marker, so look near the end.
    if data.startswith(JPEG) and b"\xff\xd9" not in data[-64:]:
        raise SyncError("avatar JPEG is truncated")
    if data.startswith(PNG) and b"IEND" not in data[-64:]:
        raise SyncError("avatar PNG is truncated")


def _check_without_pixbuf(data: bytes) -> bytes:
    if not data.startswith((JPEG, PNG)):
        raise SyncError("avatar is not JPEG or PNG and GdkPixbuf is not available to convert it")
    _check_complete(data)
    if len(data) > MAX_ICON_BYTES:
        raise SyncError("avatar is over 1 MiB and GdkPixbuf is not available to shrink it")
    return data


class _Lock:
    def __init__(self, path: Path):
        self.path = path

    def __enter__(self):
        try:
            self.path.parent.mkdir(parents=True, exist_ok=True)
            self.fd = os.open(self.path, os.O_RDWR | os.O_CREAT, 0o600)
        except OSError as e:
            raise LocalWriteError(f"cannot create {self.path}: {e.strerror}") from e
        try:
            fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError as e:
            os.close(self.fd)
            if e.errno in (errno.EWOULDBLOCK, errno.EAGAIN):
                raise TemporaryError("another sync is already running") from e
            raise
        return self

    def __exit__(self, *exc):
        os.close(self.fd)


def sync(did: str, client, accounts, paths: Paths, dry_run: bool = False, force: bool = False) -> Result:
    """Bring the local account in line with the profile of `did`.

    `accounts` may be None when AccountsService is not installed; then only
    ~/.face is written. Network and profile errors raise before anything is
    changed. Local failures are collected in result.errors, per field.
    """
    with _Lock(paths.lock_file):
        return _Sync(did, client, accounts, paths, dry_run, force).run()


class _Sync:
    def __init__(self, did, client, accounts, paths, dry_run, force):
        self.did, self.client, self.accounts, self.paths = did, client, accounts, paths
        self.dry_run, self.force = dry_run, force
        self.result = Result()

    def attempt(self, msg: str, action) -> bool:
        if self.dry_run:
            self.result.changes.append(msg)
            return True
        try:
            action()
        except OSError as e:
            self.result.errors.append(LocalWriteError(f"{msg}: {e.strerror or e}"))
            return False
        except (AccountsError, SyncError) as e:
            self.result.errors.append(e)
            return False
        self.result.changes.append(msg)
        return True

    def run(self) -> Result:
        paths = self.paths
        state = load_state(paths)
        if state.get("did") not in (None, self.did):
            state = {}  # a different account was configured: start afresh

        ident = self.client.resolve_did(self.did)
        self.result.handle = self.client.verified_handle(ident)
        prof = self.client.profile(ident)  # raises, changing nothing, unless the profile is known

        if self.accounts is None:
            self.result.warnings.append("AccountsService is not available; only ~/.face is updated")
        self.sync_name(prof)
        self.sync_picture(prof, state)

        new_state = dict(state, did=self.did, handle=self.result.handle, display_name=prof.display_name)
        if not self.dry_run and new_state != load_state(paths):
            try:
                save_state(paths, new_state)
            except OSError as e:
                self.result.errors.append(LocalWriteError(f"cannot save {paths.state_file}: {e.strerror or e}"))
        return self.result

    def sync_name(self, prof) -> None:
        name = normalise_name(prof.display_name)
        if not name or self.accounts is None:
            return
        try:
            current = self.accounts.real_name()
        except AccountsError as e:
            self.result.errors.append(e)
            return
        if self.force or current != name:
            self.attempt(f"real name -> {name!r}", lambda: self.accounts.set_real_name(name))

    def local_icon(self) -> tuple[bool, str, str | None]:
        """(usable, IconFile path, its hash/MISSING/None)."""
        if self.accounts is None:
            return False, "", None
        try:
            icon = self.accounts.icon_file()
        except AccountsError as e:
            self.result.errors.append(e)
            return False, "", None
        return True, icon, (file_sha256(icon) if icon else MISSING)

    def sync_picture(self, prof, state: dict) -> None:
        paths, ours = self.paths, state.get("icon_sha256")
        usable, icon, icon_hash = self.local_icon()
        face_hash = file_sha256(paths.face)

        if prof.avatar_cid:
            # icon_hash None = unreadable: cannot judge drift, so trust the CID.
            icon_drift = usable and icon_hash is not None and icon_hash != ours
            if not (self.force or state.get("avatar_cid") != prof.avatar_cid
                    or face_hash != ours or icon_drift):
                return
            try:
                data = prepare_image(self.client.avatar(prof))
            except SyncError as e:
                self.result.errors.append(e)  # bad image; the name may still have synced
                return
            digest = sha256(data)
            ok = True
            if usable and (self.force or icon_hash != digest):
                ok &= self.attempt(f"account picture -> blob {prof.avatar_cid}",
                                   lambda: _set_icon(self.accounts, paths, data))
            if self.force or face_hash != digest:
                ok &= self.attempt("~/.face -> new picture", lambda: _write_face(paths, data, ours))
            if ok and not self.dry_run:
                state["icon_sha256"], state["avatar_cid"] = digest, prof.avatar_cid
        elif state.get("avatar_cid"):
            # The profile positively has no avatar. Undo only what we set.
            ok = True
            if usable and icon_hash == ours:
                ok &= self.attempt("account picture cleared (avatar removed)",
                                   lambda: self.accounts.set_icon_file(""))
            if face_hash == ours:
                ok &= self.attempt("~/.face removed (avatar removed)", lambda: _remove_face(paths))
            if ok and not self.dry_run:
                state.pop("avatar_cid", None)
                state.pop("icon_sha256", None)


def _set_icon(accounts, paths: Paths, data: bytes) -> None:
    # AccountsService copies the file, but keep ours so drift can be checked.
    atomic_write(paths.avatar_file, data)
    accounts.set_icon_file(str(paths.avatar_file))


def _write_face(paths: Paths, data: bytes, ours: str | None) -> None:
    face = paths.face
    if face.is_dir() and not face.is_symlink():
        raise SyncError("~/.face is a directory; leaving it alone")
    if face.exists() or face.is_symlink():
        existing = file_sha256(face)
        backup = face.with_name(".face.before-atmosphere-desktop")
        legacy_backup = face.with_name(".face.before-atproto-user-sync")
        if existing not in (MISSING, ours) and not (
            backup.exists() or backup.is_symlink()
            or legacy_backup.exists() or legacy_backup.is_symlink()
        ):
            os.replace(face, backup)  # keep the user's own picture (or link) once
    atomic_write(face, data)  # replaces a symlink itself, never writes through it
    if not paths.face_icon.exists() and not paths.face_icon.is_symlink():
        paths.face_icon.symlink_to(".face")  # SDDM and some KDE parts read this name


def _remove_face(paths: Paths) -> None:
    paths.face.unlink(missing_ok=True)
    if paths.face_icon.is_symlink() and os.readlink(paths.face_icon) == ".face":
        paths.face_icon.unlink()
