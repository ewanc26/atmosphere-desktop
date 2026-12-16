"""Turn at:// URIs into web addresses, and open them.

Registered as the desktop's handler for the at: scheme, so xdg-open, browsers
and chat apps hand at:// links to this tool. Bluesky record types open in the
configured web client; anything else opens in a generic record browser.
"""

from __future__ import annotations

import urllib.parse

from . import wolfram

DEFAULT_WEB_CLIENT = "https://bsky.app"
DEFAULT_RECORD_VIEWER = "https://pdsls.dev/"


# collection -> path under the web client; {a} is the authority, {r} the record key
WEB_PATHS = {
    "app.bsky.feed.post": "/profile/{a}/post/{r}",
    "app.bsky.feed.generator": "/profile/{a}/feed/{r}",
    "app.bsky.graph.list": "/profile/{a}/lists/{r}",
    "app.bsky.graph.starterpack": "/starter-pack/{a}/{r}",
    "app.bsky.actor.profile": "/profile/{a}",
}


class LinkError(ValueError):
    pass


def parse_at_uri(uri: str) -> tuple[str, str | None, str | None]:
    """(authority, collection, rkey) from at://authority[/collection[/rkey]]."""
    uri = uri.strip()
    if uri.lower().startswith("web+at://"):
        uri = uri[len("web+"):]
    if not uri.lower().startswith("at://"):
        raise LinkError(f"not an at:// URI: {uri!r}")
    # Links from browsers and chat apps may be percent-encoded, carry a query
    # or a fragment, or prefix the handle with "@". None of that is part of an
    # at:// URI, so it is cleaned up here; Wolfram checks what is left.
    rest = urllib.parse.unquote(uri[len("at://"):].split("?", 1)[0].split("#", 1)[0]).strip("/")
    head, _, tail = rest.partition("/")
    parts = wolfram.aturi_parts("at://" + head.lstrip("@") + ("/" + tail if tail else ""))
    if parts is None:
        raise LinkError(f"malformed at:// URI: {uri!r}")
    authority, collection, rkey = parts
    # The app accepts only did:plc and did:web, though the DID grammar allows more.
    if authority.startswith("did:"):
        if not wolfram.did_is_supported(authority):
            raise LinkError(f"at:// URI has an unsupported DID: {uri!r}")
    return authority, collection, rkey


SPACE_PREFIX = "at:space/"


def is_space_uri(uri: str) -> bool:
    return uri.strip()[:len(SPACE_PREFIX)].lower() == SPACE_PREFIX


def parse_space_uri(uri: str) -> tuple[str, str, str, str | None, str | None, str | None]:
    """(authority, type, skey, author, collection, rkey) from an
    at:space/authority/type/skey[/author/collection/rkey] link. The last three
    are None for a space reference. Spaces are beta upstream, so the form may change."""
    uri = uri.strip()
    if not is_space_uri(uri):
        raise LinkError(f"not an at:space/ URI: {uri!r}")
    # As for at:// links, a query, a fragment and percent-encoding are not part of the URI.
    clean = SPACE_PREFIX + urllib.parse.unquote(uri[len(SPACE_PREFIX):].split("?", 1)[0].split("#", 1)[0])
    parts = wolfram.space_uri_parts(clean)
    if parts is None:
        raise LinkError(f"malformed at:space/ URI: {uri!r}")
    return parts


def web_url(uri: str, web_client: str = DEFAULT_WEB_CLIENT,
            record_viewer: str = DEFAULT_RECORD_VIEWER) -> str:
    if is_space_uri(uri):
        # This app has no web address for space records, so a valid link is
        # refused rather than sent to a web client that may not show it.
        parse_space_uri(uri)
        raise LinkError(f"{uri.strip()!r} addresses a record in an AT Protocol Space, which has no web address")
    authority, collection, rkey = parse_at_uri(uri)
    q = urllib.parse.quote
    if collection is None:
        return f"{web_client.rstrip('/')}/profile/{q(authority, safe=':')}"
    path = WEB_PATHS.get(collection)
    if path and (rkey is not None or "{r}" not in path):
        return web_client.rstrip("/") + path.format(a=q(authority, safe=":"), r=q(rkey or "", safe=""))
    canonical = "/".join(p for p in (authority, collection, rkey) if p)
    return f"{record_viewer}at://{canonical}"


def profile_url(actor: str, web_client: str = DEFAULT_WEB_CLIENT) -> str:
    return web_url(f"at://{actor}", web_client)


def open_url(url: str) -> None:
    """Open an https URL with the desktop's default browser."""
    if not url.startswith("https://"):
        raise LinkError(f"refusing to open non-HTTPS URL {url!r}")
    try:
        import gi

        gi.require_version("Gio", "2.0")
        from gi.repository import Gio, GLib
    except (ImportError, ValueError):
        import webbrowser

        if not webbrowser.open(url):
            raise LinkError(f"no web browser found to open {url}")
        return
    try:
        Gio.AppInfo.launch_default_for_uri(url, None)
    except GLib.Error as e:
        raise LinkError(f"could not open {url}: {e.message}") from e
