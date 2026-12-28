# Sirinia — Structured MPD Integration Plan

> Branch `feature/continuous-mpd-integration`. Sequenced from the user's
> hands-on findings in another MPD client, mapped onto
> `MPD_INTEGRATION_RESEARCH.md` (the subagent report). The connection
> helper (first-launch setup dialog + endpoint settings, §4.0 of the
> research doc) is **done and accepted**; this plan starts after it.

## 0. User findings driving this plan

1. **Server-side (stored) playlists are the cross-device feature.**
   A playlist created on MPD itself is visible and playable from every
   client connected to that server — phone, other desktop players,
   Sirinia. Local-only playlists (Phase 9 prototype) cannot do this.
2. **Controlling the current output device from the playback UI is
   essential.** If you can't switch/route outputs where the transport
   controls are, you leave the app to `mpc` every time you change
   speakers/headphones/stream destinations.

## 1. Evaluation of the proposed order

**Playlists → outputs button → HTTP streaming → research backlog.**
Endorsed, with this dependency logic:

- **Playlists first** because it is pure protocol (no server config
  needed), stored playlists are shared by construction, and it removes
  the "experimental" stigma with real management features rather than
  just unhiding a read-only browser. It also immediately pays off in
  the multi-client setup the user already has.
- **Outputs button second** because the backend already exists
  (`fetchOutputs`/`setOutputEnabled` worker jobs, currently only in
  Settings → Playback) — this phase is UI-only and small, and it is a
  hard prerequisite for Phase C's UX (toggling the `httpd` stream
  output must be one click from the bar).
- **HTTP streaming third** because its client-side pieces split into
  "toggle what the server already offers" (needs Phase B) and
  "document/guide the server-side `mpd.conf` block" (needs the user's
  own working httpd setup as the reference). The user's server already
  has an `httpd` output (port 8000) from the earlier session, so
  verification can happen against a real setup.
- **Research backlog last**: `idle`, error classification/backoff,
  queue ids — they make A–C robust across clients but don't block
  their value.

Two semantics worth stating plainly, because the plan relies on them:

- **Outputs are independent toggles, not radio buttons.** MPD happily
  plays to PipeWire *and* the httpd stream simultaneously; the UI
  must use switches/checkboxes, never exclusive selection.
- **A streaming output's URL is server configuration, not protocol
  data.** Over TCP the client cannot read `mpd.conf` (`config` is
  local-socket-only). Sirinia can toggle and label the `httpd` output;
  the URL itself comes from the server's config (documented, see C1).

## 2. Phase A — Complete playlist integration (drop "experimental")

> **Status (2026-12-25): implemented, uncommitted; user-verified.**
> All of A1–A3 plus sandbox protocol probes and a gated worker
> integration test (`tests/test_mpd_playlists.cpp`, 23 checks green
> against the sandbox). Follow-up hardening also landed: libmpdclient
> floor ≥2.23 (`playlistlength` counts), sort by tracks/modified,
> visible mutation-result errors, and live cross-client sync via an
> `idle stored_playlist` subscription with metadata reconciliation.
> Decisions taken in implementation: in-playlist reorder included;
> no automatic missing-entry replacement (heuristic rejected).

Goal: Playlists become a first-class, fully managed destination.
Create a playlist in Sirinia, hear it on another device.

### A1. De-experimentalize
- Visible by default (remove the in-memory-only default-hide in
  `application.cpp`); an explicitly saved `sidebar.hidden` choice is
  still respected.
- Remove "(experimental)" from the sidebar tooltip, page subtitle,
  and Settings → Sidebar copy/caption.

### A2. Management backend (worker jobs + mock parity, like every job)
libmpdclient 2.28 wraps the whole stored-playlist command set
(`playlist.h`): `mpd_run_playlist_add[_to]`, `playlist_delete[_range]`,
`playlist_move[_range]`, `playlist_clear`, `mpd_run_rm`,
`mpd_run_rename`, `mpd_run_save[_queue]` (create/append/replace).
New/changed jobs:
- `CreatePlaylist{name}` — empty playlist (create + no tracks yet;
  MPD creates on first add/save, so creation = `playlistadd`-free
  path via save of empty queue is wrong — use the dedicated create
  semantics the library exposes and verify against sandbox).
- `DeletePlaylist{name}`, `RenamePlaylist{old,new}` (protocol has
  `rename` — verified in headers).
- `AddTracksToPlaylist{name, uris}` (append; `playlistadd` per URI,
  resilient like `appendUrisToQueue` — skip bad URIs, keep going).
- `RemovePlaylistTracks{name, positions}` (`playlistdelete` by
  position; note positions are *within the playlist*).
