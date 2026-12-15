#!/usr/bin/env python3
"""Test helper: set up a profile on a SANDBOX PDS (e.g. Atmosphere in a Box).

Not part of the tool, and not for real accounts. atmosphere-desktop itself
never logs in; this exists only to give the end-to-end test a profile to read.

  ATSYNC_TEST_PASSWORD=... seed_profile.py --pds https://pds1.atmosbox.test \\
      --handle atsync.pds1.atmosbox.test [--create] [--name NAME] [--new-handle H] [--avatar FILE | --no-avatar]
"""

import argparse
import json
import mimetypes
import os
import sys
import urllib.error
import urllib.request


def xrpc(pds, method, body=None, token=None, raw=None, ctype="application/json"):
    data = raw if raw is not None else (json.dumps(body).encode() if body is not None else None)
    req = urllib.request.Request(f"{pds}/xrpc/{method}", data=data, method="POST" if data else "GET")
    if data is not None:
        req.add_header("Content-Type", ctype)
    if token:
        req.add_header("Authorization", f"Bearer {token}")
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        sys.exit(f"{method}: HTTP {e.code} {e.read()[:300]!r}")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--pds", required=True)
    p.add_argument("--handle", required=True)
    p.add_argument("--create", action="store_true")
    p.add_argument("--name")
    p.add_argument("--new-handle", help="rename the account (com.atproto.identity.updateHandle)")
    g = p.add_mutually_exclusive_group()
    g.add_argument("--avatar")
    g.add_argument("--no-avatar", action="store_true")
    a = p.parse_args()
    password = os.environ["ATSYNC_TEST_PASSWORD"]

    if a.create:
        email = f"{a.handle.split('.')[0]}@example.invalid"
        s = xrpc(a.pds, "com.atproto.server.createAccount",
                 {"handle": a.handle, "email": email, "password": password})
    else:
        s = xrpc(a.pds, "com.atproto.server.createSession",
                 {"identifier": a.handle, "password": password})
    did, token = s["did"], s["accessJwt"]

    if a.new_handle:
        xrpc(a.pds, "com.atproto.identity.updateHandle", {"handle": a.new_handle}, token=token)

    record = {"$type": "app.bsky.actor.profile"}
    q = f"repo={did}&collection=app.bsky.actor.profile&rkey=self"
    req = urllib.request.Request(f"{a.pds}/xrpc/com.atproto.repo.getRecord?{q}")
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            record = json.loads(r.read())["value"]
    except urllib.error.HTTPError:
        pass

    if a.name is not None:
        record["displayName"] = a.name
    if a.no_avatar:
        record.pop("avatar", None)
    elif a.avatar:
        with open(a.avatar, "rb") as f:
            blob = xrpc(a.pds, "com.atproto.repo.uploadBlob", token=token, raw=f.read(),
                        ctype=mimetypes.guess_type(a.avatar)[0] or "image/jpeg")["blob"]
        record["avatar"] = blob

    xrpc(a.pds, "com.atproto.repo.putRecord",
         {"repo": did, "collection": "app.bsky.actor.profile", "rkey": "self", "record": record},
         token=token)
    print(json.dumps({"did": did, "displayName": record.get("displayName"),
                      "avatar": (record.get("avatar") or {}).get("ref")}))


if __name__ == "__main__":
    main()
