import base64
import hashlib
import json
import socket
import threading
import time
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from unittest import mock

from atmosphere_desktop import atproto, wolfram
from atmosphere_desktop.xrpc import HttpFailure, HttpStatus
from atmosphere_desktop.atproto import (AccountInactive, Client, NetworkError, ProfileError, TemporaryError,
                                       XrpcError, _blob_ref, _doc_pds, cid_matches)

DID = "did:plc:aaaaaaaaaaaaaaaaaaaaaaaa"
DOC = {
    "id": DID,
    "alsoKnownAs": ["at://Alice.Test"],
    "service": [
        {"id": "#atproto_pds", "type": "AtprotoPersonalDataServer", "serviceEndpoint": "https://pds.test/"}
    ],
}


def raw_cid(data: bytes) -> str:
    digest = b"\x01\x55\x12\x20" + hashlib.sha256(data).digest()
    return "b" + base64.b32encode(digest).decode().lower().rstrip("=")


def xrpc_err(status, error):
    return XrpcError(f"HTTP {status} {error}", status, error)


class FakeHTTPClient(Client):
    """Routes URL prefixes (longest first) to bytes, or to an exception to raise."""

    def __init__(self, routes, **kw):
        super().__init__(**kw)
        self.routes, self.seen = routes, []

    def _get(self, url, limit):
        self.seen.append(url)
        for prefix in sorted(self.routes, key=len, reverse=True):
            if url.startswith(prefix):
                value = self.routes[prefix]
                if isinstance(value, Exception):
                    raise value
                return value, ""
        raise xrpc_err(404, None)


    def _lookup_handle(self, handle):
        """Stands in for Wolfram's DNS TXT and well-known lookup."""
        url = f"https://{handle}/.well-known/atproto-did"
        try:
            text, _ = self._get(url, 4096)
        except XrpcError:
            return wolfram.WF_NOT_FOUND, None
        except NetworkError:
            return wolfram.WF_NETWORK, None
        did = text.decode().strip()
        return (wolfram.WF_OK, did) if wolfram.did_is_supported(did) else (wolfram.WF_PARSE, None)

    def _lookup_did(self, did):
        """Stands in for Wolfram's DID document fetch."""
        if did.startswith("did:web:"):
            host = did[len("did:web:"):].replace("%3A", ":")
            url = f"https://{host}/.well-known/did.json"
        else:
            url = f"{self.plc_url}/{did}"
        try:
            raw, _ = self._get(url, atproto.MAX_JSON_BYTES)
        except XrpcError as e:
            return wolfram.WF_HTTP, e.status, None, None
        except NetworkError as e:
            return wolfram.WF_NETWORK, 0, None, str(e)
        return wolfram.WF_OK, 0, raw.decode(), None


def client(extra=None, **kw):
    routes = {
        "https://alice.test/.well-known/atproto-did": DID.encode(),
        f"https://plc.directory/{DID}": json.dumps(DOC).encode(),
    }
    routes.update(extra or {})
    return FakeHTTPClient(routes, **kw)


class Parsing(unittest.TestCase):
    def test_blob_ref(self):
        blob = {"$type": "blob", "ref": {"$link": "bafkreiabcdefgh"}, "mimeType": "image/jpeg"}
        self.assertEqual(_blob_ref(blob), ("bafkreiabcdefgh", "image/jpeg"))
        self.assertEqual(_blob_ref({"cid": "bafkreiabcdefgh", "mimeType": "image/png"}),
                         ("bafkreiabcdefgh", "image/png"))
        for bad in ({"ref": {"$link": "../../etc"}}, {"ref": "bafkreiabcdefgh"}, None, "x", 5,
                    {"ref": {"$link": 5}}):
            self.assertEqual(_blob_ref(bad), (None, None), repr(bad))

    def test_pds_must_be_https(self):
        self.assertEqual(_doc_pds(DOC, DID), "https://pds.test")
        for svc in ([dict(DOC["service"][0], serviceEndpoint="http://pds.test")],
                    [dict(DOC["service"][0], type="Other")], [], "nonsense", [None]):
            with self.assertRaises(ProfileError, msg=repr(svc)):
                _doc_pds(dict(DOC, service=svc), DID)

    def test_cid_check(self):
        data = b"avatar bytes"
        self.assertTrue(cid_matches(raw_cid(data), data))
        self.assertFalse(cid_matches(raw_cid(data), data[:-1]), "truncated download")
        self.assertFalse(cid_matches("b!!!notbase32", data))
        blake3 = "b" + base64.b32encode(b"\x01\x55\x1e\x20" + bytes(32)).decode().lower().rstrip("=")
        self.assertTrue(cid_matches(blake3, data), "other hash functions are not judged")

    def test_did_web_with_port(self):
        doc = dict(DOC, id="did:web:localhost%3A8443")
        c = client({"https://localhost:8443/.well-known/did.json": json.dumps(doc).encode()})
        self.assertEqual(c.resolve_did("did:web:localhost%3A8443").did, "did:web:localhost%3A8443")
        with self.assertRaises(ProfileError):
            c.resolve_did("did:web:example.com:user:alice")  # paths are not atproto DIDs


