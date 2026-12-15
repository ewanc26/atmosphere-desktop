"""Sign in with OAuth, and make DPoP-bound API calls.

Wolfram does the protocol work: PKCE, the DPoP key and proofs, the pushed
authorisation request, the callback check and token refresh. This module
drives it and runs the two pieces that belong to the desktop app:

- a loopback callback server on 127.0.0.1 that receives the redirect, and
- the HTTP calls, which send each DPoP proof and retry once with a nonce.

The public client has no hosted metadata document. Its client_id is the
loopback form (http://localhost?redirect_uri=...&scope=...), and its metadata
is built from the same values. See the README, "Sign-in".
"""

from __future__ import annotations

import ctypes
import html
import http.server
import threading
import time
import urllib.parse

from . import wolfram
from .atproto import Client, Identity, ProfileError, XrpcError

SCOPE = "atproto transition:generic"
LOOPBACK_HOST = "127.0.0.1"
CALLBACK_PATH = "/callback"
SIGN_IN_TIMEOUT = 300          # seconds to wait for the browser
STATE_TTL = 600                # seconds the PAR request stays valid
REFRESH_MARGIN = 60            # refresh this long before the access token expires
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
        self._nonce: str | None = None

    # -- session material --------------------------------------------------

    def _save(self, session_json: str) -> None:
        self._material["session"] = session_json
        self.store.save(self.ident.did, {SECRET_KEY: self._material})

    def _parsed(self):
        return wolfram.session_from_json(self._material["session"], self.ident.did)

    def _refresh_if_due(self) -> None:
        session = self._parsed()
        try:
            if session.expires_at and session.expires_at - time.time() >= REFRESH_MARGIN:
                return
            lib = wolfram._lib_or_raise()
            # Wolfram checks the token's subject DID, so use the same PLC
            # directory as sign-in; a new process starts on plc.directory.
            wolfram.set_plc_directory(self.client.plc_url)
            server_doc = self._material["server"].encode()
            server = wolfram.parse_server_metadata(server_doc, self.ident.pds)
            transport = lib.wf_xrpc_client_new(self.ident.pds.encode())
            if self.client.ca_file:
                lib.wf_xrpc_client_set_ca_bundle(transport, self.client.ca_file.encode())
            auth =wolfram.ClientAuth(client_id=self._material["client_id"].encode(),
                                      authorization_server_issuer=None,
                                      signing_key=None, key_id=None)
            try:
                status = lib.wf_oauth_session_refresh(
                    transport, ctypes.byref(server), ctypes.byref(auth),
                    ctypes.byref(session), int(time.time()))
                if status != wolfram.WF_OK:
                    raise OAuthError(f"session refresh failed (wolfram status {status}"
                                     f"{_why(lib, transport)}); sign in again")
                self._save(wolfram.session_to_json(session))
            finally:
                lib.wf_xrpc_client_free(transport)
                lib.wf_oauth_server_metadata_free(ctypes.byref(server))
        finally:
            wolfram.session_free(session)

    def _proof(self, session, method: str, url: str, token: str) -> str:
        parts = urllib.parse.urlsplit(url)
        htu = urllib.parse.urlunsplit((parts.scheme, parts.netloc, parts.path, "", ""))
        return wolfram.dpop_proof(session.dpop_key, method, htu,
                                  nonce=self._nonce, access_token=token)

    # -- calls -------------------------------------------------------------

    def call(self, nsid: str, params: dict | None = None, *, body: dict | None = None,
             data: bytes | None = None, content_type: str | None = None, appview: bool = False,
             procedure: bool = False) -> dict:
        url = f"{self.ident.pds}/xrpc/{nsid}"
        if params:
            url += "?" + urllib.parse.urlencode(params, doseq=True)
        method = "POST" if (body is not None or data is not None or procedure) else "GET"
        if procedure and body is None and data is None:
            data = b""
        for attempt in (0, 1, 2):
            self._refresh_if_due()
            session = self._parsed()
            try:
                token = session.access_token.decode() if session.access_token else ""
                headers = {
                    "Authorization": f"DPoP {token}",
                    "DPoP": self._proof(session, method, url, token),
                }
            finally:
                wolfram.session_free(session)
            if appview:
                headers["atproto-proxy"] = self.appview
            if content_type:
                headers["Content-Type"] = content_type
            try:
                return self.client.json_request(url, body=body, data=data, headers=headers)
            except XrpcError as e:
                nonce = e.headers.get("dpop-nonce")
                if e.status == 401 and nonce and nonce != self._nonce and attempt < 2:
                    self._nonce = nonce        # the server asked for a fresh nonce
                    continue
                if e.status == 401 and attempt == 0:
                    self._refresh_if_due()     # forced by a rejected token
                    continue
                raise
        raise AssertionError("unreachable")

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
