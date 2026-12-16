# Removing Python: plan

atmosphere-desktop will be written in C and C++ only, on the libraries the
desktop already ships: GLib and GIO for D-Bus, processes, files and the main
loop; GTK 4 for the post window; libsecret for the keyring; and libwolfram for
every protocol operation. This page is the plan. It is not finished work.

## Ground rules

- Each PR ports one module: its C replacement, its tests ported from the Python
  tests, and the deletion of the Python file. `main` works at every step.
- Python stays until the last module is ported. The last PR deletes
  `atmosphere_desktop/`, `tests/*.py`, the launcher's Python entry point and
  every Python-only build or CI step.
- C is the default. C++ is allowed where a C++ library is clearly better for
  the job, and it has to be a distribution package.
- No bundled or vendored code. Dependencies come from pkg-config.
- Parity: a ported module keeps the Python version's observable behaviour, and
  each behaviour its tests pin has a C test. Known intentional differences are
  listed in the PR, not left silent.

## Build

Meson with pkg-config for the C tree, with `make check` kept as the entry point
that AGENTS.md requires. The Makefile calls Meson and runs the test suite. The
Nix flake and the CI workflow are updated in the PR that deletes the last
Python.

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
| `post.py` | 161 | `post.c`: text, facets and the 300-grapheme check | libwolfram (grapheme count from Wolfram #369) |
| `media.py` | 185 | `media.c`: image checks and resizing | GdkPixbuf |
| `composer.py` | 139 | `composer.c`: the post window | GTK 4 |
| `cli.py` | 441 | `cli.c`: subcommands | GOptionContext |
| `__main__.py`, `__init__.py` | 8 | `main.c` | none |

The C line counts will differ. The test suite is ported with the modules, and
the shell end-to-end scripts in `tests/e2e/` stay as they are.

## Order

1. This plan, and the AGENTS.md change that replaces the Python rules.
2. Build skeleton: Meson, `make check`, one ported test, CI on the C build.
3. `links`, `keyring`, `accounts`: the parts with no network.
4. `wolfram` and `xrpc`: the C side uses libwolfram directly.
5. `session`, `oauth` and `atproto`.
6. `notify`, `search` and `daemon`.
7. `post`, `media` and `composer`.
8. `cli`, the launcher and the systemd units.
9. Delete the last Python, and update the flake, CI, README and CHANGELOG.

Each step is tested in the Ubuntu and Fedora VMs, with OAuth and app-password
sign-in, following `tests/e2e/README.md`. UI modules are checked on GNOME and
KDE with screenshots in the PR.

## Decisions

- Meson rather than a hand-written Makefile for the C build (GNOME projects use
  it, and pkg-config discovers libwolfram).
- GTK 4 stays for the post window. Its C API is what the Python version uses.
- No new protocol code outside libwolfram, as before.

## Risks

- The scope is large: about 4,100 lines of app code, 2,400 of tests, and the
  packaging. Each step must stay shippable, which is why the order matters.
- Desktop behaviour (AccountsService, the notification and search interfaces)
  is tested only on the VMs, so VM runs gate each step.
- Python's `http.server` in the OAuth and test fakes has no direct C
  equivalent. The C tests use a small fake built on GSocketService.
