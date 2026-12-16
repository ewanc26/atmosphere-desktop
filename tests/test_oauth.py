"""Tests for OAuth sign-in and DPoP calls.

These use no network and do not need libwolfram: Wolfram's calls are mocked
where they run, and the live sign-in is tested in the VMs (tests/e2e/README.md).
"""

import unittest
import urllib.parse
import urllib.request
from types import SimpleNamespace
from unittest import mock

from atmosphere_desktop import oauth
from atmosphere_desktop.atproto import Client, Identity, ProfileError, XrpcError
from atmosphere_desktop.keyring import MemoryStore
from atmosphere_desktop.session import Session, open_session

DID = "did:plc:abcdefghijklmnopqrstuvwx"
IDENT = Identity(did=DID, handle="alice.test", pds="https://pds.test")


class LoopbackIdsTests(unittest.TestCase):

    def test_client_id_carries_the_redirect_and_scope(self):
        client_id, redirect = oauth.loopback_ids(43123)
        self.assertEqual(redirect, "http://127.0.0.1:43123/callback")
        query = dict(urllib.parse.parse_qsl(urllib.parse.urlsplit(client_id).query))
        self.assertEqual(urllib.parse.urlsplit(client_id).hostname, "localhost")
        self.assertEqual(query["redirect_uri"], redirect)
        self.assertEqual(query["scope"], oauth.SCOPE)


class CallbackServerTests(unittest.TestCase):

    def test_the_redirect_parameters_are_returned(self):
        server = oauth.CallbackServer()
        try:
            url = f"http://127.0.0.1:{server.port}/callback?code=abc&state=xyz&iss=https%3A%2F%2Fpds.test"
            with urllib.request.urlopen(url, timeout=5) as resp:
                self.assertEqual(resp.status, 200)
                self.assertIn(b"You can close this window", resp.read())
            params = server.wait(5)
        finally:
            server.close()
        self.assertEqual(params, {"code": "abc", "state": "xyz", "iss": "https://pds.test"})

    def test_other_paths_are_refused(self):
        server = oauth.CallbackServer()
        try:
            with self.assertRaises(urllib.error.HTTPError) as ctx:
                urllib.request.urlopen(f"http://127.0.0.1:{server.port}/elsewhere", timeout=5)
            self.assertEqual(ctx.exception.code, 404)
            self.assertIsNone(server.wait(0.1))
        finally:
            server.close()

    def test_no_redirect_times_out_to_none(self):
        server = oauth.CallbackServer()
        try:
            self.assertIsNone(server.wait(0.05))
        finally:
            server.close()


def _oauth_secret(session_json="{}"):
    return {oauth.SECRET_KEY: {"session": session_json, "server": "{}", "client_id": "c"}}


class OAuthSessionCallTests(unittest.TestCase):

    def _session(self, client):
        store = MemoryStore()
        store.save(DID, _oauth_secret())
        return oauth.OAuthSession(client, IDENT, store, _oauth_secret(), "did:web:appview#bsky")

    def test_a_request_carries_a_dpop_proof_for_its_url_and_token(self):
        client = Client()
        client.json_request = mock.Mock(return_value={"ok": True})
        session = self._session(client)
        fake = SimpleNamespace(access_token=b"tok", dpop_key=None)
        with mock.patch.object(oauth.OAuthSession, "_refresh_if_due"), \
             mock.patch("atmosphere_desktop.oauth.wolfram.session_from_json", return_value=fake), \
             mock.patch("atmosphere_desktop.oauth.wolfram.session_free"), \
             mock.patch("atmosphere_desktop.oauth.wolfram.dpop_proof", return_value="PROOF") as proof:
            self.assertEqual(session.call("app.test.query", {"a": "1"}), {"ok": True})
        url = client.json_request.call_args.args[0]
        self.assertEqual(url, f"{IDENT.pds}/xrpc/app.test.query?a=1")
        headers = client.json_request.call_args.kwargs["headers"]
        self.assertEqual(headers["Authorization"], "DPoP tok")
        self.assertEqual(headers["DPoP"], "PROOF")
        # the proof is for the URL without its query, and carries the token
        self.assertEqual(proof.call_args.args[1], "GET")
        self.assertEqual(proof.call_args.args[2], f"{IDENT.pds}/xrpc/app.test.query")
        self.assertEqual(proof.call_args.kwargs["access_token"], "tok")

    def test_a_nonce_challenge_is_retried_once_with_the_nonce(self):
        responses = [XrpcError("use_dpop_nonce", 401, "use_dpop_nonce"), {"ok": True}]
        client = Client()

        def fake_json(url, **kwargs):
            r = responses.pop(0)
            if isinstance(r, Exception):
                r.headers = {"dpop-nonce": "n-1"}
                raise r
            return r

        client.json_request = mock.Mock(side_effect=fake_json)
        session = self._session(client)
        fake = SimpleNamespace(access_token=b"tok", dpop_key=None)
        with mock.patch.object(oauth.OAuthSession, "_refresh_if_due"), \
             mock.patch("atmosphere_desktop.oauth.wolfram.session_from_json", return_value=fake), \
             mock.patch("atmosphere_desktop.oauth.wolfram.session_free"), \
             mock.patch("atmosphere_desktop.oauth.wolfram.dpop_proof", return_value="P") as proof:
            self.assertEqual(session.call("app.test.query"), {"ok": True})
        self.assertEqual(client.json_request.call_count, 2)
        self.assertIsNone(proof.call_args_list[0].kwargs["nonce"])
        self.assertEqual(proof.call_args_list[1].kwargs["nonce"], "n-1")

    def test_other_errors_are_not_retried_as_nonce_challenges(self):
        client = Client()
        err = XrpcError("bad", 400, "InvalidRequest")
        client.json_request = mock.Mock(side_effect=err)
        session = self._session(client)
        fake = SimpleNamespace(access_token=b"tok", dpop_key=None)
        with mock.patch.object(oauth.OAuthSession, "_refresh_if_due"), \
             mock.patch("atmosphere_desktop.oauth.wolfram.session_from_json", return_value=fake), \
             mock.patch("atmosphere_desktop.oauth.wolfram.session_free"), \
             mock.patch("atmosphere_desktop.oauth.wolfram.dpop_proof", return_value="P"):
            with self.assertRaises(XrpcError):
                session.call("app.test.query")
        self.assertEqual(client.json_request.call_count, 1)


