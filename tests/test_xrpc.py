"""The generic XRPC wrapper over libwolfram's transport.

Each test runs a small local HTTP server, so nothing leaves the machine. The
tests need libwolfram; without it they are skipped, as in test_wolfram.py.
"""

import json
import threading
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit

from atmosphere_desktop import wolfram, xrpc


DID = "did:plc:testuser000000000000000"


class _Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):  # keep test output quiet
        pass

    def _send(self, status, body: bytes, ctype="application/json"):
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        url = urlsplit(self.path)
        nsid = url.path.rsplit("/", 1)[-1]
        if nsid == "app.test.echo":
            body = json.dumps({"query": parse_qs(url.query, keep_blank_values=True),
                               "auth": self.headers.get("Authorization")}).encode()
            return self._send(200, body)
        if nsid == "app.test.fail":
            return self._send(400, json.dumps({"error": "InvalidRequest",
                                               "message": "no such thing"}).encode())
        if nsid == "app.test.proxy":
            return self._send(200, json.dumps({"proxy": self.headers.get("atproto-proxy")}).encode())
        if nsid == "app.test.guarded":
            if self.headers.get("Authorization") != "Bearer a2":
                return self._send(400, json.dumps({"error": "ExpiredToken",
                                                   "message": "Token has expired"}).encode())
            return self._send(200, json.dumps({"ok": True}).encode())
        if nsid == "app.test.html":
            return self._send(200, b"<html>not json</html>", ctype="text/html")
        self._send(404, b'{"error":"MethodNotImplemented"}')

    def do_POST(self):
        length = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(length)
        nsid = urlsplit(self.path).path.rsplit("/", 1)[-1]
        if nsid == "app.test.post":
            return self._send(200, json.dumps({"echo": json.loads(raw),
                                               "auth": self.headers.get("Authorization")}).encode())
        if nsid == "com.atproto.server.createSession":
            body = json.loads(raw)
            if body.get("password") != "app-pass":
                return self._send(401, json.dumps({"error": "AuthenticationRequired"}).encode())
            return self._send(200, json.dumps({"did": DID, "accessJwt": "a1",
                                               "refreshJwt": "r1"}).encode())
        if nsid == "com.atproto.server.refreshSession":
            if self.headers.get("Authorization") != "Bearer r1":
                return self._send(400, json.dumps({"error": "InvalidToken"}).encode())
            return self._send(200, json.dumps({"did": DID, "accessJwt": "a2",
                                               "refreshJwt": "r2"}).encode())
        if nsid == "com.atproto.repo.uploadBlob":
            ctype = self.headers.get("Content-Type")
            return self._send(200, json.dumps({"blob": {"size": len(raw), "mimeType": ctype}}).encode())
        self._send(404, b'{"error":"MethodNotImplemented"}')


@unittest.skipUnless(wolfram.available(), "libwolfram not installed")
class XrpcTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), _Handler)
        cls.thread = threading.Thread(target=cls.server.serve_forever, daemon=True)
        cls.thread.start()
        cls.base = f"http://127.0.0.1:{cls.server.server_address[1]}"

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()

    def setUp(self):
        self.client = xrpc.Xrpc(self.base)

    def tearDown(self):
        self.client.close()

    def test_query_passes_repeated_and_boolean_params(self):
        out = self.client.query("app.test.echo", {"actor": "alice", "tag": ["a", "b"],
                                                  "flag": True, "skip": None})
        self.assertEqual(out["query"]["actor"], ["alice"])
        self.assertEqual(out["query"]["tag"], ["a", "b"])
        self.assertEqual(out["query"]["flag"], ["true"])
        self.assertNotIn("skip", out["query"])

    def test_procedure_sends_json_body(self):
        out = self.client.procedure("app.test.post", {"text": "hello", "n": 3})
        self.assertEqual(out["echo"], {"text": "hello", "n": 3})

    def test_bearer_token_is_attached_and_cleared(self):
        self.client.set_bearer("tok123")
        self.assertEqual(self.client.query("app.test.echo")["auth"], "Bearer tok123")
        self.client.set_bearer(None)
        self.assertIsNone(self.client.query("app.test.echo")["auth"])

    def test_upload_blob_sends_raw_bytes_and_mime(self):
        out = self.client.upload_blob(b"\x89PNG\r\n", "image/png")
        self.assertEqual(out["blob"], {"size": 6, "mimeType": "image/png"})

    def test_error_envelope_becomes_xrpc_error(self):
        with self.assertRaises(xrpc.XrpcError) as ctx:
            self.client.query("app.test.fail")
        self.assertEqual(ctx.exception.status, 400)
        self.assertEqual(ctx.exception.message, "no such thing")

    def test_non_json_success_body_is_an_error(self):
        with self.assertRaises(xrpc.XrpcError):
            self.client.query("app.test.html")

    def test_unreachable_server_is_an_error_not_a_crash(self):
        dead = xrpc.Xrpc("http://127.0.0.1:9")
        try:
            with self.assertRaises(xrpc.XrpcError):
                dead.query("app.test.echo")
        finally:
            dead.close()


