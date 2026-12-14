# Changelog

All notable changes to atproto-user-sync are documented here. The version
is in `atproto_user_sync/__init__.py` and printed by
`atproto-user-sync --version`.

## Unreleased

### Added

- **Sync**: the account's real name and picture follow a public AT Protocol
  profile through AccountsService, with `~/.face` written too. One way only;
  nothing is sent upstream.
- **Commands**: `set`, `sync` (with `--dry-run` and `--force`), `status`
  and `unlink`, plus a systemd user timer installed by `make install` and
  `make enable`.
- **Identity by DID**: `set` asks for a DID; a handle is resolved if
  possible. Only the DID is stored, so handle changes need nothing.
- **No AppView needed**: the profile is read from the account's own PDS,
  so self-hosted PDSes and test networks work.
- **Failure handling**: nothing is cleared on doubt (errors, deactivated or
  migrating accounts), downloads are checked against their CID and decoded
  before use, the name and picture are applied independently, and exit
  codes separate lasting problems (69), local write failures (73) and
  temporary ones (75).
