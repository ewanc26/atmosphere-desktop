# C port test map

Every Python behaviour test in `tests/test_*.py` mapped to the C test that asserts
the same behaviour. The Python tests were deleted with the Python code in the
C-only PR, so this map is the record of what they covered and what is left.
The 19 rows with no C test are accepted as deferred and tracked: 13 handle
cases in #85 (blocked on ewanc26/wolfram#373) and 6 poller cases in #86.
Each row was made by reading the Python test body and the C test body (for the
C side, the assertions were read in full for the atproto, cli, oauth, wolfram,
links, post, sync and notify poll, hold and state tests, and checked by grepping
the assertions for media, session, search, composer and the notify D-Bus and
quiet-hour tests). Names alone were not used as evidence.

Status values:

- `covered: <C test>` - an existing C test asserts the same behaviour.
- `added: <C test>` - a C test added in this change asserts it.
- `deferred: <reason>` - no C test yet. The reason says what blocks it. Accepted
  before the Python tests were deleted, and tracked in #85 or #86.
- `goes with the Python deletion: <reason>` - the behaviour exists only in the
  Python code (a ctypes wrapper, an absence probe, or a Python-only helper with no
  C caller). Nothing in C can lose it.

C test names are `/<suite>/<path>` as registered with `g_test_add*`. Suites are
the Meson test names in `meson.build` (`C oauth`, `C atproto`, and so on).

## Summary

| Python file | Tests | Covered (existing or added) | Goes with the Python deletion | Deferred |
|---|---:|---:|---:|---:|
| `tests/test_atproto.py` | 40 | 30 | 1 | 9 |
| `tests/test_cli.py` | 14 | 6 | 1 | 7 |
| `tests/test_desktop.py` | 70 | 68 | 0 | 2 |
| `tests/test_oauth.py` | 13 | 13 | 0 | 0 |
| `tests/test_sync.py` | 35 | 33 | 1 | 1 |
| `tests/test_wolfram.py` | 14 | 12 | 2 | 0 |
| **Total** | **186** | **162** | **5** | **19** |

Of the 162 covered rows, 22 are `added:`: 11 from the previous change and 11
from the change that closed the raw-socket, TLS, directory, nonce, Bearer,
status text and logout cases. Two more covered rows
(`/cli/config/legacy-file-is-read` and `/sync/prepare-image/converts-and-scales`)
extend an existing C test with a new one, and are marked `covered` with the new
test named.

