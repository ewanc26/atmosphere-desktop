"""Tests for the desktop layer: links, posting, media, sign-in, notifications, search."""

import base64
import json
import struct
import tempfile
import time
import unittest
import unittest.mock
import zlib
from datetime import datetime
from pathlib import Path

from atmosphere_desktop import links, media, notify, post, search
from atmosphere_desktop.atproto import Client, Identity, NetworkError, ProfileError, XrpcError
from atmosphere_desktop.composer import split_files
from atmosphere_desktop.keyring import MemoryStore
from atmosphere_desktop.session import AuthError, Session


DID = "did:plc:abcdefghijklmnopqrstuvwx"
OTHER = "did:plc:zzzzzzzzzzzzzzzzzzzzzzzz"
IDENT = Identity(did=DID, handle="alice.test", pds="https://pds.test")


def jwt(exp: float) -> str:
    claims = base64.urlsafe_b64encode(json.dumps({"exp": exp}).encode()).decode().rstrip("=")
    return f"e30.{claims}.sig"


class Links(unittest.TestCase):
    def test_post(self):
        self.assertEqual(links.web_url(f"at://{DID}/app.bsky.feed.post/3kabc"),
                         f"https://bsky.app/profile/{DID}/post/3kabc")

    def test_profile_and_handle(self):
        self.assertEqual(links.web_url("at://alice.test"), "https://bsky.app/profile/alice.test")
        self.assertEqual(links.web_url(f"at://{DID}/app.bsky.actor.profile/self"),
                         f"https://bsky.app/profile/{DID}")

    def test_lists_feeds_starter_packs(self):
        self.assertTrue(links.web_url(f"at://{DID}/app.bsky.graph.list/3x").endswith(f"/profile/{DID}/lists/3x"))
        self.assertTrue(links.web_url(f"at://{DID}/app.bsky.feed.generator/f").endswith(f"/profile/{DID}/feed/f"))
        self.assertTrue(links.web_url(f"at://{DID}/app.bsky.graph.starterpack/s").endswith(f"/starter-pack/{DID}/s"))

    def test_other_records_go_to_record_viewer(self):
        self.assertEqual(links.web_url(f"at://{DID}/sh.tangled.repo/abc"),
                         f"https://pdsls.dev/at://{DID}/sh.tangled.repo/abc")

    def test_web_plus_at_and_custom_client(self):
        self.assertEqual(links.web_url(f"web+at://{DID}/app.bsky.feed.post/x", "https://deer.social/"),
                         f"https://deer.social/profile/{DID}/post/x")

    def test_rejects_junk(self):
        for bad in ("https://bsky.app", "at://", "at://not a handle", f"at://{DID}/no_dots/x",
                    f"at://{DID}/app.bsky.feed.post/bad key", f"at://{DID}/a.b/c/d",
                    "at://javascript:alert(1)", "at://did:key:z6Mkabc/app.bsky.feed.post/x"):
            with self.assertRaises(links.LinkError, msg=bad):
                links.web_url(bad)

    def test_browser_and_chat_cleanup_before_wolfram(self):
        # Query, fragment, percent-encoding and an "@" prefix are removed from links, not treated as errors.
        self.assertEqual(links.parse_at_uri("at://@alice.test/app.bsky.feed.post/3kabc?ref=x#y"),
                         ("alice.test", "app.bsky.feed.post", "3kabc"))
        self.assertEqual(links.parse_at_uri("at://alice.test/app.bsky.feed.post/3k%61bc"),
                         ("alice.test", "app.bsky.feed.post", "3kabc"))
        self.assertEqual(links.parse_at_uri("at://alice.test/"), ("alice.test", None, None))

    def test_space_links_parse_but_have_no_web_address(self):
        space = "did:plc:abcdefghijklmnopqrstuvwx"
        self.assertEqual(links.parse_space_uri(f"at:space/{space}/com.atmoboards.forum/general?ref=x"),
                         (space, "com.atmoboards.forum", "general", None, None, None))
        self.assertTrue(links.is_space_uri(f"AT:SPACE/{space}/com.atmoboards.forum/general"))
        self.assertFalse(links.is_space_uri(f"at://{space}/app.bsky.feed.post/x"))
        with self.assertRaises(links.LinkError):
            links.web_url(f"at:space/{space}/com.atmoboards.forum/general")
        with self.assertRaises(links.LinkError):
            links.parse_space_uri("at:space/not-a-did/com.atmoboards.forum/general")

    def test_open_refuses_non_https(self):
        with self.assertRaises(links.LinkError):
            links.open_url("file:///etc/passwd")