class Resolution(unittest.TestCase):
    def test_handle_both_ways(self):
        ident = client().resolve("@alice.test")
        self.assertEqual((ident.did, ident.handle, ident.pds), (DID, "alice.test", "https://pds.test"))

    def test_handle_not_claimed_by_did(self):
        c = client({f"https://plc.directory/{DID}":
                    json.dumps(dict(DOC, alsoKnownAs=["at://bob.test"])).encode()})
        with self.assertRaises(ProfileError):
            c.resolve("alice.test")

    def test_dns_only_handle_falls_back_to_resolver(self):
        c = client({"https://alice.test/.well-known/atproto-did": xrpc_err(404, None),
                    "https://public.api.bsky.app/xrpc/com.atproto.identity.resolveHandle":
                        ('{"did": "%s"}' % DID).encode()})
        self.assertEqual(c.resolve_handle("alice.test"), DID)

    def test_well_known_with_junk_falls_back(self):
        c = client({"https://alice.test/.well-known/atproto-did": b"<html>parked domain</html>",
                    "https://public.api.bsky.app/xrpc/com.atproto.identity.resolveHandle":
                        ('{"did": "%s"}' % DID).encode()})
        self.assertEqual(c.resolve_handle("alice.test"), DID)

    def test_resolver_returning_junk(self):
        c = client({"https://alice.test/.well-known/atproto-did": xrpc_err(404, None),
                    "https://public.api.bsky.app/": b'{"did": "not-a-did"}'})
        with self.assertRaises(ProfileError):
            c.resolve_handle("alice.test")

    def test_tombstoned_did(self):
        c = client({f"https://plc.directory/{DID}": xrpc_err(410, None)})
        with self.assertRaisesRegex(ProfileError, "tombstoned") as cm:
            c.resolve_did(DID)
        self.assertNotIsInstance(cm.exception, TemporaryError)

    def test_doc_id_mismatch(self):
        c = client({f"https://plc.directory/{DID}":
                    json.dumps(dict(DOC, id="did:plc:bbbbbbbbbbbbbbbbbbbbbbbb")).encode()})
        with self.assertRaises(ProfileError):
            c.resolve_did(DID)

    def test_invalid_input(self):
        for bad in ("", "not a handle", "did:plc:short", "did:key:z6Mk", "-bad-.com", "a" * 300 + ".com"):
            with self.assertRaises(ProfileError, msg=bad):
                client().resolve(bad)


GETREC = "https://pds.test/xrpc/com.atproto.repo.getRecord"
STATUS = "https://pds.test/xrpc/com.atproto.sync.getRepoStatus"
NOT_FOUND = xrpc_err(400, "InvalidRequest")


