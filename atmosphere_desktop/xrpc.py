"""HTTP through libwolfram's transport.

Wolfram (https://github.com/ewanc26/wolfram) owns the HTTP stack: libcurl,
TLS, redirects, size limits and DPoP nonce capture. This module is the one
place the app makes plain (unsigned) HTTP requests, by binding that transport
with ctypes. `atproto.Client` builds on it; nothing else opens a socket.

The module needs libwolfram (see `wolfram.available()`).
"""

from __future__ import annotations

import ctypes
import json
from ctypes import POINTER, Structure, byref, c_char_p, c_long, c_size_t, c_uint, c_void_p
from urllib.parse import urlsplit

from .wolfram import (WF_HTTP, WF_NETWORK, WF_OK, WF_TIMEOUT, WF_TLS, ClientAuth, ServerMetadata,
                      SessionState, WolframError, _lib_or_raise, session_to_json)


class HttpFailure(Exception):
    """A request failed before or instead of a normal HTTP answer."""

    def __init__(self, kind: str, message: str):
        super().__init__(message)
        self.kind = kind  # "network", "tls" or "invalid"


class HttpStatus(Exception):
    """The server answered with a non-2xx status."""

    def __init__(self, status: int, error: str | None, message: str | None, nonce: str | None):
        super().__init__(f"HTTP {status}" + (f" {error}" if error else ""))
        self.status, self.error, self.message, self.nonce = status, error, message, nonce


class RateLimit(Structure):
    _fields_ = [("present", c_uint), ("limit", c_long), ("remaining", c_long),
                ("reset", c_long), ("policy_quota", c_long), ("policy_window", c_long)]


class Response(Structure):
    """Mirror of wf_response (include/wolfram/xrpc.h)."""
    _fields_ = [("status", c_long), ("body", c_void_p), ("body_len", c_size_t),
                ("dpop_nonce", c_void_p), ("set_cookie", c_void_p), ("location", c_void_p),
                ("rate_limit", RateLimit), ("header_block", c_void_p)]


class Header(Structure):
    _fields_ = [("name", c_char_p), ("value", c_char_p)]


class Param(Structure):
    _fields_ = [("name", c_char_p), ("value", c_char_p)]


_SIGNATURES = {
    "wf_xrpc_client_set_https_only": (None, [c_void_p, ctypes.c_int]),
    "wf_xrpc_client_set_max_redirects": (None, [c_void_p, c_long]),
    "wf_xrpc_client_set_max_response_bytes": (None, [c_void_p, c_size_t]),
    "wf_xrpc_client_set_total_timeout_ms": (None, [c_void_p, c_long]),
    "wf_xrpc_client_set_user_agent": (ctypes.c_int, [c_void_p, c_char_p]),
    "wf_http_get_with_headers": (ctypes.c_int, [c_void_p, c_char_p, POINTER(Header), c_size_t,
                                               POINTER(Response)]),
    "wf_http_post": (ctypes.c_int, [c_void_p, c_char_p, c_char_p, c_char_p, POINTER(Header),
                                    c_size_t, POINTER(Response)]),
    "wf_xrpc_upload_blob_with_headers": (ctypes.c_int, [c_void_p, c_char_p, c_void_p, c_size_t,
                                                       c_char_p, POINTER(Header), c_size_t,
                                                       POINTER(Response)]),
    "wf_response_free": (None, [POINTER(Response)]),
    "wf_xrpc_client_set_proxy": (ctypes.c_int, [c_void_p, c_char_p]),
    "wf_auth_client_new": (c_void_p, [c_void_p, POINTER(SessionState), POINTER(ServerMetadata),
                                      POINTER(ClientAuth)]),
    "wf_auth_client_free": (None, [c_void_p]),
    "wf_auth_client_ensure_valid": (ctypes.c_int, [c_void_p]),
    "wf_auth_client_query_params": (ctypes.c_int, [c_void_p, c_char_p, POINTER(Param), c_size_t,
                                                  POINTER(Response)]),
    "wf_auth_client_procedure": (ctypes.c_int, [c_void_p, c_char_p, c_char_p, POINTER(Response)]),
    "wf_auth_client_upload_blob": (ctypes.c_int, [c_void_p, c_char_p, c_void_p, c_size_t,
                                                 c_char_p, POINTER(Response)]),
}
_bound = False