class Graphemes(unittest.TestCase):
    def test_counts(self):
        self.assertEqual(post.grapheme_count("hello"), 5)
        self.assertEqual(post.grapheme_count("é"), 1)  # e + combining acute
        self.assertEqual(post.grapheme_count("👍🏽"), 1)  # skin tone
        self.assertEqual(post.grapheme_count("👨‍👩‍👧"), 1)  # ZWJ family
        self.assertEqual(post.grapheme_count("🇬🇧"), 1)  # flag
        self.assertEqual(post.grapheme_count("❤️"), 1)  # variation selector


class Facets(unittest.TestCase):
    def resolve(self, handle):
        if handle == "bob.test":
            return OTHER
        raise ProfileError("no such handle")

    def test_link_mention_tag_with_byte_offsets(self):
        text = "héllo @bob.test see https://example.com/a. #atproto!"
        f = post.facets(text, self.resolve)
        kinds = [x["features"][0]["$type"].split("#")[1] for x in f]
        self.assertEqual(kinds, ["mention", "link", "tag"])
        raw = text.encode()
        mention, link, tag = f
        self.assertEqual(raw[mention["index"]["byteStart"]:mention["index"]["byteEnd"]], b"@bob.test")
        self.assertEqual(mention["features"][0]["did"], OTHER)
        self.assertEqual(link["features"][0]["uri"], "https://example.com/a")
        self.assertEqual(raw[tag["index"]["byteStart"]:tag["index"]["byteEnd"]], b"#atproto")

    def test_unresolvable_mention_stays_plain(self):
        self.assertEqual(post.facets("hi @nobody.test", self.resolve), [])

    def test_no_facets_inside_links(self):
        f = post.facets("https://example.com/@bob.test#frag", self.resolve)
        self.assertEqual(len(f), 1)
        self.assertEqual(f[0]["features"][0]["$type"], "app.bsky.richtext.facet#link")

    def test_balanced_brackets_kept(self):
        f = post.facets("(see https://en.wikipedia.org/wiki/Foo_(bar))", self.resolve)
        self.assertEqual(f[0]["features"][0]["uri"], "https://en.wikipedia.org/wiki/Foo_(bar)")

    def test_numeric_and_email_not_tags_or_mentions(self):
        self.assertEqual(post.facets("issue #123 mail me@bob.test", self.resolve), [])


def tiny_png(text_chunk=True) -> bytes:
    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    ihdr = struct.pack(">IIBBBBB", 3, 2, 8, 2, 0, 0, 0)
    idat = zlib.compress(b"\x00" + b"\x00" * 9 + b"\x00" + b"\x00" * 9)
    parts = [media.PNG, chunk(b"IHDR", ihdr)]
    if text_chunk:
        parts.append(chunk(b"tEXt", b"Location\x0051.5,-0.12"))
        parts.append(chunk(b"eXIf", b"MM\x00*secret"))
    parts += [chunk(b"IDAT", idat), chunk(b"IEND", b"")]
    return b"".join(parts)


def tiny_jpeg(orientation=None) -> bytes:
    def seg(marker, payload):
        return bytes((0xFF, marker)) + struct.pack(">H", len(payload) + 2) + payload
    exif = b"Exif\x00\x00MM\x00*" + struct.pack(">I", 8)
    if orientation:
        exif += struct.pack(">H", 1) + struct.pack(">HHI", 0x0112, 3, 1) + struct.pack(">HH", orientation, 0) + b"\0\0\0\0"
    else:
        exif += struct.pack(">H", 1) + struct.pack(">HHI", 0x8825, 4, 1) + b"GPS!" + b"\0\0\0\0"
    sof = struct.pack(">BHHB", 8, 20, 40, 1) + b"\x01\x11\x00"
    return (b"\xff\xd8" + seg(0xE0, b"JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00")
            + seg(0xE1, exif) + seg(0xFE, b"taken at home") + seg(0xC0, sof)
            + seg(0xDA, b"\x01\x01\x00\x00\x3f\x00") + b"\x12\x34" + b"\xff\xd9")


