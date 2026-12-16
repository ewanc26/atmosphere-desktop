"""Sign in with OAuth, and make DPoP-bound API calls.

Wolfram does the protocol work: PKCE, the DPoP key and proofs, the pushed
authorisation request, the callback check and token refresh. This module
drives it and runs the one piece that belongs to the desktop app: a loopback
callback server on 127.0.0.1 that receives the redirect. API calls go through
Wolfram's authenticated client (wf_auth_client), which builds each DPoP proof,
keeps the server's nonce and refreshes a rejected token.

The public client has no hosted metadata document. Its client_id is the
loopback form (http://localhost?redirect_uri=...&scope=...), and its metadata
is built from the same values. See the README, "Sign-in".
"""

from __future__ import annotations

import ctypes
import html
import http.server
import json
import threading
import time
import urllib.parse

from . import wolfram
from .atproto import MAX_JSON_BYTES, Client, Identity, NetworkError, ProfileError
from .xrpc import AuthClient, HttpFailure, HttpStatus

SCOPE = "atproto transition:generic"
LOOPBACK_HOST = "127.0.0.1"
CALLBACK_PATH = "/callback"
SIGN_IN_TIMEOUT = 300          # seconds to wait for the browser
STATE_TTL = 600                # seconds the PAR request stays valid
SECRET_KEY = "oauth"           # keyring field holding the OAuth material


class OAuthError(ProfileError):
    """Sign-in or a DPoP call failed. The message never carries a token."""


def loopback_ids(port: int) -> tuple[str, str]:
    """(client_id, redirect_uri) for a loopback public client on `port`."""
    redirect = f"http://{LOOPBACK_HOST}:{port}{CALLBACK_PATH}"
    client_id = "http://localhost?" + urllib.parse.urlencode({"redirect_uri": redirect, "scope": SCOPE})
    return client_id, redirect


class _CallbackHandler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):  # noqa: N802 (stdlib naming)
        parts = urllib.parse.urlsplit(self.path)
        if parts.path != CALLBACK_PATH:
            self.send_error(404)
            return
        if self.server.result is None:
            self.server.result = dict(urllib.parse.parse_qsl(parts.query, keep_blank_values=True))
            self.server.done.set()
        page = ("<!doctype html><meta charset=utf-8><title>Signed in</title>"
                "<p>Signed in. You can close this window.</p>")
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(page.encode())))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(page.encode())

    def log_message(self, format, *args):  # the query carries the code: log nothing
        pass


class CallbackServer:
    """Waits for one redirect from the browser on a random loopback port."""

    def __init__(self):
        self._srv = http.server.ThreadingHTTPServer((LOOPBACK_HOST, 0), _CallbackHandler)
        self._srv.result = None
        self._srv.done = threading.Event()
        self.port = self._srv.server_address[1]
        self._thread = threading.Thread(target=self._srv.serve_forever, daemon=True)
        self._thread.start()

    def wait(self, timeout: float) -> dict | None:
        """The redirect's query parameters, or None if none arrived in time."""
        if not self._srv.done.wait(timeout):
            return None
        return self._srv.result

    def close(self) -> None:
        self._srv.shutdown()
        self._srv.server_close()


def _why(lib, transport) -> str:
    """The server's error code for the last request, if Wolfram kept one. Codes
    only: never a token or a response body."""
    code = lib.wf_xrpc_last_error(transport) if transport else None
    return f": {code.decode()}" if code else ""


