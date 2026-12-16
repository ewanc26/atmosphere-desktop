"""ctypes binding to libwolfram, the app's protocol layer.

Wolfram (https://github.com/ewanc26/wolfram) owns the protocol code: HTTP,
handle and DID resolution, CIDs, PKCE, DPoP keys and proofs, pushed
authorisation requests, the callback check and token refresh. This module and
xrpc.py only mirror the C structs and call them, using the standard library,
so the app keeps no pip dependencies.

The library is required. It is found through ATMOSPHERE_WOLFRAM_LIB (a path)
or the system loader; when it cannot be loaded, `available()` is False and the
command line says why and stops.
"""

from __future__ import annotations

import ctypes
import ctypes.util
import json
import os
import time
from ctypes import (POINTER, Structure, byref, c_char_p, c_int, c_int64,
                    c_size_t, c_void_p)

ENV_LIB = "ATMOSPHERE_WOLFRAM_LIB"
PKCE_VERIFIER_MAX = 128
PKCE_CHALLENGE_LEN = 43
WF_OK = 0
# wf_status values the app tells apart (include/wolfram/xrpc.h).
WF_NETWORK = 3
WF_HTTP = 4
WF_PARSE = 5
WF_NOT_FOUND = 6
WF_TIMEOUT = 18
WF_TLS = 28


class WolframError(Exception):
    """A libwolfram call returned a non-zero status."""

    def __init__(self, what: str, status: int):
        super().__init__(f"{what} failed (wolfram status {status})")
        self.status = status


class Cid(Structure):
    """Mirror of wf_cid (include/wolfram/repo/cid.h)."""
    _fields_ = [("bytes", ctypes.c_ubyte * 36), ("len", c_size_t)]


class StringList(Structure):
    _fields_ = [("items", POINTER(c_char_p)), ("count", c_size_t)]


class ServerMetadata(Structure):
    _fields_ = [
        ("issuer", c_char_p),
        ("authorization_endpoint", c_char_p),
        ("token_endpoint", c_char_p),
        ("revocation_endpoint", c_char_p),
        ("pushed_authorization_request_endpoint", c_char_p),
        ("response_types_supported", StringList),
        ("grant_types_supported", StringList),
        ("code_challenge_methods_supported", StringList),
        ("token_endpoint_auth_methods_supported", StringList),
        ("token_endpoint_auth_signing_alg_values_supported", StringList),
        ("scopes_supported", StringList),
        ("dpop_signing_alg_values_supported", StringList),
        ("protected_resources", StringList),
        ("authorization_response_iss_parameter_supported", c_int),
        ("require_pushed_authorization_requests", c_int),
        ("require_request_uri_registration", c_int),
        ("require_request_uri_registration_present", c_int),
        ("client_id_metadata_document_supported", c_int),
    ]


class ClientMetadata(Structure):
    _fields_ = [
        ("client_id", c_char_p),
        ("client_name", c_char_p),
        ("client_uri", c_char_p),
        ("scope", c_char_p),
        ("token_endpoint_auth_method", c_char_p),
        ("token_endpoint_auth_signing_alg", c_char_p),
        ("jwks_uri", c_char_p),
        ("jwks_json", c_char_p),
        ("application_type", c_char_p),
        ("redirect_uris", StringList),
        ("response_types", StringList),
        ("grant_types", StringList),
        ("dpop_bound_access_tokens", c_int),
        ("dpop_bound_access_tokens_present", c_int),
    ]


class ClientAuth(Structure):
    # NULL signing_key selects the `none` client authentication method.
    _fields_ = [
        ("client_id", c_char_p),
        ("authorization_server_issuer", c_char_p),
        ("signing_key", c_void_p),
        ("key_id", c_char_p),
    ]


class AuthorizationBeginOptions(Structure):
    _fields_ = [
        ("redirect_uri", c_char_p),
        ("scope", c_char_p),
        ("login_hint", c_char_p),
        ("app_state", c_char_p),
        ("now", c_int64),
        ("state_ttl", c_int64),
    ]


