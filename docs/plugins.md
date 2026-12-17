# Plugins

Plugins let you add your own rules to atmosphere-desktop. Version 1 has one
hook: a plugin can decide whether a notification is shown. It can only drop a
notification, never add one or change what is shown.

This page is the reference for protocol 1 and the security model. The design
decision (separate processes, not shared libraries) is in issue #89.

## Security model

- **A plugin is a separate program.** It is never loaded into the daemon's
  process, so it cannot read the daemon's memory, including anything it has
  from the Secret Service.
- **Plugins never get credentials.** A request carries only the notification's
  kind, the author's handle and the record text. It has no token, no password,
  no DID (of the author or of your account), no session and no key. The test
  `/plugin/payload/no-credential-keys` checks the keys of every request.
- **A clean environment.** The plugin runs with an empty environment (`PATH`
  only), and it has only its own standard input and output. Standard error goes
  to `/dev/null`, so a plugin cannot write into the daemon's log.
- **No network of its own.** A plugin has no protocol traffic. Every protocol
  request stays in libwolfram. A plugin that needs the network is outside what
  this hook allows.
- **Only what you enable runs.** A plugin runs only when its name is listed in
  your config, and only if it passes the checks below.
- **Failures never stall or crash the daemon.** A plugin that times out,
  crashes, exits non-zero or replies badly is disabled for the rest of the
  session, with a logged message. The notification it was asked about is kept.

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

### Manifest

```json
{
  "name": "word-filter",
  "protocol": 1,
  "hooks": ["notification"]
}
```

- `name` must be the executable's file name.
- `protocol` must be `1`. Any other version is refused.
- `hooks` lists the hooks the plugin wants. A hook this version does not know
  is ignored, so a manifest written for a later version still loads and gets the
  hooks it knows.
- Other fields are ignored.

### Enabling

List the plugin names in your config (`~/.config/atmosphere-desktop/config.json`):

```json
{ "plugins": ["word-filter"] }
```

Plugins are loaded when the daemon starts, and when a one-shot `notifications`
check runs. Editing the list needs a restart of the daemon
(`systemctl --user restart atmosphere-desktop-daemon.service`).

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

One event is one process. For each notification to decide, the host:

1. starts the executable with an empty environment and no arguments;
2. writes one JSON line on its standard input, then closes it;
3. reads one JSON line from its standard output;
4. waits for the process to exit with status 0.

All four steps share one deadline of 2 seconds. The reply may be at most 4 KiB.

### Request

```json
{"protocol":1,"hook":"notification","kind":"mention","author":"alice.test","text":"hello"}
```

| Member | Type | Meaning |
| --- | --- | --- |
| `protocol` | integer | Always `1` |
| `hook` | string | Always `notification` in this version |
| `kind` | string or null | The notification's reason: `like`, `repost`, `follow`, `mention`, `reply`, `quote` |
| `author` | string or null | The author's handle |
| `text` | string or null | The record text; null when the notification has none (a like) |

No other member is sent, and that is the contract the tests check.

### Reply

```json
{"protocol":1,"decision":"drop"}
```

- `protocol` must be `1`.
- `decision` must be `keep` or `drop`.
- Other members are ignored.

A reply that is not a JSON object, has another protocol version, has any other
decision, or is missing a decision counts as a failure.

### Failures

These are failures, and each one disables the plugin for the session:

- no reply, or an empty one;
- a reply longer than 4 KiB;
- the deadline passes (2 seconds, default) before the reply and exit;
- the process exits with a non-zero status, or is killed by a signal (a crash);
- the reply is not valid JSON, or breaks the rules above.

A failed plugin's answer is ignored, so the notification is kept. When a
notification has several enabled plugins, they are asked in config order, and
the first one to answer `drop` drops it.

## Where the hook runs

The notification path in `src/notify.c` is:

1. the mute and block lists (`author_hidden`);
2. the muted words (`muted_word_hidden`);
3. the notification type switched off in the config (`muted`) and the cursor;
4. the plugins (`plugins_keep`).

A notification a plugin drops is not shown and not held, and the cursor moves
past it, the same as a muted type.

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
- the request has only the allowed keys, and the plugin's environment does not
  hold a secret set in the daemon's environment.

`tests/c/test_notify.c` (`/notify/poll/plugin-drop-not-shown`) checks that the
hook is on the poll path: a dropped notification is not shown, and the cursor
moves past it.

## Not in version 1

- Hooks other than the notification decision: nothing runs after a post, and no
  search provider is called.
- Plugins that change a notification's text or add one.
- A plugin that stays running between events. Each event starts a fresh process.
- Install, update or list commands. Plugins are copied in by hand.
- A signature or hash check on plugins. The permission checks are the only guard
  on what runs.
