"""One-way sync: public AT Protocol profile -> local account.

Rules:
- The DID is the identity. The handle is only a label and is re-read each run.
- The profile is the source of truth: if the local name or picture drifts,
  the next sync puts the profile's value back. Nothing is ever sent upstream.
- Nothing is written when nothing differs.
- An empty display name leaves the local real name alone.
- A removed avatar clears the local picture only if it is still the one this
  tool set; a picture the user chose themselves is left in place.
"""

from __future__ import annotations

import hashlib
import json
import os
import tempfile
from dataclasses import dataclass, field
from pathlib import Path

from .accounts import MAX_ICON_BYTES

IMAGE_MAGIC = (b"\xff\xd8\xff", b"\x89PNG\r\n\x1a\n")


class SyncError(Exception):
    pass


@dataclass
class Paths:
    state_dir: Path
    home: Path

    @classmethod
    def default(cls) -> "Paths":
        home = Path.home()
        xdg = os.environ.get("XDG_STATE_HOME") or str(home / ".local" / "state")
        return cls(state_dir=Path(xdg) / "atproto-user-sync", home=home)

    @property
    def state_file(self) -> Path:
        return self.state_dir / "state.json"

    @property
    def avatar_file(self) -> Path:
        return self.state_dir / "avatar"

    @property
    def face(self) -> Path:
        return self.home / ".face"

    @property
    def face_icon(self) -> Path:
        return self.home / ".face.icon"


@dataclass
class Result:
    changes: list[str] = field(default_factory=list)
    handle: str | None = None


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def file_sha256(path: str | Path) -> str | None:
    try:
        return sha256(Path(path).read_bytes())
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
        return {}


def save_state(paths: Paths, state: dict) -> None:
    atomic_write(paths.state_file, (json.dumps(state, indent=2, sort_keys=True) + "\n").encode(), 0o600)


def shrink(data: bytes) -> bytes:
    """Scale an image down to fit AccountsService's icon size limit."""
    try:
        import gi

        gi.require_version("GdkPixbuf", "2.0")
        from gi.repository import GdkPixbuf, GLib
    except (ImportError, ValueError) as e:
        raise SyncError("avatar is over 1 MiB and GdkPixbuf is not available to shrink it") from e
    try:
        loader = GdkPixbuf.PixbufLoader()
        loader.write(data)
        loader.close()
        pix = loader.get_pixbuf()
        scale = 512 / max(pix.get_width(), pix.get_height())
        if scale < 1:  # keep the aspect ratio; avatars are not guaranteed square
            pix = pix.scale_simple(max(1, round(pix.get_width() * scale)),
                                   max(1, round(pix.get_height() * scale)),
                                   GdkPixbuf.InterpType.BILINEAR)
        ok, out = pix.save_to_bufferv("png", [], [])
    except GLib.Error as e:
        raise SyncError(f"could not shrink avatar: {e.message}") from e
    if not ok or len(out) > MAX_ICON_BYTES:
        raise SyncError("could not shrink avatar below 1 MiB")
    return bytes(out)


def sync(did: str, client, accounts, paths: Paths, dry_run: bool = False, force: bool = False) -> Result:
    """Bring the local account in line with the profile of `did`."""
    state = load_state(paths)
    if state.get("did") not in (None, did):
        state = {}  # a different account was configured: start afresh
    result = Result()

    ident = client.resolve_did(did)
    result.handle = client.verified_handle(ident)
    prof = client.profile(ident)

    def change(msg: str, action) -> None:
        result.changes.append(msg)
        if not dry_run:
            action()

    # Real name
    if prof.display_name and (force or accounts.real_name() != prof.display_name):
        change(f"real name -> {prof.display_name!r}", lambda: accounts.set_real_name(prof.display_name))

    # Picture
    current_icon = accounts.icon_file()
    current_hash = file_sha256(current_icon) if current_icon else None
    ours = state.get("icon_sha256")

    if prof.avatar_cid:
        cid_changed = state.get("avatar_cid") != prof.avatar_cid
        # If the icon is unreadable we cannot detect drift; trust the CID alone.
        drifted = current_hash is not None and current_hash != ours
        face_missing = file_sha256(paths.face) != ours
        if force or cid_changed or drifted or face_missing or not current_icon:
            data = client.avatar(prof)
            if not data.startswith(IMAGE_MAGIC):
                raise SyncError("avatar is not a JPEG or PNG image")
            if len(data) > MAX_ICON_BYTES:
                data = shrink(data)
            digest = sha256(data)
            if force or digest != current_hash:
                change(f"account picture -> blob {prof.avatar_cid}", lambda: _set_icon(accounts, paths, data))
            if force or file_sha256(paths.face) != digest:
                change("~/.face -> new picture", lambda: _write_face(paths, data, ours))
            state["icon_sha256"] = digest
            state["avatar_cid"] = prof.avatar_cid
    elif state.get("avatar_cid"):
        # Avatar removed upstream. Undo only what we set.
        if current_icon and current_hash == ours:
            change("account picture cleared (avatar removed)", lambda: accounts.set_icon_file(""))
        if file_sha256(paths.face) == ours:
            change("~/.face removed (avatar removed)", lambda: _remove_face(paths))
        state.pop("avatar_cid", None)
        state.pop("icon_sha256", None)

    new_state = dict(state, did=did, handle=result.handle, display_name=prof.display_name)
    if not dry_run and new_state != load_state(paths):
        save_state(paths, new_state)
    return result


def _set_icon(accounts, paths: Paths, data: bytes) -> None:
    # AccountsService copies the file, but keep ours so drift can be checked.
    atomic_write(paths.avatar_file, data)
    accounts.set_icon_file(str(paths.avatar_file))


def _write_face(paths: Paths, data: bytes, ours: str | None) -> None:
    face = paths.face
    if face.exists() and not face.is_symlink():
        existing = file_sha256(face)
        backup = face.with_name(".face.before-atproto-user-sync")
        if existing not in (None, ours) and not backup.exists():
            os.replace(face, backup)  # keep the user's own picture once
    atomic_write(face, data)
    if not paths.face_icon.exists() and not paths.face_icon.is_symlink():
        paths.face_icon.symlink_to(".face")  # SDDM and some KDE parts read this name


def _remove_face(paths: Paths) -> None:
    paths.face.unlink(missing_ok=True)
    if paths.face_icon.is_symlink() and os.readlink(paths.face_icon) == ".face":
        paths.face_icon.unlink()
