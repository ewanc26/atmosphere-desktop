"""Command-line interface."""

from __future__ import annotations

import argparse
import json
import os
import sys
from pathlib import Path

from . import __version__
from .accounts import AccountsError, AccountsService, AccountsUnavailable
from .atproto import DEFAULT_PLC_URL, DEFAULT_RESOLVER_URL, DID_RE, Client, ProfileError, TemporaryError
from .sync import LocalWriteError, Paths, SyncError, atomic_write, load_state, sync

EX_USAGE, EX_UNAVAILABLE, EX_CANTCREAT, EX_TEMPFAIL, EX_CONFIG = 64, 69, 73, 75, 78


def exit_code(e: Exception) -> int:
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
    return Path(xdg) / "atproto-user-sync" / "config.json"


def load_config() -> dict:
    try:
        data = json.loads(config_path().read_text())
        return data if isinstance(data, dict) else {}
    except FileNotFoundError:
        return {}
    except ValueError as e:
        raise SystemExit(f"atproto-user-sync: {config_path()} is not valid JSON: {e}")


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
            print(f"atproto-user-sync: could not resolve the handle {actor!r} ({e}).\n"
                  "Give your account's DID instead (did:plc:... or did:web:...): it needs no "
                  "handle lookup. It is the part after at:// in a link to any of your posts or "
                  "your profile record.",
                  file=sys.stderr)
            return EX_TEMPFAIL if isinstance(e, TemporaryError) else EX_USAGE
    elif not DID_RE.match(actor):
        print(f"atproto-user-sync: {actor!r} is not a supported DID (did:plc:... or did:web:...)",
              file=sys.stderr)
        return EX_USAGE
    else:
        ident = client.resolve_did(actor)
    cfg["did"] = ident.did
    for key in ("plc_url", "resolver_url", "ca_file"):
        if getattr(args, key) is not None:
            cfg[key] = getattr(args, key)
    atomic_write(config_path(), (json.dumps(cfg, indent=2, sort_keys=True) + "\n").encode(), 0o644)
    label = f" (@{ident.handle})" if ident.handle else ""
    print(f"Linked to {ident.did}{label}. Run 'atproto-user-sync sync' to apply.")
    return 0


def cmd_sync(args, cfg: dict) -> int:
    did = cfg.get("did")
    if not did:
        print("atproto-user-sync: no account linked; run 'atproto-user-sync set <did>' first",
              file=sys.stderr)
        return EX_CONFIG
    try:
        accounts = AccountsService()
    except AccountsUnavailable as e:
        accounts = None
        print(f"atproto-user-sync: {e}", file=sys.stderr)
    result = sync(did, make_client(args, cfg), accounts, Paths.default(),
                  dry_run=args.dry_run, force=args.force)
    label = f"@{result.handle}" if result.handle else did
    for w in result.warnings:
        print(f"atproto-user-sync: warning: {w}", file=sys.stderr)
    if not result.changes and not result.errors:
        print(f"{label}: up to date")
    for c in result.changes:
        print(f"{label}: {'would change' if args.dry_run else 'changed'} {c}")
    code = 0
    for e in result.errors:
        print(f"atproto-user-sync: {e}", file=sys.stderr)
        code = max(code, exit_code(e), key=SEVERITY.get)
    return code


def cmd_status(args, cfg: dict) -> int:
    state = load_state(Paths.default())
    print(f"config: {config_path()}")
    print(f"linked DID: {cfg.get('did') or '(none)'}")
    for key in ("handle", "display_name", "avatar_cid"):
        print(f"last synced {key.replace('_', ' ')}: {state.get(key) or '-'}")
    return 0


def cmd_unlink(args, cfg: dict) -> int:
    config_path().unlink(missing_ok=True)
    print("Unlinked. The current name and picture are left as they are.")
    return 0


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(
        prog="atproto-user-sync",
        description="Sync your Linux account's name and picture from a public AT Protocol (Bluesky) profile.",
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
    args = p.parse_args(argv)
    cfg = load_config()
    handler = {"set": cmd_set, "sync": cmd_sync, "status": cmd_status, "unlink": cmd_unlink}[args.cmd]
    try:
        return handler(args, cfg)
    except TemporaryError as e:
        print(f"atproto-user-sync: nothing changed, will retry later: {e}", file=sys.stderr)
        return EX_TEMPFAIL
    except (ProfileError, SyncError, AccountsError, OSError) as e:
        print(f"atproto-user-sync: {e}", file=sys.stderr)
        return exit_code(e)