class Media(unittest.TestCase):
    def test_png_text_and_exif_removed(self):
        out = media.strip_png(tiny_png())
        self.assertNotIn(b"Location", out)
        self.assertNotIn(b"secret", out)
        self.assertEqual(out, tiny_png(text_chunk=False))
        self.assertEqual(media.dimensions(out), (3, 2))

    def test_jpeg_exif_and_comment_removed(self):
        src = tiny_jpeg()
        out = media.strip_jpeg(src)
        self.assertNotIn(b"Exif", out)
        self.assertNotIn(b"taken at home", out)
        self.assertIn(b"JFIF", out)
        self.assertTrue(out.endswith(b"\x12\x34\xff\xd9"))
        self.assertEqual(media.dimensions(out), (40, 20))

    def test_orientation(self):
        self.assertEqual(media.exif_orientation(tiny_jpeg(6)), 6)
        self.assertEqual(media.exif_orientation(tiny_jpeg()), 1)

    def test_prepare_upright_jpeg_needs_no_pixbuf(self):
        data, mime, dims = media.prepare_post_image(tiny_jpeg())
        self.assertEqual((mime, dims), ("image/jpeg", (40, 20)))
        self.assertNotIn(b"GPS!", data)

    def test_truncated(self):
        with self.assertRaises(media.MediaError):
            media.strip_png(tiny_png()[:-10])
        with self.assertRaises(media.MediaError):
            media.strip_jpeg(tiny_jpeg()[:30])


class FakePDS(Client):
    """Answers XRPC calls in memory and records them."""

    def __init__(self, password="app-pass", expire_access=False):
        super().__init__()
        self.password, self.calls, self.records, self.blobs = password, [], [], []
        self.expire_access, self.n = expire_access, 0

    def _tokens(self):
        self.n += 1
        exp = time.time() + 3600
        return {"accessJwt": jwt(exp) + str(self.n), "refreshJwt": f"refresh{self.n}"}

    def json_request(self, url, *, body=None, data=None, headers=None):
        nsid = url.split("/xrpc/")[1].split("?")[0]
        auth = (headers or {}).get("Authorization", "")
        self.calls.append((nsid, auth, dict(headers or {})))
        if nsid == "com.atproto.server.createSession":
            if body["password"] != self.password:
                raise XrpcError("bad", 401, "AuthenticationRequired")
            return {"did": DID, **self._tokens()}
        if nsid == "com.atproto.server.refreshSession":
            if auth != f"Bearer refresh{self.n}":
                raise XrpcError("expired", 400, "ExpiredToken")
            return self._tokens()
        if self.expire_access:
            self.expire_access = False
            raise XrpcError("expired", 400, "ExpiredToken")
        if nsid == "com.atproto.repo.uploadBlob":
            self.blobs.append((data, headers["Content-Type"]))
            return {"blob": {"$type": "blob", "ref": {"$link": "bafkblob"}, "mimeType": headers["Content-Type"],
                             "size": len(data)}}
        if nsid == "com.atproto.repo.createRecord":
            self.records.append(body)
            return {"uri": f"at://{DID}/app.bsky.feed.post/3kpost", "cid": "bafy"}
        if nsid == "app.bsky.notification.listNotifications":
            return {"notifications": self.notifications}
        raise XrpcError("unknown", 400, "MethodNotImplemented")

    def resolve_handle(self, handle):
        if handle == "bob.test":
            return OTHER
        raise ProfileError("no")


class Sessions(unittest.TestCase):
    def test_login_stores_password_and_tokens(self):
        store, pds = MemoryStore(), FakePDS()
        Session.login(pds, IDENT, "app-pass", store)
        saved = store.load(DID)
        self.assertEqual(saved["password"], "app-pass")
        self.assertIn("accessJwt", saved)

    def test_wrong_password(self):
        with self.assertRaises(AuthError):
            Session.login(FakePDS(), IDENT, "nope", MemoryStore())

    def test_main_password_with_2fa_is_explained(self):
        pds = FakePDS()
        pds.json_request = lambda *a, **k: (_ for _ in ()).throw(XrpcError("x", 401, "AuthFactorTokenRequired"))
        with self.assertRaisesRegex(AuthError, "app password"):
            Session.login(pds, IDENT, "main", MemoryStore())

    def test_not_signed_in(self):
        with self.assertRaisesRegex(AuthError, "login"):
            Session(FakePDS(), IDENT, MemoryStore())

    def test_expired_token_is_refreshed_once(self):
        store, pds = MemoryStore(), FakePDS()
        s = Session.login(pds, IDENT, "app-pass", store)
        pds.expire_access = True
        s.call("com.atproto.repo.createRecord", body={"repo": DID, "collection": "x.y", "record": {}})
        names = [c[0] for c in pds.calls]
        self.assertEqual(names.count("com.atproto.server.refreshSession"), 1)
        self.assertEqual(len(pds.records), 1)
        self.assertEqual(store.load(DID)["refreshJwt"], "refresh2")

    def test_dead_refresh_token_falls_back_to_password(self):
        store, pds = MemoryStore(), FakePDS()
        Session.login(pds, IDENT, "app-pass", store)
        store.items[DID]["accessJwt"] = jwt(time.time() - 10)
        store.items[DID]["refreshJwt"] = "revoked"
        pds.notifications = []
        Session(pds, IDENT, store).call("app.bsky.notification.listNotifications", appview=True)
        names = [c[0] for c in pds.calls]
        self.assertEqual(names.count("com.atproto.server.createSession"), 2)

    def test_appview_proxy_header(self):
        store, pds = MemoryStore(), FakePDS()
        pds.notifications = []
        s = Session.login(pds, IDENT, "app-pass", store, appview="did:web:appview.test#bsky_appview")
        s.call("app.bsky.notification.listNotifications", appview=True)
        self.assertEqual(pds.calls[-1][2]["atproto-proxy"], "did:web:appview.test#bsky_appview")

    def test_session_for_wrong_account_refused(self):
        pds = FakePDS()
        orig = pds.json_request
        pds.json_request = lambda url, **k: {**orig(url, **k), "did": OTHER}
        with self.assertRaisesRegex(AuthError, "not " + DID):
            Session.login(pds, IDENT, "app-pass", MemoryStore())


