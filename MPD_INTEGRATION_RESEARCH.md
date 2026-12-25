# Sirinia — Deepening the MPD Integration: Research Document

> **Scope / status.** Research only. Branch `feature/continuous-mpd-integration`
> (from `431d698`, version 0.0.2). No code was changed to produce this
> document, `lib/` (vendored noctalia-ui) was not modified, and the
> working tree's other changes were left alone. File references below
> use line numbers verified on this branch at research time.
>
> **Evidence marking.** Statements tagged **[verified-local]** were read
> in this repo, in the installed headers/docs on this machine, or in a
> live probe of the local `mpd` (read-only commands only). Statements
> tagged **[upstream]** come from the upstream documentation sources
> listed in §7. Statements tagged **[inferred/design]** are conclusions
> or proposals of this document, not facts.
>
> **Local system snapshot [verified-local]**
>
> | Item | Value |
> |---|---|
> | libmpdclient | **2.28** (`pkg-config --modversion libmpdclient`; `/usr/include/mpd/version.h`: 2.28.0); `meson.build:23` requires `>=2.20` |
> | `mpd` daemon | **0.25.2** (`mpd --version`); live welcome line `OK MPD 0.25.0` (protocol version) |
> | Local docs present | `/usr/share/doc/mpd/html/{protocol,plugins,mpd.conf.5,client}.html`, `/usr/share/doc/mpd/mpdconf.example`, `man mpd`, `man mpd.conf`; `/usr/share/doc/libmpdclient/{README.rst,NEWS}` |
> | Local MPD | running as user service, `*:6600` and `$XDG_RUNTIME_DIR/mpd/socket` (`/run/user/1000/mpd/socket`); `~/.config/mpd/mpd.conf` has only a `pulse` audio output, `music_directory "~/Music"`, `auto_update "yes"`, **no `httpd` output, no `password`, no `bind_to_address`/`port` overrides** |
> | Local encoders/outputs (server build) | encoders: `null vorbis opus lame twolame wave flac`; outputs incl. `httpd`, `shout`, `null`, `fifo`, `pipe`, `alsa`, `pulse`, `pipewire`, `jack`, `snapcast`, `recorder` (`mpd --version`) |
> | Live probe (read-only: `status`, `commands`, `notcommands`, `urlhandlers`, `outputs`, `listpartitions`, `config`, `stats`, `listmounts`, `tagtypes`) | 542 songs / 161 albums / 238 artists; one partition (`default`); one output (`PipeWire`, plugin `pulse`); `config` → `ACK [4@0] {config} Command only permitted to local clients` over TCP (see §3.14); URL handlers incl. `http://`, `https://`, `ftp(s)://`, `rtsp(s)://`, `rtmp(s)://`, `nfs://`, `sftp://`, `alsa://`, `cdda://` |

---

## 1. Executive summary

**Current state (one paragraph).** Sirinia is already a competent,
honest MPD *controller*: a single worker thread owns one synchronous
`mpd_connection` (`src/mpd/mpd_worker.{hpp,cpp}`, `src/mpd/mpd_client.{hpp,cpp}`),
serializes ~28 job kinds, and posts `WorkerUpdate`s to the UI via
`DeferredCall`. Against a real server it does the full Play-centric
workflow with `listallinfo`/`listplaylists` (library), `status` +
`currentsong` + `playlistinfo` (1 Hz poll, see §2.4), segment-by-segment
folder browsing (`lsinfo`), stored-playlist browse/play, queue
add/clear/delete/move/play-at-position (position-based only),
pause/play/stop/next/previous/seek, volume/repeat(+single)/random/
consume, `rescan`, output enable/disable in Settings, and artwork
fetched over the protocol (`readpicture` embedded-first, then
`albumart`, then a local-cover-file fallback) with a per-track file
cache. When no server answers it falls back to a built-in mock library
with the same job semantics. The gaps are almost all *around* that
core rather than inside it: the connection itself is env-only and
uneditable (and bypasses libmpdclient's own connection-string
handling, so Unix sockets / `password@host` / `MPD_TIMEOUT` do not
work), there is no `idle` subscription (state is polled at 1 Hz with a
full queue re-read every second), the library is loaded with one
giant `listallinfo ""` that upstream explicitly warns against, there
is no show of server-side capabilities, errors, stickers, partitions,
mounts, or database `update` (only full `rescan`), and HTTP streaming
is entirely server-config that Sirinia neither surfaces nor documents
(the local server has no `httpd` output at all).

**Top 5 gaps [inferred/design ranking, evidence in §2–§4]:**

1. **Connection is not configurable in-app and is less capable than
   the library it links.** Host/port/password come only from
   `MPD_HOST`/`MPD_PORT`/`MPD_PASSWORD` read once in the
   `MpdWorker` constructor (`mpd_worker.cpp:22-35`); Settings → MPD
   only *displays* status/host/version (`main_window.cpp:4974-4981`).
   libmpdclient 2.28 already parses `password@host`, Unix-socket and
   abstract-socket hosts, `MPD_TIMEOUT`, and socket fallbacks when
   given `(NULL, 0, 0)` — Sirinia's hard-coded `localhost:6600`
   bypass means a socket-only server (the local one *also* listens on
   a socket) or a password-protected server reached the
   "supported" way is unreachable. `ROADMAP.md:91-94` already flags
   this as planned work with an undecided design ("where settings
   live, precedence over env, when changes apply").
2. **No `idle`; 1 Hz full-state polling + sticky mock + no backoff.**
   Every second the worker re-runs `status` + `currentsong` +
   `playlistinfo` (full queue metadata) — `application.cpp:35,786-792`
   → worker `Refresh` → `postPlayback()` → `fetchPlayback()`
   (`mpd_client.cpp:161-233`). Other clients' changes are seen only
   on that tick; large queues are re-transferred every second; and
   once startup falls back to mock (`execute(Load)` failure →
   `m_mock = true`), periodic `Refresh` never retries the real
   server — only the manual Reconnect button does. There is no
   reconnect backoff, no TCP keepalive, and the connect timeout is a
   hard-coded 2500 ms on the serialized worker queue.
3. **Library loading uses the anti-pattern upstream warns about.**
   `fetchLibrary()` sends `listallinfo ""` (whole database with
   metadata in one response) — the protocol docs say verbatim *"Do
   not use this command… It will break with large databases. Instead,
   query MPD whenever you need something"* **[upstream]**. Sirinia
   needs an incremental/`search`-based strategy (or at minimum
   `listallinfo` only as a deliberate, measured choice) before
   library size becomes a user-visible hang/OOM/disconnect risk.
4. **`status` is only half-read; server errors are invisible.**
   `fetchPlayback()` maps 11 fields and ignores `error`,
   `nextsong/nextsongid`, `bitrate`, `xfade`, `mixrampdb/delay`,
   `partition`, `lastloadedplaylist` (all available in installed
   `status.h`). The sidebar error label even hard-codes
   `"localhost:6600 — …"` (`application.cpp:2401`) regardless of the
   real endpoint, and `clearerror` is never sent. Permission-denied
   and player errors therefore surface (if at all) as generic
   "MPD command failed" log lines.
5. **Whole capability areas are dark:** stickers (favorites/ratings
   — already promised in `ROADMAP.md:131-134` Phase 9 / the unmerged
   `feature/personal-library` prototype), partitions/multi-room,
   mounts/neighbors, `stats`, `commands`/`urlhandlers`/`decoders`
   reflection, queue *ids* and `plchanges` diffs, command lists,
   stored-playlist *management*, and database `update` (vs rescan)
   with path scoping. Every one of these is already wrapped by the
   installed libmpdclient 2.28 (§3) — none needs a newer library or
   raw protocol work except `config` (raw `mpd_send_command`; local
   clients only).

HTTP streaming verdict, in short (detail §4.7): **partially feasible,
server-gated.** Turning an `httpd`/`shout` output on/off from the UI
is already possible in principle (Sirinia already ships
enable/disable); *creating* or reconfiguring a streaming output
(encoder, port, bitrate, format) is **not** a protocol operation —
it requires editing `mpd.conf` on the MPD machine and restarting
`mpd`. Playing an `http(s)://` stream *URL* in the queue works today
in principle (`add` of a URL the server's curl input plugin handles —
the local server advertises `http://`/`https://`), but Sirinia has no
UI for it. Having Sirinia itself decode a remote MPD's `httpd` stream
does not fit this app (it is a controller, not a player; MPRIS OpenUri
already plays local files and would need a real audio backend).

---

## 2. Current Sirinia MPD surface

### 2.1 Architecture recap [verified-local]

- `src/mpd/mpd_client.{hpp,cpp}` — thin synchronous wrapper;
  "Every method must be called from the worker thread only"
  (`mpd_client.hpp:13-14`). Holds the single `mpd_connection*`.
- `src/mpd/mpd_worker.{hpp,cpp}` — owns the connection on its thread,
  job queue (`std::deque<Job>` + condition variable), mock-mode
  mirror of every job, recursive folder resolution, artwork job.
  Results return as `WorkerUpdate` (`src/models/models.hpp:120-135`:
  `Library | Playback | Artwork | PlaylistTracks | FolderListingUpdate | OutputsUpdate`).
- `src/app/application.cpp` — 1 Hz `requestRefresh()` tick
  (`kRefreshInterval`, line 35; consumed lines 786-792), settings
  load/save (`getSetting`/`setSetting`, lines 94-133), MPRIS wiring
  (`initMpris`, lines 2689-2734).
- `src/ui/main_window.cpp` — Settings dialog; MPD card lines
  4974-4981, Music-library/rescan card 4982-4999, Playback/outputs
  card 5001-5018 (see §2.5).
- `meson.build:23` — `dependency('libmpdclient', version: '>=2.20')`;
  installed is 2.28, i.e. 8 minor versions of headroom are unused
  (see §3 for what that buys).

### 2.2 Connection today [verified-local]

```text
MpdWorker ctor (mpd_worker.cpp:22-35)
  MPD_HOST     → m_host     (default "localhost")
  MPD_PORT     → m_port     (default 6600; 0 → 6600)
  MPD_PASSWORD → m_password (default "")
  // MPD_TIMEOUT: not read. MPD_MUSIC_DIR: read only for local artwork
  // fallback (mpd_worker.cpp:193, application.cpp:263, main_window.cpp:143).

MpdClient::connect (mpd_client.cpp:65-89)
  mpd_connection_new(host, port, 2500)     // 2.5 s timeout, hard-coded at call site
  mpd_run_password(...) if password non-empty
  mpd_run_binarylimit(65536)
```

Consequences **[verified-local]**, contrasted with libmpdclient
2.28's own handling (`/usr/include/mpd/connection.h`,
`/usr/include/mpd/settings.h`):

