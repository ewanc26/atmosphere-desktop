"""Build and publish app.bsky.feed.post records.

Links, @mentions and #hashtags become rich-text facets (byte ranges in the
UTF-8 text), as the Bluesky app does. A mention whose handle does not
resolve is left as plain text rather than failing the post.
"""

from __future__ import annotations

import datetime
import locale
import os
import re
import unicodedata

from .atproto import ProfileError
from .media import MediaError, prepare_post_image

MAX_GRAPHEMES = 300
MAX_BYTES = 3000
MAX_IMAGES = 4
MAX_ALT = 2000

URL_RE = re.compile(r"(?<![\w/])https?://[^\s<>\"']+", re.IGNORECASE)
MENTION_RE = re.compile(r"(?<![\w@])@(([a-zA-Z0-9]([a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?\.)+[a-zA-Z]{2,})")
TAG_RE = re.compile(r"(?<![\w#&])[#＃]([^\s#＃​-‍﻿]+)")
TRAILING = ".,;:!?\"')]}"


class PostError(ProfileError):
    pass


def grapheme_count(text: str) -> int:
    """Approximate grapheme clusters without a pip dependency.

    Combining marks, variation selectors, skin-tone modifiers and characters
    joined by ZWJ count with the character before them. Close enough to
    enforce Bluesky's limit; the PDS has the final say.
    """
    count, joined = 0, False
    for ch in text:
        cp = ord(ch)
        if joined:
            joined = False
            continue
        if ch == "‍":
            joined = True
            continue
        if (unicodedata.combining(ch) or 0xFE00 <= cp <= 0xFE0F or 0x1F3FB <= cp <= 0x1F3FF
                or 0xE0020 <= cp <= 0xE007F or unicodedata.category(ch) == "Me"):
            continue
        count += 1
    # A pair of regional indicators is one flag.
    flags = len(re.findall("[\U0001F1E6-\U0001F1FF]{2}", text))
    return count - flags


def _span(text: str, start: int, end: int) -> dict:
    return {"byteStart": len(text[:start].encode()), "byteEnd": len(text[:end].encode())}


def facets(text: str, resolve_handle) -> list[dict]:
    out = []
    for m in URL_RE.finditer(text):
        url = m.group(0)
        while url and url[-1] in TRAILING:
            if url[-1] == ")" and url.count("(") >= url.count(")"):
                break
            url = url[:-1]
        if len(url) > len("https://"):
            out.append({"index": _span(text, m.start(), m.start() + len(url)),
                        "features": [{"$type": "app.bsky.richtext.facet#link", "uri": url}]})
    for m in MENTION_RE.finditer(text):
        try:
            did = resolve_handle(m.group(1))
        except ProfileError:
            continue
        out.append({"index": _span(text, m.start(), m.end()),
                    "features": [{"$type": "app.bsky.richtext.facet#mention", "did": did}]})
    for m in TAG_RE.finditer(text):
        tag = m.group(1).rstrip(TRAILING)
        if not tag or tag.isdigit() or len(tag) > 64:
            continue
        end = m.start() + 1 + len(tag)
        out.append({"index": _span(text, m.start(), end),
                    "features": [{"$type": "app.bsky.richtext.facet#tag", "tag": tag}]})
    # Links win over a mention or tag inside them (https://example.com/@a.b, /#top).
    kept: list[dict] = []
    for f in out:  # links were added first
        s, e = f["index"]["byteStart"], f["index"]["byteEnd"]
        if all(e <= k["index"]["byteStart"] or s >= k["index"]["byteEnd"] for k in kept):
            kept.append(f)
    return sorted(kept, key=lambda f: f["index"]["byteStart"])


def default_langs() -> list[str]:
    for var in ("LC_ALL", "LC_MESSAGES", "LANG"):
        value = os.environ.get(var)
        if value and value not in ("C", "POSIX") and not value.startswith("C."):
            return [value.split(".")[0].split("@")[0].replace("_", "-")]
    loc = locale.getlocale()[0]
    return [loc.replace("_", "-")] if loc and loc not in ("C", "POSIX") else []


def now() -> str:
    return datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="milliseconds").replace("+00:00", "Z")


def validate(text: str, images: list) -> None:
    if not text.strip() and not images:
        raise PostError("nothing to post")
    if grapheme_count(text) > MAX_GRAPHEMES or len(text.encode()) > MAX_BYTES:
        raise PostError(f"post is too long ({grapheme_count(text)} of {MAX_GRAPHEMES} characters)")
    if len(images) > MAX_IMAGES:
        raise PostError(f"at most {MAX_IMAGES} images per post")
    for _, alt in images:
        if len(alt) > MAX_ALT:
            raise PostError(f"alt text is limited to {MAX_ALT} characters")


def publish(session, text: str, images: list[tuple[bytes, str]] | None = None,
            langs: list[str] | None = None, reply_to: dict | None = None) -> str:
    """Post text with optional (image bytes, alt text) pairs. Returns the at:// URI.

    reply_to is {"root": strongRef, "parent": strongRef} when replying.
    """
    images = images or []
    text = unicodedata.normalize("NFC", text).strip()
    validate(text, images)
    record = {"$type": "app.bsky.feed.post", "text": text, "createdAt": now()}
    f = facets(text, session.client.resolve_handle)
    if f:
        record["facets"] = f
    langs = default_langs() if langs is None else langs
    if langs:
        record["langs"] = langs[:3]
    if reply_to:
        record["reply"] = reply_to
    if images:
        # Prepare every image before uploading any, so one bad file uploads nothing.
        try:
            prepared = [(prepare_post_image(data), alt) for data, alt in images]
        except MediaError as e:
            raise PostError(str(e)) from e
        embeds = []
        for (data, mime, dims), alt in prepared:
            blob = session.call("com.atproto.repo.uploadBlob", data=data, content_type=mime).get("blob")
            if not isinstance(blob, dict):
                raise PostError("uploadBlob returned no blob")
            image = {"image": blob, "alt": alt}
            if dims:
                image["aspectRatio"] = {"width": dims[0], "height": dims[1]}
            embeds.append(image)
        record["embed"] = {"$type": "app.bsky.embed.images", "images": embeds}
    res = session.call("com.atproto.repo.createRecord",
                       body={"repo": session.ident.did, "collection": "app.bsky.feed.post", "record": record})
    uri = res.get("uri")
    if not isinstance(uri, str):
        raise PostError("createRecord returned no URI")
    return uri
