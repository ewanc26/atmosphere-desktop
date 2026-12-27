# atmosphere-desktop, in C (docs/c-rewrite-plan.md). The version is set here only; src/version.h.in
# takes it from meson.project_version().
project('atmosphere-desktop', 'c',
  version: '0.1.0',
  meson_version: '>= 1.1',
  default_options: ['c_std=c11', 'warning_level=3'])

# Translations: po/ holds the template, the LINGUAS list and one .po per language.
# The message catalogues are installed under the localedir (per prefix, usually share/locale).
add_project_arguments('-DGETTEXT_PACKAGE="' + meson.project_name() + '"', language: 'c')
add_project_arguments('-DAM_LOCALEDIR="' + get_option('prefix') / get_option('localedir') + '"', language: 'c')
subdir('po')

glib_dep = dependency('glib-2.0', version: '>= 2.74')
gio_dep = dependency('gio-2.0', version: '>= 2.74')
# libwolfram is a hard requirement, so the build refuses to run without it.
wolfram_dep = dependency('wolfram', version: '>= 0.59.0')
# keyring.c: the Secret Service, and the JSON form the secret is stored in.
libsecret_dep = dependency('libsecret-1', version: '>= 0.18')
json_glib_dep = dependency('json-glib-1.0', version: '>= 1.6')
# media.c: re-encoding and shrinking images for a post.
gdk_pixbuf_dep = dependency('gdk-pixbuf-2.0', version: '>= 2.36')
# composer.c: the post window. Optional: without GTK 4 the build still works and the window reports that it
# is unavailable (am_composer_run). The logic in composer.c is GTK-free and is tested either way.
gtk4_dep = dependency('gtk4', version: '>= 4.6', required: false)
core_deps = [glib_dep, gio_dep, wolfram_dep, libsecret_dep, json_glib_dep, gdk_pixbuf_dep]
if gtk4_dep.found()
  core_deps += gtk4_dep
  add_project_arguments('-DAM_HAVE_GTK4', language: 'c')
endif

version_h = configure_file(
  input: 'src/version.h.in',
  output: 'version.h',
  configuration: configuration_data({'VERSION': meson.project_version()}))

src_inc = include_directories('src')

# Each module has a header and a source in src/, with its own tests below.

am_core = static_library('am_core',
  files(
    'src/version.c',
    'src/am-error.c', 'src/am-error.h',
    'src/wolfram.c', 'src/wolfram.h',
    'src/xrpc.c', 'src/xrpc.h',
    'src/links.c', 'src/links.h',
    'src/keyring.c', 'src/keyring.h',
    'src/accounts.c', 'src/accounts.h',
    'src/search.c', 'src/search.h',
    'src/notify.c', 'src/notify.h',
    'src/plugin.c', 'src/plugin.h',
    'src/daemon.c', 'src/daemon.h',
    'src/sync.c', 'src/sync.h',
    'src/session.c', 'src/session.h',
    'src/oauth.c', 'src/oauth.h',
    'src/atproto.c', 'src/atproto.h',
    'src/post.c', 'src/post.h',
    'src/document.c', 'src/document.h',
    'src/draft.c', 'src/draft.h',
    'src/queue.c', 'src/queue.h',
    'src/media.c', 'src/media.h',
    'src/composer.c', 'src/composer.h',
    'src/cli.c', 'src/cli.h', 'src/cli-internal.h',
    'src/main.c', 'src/main.h',
  ),
  version_h,
  include_directories: src_inc,
  dependencies: core_deps)

test_version = executable('test_version', 'tests/c/test_version.c',
  link_with: am_core,
  include_directories: src_inc,
  dependencies: [glib_dep])
test('C version matches meson.build', test_version,
  args: [meson.project_version()])

test_links = executable('test_links', 'tests/c/test_links.c',
  link_with: am_core,
  include_directories: src_inc,
  dependencies: [glib_dep, gio_dep, wolfram_dep])
test('C links', test_links)

# A standard.site document record: its fields and the refusals. No network.
test_document = executable('test_document', 'tests/c/test_document.c',
  link_with: am_core,
  include_directories: src_inc,
  dependencies: [glib_dep, gio_dep, wolfram_dep])
test('C document', test_document)

# The local draft store (draft.c): a scratch state directory per case, no network.
test_draft = executable('test_draft', 'tests/c/test_draft.c',
  link_with: am_core,
  include_directories: src_inc,
  dependencies: [glib_dep, gio_dep, json_glib_dep])
test('C draft', test_draft, timeout: 120)

# The offline posting queue (queue.c): an injected send, so no network, and scratch state directories.
test_queue = executable('test_queue', 'tests/c/test_queue.c',
  link_with: am_core,
  include_directories: src_inc,
  dependencies: [glib_dep, gio_dep, json_glib_dep])
test('C queue', test_queue, timeout: 120)

# The Secret Service cases run on a private bus with a throwaway keyring: see
# tests/c/private-bus.sh. They are never run against the login keyring.
test_keyring = executable('test_keyring', 'tests/c/test_keyring.c',
  link_with: am_core,
  include_directories: src_inc,
  dependencies: [glib_dep, libsecret_dep])
