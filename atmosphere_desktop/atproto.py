"""AT Protocol transport, identity resolution and public profile data.

Everything in this module is public and unauthenticated; signed-in calls
live in session.py and reuse the transport here. The profile is read from the account's own PDS (com.atproto.repo.getRecord),
so no AppView is needed.

Errors fall into two groups. TemporaryError means "nothing is known to be
wrong with the profile; try again later" (offline, server trouble, account
deactivated or mid-migration). Any other ProfileError is a lasting problem
the user should see.
"""

from __future__ import annotations

import base64
import hashlib
import http.client
import json
import re
import socket
import ssl
import time
import urllib.error
import urllib.parse
import urllib.request
from dataclasses import dataclass

DEFAULT_PLC_URL = "https://plc.directory"
# Used only when a handle has no HTTPS well-known file (e.g. DNS TXT handles).
# The result is always checked against the DID document.
DEFAULT_RESOLVER_URL = "https://public.api.bsky.app"
USER_AGENT = "atmosphere-desktop/0.1 (+https://github.com/ewanc26/atmosphere-desktop)"
TIMEOUT = 20  # per socket operation
DEADLINE = 60  # whole response, so a server dripping bytes cannot stall the sync
MAX_JSON_BYTES = 1 << 20
MAX_BLOB_BYTES = 10 << 20
TEMPORARY_HTTP = {408, 425, 429, 500, 502, 503, 504}

DID_RE = re.compile(r"^did:(plc:[a-z2-7]{24}|web:[A-Za-z0-9.\-%]+)$")
HANDLE_RE = re.compile(
    r"^([a-zA-Z0-9]([a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?\.)+[a-zA-Z]([a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?$"
)
CID_RE = re.compile(r"^b[a-z2-7]{8,}$")


class ProfileError(Exception):
    """The profile could not be looked up (bad input, missing data, protocol error)."""


class TemporaryError(ProfileError):
    """Nothing changed and nothing is known to be wrong: try again later."""


class NetworkError(TemporaryError):
    """Offline, DNS trouble, timeouts, interrupted transfers, server errors."""


class AccountInactive(TemporaryError):
    """The repository is deactivated, suspended, taken down or migrating."""


class XrpcError(ProfileError):
    def __init__(self, msg: str, status: int, error: str | None):
        super().__init__(msg)
        self.status, self.error = status, error
        self.headers: dict[str, str] = {}  # response headers, lower-cased names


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


class _HttpsOnlyRedirects(urllib.request.HTTPRedirectHandler):
    max_redirections = 5

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        if not newurl.lower().startswith("https://") and req.full_url.lower().startswith("https://"):
            raise ProfileError(f"{req.full_url}: refusing redirect to non-HTTPS {newurl}")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