def _bind():
    global _bound
    lib = _lib_or_raise()
    if not _bound:
        for name, (restype, argtypes) in _SIGNATURES.items():
            fn = getattr(lib, name)
            fn.restype = restype
            fn.argtypes = argtypes
        _bound = True
    return lib


def _owned_text(ptr) -> str | None:
    return ctypes.cast(ptr, c_char_p).value.decode("utf-8", "replace") if ptr else None


def _error_fields(body: bytes) -> tuple[str | None, str | None]:
    """(error name, message) from an XRPC error envelope, when there is one."""
    try:
        obj = json.loads(body)
    except ValueError:
        return None, None
    if isinstance(obj, dict):
        error, message = obj.get("error"), obj.get("message")
        return (error if isinstance(error, str) else None,
                message if isinstance(message, str) else None)
    return None, None


class Http:
    """One Wolfram HTTP client, bound to the origin of `base_url`.

    Use it as a context manager. Every request is limited to `max_bytes` of
    body and `timeout` seconds in all, and refuses a redirect to plain HTTP
    when the request itself is HTTPS."""

    def __init__(self, base_url: str, *, max_bytes: int, timeout: float,
                 ca_file: str | None = None, user_agent: str | None = None):
        self._lib = _bind()
        parts = urlsplit(base_url)
        origin = f"{parts.scheme}://{parts.netloc}"
        self._client = self._lib.wf_xrpc_client_new(origin.encode())
        if not self._client:
            raise WolframError(f"HTTP client for {origin}", -1)
        if parts.scheme == "https":
            self._lib.wf_xrpc_client_set_https_only(self._client, 1)
        self._lib.wf_xrpc_client_set_max_redirects(self._client, 5)
        self._lib.wf_xrpc_client_set_max_response_bytes(self._client, max_bytes)
        self._lib.wf_xrpc_client_set_total_timeout_ms(self._client, int(timeout * 1000))
        if ca_file:
            # Wolfram trusts this file instead of the system store.
            self._lib.wf_xrpc_client_set_ca_bundle(self._client, ca_file.encode())
        if user_agent:
            self._lib.wf_xrpc_client_set_user_agent(self._client, user_agent.encode())

    def close(self) -> None:
        if self._client:
            self._lib.wf_xrpc_client_free(self._client)
            self._client = None

    def __enter__(self) -> "Http":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    @property
    def handle(self):
        return self._client

    @staticmethod
    def _headers(headers: dict | None):
        items = [(str(k).encode(), str(v).encode()) for k, v in (headers or {}).items()]
        return (Header * len(items))(*[Header(k, v) for k, v in items]), len(items)

    def get(self, url: str, headers: dict | None = None) -> tuple[bytes, str | None]:
        arr, count = self._headers(headers)
        resp = Response()
        status = self._lib.wf_http_get_with_headers(self._client, url.encode(), arr, count,
                                                    byref(resp))
        return self._finish(status, resp)

    def post(self, url: str, body: str, content_type: str,
             headers: dict | None = None) -> tuple[bytes, str | None]:
        arr, count = self._headers(headers)
        resp = Response()
        status = self._lib.wf_http_post(self._client, url.encode(), content_type.encode(),
                                        body.encode(), arr, count, byref(resp))
        return self._finish(status, resp)

    def upload_blob(self, nsid: str, data: bytes, content_type: str,
                    headers: dict | None = None) -> tuple[bytes, str | None]:
        arr, count = self._headers(headers)
        buf = ctypes.create_string_buffer(data, len(data))
        resp = Response()
        status = self._lib.wf_xrpc_upload_blob_with_headers(
            self._client, nsid.encode(), ctypes.cast(buf, c_void_p), len(data),
            content_type.encode(), arr, count, byref(resp))
        return self._finish(status, resp)

    def _finish(self, status: int, resp: Response) -> tuple[bytes, str | None]:
        """(body, DPoP nonce) for a 2xx answer; raise for anything else."""
        try:
            body = ctypes.string_at(resp.body, resp.body_len) if resp.body and resp.body_len else b""
            nonce = _owned_text(resp.dpop_nonce)
            code = resp.status
        finally:
            self._lib.wf_response_free(byref(resp))
        if status == WF_OK and 200 <= code < 300:
            return body, nonce
        if status == WF_HTTP or (status == WF_OK and code):
            error, message = _error_fields(body)
            raise HttpStatus(code, error, message, nonce)
        text = self.last_error() or f"wolfram status {status}"
        if status == WF_TLS:
            raise HttpFailure("tls", text)
        if status in (WF_NETWORK, WF_TIMEOUT):
            raise HttpFailure("network", text)
        raise HttpFailure("invalid", text)

    def last_error(self) -> str | None:
        text = self._lib.wf_xrpc_last_error(self._client)
        return text.decode("utf-8", "replace") if text else None