class RefreshTests(unittest.TestCase):

    def _refresh(self, status, last_error, plc_url=None):
        store = MemoryStore()
        store.save(DID, _oauth_secret())
        client = Client(plc_url=plc_url) if plc_url else Client()
        session = oauth.OAuthSession(client, IDENT, store, _oauth_secret(), "x")
        lib = mock.Mock()
        lib.wf_oauth_session_refresh.return_value = status
        lib.wf_xrpc_last_error.return_value = last_error
        expired = SimpleNamespace(expires_at=0)
        with mock.patch("atmosphere_desktop.oauth.wolfram._lib_or_raise", return_value=lib), \
             mock.patch("atmosphere_desktop.oauth.wolfram.session_from_json", return_value=expired), \
             mock.patch("atmosphere_desktop.oauth.wolfram.parse_server_metadata"), \
             mock.patch("atmosphere_desktop.oauth.wolfram.session_free"), \
             mock.patch("atmosphere_desktop.oauth.wolfram.set_plc_directory") as plc, \
             mock.patch("atmosphere_desktop.oauth.ctypes.byref", side_effect=lambda o: o):
            with self.assertRaises(oauth.OAuthError) as cm:
                session._refresh_if_due()
        self.plc = plc
        return str(cm.exception), lib

    def test_a_refresh_uses_the_configured_plc_directory(self):
        self._refresh(4, None, plc_url="https://plc.sandbox.test")
        self.plc.assert_called_once_with("https://plc.sandbox.test")

    def test_a_failed_refresh_names_the_servers_error(self):
        message, lib = self._refresh(4, b"invalid_grant")
        self.assertIn("wolfram status 4: invalid_grant", message)
        # the code is read before the transport is freed
        lib.wf_xrpc_client_free.assert_called_once()

    def test_without_a_server_error_only_the_status_is_shown(self):
        message, _ = self._refresh(4, None)
        self.assertIn("(wolfram status 4)", message)


class LogoutTests(unittest.TestCase):

    def test_a_failed_revocation_still_clears_the_local_session(self):
        store = MemoryStore()
        store.save(DID, _oauth_secret())
        session = oauth.OAuthSession(Client(), IDENT, store, _oauth_secret(), "x")
        with mock.patch.object(oauth.OAuthSession, "_revoke", side_effect=ProfileError("offline")):
            session.logout()
        self.assertIsNone(store.load(DID))


class SessionDispatchTests(unittest.TestCase):

    def test_a_stored_oauth_session_opens_an_oauth_session(self):
        store = MemoryStore()
        store.save(DID, _oauth_secret())
        self.assertIsInstance(open_session(Client(), IDENT, store), oauth.OAuthSession)

    def test_otherwise_the_app_password_session_opens(self):
        store = MemoryStore()
        store.save(DID, {"password": "x", "accessJwt": "a", "refreshJwt": "r"})
        self.assertIsInstance(open_session(Client(), IDENT, store), Session)

    def test_neither_kind_is_signed_in(self):
        from atmosphere_desktop.session import AuthError
        with self.assertRaises(AuthError):
            open_session(Client(), IDENT, MemoryStore())


if __name__ == "__main__":
    unittest.main()