test('C keyring', find_program('tests/c/private-bus.sh'),
  args: ['--keyring', test_keyring],
  depends: [test_keyring],
  timeout: 120)

# AccountsService is served by a fake on the private bus (tests/c/private-bus.sh),
# never the host's system bus or a real account. The fake is shared with test_sync.
am_fake_accounts = static_library('am_fake_accounts', 'tests/c/am-fake-accounts.c',
  include_directories: src_inc,
  dependencies: [glib_dep, gio_dep])

test_accounts = executable('test_accounts', 'tests/c/test_accounts.c',
  link_with: [am_core, am_fake_accounts],
  include_directories: src_inc,
  dependencies: [glib_dep, gio_dep])
test('C accounts', find_program('tests/c/private-bus.sh'),
  args: [test_accounts],
  depends: [test_accounts],
  timeout: 120)

# The HTTP fake the OAuth and session tests call (never a real PDS).
am_fake_server = static_library('am_fake_server', 'tests/c/am-fake-server.c',
  include_directories: src_inc,
  dependencies: [glib_dep, gio_dep])

# The sync cases run against a local HTTPS fake PDS (a throwaway certificate, made with
# openssl) and the private-bus AccountsService fake. Never a real PDS or account.
test_sync = executable('test_sync', 'tests/c/test_sync.c',
  link_with: [am_core, am_fake_server, am_fake_accounts],
  include_directories: src_inc,
  dependencies: [glib_dep, gio_dep, wolfram_dep, json_glib_dep, gdk_pixbuf_dep])
test('C sync', find_program('tests/c/private-bus.sh'),
  args: [test_sync],
  depends: [test_sync],
  timeout: 300)

test_oauth = executable('test_oauth', 'tests/c/test_oauth.c',
  link_with: [am_core, am_fake_server],
  include_directories: src_inc,
  dependencies: [glib_dep, gio_dep, wolfram_dep, libsecret_dep, json_glib_dep])
# The server metadata case parses the authorisation server metadata fixture kept for C (tests/c/fixtures).
test('C oauth', test_oauth,
  args: [meson.project_source_root() / 'tests' / 'c' / 'fixtures' / 'oauth-authorization-server.json'],
  timeout: 120)

test_session = executable('test_session', 'tests/c/test_session.c',
  link_with: [am_core, am_fake_server],
  include_directories: src_inc,
  dependencies: [glib_dep, gio_dep, wolfram_dep, libsecret_dep, json_glib_dep])
test('C session', test_session, timeout: 120)

# The atproto cases run against a local fake PLC and PDS (never a real one); handle
# lookups use libwolfram's DNS TXT resolver and XRPC transport handler seams.
test_atproto = executable('test_atproto', 'tests/c/test_atproto.c',
  link_with: [am_core, am_fake_server],
  include_directories: src_inc,
  dependencies: [glib_dep, gio_dep, wolfram_dep, json_glib_dep])
test('C atproto', test_atproto, timeout: 120)
# Notifications: the freedesktop server is a fake on the private bus, and the AppView
# is a local fake (tests/c/private-bus.sh sets the bus up; the D-Bus cases skip without it).
test_notify = executable('test_notify', 'tests/c/test_notify.c',
  link_with: [am_core, am_fake_server],
  include_directories: src_inc,
  dependencies: [glib_dep, gio_dep, wolfram_dep, libsecret_dep, json_glib_dep])
test('C notify', find_program('tests/c/private-bus.sh'),
  args: [test_notify],
  depends: [test_notify],
  timeout: 180)

# The search cases run against a local fake AppView (never the public one). The D-Bus
# cases register the GNOME and KRunner interfaces on the private bus.
test_search = executable('test_search', 'tests/c/test_search.c',
  link_with: [am_core, am_fake_server],
  include_directories: src_inc,
  dependencies: [glib_dep, gio_dep, wolfram_dep, json_glib_dep])
# The GIO leak in the D-Bus gate case is suppressed here only, and only under sanitisers
# (LSAN_OPTIONS is ignored otherwise). See tests/c/lsan.supp.
test('C search', find_program('tests/c/private-bus.sh'),
  args: [test_search],
  depends: [test_search],
  env: {'LSAN_OPTIONS': 'suppressions=' + meson.current_source_dir() / 'tests/c/lsan.supp'},
  timeout: 120)

# The daemon cases run on the private bus, with the search provider and KRunner
# interfaces, a local fake AppView and a recording opener in place of a browser.
test_daemon = executable('test_daemon', 'tests/c/test_daemon.c',
  link_with: [am_core, am_fake_server],
  include_directories: src_inc,
  dependencies: [glib_dep, gio_dep, wolfram_dep, libsecret_dep, json_glib_dep])
test('C daemon', find_program('tests/c/private-bus.sh'),
  args: [test_daemon],
  depends: [test_daemon],
  timeout: 180)

# post.c and the post tests use a local fake PDS for publishing (never a real one). Mention
# resolution is a callback in the tests: handle lookups go to DNS.
test_post = executable('test_post', 'tests/c/test_post.c',
  link_with: [am_core, am_fake_server],
  include_directories: src_inc,
  dependencies: [glib_dep, gio_dep, wolfram_dep, libsecret_dep, json_glib_dep, gdk_pixbuf_dep])
