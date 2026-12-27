# Removing Python: plan

atmosphere-desktop is written in C only, on the libraries the
desktop already ships: GLib and GIO for D-Bus, processes, files and the main
loop; GTK 4 for the post window; libsecret for the keyring; and libwolfram for
every protocol operation.

Status: done. The Python package, its tests, the launcher and the Python build,
CI and flake steps have been removed. The 19 Python cases with no C counterpart
are tracked in #85 (handle resolution, blocked on ewanc26/wolfram#373) and #86
(notification poller). The rest of this page is the plan as it was written, kept
for the reasons behind each step.

## Ground rules

- The port lands as one rewrite, merged when every module is ported and tested.
  Python stays in the tree until then. The rewrite deletes `atmosphere_desktop/`,
  `tests/*.py`, the launcher's Python entry point and every Python-only build or
  CI step in the same change.
- The interfaces are declared first (`src/*.h`, one per Python module, with
  stub sources and one test per module under `tests/c/`). Ports then fill in
  the stubs group by group, in parallel within a group (see Groups below).
- `flake.nix` is kept and switched from Python to the Meson build. Its Python
  packages and `python3` inputs go; its other packages and outputs stay.
- C is the default. C++ is allowed where a C++ library is clearly better for
  the job, and it has to be a distribution package.
- No bundled or vendored code. Dependencies come from pkg-config.
- Parity: a ported module keeps the Python version's observable behaviour, and
  each behaviour its tests pin has a C test. Known intentional differences are
  listed in the PR, not left silent.

## Build

Meson with pkg-config for the C tree, with `make check` kept as the entry point
that AGENTS.md requires. The Makefile calls Meson and runs the test suite.
`flake.nix` is kept and switched from Python to the Meson build. The CI
workflow is updated in the rewrite.

## Module map

The Python lines are from `main` at the start of this plan.

