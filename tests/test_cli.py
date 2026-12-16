import io
import json
import os
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from unittest import mock

from atmosphere_desktop import cli
from atmosphere_desktop.atproto import Identity, NetworkError, ProfileError

DID = "did:plc:aaaaaaaaaaaaaaaaaaaaaaaa"


class RequiresWolfram(unittest.TestCase):
    def test_missing_library_is_a_clear_config_error(self):
        err = io.StringIO()
        with mock.patch.object(cli.wolfram, "available", return_value=False), \
             mock.patch.object(cli.wolfram, "unavailable_reason", return_value="libwolfram not found"), \
             redirect_stderr(err):
            code = cli.main(["status"])
        self.assertEqual(code, cli.EX_CONFIG)
        self.assertIn("libwolfram is required", err.getvalue())
        self.assertIn("ATMOSPHERE_WOLFRAM_LIB", err.getvalue())


class SetCommand(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.env = mock.patch.dict(os.environ, {"XDG_CONFIG_HOME": self.tmp.name, "XDG_STATE_HOME": self.tmp.name})
        self.env.start()

    def tearDown(self):
        self.env.stop()
        self.tmp.cleanup()

    def run_set(self, actor, resolve=None, resolve_did=None):
        ident = Identity(DID, "alice.test", "https://pds.test")
        out, err = io.StringIO(), io.StringIO()
        with mock.patch.object(cli.Client, "resolve", side_effect=resolve or (lambda a: ident)) as r, \
             mock.patch.object(cli.Client, "resolve_did", side_effect=resolve_did or (lambda d: ident)) as rd, \
             redirect_stdout(out), redirect_stderr(err):
            code = cli.main(["set", actor])
        return code, out.getvalue() + err.getvalue(), r, rd

    def saved(self):
        with open(cli.config_path()) as f:
            return json.load(f)

    def test_did_needs_no_handle_lookup(self):
        code, out, resolve, resolve_did = self.run_set(DID)
        self.assertEqual(code, 0)
        resolve.assert_not_called()
        resolve_did.assert_called_once_with(DID)
        self.assertEqual(self.saved()["did"], DID)

    def test_handle_is_resolved_when_possible(self):
        code, out, resolve, _ = self.run_set("@alice.test")
        self.assertEqual(code, 0)
        resolve.assert_called_once_with("alice.test")
        self.assertEqual(self.saved()["did"], DID, "the DID is stored, never the handle")

    def test_unresolvable_handle_asks_for_did(self):
        code, out, _, _ = self.run_set("alice.test", resolve=ProfileError("host not found"))
        self.assertEqual(code, cli.EX_USAGE)
        self.assertIn("Give your account's DID instead", out)
        self.assertFalse(os.path.exists(cli.config_path()))

    def test_handle_lookup_offline_is_temporary(self):
        code, out, _, _ = self.run_set("alice.test", resolve=NetworkError("offline"))
        self.assertEqual(code, cli.EX_TEMPFAIL)
        self.assertIn("DID", out)

    def test_legacy_config_is_still_used(self):
        legacy = os.path.join(self.tmp.name, "atproto-user-sync")
        os.makedirs(legacy)
        with open(os.path.join(legacy, "config.json"), "w") as f:
            json.dump({"did": DID}, f)
        self.assertEqual(cli.config_path(), cli.Path(legacy) / "config.json")
        self.assertEqual(cli.load_config()["did"], DID)

    def test_malformed_did(self):
        code, out, _, rd = self.run_set("did:plc:short")
        self.assertEqual(code, cli.EX_USAGE)
        rd.assert_not_called()


class NotificationSettings(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.env = mock.patch.dict(os.environ, {"XDG_CONFIG_HOME": self.tmp.name, "XDG_STATE_HOME": self.tmp.name})
        self.env.start()

    def tearDown(self):
        self.env.stop()
        self.tmp.cleanup()

    def run_cli(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = cli.main(["notifications", *argv])
        return code, out.getvalue() + err.getvalue()

    def test_types_are_saved_and_reported(self):
        self.assertEqual(self.run_cli("disable", "likes")[0], 0)
        self.assertEqual(cli.load_config()["notification_types"], {"likes": False})
        code, out = self.run_cli("status")
        self.assertIn("likes: off", out)
        self.assertIn("mentions: on", out)
        self.assertIn("quiet hours: off", out)
        self.run_cli("enable", "likes")
        self.assertIn("likes: on", self.run_cli("status")[1])

    def test_bad_type_arguments_are_refused(self):
        for argv in (("disable",), ("disable", "lieks"), ("status", "likes")):
            self.assertEqual(self.run_cli(*argv)[0], cli.EX_USAGE, argv)
        self.assertEqual(cli.load_config(), {})

    def test_poller_holds_for_the_daemon_but_not_for_check(self):
        always = {"quiet_hours": {"start": "00:00", "end": "23:59"}}
        cli.save_config(always)
        seen = []
        with mock.patch.object(cli, "open_session"), \
             mock.patch("atmosphere_desktop.notify.in_quiet_hours", side_effect=lambda c: "quiet_hours" in c), \
             mock.patch("atmosphere_desktop.notify.poll", side_effect=lambda *a, **k: seen.append(k["hold"])):
            args = mock.Mock()
            cli.notification_poller(args, always, print)()  # "check": nothing holds
            cli.notification_poller(args, always, print, lambda: False)()  # quiet hours
            cli.save_config({})
            cli.notification_poller(args, {}, print, lambda: True)()  # Do Not Disturb
            cli.notification_poller(args, {}, print, lambda: False)()
        self.assertEqual(seen, [False, True, True, False])

    def test_poller_passes_on_the_settings_saved_since_it_started(self):
        seen = []
        with mock.patch.object(cli, "open_session"), \
             mock.patch("atmosphere_desktop.notify.poll", side_effect=lambda *a, **k: seen.append((a[4], k))):
            check = cli.notification_poller(mock.Mock(), {}, print, lambda: True)
            cli.save_config({"notification_types": {"likes": False}, "held_notifications": "drop"})
            check()
            cli.notification_poller(mock.Mock(), {}, print)()  # "check" never drops
        self.assertIn("like", seen[0][0])
        self.assertEqual(seen[0][1], {"hold": True, "drop": True, "did": None})
        self.assertEqual(seen[1][1], {"hold": False, "drop": False, "did": None})

    def test_daemon_asks_the_notifier_about_do_not_disturb(self):
        with mock.patch("atmosphere_desktop.notify.DesktopNotifier") as notifier, \
             mock.patch("atmosphere_desktop.daemon.Daemon") as daemon, \
             mock.patch.object(cli, "notification_poller") as poller:
            daemon.return_value.run.return_value = 0
            cli.save_config({"notifications": True})
            self.assertEqual(cli.main(["daemon"]), 0)
        self.assertIs(poller.call_args[0][3], notifier.return_value.do_not_disturb)

    def test_logout_and_unlink_erase_held_notifications(self):
        from atmosphere_desktop.notify import Cursor, Item

        cursor = Cursor(cli.Paths.default().state_dir / "notifications.json")
        item = Item("Bob mentioned you", "secret", None, "2026-12-15T10:00:00Z", "mention")
        for argv in (["logout"], ["unlink"]):
            cli.save_config({"did": DID})
            with cursor.locked():
                cursor.save_held(item.indexed_at, {"mention": 1}, [item])
            with mock.patch.object(cli, "open_session"), redirect_stdout(io.StringIO()):
                self.assertEqual(cli.main(argv), 0)
            self.assertNotIn("secret", cursor.path.read_text(), argv)

    def test_daemon_sees_changes_and_keeps_the_last_good_config(self):
        cli.save_config({"notification_types": {"likes": False}})
        current = cli.current_config({})
        self.assertEqual(current["notification_types"], {"likes": False})
        cli.config_path().write_text("{half")
        self.assertEqual(cli.current_config(current), current)


if __name__ == "__main__":
    unittest.main()