class AuthClient:
    """Wolfram's authenticated client for an OAuth session (wf_auth_client).

    Wolfram sends `Authorization: DPoP` with a proof for each request, keeps the
    server's nonce, and refreshes a rejected token. It updates `session` in
    place; read `tokens()` to see whether the stored copy is out of date.

    Takes ownership of `http`, `server` and `session`: `close()` frees them."""

    def __init__(self, http: Http, session: SessionState, server: ServerMetadata,
                 auth: ClientAuth):
        self._lib = _bind()
        self.http, self.session, self._server, self._auth = http, session, server, auth
        self._ac = self._lib.wf_auth_client_new(http.handle, byref(session), byref(server),
                                                byref(auth))
        if not self._ac:
            self.close()
            raise WolframError("OAuth client", -1)

    def close(self) -> None:
        if self._ac:
            self._lib.wf_auth_client_free(self._ac)
            self._ac = None
        if self.http is not None:
            self.http.close()
            self.http = None
            self._lib.wf_oauth_server_metadata_free(byref(self._server))
            self._lib.wf_oauth_session_state_free(byref(self.session))

    def __del__(self):
        if getattr(self, "http", None) is not None:
            self.close()

    def tokens(self) -> tuple:
        s = self.session
        return s.access_token, s.refresh_token, s.expires_at

    def serialize(self) -> str:
        return session_to_json(self.session)

    def ensure_valid(self) -> int:
        """Refresh a missing or expired token. Returns a wf_status."""
        return self._lib.wf_auth_client_ensure_valid(self._ac)

    def set_proxy(self, service: str | None) -> None:
        status = self._lib.wf_xrpc_client_set_proxy(self.http.handle,
                                                    service.encode() if service else None)
        if status != WF_OK:
            raise WolframError("atproto-proxy", status)

    def query(self, nsid: str, params: list[tuple[str, str]]) -> bytes:
        arr = (Param * len(params))(*[Param(k.encode(), v.encode()) for k, v in params])
        resp = Response()
        status = self._lib.wf_auth_client_query_params(self._ac, nsid.encode(), arr, len(params),
                                                       byref(resp))
        return self.http._finish(status, resp)[0]

    def procedure(self, nsid: str, body: str) -> bytes:
        resp = Response()
        status = self._lib.wf_auth_client_procedure(self._ac, nsid.encode(), body.encode(),
                                                    byref(resp))
        return self.http._finish(status, resp)[0]

    def upload_blob(self, nsid: str, data: bytes, content_type: str) -> bytes:
        buf = ctypes.create_string_buffer(data, len(data))
        resp = Response()
        status = self._lib.wf_auth_client_upload_blob(
            self._ac, nsid.encode(), ctypes.cast(buf, c_void_p), len(data),
            content_type.encode(), byref(resp))
        return self.http._finish(status, resp)[0]


__all__ = ["AuthClient", "Http", "HttpFailure", "HttpStatus", "Response", "Header", "Param"]
