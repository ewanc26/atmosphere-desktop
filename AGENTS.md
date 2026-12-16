# AGENTS.md

Guidance for AI coding agents working in **atmosphere-desktop**.

## Project overview

- Language: C and C++ only, on GLib, GIO, GTK 4, libsecret and libwolfram
  (https://github.com/ewanc26/wolfram), all from the distribution. libwolfram is
  a hard requirement. Python is being removed by the port in
  `docs/c-rewrite-plan.md`. Until that is finished, the Python code in
  `atmosphere_desktop/` still runs, and each module is replaced by a C one in the
  same change that deletes it.
- Default branch: main
- An AT Protocol layer for Linux desktops: one-way account sync through
  AccountsService, desktop notifications, posting and sharing, an `at://`
  handler and desktop search, all through freedesktop standards where they exist.

## Working rules

- Inspect the README, Makefile, CI workflow, and nearby code before editing.
- Preserve existing architecture, naming, formatting, and error-handling conventions.
- Run `make check` before committing; never claim checks you did not run.
  `make check` runs the Meson C tests and, until the port ends, the Python tests.
- Keep changes scoped and update tests or documentation when behaviour changes.
- Dependencies come from pkg-config only. No bundled or vendored code: anything
  new must be a distribution package, not from pip, a language package manager
  or a copied source tree.
- Ask for a DID first; resolve a handle only as a fallback, and store only the DID.
- Never write to the profile record or push local changes back. Writes to an
  account happen only on an explicit user action (posting).
- Credentials go through libsecret (Secret Service) only, in the C keyring module
  (`keyring.c`): never a file, log or command-line argument. Sign in with OAuth
  through libwolfram (`oauth.c`). The app password is kept only in the Secret
  Service.
- libwolfram is required. Every protocol HTTP request, handle and DID resolution
  and CID check goes through it, and the app makes no protocol requests of its
  own; GLib and GIO networking is not used for protocol traffic. Protocol code
  stays in Wolfram: when it is missing or wrong there, fix Wolfram rather than
  working around it here.
  `at://` links are checked by `wf_syntax_aturi_parse` and `at:space/` links by
  `wf_space_uri_parse`; the first DID of a space link is the space authority,
  so the two must not be mixed.
- Desktop search must only send queries the user marked with `@`.
- AT Protocol testing uses the Atmosphere in a Box (AIAB) sandbox, a private PLC
  and PDS network from the aiab repo, never real accounts.
- Run end-to-end tests only in throwaway VMs or the AIAB sandbox (see
  `tests/e2e/README.md`), never against real accounts or the host's trust store.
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
