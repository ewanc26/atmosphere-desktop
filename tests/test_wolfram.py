"""Tests for the libwolfram binding.

These need a built libwolfram (set ATMOSPHERE_WOLFRAM_LIB, or install it where
the loader finds it). Without one the tests are skipped, and the app's
app-password path is what runs.
"""

import base64
import ctypes
import json
import time
import unittest
from pathlib import Path

from atmosphere_desktop import wolfram

FIXTURES = Path(__file__).parent / "fixtures"
SERVER_DOC = (FIXTURES / "oauth-authorization-server.json").read_bytes()
ISSUER = json.loads(SERVER_DOC)["issuer"]


def _unpad(segment: str) -> bytes:
    return base64.urlsafe_b64decode(segment + "=" * (-len(segment) % 4))


@unittest.skipUnless(wolfram.available(), "libwolfram not installed")
class WolframBindingTests(unittest.TestCase):

    def test_pkce_pair_has_the_right_lengths(self):
        verifier, challenge = wolfram.pkce()
        self.assertGreaterEqual(len(verifier), 43)
        self.assertEqual(len(challenge), 43)
        self.assertNotEqual(verifier, challenge)

    def test_dpop_proof_carries_method_uri_and_access_token_hash(self):
        lib = wolfram._lib_or_raise()
        key = ctypes.c_void_p()
        self.assertEqual(lib.wf_oauth_dpop_key_generate(ctypes.byref(key)), 0)
        try:
            proof = wolfram.dpop_proof(key, "GET", "https://pds.test/xrpc/x",
                                       access_token="tok", now=1700000000)
        finally:
            lib.wf_oauth_dpop_key_free(key)
        header, claims, _ = proof.split(".")
        self.assertEqual(json.loads(_unpad(header))["typ"], "dpop+jwt")
        body = json.loads(_unpad(claims))
        self.assertEqual(body["htm"], "GET")
        self.assertEqual(body["htu"], "https://pds.test/xrpc/x")
        self.assertEqual(body["iat"], 1700000000)
        self.assertIn("ath", body)

    def test_server_metadata_parses_and_rejects_the_wrong_issuer(self):
        meta = wolfram.Metadata(wolfram.parse_server_metadata(SERVER_DOC, ISSUER))
        self.assertEqual(meta.token_endpoint, f"{ISSUER}/oauth/token")
        self.assertEqual(meta.pushed_authorization_request_endpoint, f"{ISSUER}/oauth/par")
        with self.assertRaises(wolfram.WolframError):
            wolfram.parse_server_metadata(SERVER_DOC, "https://elsewhere.test")

    def test_loopback_client_metadata_matches_its_client_id(self):
        redirect = "http://127.0.0.1:43123/callback"
        client_id = "http://localhost?redirect_uri=http%3A%2F%2F127.0.0.1%3A43123%2Fcallback"
        doc = wolfram.loopback_client_metadata(client_id, redirect, "atproto")
        client = wolfram.parse_client_metadata(doc, client_id)
        self.assertEqual(client.client_id.decode(), client_id)
        with self.assertRaises(wolfram.WolframError):
            wolfram.parse_client_metadata(doc, "http://localhost?other")

    def test_unavailable_library_reports_why(self):
        # Pointing at a missing file must not raise; it must say why.
        import os
        from unittest import mock
        with mock.patch.dict(os.environ, {wolfram.ENV_LIB: "/nonexistent/libwolfram.so"}):
            wolfram._lib, wolfram._load_error = None, None
            self.assertFalse(wolfram.available())
            self.assertIn("cannot load", wolfram.unavailable_reason())
        wolfram._lib, wolfram._load_error = None, None


