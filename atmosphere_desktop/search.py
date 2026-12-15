"""Find AT Protocol accounts from the desktop's search.

There is no cross-desktop search standard, so two small D-Bus interfaces are
exported by the daemon: GNOME Shell's SearchProvider2 and KRunner's
org.kde.krunner1. Both call the same searcher.

Privacy: desktop search sees everything typed into it. Only queries that
start with "@" are sent to the network, so ordinary searches for files and
apps never leave the machine.
"""

from __future__ import annotations

import urllib.parse

from .atproto import Client, ProfileError

DEFAULT_SEARCH_URL = "https://public.api.bsky.app"
PREFIX = "@"
MIN_CHARS = 2
LIMIT = 8


def query_from(terms) -> str | None:
    """The search text if the user asked for accounts, else None."""
    text = " ".join(terms).strip() if isinstance(terms, (list, tuple)) else str(terms).strip()
    if not text.startswith(PREFIX):
        return None
    text = text[len(PREFIX):].strip()
    return text if len(text) >= MIN_CHARS else None


class Searcher:
    def __init__(self, client: Client, search_url: str = DEFAULT_SEARCH_URL):
        self.client, self.search_url = client, search_url.rstrip("/")
        self.cache: dict[str, dict] = {}

    def search(self, text: str) -> list[dict]:
        q = urllib.parse.urlencode({"q": text, "limit": LIMIT})
        try:
            res = self.client.get_json(f"{self.search_url}/xrpc/app.bsky.actor.searchActorsTypeahead?{q}")
        except ProfileError:
            return []
        actors = [a for a in res.get("actors") or []
                  if isinstance(a, dict) and isinstance(a.get("did"), str) and isinstance(a.get("handle"), str)]
        for a in actors:
            self.cache[a["did"]] = a
        return actors


def title(actor: dict) -> str:
    name = actor.get("displayName")
    return name.strip() if isinstance(name, str) and name.strip() else f"@{actor['handle']}"


def subtitle(actor: dict) -> str:
    """The handle, or the DID when the title already is the handle."""
    handle = f"@{actor['handle']}"
    return actor["did"] if title(actor) == handle else handle


def GNOME_XML() -> str:
    return """<node>
  <interface name="org.gnome.Shell.SearchProvider2">
    <method name="GetInitialResultSet"><arg type="as" direction="in"/><arg type="as" direction="out"/></method>
    <method name="GetSubsearchResultSet"><arg type="as" direction="in"/><arg type="as" direction="in"/><arg type="as" direction="out"/></method>
    <method name="GetResultMetas"><arg type="as" direction="in"/><arg type="aa{sv}" direction="out"/></method>
    <method name="ActivateResult"><arg type="s" direction="in"/><arg type="as" direction="in"/><arg type="u" direction="in"/></method>
    <method name="LaunchSearch"><arg type="as" direction="in"/><arg type="u" direction="in"/></method>
  </interface>
</node>"""


def KRUNNER_XML() -> str:
    return """<node>
  <interface name="org.kde.krunner1">
    <method name="Actions"><arg type="a(sss)" direction="out"/></method>
    <method name="Match"><arg type="s" direction="in"/><arg type="a(sssida{sv})" direction="out"/></method>
    <method name="Run"><arg type="s" direction="in"/><arg type="s" direction="in"/></method>
  </interface>
</node>"""
