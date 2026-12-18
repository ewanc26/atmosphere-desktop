# Changelog

All notable changes to atmosphere-desktop are documented here. The version
is in `meson.build` and printed by
`atmosphere-desktop --version`.

## Unreleased

### Added

- Composer autosave, restore and queue controls (#18, slice 3). The post window saves its unsent text as a local draft every ten seconds while it changes, and when it closes; an empty window removes the saved draft, and a sent post's draft is removed. When the window opens with no text, the newest unsent draft is restored, with a Discard draft button. The window shows the number of queued posts and a Send queued posts button that runs the same explicit flush as `queue flush`; nothing sends automatically. Saving is local only. The restore choice and the waiting count are in `src/draft.c` and `src/queue.c`, with tests in `tests/c/test_draft.c` and `tests/c/test_queue.c`; the window itself needs a display and is not covered by the tests. See the README's Post window section.
- Offline posting queue with explicit flush (#18, slice 2). A text-only `post` that fails for network reasons is saved to the queue and exits 75. `queue list`, `queue flush` and `queue discard ID` manage it, and `queue flush` is the only path that sends a queued post. Temporary failures retry with exponential back-off, an authentication failure stops the run without retrying, and a rejected post is marked failed and never resent. Each post is sent under a stored idempotency key, used as the record key. Files are 0600 in a 0700 `queue/` directory. Code is in `src/queue.c`, tests in `tests/c/test_queue.c`. See the README's Offline queue section.
- Local draft store and `drafts` command (#18, slice 1): `atmosphere-desktop drafts save`, `drafts list`, `drafts show ID` and `drafts discard ID` keep text on this machine, one 0600 JSON file per draft in a 0700 `drafts/` directory under the state directory, replaced atomically. Nothing is sent to the network. Files readable by others, and symbolic links, are refused. The offline queue and composer autosave follow in later slices. See the README's Drafts section. Code is in `src/draft.c`, tests in `tests/c/test_draft.c`.
- Internationalisation with gettext, first slice (#17). The post window and the notification texts are wrapped in `_()` and extracted to `po/atmosphere-desktop.pot`, with Scottish Gaelic (`gd`) as the first, partial translation in `po/gd.po`. Plural forms use `ngettext`. `make check` now compiles every `.po` file with `msgfmt --check` and fails if the template is out of date. CLI output and the daemon are not translated yet; they follow in a later pull request. See the README's Translations section.
- Internationalisation of the command-line output (#17, second slice). The messages, prompts and help text that `atmosphere-desktop` prints for people are wrapped in `_()` in `src/cli.c`, with counts and choices as whole sentences rather than joined fragments, and `po/gd.po` is updated; the translations are partial and the uncertain ones are marked fuzzy. Command names, option names, JSON and usage syntax stay in English. The daemon has no further user-facing text beyond the notifications already translated.
- Starter-pack search in desktop search (#14, phase 2). Type `%` and a query in GNOME's Activities search or KRunner to list up to ten starter packs from `app.bsky.unspecced.searchStarterPacksSkeleton` on the search host (`AM_SEARCH_DEFAULT_URL`), hydrated with `app.bsky.graph.getStarterPacks` (at most 25 URIs a request). Each pack is titled with its name and subtitled with its creator's handle, and opens at its web address. Only the query after the `%` is sent; an unprefixed query is still sent nowhere. There is no new cache. Tests are in `tests/c/test_search.c`.
- Hashtag search in desktop search (#14, phase 1). Type `#` and a single tag in GNOME's Activities search or KRunner to list public posts for that hashtag from `app.bsky.feed.searchPosts` on the search host (`AM_SEARCH_DEFAULT_URL`). Each post opens at its web address. Only the tag is sent, as `#tag`; an unprefixed query, and a query with a space in the tag, is still sent nowhere. `@` stays on the account typeahead. Tests are in `tests/c/test_search.c`.
- Publish a standard.site document record, metadata only (#9): `atmosphere-desktop publish-document --title T --site URI [--path P]` shows the metadata, and writes the record only with `--confirm`. No body text is uploaded: the lexicon has no body field libwolfram defines.
- File-manager "Publish to standard.site" action (#9): a KDE service menu entry on Markdown and text files runs `atmosphere-desktop publish-file FILE` in a terminal. It takes the title from the first Markdown heading outside a code block, or else the file name without its extension (a blank title is refused), and prepares the metadata-only record. Nothing is written without `--confirm`, the body is never sent, and a symbolic link or a file over 1 MiB is refused. The title logic is `am_document_title_for_file` in `src/document.c`, tested in `tests/c/test_document.c`. Nautilus and Nemo entries are not added yet. See the README's feature table and CLI sections.
- standard.site documents open at their canonical web address (#9): an `at://` link to a `site.standard.document`, from the desktop or `atmosphere-desktop open`, reads its site or publication address and opens that. If the record or its author cannot be resolved, the record viewer opens as before.
- Labeler header on notification queries (#53). The notification query sends `atproto-accept-labelers` with the labelers you subscribe to, so the server applies their labels. App-password sessions only: an OAuth session keeps its own client, without the header.
- Label moderation for notifications (#7). A notification whose author carries a label that your moderation preferences hide, blur or warn is not shown, so no warned text reaches the desktop or the lock screen. The preferences and labeler definitions are loaded through libwolfram (`wf_agent_moderate_init_opts`) once per poll, from an app-password session, with `wf_agent_restore`, which refreshes only when the access token is refused. If the preferences cannot be read, an author with labels is left out and an unlabelled author still shows. OAuth sessions have no libwolfram token data, so label moderation is off for them. Labels from labelers you have not subscribed to are ignored, as libwolfram decides. Not yet: the last-known preferences kept for offline use (part of #7).
- Plugin list, enable and disable (#89). `atmosphere-desktop plugin list` shows
  each plugin in the plugins directory with its manifest name, protocol, hooks
  and whether it is enabled, or why the loader would refuse it. It reads the
  manifests only and never runs a plugin. `plugin enable NAME` and
  `plugin disable NAME` edit the `"plugins"` list in the config. Names only: a
  name with a `/` or a `..` is refused, and enable refuses a name that is not in
  the plugins directory. The config is replaced by a rename of a temporary file.
  A change applies after the daemon restarts. There is no install command:
  installing a plugin is still a manual copy. Tests are in
  `tests/c/test_plugin_cli.c`. See `docs/plugins.md`.
- Plugins (#89, the loader and protocol 1). A plugin is an executable in
  `$XDG_DATA_HOME/atmosphere-desktop/plugins` with a `NAME.json` manifest,
  enabled by name with `"plugins"` in the config. It runs as a separate process
  with an empty environment, so it never sees credentials, tokens, DIDs or the
  session, and it has no network of its own. Protocol 1 has one hook: a
  notification decision (`kind`, `author` handle and `text` in; `keep` or `drop`
  out). A plugin can only drop a notification, and the check runs after the
  mute, block and muted-word checks. The loader refuses a missing manifest, an
  unknown protocol, a symlink out of the directory, a file that is not
  executable, and a group- or world-writable file. A plugin that times out
  (2 seconds), crashes, exits non-zero or replies badly is disabled for the
  session and the notification is kept. The example plugin in
  `examples/plugins/word-filter` is built only for the tests. Tests are in
  `tests/c/test_plugin.c` and `/notify/poll/plugin-drop-not-shown`. See
  `docs/plugins.md`.
- Plugin search and post hooks (#89, protocol 1 still). A plugin that lists
  `search` in its manifest can add result rows to a desktop search. It is asked
  only for a query typed with `@`, with the text after the `@`; its rows come
  after the built-in ones, and a row whose `at://` URI does not parse
  (`wf_syntax_aturi_parse`) is dropped. A plugin that lists `post` is told of
  each published post (kind, text and `at://` URI) after it is published. The
  hook is read-only: the reply only sets `ok` or `error`, and cannot change or
  cancel the post. The post's URI carries the account's DID, so a plugin that
  lists `post` learns that DID; no other credential or key is sent. A timeout,
  crash or bad reply disables the plugin for the session, as for notifications.
  Tests are in `tests/c/test_plugin.c` and `/daemon/bus-plugin-rows`.

- Muted and blocked accounts (#51). The daemon loads the mute and block lists
  when it opens your session, and refreshes them every 15 minutes on a timer
  (`AM_NOTIFY_ACCOUNTS_REFRESH_SECONDS`). A failed refresh keeps the last good
  lists and the session. Switching to another account clears the lists first.
  The `notifications` check filters with the lists too. Tests are in
  `tests/c/test_notify.c` (sign-in load, reset) and `tests/c/test_daemon.c`
  (the refresh timer, a failing refresh, and no overlap with a poll).

- Muted words filter notifications (#52). The daemon reads your muted words
  from `app.bsky.actor.getPreferences` (through the AppView, with libwolfram's
  `wf_actor_parse_preferences` and `wf_muted_list_from_prefs`) at the same
  times as the mute and block lists, and every 15 minutes. A mention, reply or
  quote whose text matches a muted word is never shown or held. Matching is
  case-insensitive; a single word matches whole words only, ignoring
  punctuation at its ends, and a phrase or a word with punctuation matches as a
  substring. Words with `exclude-following` do not apply to accounts you
  follow. Hashtag (`tag`) words are not matched on notifications yet. A poll
  waits, as it does for the lists, until the preferences have loaded once.
  Tests are in `tests/c/test_notify.c` (`/notify/muted-words/*`).

- `compose` is in C. `src/cli.c` opens the linked account's session, then runs
  the post window (`am_composer_run`) with the files and the `--text` option, as
  the Python command did. The session opens before the window, so with no linked
  account `compose` exits with status 77 and shows nothing. Posting still happens
  only on the Post button. After a post, the window shows the web address of the
  at:// URI, or the URI itself when it has no web address (Python raised an error
  there). Tests are in `tests/c/test_cli.c`.

- `post` is in C (`src/cli.c`, publishing through `src/post.c`). It publishes one
  post from the text argument or from standard input (`-`), with `-i`/`--image`
  (up to four), `-a`/`--alt` in order and `--lang`, and prints the web address.
  It refuses more `--alt` than `--image` (64), an unreadable image (66), extra
  arguments and unknown options such as `--password` (2), and text over 300
  graphemes or not UTF-8 (65). No password is read from the command line, and
  nothing is sent until the command runs. Known differences: the message for an
  unreadable image comes from GLib, and text that is not UTF-8 is refused with
  exit 65 (Python stopped with a traceback). Tests are in `tests/c/test_cli.c`: the
  routing (no account is 77, and nothing is run in Python), the no-account path
  and the bad-argument paths. A live post is not run by the tests. No subcommand
  runs in Python now.

- `sync` and `status` are ported to C (`src/sync.c`, `src/cli.c`). `sync` is
  one-way: it reads the linked account's profile by DID and sets the local real
  name and picture (AccountsService, and `~/.face`). It never writes to the
  profile record, never pushes local changes back and never writes to the account.
  `sync -n` lists what would change without writing, and `sync -f` rewrites even
  when nothing differs. `status` prints the config path, the linked DID and the
  last synced handle, display name and avatar CID. Known differences: the state
  file uses GLib's JSON indentation (`"key" : value`) and writes non-ASCII text
  unescaped; the state keeps only string and null values; GdkPixbuf is a hard
  dependency, so an avatar is always decoded and converted, never checked by its
  header alone. Tests are in `tests/c/test_sync.c` (a local HTTPS fake PDS and a
  fake AccountsService on the private bus) and `tests/c/test_cli.c`.
- The post window is ported to C (`src/composer.c`, GTK 4 when the build finds
  it). Text, hashtags, up to four images with alt text and the 300-grapheme
  count are as before, and Post is still the only way a post is sent. Post stays
  disabled while a post is in flight, so editing the text cannot start a second
  one. Without GTK 4 in the build, the window reports that it is unavailable.
  The `compose` command opens it.
- The background service is ported to C (`src/daemon.c`): the GNOME search
  provider and KRunner on the session bus, run on a GMainLoop. Searches send
  only queries marked with `@`, and they run one at a time on a worker thread.
  Notification polls keep the Python retry delays (doubling to 30 minutes after
  a temporary error). The daemon reads and notifies only. The Python daemon
  still runs until the C CLI replaces it, so nothing a user runs has changed.
- The `atmosphere-desktop` command is now the C program (`src/cli.c`, `src/main.c`,
  `src/atmosphere-desktop.c`). `set`, `unlink`, `login`, `logout`, `open` and
  `notifications` are in C, with their own config reader and writer, which keeps the
  file's keys sorted. A subcommand that is not in C is handed to
  `lib/atmosphere-desktop/atmosphere-desktop-python` with the original arguments;
  none is now, since `compose` and `post` are in C. The systemd units, the D-Bus
  service and the file-manager actions run the C binary. `login` takes the app password from a prompt
  with echo off, or from `--password-stdin`; no password is read from the command
  line. Known differences: the config file uses GLib's JSON indentation (`"key" : value`)
  and writes non-ASCII text unescaped; `open` uses the default record viewer, since
  the C links module does not yet take the configured one; a missing libwolfram is
  a link error at build time, not a runtime message. Tests are in `tests/c/test_cli.c`
  and `tests/c/test_main.c`.

- The `post` and `media` modules are ported to C (`src/post.c` and
  `src/media.c`), tested by `tests/c/test_post.c` and `tests/c/test_media.c`.
  Post text, facets, the limits and publishing keep the Python behaviour. The
  300-grapheme limit counts grapheme clusters with libwolfram's
  `wf_richtext_grapheme_clusters`, which needs the libwolfram pin to move to
  `495d534`. Image metadata removal is in C, and resizing and re-encoding use
  GdkPixbuf. The post window is not ported yet, so nothing a user runs has
  changed.

- Notifications from muted and blocked accounts are dropped before they are
  shown or held, in the C `notify` module (`src/notify.c`, issue #51). Likes,
  reposts, replies, mentions, quotes and follows are covered, and the cursor
  still moves past them. The mute and block lists come from
  `app.bsky.graph.getMutes` and `getBlocks` through the AppView, read page by
  page at the first poll and refreshed every 15 minutes; if they have never
  loaded, nothing is shown. The decision is libwolfram's
  `wf_mod_decide_notification`. The running Python CLI does not filter yet:
  that changes when the C daemon replaces it.

- `at:space/` links, which address a record in an AT Protocol Space, are
  parsed by libwolfram's `wf_space_uri_parse`. `open` recognises and checks
  them, then refuses with a message, since the app has no web address for
  space records yet. Spaces are beta upstream, so the form may change.
- The start of the move from Python to C (`docs/c-rewrite-plan.md`): a Meson
  build (`meson.build`) that links libwolfram through pkg-config, and a first
  test that checks the C version against the Python package's `__version__`.
  `make check` runs it with the Python tests. Nothing a user runs has changed.
- The `links` module is ported to C (`src/links.c`): `at://` and `at:space/`
  parsing through libwolfram, web URLs, and opening https links with GAppInfo.
  Its tests are in `tests/c/test_links.c`. Nothing a user runs has changed.
- The `oauth` module is ported to C (`src/oauth.c`): OAuth sign-in through
  libwolfram's `wf_oauth_*` calls, with a loopback redirect listener on
  127.0.0.1 and DPoP-bound XRPC calls through `wf_auth_client`. Its tests are in
  `tests/c/test_oauth.c`, against a local fake PDS. Nothing a user runs has
  changed.
- The `session` module is ported to C (`src/session.c`): app-password sign-in
  and XRPC calls on libwolfram's sessions, with renewal, and the choice
  between the app-password and OAuth sessions. Its tests are in
  `tests/c/test_session.c`. A two-factor prompt at sign-in is reported as a
  sign-in refusal, and a rate limit or server error is reported as a network
  problem without sending the password again. Nothing else a user runs has
  changed.
- The `atproto` module is ported to C (`src/atproto.c`): DID and handle
  resolution, and the profile and avatar reads, through libwolfram. A lasting
  failure and a temporary one are reported as before. Its tests are in
  `tests/c/test_atproto.c`, against a local fake PLC and PDS. Nothing a user
  runs has changed.
- The `search` module is ported to C (`src/search.c`): the `@` query rule,
  account search through libwolfram's `app.bsky.actor.searchActorsTypeahead`
  call, and the GNOME SearchProvider2 and KRunner introspection. Only queries
  marked with `@` are sent, and a query is counted in characters, so a
  two-byte character is too short. Its tests are in `tests/c/test_search.c`,
  against a local fake AppView, and the D-Bus cases on a private bus. Nothing
  a user runs has changed yet: the daemon still runs the Python search.
- The `keyring` and `accounts` modules are ported to C. `src/keyring.c` keeps
  the secret for each DID in the Secret Service through libsecret, in the same
  JSON form as before, so entries from the Python version still load.
  `src/accounts.c` reads and sets the real name and picture through
  AccountsService over GDBus. Their tests are in `tests/c/test_keyring.c` and
  `tests/c/test_accounts.c`: the keyring cases use a throwaway keyring and the
  D-Bus cases a private bus, never the login keyring, the host's bus or a real
  account. Nothing a user runs has changed.
- The `notify` module is ported to C (`src/notify.c`): new notifications are
  read through the AppView and shown as org.freedesktop.Notifications
  notifications on GIO D-Bus, with the poll cursor, the held state during Do
  Not Disturb and quiet hours, and the per-account state file. Nothing is
  marked read on the account. The body is escaped when the server supports
  markup, and the summary is sent as plain text. The tests are in
  `tests/c/test_notify.c`, on a private bus with a fake notification server and
  a local fake AppView. Not yet checked on a real GNOME or KDE session: the
  desktop behaviour is still to be checked. Nothing a user runs has changed.

- Notifications respect Do Not Disturb (GNOME, and servers reporting
  `Inhibited`, such as KDE Plasma) and optional `quiet_hours`: they are held and
  summarised once afterwards, or dropped. `notifications enable|disable TYPE`
  and `status` control each type, and urgency now tells mentions, replies and
  quotes apart from the rest. GNOME shows no banner for low urgency, so likes,
  reposts and follows now go straight to its notification list.
- App-password sign-in, token renewal and all PDS requests go through
  libwolfram's XRPC transport when it is installed. Without it the app uses its
  own HTTP code, as before.
- Sign in with OAuth in your browser (`login`, the default). The protocol runs in libwolfram through the new ctypes binding; `login --app-password` keeps the old path. The session is kept in the keyring, and every command works with either kind of sign-in. Requires libwolfram; see the README.
- `logout` revokes the OAuth session on the server before clearing it locally.
  A failed revocation is reported and the local session is still removed.
- A stdlib ctypes binding to libwolfram's OAuth and DPoP functions (PKCE,
  DPoP proofs, PAR, server metadata). The app still runs with app passwords
  when the library is absent.

- **Sign-in**: `login` and `logout` with an app password, stored only in the
  desktop keyring through the Secret Service API. Tokens are renewed
  automatically, falling back to the app password when the refresh token has
  expired.
- **Notifications**: replies, mentions, quotes, likes, reposts and follows as
  desktop notifications (`org.freedesktop.Notifications`); clicking one opens
  it. Shown once each, never flooding on first sign-in, and nothing is marked
  as read. `notifications on|off|check`.
- **Posting**: `post` with link, mention and hashtag facets, up to four images
  with alt text, and the language from the locale. Image metadata (EXIF, GPS,
  XMP, comments) is removed before upload; sideways photos are rotated;
  oversized or unusual formats are converted.
- **Post window and sharing**: `compose` opens a GTK 4 window. Nautilus,
  Dolphin and Nemo get a "Post to Bluesky" action for images and text files;
  the window does not register as an image handler, so photos still open in
  the usual viewer.
- **`at://` links**: registered as the `at:` scheme handler; posts, profiles,
  feeds, lists and starter packs open in the configured web client.
- **Desktop search**: type `@name` in GNOME Activities (SearchProvider2) or
  KRunner (`krunner1`) to find accounts. Only `@` queries leave the machine.
- **Background service**: `daemon`, D-Bus activated or started at login by a
  systemd user unit, serving search and polling notifications.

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

### Changed

- `make check` also runs the C tests under AddressSanitizer and UBSan
  (`builddir-asan`). The LeakSanitizer suppressions stay in `tests/c/lsan.supp`.

- DIDs, handles, NSIDs and record keys are checked by libwolfram's syntax
  functions, not by the app's own patterns. Two cases change as a result, both
  as the AT Protocol specifies: a two-segment collection such as `a.b` and a
  record key of `.` or `..` are now refused by `atmosphere-desktop open`.
  DIDs are still limited to `plc` and `web`.
- `at://` links are parsed by libwolfram's `wf_syntax_aturi_parse` rather than
  by the app's own splitting and checks. The app still strips a query, a
  fragment, percent-encoding and an `@` prefix from links that browsers and
  chat apps produce, since those are not part of the URI.
- **libwolfram is now required.** Every HTTP request (PDS calls, the PLC
  directory, the handle well-known file, avatars), handle and DID resolution
  and the avatar CID check go through libwolfram, and the standard-library
  HTTP and CID code is gone. The app stops with a
  clear message when libwolfram is missing. `login --app-password` stays as an
  alternative sign-in. `--ca-file` now replaces the system CA store for the
  app's own requests instead of adding to it. Install Wolfram first
  (`cmake --install`, needs Wolfram with the install target).
- OAuth API calls (posting, uploads, notifications) go through Wolfram's
  authenticated client, which builds the DPoP proofs, keeps the server's nonce
  and refreshes rejected tokens. It needs a Wolfram with the DPoP scheme and
  query-string fixes.
- A handle is now looked up by Wolfram through DNS TXT as well as the HTTPS
  well-known file; the resolver in `resolver_url` is still asked last.

- **Renamed** from atproto-user-sync to atmosphere-desktop: command, Python
  package, D-Bus name (`uk.ewancroft.AtmosphereDesktop`), desktop files and
  systemd units. Existing config, state and keyring entries under the old
  name are still read; see the README for the migration steps.
- The default `appview` is still production's AppView. Sandboxes and other
  non-production PDSes must set `appview` to their own AppView DID, as
  documented in the README; proxied notification calls fail with HTTP 500
  otherwise.

### Removed

- The Python implementation is gone: `atmosphere_desktop/`, the Python tests
  (`tests/*.py`), the Python launcher, and the Python build, CI and flake steps.
  The program is C only, with no Python to install. The version is set in
  `meson.build`, and `tests/c/test_version.c` checks it against the build. Nothing
  a user runs has changed. The C tests that replace the Python ones are listed in
  `docs/c-port-test-map.md`; the 19 cases with no C counterpart are tracked in
  #85 (13 handle-resolution cases, blocked on ewanc26/wolfram#373) and #86 (6
  notification poller cases in `cli.c`).

### Fixed

- The C tests no longer see a copy of this program installed under `/usr/local`.
  `private-bus.sh` points `XDG_DATA_DIRS` at a throwaway directory followed by
  `/usr/share`, and `XDG_CONFIG_DIRS` at a throwaway directory. The daemon's bus
  test had counted entries from such an install (8 where it expects 2). A package
  installed under `/usr/share` can still be seen.
- The CLI and the daemon no longer break each other's app-password session (#40).
  Before refreshing, a session reads the newest tokens from the keyring, so a
  process with a stale copy uses the tokens another process rotated. A refused
  refresh is retried once with the keyring's tokens before the password is used
  again. Until now a stale copy could refresh with a dead token and sign in
  again, which replaced the account's tokens. Libwolfram's non-rotating
  `wf_session_restore` (wolfram#368) is available for a later move of the app
  onto `wf_session`.
- The C tests no longer depend on the umask or on running as a non-root user.
  Plugin manifests the tests write are set to mode 0644, and the root-only skips
  in the sync tests return after skipping instead of running the test.

- `make install` no longer sets the `at://` handler, so a system-wide install
  (`sudo make install PREFIX=/usr/local`) no longer writes it into root's
  `mimeapps.list` (#57). `make enable` sets it for the invoking user, and skips
  the step when run as root.
- The sync timer no longer reports a failed unit after `unlink` (#55). The sync
  service has `ConditionPathExists` on the config file, so a run with no linked
  account is skipped by systemd. Previously each run exited 78 and was listed by
  `systemctl --user --failed`.
- Plugins listed in the config now load (#89). The enabled list was read as
  strings, but a config read from JSON holds it untyped, so the daemon, `post`
  and `notifications` never loaded a plugin from the config. Plugin lists are
  now read from the config as they are written.
- The background service now follows the linked account. After linking a
  different one it signs in as that account at its next check instead of
  carrying on as the old one until restarted, and the notification cursor and
  held notifications belong to one account, so another account's are never
  carried over. `unlink` and `logout` forget them.
- `unlink`, `logout` and `notifications` no longer wait for the background
  service's request to finish: it holds the notification state's lock only
  while reading and writing, not while fetching.
- `make install` records where libwolfram is, so the timer, the background
  service and the desktop actions find it without a shell's environment or
  `ldconfig`, and warns when it cannot be loaded.

- An OAuth session refresh now uses the configured PLC directory, as sign-in
  does. Before, any process other than the one that signed in (the daemon, a
  later command) checked the account on plc.directory, so every refresh failed
  with a sandbox or self-hosted PLC.
- A failed refresh now names the server's error code (for example
  `invalid_grant`) instead of only Wolfram's status number.

### Tests

- The C tests now cover the cases the Python suite still held: a truncated,
  drip-fed and unresponsive HTTP server (`tests/c/test_atproto.c`, with the
  deadline cases on a 1 s libwolfram deadline), a `did:web` with a port and a
  TLS certificate failure over local TLS fakes, a 400 and 404 directory
  refusal, a nonce on an error reply (`tests/c/test_oauth.c`), a Bearer header
  and JSON body on an ordinary procedure call (`tests/c/test_session.c`), the
  notification status text, and `logout` erasing held notifications on a
  private keyring (`C cli keyring`). The notification poller and daemon wiring
  in `src/cli.c` are not covered yet: they are static, and a test seam would be
  larger than a small change. See `docs/c-port-test-map.md`.

- The C tests for `wolfram` and `xrpc` now check libwolfram's behaviour that the C
  code relies on, not only the stubs. `tests/c/test_wolfram.c` covers the DID,
  handle, NSID, record-key and at:// URI checks, and `tests/c/test_xrpc.c` covers
  the XRPC error envelope (`wf_xrpc_error`). Both link libwolfram. The Python
  ctypes binding and its absence probe go with `wolfram.py`, and the error-field
  parsing of `xrpc.py` has no C caller; see `docs/c-rewrite-plan.md`.
- `tests/c/test_cli.c` covers the `set` refusal of an unresolvable handle. The two
  handle lookups that need a DNS answer (a resolved handle and an offline lookup)
  are skipped with the reason: libwolfram queries DNS before any resolver, and the
  C tests have no DNS seam.
- The C tests now cover the behaviour the Python tests pin, so that `tests/*.py`
  can be deleted without losing a test. `docs/c-port-test-map.md` maps each of the
  186 Python tests to a C test, to a deferred item with its blocker, or to the
  Python deletion. The new tests are in `tests/c/test_oauth.c` (the PKCE lengths,
  the DPoP proof's type, issued-at and claims, the authorisation server metadata
  fixture with a wrong issuer, and the loopback client metadata), in
  `tests/c/test_atproto.c` (the temporary and lasting HTTP statuses, an oversized
  response and a refused connection), in `tests/c/test_wolfram.c` (`Alice.test`,
  and the `at:space/` reference and record forms), in `tests/c/test_cli.c` (`set`
  with a DID and no handle lookup, and the legacy config file's value) and in
  `tests/c/test_sync.c` (a BMP is converted to a 512 px PNG). The fixture
  `tests/c/fixtures/oauth-authorization-server.json` is a copy of
  `tests/fixtures/`. Still uncovered: the handle path, which needs a libwolfram DNS
  seam; the `cli.c` notification poller and daemon wiring, which have no test
  seam; and a few transport cases that need a raw-socket or TLS fake. These block
  deleting the matching Python tests, as the map lists.