The 19 deferred rows are: 13 handle (DNS seam, tracked in #85) and 6 poller and daemon (`cli.c`, tracked in #86).

Deferred, by blocker:

- **libwolfram DNS seam (needs a Wolfram change):** the handle half of resolution
  (`resolve`, `resolve_handle`, the resolver fallback, the well-known fallback),
  `resolve_did` with a handle claim, the DNS error kinds, the two skipped cases in
  `tests/c/test_cli.c`, and the sync handle label. libwolfram resolves a handle by
  DNS TXT and well-known before any resolver. Nothing in C may work around it.
  The Wolfram issue for a DNS seam is ewanc26/wolfram#373; the 13 cases are tracked
  in #85.
- **Raw-socket transport (done):** a truncated body, a drip-fed body and an
  unresponsive server are `AM_FAKE_RAW_*` modes of `am-fake-server`. The app's 60 s
  deadline is a constant, so the drip-feed and unresponsive cases call libwolfram
  with a 1 s deadline, the same client setup otherwise.
- **TLS (done):** `did:web` with a port and TLS failure use the TLS fake with
  throwaway certificates (`am_test_make_certificate` in `tests/c/am-test-util.h`).
- **`cli.c` poller and daemon wiring (blocked, not done):** the notification poller
  (`daemon_poll`, `Poller`, `open_session`) and the daemon's Do Not Disturb wiring are
  static in `cli.c`. Reaching them needs the poller state exported, a keyring and a
  local PDS session, a Do Not Disturb source and `am_notify_poll` together. That is a
  refactor larger than the small seam the task allowed, so the six rows stay blocked
  until #86 makes the poller testable.

---

## `tests/test_atproto.py`

| Python test | Status |
|---|---|
| `Parsing.test_blob_ref` | covered: `/atproto/profile/fields`, `/atproto/profile/legacy-blob-cid`, `/atproto/profile/wrong-types-ignored` (the helper is reached through `am_atproto_profile`) |
| `Parsing.test_pds_must_be_https` | covered: `/atproto/resolve/pds-must-be-https`. The Python-only non-object inputs (`None`, a bare string) are JSON types the C parser never sees |
| `Parsing.test_cid_check` | covered: `/atproto/cid/check` |
| `Parsing.test_did_web_with_port` | added: `/atproto/tls/did-web-with-port` (a `did:web` with a port, over TLS to the local fake with a throwaway certificate; the identifier uses `127.0.0.1`, not `localhost`, so no name lookup is needed). The refusal of a `did:web` with a path is `/atproto/resolve/did-web-path-refused-no-request` |
| `Resolution.test_handle_both_ways` | deferred: handle lookup, libwolfram DNS seam. The DID half is `/atproto/resolve/did-reads-handle-and-pds` |
| `Resolution.test_handle_not_claimed_by_did` | deferred: the refusal happens on a handle input, which goes through DNS first |
| `Resolution.test_dns_only_handle_falls_back_to_resolver` | deferred: libwolfram DNS seam |
| `Resolution.test_well_known_with_junk_falls_back` | deferred: libwolfram well-known lookup, DNS seam |
| `Resolution.test_resolver_returning_junk` | deferred: the resolver is reached only after the DNS step, DNS seam |
| `Resolution.test_tombstoned_did` | covered: `/atproto/resolve/tombstoned-did-is-lasting` |
| `Resolution.test_doc_id_mismatch` | covered: `/atproto/resolve/doc-id-mismatch-refused` |
| `Resolution.test_invalid_input` | covered: `/atproto/resolve/invalid-input-no-request` |
| `Profiles.test_fields` | covered: `/atproto/profile/fields` |
| `Profiles.test_wrong_types_are_ignored` | covered: `/atproto/profile/wrong-types-ignored` |
| `Profiles.test_no_profile_record_on_active_account` | covered: `/atproto/profile/no-record-active-account` |
| `Profiles.test_deactivated_account_is_temporary_not_empty` | covered: `/atproto/profile/inactive-is-not-empty` (all four statuses) |
| `Profiles.test_repo_gone_from_pds_is_temporary` | covered: `/atproto/profile/repo-gone-is-inactive` |
| `Profiles.test_pds_without_getrepostatus_is_temporary` | covered: `/atproto/profile/no-getrepostatus-is-inactive` |
| `Profiles.test_server_errors_are_temporary` | covered: `/atproto/profile/server-errors-temporary` |
| `Profiles.test_other_errors_are_lasting` | covered: `/atproto/profile/other-errors-lasting` |
| `Profiles.test_avatar_must_match_cid` | covered: `/atproto/avatar/must-match-cid` |
| `Profiles.test_avatar_from_deactivated_repo` | covered: `/atproto/avatar/deactivated-repo-inactive` |
| `Options.test_empty_resolver_disables_fallback` | deferred: observable only through a handle lookup (DNS seam). `cli.c` picks the resolver with the same rule |
| `Options.test_no_resolver_means_well_known_only` | deferred: handle lookup, DNS seam |
| `Transport.test_ok` | covered: `/atproto/profile/fields` (the success path of the same request) |
| `Transport.test_temporary_statuses` | added: `/atproto/transport/temporary-statuses` (408, 429, 500, 502, 503, 504, and a 502 with an HTML page) |
| `Transport.test_lasting_statuses_carry_xrpc_error` | added: 401, 403 and 410 are `/atproto/transport/lasting-statuses-keep-xrpc-error`; 400 and 404 are `/atproto/transport/lasting-400-and-404-xrpc-error`, reached through a DID lookup, the one call that passes a refusal to the caller (a profile reads 400 and 404 as "no record"). C keeps the status, not the XRPC error name, for a DID lookup |
| `Transport.test_truncated_body_is_temporary` | added: `/atproto/transport/truncated-body-temporary` (a raw-socket fake, `AM_FAKE_RAW_TRUNCATED`, through `am_atproto_profile`) |
| `Transport.test_drip_feed_hits_deadline` | added: `/atproto/transport/drip-feed-hits-deadline` (raw-socket fake, one byte every 100 ms). The app's 60 s deadline is a constant, so the test calls libwolfram with the same client setup and a 1 s total deadline, and checks that `WF_ERR_NETWORK` came after the deadline and not a stall abort |
| `Transport.test_unresponsive_server_times_out` | added: `/atproto/transport/unresponsive-server-times-out` (raw-socket fake that never answers; the same 1 s libwolfram deadline as the drip-feed case) |
| `Transport.test_oversized_response_is_refused` | added: `/atproto/transport/oversized-response-temporary` |
| `Transport.test_garbage_and_non_object_json` | covered: `/atproto/profile/non-object-json-lasting` (`not json` and `[1, 2]`) |
| `Transport.test_connection_refused_is_temporary` | added: `/atproto/transport/connection-refused-temporary` |
| `Transport.test_post_sends_json_and_bearer` | added: `/session/call/procedure-sends-json-and-bearer` (in `tests/c/test_session.c`: a procedure call with a JSON body carries `Authorization: Bearer` and `Content-Type: application/json`) |
| `Transport.test_empty_procedure_posts_an_empty_object` | goes with the Python deletion: `json_request(data=b"")` is the Python transport helper. The C POST path always has a body (`am_call_body_json`); an empty-body POST has no caller in C |
| `Transport.test_dpop_nonce_is_reported_on_errors` | added: `/oauth/call/nonce-on-error-is-kept`. The test uses a 403, which is returned to the caller; libwolfram retries a 401 that carries a nonce, so the 401 case would succeed on retry instead of returning the error. The next proof carries the nonce from the error reply |
| `ErrorClasses.test_unknown_host_is_lasting` | deferred: DNS (`getaddrinfo`) classification, DNS seam |
| `ErrorClasses.test_offline_kinds_are_temporary` | deferred: the DNS kinds need a DNS seam. Connection refused is covered by `/atproto/transport/connection-refused-temporary` |
| `ErrorClasses.test_tls_failure_is_lasting` | added: `/atproto/tls/failure-is-lasting` (server certificate not trusted by the client; `AM_ERROR_PROFILE`, not temporary, and no request reaches the fake) |
| `ErrorClasses.test_status_errors` | added: 404 is `/atproto/transport/lasting-400-and-404-xrpc-error`. 503 and 403 are covered (`/atproto/transport/temporary-statuses`, `/atproto/profile/other-errors-lasting`) |

## `tests/test_cli.py`

| Python test | Status |
|---|---|
| `RequiresWolfram.test_missing_library_is_a_clear_config_error` | goes with the Python deletion: the absence probe. libwolfram is a build-time dependency in Meson, so the C binary cannot start without it |
| `SetCommand.test_did_needs_no_handle_lookup` | added: `/cli/set/did-needs-no-handle-lookup` (a local PLC fake; one request, for the DID document) |
| `SetCommand.test_handle_is_resolved_when_possible` | deferred: DNS seam. Skipped in C as `/cli/handle/is-resolved-when-possible` |
| `SetCommand.test_unresolvable_handle_asks_for_did` | deferred: the syntax refusal is covered (`/cli/handle/unresolvable-asks-for-did`). The branch for a DNS failure needs the DNS seam |
| `SetCommand.test_handle_lookup_offline_is_temporary` | deferred: DNS seam. Skipped in C as `/cli/handle/lookup-offline-is-temporary` |
| `SetCommand.test_legacy_config_is_still_used` | covered: `/cli/config/path` (the legacy path) and added `/cli/config/legacy-file-is-read` (the value is read) |
| `SetCommand.test_malformed_did` | covered: `/cli/set/refuses-unsupported-did` (`did:key:`, `did:plc:` and `did:plc:short`, with no request) |
| `NotificationSettings.test_types_are_saved_and_reported` | added: `/cli/notifications/status-text` (the status text, captured from a trapped child). The saved value and exit codes are `/cli/notifications/types` |
| `NotificationSettings.test_bad_type_arguments_are_refused` | covered: `/cli/notifications/bad-arguments` (exit codes, and no config is written) |
| `NotificationSettings.test_poller_holds_for_the_daemon_but_not_for_check` | blocked: the poller and daemon wiring are static in `cli.c`. A test needs `daemon_poll`, the `Poller` state and `open_session` exported, a session (keyring plus a local PDS), the Do Not Disturb state and `am_notify_poll` together. That is more than a small seam, so it is not done here (see the cli.c blocker) |
| `NotificationSettings.test_poller_passes_on_the_settings_saved_since_it_started` | blocked: the poller and daemon wiring are static in `cli.c`. A test needs `daemon_poll`, the `Poller` state and `open_session` exported, a session (keyring plus a local PDS), the Do Not Disturb state and `am_notify_poll` together. That is more than a small seam, so it is not done here (see the cli.c blocker) |
| `NotificationSettings.test_daemon_asks_the_notifier_about_do_not_disturb` | blocked: the poller and daemon wiring are static in `cli.c`. A test needs `daemon_poll`, the `Poller` state and `open_session` exported, a session (keyring plus a local PDS), the Do Not Disturb state and `am_notify_poll` together. That is more than a small seam, so it is not done here (see the cli.c blocker) |
| `NotificationSettings.test_logout_and_unlink_erase_held_notifications` | covered: `unlink` is `/cli/unlink/clears-notification-state`. `logout` is added: `/cli/keyring/logout-erases-held-notifications`, which runs in the `C cli keyring` Meson test on a private bus with a throwaway gnome-keyring (`tests/c/private-bus.sh --keyring`). Without the keyring it skips |
| `NotificationSettings.test_daemon_sees_changes_and_keeps_the_last_good_config` | blocked: the poller and daemon wiring are static in `cli.c`. A test needs `daemon_poll`, the `Poller` state and `open_session` exported, a session (keyring plus a local PDS), the Do Not Disturb state and `am_notify_poll` together. That is more than a small seam, so it is not done here (see the cli.c blocker) |

## `tests/test_desktop.py`

| Python test | Status |
|---|---|
| `Links.test_post` | covered: `/links/post` |
| `Links.test_profile_and_handle` | covered: `/links/profile-and-handle` |
| `Links.test_lists_feeds_starter_packs` | covered: `/links/lists-feeds-starter-packs` |
| `Links.test_other_records_go_to_record_viewer` | covered: `/links/other-records-record-viewer` |
| `Links.test_web_plus_at_and_custom_client` | covered: `/links/web-plus-at-and-custom-client` |
| `Links.test_rejects_junk` | covered: `/links/rejects-junk` |
| `Links.test_browser_and_chat_cleanup_before_wolfram` | covered: `/links/browser-cleanup` |
| `Links.test_space_links_parse_but_have_no_web_address` | covered: `/links/space-links` (and the binding-level parse in `/wolfram/identifiers/space-uri-parts`) |
| `Links.test_open_refuses_non_https` | covered: `/links/open-refuses-non-https` |
| `Graphemes.test_counts` | covered: `/post/graphemes` |
| `Facets.test_link_mention_tag_with_byte_offsets` | covered: `/post/facets/link-mention-tag` |
| `Facets.test_unresolvable_mention_stays_plain` | covered: `/post/facets/unresolvable-mention-stays-plain` |
| `Facets.test_no_facets_inside_links` | covered: `/post/facets/none-inside-links` |
| `Facets.test_balanced_brackets_kept` | covered: `/post/facets/balanced-brackets` |
| `Facets.test_numeric_and_email_not_tags_or_mentions` | covered: `/post/facets/numeric-and-email` |
| `Media.test_png_text_and_exif_removed` | covered: `/media/png/text-and-exif-removed` |
| `Media.test_jpeg_exif_and_comment_removed` | covered: `/media/jpeg/exif-and-comment-removed` |
| `Media.test_orientation` | covered: `/media/orientation` |
| `Media.test_prepare_upright_jpeg_needs_no_pixbuf` | covered: `/media/prepare/upright-jpeg-needs-no-pixbuf` |
| `Media.test_truncated` | covered: `/media/truncated-is-refused` |
| `Sessions.test_login_stores_password_and_tokens` | covered: `/session/login/stores-password-and-tokens` |
| `Sessions.test_wrong_password` | covered: `/session/login/wrong-password-refused` |
| `Sessions.test_main_password_with_2fa_is_explained` | covered: `/session/login/two-factor-is-auth` |
| `Sessions.test_not_signed_in` | covered: `/session/open/not-signed-in-refused` |
| `Sessions.test_expired_token_is_refreshed_once` | covered: `/session/call/expired-token-refreshed-once` |
| `Sessions.test_dead_refresh_token_falls_back_to_password` | covered: `/session/call/dead-refresh-token-falls-back-to-password` |
| `Sessions.test_appview_proxy_header` | covered: `/session/call/appview-proxy-header` |
| `Sessions.test_session_for_wrong_account_refused` | covered: `/session/login/wrong-account-refused` |
| `Publishing.test_text_post` | covered: `/post/publish/text` |
| `Publishing.test_image_post_strips_metadata_and_sets_aspect_ratio` | covered: `/post/publish/image-strips-metadata` |
| `Publishing.test_limits` | covered: `/post/validate/limits`, `/post/publish/too-long-is-not-sent` |
| `Publishing.test_300_graphemes_of_emoji_allowed` | covered: `/post/validate/300-emoji-graphemes` |
| `Notifications.test_first_run_sets_cursor_without_showing` | covered: `/notify/poll/first-run-sets-cursor` |
| `Notifications.test_first_run_with_no_notifications_still_shows_the_first_ones` | covered: `/notify/poll/first-run-empty-shows-next` |
| `Notifications.test_only_new_shown_once` | covered: `/notify/poll/only-new-shown-once` |
| `Notifications.test_is_read_is_ignored` | covered: `/notify/poll/is-read-ignored` |
| `Notifications.test_like_links_to_liked_post_without_body` | covered: `/notify/poll/like-links-to-liked-post` |
| `Notifications.test_burst_is_summarised` | covered: `/notify/poll/burst-summarised` |
| `Notifications.test_junk_ignored` | covered: `/notify/poll/junk-ignored` |
| `Notifications.test_failure_part_way_does_not_repeat_shown_ones` | covered: `/notify/poll/failure-part-way-does-not-repeat` |
| `Notifications.test_offline_keeps_cursor` | covered: `/notify/poll/offline-keeps-cursor` |
| `Notifications.test_muted_type_is_skipped_but_cursor_advances` | covered: `/notify/poll/muted-type-skipped` |
| `Notifications.test_only_a_json_false_mutes` | covered: `/notify/muted/only-json-false-mutes` |
| `Notifications.test_held_notifications_come_out_as_one_quiet_summary` | covered: `/notify/hold/one-quiet-summary` |
| `Notifications.test_one_held_notification_comes_out_as_itself` | covered: `/notify/hold/one-comes-out-as-itself` |
| `Notifications.test_long_hold_counts_everything_but_keeps_only_the_latest` | covered: `/notify/hold/long-hold-keeps-latest` |
| `Notifications.test_failed_summary_keeps_what_was_held` | covered: `/notify/hold/failed-summary-keeps-held` |
| `Notifications.test_drop_discards_instead_of_holding` | covered: `/notify/hold/drop-discards` |
| `Notifications.test_arrivals_after_the_last_hold_check_belong_to_the_hold` | covered: `/notify/hold/arrivals-belong-to-hold` |
| `Notifications.test_drop_covers_arrivals_after_the_last_hold_check` | covered: `/notify/hold/drop-covers-arrivals` |
| `Notifications.test_an_old_hold_does_not_drop_later_arrivals` | covered: `/notify/hold/old-hold-does-not-drop` |
| `Notifications.test_hold_is_recorded_even_when_the_check_fails` | covered: `/notify/hold/recorded-when-check-fails` |
| `Notifications.test_type_muted_after_being_held_is_left_out` | covered: `/notify/hold/muted-after-held-left-out` |
| `Notifications.test_do_not_disturb_reads_the_notification_server` | covered: `/notify/dbus/dnd-inhibited-property`, `/notify/dbus/dnd-server-information` |
| `Notifications.test_urgency_hint_is_sent` | covered: `/notify/dbus/urgency-hint` |
| `Notifications.test_held_count_without_items_is_ignored` | covered: `/notify/hold/count-without-items-ignored` |
| `Notifications.test_quiet_hours` | covered: `/notify/quiet-hours/window` |
| `Notifications.test_unusable_quiet_hours_are_off` | covered: `/notify/quiet-hours/unusable-is-off` |
| `Notifications.test_do_not_disturb_detection` | covered: `/notify/dnd/detection` |
| `Notifications.test_urgency` | covered: `/notify/urgency` |
| `Search.test_only_at_prefixed_queries_leave_the_machine` | covered: `/search/query-from/python-cases`, `/search/query-from/list-form`, `/search/query-from/characters-and-whitespace`, `/search/query-from/rejects-bad-input` |
| `Search.test_search_caches_and_filters` | covered: `/search/search/request-and-filter` (the cache is checked with `am_searcher_lookup`), `/search/title-and-subtitle` |
| `Search.test_search_offline_is_empty` | covered: `/search/search/failures-are-empty` |
| `Composer.test_split_files` | covered: `/composer/split-files` |
| `DaemonPoller.test_locked_keyring_and_offline_are_temporary_then_recover` | blocked: the poller and daemon wiring are static in `cli.c`. A test needs `daemon_poll`, the `Poller` state and `open_session` exported, a session (keyring plus a local PDS), the Do Not Disturb state and `am_notify_poll` together. That is more than a small seam, so it is not done here (see the cli.c blocker) |
| `NotificationState.test_a_different_account_starts_afresh` | covered: `/notify/state/other-account-starts-afresh` |
| `NotificationState.test_state_from_before_accounts_were_recorded_is_adopted` | covered: `/notify/state/pre-account-state-adopted` |
| `NotificationState.test_the_lock_is_free_while_fetching` | covered: `/notify/state/lock-free-during-fetch` |
| `NotificationState.test_a_fetch_in_flight_when_state_is_reset_is_discarded` | covered: `/notify/state/reset-in-flight-discarded` |
| `NotificationState.test_poller_switches_to_a_newly_linked_account` | blocked: the poller and daemon wiring are static in `cli.c`. A test needs `daemon_poll`, the `Poller` state and `open_session` exported, a session (keyring plus a local PDS), the Do Not Disturb state and `am_notify_poll` together. That is more than a small seam, so it is not done here (see the cli.c blocker) |

## `tests/test_oauth.py`

| Python test | Status |
|---|---|
| `LoopbackIdsTests.test_client_id_carries_the_redirect_and_scope` | covered: `/oauth/loopback-ids` |
| `CallbackServerTests.test_the_redirect_parameters_are_returned` | covered: `/oauth/callback/redirect-parameters` |
| `CallbackServerTests.test_other_paths_are_refused` | covered: `/oauth/callback/other-paths-refused` |
| `CallbackServerTests.test_no_redirect_times_out_to_none` | covered: `/oauth/callback/no-redirect-times-out` |
| `OAuthSessionCallTests.test_a_request_uses_dpop_with_the_token_hash` | covered: `/oauth/call/dpop-token-hash` |
| `OAuthSessionCallTests.test_the_nonce_is_retried_and_then_kept` | covered: `/oauth/call/nonce-retried-and-kept` |
| `OAuthSessionCallTests.test_appview_calls_are_proxied_and_others_are_not` | covered: `/oauth/call/appview-proxy` |
| `OAuthSessionCallTests.test_procedures_and_uploads_are_posted` | covered: `/oauth/call/procedures-and-uploads` |
| `OAuthSessionCallTests.test_errors_keep_their_class` | covered: `/oauth/call/errors-keep-their-class` |
| `LogoutTests.test_a_failed_revocation_still_clears_the_local_session` | covered: `/oauth/logout/failed-revocation-clears-session` |
| `SessionDispatchTests.test_a_stored_oauth_session_opens_an_oauth_session` | covered: `/session/open/stored-oauth-opens-oauth` |
| `SessionDispatchTests.test_otherwise_the_app_password_session_opens` | covered: `/session/open/stored-app-password-opens-password` |
| `SessionDispatchTests.test_neither_kind_is_signed_in` | covered: `/session/open/not-signed-in-refused` |

## `tests/test_sync.py`

| Python test | Status |
|---|---|
| `NormalSync.test_first_sync_sets_name_picture_and_face` | covered: `/sync/first-sync` |
| `NormalSync.test_second_sync_is_a_no_op` | covered: `/sync/second-sync-is-a-no-op` |
| `NormalSync.test_new_avatar_cid_replaces_picture` | covered: `/sync/new-avatar-replaces-picture` |
| `NormalSync.test_renamed_handle_is_only_a_label` | deferred: the handle label is verified by `am_atproto_verified_handle`, which resolves the claimed handle through libwolfram DNS (DNS seam) |
| `NormalSync.test_pds_migration_is_followed` | covered: `/sync/pds-migration-followed` |
| `NormalSync.test_dry_run_writes_nothing` | covered: `/sync/dry-run-writes-nothing`, `/sync/dry-run-calls-no-setter` |
| `NormalSync.test_switching_account_starts_afresh` | covered: `/sync/switching-account-starts-afresh` |
| `Drift.test_local_name_and_picture_drift_is_corrected` | covered: `/sync/drift-is-corrected` |
| `Drift.test_icon_deleted_behind_our_back_is_restored` | covered: `/sync/icon-and-face-restored` |
| `Drift.test_face_deleted_is_restored` | covered: `/sync/icon-and-face-restored` |
| `Drift.test_unreadable_icon_is_not_rewritten_every_run` | covered: `/sync/unreadable-icon-not-rewritten` |
| `Drift.test_corrupt_state_file_recovers` | covered: `/sync/corrupt-state-recovers` |
| `AvatarRemoval.test_removed_avatar_clears_only_our_picture` | covered: `/sync/removed-avatar-clears-ours` |
| `AvatarRemoval.test_removed_avatar_keeps_users_own_picture` | covered: `/sync/removed-avatar-keeps-users-picture` |
| `AvatarRemoval.test_no_avatar_ever_leaves_picture_alone` | covered: `/sync/no-avatar-leaves-picture` |
| `AvatarRemoval.test_deactivated_account_clears_nothing` | covered: `/sync/deactivated-clears-nothing` |
| `AvatarRemoval.test_avatar_blob_fetch_failure_changes_nothing` | covered: `/sync/blob-failure-changes-nothing` |
| `Names.test_normalise` | covered: `/sync/normalise-name` |
| `Names.test_comma_name_syncs_and_is_idempotent` | covered: `/sync/comma-name-idempotent` |
| `Names.test_empty_display_name_leaves_real_name` | covered: `/sync/empty-name-keeps-real-name` |
| `Names.test_very_long_name_is_passed_through` | covered: `/sync/very-long-name` |
| `PartialFailure.test_name_refused_picture_still_syncs` | covered: `/sync/name-refused-picture-syncs` |
| `PartialFailure.test_picture_refused_name_still_syncs_and_retries` | covered: `/sync/picture-refused-name-syncs-and-retries` |
| `PartialFailure.test_bad_image_does_not_block_name` | covered: `/sync/bad-image-does-not-block-name` |
| `PartialFailure.test_truncated_image_rejected` | covered: `/sync/truncated-image-rejected` |
| `PartialFailure.test_no_accountsservice_writes_face_only` | covered: `/sync/no-accountsservice-writes-face` |
| `PartialFailure.test_face_is_a_directory` | covered: `/sync/face-is-a-directory` |
| `PartialFailure.test_face_symlink_is_replaced_not_written_through` | covered: `/sync/face-symlink-not-written-through` |
| `PartialFailure.test_existing_face_is_backed_up_once` | covered: `/sync/face-backed-up-once` |
| `PartialFailure.test_read_only_home` | covered: `/sync/read-only-home` |
| `PartialFailure.test_read_only_state_dir` | covered: `/sync/read-only-state-dir` |
| `PartialFailure.test_disk_full_while_saving_state` | covered: `/sync/disk-full-saving-state` |
| `Concurrency.test_second_concurrent_sync_backs_off` | covered: `/sync/concurrent-sync-backs-off` |
| `Images.test_fallback_checks_without_pixbuf` | goes with the Python deletion: `_check_without_pixbuf` is the Python fallback for hosts without GdkPixbuf. GdkPixbuf is a hard build dependency of the C port, so no C path has it. The refusal of non-images is covered by `/sync/prepare-image` |
| `Images.test_pixbuf_converts_and_rejects` | covered: `/sync/prepare-image` (pass-through, truncated and HTML refused) and added `/sync/prepare-image/converts-and-scales` (BMP 2000x1000 becomes a 512x256 PNG) |

## `tests/test_wolfram.py`

| Python test | Status |
|---|---|
| `WolframBindingTests.test_pkce_pair_has_the_right_lengths` | added: `/oauth/pkce/lengths` (and `/oauth/pkce/rfc7636-challenge`). The app has no direct caller: libwolfram makes the pair in `wf_oauth_authorization_begin` |
| `WolframBindingTests.test_dpop_proof_carries_method_uri_and_access_token_hash` | added: `/oauth/dpop/proof-type-iat-and-claims` (the header type, `htm`, `htu`, a fixed `iat` and `ath`) |
| `WolframBindingTests.test_server_metadata_parses_and_rejects_the_wrong_issuer` | added: `/oauth/metadata/server-fixture-and-wrong-issuer` (on `tests/c/fixtures/oauth-authorization-server.json`) |
| `WolframBindingTests.test_loopback_client_metadata_matches_its_client_id` | added: `/oauth/metadata/loopback-client-matches-client-id`. The app's builder (`client_metadata_json`) is static in `oauth.c`, so this checks that libwolfram accepts the document shape the app sends, and refuses another client id |
| `WolframBindingTests.test_unavailable_library_reports_why` | goes with the Python deletion: the absence probe (`available`, `unavailable_reason`). The C stubs (`/wolfram/stubs`) are the only remaining probe |
| `IdentifierSyntax.test_only_plc_and_web_dids_are_supported` | covered: `/wolfram/identifiers/did`. The Python-only non-string inputs (`None`, `42`, a NUL) have no C form |
| `IdentifierSyntax.test_handles` | added: `/wolfram/identifiers/handle` (`Alice.test` added). The `None` input is Python-only |
| `IdentifierSyntax.test_nsids_need_three_segments` | covered: `/wolfram/identifiers/nsid-and-record-key` |
| `IdentifierSyntax.test_record_keys_refuse_dot_and_dot_dot` | covered: `/wolfram/identifiers/nsid-and-record-key` |
| `IdentifierSyntax.test_aturi_parts_splits_authority_collection_and_key` | covered: `/wolfram/identifiers/aturi-parts` |
| `IdentifierSyntax.test_aturi_parts_refuses_what_wolfram_refuses` | covered: `/wolfram/identifiers/aturi-refuses-malformed`. The `None`, `42` and NUL inputs are Python-only |
| `IdentifierSyntax.test_space_uri_parts_reference_and_record` | added: `/wolfram/identifiers/space-uri-parts` (libwolfram directly, with the reference and the record form) |
| `IdentifierSyntax.test_space_uri_parts_refuses_public_and_malformed` | added: `/wolfram/identifiers/space-uri-refuses-public-and-malformed`. The app strips a query and a fragment before it parses (`links.c`), so the raw refusal is pinned here |
| `WolframAbsenceTests.test_missing_library_is_reported_not_raised` | goes with the Python deletion: the absence probe, as above |

Note: the `covered:` rows for `IdentifierSyntax` count the Python-only input
checks as covered, because the same refusals are asserted with C inputs.
