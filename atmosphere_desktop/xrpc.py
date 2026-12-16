"""Generic XRPC calls through libwolfram's transport.

Wolfram (https://github.com/ewanc26/wolfram) owns the HTTP, JSON envelope and
retry handling. This module only exposes three calls, query, procedure and
blob upload, with JSON in and JSON out, so the app does not build its own
HTTP requests for the PDS. Bearer-token sessions (app passwords) attach their
access token with `Xrpc.set_bearer`.

The module needs libwolfram (see `wolfram.available()`). Callers that must
work without it should check that first.
"""

from __future__ import annotations

import ctypes
import json
from ctypes import POINTER, Structure, byref, c_char_p, c_long, c_size_t, c_uint, c_void_p

from . import wolfram
from .wolfram import WF_OK, WolframError, _check, _lib_or_raise


class XrpcError(Exception):
    """The server answered with a non-2xx status, or the call failed."""

    def __init__(self, nsid: str, status: int, message: str | None):
        text = message or f"status {status}"
        super().__init__(f"{nsid} failed: {text}")
        self.nsid = nsid
        self.status = status
        self.message = message


class Param(Structure):
    _fields_ = [("name", c_char_p), ("value", c_char_p)]


class RateLimit(Structure):
    _fields_ = [("present", c_uint), ("limit", c_long), ("remaining", c_long),
                ("reset", c_long), ("policy_quota", c_long), ("policy_window", c_long)]


class Response(Structure):
    """Mirror of wf_response (include/wolfram/xrpc.h)."""
    _fields_ = [("status", c_long), ("body", c_void_p), ("body_len", c_size_t),
                ("dpop_nonce", c_void_p), ("set_cookie", c_void_p), ("location", c_void_p),
                ("rate_limit", RateLimit), ("header_block", c_void_p)]


_SIGNATURES = {
    "wf_xrpc_client_set_auth": (None, [c_void_p, c_char_p]),
    "wf_xrpc_client_set_https_only": (None, [c_void_p, ctypes.c_int]),
    "wf_xrpc_client_set_user_agent": (ctypes.c_int, [c_void_p, c_char_p]),
    "wf_xrpc_query_params": (ctypes.c_int, [c_void_p, c_char_p, POINTER(Param), c_size_t,
                                           POINTER(Response)]),
    "wf_xrpc_procedure": (ctypes.c_int, [c_void_p, c_char_p, c_char_p, POINTER(Response)]),
    "wf_xrpc_upload_blob": (ctypes.c_int, [c_void_p, c_char_p, c_void_p, c_size_t, c_char_p,
                                          POINTER(Response)]),
    "wf_response_free": (None, [POINTER(Response)]),
}


def _bind() -> None:
    lib = _lib_or_raise()
    for name, (restype, argtypes) in _SIGNATURES.items():
        fn = getattr(lib, name)
        fn.restype = restype
        fn.argtypes = argtypes


def _body_text(resp: Response) -> str:
    if not resp.body or not resp.body_len:
        return ""
    return ctypes.string_at(resp.body, resp.body_len).decode("utf-8", "replace")


def _error_message(body: str) -> str | None:
    try:
        obj = json.loads(body)
    except ValueError:
        return body.strip() or None
    if isinstance(obj, dict):
        return obj.get("message") or obj.get("error")
    return None


class Xrpc:
    """A client bound to one service (a PDS, or the appview for reads)."""

    def __init__(self, service_url: str, *, ca_file: str | None = None,
                 user_agent: str | None = None):
        wolfram_lib = _lib_or_raise()
        _bind()
        self._lib = wolfram_lib
        self._client = wolfram_lib.wf_xrpc_client_new(service_url.encode())
        if not self._client:
            raise WolframError(f"XRPC client for {service_url}", -1)
        if service_url.startswith("https://"):
            wolfram_lib.wf_xrpc_client_set_https_only(self._client, 1)
        if ca_file:
            wolfram_lib.wf_xrpc_client_set_ca_bundle(self._client, ca_file.encode())
        if user_agent:
            _check(wolfram_lib.wf_xrpc_client_set_user_agent(self._client, user_agent.encode()),
                   "set user agent")

    def close(self) -> None:
        if self._client:
            self._lib.wf_xrpc_client_free(self._client)
            self._client = None

    def __enter__(self) -> "Xrpc":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def set_bearer(self, access_jwt: str | None) -> None:
        self._lib.wf_xrpc_client_set_auth(self._client,
                                          access_jwt.encode() if access_jwt else None)

    def _finish(self, nsid: str, status: int, resp: Response) -> dict:
        try:
            body = _body_text(resp)
            code = resp.status
        finally:
            self._lib.wf_response_free(byref(resp))
        if status != WF_OK or not (200 <= code < 300):
            raise XrpcError(nsid, code, _error_message(body) or
                            self._last_error())
        if not body:
            return {}
        try:
            value = json.loads(body)
        except ValueError as exc:
            raise XrpcError(nsid, code, f"response is not JSON: {exc}") from exc
        if not isinstance(value, dict):
            raise XrpcError(nsid, code, "response is not a JSON object")
        return value

    def _last_error(self) -> str | None:
        text = self._lib.wf_xrpc_last_error(self._client)
        return text.decode("utf-8", "replace") if text else None

    def query(self, nsid: str, params: dict | None = None) -> dict:
        """GET an XRPC query. Lists become repeated parameters."""
        pairs = []
        for key, value in (params or {}).items():
            values = value if isinstance(value, (list, tuple)) else [value]
            for item in values:
                if item is None:
                    continue
                pairs.append((str(key).encode(),
                              (str(item).lower() if isinstance(item, bool) else str(item)).encode()))
        arr = (Param * len(pairs))(*[Param(k, v) for k, v in pairs])
        resp = Response()
        status = self._lib.wf_xrpc_query_params(self._client, nsid.encode(), arr, len(pairs),
                                                byref(resp))
        return self._finish(nsid, status, resp)

    def procedure(self, nsid: str, body: dict | None = None) -> dict:
        """POST an XRPC procedure with a JSON body."""
        payload = json.dumps(body if body is not None else {}).encode()
        resp = Response()
        status = self._lib.wf_xrpc_procedure(self._client, nsid.encode(), payload, byref(resp))
        return self._finish(nsid, status, resp)

    def upload_blob(self, data: bytes, mime: str, nsid: str = "com.atproto.repo.uploadBlob") -> dict:
        """Upload raw bytes and return the server's blob reference."""
        buf = ctypes.create_string_buffer(data, len(data))
        resp = Response()
        status = self._lib.wf_xrpc_upload_blob(self._client, nsid.encode(),
                                               ctypes.cast(buf, c_void_p), len(data),
                                               mime.encode(), byref(resp))
        return self._finish(nsid, status, resp)


__all__ = ["Xrpc", "XrpcError", "Response", "Param"]