@unittest.skipUnless(wolfram.available(), "needs libwolfram")
class IdentifierSyntax(unittest.TestCase):
    """The app's DID, handle, NSID and record-key checks are Wolfram's."""

    def test_only_plc_and_web_dids_are_supported(self):
        self.assertTrue(wolfram.did_is_supported("did:plc:abcdefghijklmnopqrstuvwx"))
        self.assertTrue(wolfram.did_is_supported("did:web:example.com"))
        for bad in ("did:key:z6Mkabc", "did:ion:abc", "did:plc:short", "did:plc:ABCDEFGHIJKLMNOPQRSTUVWX",
                    "did:web:a b", "did:web:", "did:plc:abcdefghijklmnopqrstuvw1", None, 42, "did:plc:x\x00y"):
            self.assertFalse(wolfram.did_is_supported(bad), bad)

    def test_handles(self):
        for good in ("alice.test", "Alice.test", "bob.example.com", "xn--nxasmq6b.com"):
            self.assertTrue(wolfram.handle_is_valid(good), good)
        for bad in ("localhost", "-x.test", "user.test.", "a_b.test", None):
            self.assertFalse(wolfram.handle_is_valid(bad), bad)

    def test_nsids_need_three_segments(self):
        self.assertTrue(wolfram.nsid_is_valid("app.bsky.feed.post"))
        self.assertFalse(wolfram.nsid_is_valid("a.b"))
        self.assertFalse(wolfram.nsid_is_valid("app..x"))

    def test_record_keys_refuse_dot_and_dot_dot(self):
        self.assertTrue(wolfram.record_key_is_valid("3kabc"))
        self.assertTrue(wolfram.record_key_is_valid("a:b~c"))
        self.assertFalse(wolfram.record_key_is_valid("."))
        self.assertFalse(wolfram.record_key_is_valid(".."))
        self.assertFalse(wolfram.record_key_is_valid("a/b"))

    def test_aturi_parts_splits_authority_collection_and_key(self):
        self.assertEqual(wolfram.aturi_parts("at://alice.test"), ("alice.test", None, None))
        self.assertEqual(wolfram.aturi_parts("at://did:plc:abcdefghijklmnopqrstuvwx/app.bsky.feed.post/3kabc"),
                         ("did:plc:abcdefghijklmnopqrstuvwx", "app.bsky.feed.post", "3kabc"))

    def test_aturi_parts_refuses_what_wolfram_refuses(self):
        for bad in ("at://", "https://alice.test", "at://alice.test/a.b/c", "at://alice.test/app.bsky.feed.post/.",
                    "at://alice.test/app.bsky.feed.post/a/b", "at://alice.test/app.bsky.feed.post?x=1",
                    "at://alice.test/app.bsky.feed.post/aé", None, 42, "at://alice.test\x00x"):
            self.assertIsNone(wolfram.aturi_parts(bad), bad)

    def test_space_uri_parts_reference_and_record(self):
        space = "did:plc:abcdefghijklmnopqrstuvwx"
        self.assertEqual(wolfram.space_uri_parts(f"at:space/{space}/com.atmoboards.forum/general"),
                         (space, "com.atmoboards.forum", "general", None, None, None))
        self.assertEqual(
            wolfram.space_uri_parts(f"at:space/{space}/com.atmoboards.forum/general/"
                                    f"{space}/com.atmoboards.thread/3mwcj3b6uak2f"),
            (space, "com.atmoboards.forum", "general", space, "com.atmoboards.thread", "3mwcj3b6uak2f"))

    def test_space_uri_parts_refuses_public_and_malformed(self):
        space = "did:plc:abcdefghijklmnopqrstuvwx"
        for bad in ("at://alice.test/app.bsky.feed.post/3kabc", f"at:space/{space}/com.atmoboards.forum",
                    f"at:space/{space}/com.atmoboards.forum/.", f"at:space/{space}/com.atmoboards.forum/general?x=1",
                    f"at:space/{space}/com.atmoboards.forum/general#f", f"at:space/{space}/a.b/general",
                    "at:space/", None):
            self.assertIsNone(wolfram.space_uri_parts(bad), bad)


class WolframAbsenceTests(unittest.TestCase):

    def test_missing_library_is_reported_not_raised(self):
        import os
        from unittest import mock
        with mock.patch.dict(os.environ, {wolfram.ENV_LIB: "/nonexistent/libwolfram.so"}):
            wolfram._lib, wolfram._load_error = None, None
            self.assertFalse(wolfram.available())
            with self.assertRaises(wolfram.WolframError):
                wolfram.pkce()
        wolfram._lib, wolfram._load_error = None, None


if __name__ == "__main__":
    unittest.main()