| Python module | Lines | C replacement | Library |
| --- | ---: | --- | --- |
| `wolfram.py` | 599 | Removed: the C code includes `wolfram/*.h` and links `libwolfram` directly. | libwolfram |
| `xrpc.py` | 283 | Removed: HTTP is in libwolfram. Only the response shaping that remains is ported. | libwolfram |
| `links.py` | 90 | `links.c`: at:// and at:space/ handling, web URL building, opening https links | GIO (`AppInfo`) |
| `keyring.py` | 100 | `keyring.c`: app password in the Secret Service only | libsecret |
| `accounts.py` | 92 | `accounts.c`: AccountsService user object | GIO D-Bus |
| `search.py` | 81 | `search.c`: GNOME SearchProvider2 and KRunner | GIO D-Bus |
| `notify.py` | 450 | `notify.c`: freedesktop notifications and the poll cursor | GIO D-Bus |
| `daemon.py` | 167 | `daemon.c`: the background service on a GMainLoop | GLib |
| `sync.py` | 376 | `sync.c`: account face and name sync | GIO D-Bus |
| `session.py` | 149 | `session.c`: session state on top of libwolfram sessions | libwolfram |
| `oauth.py` | 325 | `oauth.c`: loopback redirect listener | GSocketService, libwolfram |
| `atproto.py` | 389 | `atproto.c`: record and profile reads and writes | libwolfram |
| `post.py` | 161 | `post.c`: text, facets and the 300-grapheme check | libwolfram (`wf_richtext_grapheme_clusters`, Wolfram #372) |
| `media.py` | 185 | `media.c`: image checks and resizing | GdkPixbuf |
| `composer.py` | 139 | `composer.c`: the post window | GTK 4 |
| `cli.py` | 441 | `cli.c`: subcommands | GOptionContext |
| `__main__.py`, `__init__.py` | 8 | `main.c` | none |

The C line counts will differ. The test suite is ported with the modules, and
the shell end-to-end scripts in `tests/e2e/` stay as they are.

## Groups

Derived from the imports between the Python modules (`from . import` and
`from .x import`, including the ones inside functions). Within a group the
modules are independent and can be ported in parallel. A group starts once
the groups it depends on have their stubs replaced by working code.

| Group | Modules | Depends on |
| --- | --- | --- |
| A | `accounts`, `keyring`, `media`, and the libwolfram-direct part of `wolfram` | none (libwolfram and system libraries only) |
| B | `links`, the response shaping of `xrpc` | libwolfram (`wolfram`) |
| C | `atproto`, `search`, `post`, `oauth` | `atproto` needs `xrpc`; `search` needs `atproto`; `post` needs `atproto` and `media`; `oauth` needs `atproto` and `xrpc` |
| D | `session`, `sync`, `notify`, `daemon` | `session` needs `atproto` and `oauth`; `sync` needs `accounts` and `atproto`; `notify` needs `links` and `sync`; `daemon` needs `atproto`, `links` and `search` |
| E | `composer`, `cli`, `main` | `composer` needs `post`; `cli` needs every module above; `main` needs `cli` |

The `wolfram` and `xrpc` modules are not ported as such: the C code calls
libwolfram directly, so their groups collapse into libwolfram use in B and C.
The `cli`, the launcher and the systemd units are ported last, in E.

## Status

- Plan, AGENTS.md rules and Meson build: done.
- Group B, `links`: ported to `src/links.c`, tested by `tests/c/test_links.c`.
  `links.py` stays until `notify.py`, `daemon.py`, `cli.py` and
  `tests/test_desktop.py` no longer import it.
- Group A, `keyring` and `accounts`: ported to `src/keyring.c` and
  `src/accounts.c`, tested by `tests/c/test_keyring.c` and
  `tests/c/test_accounts.c` on a throwaway keyring and a private bus
  (`tests/c/private-bus.sh`). `keyring.py` and `accounts.py` stay until
  `cli.py`, `sync.py` and the Python tests that import them (`tests/fakes.py`,
  `tests/test_desktop.py`, `tests/test_oauth.py`) no longer do.
- Group C, `oauth`: ported to `src/oauth.c`, tested by `tests/c/test_oauth.c`
  (loopback listener, DPoP calls and logout against a local fake PDS). The
  sign-in itself runs only in the VMs, as in Python. `oauth.py` stays until
  `cli.py`, `session.py` and `tests/test_oauth.py` no longer import it.
- Group D, `session`: ported to `src/session.c`, tested by
  `tests/c/test_session.c` (app-password login, renewal and calls against a
  local fake PDS, and the choice between app password and OAuth). It uses
  libwolfram's `wf_session_last_http_status` and `wf_session_last_xrpc_error`
  (Wolfram #371, pinned in `.github/workflows/ci.yml`): a two-factor prompt is
  an authentication error, a 429 is a rate limit, and only a refresh that drops
  the session falls back to the app password. `session.py`
  stays until `cli.py`, `tests/test_desktop.py`, `tests/test_oauth.py` and
  `tests/e2e/fake_appview.py` no longer import it.
- Group C, `atproto`: ported to `src/atproto.c`, tested by
  `tests/c/test_atproto.c` against a local fake PLC and PDS. DID and handle
  resolution use libwolfram's `wf_did_resolve_raw_status`,
  `wf_did_resolve_service_by_id` and `wf_handle_resolve`; the reads use
  `wf_xrpc_query_params`. Handle lookups are not tested offline: libwolfram
  resolves handles over DNS and the well-known file, which the fake cannot
  stand in for. `atproto.py` stays until `cli.py`, `daemon.py`, `oauth.py`,
  `post.py`, `search.py`, `session.py`, `sync.py` and the Python tests that
  import it (`tests/fakes.py`, `tests/test_cli.py`, `tests/test_desktop.py`,
  `tests/test_oauth.py`, `tests/test_sync.py`) no longer do.
- Group D, `notify`: ported to `src/notify.c`, tested by
  `tests/c/test_notify.c` (the poll cursor, held and summarised notifications,
  muted types, quiet hours, Do Not Disturb, the notification server on a
  private bus against a fake, and notifications from muted and blocked accounts,
  which is the first slice of #7 (#51), and the muted-word filter of #52, read from
  `app.bsky.actor.getPreferences` with libwolfram's typed parser). The lists load at sign-in (when the
  daemon opens the session) and refresh every 15 minutes on the daemon's timer;
  the `notifications` check loads them too. The GNOME and KDE notification check is
  not yet done: it needs a real notification daemon on screen. `notify.py` stays until
  `cli.py`, `tests/test_cli.py` and `tests/test_desktop.py` no longer import it.
- Group C, `search`: ported to `src/search.c`, tested by `tests/c/test_search.c`
  against a local fake AppView, with the GNOME SearchProvider2 and KRunner
  introspection registered on a private bus. The search call uses
  `wf_xrpc_query_params` with `app.bsky.actor.searchActorsTypeahead`. Only
  queries marked with `@` are sent. The interfaces are not exported by
  `search.c`: the dispatch belongs to the daemon (Group D). `search.py` stays
  until `daemon.py`, `cli.py` and `tests/test_desktop.py` no longer import it.
- Group D, `daemon`: ported to `src/daemon.c`, tested by `tests/c/test_daemon.c`
  (the search gate, the GNOME and KRunner calls, opening links through a recording
  opener, the notification poll, the idle exit and a name already taken, on the
  private bus against a local fake AppView). The C daemon takes a poll callback
  and an open seam, because the notifier comes from `cli.py`, which is not ported.
  `daemon.py` stays until `cli.py` and `tests/test_cli.py` no longer import it.
  The GNOME and KRunner on-screen check needs the C entry point (Group E) and a
  session on each desktop.
- Group D, `sync`: ported to `src/sync.c`, tested by `tests/c/test_sync.c` against a
  local HTTPS fake PDS (a throwaway certificate per run) and a fake AccountsService on
  the private bus. One-way by construction: the module takes the read side of the
  atproto client, and `atproto.h` has no write call. The test checks that every request
  to the PDS is a GET, and that a dry run calls no AccountsService setter. The
  handle check is not covered offline: libwolfram resolves handles over DNS.
  `sync.py` stays until `cli.py` (`post` and `compose`) and `tests/test_sync.py` no
  longer import it.
- Group E, `cli` and `main`: ported to `src/cli.c`, `src/main.c` and the program
  `src/atmosphere-desktop.c`, tested by `tests/c/test_cli.c` and `tests/c/test_main.c`.
  `set`, `unlink`, `login`, `logout`, `open`, `notifications`, `sync` and `status` are
  in C, and so are `compose`, which calls `am_composer_run`, and `post`, which publishes
  through `post.c` (tested by `tests/c/test_cli.c`). No subcommand runs in Python now.
  `cli.py` and the Python launcher (`scripts/atmosphere-desktop-python.in`) stay until the
  rewrite removes them. The systemd units point at the C binary. The GNOME and KDE
  on-screen checks (notifications, search providers) are not done yet: they need
  the C daemon running in a desktop session, which the `daemon` cut-over provides.
- Test coverage before the Python tests go (`docs/c-port-test-map.md`): the
  uncovered transport, TLS, directory, nonce, Bearer, status text and logout cases
  are now C tests (`tests/c/test_atproto.c`, `test_session.c`, `test_oauth.c`,
  `test_cli.c` and the `C cli keyring` test). The six notification poller and
  daemon cases stay deferred: `cli.c` has no test seam for them, and a seam
  larger than a small change is a follow-up. The 13 handle-resolution cases stay
  blocked on the libwolfram DNS seam (Wolfram issue #373).
- Group A, `media`: ported to `src/media.c`, tested by `tests/c/test_media.c`
  (JPEG and PNG metadata removal, dimensions, EXIF orientation, and the
  GdkPixbuf re-encode and shrink, which uses `gdk-pixbuf-2.0`). `media.py` stays
  until `post.py` and `tests/test_desktop.py` no longer import it.
- Group C, `post`: ported to `src/post.c`, tested by `tests/c/test_post.c`
  (facets, limits, and publishing against a local fake PDS; mention handles are
  resolved through `am_atproto_resolve_handle`, and the publish tests use no
  mention, since that lookup goes to DNS). `post.py` stays until `composer.py`,
  `cli.py` and `tests/test_desktop.py` no longer import it. The post window
  (`composer.py`) is ported to `src/composer.c` (Group E); see there.
  The 300-grapheme limit uses libwolfram's `wf_richtext_grapheme_clusters`,
  which needs the pin at `049d503` (Wolfram main after #374).
- Group E, `composer`: ported to `src/composer.c` (the GTK 4 post window),
  tested by `tests/c/test_composer.c`. The tests cover the text state (typed
  text and text from shared files), the split of shared files, the grapheme
  count shown to the user, the four-image cap and when Post is enabled. They
  run headless; the window is not opened in the tests. GTK 4 is optional in the
  build: without it `am_composer_run` reports `AM_ERROR_UNAVAILABLE`. Publishing
  happens only on the Post button, on a worker thread. One intentional
  difference: Post stays disabled while a post is in flight, so editing the text
  during a post cannot start a second one (Python re-enabled it on every edit).
  `composer.py` stays until `tests/test_desktop.py` (`split_files`) no longer imports
  it. `cli.py`'s `cmd_compose` is no longer reached: `cli.c` runs `compose`. The GNOME and KDE on-screen checks and
  screenshots are not done: they need a GNOME VM and `atsync-kde`, which were not
  reachable from this session.
- Group A, `wolfram`: no port. The C code links libwolfram directly, and
  `src/wolfram.c` has no caller. `tests/c/test_wolfram.c` checks the identifier
  checks that the C code takes from libwolfram (`wf_syntax_*`: DID, handle, NSID,
  record key and at:// URI). The Python binding's PKCE, DPoP, server and client
  metadata checks are in `tests/c/test_oauth.c`, which calls libwolfram directly,
  and the space URI forms are in `tests/c/test_wolfram.c`. Going with the deletion
  of `wolfram.py`: the ctypes wrappers, the absence probe (`available`,
  `unavailable_reason`) and `tests/test_wolfram.py`.
- Test map: `docs/c-port-test-map.md` maps every Python test in `tests/test_*.py`
  to its C test or to the Python deletion. No rows are deferred: the DNS seam,
  the `cli.c` poller and daemon wiring, and the raw-socket and TLS fakes all have
  C tests now.
- Group B, `xrpc`: `am_xrpc_error_fields` is not ported, because nothing in C
  calls it. `src/atproto.c` reads the error envelope with libwolfram's
  `wf_xrpc_error`, and `tests/c/test_xrpc.c` pins that model at the pinned SHA.
  Going with the deletion of `xrpc.py`: its `_error_fields` and the Python
  Transport tests in `tests/test_atproto.py`.
- Tests for the handle path: `tests/c/test_cli.c` covers a resolved handle
  (`/cli/handle/is-resolved-when-possible`), an offline lookup
  (`/cli/handle/lookup-offline-is-temporary`), a handle that resolves to nothing
  (`/cli/handle/unresolvable-lookup-fails`) and the empty/default resolver setting
  (`/cli/handle/empty-resolver-disables-fallback`). `tests/c/test_atproto.c` covers
  the `Resolution`, `Options` and `ErrorClasses` handle cases under
  `/atproto/handle/*`, and `tests/c/test_sync.c` covers the renamed handle label as
  `/sync/renamed-handle-is-only-a-label`. All 13 handle cases from #85 are covered
  through libwolfram's DNS TXT resolver seam and `wf_xrpc_set_handler` on the app's
  transport, with no real DNS or HTTP; see `docs/c-port-test-map.md`.
- Every other module: not started.

## Landing and testing

Each group is tested before the rewrite merges: the GLib tests under
`tests/c/`, the Python behaviour tests ported from `tests/*.py`, and the
end-to-end runs. The end-to-end runs use the Ubuntu and Fedora VMs, with OAuth
and app-password sign-in, following `tests/e2e/README.md`. UI modules are
checked on GNOME and KDE with screenshots in the PR that merges the rewrite.

## Decisions

- Meson rather than a hand-written Makefile for the C build (GNOME projects use
  it, and pkg-config discovers libwolfram).
- GTK 4 stays for the post window. Its C API is what the Python version uses.
- No new protocol code outside libwolfram, as before.

## Risks

- The scope is large: about 4,100 lines of app code, 2,400 of tests, and the
  packaging. Because `main` only moves once the whole rewrite is done, the
  interfaces must be right before the groups start; changing a header later
  touches every group that uses it.
- Desktop behaviour (AccountsService, the notification and search interfaces)
  is tested only on the VMs, so VM runs gate the rewrite's merge.
- Python's `http.server` in the OAuth and test fakes has no direct C
  equivalent. The C tests use a small fake built on GSocketService.