class AuthorizationBeginResult(Structure):
    _fields_ = [
        ("authorization_url", c_char_p),
        ("state", c_char_p),
        ("state_json", c_char_p),
    ]


class CallbackParams(Structure):
    _fields_ = [
        ("response", c_char_p),
        ("state", c_char_p),
        ("code", c_char_p),
        ("issuer", c_char_p),
        ("error", c_char_p),
        ("error_description", c_char_p),
    ]


class SessionState(Structure):
    _fields_ = [
        ("issuer", c_char_p),
        ("subject", c_char_p),
        ("audience", c_char_p),
        ("scope", c_char_p),
        ("access_token", c_char_p),
        ("refresh_token", c_char_p),
        ("client_auth_key_id", c_char_p),
        ("expires_at", c_int64),
        ("dpop_key", c_void_p),
    ]


class AuthorizationCompleteResult(Structure):
    _fields_ = [
        ("session", SessionState),
        ("session_json", c_char_p),
        ("app_state", c_char_p),
        ("error", c_char_p),
        ("error_description", c_char_p),
    ]


class AuthorizationState(Structure):
    _fields_ = [
        ("issuer", c_char_p),
        ("code_verifier", c_char_p),
        ("app_state", c_char_p),
        ("client_auth_key_id", c_char_p),
        ("expires_at", c_int64),
        ("dpop_key", c_void_p),
    ]


class CallbackResult(Structure):
    _fields_ = [
        ("state", c_char_p),
        ("code", c_char_p),
        ("issuer", c_char_p),
        ("error", c_char_p),
        ("error_description", c_char_p),
    ]


class TokenResponse(Structure):
    _fields_ = [
        ("access_token", c_char_p),
        ("token_type", c_char_p),
        ("sub", c_char_p),
        ("scope", c_char_p),
        ("refresh_token", c_char_p),
        ("expires_in", c_int64),
        ("expires_in_present", c_int),
    ]


class Pkce(Structure):
    _fields_ = [
        ("verifier", ctypes.c_char * (PKCE_VERIFIER_MAX + 1)),
        ("challenge", ctypes.c_char * (PKCE_CHALLENGE_LEN + 1)),
    ]


class DpopProofOptions(Structure):
    _fields_ = [
        ("http_method", c_char_p),
        ("http_uri", c_char_p),
        ("nonce", c_char_p),
        ("access_token", c_char_p),
        ("jti", c_char_p),
        ("issued_at", c_int64),
    ]


class SyntaxAturi(Structure):
    """wf_syntax_aturi: the parts point into `alloc`, freed by wf_syntax_aturi_free."""
    _fields_ = [
        ("authority", c_char_p),
        ("collection", c_char_p),
        ("record_key", c_char_p),
        ("fragment", c_char_p),
        ("alloc", c_void_p),
    ]


class SpaceUri(Structure):
    """wf_space_uri: every string is owned and freed by wf_space_uri_free.
    The author, collection and record key are NULL in a space reference."""
    _fields_ = [
        ("authority", c_char_p),
        ("type", c_char_p),
        ("skey", c_char_p),
        ("author", c_char_p),
        ("collection", c_char_p),
        ("rkey", c_char_p),
    ]


