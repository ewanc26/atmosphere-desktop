"""Signed-in XRPC calls with an app password.

The app password and the current tokens live in the keyring (keyring.py).
Calls go to the account's own PDS; AppView queries such as notifications are
proxied by the PDS with the atproto-proxy header, so no separate AppView
credentials exist.

OAuth is not implemented here on purpose: the DPoP/PAR client belongs in
Wolfram, Ewan's C SDK, rather than being written a second time in Python.
"""

from __future__ import annotations

import base64
import json
import time
import urllib.parse

from .atproto import Client, Identity, ProfileError, XrpcError

DEFAULT_APPVIEW = "did:web:api.bsky.app#bsky_appview"


class AuthError(ProfileError):
    """Not signed in, or the stored app password no longer works."""


def pds_transport(client):
    """The transport for PDS calls: libwolfram's when it is installed, else `client`.

    Only a real atproto.Client is swapped, so test doubles keep their own
    `json_request`. Without libwolfram the app-password path is unchanged."""
    from . import wolfram
    if isinstance(client, Client) and wolfram.available():
        from .xrpc import WolframPds
        return WolframPds(ca_file=client.ca_file)
    return client


def _jwt_expiry(token: str) -> float | None:
    try:
        payload = token.split(".")[1]
        claims = json.loads(base64.urlsafe_b64decode(payload + "=" * (-len(payload) % 4)))
        exp = claims.get("exp")
        return float(exp) if isinstance(exp, (int, float)) else None
    except (IndexError, ValueError, TypeError):
        return None


class Session:
    def __init__(self, client: Client, ident: Identity, store, appview: str = DEFAULT_APPVIEW):
        self.client, self.ident, self.store, self.appview = client, ident, store, appview
        self.http = pds_transport(client)
        self._secret = store.load(ident.did)
        if not self._secret or not self._secret.get("password"):
            raise AuthError(f"not signed in as {ident.did}; run 'atmosphere-desktop login'")

    # -- sign in -----------------------------------------------------------

    @classmethod
    def login(cls, client: Client, ident: Identity, password: str, store,
              appview: str = DEFAULT_APPVIEW) -> "Session":
        tokens = cls._create(pds_transport(client), ident, password)
        store.save(ident.did, {"password": password, **tokens})
        return cls(client, ident, store, appview)

    @staticmethod
    def _create(client: Client, ident: Identity, password: str) -> dict:
        try:
            res = client.json_request(f"{ident.pds}/xrpc/com.atproto.server.createSession",
                                      body={"identifier": ident.did, "password": password})
        except XrpcError as e:
            if e.error == "AuthFactorTokenRequired":
                raise AuthError("that looks like your main password (it asked for a sign-in code); "
                                "create an app password in your account settings and use that") from e
            if e.status in (400, 401):
                raise AuthError(f"the PDS refused the app password ({e.error or e.status})") from e
            raise
        if res.get("did") != ident.did:
            raise AuthError(f"the PDS signed in {res.get('did')!r}, not {ident.did}")
        if not isinstance(res.get("accessJwt"), str) or not isinstance(res.get("refreshJwt"), str):
            raise ProfileError("createSession returned no tokens")
        return {"accessJwt": res["accessJwt"], "refreshJwt": res["refreshJwt"]}

    def logout(self) -> None:
        refresh = self._secret.get("refreshJwt")
        if refresh:
            try:
                self.http.json_request(f"{self.ident.pds}/xrpc/com.atproto.server.deleteSession",
                                         data=b"", headers={"Authorization": f"Bearer {refresh}"})
            except ProfileError:
                pass  # the keyring entry goes either way
        self.store.clear(self.ident.did)

    # -- tokens ------------------------------------------------------------

    def _save(self, tokens: dict) -> None:
        self._secret.update(tokens)
        self.store.save(self.ident.did, self._secret)

    def _renew(self) -> None:
        refresh = self._secret.get("refreshJwt")
        if refresh:
            try:
                res = self.http.json_request(
                    f"{self.ident.pds}/xrpc/com.atproto.server.refreshSession",
                    data=b"", headers={"Authorization": f"Bearer {refresh}"})
                if isinstance(res.get("accessJwt"), str) and isinstance(res.get("refreshJwt"), str):
                    self._save({"accessJwt": res["accessJwt"], "refreshJwt": res["refreshJwt"]})
                    return
            except XrpcError:
                pass  # expired or revoked: fall back to the app password
        self._save(self._create(self.http, self.ident, self._secret["password"]))

    def _access(self) -> str:
        token = self._secret.get("accessJwt")
        exp = _jwt_expiry(token) if token else None
        if not token or (exp is not None and exp - time.time() < 60):
            self._renew()
        return self._secret["accessJwt"]

    # -- calls -------------------------------------------------------------

    def call(self, nsid: str, params: dict | None = None, *, body: dict | None = None,
             data: bytes | None = None, content_type: str | None = None, appview: bool = False,
             procedure: bool = False) -> dict:
        """A query (GET), or a procedure (POST) when body, data or procedure is given.

        Retries once after renewing an expired token."""
        url = f"{self.ident.pds}/xrpc/{nsid}"
        if params:
            url += "?" + urllib.parse.urlencode(params, doseq=True)
        if procedure and body is None and data is None:
            data = b""
        for attempt in (0, 1):
            headers = {"Authorization": f"Bearer {self._access()}"}
            if appview:
                headers["atproto-proxy"] = self.appview
            if content_type:
                headers["Content-Type"] = content_type
            try:
                return self.http.json_request(url, body=body, data=data, headers=headers)
            except XrpcError as e:
                if attempt == 0 and (e.status == 401 or e.error in ("ExpiredToken", "InvalidToken")):
                    self._renew()
                    continue
                raise
        raise AssertionError("unreachable")


def open_session(client: Client, ident: Identity, store, appview: str = DEFAULT_APPVIEW):
    """The session the keyring holds: OAuth when signed in that way, else app password.

    Both kinds expose `call` and `logout`, so the commands do not need to know."""
    secret = store.load(ident.did) or {}
    if secret.get("oauth"):
        from .oauth import OAuthSession
        return OAuthSession(client, ident, store, secret, appview)
    return Session(client, ident, store, appview)
