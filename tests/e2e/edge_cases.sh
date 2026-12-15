#!/bin/bash
# Edge cases against a real AccountsService daemon and a sandbox PDS.
#
# Run as root INSIDE A THROWAWAY VM set up as in tests/e2e/README.md. It
# deactivates the sandbox test account, masks accounts-daemon, adds a polkit
# rule and blackholes the gateway; each step puts things back, and a trap
# restores everything if the script stops early.
#
#   ATSYNC_TEST_PASSWORD=... edge_cases.sh <user> <handle> [gateway-ip]
set -u
USER_NAME=${1:?local user}; HANDLE=${2:?sandbox handle}; GATEWAY=${3:-172.30.249.2}
PDS=https://pds1.atmosbox.test
SRC=$(cd "$(dirname "$0")/../.." && pwd)
UID_=$(id -u "$USER_NAME"); HOME_=$(getent passwd "$USER_NAME" | cut -d: -f6)
OBJ=/org/freedesktop/Accounts/User$UID_
POLKIT_RULE=/etc/polkit-1/rules.d/00-atsync-test-deny.rules
PASS=0; FAIL=0

U() { su - "$USER_NAME" -c "export XDG_RUNTIME_DIR=/run/user/$UID_ DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$UID_/bus PATH=\$HOME/.local/bin:\$PATH; $*"; }
seed() { python3 "$SRC/tests/e2e/seed_profile.py" --pds "$PDS" --handle "$HANDLE" "$@" >/dev/null; }
xrpc_auth() {  # method [json-body]: POST with the test account's token
  python3 - "$@" <<'EOF'
import json, os, sys, urllib.request as u
pds, h, m = "https://pds1.atmosbox.test", os.environ["HANDLE"], sys.argv[1]
body = sys.argv[2].encode() if len(sys.argv) > 2 else None
r = u.Request(f"{pds}/xrpc/com.atproto.server.createSession", method="POST",
              data=json.dumps({"identifier": h, "password": os.environ["ATSYNC_TEST_PASSWORD"]}).encode(),
              headers={"Content-Type": "application/json"})
tok = json.loads(u.urlopen(r).read())["accessJwt"]
hdrs = {"Authorization": "Bearer " + tok, **({"Content-Type": "application/json"} if body else {})}
u.urlopen(u.Request(f"{pds}/xrpc/{m}", method="POST", data=body, headers=hdrs))
EOF
}
export HANDLE
real_name() { busctl get-property org.freedesktop.Accounts "$OBJ" org.freedesktop.Accounts.User RealName | cut -d'"' -f2; }
hash_of() { if [ -f "$1" ]; then sha256sum "$1" | cut -c1-12; else echo none; fi; }
icon_hash() { hash_of "/var/lib/AccountsService/icons/$USER_NAME"; }
face_hash() { hash_of "$HOME_/.face"; }
said() { grep -qi -- "$1" <<<"$OUT"; }
sync_() { OUT=$(U "atmosphere-desktop sync 2>&1"); CODE=$?; echo "$OUT" | sed 's/^/    | /'; }
check() {  # description, condition...
  local what=$1; shift
  if "$@"; then echo "  PASS $what"; PASS=$((PASS + 1)); else echo "  FAIL $what"; FAIL=$((FAIL + 1)); fi
}
restore() {
  rm -f "$POLKIT_RULE"
  systemctl unmask accounts-daemon >/dev/null 2>&1; systemctl start accounts-daemon
  ip route del blackhole "$GATEWAY" 2>/dev/null
  xrpc_auth com.atproto.server.activateAccount 2>/dev/null
  chmod -R u+w "$HOME_/.local/state/atmosphere-desktop" 2>/dev/null
  rmdir "$HOME_/.face" 2>/dev/null
}
trap restore EXIT

convert -size 300x300 gradient:steelblue-orange -gravity center -pointsize 100 -fill white -annotate 0 A /tmp/edge-a.jpg
convert -size 300x300 gradient:seagreen-purple -gravity center -pointsize 100 -fill white -annotate 0 W /tmp/edge-w.webp
seed --name "Edge Base" --avatar /tmp/edge-a.jpg
sync_; BASE_ICON=$(icon_hash)
echo "baseline: name='$(real_name)' icon=$BASE_ICON"

echo "== 1. display names AccountsService would refuse"
for raw in "Smith, John" "Ewan: dev" $'two\nlines' $'tab\there' $'‮evil' "🦋 Émilie 👩‍💻"; do
  seed --name "$raw"; sync_
  check "$(printf '%q' "$raw") -> '$(real_name)' (exit $CODE)" [ "$CODE" = 0 ]