class Profiles(unittest.TestCase):
    def profile(self, routes):
        c = client(routes)
        return c.profile(c.resolve_did(DID))

    def test_fields(self):
        prof = self.profile({GETREC: (
            b'{"value": {"displayName": "  Alice  ", '
            b'"avatar": {"ref": {"$link": "bafkreiabcdefgh"}, "mimeType": "image/png"}}}')})
        self.assertEqual((prof.display_name.strip(), prof.avatar_cid), ("Alice", "bafkreiabcdefgh"))

    def test_wrong_types_are_ignored(self):
        prof = self.profile({GETREC: b'{"value": {"displayName": 42, "avatar": "bafkrei"}}'})
        self.assertEqual((prof.display_name, prof.avatar_cid), (None, None))
        self.assertIsNone(self.profile({GETREC: b'{"value": []}'}).avatar_cid)

    def test_no_profile_record_on_active_account(self):
        prof = self.profile({GETREC: NOT_FOUND, STATUS: b'{"did": "%s", "active": true}' % DID.encode()})
        self.assertEqual((prof.display_name, prof.avatar_cid), (None, None))

    def test_deactivated_account_is_temporary_not_empty(self):
        for status in ("deactivated", "takendown", "suspended", None):
            body = {"did": DID, "active": False}
            if status:
                body["status"] = status
            with self.assertRaises(AccountInactive, msg=status):
                self.profile({GETREC: NOT_FOUND, STATUS: json.dumps(body).encode()})

    def test_repo_gone_from_pds_is_temporary(self):
        with self.assertRaises(AccountInactive):
            self.profile({GETREC: NOT_FOUND, STATUS: xrpc_err(400, "RepoNotFound")})

    def test_pds_without_getrepostatus_is_temporary(self):
        with self.assertRaises(AccountInactive):
            self.profile({GETREC: NOT_FOUND, STATUS: xrpc_err(501, "MethodNotImplemented")})

    def test_server_errors_are_temporary(self):
        with self.assertRaises(NetworkError):
            self.profile({GETREC: NetworkError("HTTP 503")})

    def test_other_errors_are_lasting(self):
        with self.assertRaises(XrpcError):
            self.profile({GETREC: xrpc_err(403, "Forbidden")})

    def test_avatar_must_match_cid(self):
        good = b"\x89PNG real avatar"
        c = client({"https://pds.test/xrpc/com.atproto.sync.getBlob": good[:-3]})
        prof = atproto.Profile(c.resolve_did(DID), None, raw_cid(good), "image/png")
        with self.assertRaises(NetworkError):
            c.avatar(prof)
        c.routes["https://pds.test/xrpc/com.atproto.sync.getBlob"] = good
        self.assertEqual(c.avatar(prof), good)

    def test_avatar_from_deactivated_repo(self):
        c = client({"https://pds.test/xrpc/com.atproto.sync.getBlob": xrpc_err(400, "RepoDeactivated")})
        prof = atproto.Profile(c.resolve_did(DID), None, "bafkreiaaaaaaaa", None)
        with self.assertRaises(AccountInactive):
            c.avatar(prof)


class Options(unittest.TestCase):
    def test_empty_resolver_disables_fallback(self):
        import argparse

        from atmosphere_desktop.cli import make_client

        args = argparse.Namespace(plc_url=None, resolver_url="", ca_file=None)
        self.assertIsNone(make_client(args, {}).resolver_url)
        args.resolver_url = None
        self.assertIsNone(make_client(args, {"resolver_url": ""}).resolver_url)
        self.assertEqual(make_client(args, {}).resolver_url, "https://public.api.bsky.app")

    def test_no_resolver_means_well_known_only(self):
        c = FakeHTTPClient({}, resolver_url=None)
        with self.assertRaises(ProfileError):
            c.resolve_handle("alice.test")
        self.assertEqual(len(c.seen), 1)


# -- real sockets -------------------------------------------------------------

