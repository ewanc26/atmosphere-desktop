"""Command-line interface."""

from __future__ import annotations

import argparse
import getpass
import json
import os
import sys
from pathlib import Path

from . import __version__, wolfram
from .accounts import AccountsError, AccountsService, AccountsUnavailable
from .atproto import DEFAULT_PLC_URL, DEFAULT_RESOLVER_URL, Client, ProfileError, TemporaryError
from .post import PostError
from .keyring import KeyringError, SecretServiceStore
from .links import DEFAULT_RECORD_VIEWER, DEFAULT_WEB_CLIENT, LinkError, open_url, web_url
from .search import DEFAULT_SEARCH_URL
from .session import DEFAULT_APPVIEW, AuthError, Session, open_session as session_for
from .sync import LocalWriteError, Paths, SyncError, atomic_write, load_state, sync

EX_USAGE, EX_DATAERR, EX_NOINPUT, EX_UNAVAILABLE, EX_CANTCREAT, EX_TEMPFAIL, EX_NOPERM, EX_CONFIG = 64, 65, 66, 69, 73, 75, 77, 78


def exit_code(e: Exception) -> int:
    if isinstance(e, PostError):
        return EX_DATAERR
    if isinstance(e, TemporaryError):
        return EX_TEMPFAIL
    if isinstance(e, (LocalWriteError, OSError)):
        return EX_CANTCREAT
    return EX_UNAVAILABLE


# When several things fail, report the most serious: a lasting problem beats a
# local write failure, which beats "try again later".
SEVERITY = {EX_UNAVAILABLE: 3, EX_CANTCREAT: 2, EX_TEMPFAIL: 1, 0: 0}


def config_path() -> Path:
    xdg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    path = Path(xdg) / "atmosphere-desktop" / "config.json"
    # Renamed from atproto-user-sync: keep using an existing config in place
    # rather than silently losing the linked account.
    legacy = Path(xdg) / "atproto-user-sync" / "config.json"
    return legacy if not path.exists() and legacy.exists() else path


def load_config() -> dict:
    try:
        data = json.loads(config_path().read_text())
        return data if isinstance(data, dict) else {}
    except FileNotFoundError:
        return {}
    except ValueError as e:
        raise SystemExit(f"atmosphere-desktop: {config_path()} is not valid JSON: {e}")


def pick(args, cfg: dict, key: str, default):
    """Command line beats config beats default. An explicit "" counts as set."""
    if getattr(args, key) is not None:
        return getattr(args, key)
    return cfg[key] if cfg.get(key) is not None else default


def make_client(args, cfg: dict) -> Client:
    return Client(
        plc_url=pick(args, cfg, "plc_url", DEFAULT_PLC_URL) or DEFAULT_PLC_URL,
        # "" disables the fallback resolver: only HTTPS well-known is used.
        resolver_url=pick(args, cfg, "resolver_url", DEFAULT_RESOLVER_URL) or None,
        ca_file=args.ca_file or cfg.get("ca_file") or None,
    )


def cmd_set(args, cfg: dict) -> int:
    client = make_client(args, cfg)
    actor = args.actor.strip().lstrip("@")
    if not actor.startswith("did:"):
        # A DID is preferred; a handle is resolved if possible.
        try:
            ident = client.resolve(actor)
        except ProfileError as e:
            print(f"atmosphere-desktop: could not resolve the handle {actor!r} ({e}).\n"
                  "Give your account's DID instead (did:plc:... or did:web:...): it needs no "
                  "handle lookup. It is the part after at:// in a link to any of your posts or "
                  "your profile record.",
                  file=sys.stderr)
            return EX_TEMPFAIL if isinstance(e, TemporaryError) else EX_USAGE
    elif not wolfram.did_is_supported(actor):
        print(f"atmosphere-desktop: {actor!r} is not a supported DID (did:plc:... or did:web:...)",
              file=sys.stderr)
        return EX_USAGE
    else:
        ident = client.resolve_did(actor)
    if cfg.get("did") != ident.did:
        forget_notification_state()
    cfg["did"] = ident.did
    for key in ("plc_url", "resolver_url", "ca_file"):
        if getattr(args, key) is not None:
            cfg[key] = getattr(args, key)
    save_config(cfg)
    label = f" (@{ident.handle})" if ident.handle else ""
    print(f"Linked to {ident.did}{label}. Run 'atmosphere-desktop sync' to apply.")
    return 0


