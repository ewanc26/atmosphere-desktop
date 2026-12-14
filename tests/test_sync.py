import tempfile
import unittest
from pathlib import Path

from atproto_user_sync.atproto import Identity, Profile
from atproto_user_sync.sync import Paths, SyncError, load_state, sha256, sync

DID = "did:plc:aaaaaaaaaaaaaaaaaaaaaaaa"
JPEG_A = b"\xff\xd8\xff" + b"A" * 100
JPEG_B = b"\xff\xd8\xff" + b"B" * 100


class FakeClient:
    def __init__(self, name="Alice", cid="bafkreiaaaaaaaa", data=JPEG_A, handle="alice.test"):
        self.name, self.cid, self.data, self.handle = name, cid, data, handle
        self.avatar_fetches = 0

    def resolve_did(self, did):
        return Identity(did=did, handle=self.handle, pds="https://pds.test")

    def verified_handle(self, ident):
        return ident.handle

    def profile(self, ident):
        return Profile(ident, self.name, self.cid, "image/jpeg" if self.cid else None)

    def avatar(self, prof):
        self.avatar_fetches += 1
        return self.data


class FakeAccounts:
    """Mimics AccountsService: SetIconFile copies the file into its own store."""

    def __init__(self, root: Path, name="", icon=None):
        self.store = root / "icons" / "user"
        self.store.parent.mkdir()
        self.name = name
        self.icon = ""
        self.writes = []
        if icon is not None:
            self.store.write_bytes(icon)
            self.icon = str(self.store)

    def real_name(self):
        return self.name

    def icon_file(self):
        return self.icon

    def set_real_name(self, name):
        self.writes.append(("name", name))
        self.name = name

    def set_icon_file(self, path):
        self.writes.append(("icon", path))
        if path:
            self.store.write_bytes(Path(path).read_bytes())
            self.icon = str(self.store)
        else:
            self.store.unlink(missing_ok=True)
            self.icon = ""


class SyncTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        (root / "home").mkdir()
        self.paths = Paths(state_dir=root / "state", home=root / "home")
        self.accounts = FakeAccounts(root)
        self.client = FakeClient()

    def tearDown(self):
        self.tmp.cleanup()

    def run_sync(self, **kw):
        return sync(DID, self.client, self.accounts, self.paths, **kw)

    def test_first_sync_sets_name_picture_and_face(self):
        r = self.run_sync()
        self.assertEqual(self.accounts.name, "Alice")
        self.assertEqual(Path(self.accounts.icon).read_bytes(), JPEG_A)
        self.assertEqual(self.paths.face.read_bytes(), JPEG_A)
        self.assertTrue(self.paths.face_icon.is_symlink())
        self.assertEqual(r.handle, "alice.test")
        st = load_state(self.paths)
        self.assertEqual((st["did"], st["avatar_cid"]), (DID, "bafkreiaaaaaaaa"))

    def test_second_sync_is_a_no_op(self):
        self.run_sync()
        self.accounts.writes.clear()
        before = self.paths.state_file.stat().st_mtime_ns
        r = self.run_sync()
        self.assertEqual(r.changes, [])
        self.assertEqual(self.accounts.writes, [])
        self.assertEqual(self.client.avatar_fetches, 1, "unchanged CID must not refetch")
        self.assertEqual(self.paths.state_file.stat().st_mtime_ns, before)

    def test_new_avatar_cid_replaces_picture(self):
        self.run_sync()
        self.client.cid, self.client.data = "bafkreibbbbbbbb", JPEG_B
        self.run_sync()
        self.assertEqual(Path(self.accounts.icon).read_bytes(), JPEG_B)
        self.assertEqual(self.paths.face.read_bytes(), JPEG_B)

    def test_renamed_handle_is_only_a_label(self):
        self.run_sync()
        self.accounts.writes.clear()
        self.client.handle = "alice.example.com"
        r = self.run_sync()
        self.assertEqual(self.accounts.writes, [])
        self.assertEqual(r.handle, "alice.example.com")
        self.assertEqual(load_state(self.paths)["handle"], "alice.example.com")

    def test_local_drift_is_corrected(self):
        self.run_sync()
        self.accounts.set_real_name("Local Name")
        self.accounts.store.write_bytes(JPEG_B)
        self.accounts.writes.clear()
        self.run_sync()
        self.assertEqual(self.accounts.name, "Alice")
        self.assertEqual(Path(self.accounts.icon).read_bytes(), JPEG_A)

    def test_removed_avatar_clears_only_our_picture(self):
        self.run_sync()
        self.client.cid = None
        self.run_sync()
        self.assertEqual(self.accounts.icon, "")
        self.assertFalse(self.paths.face.exists())
        self.assertFalse(self.paths.face_icon.is_symlink())

    def test_removed_avatar_keeps_users_own_picture(self):
        self.run_sync()
        self.accounts.store.write_bytes(JPEG_B)  # user picked their own since
        self.client.cid = None
        self.run_sync()
        self.assertEqual(Path(self.accounts.icon).read_bytes(), JPEG_B)

    def test_no_avatar_ever_leaves_picture_alone(self):
        self.accounts.set_icon_file("")
        self.accounts.store.write_bytes(JPEG_B)
        self.accounts.icon = str(self.accounts.store)
        self.accounts.writes.clear()
        self.client.cid = None
        r = self.run_sync()
        self.assertEqual([w for w in self.accounts.writes if w[0] == "icon"], [])
        self.assertEqual(r.changes, ["real name -> 'Alice'"])

    def test_empty_display_name_leaves_real_name(self):
        self.accounts.name = "Existing"
        self.client.name = None
        self.run_sync()
        self.assertEqual(self.accounts.name, "Existing")

    def test_dry_run_writes_nothing(self):
        r = self.run_sync(dry_run=True)
        self.assertTrue(r.changes)
        self.assertEqual(self.accounts.writes, [])
        self.assertFalse(self.paths.face.exists())
        self.assertFalse(self.paths.state_file.exists())

    def test_existing_face_is_backed_up_once(self):
        self.paths.face.write_bytes(JPEG_B)
        self.run_sync()
        backup = self.paths.home / ".face.before-atproto-user-sync"
        self.assertEqual(backup.read_bytes(), JPEG_B)
        self.assertEqual(self.paths.face.read_bytes(), JPEG_A)

    def test_non_image_is_rejected_before_any_picture_write(self):
        self.client.data = b"<html>not an image</html>"
        with self.assertRaises(SyncError):
            self.run_sync()
        self.assertNotIn("icon", [w[0] for w in self.accounts.writes])

    def test_switching_account_starts_afresh(self):
        self.run_sync()
        sync("did:plc:bbbbbbbbbbbbbbbbbbbbbbbb", self.client, self.accounts, self.paths)
        self.assertEqual(load_state(self.paths)["did"], "did:plc:bbbbbbbbbbbbbbbbbbbbbbbb")
        self.assertEqual(self.client.avatar_fetches, 2)

    def test_state_records_icon_hash(self):
        self.run_sync()
        self.assertEqual(load_state(self.paths)["icon_sha256"], sha256(JPEG_A))


if __name__ == "__main__":
    unittest.main()