- `MovePlaylistTrack{name, from, to}` (`playlistmove`) — include if
  cheap alongside remove; same UX family.
- `SaveQueueAsPlaylist{name, mode}` (`save` create/append/replace
  from the current queue) — the headline cross-device gesture.
- After any mutation: reload the playlist list (and the open detail
  if it's the affected playlist) so Sirinia reflects its own writes;
  other clients' writes appear on reload (idle arrives in Phase D).

Libmpdclient floor note: `save` create/append/replace **modes** need
≥2.22 runtime semantics (meson floor is ≥2.20). Either bump the floor
to 2.22 in this phase or implement modes via older equivalents
(clear+add for append/replace). Decision needed (see §6).

### A3. UI
- **Playlists page**: "New playlist…" header action → name prompt
  (small modal input dialog, same overlay pattern as the setup
  dialog; reusable for save-as-queue and rename).
- **Playlist menus** (row/tile ⋯): keep Play/Add to queue (existing),
  add Rename / Delete (delete behind the two-step confirm pattern
  already used by Queue Clear).
- **Playlist detail page**: header actions — Add current queue…
  (save modes), Clear playlist (confirm); track ⋯ menu gains
  Remove from playlist; Delete key removes the focused track
  (playlist-detail analogue of queue Delete).
- **"Add to playlist…"** in track/album/artist menus (alongside
  Add to queue): opens the new playlist as a picker menu; entries =
  existing playlists + "New playlist…". Reuses the entity-menu
  system; no new windowing needed beyond a second-level list.
- **Queue page**: "Save queue as playlist…" (name prompt + mode
  choice create/append/replace) — the other headline gesture.
- Mock mode mirrors all of the above (mock playlist store mutations).

### Acceptance
- Create/rename/delete/add/remove/save-as-queue from Sirinia are
  visible in a second client (`mpc lsplaylists`, the other player)
  without restarting anything server-side; playing the playlist on
  the second device works; Sirinia's list refreshes after its own
  mutations; mock mode passes the same gestures offline.

## 3. Phase B — Outputs ("devices") button in the playback bar

> **Status (2026-12-25): implemented, uncommitted** (on top of
> `5288793`). Click-toggle popup above the bar with independent
> per-output switches, refreshed in place from `OutputsUpdate`;
> Settings → Playback keeps its toggles on the same state/job. The
> outputs list is server truth (no persisted destination, no mode
> presets): an `idle output` subscription keeps Sirinia's cache fresh
> when other clients change outputs. Manual click-through pending
> user verification.

Goal: the list of MPD server outputs one click from the transport.

- New bar button (next to the volume button), glyph for output/engine
  (e.g. `device-speaker`/`server` — final glyph at implementation).
  **Click-toggles** a small popup anchored above the bar, following
  the volume-popup pattern (anchored, dismisses on outside click/Esc).
- Popup rows: output **name** + plugin caption (`pulse`, `httpd`,
  `alsa`, …), each with an independent **toggle switch** wired to the
  existing `setOutputEnabled` job. Multi-enable is the point:
  local device + stream can be on together.
- Refresh on open (`loadOutputs` job exists); loading/error/empty
  states; mock outputs in mock mode (already stubbed).
- Settings → Playback keeps its (now redundant but harmless) toggles
  or defers to the popup — decide in implementation; one source of
  truth is the job + `m_audioOutputs` state either way.

### Acceptance
- From the bar alone: mute the local output (playback continues
  silently to remaining outputs), re-enable it; `mpc outputs` in a
  second client shows the same state; mock mode toggles work.

## 4. Phase C — HTTP streaming integration

> **Status (2026-12-28): implemented and merged to master.**
> C1: stream outputs (`httpd`/`shout`) are labeled "HTTP stream" in
> the devices popup and Settings → Playback, with a URL hint built
> from the endpoint host plus `mpd.streamPort` (default 8000) /
> `mpd.streamPath` (default `mpd.flac`) settings — editable in
> Settings → MPD (Enter saves), skipped for socket endpoints; the
> hint is documented as configuration, not discovery. Local
> listening (the control-and-listen flow): with a stream output
> enabled server-side and Settings → Playback → "Play stream
> locally" on (opt-in, off by default; mpv is an optional runtime
> dependency, spawned as a subprocess with IPC load-recovery),
> Sirinia plays the server's stream on this machine while
> transport/queue/seek stay on MPD. Sirinia never toggles server
> outputs automatically; the stream is a broadcast all listeners
> share, lagging by the encoder buffer. The earlier Queue →
> "Add stream URL…" inbound UI was removed as irrelevant to this
> flow (worker-level URL playback remains). Settings → MPD edits
> the connection inline (one connection-string field + password;
> empty = `localhost:6600`) with a non-destructive Test probe and
> a separate Apply. The in-player volume button/popup was removed
> — loudness is per-app in PipeWire (MPRIS volume retained).
> C3: sandbox httpd support (`MPD_SANDBOX_HTTPD=1`, flac) plus the
> gated suite (42 checks: stream byte fetch/`fLaC` magic, endpoint
> probe, repeat-mode round trips) green against the sandbox, and
> verified live against local and remote (MacBook LAN) servers.