class Publishing(unittest.TestCase):
    def setUp(self):
        self.pds = FakePDS()
        self.session = Session.login(self.pds, IDENT, "app-pass", MemoryStore())

    def test_text_post(self):
        uri = post.publish(self.session, "  hello @bob.test #test  ", langs=["en-GB"])
        self.assertEqual(uri, f"at://{DID}/app.bsky.feed.post/3kpost")
        body = self.pds.records[0]
        rec = body["record"]
        self.assertEqual((body["repo"], body["collection"]), (DID, "app.bsky.feed.post"))
        self.assertEqual(rec["text"], "hello @bob.test #test")
        self.assertEqual(rec["langs"], ["en-GB"])
        self.assertEqual(len(rec["facets"]), 2)
        self.assertTrue(rec["createdAt"].endswith("Z"))

    def test_image_post_strips_metadata_and_sets_aspect_ratio(self):
        post.publish(self.session, "", [(tiny_jpeg(), "a tiny test")], langs=[])
        data, ctype = self.pds.blobs[0]
        self.assertEqual(ctype, "image/jpeg")
        self.assertNotIn(b"GPS!", data)
        embed = self.pds.records[0]["record"]["embed"]
        self.assertEqual(embed["$type"], "app.bsky.embed.images")
        self.assertEqual(embed["images"][0]["alt"], "a tiny test")
        self.assertEqual(embed["images"][0]["aspectRatio"], {"width": 40, "height": 20})
        self.assertNotIn("langs", self.pds.records[0]["record"])

    def test_limits(self):
        for text, images in (("", []), ("x" * 301, []), ("ok", [(b"", "")] * 5), ("ok", [(b"", "x" * 2001)])):
            with self.assertRaises(post.PostError):
                post.publish(self.session, text, images, langs=[])
        self.assertEqual(self.pds.records, [])

    def test_300_graphemes_of_emoji_allowed(self):
        post.publish(self.session, "👍🏽" * 300, langs=[])
        self.assertEqual(len(self.pds.records), 1)


def note(reason, at, read=False, **extra):
    n = {"uri": f"at://{OTHER}/app.bsky.feed.post/r{at}", "reason": reason, "indexedAt": f"2026-12-15T10:00:{at:02d}Z",
         "isRead": read, "author": {"did": OTHER, "handle": "bob.test", "displayName": "Bob"},
         "record": {"text": "hello <b>there</b>"}}
    n.update(extra)
    return n


