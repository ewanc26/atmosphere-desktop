# AGENTS.md

Guidance for AI coding agents working in **atproto-user-sync**.

## Project overview

- Language: Python 3.10+ (standard library plus the distribution's PyGObject)
- Default branch: main
- Syncs a Linux account's real name and picture from a public AT Protocol
  profile through AccountsService, one way only.

## Working rules

- Inspect the README, Makefile, CI workflow, and nearby code before editing.
- Preserve existing architecture, naming, formatting, and error-handling conventions.
- Run `make check` before committing; never claim checks you did not run.
- Keep changes scoped and update tests or documentation when behaviour changes.
- No pip dependencies: anything new must come from the standard library or
  distribution packages.
- Ask for a DID first; resolve a handle only as a fallback, and store only the DID.
- Never write to the profile, log in, or handle credentials. The only login is
  in `tests/e2e/seed_profile.py`, for sandbox accounts.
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