def cmd_sync(args, cfg: dict) -> int:
    did = cfg.get("did")
    if not did:
        print("atmosphere-desktop: no account linked; run 'atmosphere-desktop set <did>' first",
              file=sys.stderr)
        return EX_CONFIG
    try:
        accounts = AccountsService()
    except AccountsUnavailable as e:
        accounts = None
        print(f"atmosphere-desktop: {e}", file=sys.stderr)
    result = sync(did, make_client(args, cfg), accounts, Paths.default(),
                  dry_run=args.dry_run, force=args.force)
    label = f"@{result.handle}" if result.handle else did
    for w in result.warnings:
        print(f"atmosphere-desktop: warning: {w}", file=sys.stderr)
    if not result.changes and not result.errors:
        print(f"{label}: up to date")
    for c in result.changes:
        print(f"{label}: {'would change' if args.dry_run else 'changed'} {c}")
    code = 0
    for e in result.errors:
        print(f"atmosphere-desktop: {e}", file=sys.stderr)
        code = max(code, exit_code(e), key=SEVERITY.get)
    return code


def cmd_status(args, cfg: dict) -> int:
    state = load_state(Paths.default())
    print(f"config: {config_path()}")
    print(f"linked DID: {cfg.get('did') or '(none)'}")
    for key in ("handle", "display_name", "avatar_cid"):
        print(f"last synced {key.replace('_', ' ')}: {state.get(key) or '-'}")
    return 0


def forget_notification_state() -> None:
    """The cursor and held notifications belong to one account; never carry
    them over to another."""
    from .notify import Cursor

    cursor = Cursor(Paths.default().state_dir / "notifications.json")
    if cursor.path.exists():
        cursor.reset()


def cmd_unlink(args, cfg: dict) -> int:
    forget_notification_state()
    config_path().unlink(missing_ok=True)
    print("Unlinked. The current name and picture are left as they are.")
    return 0



def save_config(cfg: dict) -> None:
    atomic_write(config_path(), (json.dumps(cfg, indent=2, sort_keys=True) + "\n").encode(), 0o644)


def linked_did(cfg: dict) -> str | None:
    did = cfg.get("did")
    if not did:
        print("atmosphere-desktop: no account linked; run 'atmosphere-desktop set <did>' first",
              file=sys.stderr)
    return did


class AuthPending(TemporaryError):
    """The keyring is locked or not running yet (e.g. early in login): retry later."""


def make_store():
    return SecretServiceStore()


def open_session(args, cfg: dict) -> Session:
    did = cfg.get("did")
    if not did:
        raise AuthError("no account linked; run 'atmosphere-desktop set <did>' first")
    client = make_client(args, cfg)
    return session_for(client, client.resolve_did(did), make_store(), cfg.get("appview") or DEFAULT_APPVIEW)


def links(cfg: dict) -> dict:
    return {"web_client": cfg.get("web_client") or DEFAULT_WEB_CLIENT,
            "record_viewer": cfg.get("record_viewer") or DEFAULT_RECORD_VIEWER}


def cmd_login(args, cfg: dict) -> int:
    did = linked_did(cfg)
    if not did:
        return EX_CONFIG
    client = make_client(args, cfg)
    ident = client.resolve_did(did)
    appview = cfg.get("appview") or DEFAULT_APPVIEW
    if args.app_password or args.password_stdin:
        if args.password_stdin:
            password = sys.stdin.readline().rstrip("\n")
        else:
            print("Use an app password (Settings > Privacy and security > App passwords), "
                  "not your main password.", file=sys.stderr)
            password = getpass.getpass("App password: ")
        if not password:
            print("atmosphere-desktop: no password given", file=sys.stderr)
            return EX_USAGE
        Session.login(client, ident, password, make_store(), appview)
        print(f"Signed in as {did} with an app password. It is kept in your desktop keyring.")
        return 0
    from . import oauth
    print("Opening your browser to sign in. Approve the request there.", file=sys.stderr)
    oauth.sign_in(client, ident, make_store(), open_url)
    print(f"Signed in as {did} with OAuth. The session is kept in your desktop keyring.")
    return 0


def cmd_logout(args, cfg: dict) -> int:
    did = linked_did(cfg)
    if not did:
        return EX_CONFIG
    try:
        open_session(args, cfg).logout()
    except AuthError:
        make_store().clear(did)
    forget_notification_state()
    print("Signed out; the keyring entry is removed.")
    return 0


def cmd_post(args, cfg: dict) -> int:
    from .post import publish

    text = sys.stdin.read() if args.text == "-" else (args.text or "")
    if args.alt and len(args.alt) > len(args.image):
        print("atmosphere-desktop: more --alt texts than --image files", file=sys.stderr)
        return EX_USAGE
    alts = (args.alt or []) + [""] * (len(args.image) - len(args.alt or []))
    try:
        images = [(Path(p).read_bytes(), alt) for p, alt in zip(args.image, alts)]
    except OSError as e:
        print(f"atmosphere-desktop: {e}", file=sys.stderr)
        return EX_NOINPUT
    session = open_session(args, cfg)
    uri = publish(session, text, images, langs=args.lang or None)
    print(web_url(uri, **links(cfg)))
    return 0