class Notifications(unittest.TestCase):
    def setUp(self):
        self.pds = FakePDS()
        self.session = Session.login(self.pds, IDENT, "app-pass", MemoryStore())
        self.dir = tempfile.TemporaryDirectory()
        self.cursor = notify.Cursor(Path(self.dir.name) / "n.json")
        self.shown = []

    def tearDown(self):
        self.dir.cleanup()

    def poll(self, notes):
        self.pds.notifications = notes
        return notify.poll(self.session, self.cursor, self.shown.append)

    def test_first_run_sets_cursor_without_showing(self):
        self.assertEqual(self.poll([note("like", 1), note("reply", 2)]), 0)
        self.assertEqual(self.shown, [])
        self.assertEqual(self.cursor.load(), "2026-12-15T10:00:02Z")

    def test_first_run_with_no_notifications_still_shows_the_first_ones(self):
        self.assertEqual(self.poll([]), 0)
        self.assertIsNotNone(self.cursor.load())
        fresh = note("follow", 1, indexedAt=post.now())
        self.assertEqual(self.poll([fresh]), 1)
        self.assertEqual(self.shown[0].summary, "Bob followed you")

    def test_only_new_shown_once(self):
        self.poll([note("like", 1)])
        notes = [note("reply", 3), note("follow", 2), note("like", 1)]
        self.assertEqual(self.poll(notes), 2)
        self.assertEqual([i.summary for i in self.shown], ["Bob followed you", "Bob replied to you"])
        self.assertEqual(self.shown[0].url, f"https://bsky.app/profile/{OTHER}")
        self.assertEqual(self.shown[1].url, f"https://bsky.app/profile/{OTHER}/post/r3")
        self.assertEqual(self.shown[1].body, "hello <b>there</b>")
        self.assertEqual(self.poll(notes), 0)

    def test_is_read_is_ignored(self):
        # An AppView reporting seenAt as the newest item marks all older ones read.
        self.poll([note("like", 1)])
        self.assertEqual(self.poll([note("mention", 4), note("reply", 3, read=True), note("follow", 2, read=True)]), 3)

    def test_like_links_to_liked_post_without_body(self):
        self.poll([note("like", 1)])
        self.poll([note("like", 2, reasonSubject=f"at://{DID}/app.bsky.feed.post/mine")])
        self.assertEqual(self.shown[0].url, f"https://bsky.app/profile/{DID}/post/mine")
        self.assertEqual(self.shown[0].body, "")

    def test_burst_is_summarised(self):
        self.poll([note("like", 1)])
        self.poll([note("like", i) for i in range(2, 12)])
        self.assertEqual(len(self.shown), 1)
        self.assertEqual(self.shown[0].summary, "10 new notifications")
        self.assertEqual(self.shown[0].url, "https://bsky.app/notifications")

    def test_junk_ignored(self):
        self.poll([note("like", 1)])
        self.poll(["junk", {"reason": 3}, note("like", 5, author="x", uri=5, reasonSubject="javascript:x")])
        self.assertEqual(len(self.shown), 1)
        self.assertEqual(self.shown[0].summary, "Someone liked your post")
        self.assertIsNone(self.shown[0].url)

    def test_failure_part_way_does_not_repeat_shown_ones(self):
        self.poll([note("like", 1)])
        notes = [note("follow", 2), note("reply", 3)]

        def flaky(item):
            if "replied" in item.summary:
                raise RuntimeError("notification server went away")
            self.shown.append(item)
        self.pds.notifications = notes
        with self.assertRaises(RuntimeError):
            notify.poll(self.session, self.cursor, flaky)
        self.assertEqual(self.cursor.load(), "2026-12-15T10:00:02Z")
        self.shown.clear()
        self.assertEqual(self.poll(notes), 1)
        self.assertEqual([i.summary for i in self.shown], ["Bob replied to you"])

    def test_offline_keeps_cursor(self):
        self.poll([note("like", 1)])
        self.pds.json_request = lambda *a, **k: (_ for _ in ()).throw(NetworkError("offline"))
        with self.assertRaises(NetworkError):
            notify.poll(self.session, self.cursor, self.shown.append)
        self.assertEqual(self.cursor.load(), "2026-12-15T10:00:01Z")

    def hold(self, notes, **kw):
        self.pds.notifications = notes
        return notify.poll(self.session, self.cursor, self.shown.append, hold=True, **kw)

    def test_muted_type_is_skipped_but_cursor_advances(self):
        self.poll([note("like", 1)])
        self.pds.notifications = [note("like", 3), note("mention", 2)]
        muted = notify.muted_reasons({"notification_types": {"likes": False}})
        self.assertEqual(notify.poll(self.session, self.cursor, self.shown.append, muted=muted), 1)
        self.assertEqual([i.summary for i in self.shown], ["Bob mentioned you"])
        self.assertEqual(self.cursor.load(), "2026-12-15T10:00:03Z")

    def test_only_a_json_false_mutes(self):
        self.assertEqual(notify.muted_reasons({"notification_types": {"likes": "false", "other": False}}), frozenset())
        self.assertEqual(notify.muted_reasons({"notification_types": []}), frozenset())

    def test_held_notifications_come_out_as_one_quiet_summary(self):
        self.poll([note("like", 1)])
        notes = [note("reply", 3), note("follow", 2), note("like", 1)]
        self.assertEqual(self.hold(notes), 2)
        self.assertEqual(self.hold(notes), 0)
        self.assertEqual(self.shown, [])
        self.assertEqual(self.poll(notes), 2)
        self.assertEqual([i.summary for i in self.shown], ["2 new notifications"])
        self.assertEqual(notify.urgency_for(self.shown[0].reason), 0)
        self.shown.clear()
        self.assertEqual(self.poll(notes), 0)
        self.assertEqual(self.shown, [])

    def test_one_held_notification_comes_out_as_itself(self):
        self.poll([note("like", 1)])
        self.hold([note("reply", 2)])
        self.poll([note("reply", 2)])
        self.assertEqual([i.summary for i in self.shown], ["Bob replied to you"])
        self.assertEqual(self.shown[0].url, f"https://bsky.app/profile/{OTHER}/post/r2")

    def test_long_hold_counts_everything_but_keeps_only_the_latest(self):
        self.poll([note("like", 1)])
        for i in range(2, 12):
            self.hold([note("like", i)])
        self.assertEqual(len(self.cursor.load_held()[1]), 3)
        self.poll([note("follow", 12)])
        self.assertEqual([i.summary for i in self.shown], ["11 new notifications"])

    def test_failed_summary_keeps_what_was_held(self):
        self.poll([note("like", 1)])
        notes = [note("reply", 3), note("follow", 2)]
        self.hold(notes)

        def broken(_item):
            raise RuntimeError("notification server went away")
        with self.assertRaises(RuntimeError):
            notify.poll(self.session, self.cursor, broken)
        self.assertEqual(self.poll(notes), 2)
        self.assertEqual(len(self.shown), 1)

    def test_drop_discards_instead_of_holding(self):
        self.poll([note("like", 1)])
        self.hold([note("reply", 2)], drop=True)
        self.assertEqual(self.poll([note("reply", 2)]), 0)
        self.assertEqual(self.shown, [])

    def test_arrivals_after_the_last_hold_check_belong_to_the_hold(self):
        self.poll([note("like", 1)])
        self.hold([note("like", 1)])
        self.assertEqual(self.poll([note("like", i) for i in (2, 3, 4, 5)] + [note("mention", 6)]), 5)
        self.assertEqual([i.summary for i in self.shown], ["5 new notifications"])
        self.assertEqual(notify.urgency_for(self.shown[0].reason), 0)

    def test_drop_covers_arrivals_after_the_last_hold_check(self):
        self.poll([note("like", 1)])
        self.hold([note("like", 1)], drop=True)
        self.pds.notifications = [note("mention", 2)]
        self.assertEqual(notify.poll(self.session, self.cursor, self.shown.append, drop=True), 0)
        self.assertEqual(self.shown, [])
        self.assertEqual(self.poll([note("reply", 3)]), 1)

    def test_an_old_hold_does_not_drop_later_arrivals(self):
        self.poll([note("like", 1)])
        with unittest.mock.patch("time.time", return_value=1000.0):
            self.hold([note("like", 1)], drop=True)
        self.pds.notifications = [note("mention", 2)]
        self.assertEqual(notify.poll(self.session, self.cursor, self.shown.append, drop=True), 1)

    def test_hold_is_recorded_even_when_the_check_fails(self):
        self.poll([note("like", 1)])
        working = self.pds.json_request
        self.pds.json_request = lambda *a, **k: (_ for _ in ()).throw(NetworkError("offline"))
        with self.assertRaises(NetworkError):
            notify.poll(self.session, self.cursor, self.shown.append, hold=True)
        self.pds.json_request = working
        self.poll([note("like", 2), note("like", 3)])
        self.assertEqual([i.summary for i in self.shown], ["2 new notifications"])

    def test_type_muted_after_being_held_is_left_out(self):
        self.poll([note("like", 1)])
        self.hold([note("mention", 2)] + [note("like", i) for i in range(3, 9)])
        self.assertEqual(notify.poll(self.session, self.cursor, self.shown.append,
                                     muted=frozenset({"like"})), 1)
        self.assertEqual([i.summary for i in self.shown], ["Bob mentioned you"])

    def test_do_not_disturb_reads_the_notification_server(self):
        notifier = object.__new__(notify.DesktopNotifier)
        notifier._GLib = unittest.mock.Mock(Error=RuntimeError)
        notifier._bus = unittest.mock.Mock()
        notifier._bus.call_sync.return_value.unpack.return_value = (True,)
        self.assertTrue(notifier.do_not_disturb())

        def gnome(_bus, _path, _iface, method, *rest):
            if method == "Get":
                raise RuntimeError("no such property")
            reply = unittest.mock.Mock()
            reply.unpack.return_value = ("gnome-shell", "GNOME", "46", "1.2")
            return reply
        notifier._bus.call_sync.side_effect = gnome
        with unittest.mock.patch.object(notify, "_gsettings_bool", return_value=False):
            self.assertTrue(notifier.do_not_disturb())

    def test_urgency_hint_is_sent(self):
        notifier = object.__new__(notify.DesktopNotifier)
        notifier._GLib = unittest.mock.Mock()
        notifier._GLib.Variant.side_effect = lambda _type, value: value
        notifier._bus = unittest.mock.Mock()
        notifier._bus.call_sync.return_value.unpack.return_value = (1,)
        notifier._app, notifier._markup, notifier._urls = "AT Protocol", False, {}
        for reason, urgency in (("mention", 1), ("like", 0)):
            notifier(notify.Item("s", "", None, "2026-12-15T10:00:00Z", reason))
            hints = notifier._bus.call_sync.call_args[0][4][6]
            self.assertEqual(hints["urgency"], urgency)

    def test_held_count_without_items_is_ignored(self):
        self.poll([note("like", 1)])
        self.cursor.path.write_text(json.dumps({"notified_until": "2026-12-15T10:00:01Z",
                                                "held": {"since": 0, "counts": {"like": 3}, "items": []}}))
        self.assertEqual(self.poll([note("reply", 2)]), 1)

    def test_quiet_hours(self):
        night = {"quiet_hours": {"start": "22:00", "end": "07:00"}}
        day = {"quiet_hours": {"start": "09:00", "end": "17:00"}}
        for cfg, hour, minute, quiet in ((night, 22, 0, True), (night, 0, 30, True), (night, 7, 0, False),
                                         (day, 12, 0, True), (day, 17, 0, False)):
            with self.subTest(hour=hour, minute=minute, cfg=cfg):
                self.assertEqual(notify.in_quiet_hours(cfg, datetime(2026, 12, 15, hour, minute)), quiet)

    def test_unusable_quiet_hours_are_off(self):
        for qh in (None, {}, {"start": "22:00"}, {"start": "25:00", "end": "07:00"},
                   {"start": "22:00", "end": "22:00"}, {"start": "22:00", "end": "07:00", "enabled": False}):
            self.assertIsNone(notify.quiet_hours({"quiet_hours": qh}), qh)

    def test_do_not_disturb_detection(self):
        with unittest.mock.patch.object(notify, "_gsettings_bool", return_value=False) as gsettings:
            self.assertTrue(notify.desktop_dnd(True, None))
            self.assertFalse(notify.desktop_dnd(False, None))
            self.assertFalse(notify.desktop_dnd(None, "Plasma"))
            self.assertFalse(notify.desktop_dnd(None, None))
            gsettings.assert_not_called()
            self.assertTrue(notify.desktop_dnd(None, "gnome-shell"))
            self.assertTrue(notify.desktop_dnd(None, "other", "GNOME"))
        with unittest.mock.patch.object(notify, "_gsettings_bool", return_value=None):
            self.assertFalse(notify.desktop_dnd(None, "gnome-shell"))

    def test_urgency(self):
        self.assertEqual([notify.urgency_for(r) for r in ("mention", "reply", "quote", "like", "follow", "new")],
                         [1, 1, 1, 0, 0, 0])


