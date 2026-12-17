# Plugins

Plugins let you add your own rules to atmosphere-desktop. Protocol 1 has three
hooks:

- **notification**: a plugin can decide whether a notification is shown. It can
  only drop a notification.
- **search**: for a desktop search you type with `@`, a plugin can add result
  rows after the built-in ones. It can never remove or change a built-in row.
- **post**: after a post is published, a plugin is told about it. It is
  read-only: it can say whether it handled the news, but it cannot change or
  cancel the post.

This page is the reference for protocol 1 and the security model. The design
decision (separate processes, not shared libraries) is in issue #89.

## Security model

- **A plugin is a separate program.** It is never loaded into the daemon's
  process, so it cannot read the daemon's memory, including anything it has
  from the Secret Service.
- **Plugins never get credentials.** No request carries a token, a password, a
  session, a key or the DID of your account as a separate member. The tests
  `/plugin/payload/no-credential-keys` and `/plugin/post/payload-has-no-credential-keys`
  check the keys of every request. One exception is by design: the post hook is
  given the post's `at://` URI, and the authority of that URI is your account's
  DID. So a plugin that is told about your posts learns your DID, and nothing
  else of the account.
- **A clean environment.** The plugin runs with an empty environment (`PATH`
  only), and it has only its own standard input and output. Standard error goes
  to `/dev/null`, so a plugin cannot write into the daemon's log. The host logs
  a plugin's name and why it was disabled; a bad reply's parser message may
  quote a few characters of it.
- **No network of its own.** A plugin has no protocol traffic. Every protocol
  request stays in libwolfram. A plugin that needs the network is outside what
  this hook allows.
- **Only what you enable runs.** A plugin runs only when its name is listed in
  your config, and only if it passes the checks below.
- **Search only sends what you mark.** A search query reaches a plugin only if
  you typed it with the `@` prefix. Without `@` no plugin is run at all, which
  the host checks before it starts a process (`am_plugins_search`).
- **The host checks what a plugin returns.** Each search row's `at://` URI is
  parsed with libwolfram (`wf_syntax_aturi_parse`), and a row that does not
  parse is dropped. A plugin cannot make the host open anything but a record
  page that the host itself builds.
- **Failures never stall or crash the daemon.** A plugin that times out,
  crashes, exits non-zero or replies badly is disabled for the rest of the
  session, with a logged message. The notification, search or post it was asked
  about is unaffected.

Installing a plugin is trusting its code. The loader checks the permissions and
the manifest; it does not check what the program does.

## Where plugins live

Plugins live in `$XDG_DATA_HOME/atmosphere-desktop/plugins`, which is
`~/.local/share/atmosphere-desktop/plugins` by default. Each plugin is two files
in that directory:

- `NAME`: the executable.
- `NAME.json`: the manifest.

The example plugin is built with the tests only (see below). To install it by hand,
copy the built `word-filter` and `examples/plugins/word-filter/word-filter.json`
(renamed to `word-filter.json`) into the plugins directory.

Installing is a trust decision, so the program has no install command. Once
a plugin is in the directory, the `plugin` commands below manage it.

### Manifest

```json
{
  "name": "word-filter",
  "protocol": 1,
  "hooks": ["notification", "search", "post"]
}
```

- `name` must be the executable's file name.
- `protocol` must be `1`. Any other version is refused.
- `hooks` lists the hooks the plugin wants: `notification`, `search` and `post`.
  A hook this version does not know is ignored, so a manifest written for a
  later version still loads and gets the hooks it knows.
- Other fields are ignored.

### Enabling

List the plugin names in your config (`~/.config/atmosphere-desktop/config.json`):

```json
{ "plugins": ["word-filter"] }
```

Plugins are loaded when the daemon starts, when a one-shot `notifications`
check runs, and when a post is published. Editing the list needs a restart of
the daemon (`systemctl --user restart atmosphere-desktop-daemon.service`).

### Listing and enabling

```sh
atmosphere-desktop plugin list
atmosphere-desktop plugin enable word-filter
atmosphere-desktop plugin disable word-filter
```

