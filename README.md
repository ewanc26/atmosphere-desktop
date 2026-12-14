<p align="center">
  <a href="https://github.com/ewanc26/atproto-user-sync/actions/workflows/ci.yml"><img src="https://github.com/ewanc26/atproto-user-sync/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="LICENSE"><img src="https://img.shields.io/github/license/ewanc26/atproto-user-sync?label=licence" alt="Licence"></a>
  <a href="https://github.com/sponsors/ewanc26"><img src="https://img.shields.io/github/sponsors/ewanc26?logo=githubsponsors&logoColor=white&label=sponsors" alt="Sponsor"></a>
</p>

# atproto-user-sync

Keep your Linux account's name and picture in step with your Bluesky (AT Protocol) profile.

Point it at your DID once. From then on your display name becomes the
account's real name, and your avatar becomes the account picture shown on the
login screen, lock screen and in system settings. A systemd user timer keeps
it current.

It is one-way. Nothing on your computer is ever sent back to your profile.

<p align="center">
  <img src="docs/gnome-lock-screen.png" alt="The GNOME lock screen showing the name and picture from an AT Protocol profile" width="100%">
</p>

<p align="center">
  <img src="docs/gdm-login.png" alt="The GDM login screen listing the account with its synced name and picture" width="32%">
  <img src="docs/gnome-settings-users.png" alt="GNOME Settings' Users page showing the synced name and picture" width="32%">
  <img src="docs/kde-users.png" alt="KDE Plasma's Users page showing the same synced name and picture" width="32%">
</p>

<p align="center">
  <sub>GNOME lock screen; GDM login screen, GNOME Settings and KDE Plasma.
  Real screenshots from Ubuntu 24.04 and Fedora 44 after one sync, using a
  test profile on a private AT Protocol network.</sub>
</p>

Tested on an Ubuntu 24.04 desktop (GDM, the GNOME lock screen and GNOME
Settings 46), with the LightDM 1.30 login screen, and on Fedora 44 (KDE
Plasma 6.8).

## How it works

- It writes through **AccountsService** (`org.freedesktop.Accounts` on D-Bus),
  the shared user database that GNOME, KDE Plasma, Cinnamon, MATE, Budgie, GDM,
  SDDM and LightDM all read. One write reaches every desktop, so there is no
  desktop-specific extension.
- It also writes `~/.face`, with `~/.face.icon` linked to it, for software that
  reads those files directly. If you already had a `~/.face`, it is kept once as
  `~/.face.before-atproto-user-sync`.
- It reads the public `app.bsky.actor.profile` record directly from your PDS,
  after resolving your DID through the PLC directory (or `did:web`). It does not
  depend on the Bluesky AppView, so it also works with self-hosted PDSes and
  test networks.

Behaviour:

- **The DID is your identity; the handle is only a label.** If you change your
  handle, the sync carries on and simply records the new one.
- **The profile wins.** If the name or picture is changed locally, the next sync
  puts the profile's back. To stop syncing, disable the timer or run `unlink`.
- **No change, no write.** The avatar is tracked by its blob CID and only
  downloaded when it changes.
- **Empty display name:** your real name is left as it is.
- **Avatar removed:** the picture is cleared, but only if it is still the one
  this tool set. A picture you chose yourself is left alone.
- **Names the system cannot store:** Linux account names cannot contain
  commas, colons or control characters. Those become spaces, line breaks are
  flattened, and bidirectional override characters (which can disguise a
  name) are removed. "Smith, John" becomes "Smith John". Emoji are kept.
- **Name and picture are independent.** If one cannot be applied (for example
  a system policy refuses it), the other still is, and the failed one is
  retried on the next run.
- **Nothing is cleared on doubt.** Errors, a deactivated, suspended or
  taken-down account, or an account moving between servers leave everything
  as it is. The picture is only cleared when the profile is known to have no
  avatar.
- **Damaged downloads are refused.** The avatar is checked against its content
  hash (CID) and fully decoded before use. WebP, GIF and other formats are
  converted to PNG; anything over AccountsService's 1 MiB limit is scaled to
  fit 512×512, keeping its shape. Without GdkPixbuf, only JPEG and PNG are
  accepted.
- **No AccountsService** (a bare window manager, say): only `~/.face` is
  written, with a warning.
- **Login screens:** GDM and the GNOME lock screen pick up changes straight
  away, even while the session is locked. LightDM shows a new name at once
  but keeps the old picture until it next starts, which normally happens
  when you log out.
- **One at a time.** A sync that starts while another is running backs off.
- **Offline or server trouble:** nothing changes and it exits with status 75.
  The systemd unit treats that as success and tries again on the next run.
  Server errors, timeouts, interrupted downloads and slow responses (over 60
  seconds) all count as this.

## Requirements

