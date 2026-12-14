import unittest

from atproto_user_sync.atproto import Client, NetworkError, ProfileError, _blob_ref, _doc_pds

DID = "did:plc:aaaaaaaaaaaaaaaaaaaaaaaa"
DOC = {
    "id": DID,
    "alsoKnownAs": ["at://Alice.Test"],
    "service": [
        {"id": "#atproto_pds", "type": "AtprotoPersonalDataServer", "serviceEndpoint": "https://pds.test/"}
    ],
}


class FakeHTTPClient(Client):
    def __init__(self, routes, **kw):
        super().__init__(**kw)
        self.routes = routes
        self.seen = []

    def _get(self, url, limit):
        self.seen.append(url)
        for prefix, value in self.routes.items():
            if url.startswith(prefix):
                if isinstance(value, Exception):
                    raise value
                return value, ""
        raise ProfileError(f"{url}: HTTP 404")


class ParsingTests(unittest.TestCase):
    def test_blob_ref(self):
        blob = {"$type": "blob", "ref": {"$link": "bafkreiabcdefgh"}, "mimeType": "image/jpeg"}
        self.assertEqual(_blob_ref(blob), ("bafkreiabcdefgh", "image/jpeg"))
        self.assertEqual(_blob_ref({"cid": "bafkreiabcdefgh", "mimeType": "image/png"}),
                         ("bafkreiabcdefgh", "image/png"))
        self.assertEqual(_blob_ref({"ref": {"$link": "../../etc"}}), (None, None))
        self.assertEqual(_blob_ref(None), (None, None))

    def test_pds_must_be_https(self):
        self.assertEqual(_doc_pds(DOC, DID), "https://pds.test")
        bad = dict(DOC, service=[dict(DOC["service"][0], serviceEndpoint="http://pds.test")])
        with self.assertRaises(ProfileError):
            _doc_pds(bad, DID)


class ResolutionTests(unittest.TestCase):
    def client(self, extra=None):
        import json

        routes = {
            "https://alice.test/.well-known/atproto-did": DID.encode(),
            f"https://plc.directory/{DID}": json.dumps(DOC).encode(),
        }
        routes.update(extra or {})
        return FakeHTTPClient(routes)

    def test_resolve_handle_both_ways(self):
        ident = self.client().resolve("@alice.test")
        self.assertEqual((ident.did, ident.handle, ident.pds), (DID, "alice.test", "https://pds.test"))

    def test_handle_not_claimed_by_did_is_rejected(self):
        import json

        c = self.client({f"https://plc.directory/{DID}": json.dumps(dict(DOC, alsoKnownAs=["at://bob.test"])).encode()})
        with self.assertRaises(ProfileError):
            c.resolve("alice.test")

    def test_dns_only_handle_falls_back_to_resolver(self):
        c = self.client({
            "https://alice.test/.well-known": ProfileError("HTTP 404"),
            "https://public.api.bsky.app/xrpc/com.atproto.identity.resolveHandle":
                ('{"did": "%s"}' % DID).encode(),
        })
        self.assertEqual(c.resolve_handle("alice.test"), DID)

    def test_missing_profile_record_is_an_empty_profile(self):
        c = self.client({"https://pds.test/xrpc/com.atproto.repo.getRecord": ProfileError("x: HTTP 400")})
        prof = c.profile(c.resolve_did(DID))
        self.assertIsNone(prof.display_name)
        self.assertIsNone(prof.avatar_cid)

    def test_network_errors_propagate(self):
        c = self.client({"https://pds.test/": NetworkError("offline")})
        with self.assertRaises(NetworkError):
            c.profile(c.resolve_did(DID))

    def test_profile_fields(self):
        c = self.client({"https://pds.test/xrpc/com.atproto.repo.getRecord": (
            b'{"value": {"displayName": "  Alice  ", '
            b'"avatar": {"ref": {"$link": "bafkreiabcdefgh"}, "mimeType": "image/png"}}}')})
        prof = c.profile(c.resolve_did(DID))
        self.assertEqual((prof.display_name, prof.avatar_cid), ("Alice", "bafkreiabcdefgh"))


class OptionTests(unittest.TestCase):
    def test_empty_resolver_disables_fallback(self):
        import argparse

        from atproto_user_sync.cli import make_client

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


class ErrorClassTests(unittest.TestCase):
    def classify(self, reason):
        import urllib.error
        from unittest import mock

        with mock.patch("urllib.request.urlopen", side_effect=urllib.error.URLError(reason)):
            try:
                Client().get_text("https://example.test/")
            except ProfileError as e:
                return type(e)

    def test_unknown_host_is_not_offline(self):
        import socket

        self.assertIs(self.classify(socket.gaierror(socket.EAI_NONAME, "x")), ProfileError)

    def test_dns_temporary_failure_is_offline(self):
        import socket

        self.assertIs(self.classify(socket.gaierror(socket.EAI_AGAIN, "x")), NetworkError)
        self.assertIs(self.classify(ConnectionRefusedError()), NetworkError)


if __name__ == "__main__":
    unittest.main()