_SIGNATURES = {
    # name: (restype, argtypes)
    "wf_syntax_aturi_parse": (c_int, [c_char_p, POINTER(SyntaxAturi)]),
    "wf_syntax_aturi_free": (None, [POINTER(SyntaxAturi)]),
    "wf_space_uri_parse": (c_int, [c_char_p, POINTER(SpaceUri)]),
    "wf_space_uri_free": (None, [POINTER(SpaceUri)]),
    "wf_oauth_string_free": (None, [c_void_p]),
    "wf_oauth_pkce_generate": (c_int, [POINTER(Pkce)]),
    "wf_oauth_dpop_key_generate": (c_int, [POINTER(c_void_p)]),
    "wf_oauth_dpop_key_free": (None, [c_void_p]),
    "wf_oauth_dpop_proof_create": (c_int, [c_void_p, POINTER(DpopProofOptions),
                                           POINTER(c_void_p)]),
    "wf_oauth_server_metadata_parse": (c_int, [c_char_p, c_size_t, c_char_p,
                                               POINTER(ServerMetadata)]),
    "wf_oauth_server_metadata_free": (None, [POINTER(ServerMetadata)]),
    "wf_oauth_client_metadata_parse": (c_int, [c_char_p, c_size_t, c_char_p,
                                               POINTER(ClientMetadata)]),
    "wf_oauth_client_metadata_free": (None, [POINTER(ClientMetadata)]),
    "wf_oauth_authorization_begin": (c_int, [c_void_p, POINTER(ServerMetadata),
                                             POINTER(ClientMetadata),
                                             POINTER(ClientAuth),
                                             POINTER(AuthorizationBeginOptions),
                                             POINTER(AuthorizationBeginResult)]),
    "wf_oauth_authorization_begin_result_free": (None, [POINTER(AuthorizationBeginResult)]),
    "wf_oauth_authorization_complete": (c_int, [c_void_p, POINTER(ServerMetadata),
                                                POINTER(ClientMetadata),
                                                POINTER(ClientAuth),
                                                POINTER(CallbackParams), c_char_p,
                                                c_char_p, c_size_t, c_char_p,
                                                c_int64,
                                                POINTER(AuthorizationCompleteResult)]),
    "wf_oauth_authorization_complete_result_free": (None, [POINTER(AuthorizationCompleteResult)]),
    "wf_oauth_session_state_parse": (c_int, [c_char_p, c_size_t, c_char_p,
                                             POINTER(SessionState)]),
    "wf_oauth_authorization_state_parse": (c_int, [c_char_p, c_size_t, c_int64,
                                                  POINTER(AuthorizationState)]),
    "wf_oauth_authorization_state_free": (None, [POINTER(AuthorizationState)]),
    "wf_oauth_callback_validate": (c_int, [POINTER(CallbackParams), c_char_p, c_char_p,
                                           c_int, POINTER(CallbackResult)]),
    "wf_oauth_callback_result_free": (None, [POINTER(CallbackResult)]),
    "wf_oauth_exchange_code_with_auth": (c_int, [c_void_p, c_char_p, c_void_p,
                                                 POINTER(ClientAuth), c_char_p, c_char_p,
                                                 c_char_p, POINTER(TokenResponse)]),
    "wf_oauth_token_response_free": (None, [POINTER(TokenResponse)]),
    "wf_oauth_session_state_create": (c_int, [c_char_p, c_char_p, c_void_p,
                                              POINTER(TokenResponse), c_char_p, c_int64,
                                              POINTER(SessionState)]),
    "wf_oauth_session_state_serialize": (c_int, [POINTER(SessionState),
                                                 POINTER(c_void_p)]),
    "wf_oauth_session_state_free": (None, [POINTER(SessionState)]),
    "wf_oauth_session_refresh": (c_int, [c_void_p, POINTER(ServerMetadata),
                                         POINTER(ClientAuth), POINTER(SessionState),
                                         c_int64]),
    "wf_did_set_plc_directory": (c_int, [c_char_p]),
    "wf_did_resolve_raw_status": (c_int, [c_void_p, c_char_p, POINTER(c_void_p),
                                          POINTER(ctypes.c_long)]),
    "wf_handle_resolve": (c_int, [c_void_p, c_char_p, POINTER(c_void_p)]),
    "wf_cid_of_bytes": (c_int, [c_char_p, c_size_t, POINTER(Cid)]),
    "wf_cid_to_string": (c_void_p, [POINTER(Cid)]),
    "wf_oauth_revoke": (c_int, [c_void_p, c_char_p, c_void_p, POINTER(ClientAuth), c_char_p]),
    "wf_xrpc_client_new": (c_void_p, [c_char_p]),
    "wf_xrpc_client_free": (None, [c_void_p]),
    "wf_xrpc_last_error": (c_char_p, [c_void_p]),
    "wf_xrpc_client_set_ca_bundle": (None, [c_void_p, c_char_p]),
    "wf_syntax_did_is_valid": (c_int, [c_char_p]),
    "wf_syntax_did_plc_is_valid": (c_int, [c_char_p]),
    "wf_syntax_handle_is_valid": (c_int, [c_char_p]),
    "wf_syntax_nsid_is_valid": (c_int, [c_char_p]),
    "wf_syntax_record_key_is_valid": (c_int, [c_char_p]),
}

