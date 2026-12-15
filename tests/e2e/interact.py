#!/usr/bin/env python3
"""Test helper: make one SANDBOX account interact with another.

Gives the end-to-end test real notifications through a real AppView: the
acting account follows, mentions, replies to and likes the target. Only for
sandbox accounts such as Atmosphere in a Box's seeded users.

  ATSYNC_TEST_PASSWORD=... interact.py --pds https://pds1.atmosbox.test \\
      --actor user2.pds1.atmosbox.test --target DID [--follow] [--mention TEXT]
      [--reply-to AT_URI --text TEXT] [--like AT_URI] [--app-password NAME]

--app-password creates an app password for the actor and prints it instead.
"""

import argparse
import datetime
import json
import os
import sys
import urllib.error
import urllib.request


def xrpc(pds, method, body=None, token=None, params=""):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(f"{pds}/xrpc/{method}{params}", data=data, method="POST" if data else "GET")
    if data is not None:
        req.add_header("Content-Type", "application/json")
    if token:
        req.add_header("Authorization", f"Bearer {token}")
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        sys.exit(f"{method}: HTTP {e.code} {e.read()[:300]!r}")


def now():
    return datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="milliseconds").replace("+00:00", "Z")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--pds", required=True)
    p.add_argument("--actor", required=True)
    p.add_argument("--target")
    p.add_argument("--follow", action="store_true")
    p.add_argument("--mention")
    p.add_argument("--reply-to")
    p.add_argument("--text", default="")
    p.add_argument("--like")
    p.add_argument("--app-password")
    a = p.parse_args()
    s = xrpc(a.pds, "com.atproto.server.createSession",
             {"identifier": a.actor, "password": os.environ["ATSYNC_TEST_PASSWORD"]})
    tok, me = s["accessJwt"], s["did"]
    if a.app_password:
        print(xrpc(a.pds, "com.atproto.server.createAppPassword", {"name": a.app_password}, tok)["password"])
        return

    def create(collection, record):
        record = {"$type": collection, "createdAt": now(), **record}
        res = xrpc(a.pds, "com.atproto.repo.createRecord", {"repo": me, "collection": collection, "record": record}, tok)
        print(collection, res["uri"])
        return res

    if a.follow:
        create("app.bsky.graph.follow", {"subject": a.target})
    if a.mention:
        handle = xrpc(a.pds, "com.atproto.repo.describeRepo", params=f"?repo={a.target}")["handle"]
        text = f"@{handle} {a.mention}"
        end = len(f"@{handle}".encode())
        create("app.bsky.feed.post", {"text": text, "facets": [{"index": {"byteStart": 0, "byteEnd": end},
               "features": [{"$type": "app.bsky.richtext.facet#mention", "did": a.target}]}]})
    for uri, kind in ((a.reply_to, "reply"), (a.like, "like")):
        if not uri:
            continue
        repo, coll, rkey = uri[len("at://"):].split("/")
        ref = xrpc(a.pds, "com.atproto.repo.getRecord", params=f"?repo={repo}&collection={coll}&rkey={rkey}")
        strong = {"uri": ref["uri"], "cid": ref["cid"]}
        if kind == "reply":
            create("app.bsky.feed.post", {"text": a.text, "reply": {"root": strong, "parent": strong}})
        else:
            create("app.bsky.feed.like", {"subject": strong})


if __name__ == "__main__":
    main()