def cmd_compose(args, cfg: dict) -> int:
    from . import composer
    from .post import publish

    session = open_session(args, cfg)
    return composer.run(lambda text, images: publish(session, text, images), args.files,
                        text=args.text or "", web_url=lambda uri: web_url(uri, **links(cfg)))


def cmd_open(args, cfg: dict) -> int:
    try:
        url = web_url(args.uri, **links(cfg))
    except LinkError as e:
        print(f"atmosphere-desktop: {e}", file=sys.stderr)
        return EX_USAGE
    if args.print:
        print(url)
    else:
        open_url(url)
    return 0


def current_config(fallback: dict) -> dict:
    """The config as it is now, so the daemon picks up changes to notification
    settings without a restart. A half-edited file keeps the previous one."""
    try:
        return load_config()
    except (SystemExit, OSError):
        return fallback


def notification_poller(args, cfg: dict, show, dnd=None):
    """A function that checks once. The session is opened on first use and
    reopened after a failure, so a locked keyring or being offline at login
    only delays notifications.

    `dnd` says whether Do Not Disturb is on. Without it (a check the user asked
    for) neither that nor quiet hours holds anything back."""
    from .notify import Cursor, in_quiet_hours, muted_reasons, poll

    cursor = Cursor(Paths.default().state_dir / "notifications.json")
    state = {"session": None, "cfg": cfg, "did": None}

    def check():
        state["cfg"] = now = current_config(state["cfg"])
        did = now.get("did")
        if state["session"] is not None and state["did"] != did:
            # A different account was linked, or none: the old session is not
            # the one to poll with.
            state["session"] = None
        if state["session"] is None:
            try:
                state["session"], state["did"] = open_session(args, now), did
            except KeyringError as e:
                raise AuthPending(str(e)) from e
        hold = dnd is not None and (in_quiet_hours(now) or dnd())
        try:
            return poll(state["session"], cursor, show, links(cfg)["web_client"], muted_reasons(now), hold=hold, did=did,
                        drop=dnd is not None and now.get("held_notifications") == "drop")
        except AuthError:
            state["session"] = None
            raise
    return check


def cmd_notifications(args, cfg: dict) -> int:
    from .notify import TYPE_REASONS, quiet_hours

    choices = ", ".join(TYPE_REASONS)
    if args.action in ("enable", "disable"):
        if args.kind not in TYPE_REASONS:
            print(f"atmosphere-desktop: {args.action} needs a notification type: {choices}", file=sys.stderr)
            return EX_USAGE
        types = cfg.get("notification_types")
        types = dict(types) if isinstance(types, dict) else {}
        types[args.kind] = args.action == "enable"
        cfg["notification_types"] = types
        save_config(cfg)
        print(f"Notifications for {args.kind} {args.action}d.")
        return 0
    if args.kind:
        print(f"atmosphere-desktop: 'notifications {args.action}' takes no type", file=sys.stderr)
        return EX_USAGE
    if args.action in ("on", "off"):
        if args.action == "on":
            open_session(args, cfg)  # fail now, not silently in the background
        cfg["notifications"] = args.action == "on"
        save_config(cfg)
        print(f"Desktop notifications {args.action}. "
              + ("Run 'make enable' (or restart the daemon) to apply." if args.action == "on"
                 else "The daemon stops polling when it next restarts."))
        return 0
    if args.action == "status":
        types = cfg.get("notification_types")
        types = types if isinstance(types, dict) else {}
        print(f"notifications: {'on' if cfg.get('notifications') else 'off'}")
        for name in TYPE_REASONS:
            print(f"  {name}: {'off' if types.get(name) is False else 'on'}")
        hours = quiet_hours(cfg)
        print("quiet hours: " + (f"{hours[0]:%H:%M}–{hours[1]:%H:%M} (local time)" if hours else "off"))
        print(f"held during quiet hours and Do Not Disturb: "
              f"{'dropped' if cfg.get('held_notifications') == 'drop' else 'summarised afterwards'}")
        return 0
    shown = []
    n = notification_poller(args, cfg, shown.append)()
    for item in shown:
        print(f"{item.summary}" + (f": {item.body}" if item.body else "") + (f"\n  {item.url}" if item.url else ""))
    if n == 0:
        print("No new notifications.")
    return 0