_lib = None
_load_error = None


def _find_path() -> str | None:
    env = os.environ.get(ENV_LIB)
    if env:
        return env
    return ctypes.util.find_library("wolfram")


def _load():
    global _lib, _load_error
    if _lib is not None or _load_error is not None:
        return _lib
    path = _find_path()
    if not path:
        _load_error = "libwolfram not found (set ATMOSPHERE_WOLFRAM_LIB)"
        return None
    try:
        lib = ctypes.CDLL(path)
        for name, (restype, argtypes) in _SIGNATURES.items():
            fn = getattr(lib, name)
            fn.restype = restype
            fn.argtypes = argtypes
    except (OSError, AttributeError) as exc:
        _load_error = f"cannot load libwolfram from {path}: {exc}"
        return None
    _lib = lib
    return _lib


def available() -> bool:
    return _load() is not None


def unavailable_reason() -> str | None:
    _load()
    return _load_error


def _check(status: int, what: str) -> None:
    if status != WF_OK:
        raise WolframError(what, status)


def _lib_or_raise():
    lib = _load()
    if lib is None:
        raise WolframError(_load_error or "libwolfram unavailable", -1)
    return lib


def _text(value) -> str | None:
    if value is None:
        return None
    return value.decode("utf-8") if isinstance(value, bytes) else value


def _owned_string(lib, ptr) -> str | None:
    """Copy a heap string returned by Wolfram and free it."""
    if not ptr:
        return None
    text = ctypes.cast(ptr, c_char_p).value.decode("utf-8")
    lib.wf_oauth_string_free(ptr)
    return text


def _free(ptr) -> None:
    """Release a heap string Wolfram returned (they are plain malloc memory)."""
    _libc().free(ptr)


_libc_handle = None


def _libc():
    global _libc_handle
    if _libc_handle is None:
        _libc_handle = ctypes.CDLL(ctypes.util.find_library("c"))
        _libc_handle.free.argtypes = [c_void_p]
        _libc_handle.free.restype = None
    return _libc_handle


def _take_string(ptr) -> str | None:
    if not ptr:
        return None
    try:
        return ctypes.cast(ptr, c_char_p).value.decode("utf-8", "replace")
    finally:
        _free(ptr)


def resolve_handle(transport, handle: str) -> tuple[int, str | None]:
    """(status, DID) from Wolfram's handle resolution: DNS TXT, then well-known."""
    lib = _lib_or_raise()
    out = c_void_p()
    status = lib.wf_handle_resolve(transport, handle.encode(), byref(out))
    return status, (_take_string(out.value) if status == WF_OK else None)


def did_document(transport, did: str) -> tuple[int, int, str | None]:
    """(status, HTTP status of a refusal or 0, raw DID document JSON)."""
    lib = _lib_or_raise()
    out = c_void_p()
    http = ctypes.c_long(0)
    status = lib.wf_did_resolve_raw_status(transport, did.encode(), byref(out), byref(http))
    return status, http.value, (_take_string(out.value) if status == WF_OK else None)


def _syntax(name: str, text) -> bool:
    """Whether Wolfram's syntax check accepts `text`. Anything that is not a
    string, or holds a NUL that C would cut short, is refused."""
    if not isinstance(text, str) or "\x00" in text:
        return False
    try:
        raw = text.encode("utf-8")
    except UnicodeEncodeError:
        return False
    return bool(getattr(_lib_or_raise(), name)(raw))