class Client:
    def __init__(
        self,
        plc_url: str = DEFAULT_PLC_URL,
        resolver_url: str | None = DEFAULT_RESOLVER_URL,
        ca_file: str | None = None,
    ):
        self.plc_url = plc_url.rstrip("/")
        self.resolver_url = resolver_url.rstrip("/") if resolver_url else None
        self.ca_file = ca_file
        self._ctx = ssl.create_default_context()
        if ca_file:
            self._ctx.load_verify_locations(cafile=ca_file)  # in addition to system CAs
        self._opener = urllib.request.build_opener(
            urllib.request.HTTPSHandler(context=self._ctx), _HttpsOnlyRedirects()
        )

    # -- transport ---------------------------------------------------------

    def request(self, url: str, limit: int, *, data: bytes | None = None,
                headers: dict | None = None) -> tuple[bytes, str]:
        """GET, or POST when data is given. Returns (body, content type)."""
        body, ctype, _ = self.request_full(url, limit, data=data, headers=headers)
        return body, ctype

    def request_full(self, url: str, limit: int, *, data: bytes | None = None,
                     headers: dict | None = None) -> tuple[bytes, str, dict]:
        """As `request`, and also the response headers (lower-cased names).

        An HTTP error carries those headers on the XrpcError as `.headers`,
        which is where a DPoP nonce arrives."""
        h = {"User-Agent": USER_AGENT, **(headers or {})}
        req = urllib.request.Request(url, data=data, headers=h, method="POST" if data is not None else "GET")
        try:
            with self._opener.open(req, timeout=TIMEOUT) as resp:
                body = _read_limited(resp, limit, url)
                ctype = resp.headers.get("Content-Type", "")
                received = {k.lower(): v for k, v in resp.headers.items()}
                expected = resp.headers.get("Content-Length")
                # http.client returns a short body, not an error, when the
                # connection closes early.
                if expected and expected.isdigit() and int(expected) != len(body):
                    raise NetworkError(f"{url}: connection closed after {len(body)} of {expected} bytes")
        except urllib.error.HTTPError as e:
            err = _http_error(url, e)
            if isinstance(err, XrpcError):
                err.headers = {k.lower(): v for k, v in e.headers.items()}
            raise err from e
        except urllib.error.URLError as e:
            reason = e.reason
            if isinstance(reason, ssl.SSLCertVerificationError):
                # Not "offline": a real problem that should not be retried silently.
                raise ProfileError(f"{url}: TLS certificate not trusted: {reason.verify_message}") from e
            if isinstance(reason, socket.gaierror) and reason.errno == socket.EAI_NONAME:
                # The name definitely does not exist. Being offline gives EAI_AGAIN instead.
                raise ProfileError(f"{url}: host not found") from e
            raise NetworkError(f"{url}: {reason}") from e
        except (http.client.HTTPException, ssl.SSLError, OSError) as e:
            # Timeouts, resets and truncated bodies part-way through a response.
            raise NetworkError(f"{url}: {type(e).__name__}: {e}") from e
        return body, ctype, received

    def _get(self, url: str, limit: int) -> tuple[bytes, str]:
        return self.request(url, limit)

    def json_request(self, url: str, *, body: dict | None = None, data: bytes | None = None,
                     headers: dict | None = None) -> dict:
        """GET (or POST a JSON body or raw data) and parse a JSON object reply."""
        h = dict(headers or {})
        if body is not None:
            data = json.dumps(body).encode()
            h["Content-Type"] = "application/json"
        if data is None and not h:
            raw, _ = self._get(url, MAX_JSON_BYTES)
        else:
            raw, _ = self.request(url, MAX_JSON_BYTES, data=data, headers=h)
        if not raw.strip() and data is not None:
            return {}  # procedures with no output
        try:
            res = json.loads(raw)
        except ValueError as e:
            raise ProfileError(f"{url}: invalid JSON") from e
        if not isinstance(res, dict):
            raise ProfileError(f"{url}: expected a JSON object")
        return res

    def get_json(self, url: str) -> dict:
        return self.json_request(url)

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
            if not DID_RE.match(did):
                raise ProfileError(f"{handle}: well-known file does not hold a DID")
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
            try:
                doc = self.get_json(f"{self.plc_url}/{did}")
            except XrpcError as e:
                if e.status == 410:
                    raise ProfileError(f"{did} has been deleted (tombstoned in the PLC directory)") from e
                raise
        else:
            # did:web:host[%3Aport]. Paths (further colons) are not allowed for atproto.
            host = urllib.parse.unquote(did[len("did:web:"):])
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

    def repo_status(self, ident: Identity) -> tuple[bool, str | None]:
        """(active, status) from com.atproto.sync.getRepoStatus."""
        q = urllib.parse.urlencode({"did": ident.did})
        res = self.get_json(f"{ident.pds}/xrpc/com.atproto.sync.getRepoStatus?{q}")
        status = res.get("status") if isinstance(res.get("status"), str) else None
        return res.get("active") is True, status

    def profile(self, ident: Identity) -> Profile:
        q = urllib.parse.urlencode(
            {"repo": ident.did, "collection": "app.bsky.actor.profile", "rkey": "self"}
        )
        try:
            rec = self.get_json(f"{ident.pds}/xrpc/com.atproto.repo.getRecord?{q}")
            value = rec.get("value") if isinstance(rec.get("value"), dict) else {}
        except XrpcError as e:
            if e.status not in (400, 404):
                raise
            # A PDS answers "Could not locate record" alike for a missing profile,
            # a deactivated account and a repo it no longer hosts. Only a
            # confirmed-active repo means "this person has no profile".
            self._require_active(ident)
            value = {}
        name = value.get("displayName")
        name = name if isinstance(name, str) and name.strip() else None
        cid, mime = _blob_ref(value.get("avatar"))
        return Profile(identity=ident, display_name=name, avatar_cid=cid, avatar_mime=mime)

    def _require_active(self, ident: Identity) -> None:
        try:
            active, status = self.repo_status(ident)
        except XrpcError as e:
            if e.error == "RepoNotFound":
                raise AccountInactive(f"{ident.pds} does not host {ident.did} (migrating?)") from e
            # Older or non-standard PDS without getRepoStatus: we cannot tell,
            # so do not risk treating it as an empty profile.
            raise AccountInactive(f"cannot confirm {ident.did} is active: {e}") from e
        if not active:
            raise AccountInactive(f"account {ident.did} is {status or 'inactive'}")

    def avatar(self, prof: Profile) -> bytes:
        if not prof.avatar_cid:
            raise ProfileError("profile has no avatar")
        q = urllib.parse.urlencode({"did": prof.identity.did, "cid": prof.avatar_cid})
        try:
            data, _ = self.get_bytes(f"{prof.identity.pds}/xrpc/com.atproto.sync.getBlob?{q}")
        except XrpcError as e:
            if e.error in ("RepoDeactivated", "RepoTakendown", "RepoSuspended"):
                raise AccountInactive(f"account {prof.identity.did}: {e.error}") from e
            raise
        if not cid_matches(prof.avatar_cid, data):
            raise NetworkError(f"avatar {prof.avatar_cid}: downloaded data does not match its CID")
        return data


def _read_limited(resp, limit: int, url: str) -> bytes:
    start, chunks, size = time.monotonic(), [], 0
    while True:
        chunk = resp.read(65536)
        if not chunk:
            return b"".join(chunks)
        size += len(chunk)
        if size > limit:
            raise ProfileError(f"{url}: response larger than {limit} bytes")
        if time.monotonic() - start > DEADLINE:
            raise NetworkError(f"{url}: response took longer than {DEADLINE}s")
        chunks.append(chunk)


def _http_error(url: str, e: urllib.error.HTTPError) -> ProfileError:
    error = None
    try:
        body = json.loads(e.read(65536))
        error = body.get("error") if isinstance(body, dict) and isinstance(body.get("error"), str) else None
    except (ValueError, OSError, http.client.HTTPException):
        pass
    msg = f"{url}: HTTP {e.code}" + (f" {error}" if error else "")
    if e.code in TEMPORARY_HTTP:
        return NetworkError(msg)
    return XrpcError(msg, e.code, error)


def cid_matches(cid: str, data: bytes) -> bool:
    """Check data against a CIDv1 (base32, sha2-256). Unknown forms pass."""
    try:
        raw = base64.b32decode(cid[1:].upper() + "=" * (-len(cid[1:]) % 8))
    except ValueError:
        return False
    # version 1, codec raw (0x55) or dag-pb/cbor are single-byte varints, then sha2-256 (0x12, 32)
    if len(raw) == 36 and raw[0] == 0x01 and raw[2:4] == b"\x12\x20":
        return raw[4:] == hashlib.sha256(data).digest()
    return True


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