| Behaviour | Sirinia today | libmpdclient 2.28 if host/port passed as available |
|---|---|---|
| `MPD_HOST=password@host` | Treated as a hostname literally; DNS/lookup fails. (Upstream standard form — Client Developer's Manual **[upstream]**.) | Parsed by the library: password extracted, `password` command sent automatically. `mpd_settings_new` docs: *"ignored if host has the form `password@host`, which takes precedence"*. |
| Unix socket (`/run/user/1000/mpd/socket`, `$XDG_RUNTIME_DIR/mpd/socket`) | Passed as "host" with port 6600; display code formats `host:port`. The library *would* treat a path host as a socket ("If `host` is a Unix socket path, this parameter is ignored" — `connection.h`), but Sirinia's own host/port model, log line (`mpd_worker.cpp:174`), and Settings display all assume TCP. | Fully supported; port ignored for socket paths. |
| Abstract socket (`@name`, `password@@name`) | Not supported (no UI/env path; `@` host would be handed to the resolver). | Supported (`settings.h`: leading `@` = abstract socket). |
| No env at all | `localhost:6600` only. | `mpd_connection_new(NULL, 0, 0)` tries, in order **[upstream]**: `$MPD_HOST:$MPD_PORT` → `$XDG_RUNTIME_DIR/mpd/socket` → `/run/mpd/socket` → `localhost:$MPD_PORT`. The upstream manual explicitly says *"Do not hard-code your client to connect to `localhost:6600`*". |
| `MPD_TIMEOUT` | Ignored; 2500 ms hard-coded. | Honoured when timeout arg is 0. |
| `MPD_PASSWORD` (Sirinia-only env) | Read and sent via `mpd_run_password`. | Not a libmpdclient env var; upstream convention is `password@host` inside `MPD_HOST` (or an explicit password parameter to `mpd_settings_new`). Sirinia's var is a *divergence* from every other MPD client. |
| TCP keepalive | Never enabled. | `mpd_connection_set_keepalive()` available (2.10+). |
| Permission levels | Password is sent if configured, but the *resulting* permission set is never inspected (`commands`/`notcommands` unused) — a read-only password would fail later commands opaquely. | `mpd_send_allowed_commands` / `mpd_send_disallowed_commands` (`capabilities.h`). |
| Server version | Read via `mpd_connection_get_server_version()` and displayed (Settings). `mpd_connection_cmp_server_version()` unused — no feature gating. | Available. |

Welcome/validation on connect: Sirinia relies on
`mpd_connection_get_error()` after `mpd_connection_new()` — correct
usage per `connection.h`. It does **not** check protocol version,
does not call `ping`, and treats *any* error identically (see §2.6).

### 2.3 Exact libmpdclient / protocol inventory today [verified-local]

Every `mpd_*` call in `src/` (grep of `mpd_client.cpp`; the worker
adds none). Protocol command names are those the library sends.

| Area | libmpdclient calls used | Protocol commands |
|---|---|---|
| Connect | `mpd_connection_new`, `mpd_connection_free`, `mpd_connection_get_error[_message]`, `mpd_connection_get_server_version`, `mpd_run_password`, `mpd_run_binarylimit` | `password`, `binarylimit` |
| Library load | `mpd_send_list_all_meta`, `mpd_send_list_playlists`, `mpd_recv_entity`, `mpd_recv_pair`, `mpd_response_finish` | `listallinfo ""`, `listplaylists` |
| Playback poll | `mpd_run_status`, `mpd_run_current_song`, `mpd_send_list_queue_meta` | `status`, `currentsong`, `playlistinfo` (meta) |
| Playlist tracks | `mpd_send_list_playlist_meta` | `listplaylistinfo` |
| Folders | `mpd_send_list_meta`; (`mpd_search_db_songs` + base constraint + `mpd_search_commit` in `fetchFolderTracks` — **dead code**, defined `mpd_client.cpp:290-313`, never called; recursive Play walks `lsinfo` levels instead, `mpd_worker.cpp:774-810`) | `lsinfo`, (`search` unused) |
| Artwork | `mpd_run_readpicture`, `mpd_run_albumart` (64 KiB chunks, ≤8 MiB cap, `mpd_client.cpp:323-363`) | `readpicture`, `albumart` |
| Transport | `mpd_run_play` (toggle-when-stopped), `mpd_run_toggle_pause`, `mpd_run_stop`, `mpd_run_next`, `mpd_run_previous`, `mpd_run_seek_current` (unsigned seconds — fractional part truncated, `mpd_client.cpp:513-520`), `mpd_run_play_pos` | `play`, `pause`, `stop`, `next`, `previous`, `seekcur`, `play` (pos) |
| Options | `mpd_run_set_volume`, `mpd_run_random`, `mpd_run_repeat` + `mpd_run_single_state`, `mpd_run_consume_state` | `setvol`, `random`, `repeat`, `single`, `consume` |
| Queue | `mpd_run_add`, `mpd_run_clear`, `mpd_run_delete`, `mpd_run_move` | `add`, `clear`, `delete`, `move` |
| Stored playlists | `mpd_run_load` | `load` |
| Database | `mpd_run_rescan` (whole DB, `nullptr` path) | `rescan` |
| Outputs | `mpd_send_outputs`/`mpd_recv_output` (id/name/plugin/enabled only), `mpd_run_enable_output`, `mpd_run_disable_output` | `outputs`, `enableoutput`, `disableoutput` |

Composite behaviours worth noting:

- **PlayContext** (`mpd_worker.cpp:829-861`): `clear` + one `add` per
  URI (skipping failures, adjusting start index) + `play <pos>`.
  No command list, no `addid` — so N round-trips and position-based
  addressing throughout. **`InsertAt`** (`mpd_worker.cpp:687-712`)
  appends then `move`s, with the comment *"No add-at-position in
  libmpdclient"* — **[verified-local discrepancy]**: installed 2.28
  provides `mpd_run_add_whence` / `mpd_run_add_id_to` /
  `mpd_run_add_id_whence` (`queue.h`) and the protocol's `add`
  accepts `[POSITION]` incl. relative forms. The comment reflects an
  older library (the meson floor is 2.20; these APIs are older than
  that — the whence variants arrived with protocol 0.23 support in
  2.20 **[verified-local: NEWS]**).
- **PlayPlaylist**: `clear` + `load` + `play 0` (`mpd_worker.cpp:720`).
- **Toggle**: reads `status` first; if stopped, `play` instead of
  `pause`-toggle (no-op fix, `mpd_client.cpp:365-387`).
- **Artwork**: embedded-first via `readpicture`, then `albumart`,
  then local files beside the track / parent folder via
  `RealUri` or `MPD_MUSIC_DIR`/`$HOME/Music` reconstruction
  (`mpd_worker.cpp:183-227,304-364`). After a failed picture read the
  worker *reconnects* because the server error is sticky on the
  connection — documented workaround in `README.md:217-227` and code
  comments. Bytes cached as files under the art cache; key = track
  URI (per-track, compilations-safe).
- **Seek**: MPRIS `Seek`/`SetPosition` → `seekCurrent(double)` →
  truncated to unsigned seconds. Sub-second seeks impossible today.
- **OpenUri (MPRIS)**: strips `file://`, then `playContext({path},0)`
  (`application.cpp:2715-2726`). An `http://` URI would be passed to
  `add` unchanged and *would* play if the server has a curl input
  plugin — **[inferred]** accident, not a designed feature; no UI
  path adds stream URLs.

### 2.4 Poll loop [verified-local]

```text
Application::run() loop (application.cpp:786-792): every 1 s → m_worker.requestRefresh()
  (coalesced via m_refreshQueued atomic, mpd_worker.hpp:162)
MpdWorker::execute(Refresh) → postPlayback() (mpd_worker.cpp:235-257)
  → MpdClient::fetchPlayback(): status + currentsong + playlistinfo (FULL queue meta)
  → WorkerUpdate::Playback → Application::applyWorkerUpdate (application.cpp:1042-1076)
    - queueChanged detection by version + (uri,id) walk
    - updating_db transition → requestLoad() (library reload after rescan/update)
```

Plus a `postPlayback()` after **every** mutating job (`execute()`
fall-through, `mpd_worker.cpp:768`), so commands feel instant; the
1 Hz tick exists for external changes and the progress bar. There is
**no `idle` anywhere** (grep: zero hits for `mpd_*idle*` in `src/`).

Costs/consequences:

- Full queue metadata is re-fetched every second even when only
  `elapsed` changed. The protocol's cheap alternatives —
  `plchanges`/`plchangesposid` against the `playlist` version that
  `status` already returns (Sirinia stores `queueVersion` and
  compares it, but never uses it to short-circuit) — are unused.
- `idle` would give: instant reflection of *other* clients' queue/
  player/mixer/options/output/database/stored-playlist changes,
  zero traffic while idle, `update` start/finish events, and
  `mount`/`partition`/`sticker` events. Upstream accumulates events
  while the client is busy, so nothing is lost between calls
  **[upstream: protocol `idle`]**.
- The worker thread is a plain job queue: a blocking synchronous
  call (connect timeout 2.5 s; `listallinfo` on a huge DB) stalls
  every queued control job behind it. `idle` on the *same*
  connection would need care (a connection in `idle` cannot be used
  for other commands until `noidle`) — see §4.2 for the two standard
  architectures (second connection for idle, or async API).

### 2.5 Settings UI today [verified-local]

Settings → **MPD** section (`main_window.cpp:4974-4999`): three
read-only rows — Status (`Connected to host:port` / mock / error),
Server (`host:port` text + subtitle *"Host and port from
MPD_HOST / MPD_PORT (defaults localhost:6600)"*), MPD version. No
input fields, no Apply/Reconnect button in the dialog (the sidebar
rail *does* have a reconnect glyph button, `main_window.cpp:3048-3056`,
→ `requestLoad()`).

Adjacent cards Sirinia already has: **Music library** card with
"Rescan music library" button + state text (`Idle/Running/Done`
tracked in `Application` from `updating_db` transitions —
`application.cpp:1054-1070`), and **Playback → Audio outputs** card
with per-output enable/disable toggles (`main_window.cpp:5001-5018`,
worker jobs `LoadOutputs`/`SetOutputEnabled`). `openSettingsDialog()`
triggers `loadOutputs()` (`application.cpp:2746`).

Persistence [verified-local]: `~/.local/state/sirinia/settings.txt`
(`XDG_STATE_HOME` aware, `application.cpp:39-62`) is a flat
`key=value` file; `getSetting` re-reads the file on every call and
trims trailing `\r`/spaces; `setSetting` rewrites the whole file
preserving unknown keys, appending the new value verbatim (no
escaping). Existing keys: `bind.*` (7 actions), `view.*`,
`sort.<page>` (`field:asc|desc`), `columns.tracks`, `sidebarWidth`,
`sidebar.hidden`, `artistImages`. **No `mpd.*` keys exist.**
Implications for storing a password (§4.0): values are single-line,
trailing spaces are stripped on read, a value containing `\n` would
corrupt the file, and the file is plain-text (check its mode before
storing secrets — **[inferred]** current mode is umask-default).

### 2.6 Disconnect / error handling today [verified-local]

- `ensureRealConnection()` (`mpd_worker.cpp:163-181`): before every
  non-mock, non-Load job, if `connected && !hasError()` keep the
  connection; else disconnect + reconnect (2.5 s). On failure:
  post a disconnected `Playback` update (and `OutputsUpdate{ok=false}`
  for output jobs) and drop the job.
- `markDisconnected()` on `fetchPlayback`/`fetchLibrary` failure in
  `postPlayback`/`postLibrary` — posts snapshot with
  `connected=false`, `error=<message>`, **empty queue/library**
  (the UI then shows disconnected/mock states).
- **Sticky mock:** if the *initial* `Load` fails, `m_mock=true`
  (`mpd_worker.cpp:286-302`) and `Refresh` thereafter takes the mock
  path forever. Recovery requires manual `requestLoad()` (sidebar
  reconnect button). Mid-session disconnects (mock never entered)
  *do* auto-retry on the next 1 Hz refresh — but with no backoff:
  a dead server costs a 2.5 s blocking connect attempt per refresh
  cycle on the worker thread, serializing/starving control jobs.
- **Error taxonomy is collapsed:** `errorMessage()` returns the
  libmpdclient message string; `mpd_connection_get_server_error()`
  (ACK codes: `ARG=2, PASSWORD=3, PERMISSION=4, NO_EXIST=50,
  UPDATE_ALREADY=54, EXIST=56…` — `protocol.h`) and
  `mpd_status_get_error()` are never consulted. "Wrong password",
  "permission denied (admin needed for rescan/outputs)", "update
  already running", and "server gone" are indistinguishable in the
  UI (sidebar error label shows the raw message after a hard-coded
  `localhost:6600 —` prefix). `clearerror` is never sent, so a
  player error (`status.error`) persists invisibly.
- No keepalive, no `ping`, no half-open detection beyond the next
  command failing.

### 2.7 Library model today [verified-local]

`fetchLibrary()` (`mpd_client.cpp:127-159`): `listallinfo ""` →
all songs → sort by URI → group into albums client-side
(`groupTracksIntoAlbums`); then `listplaylists` (names only; the
`Last-Modified` attribute is discarded). Albums/artists/tracks/
folders views are then derived locally; contextual + global search
filter the in-memory copies. Folders page uses live `lsinfo` per
level (cached per session in `Application::m_folderCache`, cleared
on library reload). This is why Sirinia needs the whole DB upfront —
and why it pays `listallinfo`'s whole-DB cost on every reconnect
and after every rescan.

---

## 3. Full MPD capability map

Legend — **libmpdclient (installed 2.28)**: `full` = typed API exists;
`raw` = only via `mpd_send_command` (`send.h`) / `mpd_async_send_command`;
`none` = no API (and no §2.20-floor issue noted). **Sirinia relevance**:
Must / Should / Nice / Not-now for *this* GUI controller, given
`ROADMAP.md` principles (Play-centric, MPD as source of truth,
remote-server compatibility, no local-FS assumptions except guarded
fallbacks).

### 3.1 Connection, auth, reflection

| Capability | Protocol | libmpdclient | Sirinia |
|---|---|---|---|
| Connect: TCP host/port, Unix socket, abstract socket, `password@host`, env fallbacks, timeout | `OK MPD x.y.z` hello; `password {PWD}` (plaintext) **[upstream]** | `full`: `mpd_connection_new[_async]`, `mpd_settings_new` (`settings.h` — host/port/timeout/password with env defaults) | **Must** (§4.0) |
| Permission levels: server `password "pw@read,add,player,control,admin"` profiles + `default_permissions` **[upstream: mpd.conf]**; unauthenticated = none if any password set | `password` elevates; grants are per-connection | `full` (send password) + reflection (below) | **Must** surface (§4.1/§4.2) |
| `commands` / `notcommands`: what this connection may do | Reflection section **[upstream]**; live-verified locally | `full`: `mpd_send_allowed_commands`, `mpd_send_disallowed_commands` (`capabilities.h`) | **Must** (graceful degradation, honest UI states) |
| `urlhandlers` (URI schemes, e.g. `http://`) | Reflection **[upstream]** | `full`: `mpd_send_list_url_schemes` | Should (stream-URL UX, §4.7) |
| `decoders` (plugins + suffixes + MIME) | Reflection **[upstream]** | **raw** (pair iteration via `mpd_send_command` + `mpd_recv_pair`) | Nice (diagnostics, "why won't this play?") |
| `tagtypes` (+ `available`/`reset`/`enable`/`disable`/`clear`/`all`) — per-client tag mask | Connection settings **[upstream]** | `full` (`capabilities.h`) | Nice (trim payloads; Sirinia reads a fixed tag subset already) |
| `protocol` features (`hide_playlists_in_root`), `stringnormalization` (`strip_diacritics`) | Connection settings **[upstream]** | `full` (`capabilities.h`, `stringnormalization.h`) | Nice (search quality: diacritic-insensitive server-side search) |
| `config` (music/playlist dirs, `pcre`) — **local-socket clients only** | Reflection; `ACK [4] Command only permitted to local clients` over TCP **[verified-local live]** | **raw** | Should *if* socket connection is added: removes the `MPD_MUSIC_DIR` guess for local servers (§4.5). Useless over TCP. |
| `ping`, `close` (don't use), `kill` (**do not use** — docs say SIGTERM/systemd instead) **[upstream]** | Connection settings | `none` (raw `ping` trivial) | Not-now (`ping` maybe for keepalive probes) |
| Binary framing: `binarylimit SIZE`, chunked `size/binary` responses | Protocol overview **[upstream]**; Sirinia sets 64 KiB | `full`: `mpd_run_binarylimit` | Already used |
| Command lists (`command_list_begin`, `_ok_begin`, `list_OK`) | Atomic multi-command batches; sync commands only **[upstream]** | `full`: `mpd_command_list_begin/end` | Should (PlayContext/AddPlaylistFolder atomicity + speed, §4.3) |
| Error codes `ACK [err@pos] {cmd} msg` (1 NOT_LIST, 2 ARG, 3 PASSWORD, 4 PERMISSION, 5 UNKNOWN_CMD, 50 NO_EXIST, 51 PLAYLIST_MAX, 52 SYSTEM, 53 PLAYLIST_LOAD, 54 UPDATE_ALREADY, 55 PLAYER_SYNC, 56 EXIST) | Protocol overview **[upstream]** | `full`: `mpd_connection_get_server_error[_location]`, `mpd_connection_get_system_error` (`error.h`, `protocol.h`) | **Must** (§4.1) |

### 3.2 Playback & options

| Capability | Protocol | libmpdclient | Sirinia |
|---|---|---|---|
| `play [pos]`, `playid`, `pause [state]`, `stop`, `next`, `previous` | Controlling playback **[upstream]** | `full` (`player.h`) | Used (except `playid`) |
| `seek {pos} {time}`, `seekid`, `seekcur {time}` (fractions, `+`/`-` relative) | **[upstream]** | `full`: `mpd_run_seek_pos/_id[_float]/_current` | Partially used — Sirinia truncates to whole seconds, current-only |
| `setvol`, `getvol`, `volume {change}` (relative) | Playback options **[upstream]** | `full` (`mixer.h`) | `setvol` used; relative change would improve slider/MPRIS volume drags |
| `repeat`, `random`, `single {0,1,oneshot}`, `consume {0,1,oneshot}` | **[upstream]** | `full` | Used |
| `crossfade {seconds}`, `mixrampdb`, `mixrampdelay` (+ reported in `status` as `xfade` etc.) | **[upstream]** | `full` (`player.h`) | **Not-now by project decision** (`ROADMAP.md:112-115,205`: "accepts but does not reliably report them in status") — but note the *local* server does report `mixrampdb: 0` in `status` **[verified-local live]**; the historical unreliability claim deserves a re-test, not new UI yet |
| `replay_gain_mode {off,track,album,auto}`, `replay_gain_status` | **[upstream]** | `full` (`replay_gain.h`) | Same delayed bucket as crossfade (**but** mode is settable/readable even if reporting is flaky per-song; a Settings toggle is low-risk) |
| `clearerror` | Querying status **[upstream]** | `full`: `mpd_run_clearerror` | Should (with §4.1) |

### 3.3 `status` / `stats` fields

`status` (full list **[upstream]**; libmpdclient accessors in
`status.h`): `volume, repeat, random, single, consume, playlist`
(version), `playlistlength, state, song, songid, nextsong,
nextsongid, time (deprecated), elapsed, duration, bitrate, xfade,
mixrampdb, mixrampdelay, audio, updating_db, error, partition,
lastloadedplaylist`.

Sirinia maps: volume, repeat, random, single, consume, playlist
(`queueVersion`), playlistlength, state, song, songid, elapsed_ms,
total_time, audio, updating_db. **Unmapped:** `error`, `nextsong(id)`,
`bitrate`, `xfade/mixramp*`, `partition`, `lastloadedplaylist`.
Next-song + bitrate are cheap UI wins (Now Playing "up next",
track-details honesty); `partition` is required before partitions
make sense; `error` is required for §4.1.

`stats` **[upstream/local]**: `artists, albums, songs, uptime,
db_playtime, db_update, playtime` — `full` API (`stats.h`,
`mpd_run_stats`). Sirinia shows only its own derived counts
("N albums · M tracks"). Server `stats` would be truthful for
remote/large DBs and powers a Diagnostics row. Should.

### 3.4 Queue

| Capability | libmpdclient | Sirinia |
|---|---|---|
| `add {URI} [pos]`, `addid {URI} [pos]` (returns Id), whence (`+n/-n` relative to current) | `full`: `mpd_run_add[_whence]`, `mpd_run_add_id[_to][_whence]` | `add` only; position form unused (**InsertAt workaround**, §2.3) |
| `addtagid`, `cleartagid` (volatile remote-song tags) | `full` | Not-now (niche; stream title fixing) |
| `clear`, `delete [pos¦start:end]`, `deleteid`, `move`, `moveid`, `swap`, `swapid` | `full` | Position forms used; **ids preferred by upstream** ("safer when multiple clients interact" **[upstream]**) — Sirinia's undo stacks store positions+URIs and validate against current size, which ids would make robust |
| `playlistinfo [[pos]¦start:end]`, `playlistid`, `playlistfind`, `playlistsearch` | `full` (range variant; search via `mpd_search_queue_songs`) | Full-queue only, every poll. Range form → windowed queue page for huge queues |
| `plchanges {version}`, `plchangesposid {version}` | `full`: `mpd_send_queue_changes[_brief][_meta][_range]` | Should (§4.3: diff-based refresh instead of full re-read) |
| `prio/prioid` (0-255, random-mode priority), `shuffle [start:end]`, `rangeid` (per-song play range) | `full` | Not-now (ROADMAP: single bar-shuffle is the one shuffle; `shuffle` queue command is different from `random` toggle — possible future Queue-menu item) |
| Command lists for multi-add | `full` | Should (§4.3) |

### 3.5 Stored playlists

`listplaylists` (+`Last-Modified`), `listplaylist[info] [range]`,
`searchplaylist`, `load [range] [pos]`, `playlistadd`, `playlistclear`,
`playlistdelete [range]`, `playlistlength`, `playlistmove [range]`,
`rename`, `rm`, `save [create¦append¦replace]` **[upstream]**.
libmpdclient: `full` for all (`playlist.h`: `mpd_run_playlist_*`,
`mpd_run_save[_queue]`, `mpd_run_rm`, `mpd_run_rename`, …).

Sirinia today: list names, `listplaylistinfo`, `load` (via
clear+load+play) — browse/play **done**, management **delayed by
decision** (`ROADMAP.md:76-83`, Phase 4 Partial). Deepening here is a
product decision, not a protocol obstacle; if taken, needs
`playlistlength`/`searchplaylist` for big playlists and range forms
for paging. Also note `save` modes (create/append/replace, protocol
0.24) need libmpdclient ≥2.22 at runtime semantics level — installed
2.28 fine, but the meson floor `>=2.20` would need bumping if relied
on (build machines with 2.20/2.21 would compile — the enum/signature
must be checked per version; NEWS-verified: `save` modes in 2.22).

### 3.6 Database

| Capability | libmpdclient | Sirinia |
|---|---|---|
| `lsinfo [URI]` (one level + metadata) | `full`: `mpd_send_list_meta` | Used (Folders) |
| `listall` / `listallinfo` (whole DB) | `full` | **Used for whole library — upstream says don't** (§1, gap 3) |
| `search`/`find {filter} [sort] [window]`, `searchadd`, `findadd`, `searchaddpl` + rich filter syntax (expressions, `base`, `group`, `window`, sort tags, `added-since`/`modified-since`) | `full`: `mpd_search_db_songs`, `..._to_playlist`, constraints (`search.h`) | Only internal `base` search in dead code. Server-side search would offload Sirinia's client-side filtering and enable true "query MPD when needed" browsing |
| `list {type} [filter] [group] [window]` (unique tag values) | `full`: `mpd_search_db_tags` | Not used — candidate for Artists/Albums index pages without full-DB load |
| `count`/`searchcount {filter} [group]` | `full`: `mpd_count_db_songs`/`mpd_searchcount_db_songs` | Not used (folder track counts today derived client-side) |
| `listfiles {URI}` (incl. non-song files, e.g. `smb://` shares) | `full`: `mpd_send_list_files` | Not used (Folders over non-DB storages) |
| `readcomments {URI}` (raw tags of any file/remote URI) | `full`: `mpd_send_read_comments` | Not used (track-details "show all tags" candidate) |
| `getfingerprint {URI}` (chromaprint, if built) | `full`: `mpd_run_getfingerprint_chromaprint` | Not-now |
| `update [URI]` (incremental) / `rescan [URI]` (full re-read), returns job id; progress via `status.updating_db` + `idle update/database` | `full`: `mpd_run_update`, `mpd_run_rescan` (`database.h`) | **`rescan` only, whole-DB only.** `update` (path-scoped) is the everyday button users expect; rescan is the nuclear option. Both need `admin` permission **[upstream mpd.conf]**. `ACK 54 UPDATE_ALREADY` handling needed either way |

### 3.7 Stickers

`sticker get/set/inc/dec/delete/list/find {type} {uri} {name}
[value] [sort] [window]`, `stickernames`, `stickertypes`,
`stickernamestypes` **[upstream]**. Types: `song` (pre-0.24),
plus `playlist`, tag types (e.g. `Album`), and `filter` since
MPD 0.24. libmpdclient: `full` (`sticker.h` — incl. the 2.23
search/inc/dec APIs; Sirinia floor 2.20 would **not** have
`inc/dec/find`-search — bump floor if used).

Sirinia: none. This is the protocol-native home for ROADMAP Phase 9
(Favorites, 1–5 ratings) — server-shared across clients, survives
client reinstalls, vs. the prototype's local store on the unmerged
branch. Naming conventions are *client-chosen* ("Client developers
should create a standard" **[upstream]**) — Sirinia must pick and
document names (e.g. `sirinia:rating`, `sirinia:playcount` — the
latter is nearly free via `sticker inc`) and tolerate other clients'
stickers. Needs `sticker_file` on the server (local server has one:
`~/.config/mpd/sticker.sql` **[verified-local]**).

### 3.8 Outputs, mixer, partitions, mounts/neighbors, messages

| Capability | libmpdclient | Sirinia |
|---|---|---|
| `outputs` (id/name/plugin/enabled + **attributes**), `enableoutput`/`disableoutput`/`toggleoutput`, `outputset {id} {name} {value}` (runtime attrs, values printed in `outputs`), `moveoutput {name}` | `full` (`output.h`: `mpd_output_get_attribute`, `mpd_run_output_set`, `mpd_run_move_output`) | enable/disable + id/name/plugin/enabled used. **Attributes ignored** — an `httpd` output's attributes are how a client would learn its runtime-settable surface (but encoder/port remain config-time, §4.7) |
| Mixer: `setvol/getvol/volume` | `full` | `setvol` only |
| Partitions: `listpartitions`, `newpartition`, `delpartition`, `partition {name}` (switch *this connection*), `moveoutput`; `status.partition` | `full` (`partition.h`, 2.17+) | None. Each partition = separate queue/player/outputs = multi-room. Needs `player` permission to switch **[inferred from mpd.conf permission descriptions]**. One connection lives in exactly one partition at a time — multi-room *viewing* needs multiple connections (worker redesign) |
| Mounts: `mount {path} {storage-uri}`, `unmount`, `listmounts` (default entry = `music_directory`) | `full` (`mount.h`, 2.16+) | None. Requires server `cache_directory` for runtime mounts **[upstream plugins: simple DB]**; storages = `nfs://`, `smb://`, `curl` (http/https WebDAV), `udisks://` per server build. Mounting an **http stream as storage** is *not* the same as adding an http stream URL to the queue (§4.7) |
| Neighbors: `listneighbors` (SMB/udisks/UPnP shares to mount) | `full` (`neighbor.h`) | None (Not-now; only if mounts UI is built) |
| Client-to-client: `subscribe/unsubscribe`, `channels`, `readmessages`, `sendmessage` (+ `idle subscription/message`) | `full` (`message.h`) | Not-now (no use case in Sirinia today; possible future "now playing announce") |
| `idle` subsystems: `database, update, stored_playlist, playlist(queue), player, mixer, output, options, partition, sticker, subscription, message, neighbor, mount` | `full` (`idle.h`: `mpd_send_idle[_mask]`, `mpd_recv_idle`, `mpd_run_idle[_mask]`, `mpd_run_noidle`; mask enum incl. 2.19 `neighbor/mount`) | **None — §4.2** |

### 3.9 Binary data: artwork & pictures

`albumart {URI} {offset}` (external cover file beside song:
`cover.png|jpg|jxl|webp` per current docs **[upstream]**; older
servers search fewer names — Sirinia's local fallback covers more
names and parent folders) and `readpicture {URI} {offset}` (embedded
picture, returns `size`/`type`), both chunked with `binarylimit`
control. libmpdclient: `full` (`albumart.h`, `readpicture.h`,
2.20+ — exactly why the meson floor is 2.20).

Sirinia already implements both, embedded-first, with the sticky-error
reconnect workaround and a local-file third fallback for parent-folder
covers / CD1-CD2 layouts. **Verdict: not a gap.** Remaining polish:
`readpicture`'s `type` (MIME) is discarded (cache files get no
extension logic — the image decoder sniffs, so harmless); negative
results are only session-cached (`m_artFailed` cleared per library
load). A remote server makes the local fallback useless (guarded
already: URIs with `://` skip it) — correct per ROADMAP remote
principle.

### 3.10 Protocol versioning & misc protocol facts **[upstream]**

- Hello `OK MPD <protocol-version>` — *protocol* version, "There is
  no way to retrieve this real [daemon] version identifier from the
  connection" (docs). Sirinia displays `serverVersion()` from
  `mpd_connection_get_server_version()` — that is the **protocol**
  version, labelled "MPD version" in Settings. Locally: daemon
  0.25.2, protocol 0.25.0. The label is misleading for remotes.
- Song **ids** are stable within a queue session, positions are not;
  ids don't survive restart. Upstream: prefer id-based commands.
- Ranges `START:END` (END exclusive), filters `(TAG == 'v')`,
  `(TAG contains 'v')`, `base 'URI'`, `group`, `window`, `sort`
  (prefix `-` = descending; `*Sort` fallbacks) — the search grammar
  Sirinia would adopt for server-side queries.
- `decoders` response lists plugins with `suffix`/`mime_type` —
  the honest answer to "can this server play X at all".

### 3.11 What the installed libmpdclient does *not* wrap

Almost nothing Sirinia needs. Gaps requiring raw
`mpd_send_command()` (`send.h`) + pair parsing:

- `config` (local-only reflection) — raw.
- `decoders` — raw pair iteration.
- `commands`/`notcommands`/`urlhandlers` — **wrapped** (capabilities.h).
- Everything else in §3.1–3.9 — wrapped in 2.28.

Caveat on the meson floor: `>=2.20` is not "2.28 minus nothing".
APIs added after 2.20 that this document's proposals may want:
sticker `inc/dec`/find-search (2.23), `tagtypes available/reset`
(2.23), `protocol` features (2.23), `playlistlocation`… (no),
`save` modes semantics (2.22), `mpd_status_get_last_loaded_playlist`
(2.28), song `Added`/`RealUri` parsing robustness (2.25/2.27 fixes).
**Recommendation [design]: raise the floor to `>=2.23` (or 2.24) when
adopting sticker-search/protocol-features; keep 2.20 only if staying
on `set/get/list` stickers.** Distro packaging lag is the risk to
weigh (see §6).

---

## 4. Must-haves (prioritized)

Format per item: *MPD provides / Current gap / Sketch (files) / Risks*.

### 4.0 P0 — Editable custom connection (host/port/password/socket + persistence + reconnect)  ★ explicit requirement

**MPD provides.** Full connection-string semantics via libmpdclient:
host = hostname | IPv4/6 | Unix-socket path | `@abstract`, optional
`password@` prefix (`password@@abstract` for abstract+password),
port (ignored for sockets), timeout — plus env conventions every
other client honours (`MPD_HOST`, `MPD_PORT`, `MPD_TIMEOUT`;
socket fallbacks) **[verified-local: connection.h/settings.h;
upstream: Client Manual]**.

**Current gap.** §2.2: env-only, Sirinia-invented `MPD_PASSWORD`,
no sockets, no editing UI, no persistence, hard-coded `localhost:6600`
subtitle, error label hard-codes the same string.

**Design options (formats).** Support *all three* input styles in
one Settings field set, normalized internally to
`{host, port, password, timeoutMs, isSocket}`:

1. **Structured fields** (primary UX): Host (text), Port
   (number/disabled-for-socket), Password (masked text, show/hide),
   Timeout (optional, advanced). Unambiguous, keyboard-friendly,
   matches the existing Settings row/card machinery.
2. **Connection-string field** (power users, paste from docs):
   `password@host:port`, `/run/user/1000/mpd/socket`,
   `password@/run/.../socket`, `@abstract`. Parse by *delegating
   to the library*: build `mpd_settings_new(string, 0, 0, NULL, NULL)`
   and read back `mpd_settings_get_host/port/password` — the library
   is the reference parser for `password@` forms, incl. its
   off-by-one fix history (2.19). **[design, grounded in settings.h]**
   Risk: settings objects don't expose "is socket" — infer from
   host containing `/` or starting `@`.
3. **Env-only (today's behaviour)** must remain a documented mode:
   if the user never saves GUI settings, env wins exactly as now
   (plus newly-honoured `MPD_TIMEOUT` and socket fallback if we
   adopt `mpd_connection_new(NULL,0,0)` semantics for the "auto"
   case).

**Precedence [design — decision for §6]:** recommended order
`GUI-saved > explicit CLI/env (MPD_HOST/MPD_PORT/MPD_PASSWORD) >
libmpdclient defaults (socket fallbacks → localhost)`. Rationale:
GUI is the newest explicit user intent; env still works for
headless/testing launches (and the sandbox test pattern, §5).
Alternative (env always wins, GUI only fills gaps) is more
"12-factor" but makes the Settings fields appear broken when env is
set by the desktop session. Whichever is chosen, the Settings UI
must *say* which source is effective ("from environment — GUI value
ignored until env is unset" or similar).

**Persistence.** New `settings.txt` keys via existing
`getSetting/setSetting` (`application.cpp:94-133`):

```text
mpd.host=…            (may itself be a socket path or @abstract)
mpd.port=6600
mpd.password=…        (PLAINTEXT — see risks)
mpd.timeoutMs=2500    (optional)
mpd.source=gui|env|auto   (optional, for UI honesty)
```

Constraints of the store [verified-local]: single-line values,
trailing spaces stripped on read, no escaping — validate/reject
`\n`/`\r` in fields; a password ending in a space cannot round-trip
(document or trim consistently — trim at the UI boundary).
**Multiple profiles: [design] not in v1.** A profile list
(`mpd.profiles` + active name) multiplies UI + migration surface;
single-endpoint + fast edit covers the documented pain (remote
server, socket-only server, password). Revisit only if multi-room
(§4.8) creates real demand. *Note:* MPD **partitions** are the
server-side multi-instance mechanism; client "profiles" would be a
separate concept (different servers) — don't conflate them in UI copy.

**Live reconnect semantics [design].** Add a worker job
`Reconnect{host,port,password,timeout}` (new `JobKind` in
`mpd_worker.hpp`):
UI thread → persist settings → enqueue → worker thread:
disconnect old → connect new (2.5 s timeout) → on success
`requestLoad` (library+playback), on failure post disconnected
updates with the *classified* error (§4.1) and **keep the old
settings saved** (user can fix) but clearly marked failed in UI.
Do **not** restart the worker thread (its queue/callback wiring is
in `Application::run`, `application.cpp:714-722`; restarting risks
losing `DeferredCall` posts in flight). In-place reconnect reuses
`ensureRealConnection` machinery — it already disconnects+connects;
what's missing is *parameterized* endpoints (today `m_host/m_port/
m_password` are ctor-fixed) — so: make them worker-mutable
(worker-thread-owned, set only via the `Reconnect` job), and have
`Application` own the "effective settings" resolution at startup
(env vs saved) in one testable helper.

Also fix while here: the sidebar error label's hard-coded
`localhost:6600` (`application.cpp:2401`) → use the snapshot's
`serverHost/serverPort` (or a new effective-endpoint string that
handles sockets: path shown as-is, no `:port`).

**Password storage risk.** Plaintext in `settings.txt` (state dir,
umask-default mode). Mitigations in order of honesty: (a) document
it plainly in Settings copy ("stored unencrypted in
settings.txt — prefer a read-only password profile on the server");
(b) `chmod 0600` on write (the store is shared with non-secret keys
today — a dedicated `mpd-connection.txt` mode-0600 sibling file
isolates it); (c) keyring/libsecret integration — **reject for now**
(new dep, headless-Wayland edge cases, out of proportion for a
LAN-protocol password that upstream itself sends in plaintext over
the socket). Recommend (a)+(b).

**Sketch (files):** `src/app/application.cpp` (settings
load/save helpers + effective-endpoint resolver, near existing
`getSetting` block; startup wiring before `m_worker.start()`);
`src/mpd/mpd_worker.{hpp,cpp}` (mutable endpoint fields,
`requestReconnect()`, `JobKind::Reconnect`, remove ctor env reads
or keep as fallback layer); `src/mpd/mpd_client.{hpp,cpp}`
(`connect()` gains socket-aware host handling — mostly already
correct via `mpd_connection_new`; add `mpd_settings_new`-based
parsing helper + optional `mpd_connection_set_keepalive`);
`src/ui/main_window.cpp` (MPD Settings card: input rows +
Apply/Test/Reconnect buttons, error text area; reuse `ui::input`
already used for settings search, `main_window.cpp:4783-4797`);
`src/models/models.hpp` (`PlaybackSnapshot.serverHost/Port` →
endpoint display string, or keep fields and format at use sites
with socket awareness); `README.md` env-var paragraph update;
`ROADMAP.md` Phase 5 update.

**Risks.** Env-vs-GUI precedence disputes (§6); password plaintext
exposure; socket-path display formatting bugs (`host:port` joins
all over `main_window.cpp:4744-4758`); breaking the mock-mode test
harness that relies on an unreachable `MPD_PORT` (must keep working:
unreachable GUI endpoint → same mock fallback + clear error).

### 4.1 P0 — Disconnect/error watching done properly  ★ explicit requirement

**MPD provides.** Typed errors end-to-end: libmpdclient
`mpd_error` (SUCCESS/OOM/ARGUMENT/STATE/TIMEOUT/SYSTEM/RESOLVER/
MALFORMED/CLOSED/SERVER) + server ACK codes + `status.error`
(player error string) + `clearerror` + `commands/notcommands`
permission reflection + `idle` (disconnect = recv failure) **[verified-local headers; upstream protocol]**.

**Current gap.** §2.6: all errors collapse to a string; ACK code
discarded; `status.error` unread; permission failures opaque;
sticky-mock; no backoff; 2.5 s connect stalls the serialized queue.

**Sketch:**
1. *Classify* in `MpdClient`: on failure capture
   `(mpd_connection_get_error, mpd_connection_get_server_error,
   message, system errno)` into a small struct; map ACK
   `PASSWORD→"Wrong password"`, `PERMISSION→"Not permitted — password
   needs <…capability>"` (cross-check `notcommands` once per
   connect), `UPDATE_ALREADY→"Database update already running"`,
   `NO_EXIST→"Not found"`, `CLOSED/TIMEOUT→"Connection lost"`.
   Surface in `PlaybackSnapshot.error` + a typed field; sidebar +
   Settings show it; log keeps raw message.
2. *Read `status.error`* in `fetchPlayback` (`mpd_status_get_error`)
   → `PlaybackSnapshot.playerError`; show dismissible banner chip
   near playback bar; "Clear" sends `clearerror`. (Any playback-start
   command also clears it server-side **[upstream]**.)
3. *Reconnect policy* in worker: state machine
   `Connected → Lost → Backoff(0→1→2→5→10s…) → Connected|Mock`.
   Replace sticky-mock-on-Fresh-start: periodic `Refresh` while
   mock/disconnected attempts a real connect at backoff intervals
   (cheap: `ping` or connect+`status` only, **not** full
   `listallinfo` until success). Keep manual Reconnect button
   (resets backoff). Keep UNREACHABLE-endpoint mock for dev/testing
   (intentional: detect "user pointed at nothing" vs "server died"? —
   **[design]** simpler: mock only after N failed attempts *and*
   never entered connected state this session; recovery from mock
   via backoff-probe + manual button both work).
4. *Keepalive + timeout:* `mpd_connection_set_keepalive(conn,true)`
   on connect; timeout from settings (§4.0) with sane clamp
   (500 ms–30 s); long ops (`listallinfo`, rescan) must not be
   killed by a 2.5 s timeout — libmpdclient timeout applies per
   operation **[verified-local: connection.h]** — raise during
   bulk fetches or accept only after measuring (the 2.5 s value
   works today against localhost; against a remote server it
   may flake — test in §5).
5. `NotCommands` probe: after successful `password`, fetch
   `commands`+`notcommands` once; worker exposes capability flags
   (canUpdate, canOutputs, canPartitions…) so UI disables buttons
   *before* the user clicks into an ACK. Cache per connection.

**Files:** `mpd_client.{hpp,cpp}` (error struct, `fetchCapabilities`,
status.error, keepalive), `mpd_worker.{hpp,cpp}` (backoff state,
probe job, mock-exit conditions), `models.hpp` (snapshot fields),
`application.cpp` (banner state, `refreshStatusLabels` rewrite —
incl. fixing hard-coded `localhost:6600`), `main_window.cpp`
(Settings MPD card error/capability rows, playback-bar error chip).

**Risks.** Backoff interacting with the 1 Hz UI tick (keep probe
attempts on the worker only; UI just renders state); `idle`
integration (§4.2) must share the same state machine (disconnect
during `idle` recv = Lost); over-eager reconnect hammering a
password-locked server (lockout is server-side policy, unknown —
backoff mitigates).

### 4.2 P0 — `idle` subscription (replace blind polling)  ★ brief requirement

**MPD provides.** `idle [subsystems…]` blocks server-side until an
event in the mask; events accumulate while client is busy; cancel
with `noidle` (only command allowed while idle) **[upstream]**.
Subsystems: `database, stored_playlist, playlist, player, mixer,
output, options, partition, sticker, subscription, message,
neighbor, mount, update`. libmpdclient: `mpd_send_idle[_mask]`,
`mpd_recv_idle`, `mpd_run_idle[_mask]`, `mpd_run_noidle` (`idle.h`).

**Current gap.** 1 Hz full poll (§2.4). Latency up to 1 s for other
clients' changes; full queue re-read/s even when idle; server CPU/
bandwidth cost on big queues; no `update`/`database` event (Sirinia
infers rescan completion from `updating_db` transitions).

**Architecture options [design]:**

- **(A) Second connection, dedicated idle thread (recommended).**
  Worker keeps its command connection; a sibling thread owns a
  second `mpd_connection` that loops `idle(player playlist mixer
  options output stored_playlist database update)` → on mask,
  posts a `Refresh`-style job (or targeted refresh: `player/mixer/
  options` → status-only; `playlist` → `plchanges` + queue;
  `database/stored_playlist` → library reload debounced;
  `update` → status). Each connection is single-threaded (libmpdclient
  contract), the command path is untouched, disconnect of either is
  detectable independently. Cost: one extra connection (server
  `max_connections` default is generous), password must be sent on
  the idle connection too (same endpoint settings).
- **(B) Same connection + `noidle` dance.** Worker blocks in
  `mpd_recv_idle(disable_timeout=true)`; control jobs would need
  `noidle` first — but jobs arrive on the same thread that is
  blocked in recv; requires async fd polling (`mpd_connection_get_fd`
  + `mpd_async`) or a reader/writer split. Doable (libmpdclient
  documents the poll pattern in `connection.h`) but is a rewrite of
  the worker's threading model.
- **(C) Keep 1 Hz poll, add `idle` only opportunistically** — e.g.
  short `mpd_run_idle_mask` with the socket timeout as a poor-man's
  select on the worker between jobs. Fragile; skip.

Keep a **slow safety poll** (e.g. 5–10 s `status`-only, no queue
meta unless version changed) as belt-and-braces for elapsed-time
progression and missed events (the progress bar needs periodic
elapsed updates anyway — today the 1 Hz tick drives it; with idle,
elapsed must be interpolated locally between events, which MPRIS/
bar sync must handle).

**Files:** `mpd_worker.{hpp,cpp}` (idle thread lifecycle tied to
`start/stop` + reconnect jobs; mask→job mapping; debounce for
`database`), `mpd_client` (idle conn helpers, `fetchPlayback`
split into `fetchStatusOnly` + `fetchQueueDiff` using
`plchangesposid/queue_changes_brief`), `application.cpp` (remove or
retime the 1 s tick; elapsed interpolation lives in
`syncPlaybackBar`), `models.hpp` (maybe `queueVersion` already
sufficient).

**Risks.** Idle connection + password/permission edge cases;
event storms during `listallinfo`-scale updates (debounce +
coalesce); mock mode must fake idle ticks (elapsed progression
already faked via `mockPlayback` time delta — reuse). **Fallback
safety:** if idle thread dies repeatedly, worker should degrade to
polling and surface "live updates unavailable" — never wedge.

### 4.3 P0 — Queue addressing: ids + diffs + command lists (correctness under concurrency)

**MPD provides.** `addid` (returns stable Id, optional position/
whence), `playid/seekid/deleteid/moveid/swapid/prioid`,
`plchanges[posid] {version}`, command lists **[upstream, §3.4]**.

**Current gap.** Position-only ops race with other clients (a
delete at pos 5 may hit the wrong song if another client inserted
at 3 meanwhile — positional undo in `Application` even acknowledges
this: "Positions refer to the queue at issue time; execution
validates against current queue size" `application.hpp:76-80`).
InsertAt's append+move is two round-trips and non-atomic; the code
comment claiming no add-at-position exists is stale (§2.3).

**Sketch:** `Track.id` already exists in the model (`models.hpp:26`)
and is populated. Add `MpdClient` wrappers: `addId(uri,whence,pos)→id`,
`playId`, `deleteId`, `moveId`, `seekId(float)`. Migrate worker jobs
to carry ids where UI has them (queue rows know `Track.id`);
`InsertAt` → single `addid … <pos>` (or `+0` relative forms where the
UI means "after current"). `PlayContext` → command list
(`clear` + N×`addid` + `playid <first-added-id>`) via
`mpd_command_list_begin` — but note failure semantics: a command
list aborts at first ACK **[upstream]**, losing today's
skip-bad-file resilience. **[design]** Either: (i) pre-validate URIs
against library set (Sirinia has it) then list atomically; or
(ii) keep per-URI loop for PlayContext, use lists only for
folder/playlist appends from known-good URIs. Decide by measurement
(§5) — recommendation: (i) with per-URI fallback logging.
Queue refresh: `status.playlist` version unchanged → skip queue
fetch entirely (elapsed-only tick); changed → `plchangesposid`
brief diff → patch local queue, fetch meta only for changed slices
(`playlistinfo start:end`).

**Files:** `mpd_client` (new wrappers), `mpd_worker` (job payloads
pos→id where available, InsertAt/PlayContext rewrites, refresh
diff path), `application.cpp` (undo actions carry id+pos; queue
adapter already tracks `Track` copies), `models.hpp` (no change
needed — `id` exists).

**Risks.** Ids are session-scoped: after reconnect, stale ids →
ACK ARG; worker must fall back to position ops on
`MPD_SERVER_ERROR_ARG` where a position is also known (keep both in
job payload during transition). Command-list error location
(`mpd_connection_get_server_error_location`) needed for honest
logging.

### 4.4 P1 — Library strategy: `update` vs `rescan`, scoped updates, and the `listallinfo` question

**MPD provides.** `update [URI]` incremental / `rescan [URI]` full,
job-id return, `idle update/database`, `status.updating_db`;
`search/find/list/count` with `window`/`group` for paged queries
**[upstream, §3.6]**.

**Current gap.** Settings button is `rescan` (whole DB) only.
`fetchLibrary` = `listallinfo ""` (whole DB). After our own rescan,
completion is detected by polling `updating_db` transitions.

**Sketch:**
1. Settings → Music library: **two** actions — "Update music
   database" (primary, `mpd_run_update(nullptr)`) and "Rescan
   (full)" (secondary, confirm dialog — it's slow and, with null
   output servers, can stall playback labelling). Path-scoped
   update from Folders view ("Update this folder") as a later step.
2. Handle `UPDATE_ALREADY` (ACK 54) as info, not error (§4.1 mapping).
3. On `idle database` (once §4.2 lands) → debounced `requestLoad`.
4. **`listallinfo`:** keep for now (Sirinia's local-filter/search UX
   depends on a full in-memory library), but (a) measure time/bytes
   at local scale (542 songs) and extrapolate; (b) add a
   `tagtypes` mask trim (only fetch tags Sirinia displays — reduces
   payload); (c) record a decision point in §6: migrate browsing to
   server queries (`list` for artists/albums indexes, `search` +
   `window` for tracks) if libraries >~50k songs are a target.
   Do **not** half-migrate: the two models (full local copy vs
   query-on-demand) imply different adapters.

**Files:** `mpd_client` (`startUpdate(path)`), `mpd_worker`
(`JobKind::StartUpdate`, mock mirror = ticks counter like rescan),
`main_window.cpp` (Music library card), `application.cpp`
(update-state machine already exists for rescan — generalize).

**Risks.** `update` requires `admin`; read-only passwords (§3.1)
must disable/grey the buttons via capability flags. `auto_update`
on the server may already keep DB fresh — UI copy should say
"ask MPD to check for new files" not imply Sirinia scans the disk.

### 4.5 P1 — Server reflection in UI (stats, decoders, config, urls)

**MPD provides.** `stats`, `decoders`, `config` (local only),
`urlhandlers`, `tagtypes`, `commands/notcommands` **[upstream]**.

**Sketch (Settings → MPD becomes a real diagnostics panel):**
- Effective endpoint + source (env/GUI/auto) — from §4.0 resolver.
- Protocol version (labelled correctly, §3.10) + capability summary
  ("794 commands allowed, 2 denied: kill, config" — count from
  `commands`/`notcommands`).
- `stats` row(s): songs/albums/artists (server truth vs local
  derived), db_update date, uptime, playtime.
- `config` (only when connected via socket): `music_directory`,
  `playlist_directory` → feed `MPD_MUSIC_DIR` replacement
  (local artwork fallback + track-details FILE DETAILS become
  correct for *system* mpd instances whose music dir isn't
  `~/Music`). Over TCP this row shows "local socket only".
- `decoders`/`urlhandlers` behind an "Advanced" expander
  (plain-text list) — support gold, near-zero UI cost.

**Files:** `mpd_client` (`fetchStats`, `fetchDecoders` (raw),
`fetchConfig` (raw, socket-gated), `fetchCapabilities` (shared with
§4.1)), `mpd_worker` (job + update kind or fold into Library
snapshot), `models.hpp` (`ConnectionInfo` struct), `main_window.cpp`.

**Risks.** Raw-command parsing must respect libmpdclient response
framing (`mpd_recv_pair` loop + `mpd_response_finish`); `config`
over TCP returns ACK 4 (handle as "unavailable", not error).

### 4.6 P1 — Stickers: favorites & ratings (ROADMAP Phase 9, server-side)

**MPD provides.** §3.7. Local server already has `sticker_file`
**[verified-local]**, so no server change needed for the local case.

**Sketch:** Naming standard (document in README + code):
`sirinia:favorite` (`"1"`), `sirinia:rating` (`"1".."5"`),
`sirinia:playcount` (increment via `sticker inc` on track-change —
worker-side, once per songId change; debounce + never block
playback path). UI: star toggle on playback bar / track rows /
Now Playing (ROADMAP §8.1 already reserves "Favorite action pending
Phase 9"); rating widget in track details; "Favorites" filter/smart
entry in Tracks (via `sticker find song "" sirinia:favorite = 1` —
needs 2.23+ find API, §3.11) or client-side filter over a
`sticker list` batch fetched at library load (batching strategy:
per-track `sticker get` × N is N round-trips — prefer one
`sticker find` by name at load, cache map uri→value, write-through
on change; `idle sticker` invalidates).
Mock mirror: in-memory sticker map (worker mock already mirrors
every job; sticker jobs follow the pattern).

**Files:** `mpd_client` (`stickerGet/Set/Inc/Delete/List/Find`),
`mpd_worker` (jobs + mock map + playcount-on-change hook in
`postPlayback` path — careful: song-change detection exists in
`Application::applyWorkerUpdate` (`songChanged`), but sticker
writes must happen on the worker; pass via a `NotePlayback` job or
detect in worker's `fetchPlayback` wrapper), `models.hpp`
(`Track.stickers` or side maps — prefer side maps keyed by URI to
avoid bloating every Track copy), `application.cpp` (load-time
fetch, invalidation on `idle sticker`), `main_window.cpp`
(star/rating controls), `README.md` (naming standard).

**Risks.** Sticker semantics are per-URI: the same file mounted at
two paths = two URIs = two sticker sets (document). Other clients
may use overlapping names — `sirinia:` prefix avoids collisions.
`sticker find` with empty URI ("all songs") needs permission `read`
only **[inferred]** — verify against a read-only profile in tests.
Playcount inflation on reconnect-replay must be guarded (track
last-counted songId+queueVersion).

### 4.7 HTTP streaming — dedicated feasibility section  ★ explicit requirement

Three distinct things are often conflated under "MPD streaming".
They have different feasibility. **Server-side config vs
client-controllable** is called out per item.

#### (a) MPD's built-in HTTP server output (`httpd`) and Icecast/Shoutcast (`shout`)

**What exists [upstream: plugins reference; verified-local example
config `/usr/share/doc/mpd/mpdconf.example:284-296`]:**

`httpd` output (MPD itself becomes an HTTP streaming server,
ShoutCast/IceCast-like; clients such as VLC/mpv/mplayer connect):

```text
audio_output {
    type            "httpd"
    name            "My HTTP Stream"     # → icy-name header
    encoder         "vorbis"             # or "lame" (MP3), "opus", "flac", …
    port            "8000"
    bind_to_address "0.0.0.0"            # optional; IPv4/IPv6/local socket
    bitrate         "128"                # XOR quality — encoder-specific
    #quality        "5.0"
    format          "44100:16:1"         # FIXED format strongly recommended
    max_clients     "0"                  # 0 = unlimited
    genre           "…"                  # → icy-genre
    website         "http://…"           # → icy-url
}
```

Key facts:
- **No `mount`/path setting for `httpd`** (contrast `shout`, below):
  the stream is served by the MPD httpd listener itself; listening
  clients point at `http://<host>:<port>/` (any path suffix such as
  `/mpd.mp3` is a *client-side convention*, not server routing
  **[inferred from absence of a mount setting + client docs;
  verify against a live sandbox in §5]**). The task brief's
  `http://host:8000/mpd.mp3` style URL therefore works as a client
  URL, but Sirinia must not hard-code `/mpd.mp3` as if the server
  required it.
- Docs: *"It is highly recommended to configure a fixed format,
  because a stream cannot switch its audio format on-the-fly when
  the song changes"* **[upstream]**. Variable-format libraries will
  produce broken streams without `format`.
- Encoders available on this server build: `vorbis, opus, lame
  (MP3), twolame (MP2), flac, wave, null` **[verified-local:
  `mpd --version`]**. `bitrate` units/semantics are encoder-specific
  (lame/twolame: kbit/s; vorbis: `-1..10` quality scale alternative;
  opus: bit/s) **[upstream: encoder reference]**.
- Metadata: `icy-name` (from output `name`), `icy-genre`,
  `icy-url` headers; in-stream tag forwarding is encoder-dependent
  (vorbis/opus chaining vs ICY metadata for MP3) **[upstream:
  opustags setting; shout "forwards tags"]**. Some third-party
  guides show `tags "yes"` / `always_on "yes"` on httpd blocks;
  `always_on` is a generic `audio_output` option in the user manual
  **[verified-local: user.rst]**, while the httpd plugin table in
  0.25.2 does not list `tags` — treat blog snippets as unverified
  per-version **[inferred]**.
- `shout` output (MPD pushes to an Icecast/Shoutcast server via
  libshout; tags forwarded): requires `host, port, mount "/mpd.ogg",
  password, format` (mandatory), `protocol icecast2¦icecast1¦
  shoutcast`, `tls`, `encoder` (default vorbis), `name/genre/
  description/url/public/user` **[upstream; verified-local example
  mpdconf.example:249-266]**. Here the mount path *is* server config
  and the listen URL is `http://icecast-host:port/mpd.ogg`.

**What a client can control at runtime [verified-local/upstream]:**
enable/disable/toggle any output (`enableoutput` etc.), set
*runtime attributes* via `outputset` **if** the plugin exposes them
(values advertised in the `outputs` response `attribute:` lines —
Sirinia currently discards attributes, §2.3), and move outputs
between partitions. **What no client can do:** create an output,
change `type/encoder/port/bitrate/format/bind_to_address/mount`,
or restart MPD to apply config (`kill` exists but docs say never
use it; systemd is the way **[upstream]**). All of those are
`mpd.conf` edits **on the MPD machine** + `mpd` restart — outside
Sirinia's reach, especially for remote servers.

**Local reality check [verified-local]:** the user's own
`~/.config/mpd/mpd.conf` defines exactly one output (`pulse`,
"PipeWire") — **no `httpd`, no `shout`**. So today there is nothing
to stream to or from; enabling streaming on the local setup means
the user adding an `httpd` block (sample in §5) and restarting the
user service. Sirinia cannot do this for them over the protocol.

**Feasibility verdict (a): CAN (toggle) / CAN'T (create/configure).**
- Sirinia UI: already has output toggles; **missing** is only
  *showing* attributes (plugin-pronounced runtime attrs) and honest
  labelling (an enabled `httpd` output with no encoder clients is
  inaudible from Sirinia alone). Adding `outputset` UI generically
  (name/value rows from `outputs` attributes) is **Should, small**:
  `mpd_client` (`mpd_run_output_set`, expose attributes in
  `AudioOutputInfo`), worker job, Settings Playback card rows.
  Effort: S. Server-side requirement: output must pre-exist in
  `mpd.conf`; user must edit it themselves. Client permission:
  outputs control needs `control` (check `notcommands`).
- What Sirinia must **not** promise: "turn on streaming" button that
  implies creation. UI copy for an `httpd` output should show the
  listen URL template `http://<server-host>:<port>/` — but the port
  is **not** in the `outputs` response (only id/name/plugin/enabled/
  attributes) **[verified-local: output.h/protocol]** — the URL can
  only be shown if the user types it (or if a future MPD exposes it
  as an attribute). **[design]** A free-text "stream URL" field in
  Settings (persisted via §4.0 store) is the honest v1.

#### (b) Playing HTTP/HTTPS stream URLs in the queue; receiving a remote MPD's `httpd` stream

**Playing stream URLs as queue items [upstream + verified-local]:**
`add {URI}` accepts any URI an input/storage plugin handles.
Input plugins include `curl` ("Opens remote files or streams over
HTTP using libcurl", respects `http_proxy`, `~/.netrc`, TLS verify
settings) **[upstream: plugins]**; the local server advertises
handlers `http:// https:// ftp:// ftps:// rtmp://… rtsp(s)://
mmst:// nfs:// sftp:// scp:// alsa:// cdda://` **[verified-local
live `urlhandlers`]**. So `mpc add http://radio.example/stream`
works server-side today, and Sirinia's existing `addUri` path would
carry it unchanged — **no protocol work needed**, only UX:

- "Add stream URL…" dialog (paste URL → `addToQueue`/`playContext`)
  — respects ROADMAP's "no primary Add buttons" by living in queue/
  entity menus or Settings-adjacent actions.
- MPRIS `OpenUri` with `http(s)://` already flows to `playContext`
  (§2.3) — **[inferred]** it likely works today; needs a live test
  (§5) because `Track` metadata/decoration paths assume file URIs
  (artwork local fallback, file-size, "show in file manager" must
  all no-op cleanly for `http://` tracks — mostly already do via
  `contains("://")` guards, to verify).
- Stream tracks have no duration/seek guarantees: `seekcur` on a
  live stream is meaningless; progress bar must handle
  `duration == 0`/infinite gracefully (**[design]** verify against
  sandbox radio stream in §5 — Sirinia's slider code paths assume a
  finite total).

**Receiving/rendering a *remote* MPD's `httpd` output inside Sirinia
(i.e. Sirinia as the audio player): CAN'T (without becoming a
different app).** Sirinia has no audio backend — playback happens
in MPD's outputs (by design; MPRIS here is a *control* surface over
MPD, `application.cpp:2689-2734`). Decoding `http://remote:8000/`
would require an embedded player (GStreamer/ PipeWire/ALSA…) plus
its own buffering/seek/volume semantics fighting MPD's. The
protocol-sanctioned way to "listen to a remote MPD" is: remote MPD
has `httpd` output → *your local MPD* (or mpv/VLC) plays the URL.
I.e. (b)'s first bullet *is* the mechanism: add the remote stream
URL to the local queue. Document this in Settings copy; do not
build a player.

`mount` in this context (clarification): `mount {path} {storage}`
mounts a *storage* (directory tree: `nfs://`, `smb://`, WebDAV
`https://…/dav/`) into MPD's music namespace so its files enter
the database after `update` **[upstream]**. It is **not** how you
play an audio stream URL, and mounting an `http://` *stream* (as
opposed to a WebDAV directory via the `curl` storage plugin) is
not a supported notion. Sirinia UI must not label mount as
"add stream".

#### (c) Exposing/switching outputs from the UI

Already shipped: enable/disable toggles (Settings → Playback).
Gaps: attributes/`outputset` (§4.7a), `toggleoutput` (trivial),
honest empty/error states (already partially there:
`m_audioOutputsError`), and — with partitions (§4.8) — knowing
*which partition's* outputs are listed.

**HTTP streaming — summary verdict table**

| Sub-case | Verdict | Server-side (user's `mpd.conf`) | Client-side (Sirinia/protocol) | Effort |
|---|---|---|---|---|
| (a1) Toggle existing `httpd`/`shout` output | **CAN (already)** | Output block must pre-exist; fixed `format` recommended | `enableoutput` — done; add attributes display | S (attrs UI) |
| (a2) Create/reconfigure streaming output (encoder/port/bitrate/mount) | **CAN'T via protocol** | Edit `mpd.conf` on MPD machine + restart `mpd` (systemd) | Nothing — no such command (`outputset` = runtime attrs only, values advertised in `outputs`) | — (docs only) |
| (b1) Play `http(s)://…` URL / internet radio in queue | **CAN** | Server needs curl input plugin (local: yes) + decoder for stream codec | `add` — done; needs "Add stream URL…" UX + stream-track polish | S–M |
| (b2) Sirinia itself renders remote `httpd` stream | **CAN'T (by design)** | — | Would need a new audio backend; out of architecture | XL / reject |
| (b3) Local MPD plays remote MPD's `httpd` URL | **CAN** (= b1 with the stream URL) | Remote MPD needs `httpd` block; local MPD needs curl input | Paste URL → queue | S (same as b1) |
| (c) Switch outputs / `outputset` runtime attrs | **CAN / partial** | Plugin must expose attrs | `output.h` full API; UI generic rows | S |

### 4.8 P2 — Partitions (multi-room) and mounts

**MPD provides.** Partitions: independent queue/player/outputs per
partition, one per connection, switchable at runtime
(`partition {name}`), creatable/deletable by clients
(`newpartition`/`delpartition` — note: the *partition block* in
`mpd.conf` is only needed to pre-create outputs-assigned
partitions; runtime-created ones start output-less **[upstream]**).
Mounts: §4.7 clarification + `listneighbors` for discovery.

**Current gap.** None of it referenced in `src/`.

**Sketch [design].** Phase 1 (view/control one partition — the
connection's current one): `status.partition` in snapshot;
Settings row; `listpartitions` picker → `mpd_run_switch_partition`
on the worker's connection → full `requestLoad` (queue/library
context changes: library DB is *shared* across partitions —
only queue/player/outputs differ **[upstream]** — so library
needn't reload, queue must). Phase 2 (true multi-room dashboard):
N worker connections (one per watched partition) — a worker-pool
redesign reusing `MpdClient` per connection; `idle` per
connection. This is the only item that breaks the "single
`mpd_connection`" invariant (`mpd_worker.hpp:19`) — scope it
deliberately.

Mounts UI (pick from `listmounts`/`listneighbors`, mount/unmount)
only makes sense after §4.0 (needs a `control/admin` password
profile to be useful) and a `cache_directory` on the server.

**Files:** `mpd_client` (partition wrappers), `mpd_worker`
(switch job + state reset), `models.hpp` (partition name in
snapshot — `status.h` accessor exists), `main_window.cpp`
(Settings MPD card partition row/picker).

**Risks.** Permission surprises (`partition` switching needs more
than `read`); outputs silently move between partitions
(`enableoutput` steals output to current partition **[upstream]** —
Sirinia's existing output toggles would do this unknowingly once
partitions exist). **Not-now unless user confirms multi-room need
(§6).**

### 4.9 P2 — Smaller items (batch)

- **Fractional seeks** (`seekid_float`/`seekcur` with `+`/`-`):
  remove the unsigned truncation (`mpd_client.cpp:513-520` has no
  float API barrier — `mpd_run_seek_id_float` exists; `seekcur`
  float form exists in protocol [0.21+]: use `mpd_send_command`
  raw or seek-by-id). Cheap correctness for MPRIS `SetPosition`.
- **Relative volume** (`mixer.h` `change_volume`): MPRIS volume
  sets are absolute today (fine); slider drags would be smoother
  relative — optional.
- **`toggleoutput`, `getvol`**: trivial completions.
- **Stored-playlist management** (§3.5): create/rename/delete/
  add/remove/save-queue — **product decision** (ROADMAP Phase 4
  delayed deliberately); protocol cost is low (`playlist.h` full).
- **Queue `shuffle` command** (vs `random` toggle): one-shot
  in-place shuffle exists in protocol; ROADMAP removed header
  shuffle buttons — a Queue-menu item only, if at all.
- **`search`/`find` server-side** for Tracks page scaling:
  depends on the §4.4/model decision; don't start halves.
- **Crossfade/MixRamp/ReplayGain**: remain delayed per ROADMAP;
  only action: re-verify the "unreliably reported" claim on the
  local server before permanently writing them off (§5 test).
- **`decoders`/`getfingerprint`/`readcomments`**: diagnostics/
  track-details polish only.

---

## 5. Proposed phased plan for the branch

Ordering principle: **connection correctness first** (everything
else assumes you can reach the right server), then **liveness**
(idle/errors), then **capability surfacing**, then optional
stickers/partitions. Each phase is independently shippable and
leaves the app working against mock + real server.

### Phase 0 — Sandbox harness & baselines (no product code)

- **Sandbox MPD pattern.** Searched the repo: **no `16600` (or any
  sandbox-port) reference exists** (grep over `*.md/*.cpp/*.hpp/
  Makefile/tests/` — only hit is the *principle* in
  `ROADMAP.md:223-224`: *"prefer an isolated sandbox instance for
  destructive queue tests"*). **[verified-local: pattern not present]**
  Proposal **[design]**: `scripts/test-mpd/` (or `tests/sandbox-mpd.sh`)
  that launches a throwaway `mpd` on **port 16600** with
  `music_directory` = a tiny generated fixture (a few synthetic
  files via `ffmpeg`/`sox` if available, else copies), `audio_output
  { type "null" }` (never touch the user's PipeWire sink),
  `db_file`/`sticker_file`/`state_file` in a tmpdir, unix socket off
  or tmpdir-scoped, `password` profiles for permission tests, and
  `--no-daemon` under the harness. Tests point Sirinia at it with
  `MPD_HOST=127.0.0.1 MPD_PORT=16600` (today) / GUI endpoint (after
  Phase 1). Teardown kills the process and wipes tmpdir.
- Baseline measurements to record before touching code: time +
  response size of `listallinfo ""` at current library size; 1 Hz
  poll byte cost with a 500-item queue; `readpicture` chunk count
  on a large-cover fixture. (Guards Phase 3/4 claims.)

*Acceptance:* harness up/down/idempotent; Sirinia launches against
sandbox via env; baseline numbers in PR description.

### Phase 1 — Connection settings (P0 §4.0 + §4.1 error core)

Scope: settings keys + resolver, structured-fields UI + reconnect
job, socket support, classified errors + `status.error` plumbing,
capability probe (`notcommands`), fix hard-coded `localhost:6600`
labels, keepalive, timeout setting. `idle` explicitly **out**
(polling stays).

*Acceptance:* (i) fresh profile defaults to env-or-localhost exactly
as today; (ii) GUI host/port/password/socket changes apply **live**
without restart, wrong password shows "Wrong password" (not generic
failure) and last-good state isn't destroyed; (iii) socket-only
server (sandbox with TCP disabled… `bind_to_address` a socket path)
connectable via GUI path field; (iv) mock fallback unchanged for
unreachable endpoints; (v) settings.txt round-trips a password with
internal spaces/`@`/`=`; password file mode 0600 if dedicated file
chosen; (vi) README env section updated to final precedence.

### Phase 2 — Liveness: `idle` + diff refresh (P0 §4.2/§4.3)

Scope: second-connection idle thread (fallback to polling if idle
dies), mask→refresh mapping, `plchangesposid` diffs,
version-gated queue fetches, elapsed interpolation, backoff
reconnect (from §4.1's state machine), fractional seek.

*Acceptance:* changes made by `mpc`/second client reflect in
Sirinia <200 ms (local); zero queue-meta traffic while idle
(verified via sandbox `mpd` verbose log or `tcpdump`-free packet
count on loopback); killing/restarting sandbox `mpd` recovers
without manual button (within backoff) and never wedges the worker
(control jobs during outage return with classified error, queue
drains); progress bar smooth while paused/playing.

### Phase 3 — Queue correctness & database UX (P0 §4.3 rest + P1 §4.4)

Scope: id-based ops, InsertAt via `addid`, PlayContext strategy
(list vs loop per §4.3 measurement), `update` vs `rescan` buttons
(+ folder-scoped update), `UPDATE_ALREADY` UX, `tagtypes` trim for
`listallinfo`.

*Acceptance:* concurrent-client torture in sandbox (scripted
`mpc`/raw-socket interleavings) — delete/move/undo hit intended
songs; folder update only re-scans that subtree; rescan button
requires confirmation + `admin` capability gating.

### Phase 4 — Reflection & streaming UX (P1 §4.5/§4.7)

Scope: Settings diagnostics (stats/commands/decoders/config-if-socket),
`outputset` attribute rows, "Add stream URL…" (queue menu/context),
stream-track guards, docs page "Streaming with MPD" (mpd.conf
snippets for httpd/shout — server-side steps explicitly marked
"on the MPD machine, then restart mpd").

*Acceptance:* sandbox with an added `httpd` output (encoder lame,
fixed format): toggling it from Sirinia starts/stops the stream;
VLC/mpv (or `curl`) receives audio at `http://127.0.0.1:<port>/`;
a generated radio-like stream (sandbox `ffmpeg` HTTP server or a
second sandbox `httpd`) plays via queue URL with graceful
zero-duration UI; rightsized permissions profile (read-only
password) shows disabled controls with reasons.

### Phase 5 — Optional: stickers, then partitions (P1 §4.6 / P2 §4.8)

Only on confirm (§6). Stickers: load-batch + write-through +
favorites/rating UI + playcount. Partitions: Phase-1 single-view
switcher first; multi-connection dashboard only with a dedicated
design pass.

### Cross-cutting test strategy

- **Existing suites:** `meson test` (`test_models`,
  `test_icon_resolver`, `test_theme` — `meson.build:67-100`). New
  pure-logic units worth adding: endpoint-string parser/resolver
  (the §4.0 precedence logic) and error-classifier mapping — both
  are string/enum pure functions, ideal `test_*` candidates.
- **Mock-mode harness:** keep parity — every new job gets a mock
  mirror (existing pattern, `mpd_worker.cpp` switch pairs); the
  unreachable-port launch test from `README.md:256-259` must keep
  passing (manual today; automate under sandbox Phase 0).
- **Sandbox live tests (port 16600):** destructive queue ops,
  permission profiles (no password / read-only / full), partition
  switch, mount/unmount (cache_directory set), `httpd` on/off,
  server kill/restart mid-session, large-queue `plchanges` diff.
- **Remote-compat check:** run one pass against sandbox bound to a
  non-localhost interface with `MPD_MUSIC_DIR` unset — artwork
  must come from protocol only (local fallback must no-op).
- **Regression guard:** screenshot smoke (Wayland) for Settings MPD
  card changes; `meson setup` clean build with `-Wall -Wextra`.

**Risks / blockers (branch-level).** (1) Endpoint precedence needs
a product decision before Phase 1 UI (§6 Q1). (2) libmpdclient
floor raise (2.20→2.23+) if sticker-find/protocol-features land —
check target distros. (3) `idle` second-connection doubles
password/permission surface — sandbox must cover auth failure on
the idle leg specifically. (4) Workers' serialized queue is a
single point of stall for bulk ops — Phase 2 diffs mitigate;
`listallinfo` remains a phase-4+ question. (5) `httpd` validation
needs an encoder + fixed format in sandbox (present locally:
`lame`, `vorbis`).

---

## 6. Open questions for the user

Decisions only you can make (recommendations in brackets are this
document's, not assumptions):

1. **Connection precedence:** GUI-saved vs env (`MPD_HOST` etc.)
   when both exist? [Recommend: GUI wins, UI states the effective
   source.] And: keep supporting the Sirinia-only `MPD_PASSWORD`,
   or migrate users to `password@host`/GUI password field?
   [Recommend: keep reading `MPD_PASSWORD` env as fallback forever,
   document it as legacy.]
2. **Password at rest:** dedicated mode-0600 file vs plain
   `settings.txt`? [Recommend: dedicated file + plain-language
   warning.] Is a system-keyring integration worth a dependency?
   [Recommend: no.]
3. **Multiple server profiles** (named endpoints, quick switch) —
   wanted now, or single-endpoint v1? [Recommend: single v1.]
4. **Mock auto-recovery:** should periodic refresh silently leave
   mock when a server appears (backoff probe), or only on manual
   Reconnect? [Recommend: silent recovery with backoff; mock is a
   dev aid, not a mode users choose.]
5. **Library model ceiling:** is `listallinfo` whole-DB loading
   acceptable at your library sizes, or should browsing migrate to
   server-side `search`/`list` queries (bigger refactor, enables
   huge/remote libraries)? Any target size (10k? 100k tracks)?
6. **HTTP streaming scope:** is (a) toggling pre-configured
   `httpd`/`shout` outputs + (b1) "add stream URL" enough, or do
   you want Sirinia to *guide* `mpd.conf` edits (docs/snippets) —
   recognising the edit+restart must happen on the MPD machine?
   Will you add an `httpd` block to your own `~/.config/mpd/mpd.conf`
   (none exists today) for testing?
7. **Partitions/multi-room:** real need (multiple rooms/outputs
   from one MPD), or is single-partition control sufficient?
   [Determines whether §4.8 Phase-2 multi-connection work happens.]
8. **Stickers rollout:** favorites + 1–5 ratings + playcount
   (Phase 9 prototype used *local* storage on an unmerged branch)
   — switch the plan to server stickers, accepting per-URI quirks
   and `sticker_file` dependence? Rating namespaced
   `sirinia:rating` OK?
9. **Playlist management** (create/rename/delete/add tracks/save
   queue): still deliberately delayed (ROADMAP Phase 4), or does
   this branch change that? It reorders §4 priorities.
10. **Crossfade/MixRamp/ReplayGain:** re-test on the local server
    (it reports `mixrampdb` in `status`) before keeping them
    permanently cut, or is the ROADMAP decision final?
11. **libmpdclient floor:** OK to raise `meson.build` minimum from
    2.20 to 2.23/2.24 for sticker-find etc.? Any distro you must
    keep building on with older libmpdclient?
12. **Remote `MPD_MUSIC_DIR`:** if Settings gains a socket
    connection, `config` can supply the real music dir locally —
    is the local-cover fallback still wanted for TCP remotes where
    the dir happens to be shared (NFS)? [Recommend: keep guarded
    fallback, label it "local files only".]

---

## 7. Sources

**Local (verified by reading/executing on this machine):**

- Repo: `src/mpd/mpd_worker.{hpp,cpp}`, `src/mpd/mpd_client.{hpp,cpp}`,
  `src/app/application.{hpp,cpp}` (poll loop, settings, MPRIS),
  `src/ui/main_window.cpp` (Settings MPD/outputs cards, reconnect
  button), `src/models/models.hpp`, `meson.build`, `README.md`,
  `ROADMAP.md` (branch `feature/continuous-mpd-integration`,
  base `431d698`, all line refs as of research).
- System libmpdclient 2.28 headers: `/usr/include/mpd/{connection,
  settings,idle,status,stats,sticker,partition,mount,output,
  password,error,protocol,capabilities,client,database,send,
  albumart,readpicture,player,queue,playlist,search,mixer,
  replay_gain,message,neighbor,feature,tag,song,async,version}.h`;
  `pkg-config --modversion libmpdclient` → `2.28`;
  `/usr/share/doc/libmpdclient/{README.rst,NEWS}`.
- System MPD 0.25.2: `mpd --version`; man pages `mpd(1)`,
  `mpd.conf(5)`; `/usr/share/doc/mpd/html/{protocol,plugins,
  client,mpd.conf.5}.html`; `/usr/share/doc/mpd/mpdconf.example`
  (httpd example lines 284-296, shout 249-266, permissions 166-182);
  `~/.config/mpd/mpd.conf` (single `pulse` output, no httpd, no
  password); live read-only protocol probe on `127.0.0.1:6600`
  (`status/commands/notcommands/urlhandlers/outputs/
  listpartitions/config/stats/listmounts/tagtypes` — results
  quoted inline; `config` ACK 4 over TCP verified).

**Upstream (web):**

- MPD Protocol documentation — <https://mpd.readthedocs.io/en/stable/protocol.html>
  (also identical copy in local `/usr/share/doc/mpd/html/protocol.html`):
  hello/versioning, ACK codes, command lists, `idle` accumulation
  semantics, full command reference incl. partitions, outputs/
  `outputset`, reflection (`config` local-only, `commands`,
  `decoders`, `urlhandlers`), mounts/stickers.
- Client Developer's Manual — <https://mpd.readthedocs.io/en/stable/client.html>
  (fetched): "Do not hard-code localhost:6600"; connection
  fallback order; `MPD_HOST`/`MPD_PORT`/`MPD_TIMEOUT` conventions,
  `password@host` and abstract-socket forms.
- Plugin reference (`httpd`, `shout`, encoders `lame/vorbis/opus/
  flac/twolame/wave`, input `curl`, storage `curl/nfs/smbclient`,
  database `cache_directory` requirement for mounts) —
  <https://mpd.readthedocs.io/en/stable/plugins.html>
  (local copy: `/usr/share/doc/mpd/html/plugins.html`).
- `mpd.conf` man page / user manual (password permission profiles
  `read,add,player,control,admin`, `default_permissions`) —
  <https://mpd.readthedocs.io/en/stable/mpd.conf.5.html>,
  <https://www.musicpd.org/doc/user/>.
- libmpdclient API docs — <https://www.musicpd.org/doc/libmpdclient/>
  (header-level facts cross-checked against installed 2.28 headers).

*End of research document. No code changes were made; the only file
written is this document.*
