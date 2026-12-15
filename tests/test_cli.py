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


class SetCommand(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.env = mock.patch.dict(os.environ, {"XDG_CONFIG_HOME": self.tmp.name})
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


if __name__ == "__main__":
    unittest.main()
