"""Command-line interface."""

from __future__ import annotations

import argparse
import json
import os
import sys
from pathlib import Path

from . import __version__
from .accounts import AccountsError, AccountsService
from .atproto import DEFAULT_PLC_URL, DEFAULT_RESOLVER_URL, Client, NetworkError, ProfileError
from .sync import Paths, SyncError, atomic_write, load_state, sync

EX_UNAVAILABLE, EX_TEMPFAIL, EX_CONFIG = 69, 75, 78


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
    ident = client.resolve(args.actor)
    cfg["did"] = ident.did
    for key in ("plc_url", "resolver_url", "ca_file"):
        if getattr(args, key) is not None:
            cfg[key] = getattr(args, key)
    atomic_write(config_path(), (json.dumps(cfg, indent=2, sort_keys=True) + "\n").encode(), 0o644)
    print(f"Linked to {ident.did} (@{ident.handle}). Run 'atproto-user-sync sync' to apply.")
    return 0


def cmd_sync(args, cfg: dict) -> int:
    did = cfg.get("did")
    if not did:
        print("atproto-user-sync: no account linked; run 'atproto-user-sync set <handle>' first",
              file=sys.stderr)
        return EX_CONFIG
    accounts = AccountsService()
    result = sync(did, make_client(args, cfg), accounts, Paths.default(),
                  dry_run=args.dry_run, force=args.force)
    label = f"@{result.handle}" if result.handle else did
    if not result.changes:
        print(f"{label}: up to date")
    for c in result.changes:
        print(f"{label}: {'would change' if args.dry_run else 'changed'} {c}")
    return 0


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
    s = sub.add_parser("set", help="link a handle or DID to this account")
    s.add_argument("actor", help="handle (alice.bsky.social) or DID")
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
    except NetworkError as e:
        print(f"atproto-user-sync: network unavailable, nothing changed: {e}", file=sys.stderr)
        return EX_TEMPFAIL
    except (ProfileError, SyncError, AccountsError) as e:
        print(f"atproto-user-sync: {e}", file=sys.stderr)
        return EX_UNAVAILABLE
