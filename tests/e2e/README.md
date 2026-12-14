# End-to-end test against Atmosphere in a Box

This is how the tool was checked against a real PDS and a real AccountsService
daemon without touching any real account. Everything runs inside a throwaway
Linux VM. The host's trust store and `/etc/hosts` are left alone.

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
  apt-get install -y accountsservice python3-gi make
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
atproto-user-sync --plc-url https://plc.atmosbox.test set did:plc:...
atproto-user-sync sync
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
simulated with a local misbehaving HTTP server in `tests/test_atproto.py`.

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
   `python3-gi` and `make`.
3. Boot with `qemu-system-aarch64 -machine virt -accel hvf -cpu host
   -device virtio-gpu-pci -device qemu-xhci -device usb-kbd -device
   usb-tablet -display none -monitor unix:monitor.sock,server,nowait`, plus
   the UEFI firmware, the disk and seed, and an SSH port forward.
4. Screenshots: `echo "screendump shot.ppm" | nc -U monitor.sock`. Send
   `sendkey shift` first if the screen has blanked. Keys can be typed the
   same way to log in.

If the sandbox network is only reachable from another VM (as with OrbStack),
relay port 443 through it with `socat` and point the hosts entries there.