done
sync_; check "idempotent after normalising" said "up to date"
seed --name "Edge Base"; sync_

echo "== 2. account deactivated upstream"
xrpc_auth com.atproto.server.deactivateAccount '{}'
sync_
check "exit 75, nothing cleared" [ "$CODE" = 75 -a "$(icon_hash)" = "$BASE_ICON" -a "$(face_hash)" = "$BASE_ICON" ]
xrpc_auth com.atproto.server.activateAccount
sync_; check "back to normal once reactivated" [ "$CODE" = 0 ]

echo "== 3. WebP avatar"
if seed --avatar /tmp/edge-w.webp 2>/dev/null; then
  sync_
  check "converted to PNG and applied" [ "$CODE" = 0 -a "$(head -c4 /var/lib/AccountsService/icons/$USER_NAME | tail -c3)" = PNG ]
  seed --avatar /tmp/edge-a.jpg; sync_
else
  echo "  SKIP PDS refused a WebP avatar"
fi

echo "== 4. stored icon deleted behind our back"
rm -f "/var/lib/AccountsService/icons/$USER_NAME"; systemctl restart accounts-daemon; sleep 1
sync_; check "restored" [ "$(icon_hash)" = "$BASE_ICON" ]

echo "== 5. polkit refuses the change"
cat > "$POLKIT_RULE" <<EOF
polkit.addRule(function(action, subject) {
  if (action.id.indexOf("org.freedesktop.accounts.") == 0 && subject.user == "$USER_NAME") return polkit.Result.NO;
});
EOF
sleep 2; seed --name "Edge Denied"; rm -f "$HOME_/.face"
sync_
check "exit 69, ~/.face still written" [ "$CODE" = 69 -a "$(face_hash)" = "$BASE_ICON" ]
rm -f "$POLKIT_RULE"; sleep 2
sync_; check "applies once allowed" [ "$(real_name)" = "Edge Denied" ]

echo "== 6. AccountsService not available"
systemctl mask --now accounts-daemon >/dev/null 2>&1; rm -f "$HOME_/.face"
sync_
check "exit 0, ~/.face only, warning shown" [ "$CODE" = 0 -a "$(face_hash)" = "$BASE_ICON" ] && check "warning shown" said "not available"
systemctl unmask accounts-daemon >/dev/null 2>&1; systemctl start accounts-daemon

echo "== 7. offline"
ip route add blackhole "$GATEWAY"; sync_; ip route del blackhole "$GATEWAY"
check "exit 75" [ "$CODE" = 75 ]

echo "== 8. two syncs at once"
U "atmosphere-desktop sync >/tmp/edge-1.log 2>&1 & atmosphere-desktop sync >/tmp/edge-2.log 2>&1; wait"
check "one ran, the other backed off" grep -q "already running" /tmp/edge-1.log /tmp/edge-2.log
check "the other one finished normally" grep -qv "already running" /tmp/edge-1.log /tmp/edge-2.log

echo "== 9. corrupt state file"
echo '{broken' > "$HOME_/.local/state/atmosphere-desktop/state.json"
sync_; check "recovers with exit 0" [ "$CODE" = 0 ]

echo "== 10. read-only state directory"
seed --name "Edge RO"
chmod a-w "$HOME_/.local/state/atmosphere-desktop"
sync_; chmod u+w "$HOME_/.local/state/atmosphere-desktop"
check "exit 73" [ "$CODE" = 73 ]; check "says why" said "permission denied"
sync_

echo "== 11. ~/.face is a directory"
rm -f "$HOME_/.face"; mkdir "$HOME_/.face"; chown "$USER_NAME:" "$HOME_/.face"
seed --name "Edge Dir"; sync_
check "name still applied, directory untouched" [ "$(real_name)" = "Edge Dir" -a -d "$HOME_/.face" -a "$CODE" != 0 ]
rmdir "$HOME_/.face"; sync_

echo "== 12. avatar removed upstream, then restored"
seed --no-avatar; sync_
check "picture cleared" [ "$(face_hash)" = none -a "$(icon_hash)" = none ]
seed --avatar /tmp/edge-a.jpg; sync_
check "picture back" [ "$(icon_hash)" = "$BASE_ICON" ]

sync_; check "final run is a no-op" said "up to date"
echo; echo "passed $PASS, failed $FAIL"
[ "$FAIL" = 0 ]
