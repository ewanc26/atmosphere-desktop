<p align="center">
  <a href="https://github.com/ewanc26/atmosphere-desktop/actions/workflows/ci.yml"><img src="https://github.com/ewanc26/atmosphere-desktop/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="LICENSE"><img src="https://img.shields.io/github/license/ewanc26/atmosphere-desktop?label=licence" alt="Licence"></a>
  <a href="https://github.com/sponsors/ewanc26"><img src="https://img.shields.io/github/sponsors/ewanc26?logo=githubsponsors&logoColor=white&label=sponsors" alt="Sponsor"></a>
</p>

# atmosphere-desktop

Bluesky and the AT Protocol, built into the Linux desktop.

Your Linux account takes its name and picture from your profile. New replies,
mentions and follows appear as desktop notifications. You can post, or share
images from your file manager, without opening a browser. `at://` links open
wherever you click them, and typing `@name` in desktop search finds accounts.

Every piece uses a freedesktop standard where one exists, so it works across
GNOME, KDE Plasma and the other mainstream desktops rather than being an
extension for one of them.

<p align="center">
  <img src="docs/gnome-lock-screen.png" alt="The GNOME lock screen showing the name and picture from an AT Protocol profile" width="100%">
</p>

<p align="center">
  <img src="docs/gnome-notifications.png" alt="GNOME's notification list showing a reply, a like and a follow from an AT Protocol account" width="49%">
  <img src="docs/post-window.png" alt="The post window with text, hashtags, an attached image and its alt text" width="49%">
</p>

<p align="center">
  <img src="docs/gdm-login.png" alt="The GDM login screen listing the account with its synced name and picture" width="32%">
  <img src="docs/gnome-settings-users.png" alt="GNOME Settings' Users page showing the synced name and picture" width="32%">
  <img src="docs/kde-users.png" alt="KDE Plasma's Users page showing the same synced name and picture" width="32%">
</p>

<p align="center">
  <sub>Lock screen; notifications and the post window; GDM, GNOME Settings and
  KDE Plasma. Real screenshots from Ubuntu 24.04 (GNOME 46) and Fedora 44 (KDE
  Plasma 6.8), using test accounts on a private AT Protocol network.</sub>
</p>

## What it does

| Feature | How | Standard used | Signed in? |
| ------- | --- | ------------- | ---------- |
| Account name and picture | Your display name and avatar become the account's real name and picture, everywhere the desktop shows them | AccountsService (D-Bus), `~/.face` | No |
| Notifications | Replies, mentions, quotes, likes, reposts and follows appear as desktop notifications; clicking one opens it | `org.freedesktop.Notifications` | Yes |
| Posting | `atmosphere-desktop post`, or the post window, with links, mentions, hashtags, up to four images and alt text | Desktop entry | Yes |
| Sharing | "Post to Bluesky" on images and text files in Nautilus, Dolphin and Nemo | Each file manager's own action format | Yes |
| `at://` links | Any `at://` link opens in your web client (a standard.site document opens at its canonical address), from browsers, chat apps or `xdg-open` | `x-scheme-handler/at` | No |
| Account search | Type `@` and a name in GNOME's Activities search or KRunner | GNOME `SearchProvider2`, KDE `krunner1` | No |
| Hashtag search | Type `#` and a tag in the same places; the matching public posts open in your web client | GNOME `SearchProvider2`, KDE `krunner1` | No |
| Starter-pack search | Type `%` and a query in the same places; the matching starter packs (up to ten) open in your web client | GNOME `SearchProvider2`, KDE `krunner1` | No |
| Publish to standard.site | Right-click a Markdown or text file in Dolphin and choose "Publish to standard.site". It prepares a document record (title from the file, metadata only) and shows it in a terminal; nothing is written until you run the printed command with `--confirm` | KDE service menu (`kio/servicemenus`) | Yes, when you confirm |
| Credentials | Your app password is kept in the desktop keyring | Secret Service (GNOME Keyring; KWallet and KeePassXC also provide it) | n/a |

Search and the file manager actions are the only desktop-specific parts,
because there is no cross-desktop standard for either. Search is a small
D-Bus interface each for GNOME and KDE on the same background service. The
file manager entries are small files in each one's own format. The post
window deliberately does not register for image types: that would make it
the default app for opening photos.