def did_is_supported(did) -> bool:
    """A DID the app accepts: did:plc (strict PLC form) or did:web. Other
    methods are refused even though the generic DID grammar allows them."""
    if isinstance(did, str) and did.startswith("did:plc:"):
        return _syntax("wf_syntax_did_plc_is_valid", did)
    if isinstance(did, str) and did.startswith("did:web:"):
        return _syntax("wf_syntax_did_is_valid", did)
    return False


def handle_is_valid(handle) -> bool:
    return _syntax("wf_syntax_handle_is_valid", handle)


def nsid_is_valid(nsid) -> bool:
    return _syntax("wf_syntax_nsid_is_valid", nsid)


def aturi_parts(uri) -> tuple[str, str | None, str | None] | None:
    """(authority, collection, record key) of a strict at:// URI, or None if
    Wolfram refuses it. Wolfram also accepts a fragment, which is dropped."""
    if not isinstance(uri, str) or "\x00" in uri:
        return None
    try:
        raw = uri.encode("utf-8")
    except UnicodeEncodeError:
        return None
    lib = _lib_or_raise()
    parsed = SyntaxAturi()
    if not lib.wf_syntax_aturi_parse(raw, byref(parsed)):
        return None
    try:
        return _text(parsed.authority), _text(parsed.collection), _text(parsed.record_key)
    finally:
        lib.wf_syntax_aturi_free(byref(parsed))


def space_uri_parts(uri) -> tuple[str, str, str, str | None, str | None, str | None] | None:
    """(authority, type, skey, author, collection, rkey) of an at:space/ URI,
    with the last three None for a space reference, or None if Wolfram refuses
    it. A query or a fragment is refused."""
    if not isinstance(uri, str) or "\x00" in uri:
        return None
    try:
        raw = uri.encode("utf-8")
    except UnicodeEncodeError:
        return None
    lib = _lib_or_raise()
    parsed = SpaceUri()
    if lib.wf_space_uri_parse(raw, byref(parsed)) != WF_OK:
        return None
    try:
        return (_text(parsed.authority), _text(parsed.type), _text(parsed.skey),
                _text(parsed.author), _text(parsed.collection), _text(parsed.rkey))
    finally:
        lib.wf_space_uri_free(byref(parsed))


def _text(value) -> str | None:
    return value.decode() if value is not None else None


def record_key_is_valid(key) -> bool:
    return _syntax("wf_syntax_record_key_is_valid", key)


def raw_cid(data: bytes) -> str:
    """The CID string of `data` as an AT Protocol blob (CIDv1, raw, sha2-256)."""
    lib = _lib_or_raise()
    cid = Cid()
    _check(lib.wf_cid_of_bytes(data, len(data), byref(cid)), "CID")
    return _take_string(lib.wf_cid_to_string(byref(cid))) or ""


def pkce() -> tuple[str, str]:
    """Return a fresh (verifier, challenge) pair."""
    lib = _lib_or_raise()
    out = Pkce()
    _check(lib.wf_oauth_pkce_generate(byref(out)), "PKCE generation")
    return out.verifier.decode(), out.challenge.decode()


def dpop_proof(key_ptr, method: str, uri: str, *, nonce: str | None = None,
               access_token: str | None = None, now: int | None = None) -> str:
    """Create an ES256 DPoP proof JWT for one request."""
    lib = _lib_or_raise()
    opts = DpopProofOptions(
        http_method=method.encode(),
        http_uri=uri.encode(),
        nonce=nonce.encode() if nonce else None,
        access_token=access_token.encode() if access_token else None,
        jti=None,
        issued_at=int(now if now is not None else time.time()),
    )
    out = c_void_p()
    _check(lib.wf_oauth_dpop_proof_create(key_ptr, byref(opts), byref(out)),
           "DPoP proof")
    return _owned_string(lib, out.value)