def cmd_daemon(args, cfg: dict) -> int:
    from .daemon import Daemon
    from .notify import DesktopNotifier
    from .search import Searcher

    factory = None
    if cfg.get("notifications"):
        try:
            notifier = DesktopNotifier(open_url)
            factory = notification_poller(args, cfg, notifier, notifier.do_not_disturb)
        except Exception as e:  # no notification server: search still works
            print(f"atmosphere-desktop: notifications are on but unavailable: {e}", file=sys.stderr)
    searcher = Searcher(make_client(args, cfg), cfg.get("search_url") or DEFAULT_SEARCH_URL)
    return Daemon(searcher, links(cfg)["web_client"], factory,
                  int(cfg.get("poll_seconds") or 120)).run()


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(
        prog="atmosphere-desktop",
        description="AT Protocol (Bluesky) on the Linux desktop: account sync, notifications, posting, "
                    "at:// links and account search.",
    )
    p.add_argument("--version", action="version", version=f"%(prog)s {__version__}")
    p.add_argument("--plc-url", help=f"PLC directory (default {DEFAULT_PLC_URL})")
    p.add_argument("--resolver-url", help=f"fallback handle resolver for DNS-only handles (default {DEFAULT_RESOLVER_URL}; \"\" to disable)")
    p.add_argument("--ca-file", help="extra CA bundle to trust, e.g. for a test network")
    sub = p.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("set", help="link this account to a profile, by DID (preferred) or handle")
    s.add_argument("actor", metavar="did", help="did:plc:... or did:web:...; a handle is resolved if possible")
    s = sub.add_parser("sync", help="fetch the profile and update the account")
    s.add_argument("-n", "--dry-run", action="store_true", help="show what would change")
    s.add_argument("-f", "--force", action="store_true", help="rewrite even if nothing changed")
    sub.add_parser("status", help="show the linked account and last sync")
    sub.add_parser("unlink", help="forget the linked account")
    s = sub.add_parser("login", help="sign in with OAuth in your browser (default), or an app password")
    s.add_argument("--app-password", action="store_true", help="sign in with an app password instead of OAuth")
    s.add_argument("--password-stdin", action="store_true",
                   help="read an app password from standard input (implies --app-password)")
    sub.add_parser("logout", help="sign out and remove the app password from the keyring")
    s = sub.add_parser("post", help="publish a post")
    s.add_argument("text", nargs="?", help='the text, or "-" to read standard input')
    s.add_argument("-i", "--image", action="append", default=[], help="attach an image (up to 4)")
    s.add_argument("-a", "--alt", action="append", help="alt text for each --image, in order")
    s.add_argument("--lang", action="append", help="language tag, e.g. en-GB (default: from the locale)")
    s = sub.add_parser("compose", help="open the post window, optionally with files to share")
    s.add_argument("files", nargs="*", help="images to attach or text files to quote")
    s.add_argument("--text", help="starting text")
    s = sub.add_parser("open", help="open an at:// URI in the web client")
    s.add_argument("uri")
    s.add_argument("--print", action="store_true", help="print the web address instead of opening it")
    s = sub.add_parser("notifications", help="desktop notifications: on, off, check, status, enable or disable a type")
    s.add_argument("action", choices=["on", "off", "check", "status", "enable", "disable"])
    s.add_argument("kind", nargs="?", metavar="type", help="for enable/disable: replies, mentions, "
                   "quotes, likes, reposts, follows, posts or verification")
    sub.add_parser("daemon", help="run the background service (search and notifications)")
    args = p.parse_args(argv)
    if not wolfram.available():
        print(f"atmosphere-desktop: libwolfram is required ({wolfram.unavailable_reason()}). "
              "Install it from https://github.com/ewanc26/wolfram, or set "
              f"{wolfram.ENV_LIB} to its path.", file=sys.stderr)
        return EX_CONFIG
    cfg = load_config()
    handler = {"set": cmd_set, "sync": cmd_sync, "status": cmd_status, "unlink": cmd_unlink,
               "login": cmd_login, "logout": cmd_logout, "post": cmd_post, "compose": cmd_compose,
               "open": cmd_open, "notifications": cmd_notifications, "daemon": cmd_daemon}[args.cmd]
    try:
        return handler(args, cfg)
    except TemporaryError as e:
        print(f"atmosphere-desktop: nothing changed, will retry later: {e}", file=sys.stderr)
        return EX_TEMPFAIL
    except (AuthError, KeyringError) as e:
        print(f"atmosphere-desktop: {e}", file=sys.stderr)
        return EX_NOPERM
    except (ProfileError, SyncError, AccountsError, LinkError, OSError) as e:
        print(f"atmosphere-desktop: {e}", file=sys.stderr)
        return exit_code(e)