Everything that only reads public data works without signing in.

## Requirements

- Linux with a mainstream desktop (anything with AccountsService and a
  notification server, which is all of them)
- Runtime libraries from your distribution: libsecret, GTK 4 and AccountsService.
  The program is C and needs no Python.
  - Debian/Ubuntu: `sudo apt install libsecret-1-0 libgtk-4-1 accountsservice`
  - Fedora: `sudo dnf install libsecret gtk4 mesa-libGLES accountsservice`
  - Arch: `sudo pacman -S libsecret gtk4 accountsservice`
  - GTK 4 loads `libGLESv2.so.2` at startup. On Fedora that comes from `mesa-libGLES`,
    which a minimal install may not pull in. Without it the post window and the
    file-manager "Post to Bluesky" action crash before showing anything.
- For WebP images, your distribution's `webp-pixbuf-loader`
- [libwolfram](https://github.com/ewanc26/wolfram), the C SDK for the AT
  Protocol that makes every network request. It needs Wolfram 0.59.0 or
  later. See "Install".
- To build the program: meson, ninja, gcc, and the development files for GLib, GIO,
  libsecret-1 and json-glib-1.0, and glib-networking for the TLS backend that GIO uses
  (Debian/Ubuntu: `sudo apt install meson ninja-build gcc pkg-config libglib2.0-dev
  libsecret-1-dev libjson-glib-dev glib-networking`)
  - Fedora: `sudo dnf install meson ninja-build gcc pkgconfig glib2-devel libsecret-devel json-glib-devel glib-networking`
  - Arch: `sudo pacman -S meson ninja gcc pkgconfig glib2 libsecret json-glib glib-networking`
- systemd, for the timer and background service (optional)

No pip packages, and no root access, except for one file if you want GNOME
search.

## Install

First install libwolfram, here into `~/.local`. Building it needs `git`,
`cmake`, `pkg-config`, a C and C++ compiler and the libcurl and OpenSSL
headers (Debian/Ubuntu: `sudo apt install git cmake pkg-config gcc g++
libcurl4-openssl-dev libssl-dev`; Fedora: `sudo dnf install git cmake
pkgconf-pkg-config gcc gcc-c++ libcurl-devel openssl-devel`).

```sh
git clone https://github.com/ewanc26/wolfram
cd wolfram
git checkout 0d849702bfa0cdfcbf8deb676c77c476b5e63276   # main after #378 (wf_agent_restore): needs 0.59.0 or later
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON \
  -DWOLFRAM_BUILD_TESTS=OFF -DWOLFRAM_BUILD_EXAMPLES=OFF \
  -DCMAKE_INSTALL_PREFIX="$HOME/.local"
cmake --build build -j4 && cmake --install build
cd ..
```

The program is built with Meson, which finds libwolfram through its pkg-config
file. If libwolfram is in `~/.local`, set
`PKG_CONFIG_PATH=$HOME/.local/lib/pkgconfig` (or `lib64/pkgconfig`) before `make install`.
The installed binary keeps libwolfram's directory as its RUNPATH, so the timer and
desktop actions find it without your shell's environment.

```sh
git clone https://github.com/ewanc26/atmosphere-desktop
cd atmosphere-desktop
make install                              # into ~/.local; needs ~/.local/bin on your PATH
atmosphere-desktop set did:plc:abc123...   # your DID; a handle also works
atmosphere-desktop sync
make enable                               # sync at login and every 6 hours, start the background service,
                                          # and make atmosphere-desktop the at:// handler for you
```

To post and get notifications, sign in. `login` opens your browser on your
PDS's own sign-in page, so your password never reaches this app:

```sh
atmosphere-desktop login                   # OAuth, in your browser
atmosphere-desktop login --app-password    # or an app password
atmosphere-desktop notifications on
make enable                               # again, so the service picks it up
```

GNOME Shell reads search providers only from system directories, so GNOME
search needs one file installed as root: `sudo make install-gnome-search`, then
log out and in. KRunner needs nothing extra.

To uninstall: `make uninstall` (and `sudo make uninstall-gnome-search` if you
installed it). Your config, state, keyring entry and current name and picture
stay as they are. `atmosphere-desktop logout` asks the server to revoke the OAuth
session (best effort, so a failed revocation still clears the local copy) and
removes the keyring entry; delete
`~/.config/atmosphere-desktop` and `~/.local/state/atmosphere-desktop` to remove
the rest.

For a system-wide install: `sudo make install PREFIX=/usr/local UNITDIR=/usr/lib/systemd/user`.
Build as your own user first, so the program is not built as root: `make build-c`,
then the `sudo` install. Building needs meson, ninja, gcc and the GLib, libsecret and
json-glib development files (see Requirements).

Renamed from atproto-user-sync: if you installed that, run `make uninstall`
from this checkout first (it removes the old command, units and desktop
files too), then `make install && make enable`. Your existing config in
`~/.config/atproto-user-sync`, state in `~/.local/state/atproto-user-sync`
and keyring entry are still read, so the linked account and sign-in carry
over. Move the two directories to `atmosphere-desktop` whenever you like;
the new name wins if both exist.

## Usage

```
atmosphere-desktop set <did>               link this account to a profile
atmosphere-desktop sync [-n] [-f]          apply the profile now (-n: dry run, -f: rewrite anyway)
atmosphere-desktop status                  show the linked DID and last sync
atmosphere-desktop unlink                  stop syncing; leaves name and picture in place

atmosphere-desktop login [--app-password]  sign in with OAuth in your browser, or an app password (kept in the keyring)
atmosphere-desktop logout                  sign out and remove it from the keyring
atmosphere-desktop post "text" [-i IMG -a ALT]...   publish a post ("-" reads standard input)
atmosphere-desktop compose [FILES...]      open the post window, optionally with files attached
atmosphere-desktop drafts list             list the drafts saved on this machine, newest first
atmosphere-desktop drafts show ID          show one draft's text, times and images
atmosphere-desktop drafts save [--text T]  save a draft ("--text" or standard input) and print its ID
atmosphere-desktop drafts discard ID       delete a draft
atmosphere-desktop queue list               list posts waiting in the offline queue, and any refused ones
atmosphere-desktop queue flush              send the queued posts now, oldest first (the only way they are sent)
atmosphere-desktop queue discard ID         remove a queued post without sending it
atmosphere-desktop open <at://...>         open an at:// link (--print to just show the address)
atmosphere-desktop publish-document --title T --site URI [--path P] [--confirm]
                                          # a standard.site document record, metadata only
atmosphere-desktop publish-file FILE [--site URI] [--path P] [--confirm]
                                          # the same record, titled from the file (first heading, else name)
atmosphere-desktop notifications on|off|check|status
atmosphere-desktop notifications enable|disable TYPE   replies, mentions, quotes, likes,
                                           reposts, follows, posts or verification
atmosphere-desktop daemon                  the background service (started for you)
```

The file manager action runs `publish-file` without `--confirm`, so it writes nothing. The title is the first Markdown heading outside a code block, or the file name without its extension; the body is never read into the record and never sent. A symbolic link or a file over 1 MiB is refused. Nautilus and Nemo have no publish entry yet.

`open` recognises `at:space/` links, which name a record in an AT Protocol
Space (the beta, permissioned-data form of `at:` addresses). It checks the
link with libwolfram and then says it has no web address, because this app
cannot open space records yet.

### Give your DID

`set` asks for your DID (`did:plc:...` or `did:web:...`). That is your
permanent identity and needs no handle lookup, so it works however your
handle is set up and keeps working if you change handle. You can find it
after `at://` in a link to any of your posts or your profile record.

A handle is accepted too and resolved if possible (HTTPS well-known file,
then the fallback resolver for handles that exist only in DNS). If it cannot
be resolved, the tool asks for the DID. Either way only the DID is stored.

### Options

Global options, which `set` also saves to the config:

- `--plc-url URL`: PLC directory (default `https://plc.directory`)
- `--resolver-url URL`: fallback handle resolver for DNS-only handles (default
  `https://public.api.bsky.app`; pass `""` to disable it)
- `--ca-file FILE`: CA certificates to trust instead of the system's, for test
  networks with a private CA

Further settings live in `~/.config/atmosphere-desktop/config.json`:

| Key | Default | Meaning |
| --- | ------- | ------- |
| `web_client` | `https://bsky.app` | Where posts, profiles, feeds and lists open |
| `record_viewer` | `https://pdsls.dev/` | Where other `at://` records open |
| `appview` | `did:web:api.bsky.app#bsky_appview` | AppView your PDS asks for notifications |
| `search_url` | `https://public.api.bsky.app` | Public API used by desktop search |
| `poll_seconds` | `120` | How often to check for notifications (at least 60) |
| `notification_types` | all on | Turn types off, e.g. `{"likes": false, "reposts": false}` |
| `quiet_hours` | off | Local-time schedule, e.g. `{"start": "22:00", "end": "07:00"}`; may cross midnight |
| `held_notifications` | `summary` | What happens to notifications during quiet hours and Do Not Disturb: `summary` or `drop` |
| `plugins` | none | Names of enabled plugins, e.g. `["word-filter"]`; see [docs/plugins.md](docs/plugins.md) |

## Behaviour

### Account sync

- **The DID is your identity; the handle is only a label.** If you change your
  handle, the sync carries on and simply records the new one.
- **One way only.** Nothing local is ever written back to your profile. The
  profile wins: if the name or picture is changed locally, the next sync puts
  the profile's back. To stop syncing, disable the timer or run `unlink`.
- **No change, no write.** The avatar is tracked by its blob CID and only
  downloaded when it changes.
- **Empty display name:** your real name is left as it is.
- **Avatar removed:** the picture is cleared, but only if it is still the one
  this tool set. A picture you chose yourself is left alone.
- **Names the system cannot store:** commas, colons and control characters
  become spaces, line breaks are flattened, and bidirectional override
  characters (which can disguise a name) are removed. Emoji are kept.
- **Name and picture are independent.** If one cannot be applied, the other
  still is, and the failed one is retried on the next run.
- **Nothing is cleared on doubt.** Errors, a deactivated, suspended or
  taken-down account, or an account moving between servers leave everything
  as it is.
- **Damaged downloads are refused.** The avatar is checked against its content
  hash (CID) and fully decoded before use. Other formats are converted to PNG;
  anything over AccountsService's 1 MiB limit is scaled to fit 512×512.
- **No AccountsService** (a bare window manager, say): only `~/.face` is
  written, with a warning.
- **Login screens:** GDM and the GNOME lock screen pick up changes straight
  away, even while locked. LightDM shows a new name at once but keeps the old
  picture until it next starts.
- **One at a time,** and **offline is not an error:** nothing changes and it
  exits with 75, which the systemd unit treats as "try again later".

### Notifications

- They come from your PDS, which asks the AppView on your behalf. Nothing is
  marked as read on your account: the desktop only reads.
- The first check after signing in only notes where you are, so you are not
  flooded with old notifications. After that each notification is shown once,
  even across restarts, whether or not you have already seen it in an app.
- More than four at once become a single summary that opens your
  notifications page.
- **Do Not Disturb and quiet hours.** While either is on, nothing pops up.
  Afterwards, at the next check (within `poll_seconds`), one quiet summary
  stands for everything that arrived (a single notification is shown as
  itself). With `"held_notifications": "drop"` they are discarded instead,
  including any that arrived between the last check of the hold and the next.
  Mentions and replies are held too.
- **Where Do Not Disturb is detected:** KDE Plasma and other notification
  servers that report `Inhibited`, and GNOME. Elsewhere it cannot be told, and
  notifications appear as usual; use `quiet_hours` there.
- **Urgency:** mentions, replies and quotes are normal; the rest, and the
  summary of held notifications, are low. GNOME shows no banner for low
  urgency: those go straight to its notification list.
- **No restart needed** after changing types, quiet hours or
  `held_notifications`.
- `notifications check` shows everything waiting, whatever the time, still
  leaving out types you turned off.
- Post text is shown as plain text: markup in a post cannot style or hide
  anything in the notification.
- **Muted and blocked accounts.** Likes, reposts, replies, mentions, quotes
  and follows from an account you mute or block, or that blocks you, are never
  shown. The daemon reads both lists (`app.bsky.graph.getMutes` and
  `getBlocks`, through the AppView) when it opens your session, which is at
  sign-in and at its first poll after a restart, and it refreshes them every 15
  minutes on a timer. If a refresh fails, the last lists that loaded are kept
  and the session is not dropped. Until the lists have loaded once, the poll
  waits rather than show a notification that might come from a blocked account.
  The `notifications` check reads the lists too. Nothing is written to your
  account: the lists are only read.
- **Muted words.** A mention, reply or quote whose text contains a word you
  have muted is not shown. Matching ignores case. A single word matches whole
  words only (`cat` matches "cat." but not "cats"); a phrase, or a word with
  punctuation in it, matches anywhere in the text. A word set to apply to
  people you do not follow only (`exclude-following`) is not applied to
  accounts you follow. Hashtag words are not matched on notifications yet. The
  words are loaded with the mute and block lists, from your preferences.
- **Labels.** A notification whose author carries a label you hide, blur or
  warn about is not shown, so warned text never reaches the desktop or the lock
  screen. Labels come from the labelers you subscribe to, with the preferences
  libwolfram loads once per poll. If the preferences cannot be read, an author
  with labels is left out and an unlabelled author still shows. Offline use of
  the last-known preferences is not done yet (#7).
- **Labeler header.** The notification query names the labelers you subscribe
  to (`atproto-accept-labelers`), so the server applies their labels. An OAuth
  session does not send it yet.
- **Plugins (optional).** An executable you install in
  `~/.local/share/atmosphere-desktop/plugins` and enable by name in the config.
  It runs as a separate program with no credentials and an empty environment.
  It can drop a notification, add rows to a desktop search you type with `@`,
  and be told of a post you publish (read-only). A plugin that times out,
  crashes or replies badly is turned off for the session; the notification,
  search or post it was asked about is unaffected. See
  [docs/plugins.md](docs/plugins.md) for the protocol and the security model.
  `atmosphere-desktop plugin list` shows the plugins in the directory and
  whether each is enabled; `plugin enable NAME` and `plugin disable NAME` change
  the config (a restart of the daemon applies it). Installing a plugin is still
  a manual copy.
- Offline or server trouble: the service waits longer between tries (up to 30
  minutes) and catches up when it can.

### Posting

- Links, `@mentions` and `#hashtags` become proper rich-text facets, as in the
  Bluesky app. A mention whose handle does not resolve stays plain text.
- **Image metadata is removed before upload.** EXIF (including GPS location
  and camera serial numbers), XMP and comments are stripped from JPEG, and
  text and EXIF chunks from PNG. A photo taken sideways is rotated so it still
  looks right without its EXIF.
- Images over 1 MB, or more than 4000 pixels across, are scaled down and
  re-encoded; WebP, GIF, BMP and others are converted to JPEG. All images are
  prepared before any is uploaded, so one bad file uploads nothing.
- The language is taken from your locale, or set with `--lang`.
- Limits are checked first: 300 characters, four images, 2000 characters of
  alt text each.

### Post window

The post window (`atmosphere-desktop compose`, or the desktop entry) keeps
what you have typed safe until you post it or discard it:

- **Autosave.** While the text has changed, it is saved as a local draft every
  ten seconds, and again when the window closes. Nothing is sent. An empty
  window removes its saved draft, so a cleared window does not come back. The
  draft is removed once the post is sent. Images given on the command line
  are not saved: the draft holds the text only.
- **Restore.** When the window opens with no text of its own (no text argument
  and no text files), the newest unsent draft is loaded into it, with the
  notice "Restored your unsent draft." and a **Discard draft** button that
  removes the draft and clears the window. If the window opens with text, that
  text is used and no draft is restored; the saved draft stays in `drafts list`
  until you discard it.
- **Queue.** The window shows how many posts are waiting in the offline queue,
  with a **Send queued posts** button. It does the same explicit flush as
  `queue flush`, on a worker thread, and reports the result in the window. It
  never runs by itself.

The Post button is off while a post or a queue flush is in flight.


### Drafts

`drafts save` keeps text on this machine for later, and `drafts list`,
`drafts show ID` and `drafts discard ID` manage what is kept. Nothing is sent
to the network: a draft is not posted until you post it. A draft is one JSON
file per draft in `drafts/` under the state directory
(`$XDG_STATE_HOME/atmosphere-desktop`, usually `~/.local/state/atmosphere-desktop`).
The directory is mode 0700 and each file 0600, and a save replaces the file
in one step, so a crash leaves the old draft intact. A draft that is readable
by other users, or is a symbolic link, is not read; `list` skips it with a
message. Drafts hold no credentials: the app password and tokens stay in the
Secret Service. An image in a draft is stored as a path to the file you chose;
the file is not copied, so a draft whose image is moved or deleted will not
attach it. The post window autosaves its text as a draft (see "Post window" above).

### Offline queue

A text-only `post` that fails because you are offline, or the server is busy,
is saved to the queue rather than lost. The command says so and exits 75. A
post with images is not queued: it fails as before, so re-run it when you are
back online. Queued posts are kept as one 0600 JSON file each in `queue/`
under the state directory, in a 0700 directory, replaced atomically like a
draft. Each stores its text, creation time, attempts, next attempt time and an
idempotency key. Facets and the locale language are worked out when the post
is sent, not when it is queued.

Nothing is sent automatically. `queue flush` is the only path that sends a
queued post, and it is an explicit user action. It sends the oldest first
and handles each outcome as follows:

- Network or server trouble (temporary errors): the post stays queued and is
  retried on a later `queue flush`, after an exponential back-off (1 minute,
  then 2, 4 and so on, capped at 6 hours).
- Authentication failure (signed out, app password refused, no keyring): the
  run stops at once and the rest stay queued. No retry is made until you sign
  in and flush again.
- Rejected by the server (a bad record or a refused request): the post is
  marked `failed`, kept in `queue list` with the reason, and never resent.
  `queue discard ID` removes it.

Each post is sent with its idempotency key as the record key, so a
retry of a post the server had already accepted should be refused as a
duplicate, not posted twice. That server behaviour is not yet tested against a
live PDS (it needs the AIAB sandbox), so a duplicate refusal would show as
`failed` even though the post exists: check your profile before you discard it. The queue holds no credentials:
the session comes from the keyring when you flush. Code is in `src/queue.c`, tests in
`tests/c/test_queue.c`. Background sending on the daemon comes in a later slice of #18.

### Links and search

- `at://` links for posts, profiles, feeds, lists and starter packs open in
  your web client; anything else opens in a record browser. Malformed links
  are refused, and only `https` addresses are ever opened.
- **Search only leaves your computer when you ask it to.** Desktop search sees
  everything you type (KRunner passes every query to every runner), so the
  service itself drops anything not starting with `@`, `#` or `%` before it
  reaches the network. Searching for files and apps is never sent anywhere.
- `@name` searches accounts. `#tag` (one word, no spaces) searches public posts
  for that hashtag through the search API, and each post opens at its web
  address. Only the tag is sent, as `#tag`.
- `%query` searches starter packs through the search API: up to ten matching
  packs are listed, each titled with its name and subtitled with its creator's
  handle, and each opens at its web address. Only the query is sent, as
  the search text after the `%`.

### Exit codes

| Code | Meaning |
| ---- | ------- |
| 0 | Done, or nothing to do |
| 64 | Bad command line, malformed DID or link |
| 65 | The post cannot be sent as it is (too long, unreadable image) |
| 66 | A file to attach does not exist |
| 69 | Needs attention: the profile cannot be used (unknown handle, deleted DID, untrusted certificate, broken image) or AccountsService refused a change |
| 73 | A local file could not be written (read-only or full disk) |
| 75 | Temporary: offline, server trouble, account deactivated or migrating, or another sync running. Nothing changed |
| 77 | Not signed in, the app password was refused, or no keyring is available |
| 78 | No account linked yet |

When several things go wrong at once, the most serious code wins.

## Privacy

- **Credentials:** the OAuth session (its tokens and its DPoP key) or an app
  password, only in your desktop keyring, never in a file or a log. If no
  keyring is available, signing in fails rather than falling back to a file. An
  app password cannot change your password, email or account settings. You can
  revoke either in your account settings at any time.
- **What is sent where:**
  - your PLC directory and PDS, for your identity and profile;
  - your PDS (and through it the AppView) when you post or when notifications
    are on;
  - the search API, only for `@`, `#` and `%` searches;
  - the fallback resolver, only for handles that cannot be resolved over
    HTTPS.
- **Nothing is written to your account** except posts and images you choose
  to publish. Your profile is never changed.
- **Stored locally:** your DID, handle, display name, avatar CID and a hash of
  the picture in `~/.local/state/atmosphere-desktop/state.json`, and the time
  of the newest notification dealt with in `notifications.json` beside it.
  While notifications are held, that file (readable only by you) also has how
  many of each type are waiting and the latest few of each, with names, links
  and up to 300 characters of post text. `logout`, `unlink` and linking another
  account erase them. The
  account picture set through AccountsService is readable by other local
  users, as account pictures always are.

## Design notes

- **Why C.** The desktop side is all D-Bus, GTK and libsecret, which GLib, GIO
  and GTK 4 reach directly and which every distribution already ships. The
  program is one binary built with Meson, with no interpreter to install.
- **Why OAuth, through Wolfram.** OAuth for AT Protocol needs DPoP-bound tokens
  and pushed authorisation requests. That protocol code lives in
  [Wolfram](https://github.com/ewanc26/wolfram), a C SDK for the AT Protocol,
  and this app calls it directly from C (`src/oauth.c`). The app itself only runs the browser
  redirect. Signed-in requests use Wolfram's authenticated client, which
  builds each DPoP proof, keeps the server's nonce and refreshes the tokens.
- **Wolfram is the protocol layer.** libwolfram is required. Every request to
  your PDS and to the PLC directory goes through Wolfram's HTTP transport,
  handles and DIDs are resolved by Wolfram
  (DNS TXT, the HTTPS well-known file, did:plc and did:web), and an avatar is
  checked against its CID with Wolfram's hashing. The app makes no network
  requests of its own. A response over the size limit is
  reported by Wolfram as a network failure, so the app treats it as temporary
  and changes nothing.
- **Sign-in.** The public client is a loopback client, the form the AT Protocol
  allows for desktop apps. Its `client_id` is
  `http://localhost?redirect_uri=http://127.0.0.1:PORT/callback&scope=atproto+transition:generic`.
  There is no hosted metadata document: the app builds the client metadata
  from the same values, and the PORT is a random free port on 127.0.0.1 that
  only lasts for one sign-in. The browser sends the authorisation code back
  to that port, and the app exchanges it with Wolfram. No secret is used.
- **DID and PLC.** Wolfram resolves did:plc documents from plc.directory by
  default. The app points Wolfram at the `plc_url` in your config before each
  sign-in, so a DID on another PLC (a sandbox or self-hosted one) can sign in
  too. For a public account, this is plc.directory.
- **One background service.** `atmosphere-desktop daemon` owns
  `uk.ewancroft.AtmosphereDesktop` on the session bus, serves both search
  interfaces and polls notifications. D-Bus starts it on demand for search;
  `make enable` starts it at login. With notifications off it exits after five
  idle minutes.

## Tested

On Ubuntu 24.04 with GNOME 46, in a throwaway VM, against
[Atmosphere in a Box](https://tangled.org/kandake.africa/atmosphereinabox), a
private AT Protocol network:

- sign-in through GNOME Keyring, including a refused password, and a check that
  the app password is in no file;
- posts with mention, link and hashtag facets, read back from the PDS; images
  with fake GPS data that arrived without it; a sideways photo that arrived
  upright; a 22 MB image scaled to fit; WebP converted;
- the post window: typing alt text and clicking Post, then reading the post
  back;
- `at://` links through `gio open` to the default browser;
- notifications shown by GNOME Shell, with escaped markup, and clicking one
  opening the right post; the service started offline and with no
  notifications yet, then catching up by itself once the network returned;
- GNOME Activities search returning accounts, and opening a result;
- D-Bus activation, `make enable`, and that image and text files still open
  in their usual apps after installing.

On Fedora 44 with KDE Plasma 6.8:

- the real KRunner loading the runner and querying it for `@` searches;
- the `at:` link handler registration, and that Gwenview and Kate stay the
  defaults for images and text.

Not yet tested:

- **KWallet.** Plasma 6's `ksecretd` provides the Secret Service and was
  running, but creating the first wallet needs its setup dialog, which could
  not be completed headless. GNOME Keyring is the only keyring verified.
- **Plasma's notification pop-ups and the Dolphin and Nemo menu entries**,
  which need a full Plasma or Cinnamon session.
- **A real AppView on the sandbox.** The full-stack sandbox has its own AppView,
  but the app's default `appview` points at production, which the sandbox can't
  reach, so proxied notification calls return HTTP 500. Setting `appview` to
  `did:web:appview.atmosbox.test#bsky_appview` fixes it. Live notifications
  through the GNOME desktop are not tested.

Account sync was tested earlier on GDM, LightDM, the GNOME lock screen, GNOME
Settings and KDE Plasma 6.8.

## Development

```sh
make check            # the C unit tests, then the same tests under AddressSanitizer and UBSan
                      # (no network; D-Bus cases run on a private bus)
```

`tests/e2e/` holds the end-to-end setup: `seed_profile.py` creates a throwaway
sandbox account, and `interact.py` makes one sandbox account notify another.
See `tests/e2e/README.md`.

### Translations

Source strings are English (en-GB). The post window, the notification texts and the
command-line output are translated with gettext; Scottish Gaelic (`gd`) is the first language. The
catalogues are `po/*.po`, the template is `po/atmosphere-desktop.pot`, the
sources that contain strings are listed in `po/POTFILES`, and the languages in
`po/LINGUAS`. `make install` puts the compiled catalogues under `share/locale`
in the prefix. A run from a source checkout can read catalogues from another
directory set in `ATMOSPHERE_DESKTOP_LOCALEDIR`, laid out as
`LANG/LC_MESSAGES/atmosphere-desktop.mo`. Messages follow your locale (`LANG`
or `LC_MESSAGES`). `LANGUAGE` is a preference list that is used only with an
installed locale such as `en_GB.UTF-8`, not with `C` or `C.UTF-8`, so
`LANGUAGE=gd LANG=en_GB.UTF-8` shows Scottish Gaelic where it is translated.

To add a language, for example `fr`:

```sh
echo fr >> po/LINGUAS                              # then keep the list sorted
meson setup builddir && meson compile -C builddir atmosphere-desktop-pot
cp po/atmosphere-desktop.pot po/fr.po               # or msginit with --locale=fr
# translate po/fr.po, then check it:
msgfmt --check --output-file=/dev/null po/fr.po
```

Set the `Plural-Forms` header for the language. A string you are unsure of
can be marked `fuzzy`; gettext then falls back to English for it.

When a string changes or is added in the source, run
`meson compile -C builddir atmosphere-desktop-update-po` to merge the template
into every `.po` file. `make check` fails if the template is out of date
(`meson compile atmosphere-desktop-pot`) or a `.po` file does not compile.
Translations are kept as files in this repository, through pull requests; no
hosted service is used yet.

## Support

If you find this project useful, consider supporting its development:

[![Ko-fi](https://img.shields.io/badge/Ko--fi-F16061?style=for-the-badge&logo=ko-fi&logoColor=white)](https://ko-fi.com/ewancroft)
[![GitHub Sponsors](https://img.shields.io/badge/GitHub%20Sponsors-30363D?style=for-the-badge&logo=github&logoColor=white)](https://github.com/sponsors/ewanc26)
[![Liberapay](https://img.shields.io/badge/Liberapay-A60000?style=for-the-badge&logo=liberapay&logoColor=white)](https://liberapay.com/ewanc26/)

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) for the workflow and the checks required before opening a pull request.

## Licence

AGPL-3.0

Copyright (C) 2026 Ewan Croft (ewanc26).

Bluesky and AT Protocol are trademarks of Bluesky Social PBC; see [TRADEMARKS.md](TRADEMARKS.md).