class Metadata:
    """Parsed server metadata, with the fields the sign-in flow needs."""

    def __init__(self, struct: ServerMetadata):
        self._s = struct

    @property
    def issuer(self) -> str:
        return _text(self._s.issuer)

    @property
    def authorization_endpoint(self) -> str:
        return _text(self._s.authorization_endpoint)

    @property
    def token_endpoint(self) -> str:
        return _text(self._s.token_endpoint)

    @property
    def pushed_authorization_request_endpoint(self) -> str:
        return _text(self._s.pushed_authorization_request_endpoint)

    @property
    def revocation_endpoint(self) -> str:
        return _text(self._s.revocation_endpoint)


def parse_server_metadata(document: bytes | str, expected_issuer: str):
    """Validate an authorisation-server metadata document."""
    lib = _lib_or_raise()
    raw = document.encode() if isinstance(document, str) else document
    out = ServerMetadata()
    _check(lib.wf_oauth_server_metadata_parse(raw, len(raw), expected_issuer.encode(),
                                              byref(out)), "server metadata")
    return out


def loopback_client_metadata(client_id: str, redirect_uri: str, scope: str) -> bytes:
    """The JSON a public loopback client presents, built locally.

    A loopback client has no hosted metadata document, so the app builds it
    from the same values it sends in the client_id.
    """
    return json.dumps({
        "client_id": client_id,
        "application_type": "native",
        "dpop_bound_access_tokens": True,
        "grant_types": ["authorization_code", "refresh_token"],
        "response_types": ["code"],
        "redirect_uris": [redirect_uri],
        "scope": scope,
        "token_endpoint_auth_method": "none",
    }, separators=(",", ":")).encode()


def parse_client_metadata(document: bytes, client_id: str) -> ClientMetadata:
    lib = _lib_or_raise()
    out = ClientMetadata()
    _check(lib.wf_oauth_client_metadata_parse(document, len(document),
                                              client_id.encode(), byref(out)),
           "client metadata")
    return out


def session_from_json(session_json: str, subject: str) -> SessionState:
    lib = _lib_or_raise()
    raw = session_json.encode()
    out = SessionState()
    _check(lib.wf_oauth_session_state_parse(raw, len(raw), subject.encode(), byref(out)),
           "session state")
    return out


def session_to_json(session: SessionState) -> str:
    lib = _lib_or_raise()
    out = c_void_p()
    _check(lib.wf_oauth_session_state_serialize(byref(session), byref(out)),
           "session serialise")
    return _owned_string(lib, out.value)


def set_plc_directory(base_url: str | None) -> None:
    """Fetch did:plc documents from `base_url` (None restores plc.directory)."""
    lib = _lib_or_raise()
    _check(lib.wf_did_set_plc_directory(base_url.encode() if base_url else None),
           "PLC directory")


def revoke(transport, revocation_endpoint: str, session: SessionState, client_id: str,
           token: str) -> None:
    """Revoke `token` on the server, presenting the session's DPoP key."""
    lib = _lib_or_raise()
    auth = ClientAuth(client_id=client_id.encode(), authorization_server_issuer=None,
                      signing_key=None, key_id=None)
    _check(lib.wf_oauth_revoke(transport, revocation_endpoint.encode(), session.dpop_key,
                               byref(auth), token.encode()), "token revocation")


def session_free(session: SessionState) -> None:
    _lib_or_raise().wf_oauth_session_state_free(byref(session))


__all__ = [
    "ENV_LIB", "WolframError", "resolve_handle", "did_document", "raw_cid", "did_is_supported", "handle_is_valid", "nsid_is_valid", "record_key_is_valid", "available", "unavailable_reason", "pkce",
    "dpop_proof", "parse_server_metadata", "parse_client_metadata",
    "loopback_client_metadata", "session_from_json", "session_to_json", "session_free", "set_plc_directory", "revoke", "Metadata", "ServerMetadata", "ClientMetadata",
    "ClientAuth", "AuthorizationBeginOptions", "AuthorizationBeginResult",
    "CallbackParams", "SessionState", "AuthorizationCompleteResult",
]
