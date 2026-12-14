"""Read-only AT Protocol lookups: identity resolution and public profile data.

Only public endpoints are used. Nothing here authenticates or writes.
The profile is read from the account's own PDS (com.atproto.repo.getRecord),
so no AppView is needed.
"""

from __future__ import annotations

import json
import re
import socket
import ssl
import urllib.error
import urllib.parse
import urllib.request
from dataclasses import dataclass

DEFAULT_PLC_URL = "https://plc.directory"
# Used only when a handle has no HTTPS well-known file (e.g. DNS TXT handles).
# The result is always checked against the DID document.
DEFAULT_RESOLVER_URL = "https://public.api.bsky.app"
USER_AGENT = "atproto-user-sync/0.1 (+https://github.com/ewanc26/atproto-user-sync)"
TIMEOUT = 20
MAX_JSON_BYTES = 1 << 20
MAX_BLOB_BYTES = 10 << 20

DID_RE = re.compile(r"^did:(plc:[a-z2-7]{24}|web:[A-Za-z0-9.\-%:]+)$")
HANDLE_RE = re.compile(
    r"^([a-zA-Z0-9]([a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?\.)+[a-zA-Z]([a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?$"
)
CID_RE = re.compile(r"^[a-z2-7]{8,}$")


class ProfileError(Exception):
    """The profile could not be looked up (bad input, missing data, protocol error)."""


class NetworkError(ProfileError):
    """A network failure, usually temporary (offline, DNS, timeout)."""


@dataclass(frozen=True)
class Identity:
    did: str
    handle: str | None  # None if the DID document does not claim a handle
    pds: str


@dataclass(frozen=True)
class Profile:
    identity: Identity
    display_name: str | None
    avatar_cid: str | None
    avatar_mime: str | None