class _MemoryStore:
    def __init__(self):
        self.data = {}

    def load(self, did):
        return self.data.get(did)

    def save(self, did, secret):
        self.data[did] = dict(secret)

    def clear(self, did):
        self.data.pop(did, None)


@unittest.skipUnless(wolfram.available(), "libwolfram not installed")
class WolframPdsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), _Handler)
        cls.thread = threading.Thread(target=cls.server.serve_forever, daemon=True)
        cls.thread.start()
        cls.base = f"http://127.0.0.1:{cls.server.server_address[1]}"

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()

    def setUp(self):
        self.pds = xrpc.WolframPds()

    def tearDown(self):
        self.pds.close()

    def test_json_request_maps_query_auth_and_proxy(self):
        out = self.pds.json_request(f"{self.base}/xrpc/app.test.echo?actor=alice&tag=a&tag=b",
                                    headers={"Authorization": "Bearer tok9"})
        self.assertEqual(out["query"], {"actor": ["alice"], "tag": ["a", "b"]})
        self.assertEqual(out["auth"], "Bearer tok9")
        out = self.pds.json_request(f"{self.base}/xrpc/app.test.proxy",
                                    headers={"atproto-proxy": "did:web:api.bsky.app#bsky_appview"})
        self.assertEqual(out["proxy"], "did:web:api.bsky.app#bsky_appview")

    def test_json_request_posts_body(self):
        out = self.pds.json_request(f"{self.base}/xrpc/app.test.post", body={"x": 1})
        self.assertEqual(out["echo"], {"x": 1})

    def test_error_becomes_the_client_error_type_with_its_name(self):
        from atmosphere_desktop.atproto import XrpcError as AtError
        with self.assertRaises(AtError) as ctx:
            self.pds.json_request(f"{self.base}/xrpc/app.test.fail")
        self.assertEqual(ctx.exception.status, 400)
        self.assertEqual(ctx.exception.error, "InvalidRequest")

    def test_session_logs_in_calls_and_renews_an_expired_token(self):
        from atmosphere_desktop import session as sess
        from atmosphere_desktop.atproto import Client, Identity

        ident = Identity(did=DID, handle="user.test", pds=self.base)
        store = _MemoryStore()
        real = Client(plc_url="http://127.0.0.1:1", resolver_url=None)
        s = sess.Session.login(real, ident, "app-pass", store)
        self.assertIsInstance(s.http, xrpc.WolframPds)
        # the guarded call needs a2; the stored access token a1 is treated as expired
        self.assertEqual(s.call("app.test.guarded"), {"ok": True})
        self.assertEqual(store.load(DID)["refreshJwt"], "r2")
        s.logout()
        self.assertIsNone(store.load(DID))


class XrpcAbsenceTests(unittest.TestCase):
    @unittest.skipIf(wolfram.available(), "only meaningful without libwolfram")
    def test_construction_fails_clearly_without_library(self):
        with self.assertRaises(wolfram.WolframError):
            xrpc.Xrpc("http://127.0.0.1:1")


if __name__ == "__main__":
    unittest.main()
