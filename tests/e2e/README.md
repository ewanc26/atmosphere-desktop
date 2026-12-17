# End-to-end test against Atmosphere in a Box

This is how the tool was checked against a real PDS and a real AccountsService
daemon without touching any real account. Everything runs inside a throwaway
Linux VM. The host's trust store and `/etc/hosts` are left alone.

The helper scripts in this directory are not part of the program. `seed_profile.py`
and `interact.py` are standard-library Python that talks only to the sandbox PDS
and AppView, and `edge_cases.sh` drives the installed `atmosphere-desktop` binary.
None of them imports the app. The old `fake_appview.py` imported the Python package,
so it was removed with that package; the notification path uses the sandbox AppView
instead (see the Desktop layer section).

## 1. Sandbox network

Start an [Atmosphere in a Box](https://tangled.org/kandake.africa/atmosphereinabox)
sandbox with at least one PDS (`aiab create --pds 1 && aiab up --build`).
Note the gateway's address (`172.30.249.2` by default) and take the public CA
certificate the services actually use:

```sh
docker exec atproto-sandbox-pds1-1 cat /ca/root.crt > aiab-root.crt
```

(Only the public certificate. Never copy `root.key`.)

## 2. Test VM

Any systemd Linux VM that can reach the sandbox network works. With OrbStack on
macOS:

```sh
orbctl create ubuntu:noble atsync-test
orbctl run -m atsync-test -u root bash -c '
  apt-get install -y accountsservice python3 make meson ninja-build libglib2.0-dev libsecret-1-dev libjson-glib-dev libgdk-pixbuf-2.0-dev
  cat > /usr/local/share/ca-certificates/aiab-root.crt && update-ca-certificates
  for h in plc pds1 atsync.pds1 atsync2.pds1; do echo "172.30.249.2 $h.atmosbox.test" >> /etc/hosts; done
  useradd -m testuser && loginctl enable-linger testuser' < aiab-root.crt
```

## 3. Throwaway profile

Inside the VM, as root, with a random password kept only in the VM:

```sh
head -c 24 /dev/urandom | base64 > /root/atsync-pass
ATSYNC_TEST_PASSWORD=$(cat /root/atsync-pass) python3 tests/e2e/seed_profile.py \
  --pds https://pds1.atmosbox.test --handle atsync.pds1.atmosbox.test \
  --create --name "Atsync Test" --avatar avatar-a.jpg
```

## 4. Sync as the fresh user

Link by the DID that `seed_profile.py` printed: no handle lookup is needed.
(Linking by handle also works, but the sandbox gateway only has certificates
for the hostnames it was seeded with, so a new handle needs
`--resolver-url https://pds1.atmosbox.test`.)

```sh
su - testuser
make install && export PATH=$HOME/.local/bin:$PATH
atmosphere-desktop --plc-url https://plc.atmosbox.test set did:plc:...
atmosphere-desktop sync
busctl get-property org.freedesktop.Accounts /org/freedesktop/Accounts/User$(id -u) \
  org.freedesktop.Accounts.User RealName IconFile
```

Then use `seed_profile.py` with `--avatar`, `--name`, `--new-handle` and
`--no-avatar` to change the profile, and check that each sync does the right
thing. A blackhole route to the gateway (`ip route add blackhole 172.30.249.2`)
simulates being offline.

## Edge cases

`edge_cases.sh` drives the failure modes against the real daemon and PDS:
names AccountsService refuses, a deactivated account, a deleted icon, a
polkit rule refusing changes, a masked accounts-daemon, being offline, two
syncs at once, a corrupt or read-only state directory, `~/.face` being a
directory, and an avatar removed and restored. Each step undoes itself, and a
trap restores everything if it stops early. Run it as root in the VM:

```sh
ATSYNC_TEST_PASSWORD=$(cat /root/atsync-pass) \
  tests/e2e/edge_cases.sh testuser atsync.pds1.atmosbox.test
```

Network-level faults (truncated bodies, drip-fed responses, 429 and 5xx
statuses, oversized or garbage responses, HTTPS-to-HTTP redirects) are
simulated with a local misbehaving HTTP server in `tests/c/test_atproto.c` (the
raw-socket modes of `tests/c/am-fake-server.c`).

## Login screen

LightDM's greeter reads users and pictures from AccountsService, and it runs
without a GPU, so it can be checked headless in the same VM:

```sh
apt-get install -y --no-install-recommends lightdm lightdm-gtk-greeter xvfb imagemagick
# Xvfb stands in for Xorg; drop the Xorg-only options LightDM passes.
cat > /usr/local/bin/xvfb-for-lightdm <<'EOF'
#!/bin/sh
args=""; skip=0
for a in "$@"; do
  if [ $skip = 1 ]; then skip=0; continue; fi
  case "$a" in -seat|-layout) skip=1;; vt*|-novtswitch|-keeptty) ;; *) args="$args $a";; esac
done
exec Xvfb $args -screen 0 1100x750x24
EOF
chmod 755 /usr/local/bin/xvfb-for-lightdm
printf '[Seat:*]\nxserver-command=/usr/local/bin/xvfb-for-lightdm\ngreeter-hide-users=false\n' \
  > /etc/lightdm/lightdm.conf.d/90-test.conf
systemctl restart lightdm
DISPLAY=:0 XAUTHORITY=/var/run/lightdm/root/:0 import -window root greeter.png
```

A running greeter shows a changed name at once, and a changed picture after
`systemctl restart lightdm`.

## Full desktop (GDM and the GNOME lock screen)

This needs a VM with a virtual GPU. On a Mac, QEMU from Homebrew is enough
(UTM is a front end for it):

1. Download `noble-server-cloudimg-arm64.img` and check it against
   `SHA256SUMS` from cloud-images.ubuntu.com.
2. Make a cloud-init seed (`hdiutil makehybrid -iso -joliet
   -default-volume-name cidata`) that creates `testuser`, adds the sandbox
   CA and hosts entries, and installs `ubuntu-desktop-minimal`,
   `python3`, `make` and the C build packages from section 2.
3. Boot with `qemu-system-aarch64 -machine virt -accel hvf -cpu host
   -device virtio-gpu-pci -device qemu-xhci -device usb-kbd -device
   usb-tablet -display none -monitor unix:monitor.sock,server,nowait`, plus
   the UEFI firmware, the disk and seed, and an SSH port forward.
4. Screenshots: `echo "screendump shot.ppm" | nc -U monitor.sock`. Send
   `sendkey shift` first if the screen has blanked. Keys can be typed the
   same way to log in.

If the sandbox network is only reachable from another VM (as with OrbStack),
relay port 443 through it with `socat` and point the hosts entries there.

## Desktop layer (sign-in, posting, notifications, links, search)

Tested on Ubuntu 24.04 in OrbStack, as a fresh user with a headless GNOME
Shell session.

**Reaching the sandbox.** If the sandbox network is `internal`, VMs cannot
reach the gateway directly. Relay it through a container on the default bridge,
then forward to it inside the VM:

```sh
docker run -d --name atsync-relay -p 127.0.0.1:8443:8443 alpine/socat \
  tcp-listen:8443,fork,reuseaddr tcp:172.30.249.2:443
docker network connect atproto-sandbox_atmosinabox atsync-relay
# in the VM, as root:
echo "127.0.0.1 pds1.atmosbox.test plc.atmosbox.test" >> /etc/hosts
systemd-run --unit aiab-relay socat tcp-listen:443,fork,reuseaddr,bind=127.0.0.1 tcp:host.orb.internal:8443
```

**Packages.** `gnome-keyring libsecret-tools gnome-shell gjs mesa-utils libgl1-mesa-dri
xdg-utils accountsservice`, plus `python3` for the helper scripts (standard library only).
`gjs` is what runs GNOME Shell's notification service; without it nothing owns
`org.freedesktop.Notifications`.

**Session.** As the test user, unlock a keyring and start GNOME Shell
headless, in unsafe mode so the test can take screenshots and drive input:

```sh
echo -n test | gnome-keyring-daemon --unlock --components=secrets
systemd-run --user --unit gs -E XDG_SESSION_TYPE=wayland -E LIBGL_ALWAYS_SOFTWARE=1 \
  gnome-shell --headless --wayland --unsafe-mode --virtual-monitor 1280x800
```

**Account.** `seed_profile.py --create` makes the sandbox account; create an
app password for it with `com.atproto.server.createAppPassword` and sign in
with `atmosphere-desktop login --password-stdin`.

**Checks.**

- Posting: post with a mention, link, hashtag and images, then read the record
  and blob back with `com.atproto.repo.getRecord` and `com.atproto.sync.getBlob`.
  Insert a recognisable string into a JPEG's EXIF and confirm it is absent from
  the uploaded blob.
- Links: register a logging stand-in browser as the `x-scheme-handler/https`
  default, then `gio open at://...`.
- Notifications: the full-stack sandbox's AppView only answers when the
  `appview` key in `~/.config/atmosphere-desktop/config.json` is set to
  `did:web:appview.atmosbox.test#bsky_appview` (see the root cause above). Then
  make the notifications with `interact.py` (a follow, mention, reply or like
  from another sandbox account, which the sandbox AppView records), and the
  daemon fetches them through the sandbox AppView unchanged. Watch
  `dbus-monitor "interface=org.freedesktop.Notifications"`, and use
  `org.gnome.Shell.Eval` to open the message list and activate a notification.
  No stand-in AppView is used.
- Search: `sudo make install-gnome-search`, restart GNOME Shell, then set the
  overview search text to `@something` through `Eval`. KRunner's interface can
  be called directly with `gdbus` on `/uk/ewancroft/AtmosphereDesktop/krunner`.
- Post window: run `compose` with `WAYLAND_DISPLAY=wayland-0`, and click and
  type with a Clutter virtual pointer and keyboard created through `Eval`
  (`imports.gi.Clutter.get_default_backend().get_default_seat()`).

## Wolfram protocol layer (#36)

Run on Ubuntu 24.04 (OrbStack) against the full-stack sandbox, with libwolfram
built in the VM from the Wolfram commit that CI pins.

- Unit suite: 171 tests, OK, none skipped.
- App password: link, sync, sign-in, text post, image post, notification check,
  logout.
- OAuth: sign-in, text post, image post, notification check through the
  AppView proxy, logout. The consent page was approved by a script calling the
  PDS's `/@atproto/oauth-provider/~api/sign-in` and `consent` endpoints, not in
  a browser.
- OAuth refresh: the stored session was marked expired before each of two
  posts. Both succeeded, so the rotated refresh token was saved.
- Not run: a graphical session, KDE, or a real browser sign-in.

The older results below predate #36. Where they mention `WolframPds` or an
app-password fallback, neither exists any more.

## OAuth and app-password results

What was run, and on which machine. Nothing here is claimed beyond that.

**Verified**

- **Unit suite, latest round** (#32 and #34 combined, libwolfram from Wolfram
  #361): Python 3.10.22 in `python:3.10-slim` as a non-root user, libwolfram
  built in the container: 154 run, 2 skipped, OK. Ubuntu 24.04.5 system Python
  3.12.3 with GdkPixbuf 2.42.10 and libwolfram: 154 run, 1 skipped, OK. macOS,
  #34 alone: Python 3.9 without libwolfram, `make check` OK (6 skipped); earlier
  in the round, Python 3.12 with libwolfram: 151 run, 2 skipped, OK.
- **OAuth sign-in:** Fedora 44 KDE VM against the full-stack sandbox, sign-in
  through the browser, session kept in the keyring. Post, image post, and
  notification check over OAuth also worked there (earlier round).
- **KDE re-run over OAuth (Fedora 44, Plasma, same sandbox):** a fresh sign-in
  for the sandbox account in the browser, approved by keyboard. Then:
  - **Dolphin "Post to Bluesky":** selected the test image, opened the context
    menu by keyboard (Shift+F10, then Down ×10), posted with text and the image.
    The post reached the sandbox (checked with `listRecords`).
  - **Notification pop-up:** three "AT Protocol" pop-ups appeared, shown in a
    screenshot contact sheet from the same round. The pop-up was not clicked.
  - **`notifications check` over OAuth:** "No new notifications".
  - **Search (`@user1`, `@user2`):** one result each. Search uses the public
    unauthenticated client, so it is the same with OAuth and app passwords.
- **Logout revocation:** a session copied before logout gets HTTP 400 from
  `/oauth/token`. A control session that was not logged out gets HTTP 200 and
  status 0 from the same script (earlier round). Re-run on GNOME (`testuser`,
  sandbox account `user2`) with the refresh fixes from #34: the copy was saved
  with mode 0600, `logout` exited 0 and emptied the keyring entry, and a forced
  refresh of the copy failed with `wolfram status 4: invalid_grant`, the token
  endpoint's own error code. The copy was then deleted. That run had no control
  session of its own.
- **Wolfram app-password transport, live (KDE VM, Fedora 44, sandbox account):**
  sign-in through `WolframPds`, `getSession`, `listNotifications` without the
  AppView proxy, a `createRecord` followed by `deleteRecord`, and logout. All
  OK. The same `listNotifications` call with the AppView proxy returns HTTP 500
  on the sandbox through both transports, so the transport is not the cause.
  Root cause: the app's default AppView is production's
  `did:web:api.bsky.app#bsky_appview`. The sandbox PDS proxies to its own AppView,
  `did:web:appview.atmosbox.test`, and cannot reach production, so the request
  fails. With the sandbox DID set in the `appview` config key, the same call
  returns HTTP 200. The app is correct for production, which uses the default;
  the sandbox needs the config override.
- **OAuth on GNOME (Ubuntu 24.04, `testuser`'s GNOME session, sandbox account
  `user2`):** `login` opened the sandbox consent page in the browser. Approved
  by pointer after the keyboard path failed (Tab went to the toolbar). The
  callback returned "Signed in", and `status` shows the linked DID. A post
  (`post "GNOME OAuth check …"`) printed the post URL, and a public
  `listRecords` on the sandbox shows that text. `notifications check` returned
  "No new notifications". Search was run by calling `Searcher` directly, as the
  daemon does: `user1` returned `user1.pds1.atmosbox.test`. This is the public
  search path, not the OAuth session.
- **App-password fallback on GNOME (Ubuntu 24.04, `robin`'s GNOME session):**
  `login --password-stdin` with an app password, a post (returns a post URL),
  `notifications check` (returned "No new notifications"), and actor search for
  `@user1` (one result, `user1.pds1.atmosbox.test`).

- **OAuth vs app password on KDE (Fedora 44, Plasma session, sandbox account
  `user2`), same host and same code** (#32 with #34 merged in the VM): before
  each mode, `user1` posted a fresh mention of `user2`. OAuth sign-in through
  Firefox, then a post, `notifications check` and a search; then `login
  --password-stdin` (the password file was mode 600 and deleted straight after)
  and the same three. Both modes: the post printed its URL and is on the PDS
  (`listRecords`), `notifications check` returned the mention posted just
  before it, and the search returned `user1.pds1.atmosbox.test`. The search
  is the same in both modes because it uses the public path.

**Not verified**

- **GNOME notifications and search through the desktop:** the OAuth runs above
  call the same code the daemon uses, but no pop-up was shown and no GNOME Shell
  search result was seen. Pop-up delivery on GNOME is not verified this round.
- **OAuth search:** search uses the public path, not the OAuth session (open
  decision below).
- **KDE pop-up click and Dolphin "Post to Bluesky":** not re-run this round.
  Earlier rounds: the pop-up appeared in screenshots and Dolphin posted over
  OAuth by the keyboard path. The pop-up click has never been automated: pointer
  clicks through the QEMU monitor don't register reliably and Plasma closes the
  pop-up after about 10 seconds.
- **Dolphin entry on a freshly installed VM:** the first attempt failed with
  "libwolfram not found". The composer does not inherit the environment of the
  shell that started Dolphin. A stale install from the old name also left a
  second "Post to Bluesky" entry, which ran old code without OAuth. Both are open
  issues.
- **Profile sync and search:** still unauthenticated public reads. Whether they
  should use the OAuth session is an open decision.
- **Real DNS outage, WebP from a real PDS, moving between two real PDSes:** as
  in earlier rounds, unit-tested only.