class Misbehaving(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def reply(self, code, body):
        self.send_response(code)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        size = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(size).decode()
        out = json.dumps({"body": body, "authorization": self.headers.get("Authorization"),
                          "content-type": self.headers.get("Content-Type")}).encode()
        self.reply(200, out)

    def do_GET(self):
        p = self.path
        if p == "/ok":
            self.reply(200, b'{"ok": true}')
        elif p.startswith("/status/"):
            self.reply(int(p.rsplit("/", 1)[1]), b'{"error": "SomeError", "message": "m"}')
        elif p == "/nonce401":
            self.send_response(401)
            self.send_header("DPoP-Nonce", "n-123")
            self.send_header("Content-Length", "2")
            self.end_headers()
            self.wfile.write(b"{}")
        elif p == "/html-error":
            self.reply(502, b"<html>Bad gateway</html>")
        elif p == "/truncated":
            self.send_response(200)
            self.send_header("Content-Length", "1000")
            self.end_headers()
            self.wfile.write(b'{"partial": ')
            self.wfile.flush()
            self.connection.shutdown(socket.SHUT_RDWR)
        elif p == "/drip":
            self.send_response(200)
            self.send_header("Content-Length", "100")
            self.end_headers()
            try:
                for _ in range(100):
                    self.wfile.write(b" ")
                    self.wfile.flush()
                    time.sleep(0.05)
            except OSError:
                pass
        elif p == "/huge":
            self.send_response(200)
            self.end_headers()
            try:
                for _ in range(3000):
                    self.wfile.write(b"x" * 1024)
            except OSError:
                pass
        elif p == "/garbage":
            self.reply(200, b"\x00\xffnot json")
        elif p == "/array":
            self.reply(200, b"[1, 2]")
        elif p == "/hang":
            time.sleep(3)
            try:
                self.reply(200, b"{}")
            except OSError:
                pass
        else:
            self.reply(404, b"")


class Transport(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), Misbehaving)
        cls.server.daemon_threads = True
        cls.base = f"http://127.0.0.1:{cls.server.server_address[1]}"
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()

    def get(self, path):
        return Client().get_json(self.base + path)

    def test_ok(self):
        self.assertEqual(self.get("/ok"), {"ok": True})

    def test_temporary_statuses(self):
        for code in (408, 429, 500, 502, 503, 504):
            with self.assertRaises(NetworkError, msg=code):
                self.get(f"/status/{code}")
        with self.assertRaises(NetworkError):
            self.get("/html-error")

    def test_lasting_statuses_carry_xrpc_error(self):
        for code in (400, 401, 403, 404, 410):
            with self.assertRaises(XrpcError, msg=code) as cm:
                self.get(f"/status/{code}")
            self.assertEqual((cm.exception.status, cm.exception.error), (code, "SomeError"))
            self.assertNotIsInstance(cm.exception, TemporaryError)

    def test_truncated_body_is_temporary(self):
        with self.assertRaises(NetworkError):
            self.get("/truncated")

    def test_drip_feed_hits_deadline(self):
        with mock.patch.object(atproto, "DEADLINE", 1):
            with self.assertRaises(NetworkError):
                self.get("/drip")

    def test_unresponsive_server_times_out(self):
        with mock.patch.object(atproto, "DEADLINE", 1):
            with self.assertRaises(NetworkError):
                self.get("/hang")

    def test_oversized_response_is_refused(self):
        # Wolfram reports an over-limit body as a network failure, so it is
        # temporary: nothing is cleared on the strength of it.
        with self.assertRaises(NetworkError):
            self.get("/huge")

    def test_garbage_and_non_object_json(self):
        for path in ("/garbage", "/array"):
            with self.assertRaises(ProfileError, msg=path):
                self.get(path)

    def test_connection_refused_is_temporary(self):
        s = socket.socket()
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
        s.close()
        with self.assertRaises(NetworkError):
            Client().get_json(f"http://127.0.0.1:{port}/")

    def test_post_sends_json_and_bearer(self):
        got = Client().json_request(self.base + "/echo", body={"a": 1},
                                    headers={"Authorization": "Bearer t0k"})
        self.assertEqual(got["body"], '{"a": 1}')
        self.assertEqual(got["authorization"], "Bearer t0k")
        self.assertEqual(got["content-type"], "application/json")

    def test_empty_procedure_posts_an_empty_object(self):
        got = Client().json_request(self.base + "/echo", data=b"",
                                    headers={"Authorization": "Bearer r3f"})
        self.assertEqual((got["body"], got["authorization"]), ("{}", "Bearer r3f"))

    def test_dpop_nonce_is_reported_on_errors(self):
        with self.assertRaises(XrpcError) as cm:
            Client().json_request(self.base + "/nonce401", headers={"Authorization": "DPoP x"})
        self.assertEqual(cm.exception.status, 401)
        self.assertEqual(cm.exception.headers.get("dpop-nonce"), "n-123")


class ErrorClasses(unittest.TestCase):
    def classify(self, exc, host="example.test"):
        c = Client()
        with mock.patch.object(atproto.Http, "get", side_effect=exc):
            try:
                c.get_text(f"https://{host}/")
            except ProfileError as e:
                return type(e)

    def test_unknown_host_is_lasting(self):
        err = socket.gaierror(socket.EAI_NONAME, "x")
        with mock.patch.object(socket, "getaddrinfo", side_effect=err):
            self.assertIs(self.classify(HttpFailure("network", "could not resolve host")), ProfileError)

    def test_offline_kinds_are_temporary(self):
        err = socket.gaierror(socket.EAI_AGAIN, "x")
        with mock.patch.object(socket, "getaddrinfo", side_effect=err):
            self.assertTrue(issubclass(self.classify(HttpFailure("network", "offline")), TemporaryError))
        with mock.patch.object(socket, "getaddrinfo", return_value=[]):
            self.assertTrue(issubclass(self.classify(HttpFailure("network", "reset")), TemporaryError))

    def test_tls_failure_is_lasting(self):
        self.assertIs(self.classify(HttpFailure("tls", "self-signed certificate")), ProfileError)

    def test_status_errors(self):
        self.assertTrue(issubclass(self.classify(HttpStatus(503, None, None, None)), TemporaryError))
        self.assertIs(self.classify(HttpStatus(404, "NotFound", None, None)), XrpcError)


if __name__ == "__main__":
    unittest.main()
