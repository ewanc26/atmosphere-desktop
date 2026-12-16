# AGENTS.md

Guidance for AI coding agents working in **atmosphere-desktop**.

## Project overview

- Language: Python 3.10+ (standard library plus the distribution's PyGObject),
  with libwolfram (https://github.com/ewanc26/wolfram) as a hard requirement
- Default branch: main
- An AT Protocol layer for Linux desktops: one-way account sync through
  AccountsService, desktop notifications, posting and sharing, an `at://`
  handler and desktop search, all through freedesktop standards where they exist.

## Working rules

- Inspect the README, Makefile, CI workflow, and nearby code before editing.
- Preserve existing architecture, naming, formatting, and error-handling conventions.
- Run `make check` before committing; never claim checks you did not run.
- Keep changes scoped and update tests or documentation when behaviour changes.
- No pip dependencies: anything new must come from the standard library or
  distribution packages.
- Ask for a DID first; resolve a handle only as a fallback, and store only the DID.
- Never write to the profile record or push local changes back. Writes to an
  account happen only on an explicit user action (posting).
- Credentials go through `keyring.py` (Secret Service) only: never a file,
  log or command-line argument. Sign in with OAuth through libwolfram
  (`atmosphere_desktop/oauth.py`, `wolfram.py`); `login --app-password` is an
  alternative sign-in, not a fallback. libwolfram is required: every HTTP
  request, handle and DID resolution and CID check goes through it
  (`xrpc.py`, `wolfram.py`), and the Python standard library makes no
  network requests of its own. Protocol code stays in Wolfram: when it is
  missing or wrong there, fix Wolfram rather than working around it here.
  `at://` links are checked by `wf_syntax_aturi_parse` and `at:space/` links by
  `wf_space_uri_parse`; the first DID of a space link is the space authority,
  so the two must not be mixed.
- Desktop search must only send queries the user marked with `@`.
- Run end-to-end tests only in throwaway VMs (see `tests/e2e/README.md`),
  never against real accounts or the host's trust store.
- Use feature branches and pull requests.
- Treat generated files, credentials, deployment configuration, and release metadata as sensitive.
- Write in British English (en-GB) in code, docs and commits.

<!-- allowed-agents -->
## Allowed agents

Only **Claude** (Anthropic) and **Mistral** (Mistral AI) may be used as coding agents in this repository. This rule supersedes any earlier agent-attribution guidance in this file.

- Agent-assisted commits must credit only one of those agents:
  - `Co-Authored-By: Claude <noreply@anthropic.com>`
  - `Co-Authored-By: Mistral Vibe <vibe@mistral.ai>`
- Allowed agent footers are `🤖 Generated with [Claude Code](https://claude.com/claude-code)` and `🤖 Generated with [Mistral Vibe](https://mistral.ai)`.
- Do not add `Co-Authored-By:` trailers, `Generated with` footers, author names, or committer identities for any other agent or AI tool.
- Do not credit another agent in commit metadata.