Two different directions, both "HTTP streaming"; keep them distinct
in UI copy.

### C1. Outbound: our playback → stream (the `httpd`/`shout` output)
- The `httpd` output appears in the Phase B popup like any output;
  recognize plugin `httpd`/`shout` and label it as a stream
  destination (caption hints the URL format is server-configured,
  e.g. `http://<server>:8000/…`).
- Docs: a short "Streaming with MPD" section (README or docs/) with
  the `mpd.conf` `httpd`/`shout` block snippets — explicitly marked
  "on the MPD machine, then restart mpd" — using the user's working
  local setup (port 8000) as the example.
- Note the lazy-bind behavior: the stream port opens when playback
  opens the output, so "no listener yet" ≠ broken (observed in the
  Dec 21 session).

### C2. Inbound: play a stream URL in the queue
- "Add stream URL…" action (Queue page header and/or track menu):
  prompt for an `http(s)://` URL, `add` it to the queue (server curl
  input plugin handles it — verified present locally), optionally
  play immediately following Play semantics.
- Stream tracks have no meaningful duration seek; ensure the bar
  degrades gracefully (research §4.5/§4.7 already flags this).

### C3. End-to-end verification (with the user's real server)
- Enable local + `httpd` outputs from Sirinia's popup, play a track,
  receive audio on a second device (`mpv`/VLC/phone at the stream
  URL); toggle `httpd` off from Sirinia → stream stops.
- Open item from Dec 21: FLAC stream delivered only ~996 bytes in 6 s
  in that session's test — server-side encoder/format pacing to
  re-check during C3 (mpd.conf territory, not client code).

### Acceptance
- Stream audible on a LAN second device while Sirinia controls
  playback; toggling from Sirinia starts/stops it; a pasted radio
  URL plays in the queue; docs snippet reproduces the setup on a
  fresh server.

## 5. Phase D — Return to the subagent report backlog

In research-doc priority order (§4.1–§4.6, §4.8):
1. **§4.1** Disconnect/error state machine: classified errors
   (wrong password vs refused vs timeout), `status.error` plumbing,
   reconnect backoff, mock auto-recovery.
2. **§4.2** `idle` subscription (second connection) + `plchanges`
   diffs — replaces 1 Hz full-queue polling; cross-client queue
   changes become instant. (The `stored_playlist` slice already
   landed with Phase A follow-up hardening: idle-triggered targeted
   metadata sync plus periodic reconciliation.)
3. **§4.3** Id-based queue ops + command lists (correctness under
   concurrent clients; stale "no add-at-position" workaround).
4. **§4.4** Library strategy: `update` vs `rescan` UX and the
   `listallinfo` whole-DB question.
5. **§4.5** Reflection/diagnostics (stats, commands, decoders,
   per-output attributes).
6. **§4.6** Stickers (server-side favorites/ratings — supersedes the
   local-storage Phase 9 prototype), then **§4.8** partitions.

Phase 0 of the research plan (sandbox MPD harness on port 16600)
should land before or alongside Phase A testing.

## 6. Decisions needed from the user

1. **libmpdclient floor**: bump meson `>=2.20` → `>=2.22` for `save`
   modes, or emulate append/replace with older commands? (Only
   affects the save-as-playlist mode choice.)
2. **Name prompt UX**: modal input dialog (setup-dialog pattern) for
   new/rename/save-as — assumed yes unless you want inline editing.
3. **Playlist detail scope**: include in-playlist reorder (move)
   in Phase A, or defer to after remove/add proves out?
4. **Outputs popup trigger**: click-toggle (assumed, per "togglable
   like the audio button") vs hover like volume — click assumed.
5. **Stream URL (C2)**: in this phase, or defer until C1/C3 verified?
6. **Commit cadence**: commit the finished connection-helper bundle
   to this branch first (recommended), then land A/B/C as separate
   commits; version PATCH bump on merge to master as usual.

## 7. Cross-cutting rules (unchanged)

- Every new worker job gets mock parity; `meson test` stays green;
  destructive tests run against the sandbox (port 16600), never the
  user's real library/queue.
- Play = replace queue with context; Add-to-queue = append only;
  playlist mutations never touch the queue except explicit
  Play/Add-to-queue actions.
- Semantic `ColorRole`s only; `lib/` untouched.