- Linux with AccountsService (installed with every major desktop)
- Python 3.10 or newer and PyGObject from your distribution:
  - Debian/Ubuntu: `sudo apt install python3-gi accountsservice`
  - Fedora: `sudo dnf install python3-gobject accountsservice`
  - Arch: `sudo pacman -S python-gobject accountsservice`
- systemd, for the timer (optional)

No pip packages, and no root access.

## Install

```sh
git clone https://github.com/ewanc26/atproto-user-sync
cd atproto-user-sync
make install          # into ~/.local; needs ~/.local/bin on your PATH
atproto-user-sync set did:plc:abc123...   # your DID; a handle also works
atproto-user-sync sync
make enable           # sync at login and every 6 hours
```

To uninstall: `make uninstall` removes the program and timer. Your config, sync
state and current name and picture stay as they are. Delete
`~/.config/atproto-user-sync` and `~/.local/state/atproto-user-sync` to remove
the rest.

For a system-wide install: `sudo make install PREFIX=/usr/local UNITDIR=/usr/lib/systemd/user`.
Each user then runs `systemctl --user enable --now atproto-user-sync.timer` themselves.

## Usage

```
atproto-user-sync set <did>             link this account to a profile
atproto-user-sync sync [-n] [-f]        apply now (-n: dry run, -f: rewrite anyway)
atproto-user-sync status                show the linked DID and last sync
atproto-user-sync unlink                stop syncing; leaves name and picture in place
```

### Give your DID

`set` asks for your DID (`did:plc:...` or `did:web:...`). That is your
permanent identity and needs no handle lookup, so it works however your
handle is set up and keeps working if you change handle. You can find it
after `at://` in a link to any of your posts or your profile record.

A handle is accepted too and resolved if possible (HTTPS well-known file,
then the fallback resolver for handles that exist only in DNS). If it cannot
be resolved, the tool asks for the DID. Either way only the DID is stored.

Global options, which `set` also saves to the config:

- `--plc-url URL`: PLC directory (default `https://plc.directory`)
- `--resolver-url URL`: fallback handle resolver for DNS-only handles (default
  `https://public.api.bsky.app`; pass `""` to disable it)
- `--ca-file FILE`: extra CA certificate, for test networks with a private CA

Exit codes:

| Code | Meaning |
| ---- | ------- |
| 0 | Done, or nothing to do |
| 69 | Needs attention: the profile cannot be used (unknown handle, deleted DID, untrusted certificate, broken image) or AccountsService refused a change |
| 73 | A local file could not be written (read-only or full disk) |
| 75 | Temporary: offline, server trouble, account deactivated or migrating, or another sync running. Nothing changed |
| 78 | No account linked yet |

When several things go wrong at once, the most serious code wins.

## Privacy

- Only **public** data is read: your DID document and public profile record.
  No login, no app password, no tokens.
- Requests go to the PLC directory, your PDS and, only for handles that cannot
  be resolved over HTTPS, the configured resolver.
- Nothing is uploaded. Local changes are never sent back to your profile.
- Your DID, handle, display name, avatar CID and a hash of the picture are
  stored in `~/.local/state/atproto-user-sync/state.json`. The account picture
  set through AccountsService is readable by other local users, as account
  pictures always are.

## Why Python

AccountsService is a D-Bus API, and Python with PyGObject (Gio) is how most of
the Linux desktop already talks to it. It is preinstalled or one package away
on every major distribution, and the whole tool needs only the standard
library on top. A C build would add a compiler, libsoup or libcurl, and a JSON
library for the same few HTTP requests and two D-Bus calls. If this ever grows
authenticated features, that protocol code belongs in a shared library such as
Wolfram rather than here.

## Development

```sh
make check            # unit tests (no network, no D-Bus)
```

`tests/e2e/` holds the end-to-end setup used against
[Atmosphere in a Box](https://tangled.org/kandake.africa/atmosphereinabox), a private
local AT Protocol network: `seed_profile.py` creates a throwaway sandbox account
and edits its profile. See `tests/e2e/README.md`.

## Support

If you find this project useful, consider supporting its development:

[![Ko-fi](https://img.shields.io/badge/Ko--fi-F16061?style=for-the-badge&logo=ko-fi&logoColor=white)](https://ko-fi.com/ewancroft)
[![GitHub Sponsors](https://img.shields.io/badge/GitHub%20Sponsors-30363D?style=for-the-badge&logo=github&logoColor=white)](https://github.com/sponsors/ewanc26)
[![Liberapay](https://img.shields.io/badge/Liberapay-A60000?style=for-the-badge&logo=liberapay&logoColor=white)](https://liberapay.com/ewanc26/)

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) for the workflow and the checks required before opening a pull request.

## Licence

AGPL-3.0

Copyright (C) 2026 Ewan Croft (ewanc26).

Bluesky and AT Protocol are trademarks of Bluesky Social PBC; see [TRADEMARKS.md](TRADEMARKS.md).