class Search(unittest.TestCase):
    def test_only_at_prefixed_queries_leave_the_machine(self):
        self.assertIsNone(search.query_from(["holiday", "photos"]))
        self.assertIsNone(search.query_from(["@a"]))
        self.assertEqual(search.query_from(["@alice", "smith"]), "alice smith")
        self.assertEqual(search.query_from("@ bob"), "bob")

    def test_search_caches_and_filters(self):
        c = Client()
        c.get_json = lambda url: {"actors": [{"did": DID, "handle": "alice.test", "displayName": " "}, {"did": 3}]}
        s = search.Searcher(c)
        actors = s.search("ali")
        self.assertEqual(len(actors), 1)
        self.assertEqual(search.title(actors[0]), "@alice.test")
        self.assertEqual(search.subtitle(actors[0]), DID)
        self.assertEqual(search.subtitle({"did": DID, "handle": "a.test", "displayName": "Alice"}), "@a.test")
        self.assertIn(DID, s.cache)

    def test_search_offline_is_empty(self):
        c = Client()
        c.get_json = lambda url: (_ for _ in ()).throw(NetworkError("offline"))
        self.assertEqual(search.Searcher(c).search("ali"), [])


class Composer(unittest.TestCase):
    def test_split_files(self):
        with tempfile.TemporaryDirectory() as d:
            t = Path(d) / "note.txt"
            t.write_text("shared text\n")
            text, images = split_files([f"file://{t}", f"{d}/photo.JPG", f"{d}/missing.txt"])
            self.assertEqual(text, "shared text")
            self.assertEqual([p.name for p in images], ["photo.JPG"])