- `plugin list` prints each `NAME.json` in the plugins directory with its
  manifest name, protocol, hooks and whether it is enabled. A plugin the loader
  would refuse is shown with the reason. `list` reads the manifests and checks
  the files' permissions and links, but it never runs a plugin.
- `plugin enable NAME` and `plugin disable NAME` only edit the `"plugins"` list
  in the config. They take a name, never a path: a name with a `/`, a `..` or a
  leading `.` is refused. `enable` also checks that `NAME` and `NAME.json` exist
  in the plugins directory, and an unknown name fails without the config being
  touched. `disable` removes the name; disabling a name that is not listed does
  nothing.
- The config is written to a temporary file in the same directory, which is then
  renamed over `config.json`, so a crash never leaves it half-written.
- A change applies after the daemon restarts, and each command says so.

## What the loader refuses

A plugin that fails any of these checks is not loaded, and the reason is logged.
Nothing else in the directory is ever loaded.

- The name is not a plain file name (letters, digits, `-`, `_` and `.`, and not
  starting with `.`). A name with a `/` is refused.
- The executable or the manifest is missing.
- The executable or the manifest is a symbolic link whose target is outside
  the plugins directory. A link to a file inside it is allowed.
- The file is not a regular file.
- The executable is not executable (no execute bit is set).
- The executable or the manifest is group-writable or world-writable.
- The manifest is larger than 4 KiB, is not a JSON object, does not name the
  plugin, has no `protocol: 1`, or has no `hooks` list.

## Protocol 1

One event is one process. For each event, the host:

1. starts the executable with an empty environment and no arguments;
2. writes one JSON line on its standard input, then closes it;
3. reads one JSON line from its standard output;
4. waits for the process to exit with status 0.

All four steps share one deadline of 2 seconds. The reply may be at most 4 KiB.
Plugins are called one at a time: the notification poll and the search share a
plugin, and a hook waits for the other to finish.

Every request has `protocol` (always `1`) and `hook`. Every reply has
`protocol` (always `1`). Other reply members are ignored.

### Notification hook

Request:

```json
{"protocol":1,"hook":"notification","kind":"mention","author":"alice.test","text":"hello"}
```

| Member | Type | Meaning |
| --- | --- | --- |
| `kind` | string or null | The notification's reason: `like`, `repost`, `follow`, `mention`, `reply`, `quote` |
| `author` | string or null | The author's handle |
| `text` | string or null | The record text; null when the notification has none (a like) |

Reply:

```json
{"protocol":1,"decision":"drop"}
```

`decision` must be `keep` or `drop`. A plugin that answers `drop` drops the
notification. When a notification has several enabled plugins, they are asked
in config order, and the first one to answer `drop` drops it.

### Search hook

The host calls this hook only for a search the user typed with `@`, and only
with the text after the `@`. A query without `@` is never sent.

Request:

```json
{"protocol":1,"hook":"search","query":"alice"}
```

| Member | Type | Meaning |
| --- | --- | --- |
| `query` | string | The search text after the `@`, with the spaces around it removed |

Reply:

```json
{"protocol":1,"results":[{"title":"Alice","subtitle":"@alice.test","uri":"at://alice.test/app.bsky.feed.post/3kabc"}]}
```

`results` is an array of rows. Each row is an object with:

- `title`: a non-empty string;
- `uri`: an `at://` URI, which the host checks with `wf_syntax_aturi_parse`;
- `subtitle`: a string, optional (empty if missing).

A row without a usable title or URI, or whose URI does not parse, is dropped and
the rest are kept. A row with the same URI as an earlier row is dropped. The
host keeps at most 8 rows in all, in config order, and shows them after the
built-in results. A plugin's row opens its record's page in your web client.

### Post hook

The host calls this hook after a post is published, with the post's kind, text
and `at://` URI. The post is already published: nothing a plugin replies can
change or cancel it, and the host only logs the answer.

Request:

```json
{"protocol":1,"hook":"post","kind":"post","text":"hello from the app","uri":"at://did:plc:example/app.bsky.feed.post/3kabc"}
```

