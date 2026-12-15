import os
import tempfile
import threading
import unittest
from pathlib import Path
from unittest import mock

from atmosphere_desktop.atproto import ProfileError, TemporaryError
from atmosphere_desktop.sync import (LocalWriteError, Paths, SyncError, load_state, normalise_name,
                                    prepare_image, sha256, sync)
from tests.fakes import DID, IMG_A, IMG_B, AccountInactive, FakeAccounts, FakeClient, NetworkError, png

try:
    import gi

    gi.require_version("GdkPixbuf", "2.0")
    HAVE_PIXBUF = True
except (ImportError, ValueError):
    HAVE_PIXBUF = False


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        (self.root / "home").mkdir()
        self.paths = Paths(state_dir=self.root / "state", home=self.root / "home")
        self.accounts = FakeAccounts(self.root)
        self.client = FakeClient()

    def tearDown(self):
        self.tmp.cleanup()

    def run_sync(self, accounts="default", **kw):
        acc = self.accounts if accounts == "default" else accounts
        return sync(DID, self.client, acc, self.paths, **kw)

    def icon_bytes(self):
        return Path(self.accounts.icon).read_bytes() if self.accounts.icon else None


class NormalSync(Base):
    def test_first_sync_sets_name_picture_and_face(self):
        r = self.run_sync()
        self.assertEqual(r.errors, [])
        self.assertEqual(self.accounts.name, "Alice")
        self.assertEqual(self.icon_bytes(), IMG_A)
        self.assertEqual(self.paths.face.read_bytes(), IMG_A)
        self.assertTrue(self.paths.face_icon.is_symlink())
        st = load_state(self.paths)
        self.assertEqual((st["did"], st["avatar_cid"], st["icon_sha256"]), (DID, "bafkreiaaaaaaaa", sha256(IMG_A)))

    def test_second_sync_is_a_no_op(self):
        self.run_sync()
        self.accounts.writes.clear()
        before = self.paths.state_file.stat().st_mtime_ns
        r = self.run_sync()
        self.assertEqual((r.changes, r.errors, self.accounts.writes), ([], [], []))
        self.assertEqual(self.client.avatar_fetches, 1, "unchanged CID must not refetch")
        self.assertEqual(self.paths.state_file.stat().st_mtime_ns, before)

    def test_new_avatar_cid_replaces_picture(self):
        self.run_sync()
        self.client.cid, self.client.data = "bafkreibbbbbbbb", IMG_B
        self.run_sync()
        self.assertEqual(self.icon_bytes(), IMG_B)
        self.assertEqual(self.paths.face.read_bytes(), IMG_B)

    def test_renamed_handle_is_only_a_label(self):
        self.run_sync()
        self.accounts.writes.clear()
        self.client.handle = "alice.example.com"
        r = self.run_sync()
        self.assertEqual(self.accounts.writes, [])
        self.assertEqual(load_state(self.paths)["handle"], "alice.example.com")
        self.assertEqual(r.handle, "alice.example.com")

    def test_pds_migration_is_followed(self):
        self.run_sync()
        self.client.pds = "https://new-pds.test"
        self.client.cid, self.client.data = "bafkreibbbbbbbb", IMG_B
        self.run_sync()
        self.assertEqual(self.icon_bytes(), IMG_B)

    def test_dry_run_writes_nothing(self):
        r = self.run_sync(dry_run=True)
        self.assertTrue(r.changes)
        self.assertEqual(self.accounts.writes, [])
        self.assertFalse(self.paths.face.exists())
        self.assertFalse(self.paths.state_file.exists())

    def test_switching_account_starts_afresh(self):
        self.run_sync()
        sync("did:plc:bbbbbbbbbbbbbbbbbbbbbbbb", self.client, self.accounts, self.paths)
        self.assertEqual(load_state(self.paths)["did"], "did:plc:bbbbbbbbbbbbbbbbbbbbbbbb")
        self.assertEqual(self.client.avatar_fetches, 2)


class Drift(Base):
    def test_local_name_and_picture_drift_is_corrected(self):
        self.run_sync()
        self.accounts.name = "Local Name"
        self.accounts.store.write_bytes(IMG_B)
        self.run_sync()
        self.assertEqual(self.accounts.name, "Alice")
        self.assertEqual(self.icon_bytes(), IMG_A)

    def test_icon_deleted_behind_our_back_is_restored(self):
        self.run_sync()
        self.accounts.store.unlink()
        self.run_sync()
        self.assertEqual(self.icon_bytes(), IMG_A)

    def test_face_deleted_is_restored(self):
        self.run_sync()
        self.paths.face.unlink()
        self.run_sync()
        self.assertEqual(self.paths.face.read_bytes(), IMG_A)

    def test_unreadable_icon_is_not_rewritten_every_run(self):
        self.run_sync()
        self.accounts.writes.clear()
        with mock.patch("atmosphere_desktop.sync.file_sha256",
                        side_effect=lambda p: None if str(p) == self.accounts.icon else sha256(Path(p).read_bytes())):
            r = self.run_sync()
        self.assertEqual((r.changes, self.accounts.writes), ([], []))

    def test_corrupt_state_file_recovers(self):
        self.run_sync()
        self.paths.state_file.write_text("{not json")
        r = self.run_sync()
        self.assertEqual(r.errors, [])
        self.assertEqual(load_state(self.paths)["avatar_cid"], "bafkreiaaaaaaaa")