class DaemonPoller(unittest.TestCase):
    """The daemon's poller opens its session lazily and retries."""

    def test_locked_keyring_and_offline_are_temporary_then_recover(self):
        from atmosphere_desktop import cli
        from atmosphere_desktop.atproto import TemporaryError
        from atmosphere_desktop.keyring import KeyringUnavailable

        attempts = []

        def flaky_open(args, cfg):
            attempts.append(1)
            if len(attempts) == 1:
                raise KeyringUnavailable("keyring locked")
            if len(attempts) == 2:
                raise NetworkError("offline")
            pds = FakePDS()
            pds.notifications = []
            return Session.login(pds, IDENT, "app-pass", MemoryStore())

        with tempfile.TemporaryDirectory() as d, unittest.mock.patch.object(cli, "open_session", flaky_open), \
                unittest.mock.patch.dict("os.environ", {"XDG_STATE_HOME": d}):
            check = cli.notification_poller(None, {}, lambda item: None)
            with self.assertRaises(TemporaryError):
                check()
            with self.assertRaises(TemporaryError):
                check()
            self.assertEqual(check(), 0)
            self.assertEqual(check(), 0)
        self.assertEqual(len(attempts), 3)  # the session is kept once it works

class NotificationState(unittest.TestCase):
    """The cursor belongs to one account, and a fetch never holds the lock."""

    def setUp(self):
        self.pds = FakePDS()
        self.session = Session.login(self.pds, IDENT, "app-pass", MemoryStore())
        self.dir = tempfile.TemporaryDirectory()
        self.cursor = notify.Cursor(Path(self.dir.name) / "n.json")
        self.shown = []

    def tearDown(self):
        self.dir.cleanup()

    def poll(self, notes, did=DID, **kw):
        self.pds.notifications = notes
        return notify.poll(self.session, self.cursor, self.shown.append, did=did, **kw)

    def test_a_different_account_starts_afresh(self):
        self.poll([note("like", 1)])
        self.assertEqual(self.cursor.load(), "2026-12-15T10:00:01Z")
        # The other account's older notifications are not mistaken for new or already seen.
        self.assertEqual(self.poll([note("reply", 0)], did=OTHER), 0)
        self.assertEqual(self.cursor.load(), "2026-12-15T10:00:00Z")
        self.assertEqual(self.shown, [])
        self.assertEqual(self.cursor.account(), OTHER)

    def test_state_from_before_accounts_were_recorded_is_adopted(self):
        self.cursor.save("2026-12-15T10:00:01Z")
        self.poll([note("reply", 2, indexedAt=post.now())])
        self.assertEqual(len(self.shown), 1)
        self.assertEqual(self.cursor.account(), DID)

    def test_the_lock_is_free_while_fetching(self):
        self.poll([note("like", 1)])
        seen = []
        real = self.session.call

        def call(*a, **kw):
            # Another process (unlink, logout, a check) must not have to wait.
            import fcntl
            with open(self.cursor.path.with_name(self.cursor.path.name + ".lock"), "a") as f:
                try:
                    fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    seen.append(True)
                except BlockingIOError:
                    seen.append(False)
            return real(*a, **kw)

        with unittest.mock.patch.object(self.session, "call", call):
            self.poll([note("like", 1)])
        self.assertEqual(seen, [True])

    def test_a_fetch_in_flight_when_state_is_reset_is_discarded(self):
        self.poll([note("like", 1)])
        real = self.session.call

        def call(*a, **kw):
            res = real(*a, **kw)
            self.cursor.reset()  # unlink or logout while the request was out
            return res

        with unittest.mock.patch.object(self.session, "call", call):
            self.poll([note("reply", 2, indexedAt=post.now())])
        self.assertEqual(self.shown, [])
        self.assertIsNone(self.cursor.load())

    def test_poller_switches_to_a_newly_linked_account(self):
        from atmosphere_desktop import cli

        opened, cfgs = [], [{"did": DID}]

        def open_session(args, cfg):
            opened.append(cfg["did"])
            return unittest.mock.Mock(call=lambda *a, **k: {"notifications": []})

        with tempfile.TemporaryDirectory() as d, unittest.mock.patch.object(cli, "open_session", open_session), \
                unittest.mock.patch.object(cli, "current_config", lambda fallback: cfgs[0]), \
                unittest.mock.patch.dict("os.environ", {"XDG_STATE_HOME": d}):
            check = cli.notification_poller(None, cfgs[0], lambda item: None)
            check()
            check()
            self.assertEqual(opened, [DID])  # kept while the account is unchanged
            cfgs[0] = {"did": OTHER}
            check()
            self.assertEqual(opened, [DID, OTHER])


if __name__ == "__main__":
    unittest.main()