def sign_in(client: Client, ident: Identity, store, open_url, *,
            timeout: float = SIGN_IN_TIMEOUT) -> str:
    """Run the OAuth sign-in for `ident` and keep the session in the keyring.

    `open_url` is called with the authorisation URL and must return at once
    (it hands the URL to the browser). Returns the DID the session belongs to.

    The steps are Wolfram's: begin, callback, complete. The subject DID is
    resolved through the PLC directory in `client.plc_url`, so a sandbox or
    self-hosted PLC works as well as plc.directory.
    """
    lib = wolfram._lib_or_raise()
    wolfram.set_plc_directory(client.plc_url)
    meta_url = f"{ident.pds}/.well-known/oauth-authorization-server"
    server_doc = client.get_text(meta_url).encode()
    server = wolfram.parse_server_metadata(server_doc, ident.pds)

    callback = CallbackServer()
    transport = None
    cli = None
    try:
        client_id, redirect = loopback_ids(callback.port)
        client_doc = wolfram.loopback_client_metadata(client_id, redirect, SCOPE)
        cli = wolfram.parse_client_metadata(client_doc, client_id)
        transport = lib.wf_xrpc_client_new(ident.pds.encode())
        if client.ca_file:
            lib.wf_xrpc_client_set_ca_bundle(transport, client.ca_file.encode())
        auth = wolfram.ClientAuth(client_id=client_id.encode(),
                                  authorization_server_issuer=None,
                                  signing_key=None, key_id=None)
        opts = wolfram.AuthorizationBeginOptions(
            redirect_uri=redirect.encode(), scope=SCOPE.encode(),
            login_hint=(ident.handle or ident.did).encode(), app_state=None,
            now=int(time.time()), state_ttl=STATE_TTL)
        begun = wolfram.AuthorizationBeginResult()
        status = lib.wf_oauth_authorization_begin(
            transport, ctypes.byref(server), ctypes.byref(cli), ctypes.byref(auth),
            ctypes.byref(opts), ctypes.byref(begun))
        if status != wolfram.WF_OK:
            raise OAuthError(f"sign-in could not start (wolfram status {status}"
                             f"{_why(lib, transport)})")
        try:
            url = begun.authorization_url.decode()
            state = begun.state.decode()
            state_bytes = begun.state_json  # a copy: the struct is freed below
        finally:
            lib.wf_oauth_authorization_begin_result_free(ctypes.byref(begun))

        open_url(url)
        params = callback.wait(timeout)
        if params is None:
            raise OAuthError("no sign-in within %d seconds; try again" % timeout)
        if "error" in params:
            raise OAuthError(f"sign-in refused: {params.get('error_description') or params['error']}")

        session_json = _complete(lib, transport, server, cli, auth, params, state,
                                 state_bytes, redirect, ident)
    finally:
        callback.close()
        if transport:
            lib.wf_xrpc_client_free(transport)
        if cli is not None:
            lib.wf_oauth_client_metadata_free(ctypes.byref(cli))
        lib.wf_oauth_server_metadata_free(ctypes.byref(server))

    store.save(ident.did, {SECRET_KEY: {"session": session_json, "server": server_doc.decode(),
                                        "client_id": client_id}})
    return ident.did


def _complete(lib, transport, server, cli, auth, params, state, state_bytes,
              redirect, ident) -> str:
    """Wolfram's complete step: callback check, code exchange, subject check."""
    cb_params = wolfram.CallbackParams(
        response=None,
        state=params.get("state", "").encode(),
        code=params.get("code", "").encode(),
        issuer=params.get("iss", "").encode() or None,
        error=None, error_description=None)
    done = wolfram.AuthorizationCompleteResult()
    status = lib.wf_oauth_authorization_complete(
        transport, ctypes.byref(server), ctypes.byref(cli), ctypes.byref(auth),
        ctypes.byref(cb_params), state.encode(), state_bytes, len(state_bytes),
        redirect.encode(), int(time.time()), ctypes.byref(done))
    try:
        if status != wolfram.WF_OK:
            raise OAuthError(f"sign-in could not finish (wolfram status {status}"
                             f"{_why(lib, transport)})")
        if done.error:
            raise OAuthError(f"sign-in refused: {done.error_description or done.error.decode()}")
        subject = done.session.subject.decode() if done.session.subject else ""
        if subject != ident.did:
            raise OAuthError(f"the session is for {subject or 'nobody'}, not {ident.did}")
        return done.session_json.decode()
    finally:
        lib.wf_oauth_authorization_complete_result_free(ctypes.byref(done))


