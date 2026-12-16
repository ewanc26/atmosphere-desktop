"""AT Protocol transport, identity resolution and public profile data.

Wolfram (libwolfram) is the protocol layer: it makes every HTTP request, resolves
handles and DIDs, and computes CIDs. This module maps its results onto the
app's errors and reads the profile record. Everything here is public and
unauthenticated; signed-in calls live in session.py and oauth.py. The profile
is read from the account's own PDS (com.atproto.repo.getRecord), so no AppView
is needed.

Errors fall into two groups. TemporaryError means "nothing is known to be
wrong with the profile; try again later" (offline, server trouble, account
deactivated or mid-migration). Any other ProfileError is a lasting problem
the user should see.
"""

from __future__ import annotations

import json
import re
import socket
import urllib.parse
from dataclasses import dataclass

from . import wolfram
from .xrpc import Http, HttpFailure, HttpStatus

DEFAULT_PLC_URL = "https://plc.directory"
# Used only when a handle has no HTTPS well-known file (e.g. DNS TXT handles).
# The result is always checked against the DID document.
DEFAULT_RESOLVER_URL = "https://public.api.bsky.app"
USER_AGENT = "atmosphere-desktop/0.1 (+https://github.com/ewanc26/atmosphere-desktop)"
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
        wolfram._lib_or_raise()  # libwolfram is required: fail here, not mid-sync

    # -- transport ---------------------------------------------------------

    def _http(self, url: str, limit: int) -> Http:
        return Http(url, max_bytes=limit, timeout=DEADLINE, ca_file=self.ca_file,
                    user_agent=USER_AGENT)

    def request(self, url: str, limit: int, *, data: bytes | None = None,
                headers: dict | None = None) -> tuple[bytes, str]:
        """GET, or POST when data is given. Returns (body, content type)."""
        body, ctype, _ = self.request_full(url, limit, data=data, headers=headers)
        return body, ctype

    def request_full(self, url: str, limit: int, *, data: bytes | None = None,
                     headers: dict | None = None) -> tuple[bytes, str, dict]:
        """As `request`, and also the response headers Wolfram keeps (lower-cased
        names; only `dpop-nonce` today). The content type is not kept, so it is "".

        An HTTP error carries the same headers on the XrpcError as `.headers`."""
        headers = dict(headers or {})
        try:
            with self._http(url, limit) as http:
                if data is None:
                    body, nonce = http.get(url, headers)
                else:
                    ctype = headers.pop("Content-Type", "application/json")
                    nsid = urllib.parse.urlsplit(url).path.rpartition("/xrpc/")[2]
                    if ctype != "application/json" and nsid:
                        body, nonce = http.upload_blob(nsid, data, ctype, headers)
                    else:
                        # A procedure with no input still gets an empty JSON object.
                        body, nonce = http.post(url, data.decode() or "{}", ctype, headers)
        except HttpStatus as e:
            raise self._status_error(url, e) from e
        except HttpFailure as e:
            raise self._failure(url, e) from e
        return body, "", ({"dpop-nonce": nonce} if nonce else {})

    @staticmethod
    def _status_error(url: str, e: HttpStatus) -> ProfileError:
        msg = f"{url}: HTTP {e.status}" + (f" {e.error}" if e.error else "")
        if e.status in TEMPORARY_HTTP:
            return NetworkError(msg)
        err = XrpcError(msg, e.status, e.error)
        if e.nonce:
            err.headers = {"dpop-nonce": e.nonce}
        return err

    @staticmethod
    def _failure(url: str, e: HttpFailure) -> ProfileError:
        if e.kind == "tls":
            # Not "offline": a real problem that should not be retried silently.
            return ProfileError(f"{url}: TLS failure: {e}")
        if e.kind == "network":
            host = urllib.parse.urlsplit(url).hostname
            if host and _host_does_not_exist(host):
                # The name definitely does not exist. Being offline gives EAI_AGAIN instead.
                return ProfileError(f"{url}: host not found")
            return NetworkError(f"{url}: {e}")
        return ProfileError(f"{url}: {e}")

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

    def _lookup_handle(self, handle: str) -> tuple[int, str | None]:
        """Wolfram's (status, DID): DNS TXT first, then the HTTPS well-known file."""
        with self._http(self.resolver_url or self.plc_url, 4096) as http:
            return wolfram.resolve_handle(http.handle, handle)

    def _lookup_did(self, did: str) -> tuple[int, int, str | None, str | None]:
        """Wolfram's (status, HTTP status of a refusal, raw document, error text)."""
        wolfram.set_plc_directory(self.plc_url)
        with self._http(self.plc_url, MAX_JSON_BYTES) as http:
            status, refused, raw = wolfram.did_document(http.handle, did)
            return status, refused, raw, http.last_error()

    def _wire_handle(self, handle: str) -> str:
        status, did = self._lookup_handle(handle)
        if status != wolfram.WF_OK or not did:
            if status == wolfram.WF_NETWORK:
                raise NetworkError(f"{handle}: handle lookup failed (wolfram status {status})")
            raise ProfileError(f"{handle}: handle lookup failed (wolfram status {status})")
        return did

    def _wire_did_document(self, did: str) -> dict:
        """The DID document, fetched by Wolfram (did:plc from this client's PLC directory)."""
        status, refused, raw, detail = self._lookup_did(did)
        if status == wolfram.WF_OK and raw is not None:
            try:
                doc = json.loads(raw)
            except ValueError as e:
                raise ProfileError(f"{did}: DID document is not JSON") from e
            if not isinstance(doc, dict):
                raise ProfileError(f"{did}: DID document is not an object")
            return doc
        if status == wolfram.WF_HTTP:
            if refused == 410:
                raise ProfileError(f"{did} has been deleted (tombstoned in the PLC directory)")
            msg = f"{did}: DID lookup refused with HTTP {refused}"
            if refused in TEMPORARY_HTTP:
                raise NetworkError(msg)
            raise XrpcError(msg, refused, None)
        if status in (wolfram.WF_NETWORK, wolfram.WF_TIMEOUT):
            raise NetworkError(f"{did}: DID lookup failed ({detail or f'wolfram status {status}'})")
        raise ProfileError(f"{did}: DID lookup failed ({detail or f'wolfram status {status}'})")

    def resolve_handle(self, handle: str) -> str:
        """Resolve a handle to a DID.

        Wolfram tries DNS TXT and then the HTTPS well-known file. When both fail
        and a resolver is configured, its com.atproto.identity.resolveHandle is
        asked as a last resort. Callers must still check the DID document
        claims the handle.
        """
        handle = handle.lower().lstrip("@")
        if not HANDLE_RE.match(handle):
            raise ProfileError(f"not a valid handle: {handle!r}")
        try:
            did = self._wire_handle(handle)
            if not DID_RE.match(did):
                raise ProfileError(f"{handle}: lookup did not return a DID")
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
        doc = self._wire_did_document(did)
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


def _host_does_not_exist(host: str) -> bool:
    """True when DNS says the name does not exist (EAI_NONAME), as opposed to
    being unreachable (EAI_AGAIN, offline)."""
    try:
        socket.getaddrinfo(host, None)
    except socket.gaierror as e:
        return e.errno == socket.EAI_NONAME
    except OSError:
        return False
    return False


def cid_matches(cid: str, data: bytes) -> bool:
    """Check data against a blob CID. Wolfram computes the CID of the bytes; only
    the raw sha2-256 form (bafkrei...) is judged, other forms pass."""
    if not CID_RE.match(cid):
        return False
    if not cid.startswith("bafkrei"):
        return True
    return wolfram.raw_cid(data) == cid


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