class Client:
    def __init__(
        self,
        plc_url: str = DEFAULT_PLC_URL,
        resolver_url: str | None = DEFAULT_RESOLVER_URL,
        ca_file: str | None = None,
    ):
        self.plc_url = plc_url.rstrip("/")
        self.resolver_url = resolver_url.rstrip("/") if resolver_url else None
        self._ctx = ssl.create_default_context()
        if ca_file:
            self._ctx.load_verify_locations(cafile=ca_file)  # in addition to system CAs

    # -- transport ---------------------------------------------------------

    def _get(self, url: str, limit: int) -> tuple[bytes, str]:
        req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
        try:
            with urllib.request.urlopen(req, timeout=TIMEOUT, context=self._ctx) as resp:
                body = resp.read(limit + 1)
                ctype = resp.headers.get("Content-Type", "")
        except urllib.error.HTTPError as e:
            raise ProfileError(f"{url}: HTTP {e.code}") from e
        except urllib.error.URLError as e:
            if isinstance(e.reason, ssl.SSLCertVerificationError):
                # Not "offline": a real problem that should not be retried silently.
                raise ProfileError(f"{url}: TLS certificate not trusted: {e.reason.verify_message}") from e
            if isinstance(e.reason, socket.gaierror) and e.reason.errno == socket.EAI_NONAME:
                # The name definitely does not exist. Being offline gives EAI_AGAIN instead.
                raise ProfileError(f"{url}: host not found") from e
            raise NetworkError(f"{url}: {e.reason}") from e
        except (TimeoutError, ConnectionError) as e:
            raise NetworkError(f"{url}: {getattr(e, 'reason', e)}") from e
        if len(body) > limit:
            raise ProfileError(f"{url}: response larger than {limit} bytes")
        return body, ctype

    def get_json(self, url: str) -> dict:
        body, _ = self._get(url, MAX_JSON_BYTES)
        try:
            data = json.loads(body)
        except ValueError as e:
            raise ProfileError(f"{url}: invalid JSON") from e
        if not isinstance(data, dict):
            raise ProfileError(f"{url}: expected a JSON object")
        return data

    def get_bytes(self, url: str) -> tuple[bytes, str]:
        return self._get(url, MAX_BLOB_BYTES)

    def get_text(self, url: str) -> str:
        body, _ = self._get(url, 4096)
        return body.decode("utf-8", "replace").strip()

    # -- identity ----------------------------------------------------------

    def resolve_handle(self, handle: str) -> str:
        """Resolve a handle to a DID.

        Tries the HTTPS well-known method first. The standard library cannot
        query DNS TXT records, so DNS-only handles fall back to the configured
        resolver's com.atproto.identity.resolveHandle. Callers must still check
        the DID document claims the handle.
        """
        handle = handle.lower().lstrip("@")
        if not HANDLE_RE.match(handle):
            raise ProfileError(f"not a valid handle: {handle!r}")
        try:
            did = self.get_text(f"https://{handle}/.well-known/atproto-did")
        except ProfileError:
            if not self.resolver_url:
                raise
            q = urllib.parse.urlencode({"handle": handle})
            res = self.get_json(f"{self.resolver_url}/xrpc/com.atproto.identity.resolveHandle?{q}")
            did = res.get("did") if isinstance(res.get("did"), str) else ""
        if not DID_RE.match(did):
            raise ProfileError(f"{handle} did not resolve to a DID")
        return did

    def resolve_did(self, did: str) -> Identity:
        if not DID_RE.match(did):
            raise ProfileError(f"not a supported DID: {did!r}")
        if did.startswith("did:plc:"):
            doc = self.get_json(f"{self.plc_url}/{did}")
        else:
            host = urllib.parse.unquote(did[len("did:web:"):])
            if ":" in host:
                raise ProfileError("did:web with a path is not supported")
            doc = self.get_json(f"https://{host}/.well-known/did.json")
        if doc.get("id") != did:
            raise ProfileError(f"DID document id does not match {did}")
        return Identity(did=did, handle=_doc_handle(doc), pds=_doc_pds(doc, did))

    def resolve(self, actor: str) -> Identity:
        """Resolve a handle or DID. Handles are checked in both directions."""
        actor = actor.strip().lstrip("@")
        if actor.startswith("did:"):
            return self.resolve_did(actor)
        did = self.resolve_handle(actor)
        ident = self.resolve_did(did)
        if ident.handle != actor.lower():
            raise ProfileError(f"{did} does not claim the handle {actor}")
        return ident

    def verified_handle(self, ident: Identity) -> str | None:
        """Return the DID document's handle if it resolves back to the DID."""
        if ident.handle is None:
            return None
        try:
            return ident.handle if self.resolve_handle(ident.handle) == ident.did else None
        except ProfileError:
            return None

    # -- profile -----------------------------------------------------------

    def profile(self, ident: Identity) -> Profile:
        q = urllib.parse.urlencode(
            {"repo": ident.did, "collection": "app.bsky.actor.profile", "rkey": "self"}
        )
        try:
            rec = self.get_json(f"{ident.pds}/xrpc/com.atproto.repo.getRecord?{q}")
            value = rec.get("value") or {}
        except ProfileError as e:
            if isinstance(e, NetworkError) or "HTTP 400" not in str(e):
                raise
            value = {}  # no profile record: treat as an empty profile
        name = value.get("displayName")
        name = name.strip() if isinstance(name, str) and name.strip() else None
        cid, mime = _blob_ref(value.get("avatar"))
        return Profile(identity=ident, display_name=name, avatar_cid=cid, avatar_mime=mime)

    def avatar(self, prof: Profile) -> bytes:
        if not prof.avatar_cid:
            raise ProfileError("profile has no avatar")
        q = urllib.parse.urlencode({"did": prof.identity.did, "cid": prof.avatar_cid})
        data, _ = self.get_bytes(f"{prof.identity.pds}/xrpc/com.atproto.sync.getBlob?{q}")
        return data


def _doc_handle(doc: dict) -> str | None:
    for aka in doc.get("alsoKnownAs") or []:
        if isinstance(aka, str) and aka.startswith("at://"):
            h = aka[len("at://"):].lower()
            if HANDLE_RE.match(h):
                return h
    return None


def _doc_pds(doc: dict, did: str) -> str:
    for svc in doc.get("service") or []:
        if not isinstance(svc, dict):
            continue
        if svc.get("id") in ("#atproto_pds", f"{did}#atproto_pds") and svc.get(
            "type"
        ) == "AtprotoPersonalDataServer":
            url = svc.get("serviceEndpoint")
            if isinstance(url, str) and url.startswith("https://"):
                return url.rstrip("/")
    raise ProfileError(f"{did} has no HTTPS PDS endpoint")


def _blob_ref(blob) -> tuple[str | None, str | None]:
    if not isinstance(blob, dict):
        return None, None
    mime = blob.get("mimeType") if isinstance(blob.get("mimeType"), str) else None
    ref = blob.get("ref")
    cid = ref.get("$link") if isinstance(ref, dict) else blob.get("cid")  # legacy blobs
    if isinstance(cid, str) and CID_RE.match(cid):
        return cid, mime
    return None, None