class OAuthSession:
    """API calls for an OAuth session, with DPoP proofs on every request.

    Mirrors `session.Session.call`, so the commands do not care which kind of
    session they have.
    """

    def __init__(self, client: Client, ident: Identity, store, secret: dict,
                 appview: str):
        self.client, self.ident, self.store = client, ident, store
        self.appview = appview
        self._material = secret[SECRET_KEY]
        self._live: AuthClient | None = None
        self._lock = threading.Lock()  # wf_auth_client is not thread-safe

    # -- session material --------------------------------------------------

    def _save(self, session_json: str) -> None:
        self._material["session"] = session_json
        self.store.save(self.ident.did, {SECRET_KEY: self._material})

    def _parsed(self):
        return wolfram.session_from_json(self._material["session"], self.ident.did)

    def _open(self) -> AuthClient:
        if self._live is None:
            server = wolfram.parse_server_metadata(self._material["server"].encode(),
                                                   self.ident.pds)
            auth = wolfram.ClientAuth(client_id=self._material["client_id"].encode(),
                                      authorization_server_issuer=None,
                                      signing_key=None, key_id=None)
            self._live = AuthClient(self.client._http(self.ident.pds, MAX_JSON_BYTES),
                                    self._parsed(), server, auth)
        return self._live

    def close(self) -> None:
        if self._live is not None:
            self._live.close()
            self._live = None

    # -- calls -------------------------------------------------------------

    def call(self, nsid: str, params: dict | None = None, *, body: dict | None = None,
             data: bytes | None = None, content_type: str | None = None, appview: bool = False,
             procedure: bool = False) -> dict:
        url = f"{self.ident.pds}/xrpc/{nsid}"
        with self._lock:
            # A refresh checks the token's subject DID, so use the same PLC
            # directory as sign-in; a new process starts on plc.directory.
            wolfram.set_plc_directory(self.client.plc_url)
            live = self._open()
            live.set_proxy(self.appview if appview else None)
            before = live.tokens()
            try:
                self._ensure_valid(live)
                if data is not None:
                    raw = live.upload_blob(nsid, data, content_type or "application/octet-stream")
                elif body is not None or procedure:
                    raw = live.procedure(nsid, json.dumps(body if body is not None else {}))
                else:
                    raw = live.query(nsid, _pairs(params))
            except HttpStatus as e:
                raise self.client._status_error(url, e) from e
            except HttpFailure as e:
                raise self.client._failure(url, e) from e
            finally:
                # Refresh tokens rotate: losing the new one would end the session.
                if live.tokens() != before:
                    self._save(live.serialize())
        if not raw.strip():
            return {}
        try:
            result = json.loads(raw)
        except ValueError as e:
            raise ProfileError(f"{url}: invalid JSON") from e
        if not isinstance(result, dict):
            raise ProfileError(f"{url}: expected a JSON object")
        return result

    def _ensure_valid(self, live: AuthClient) -> None:
        status = live.ensure_valid()
        if status == wolfram.WF_OK:
            return
        reason = live.http.last_error()
        message = (f"session refresh failed (wolfram status {status}"
                   f"{f': {reason}' if reason else ''})")
        if status in (wolfram.WF_NETWORK, wolfram.WF_TIMEOUT):
            raise NetworkError(message)
        raise OAuthError(f"{message}; sign in again")

    def logout(self) -> None:
        """Revoke the session on the server if possible, then forget it locally.

        A failed revocation does not stop the local sign-out, but the token then
        stays valid on the server until it expires. The error is not shown,
        because it may name a token."""
        try:
            self._revoke()
        except (ProfileError, wolfram.WolframError, KeyError, ValueError):
            pass
        self.store.clear(self.ident.did)

    def _revoke(self) -> None:
        lib = wolfram._lib_or_raise()
        server_doc = self._material["server"].encode()
        server = wolfram.parse_server_metadata(server_doc, self.ident.pds)
        session = self._parsed()
        transport = lib.wf_xrpc_client_new(self.ident.pds.encode())
        try:
            if self.client.ca_file:
                lib.wf_xrpc_client_set_ca_bundle(transport, self.client.ca_file.encode())
            token = (session.refresh_token or session.access_token or b"").decode()
            revocation = wolfram.Metadata(server).revocation_endpoint
            if token and revocation:
                wolfram.revoke(transport, revocation, session, self._material["client_id"], token)
        finally:
            lib.wf_xrpc_client_free(transport)
            lib.wf_oauth_server_metadata_free(ctypes.byref(server))
            wolfram.session_free(session)


def _pairs(params: dict | None) -> list[tuple[str, str]]:
    """XRPC query parameters: lists repeat, booleans are lower case, None is left out."""
    pairs = []
    for key, value in (params or {}).items():
        for item in value if isinstance(value, (list, tuple)) else [value]:
            if item is not None:
                pairs.append((str(key), str(item).lower() if isinstance(item, bool) else str(item)))
    return pairs
