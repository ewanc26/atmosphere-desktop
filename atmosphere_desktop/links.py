"""Turn at:// URIs into web addresses, and open them.

Registered as the desktop's handler for the at: scheme, so xdg-open, browsers
and chat apps hand at:// links to this tool. Bluesky record types open in the
configured web client; anything else opens in a generic record browser.
"""

from __future__ import annotations

import re
import urllib.parse

from .atproto import DID_RE, HANDLE_RE

DEFAULT_WEB_CLIENT = "https://bsky.app"
DEFAULT_RECORD_VIEWER = "https://pdsls.dev/"

NSID_RE = re.compile(r"^[a-zA-Z]([a-zA-Z0-9-]{0,62})(\.[a-zA-Z0-9]([a-zA-Z0-9-]{0,62}))+$")
RKEY_RE = re.compile(r"^[A-Za-z0-9._:~-]{1,512}$")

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
    rest = urllib.parse.unquote(uri[len("at://"):].split("?", 1)[0].split("#", 1)[0]).strip("/")
    parts = rest.split("/") if rest else []
    if not parts or len(parts) > 3:
        raise LinkError(f"malformed at:// URI: {uri!r}")
    authority = parts[0].lstrip("@")
    if not (DID_RE.match(authority) or HANDLE_RE.match(authority)):
        raise LinkError(f"at:// URI has no valid DID or handle: {uri!r}")
    collection = parts[1] if len(parts) > 1 else None
    rkey = parts[2] if len(parts) > 2 else None
    if collection is not None and not NSID_RE.match(collection):
        raise LinkError(f"at:// URI has an invalid collection: {collection!r}")
    if rkey is not None and not RKEY_RE.match(rkey):
        raise LinkError(f"at:// URI has an invalid record key: {rkey!r}")
    return authority, collection, rkey


def web_url(uri: str, web_client: str = DEFAULT_WEB_CLIENT,
            record_viewer: str = DEFAULT_RECORD_VIEWER) -> str:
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