| Member | Type | Meaning |
| --- | --- | --- |
| `kind` | string | `post`, or `reply` for a reply. The app only posts `post` today; a quote is not posted yet |
| `text` | string | The post's text |
| `uri` | string | The post's `at://` URI |

Reply:

```json
{"protocol":1,"status":"ok"}
```

`status` is `ok`, or `error` (the host logs that the plugin reported an error,
and the plugin stays enabled). Any other value is a bad reply, and the plugin is
disabled for the session. Other members, such as a `uri` or a `cancel`, are
ignored.

### Failures

These are failures, and each one disables the plugin for the session:

- no reply, or an empty one;
- a reply longer than 4 KiB;
- the deadline passes (2 seconds, default) before the reply and exit;
- the process exits with a non-zero status, or is killed by a signal (a crash);
- the reply is not valid JSON, has another protocol version, or breaks the
  rules of its hook (for example, a missing `results` array, or a `decision`
  that is neither `keep` nor `drop`).

A failed plugin's answer is ignored: a notification is kept, search rows are not
added, and a post stands. A bad search row is not a failure: it is dropped alone.

## Where the hooks run

- **Notifications.** The path in `src/notify.c` is: the mute and block lists
  (`author_hidden`), the muted words (`muted_word_hidden`), the notification type
  switched off in the config (`muted`) and the cursor, and then the plugins
  (`plugins_keep`). A notification a plugin drops is not shown and not held, and
  the cursor moves past it, the same as a muted type.
- **Search.** The daemon's search worker asks the plugins after the built-in
  search (`am_plugins_search`), and the rows are added after the built-in ones
  in both GNOME Shell's search and KRunner. Desktop search gates the query with
  `@` before it reaches a plugin.
- **Posts.** The `post` command and the window's Post button call the hook once
  the post is published (`am_plugins_post`). The window's hook runs on its
  posting thread, so a slow plugin does not freeze the window; the command waits
  for it before it exits.

## Tests

`tests/c/test_plugin.c` runs against throwaway shell-script plugins in a
temporary directory, and against the example plugin built by meson for the
test (`build_by_default: false`, so a plain build does not make it). It covers:

- the loader's refusals (permissions, symlink escape, unknown protocol, missing
  manifest, names outside the directory);
- the timeout disables the plugin, and the next notification does not start it;
- a crash does not crash the host;
- bad replies, an oversized reply and a non-zero exit disable the plugin;
- the example plugin drops the matching case;
- the notification request has only the allowed keys, and the plugin's
  environment does not hold a secret set in the daemon's environment;
- the search gate: a query without `@` never starts a plugin, and a marked one
  does, with the text after the `@`;
- a search row with an invalid `at://` URI is dropped, and the plugin stays on;
- a search plugin that times out is disabled;
- the post request has exactly the kind, text and URI, and no credential keys;
- a post reply cannot change the post, and an `error` status keeps the plugin on;
- a post reply that is not `ok` or `error` disables the plugin.

`tests/c/test_plugin_cli.c` runs the `plugin` commands in a scratch home and
data directory. A marker plugin, which would write a file if it ran, must not run
under `list`, `enable` or `disable`. Names with a `/` or `..` are refused, an
unknown name leaves the config alone, `disable` removes the name, and the config
is replaced by a rename.

`tests/c/test_notify.c` (`/notify/poll/plugin-drop-not-shown`) checks that the
hook is on the poll path: a dropped notification is not shown, and the cursor
moves past it.

`tests/c/test_daemon.c` (`/daemon/bus-plugin-rows`) checks the search hook on
the bus: the plugin's rows come after the built-in ones in both interfaces, its
broken row is dropped, an unmarked query runs no plugin, and a plugin row opens
its record.

## Not in version 1

- Plugins that change a notification's text, add a notification, or change a
  post. The post hook cannot change a post by design.
- Plugins that change or remove built-in search results. Search plugins only add
  rows.
- Reply and quote posts reaching the post hook as anything but `post`: the app
  does not post replies or quotes from its own commands yet.
- A plugin that stays running between events. Each event starts a fresh process.
- An install or update command. Plugins are copied in by hand; see the note
  under "Where plugins live".
- A signature or hash check on plugins. The permission checks are the only guard
  on what runs.
