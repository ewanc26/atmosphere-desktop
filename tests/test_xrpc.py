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


class XrpcAbsenceTests(unittest.TestCase):
    @unittest.skipIf(wolfram.available(), "only meaningful without libwolfram")
    def test_construction_fails_clearly_without_library(self):
        with self.assertRaises(wolfram.WolframError):
            xrpc.Xrpc("http://127.0.0.1:1")


if __name__ == "__main__":
    unittest.main()