class AvatarRemoval(Base):
    def test_removed_avatar_clears_only_our_picture(self):
        self.run_sync()
        self.client.cid = None
        self.run_sync()
        self.assertEqual(self.accounts.icon, "")
        self.assertFalse(self.paths.face.exists())
        self.assertFalse(self.paths.face_icon.is_symlink())
        self.assertNotIn("avatar_cid", load_state(self.paths))

    def test_removed_avatar_keeps_users_own_picture(self):
        self.run_sync()
        self.accounts.store.write_bytes(IMG_B)
        self.paths.face.write_bytes(IMG_B)
        self.client.cid = None
        self.run_sync()
        self.assertEqual(self.icon_bytes(), IMG_B)
        self.assertEqual(self.paths.face.read_bytes(), IMG_B)

    def test_no_avatar_ever_leaves_picture_alone(self):
        self.accounts.store.write_bytes(IMG_B)
        self.accounts.icon = str(self.accounts.store)
        self.client.cid = None
        r = self.run_sync()
        self.assertEqual(r.changes, ["real name -> 'Alice'"])

    def test_deactivated_account_clears_nothing(self):
        self.run_sync()
        self.client.fail_profile = AccountInactive("account is deactivated")
        with self.assertRaises(TemporaryError):
            self.run_sync()
        self.assertEqual(self.icon_bytes(), IMG_A)
        self.assertEqual(self.paths.face.read_bytes(), IMG_A)
        self.assertEqual(load_state(self.paths)["avatar_cid"], "bafkreiaaaaaaaa")

    def test_avatar_blob_fetch_failure_changes_nothing(self):
        self.run_sync()
        self.client.cid = "bafkreibbbbbbbb"
        self.client.fail_avatar = NetworkError("connection reset")
        with self.assertRaises(NetworkError):
            self.run_sync()
        self.assertEqual(self.icon_bytes(), IMG_A)
        self.assertEqual(load_state(self.paths)["avatar_cid"], "bafkreiaaaaaaaa")


class Names(Base):
    def test_normalise(self):
        cases = {
            "Smith, John": "Smith John",
            "Ewan: dev": "Ewan dev",
            "line1\nline2": "line1 line2",
            "tab\there\r\n": "tab here",
            "a b c\u0085d": "a b c d",
            "‮evil‬ name": "evil name",
            "  spaced   out  ": "spaced out",
            "🦋 Émilie 👩‍💻": "🦋 Émilie 👩‍💻",  # ZWJ emoji sequences survive
            ",,::": None,
            "": None,
            None: None,
        }
        for raw, want in cases.items():
            self.assertEqual(normalise_name(raw), want, repr(raw))

    def test_comma_name_syncs_and_is_idempotent(self):
        self.client.name = "Smith, John"
        r = self.run_sync()
        self.assertEqual(r.errors, [])
        self.assertEqual(self.accounts.name, "Smith John")
        self.accounts.writes.clear()
        self.assertEqual(self.run_sync().changes, [])

    def test_empty_display_name_leaves_real_name(self):
        self.accounts.name = "Existing"
        self.client.name = "   "
        self.run_sync()
        self.assertEqual(self.accounts.name, "Existing")

    def test_very_long_name_is_passed_through(self):
        self.client.name = "x" * 700
        self.assertEqual(self.run_sync().errors, [])


