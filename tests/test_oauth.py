"""Tests for OAuth sign-in and DPoP calls.

The calls run against real libwolfram and a PDS on 127.0.0.1; the live sign-in
is tested in the VMs (tests/e2e/README.md).
"""

import base64
import ctypes
import json
import threading
import time
import unittest
import urllib.parse
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from types import SimpleNamespace
from unittest import mock

from atmosphere_desktop import oauth, wolfram
from atmosphere_desktop.atproto import Client, Identity, NetworkError, ProfileError, XrpcError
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


class _FakePDS(BaseHTTPRequestHandler):
    """Records each request; answers from `server.replies` (status, headers, body)."""

    def log_message(self, *a):
        pass

    def _serve(self):
        size = int(self.headers.get("Content-Length") or 0)
        self.server.seen.append(SimpleNamespace(method=self.command, path=self.path,
                                                headers=self.headers,
                                                body=self.rfile.read(size)))
        status, headers, body = self.server.replies.pop(0) if self.server.replies else (200, {}, b"{}")
        self.send_response(status)
        for name, value in headers.items():
            self.send_header(name, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    do_GET = do_POST = _serve


def _claims(jwt: str) -> dict:
    part = jwt.split(".")[1]
    return json.loads(base64.urlsafe_b64decode(part + "=" * (-len(part) % 4)))


def _session_json(issuer: str) -> str:
    """A stored OAuth session, built by Wolfram as sign-in would."""
    lib = wolfram._lib_or_raise()
    lib.wf_oauth_session_state_create.restype = ctypes.c_int
    lib.wf_oauth_session_state_create.argtypes = [
        ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p,
        ctypes.POINTER(wolfram.TokenResponse), ctypes.c_char_p, ctypes.c_int64,
        ctypes.POINTER(wolfram.SessionState)]
    key = ctypes.c_void_p()
    assert lib.wf_oauth_dpop_key_generate(ctypes.byref(key)) == 0
    token = wolfram.TokenResponse(access_token=b"tok", token_type=b"DPoP", sub=DID.encode(),
                                  scope=b"atproto", refresh_token=b"ref",
                                  expires_in=3600, expires_in_present=1)
    state = wolfram.SessionState()
    status = lib.wf_oauth_session_state_create(issuer.encode(), issuer.encode(), key,
                                               ctypes.byref(token), None, int(time.time()),
                                               ctypes.byref(state))
    assert status == 0, status
    try:
        return wolfram.session_to_json(state)
    finally:
        wolfram.session_free(state)
        lib.wf_oauth_dpop_key_free(key)


ISSUER = "https://auth.test"
SERVER_DOC = json.dumps({
    "issuer": ISSUER, "authorization_endpoint": f"{ISSUER}/authorize",
    "token_endpoint": f"{ISSUER}/token", "pushed_authorization_request_endpoint": f"{ISSUER}/par",
    "response_types_supported": ["code"], "grant_types_supported": ["authorization_code", "refresh_token"],
    "code_challenge_methods_supported": ["S256"],
    "token_endpoint_auth_methods_supported": ["none", "private_key_jwt"],
    "token_endpoint_auth_signing_alg_values_supported": ["ES256"],
    "scopes_supported": ["atproto"], "dpop_signing_alg_values_supported": ["ES256"],
    "authorization_response_iss_parameter_supported": True,
    "require_pushed_authorization_requests": True,
    "client_id_metadata_document_supported": True,
})


class OAuthSessionCallTests(unittest.TestCase):
    """Real libwolfram against a local PDS."""

    def setUp(self):
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), _FakePDS)
        self.server.seen, self.server.replies = [], []
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)
        self.base = f"http://127.0.0.1:{self.server.server_address[1]}"
        real = wolfram.parse_server_metadata
        patch = mock.patch("atmosphere_desktop.oauth.wolfram.parse_server_metadata",
                           side_effect=lambda doc, _: real(doc, ISSUER))
        patch.start()
        self.addCleanup(patch.stop)
        secret = {oauth.SECRET_KEY: {"session": _session_json(ISSUER), "server": SERVER_DOC,
                                     "client_id": "http://localhost"}}
        self.store = MemoryStore()
        self.store.save(DID, secret)
        ident = Identity(did=DID, handle="alice.test", pds=self.base)
        self.session = oauth.OAuthSession(Client(), ident, self.store, secret,
                                          "did:web:appview.test#bsky_appview")
        self.addCleanup(self.session.close)

    def test_a_request_uses_dpop_with_the_token_hash(self):
        self.server.replies = [(200, {}, b'{"ok": true}')]
        self.assertEqual(self.session.call("app.test.query", {"a": "1", "b": [True, "x"]}),
                         {"ok": True})
        req, = self.server.seen
        self.assertEqual((req.method, req.path), ("GET", "/xrpc/app.test.query?a=1&b=true&b=x"))
        self.assertEqual(req.headers["Authorization"], "DPoP tok")
        claims = _claims(req.headers["DPoP"])
        self.assertEqual(claims["htu"], f"{self.base}/xrpc/app.test.query")
        self.assertEqual(claims["htm"], "GET")
        self.assertTrue(claims["ath"])
        self.assertIsNone(req.headers["atproto-proxy"])

    def test_the_nonce_is_retried_and_then_kept(self):
        self.server.replies = [(401, {"DPoP-Nonce": "n-1"}, b'{"error": "use_dpop_nonce"}'),
                               (200, {"DPoP-Nonce": "n-1"}, b"{}"), (200, {}, b"{}")]
        self.session.call("app.test.query")
        self.session.call("app.test.query")
        first, retry, later = [_claims(r.headers["DPoP"]) for r in self.server.seen]
        self.assertNotIn("nonce", first)
        self.assertEqual((retry["nonce"], later["nonce"]), ("n-1", "n-1"))

    def test_appview_calls_are_proxied_and_others_are_not(self):
        self.session.call("app.test.query", appview=True)
        self.session.call("app.test.query")
        self.assertEqual([r.headers["atproto-proxy"] for r in self.server.seen],
                         ["did:web:appview.test#bsky_appview", None])

    def test_procedures_and_uploads_are_posted(self):
        self.session.call("app.test.create", body={"a": 1})
        self.session.call("com.atproto.repo.uploadBlob", data=b"\x00\x01", content_type="image/png")
        create, upload = self.server.seen
        self.assertEqual((create.method, json.loads(create.body)), ("POST", {"a": 1}))
        self.assertEqual((upload.body, upload.headers["Content-Type"]), (b"\x00\x01", "image/png"))
        self.assertEqual(upload.headers["Authorization"], "DPoP tok")

    def test_errors_keep_their_class(self):
        self.server.replies = [(400, {}, b'{"error": "InvalidRequest"}'), (503, {}, b"{}")]
        with self.assertRaises(XrpcError) as cm:
            self.session.call("app.test.query")
        self.assertEqual(cm.exception.error, "InvalidRequest")
        with self.assertRaises(NetworkError):
            self.session.call("app.test.query")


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
