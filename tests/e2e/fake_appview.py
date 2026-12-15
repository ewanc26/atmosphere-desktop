#!/usr/bin/env python3
"""Test helper: run the real daemon with a stand-in AppView for notifications.

Atmosphere in a Box has no AppView unless it is rebuilt with the full-stack
preset, so app.bsky.notification.listNotifications cannot be answered there.
This runs the installed daemon unchanged (keyring, sign-in, D-Bus
notifications, click-to-open) and answers only that one query from a JSON
file the test rewrites:

  fake_appview.py NOTIFICATIONS.json [daemon options...]

The file holds {"notifications": [...]} in the AppView's own format.
"""

import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path.home() / ".local/lib/atmosphere-desktop"))

from atmosphere_desktop import cli, session  # noqa: E402

feed = Path(sys.argv[1])
real_call = session.Session.call


def call(self, nsid, params=None, **kw):
    if nsid == "app.bsky.notification.listNotifications":
        self._access()  # still exercise the real token handling against the PDS
        return json.loads(feed.read_text())
    return real_call(self, nsid, params, **kw)


session.Session.call = call
sys.exit(cli.main(["daemon", *sys.argv[2:]]))