test('C post', test_post, timeout: 120)

test_media = executable('test_media', 'tests/c/test_media.c',
  link_with: am_core,
  include_directories: src_inc,
  dependencies: [glib_dep, gdk_pixbuf_dep])
test('C media', test_media, timeout: 120)

# composer.c: the text state, the split of shared files, the grapheme count, the image cap and when Post is
# enabled. These run headless. The window itself is not opened by the tests (no display in CI); it is
# built only when GTK 4 is found, and the tests link it when it is.
composer_deps = [glib_dep, gio_dep, wolfram_dep, libsecret_dep, json_glib_dep, gdk_pixbuf_dep]
if gtk4_dep.found()
  composer_deps += gtk4_dep
endif
test_composer = executable('test_composer', 'tests/c/test_composer.c',
  link_with: am_core,
  include_directories: src_inc,
  dependencies: composer_deps)
test('C composer', test_composer, timeout: 120)

# wolfram and xrpc: the identifier checks and the XRPC error envelope are libwolfram's, so these
# link it (test_wolfram.c and test_xrpc.c). The stubs in src/wolfram.c and src/xrpc.c have no caller.
test_wolfram = executable('test_wolfram', 'tests/c/test_wolfram.c',
  link_with: am_core,
  include_directories: src_inc,
  dependencies: [glib_dep, wolfram_dep])
test('C wolfram', test_wolfram)

test_xrpc = executable('test_xrpc', 'tests/c/test_xrpc.c',
  link_with: am_core,
  include_directories: src_inc,
  dependencies: [glib_dep, wolfram_dep])
test('C xrpc', test_xrpc)

# cli and main: the subcommands run against the local config and the libwolfram
# syntax checks only. They link composer_deps because cli.c calls the post window (compose). No test signs in, sends a post or reaches the network: the
# commands that would are not run by the tests (see the VM notes in the PR).
test_cli = executable('test_cli', 'tests/c/test_cli.c',
  link_with: [am_core, am_fake_server],
  include_directories: src_inc,
  dependencies: composer_deps)
test('C cli', test_cli, timeout: 120)
# The logout case needs a Secret Service keyring: it runs on the private bus with a
# throwaway gnome-keyring (tests/c/private-bus.sh --keyring), and is skipped without it.
test('C cli keyring', find_program('tests/c/private-bus.sh'),
  args: ['--keyring', test_cli, '-p', '/cli/keyring'],
  depends: [test_cli],
  timeout: 120)

test_main = executable('test_main', 'tests/c/test_main.c',
  link_with: am_core,
  include_directories: src_inc,
  dependencies: composer_deps)
test('C main', test_main, timeout: 120)

# Plugins (docs/plugins.md): the loader and protocol host run against the example plugin,
# which is built only here, as a dependency of the test, never by a plain build.
example_word_filter = executable('word-filter', 'examples/plugins/word-filter/word-filter.c',
  dependencies: [glib_dep, json_glib_dep],
  build_by_default: false)
test_plugin = executable('test_plugin', 'tests/c/test_plugin.c',
  link_with: am_core,
  include_directories: src_inc,
  dependencies: [glib_dep, gio_dep, json_glib_dep, wolfram_dep])
test('C plugin', test_plugin,
  args: [example_word_filter.full_path(),
         meson.project_source_root() / 'examples' / 'plugins' / 'word-filter' / 'word-filter.json'],
  depends: [example_word_filter],
  timeout: 120)

# The plugin subcommands (plugin list, enable, disable): run in a scratch HOME and XDG data
# directory, with a marker plugin that must never run.
test_plugin_cli = executable('test_plugin_cli', 'tests/c/test_plugin_cli.c',
  link_with: [am_core, am_fake_server],
  include_directories: src_inc,
  dependencies: composer_deps)
test('C plugin cli', test_plugin_cli, timeout: 120)

# The po/ checks: every .po must compile with msgfmt --check, and po/atmosphere-desktop.pot must match
# what `meson compile atmosphere-desktop-pot` extracts (its POT-Creation-Date line aside).
msgfmt_prog = find_program('msgfmt')
test('po files compile', find_program('tests/po/check-po.sh'),
  args: [meson.project_source_root(), msgfmt_prog.full_path()],
  timeout: 60)
test('pot up to date', find_program('tests/po/check-pot.sh'),
  args: [meson.project_source_root(), meson.project_build_root(), find_program('meson').full_path()],
  timeout: 300)

# The program. install_rpath is the RUNPATH that the copy in BINDIR keeps: make install
# copies the binary and does not relink it, so units and desktop actions (which do not
# inherit LD_LIBRARY_PATH) find libwolfram from pkg-config's libdir.
executable('atmosphere-desktop', 'src/atmosphere-desktop.c',
  link_with: am_core,
  include_directories: src_inc,
  dependencies: composer_deps,
  install_rpath: wolfram_dep.get_variable(pkgconfig: 'libdir'))