class PartialFailure(Base):
    def test_name_refused_picture_still_syncs(self):
        self.accounts.deny.add("SetRealName")
        r = self.run_sync()
        self.assertEqual(len(r.errors), 1)
        self.assertEqual(self.icon_bytes(), IMG_A)

    def test_picture_refused_name_still_syncs_and_retries(self):
        self.accounts.deny.add("SetIconFile")
        r = self.run_sync()
        self.assertEqual(self.accounts.name, "Alice")
        self.assertEqual(len(r.errors), 1)
        self.assertNotIn("avatar_cid", load_state(self.paths), "must retry next time")
        self.accounts.deny.clear()
        self.run_sync()
        self.assertEqual(self.icon_bytes(), IMG_A)

    def test_bad_image_does_not_block_name(self):
        self.client.data = b"<html>error page</html>"
        r = self.run_sync()
        self.assertEqual(self.accounts.name, "Alice")
        self.assertIsInstance(r.errors[0], SyncError)
        self.assertEqual(self.accounts.icon, "")

    def test_truncated_image_rejected(self):
        self.client.data = IMG_A[:-20]
        r = self.run_sync()
        self.assertTrue(r.errors)
        self.assertEqual(self.accounts.icon, "")

    def test_no_accountsservice_writes_face_only(self):
        r = self.run_sync(accounts=None)
        self.assertEqual(self.paths.face.read_bytes(), IMG_A)
        self.assertTrue(r.warnings)
        self.assertEqual(r.errors, [])
        self.assertEqual(self.run_sync(accounts=None).changes, [])

    def test_face_is_a_directory(self):
        self.paths.face.mkdir()
        r = self.run_sync()
        self.assertEqual(self.icon_bytes(), IMG_A)
        self.assertTrue(self.paths.face.is_dir())
        self.assertEqual(len(r.errors), 1)

    def test_face_symlink_is_replaced_not_written_through(self):
        target = self.root / "elsewhere.png"
        target.write_bytes(IMG_B)
        self.paths.face.symlink_to(target)
        self.run_sync()
        self.assertEqual(target.read_bytes(), IMG_B)
        self.assertFalse(self.paths.face.is_symlink())
        self.assertTrue((self.paths.home / ".face.before-atmosphere-desktop").is_symlink())

    def test_existing_face_is_backed_up_once(self):
        self.paths.face.write_bytes(IMG_B)
        self.run_sync()
        self.client.cid, self.client.data = "bafkreibbbbbbbb", png((0, 255, 0))
        self.run_sync()
        self.assertEqual((self.paths.home / ".face.before-atmosphere-desktop").read_bytes(), IMG_B)

    @unittest.skipIf(os.geteuid() == 0, "root ignores permissions")
    def test_read_only_home(self):
        self.paths.home.chmod(0o555)
        try:
            r = self.run_sync()
        finally:
            self.paths.home.chmod(0o755)
        self.assertEqual(self.icon_bytes(), IMG_A)
        self.assertTrue(any(isinstance(e, LocalWriteError) for e in r.errors))
        self.assertNotIn("avatar_cid", load_state(self.paths))

    @unittest.skipIf(os.geteuid() == 0, "root ignores permissions")
    def test_read_only_state_dir(self):
        self.paths.state_dir.mkdir()
        self.paths.state_dir.chmod(0o555)
        try:
            with self.assertRaises(LocalWriteError):
                self.run_sync()
        finally:
            self.paths.state_dir.chmod(0o755)

    def test_disk_full_while_saving_state(self):
        real = os.replace

        def replace(src, dst):
            if str(dst).endswith("state.json"):
                raise OSError(28, "No space left on device")
            return real(src, dst)

        with mock.patch("atmosphere_desktop.sync.os.replace", side_effect=replace):
            r = self.run_sync()
        self.assertTrue(any("No space" in str(e) for e in r.errors))
        self.assertEqual(self.icon_bytes(), IMG_A)
        self.assertEqual(list(self.paths.state_dir.glob(".state.json.*")), [], "temp file cleaned up")


class Concurrency(Base):
    def test_second_concurrent_sync_backs_off(self):
        started, release = threading.Event(), threading.Event()
        orig = self.client.profile

        def slow(ident):
            started.set()
            release.wait(5)
            return orig(ident)

        self.client.profile = slow
        t = threading.Thread(target=self.run_sync)
        t.start()
        started.wait(5)
        try:
            with self.assertRaises(TemporaryError):
                sync(DID, FakeClient(), self.accounts, self.paths)
        finally:
            release.set()
            t.join()
        self.assertEqual(self.accounts.name, "Alice")


class Images(unittest.TestCase):
    def test_fallback_checks_without_pixbuf(self):
        from atmosphere_desktop.sync import _check_without_pixbuf

        self.assertEqual(_check_without_pixbuf(IMG_A), IMG_A)
        for bad in (IMG_A[:-12], b"GIF89a....", b"\xff\xd8\xff\xe0 no end marker", b"RIFF\x00\x00\x00\x00WEBP"):
            with self.assertRaises(SyncError, msg=repr(bad[:12])):
                _check_without_pixbuf(bad)

    @unittest.skipUnless(HAVE_PIXBUF, "GdkPixbuf not installed")
    def test_pixbuf_converts_and_rejects(self):
        from gi.repository import GdkPixbuf

        pix = GdkPixbuf.Pixbuf.new(GdkPixbuf.Colorspace.RGB, False, 8, 2000, 1000)
        pix.fill(0x336699FF)
        ok, bmp = pix.save_to_bufferv("bmp", [], [])  # a format Bluesky never serves
        out = prepare_image(bytes(bmp))
        self.assertTrue(out.startswith(b"\x89PNG"))
        loader = GdkPixbuf.PixbufLoader()
        loader.write(out)
        loader.close()
        self.assertEqual((loader.get_pixbuf().get_width(), loader.get_pixbuf().get_height()), (512, 256))
        self.assertEqual(prepare_image(IMG_A), IMG_A, "good small PNG passes through untouched")
        with self.assertRaises(SyncError):
            prepare_image(IMG_A[:-20])


if __name__ == "__main__":
    unittest.main()
