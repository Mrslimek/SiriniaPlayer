# Sirinia — Development Roadmap

Guiding principles (see also 20.12.2026.md):

- **Play is the primary action** and always replaces the queue with the
  selected context (album / track-in-context / recursive folder / artist /
  library / playlist), starting at the selected track. No append/merge.
- **No primary "Add to queue" buttons** in browsing views; manual queue
  management lives in the Queue view (and, later, per-entity menus).
- The Queue and track-details views are full-page toggles opened from
  the playback bar, over the current sidebar section. Track details is
  a metadata view, not a second playback interface.
- Minimal chrome: icon-rail sidebar, magnifier search fields, volume
  behind a hover popup. Preferences persist in config/state storage
  (TOML migration planned, see priority block below); colors come
  from semantic theme roles only.

**Status legend:** Done = implemented · Partial = implemented in part ·
Delayed = deliberately postponed · Planned = not yet implemented.

| Phase | Status |
|---|---|
| 1. Core music library | Done |
| 2. Artwork and visuals | Done |
| 3. Playback and queue | Done |
| 4. Playlists | Done |
| 5. Settings | Partial — appearance/settings rework planned (priority block) |
| 6. Search | Done |
| 7. Advanced playback | Done (7.3 items cut, see Removed) |
| 8. Track details | Done (lyrics delayed, open-from-library planned) |
| 9. Personal library | Planned — favorites/ratings only (prototype on unmerged branch) |
| 10. Interface flexibility | Done — leftovers: Tracks grouped album view, Play-button coverage audit |
| 11. Desktop integration | Partial — MPRIS done; notifications/tray planned |
| 12. Audio and quality of life | Partial |
| 13. Adaptive layout | Dropped as a planned phase (research only) |

---

## Phase 1. Core Music Library — Done

- **1.1 Folders browser:** sidebar Folders section over MPD's database
  (`lsinfo`/`listallinfo`), recursive folder Play with deterministic
  entry ordering, per-track Play, parent navigation.
- **1.2 Artists:** artist list + detail page with per-album sections
  (header with cover/title/year/count and its own Play, indented
  tracks, collapse per album), Play-all and per-track Play. Artists are
  indexed by track credits as well as album artist (guest spots count).
- **1.3 Tracks:** global track list with artwork; a single click only
  selects a row, playback starts via the explicit Play button or a
  double-click on the row (in the current context).

## Phase 2. Artwork and Visual Experience — Done

- **2.1 Unified artwork:** album/track artwork throughout (grid, lists,
  queue, bar, track details), per-track cached files (compilations keep
  each track's own embedded cover), graceful placeholders, async fetch
  on the worker (embedded art first, then `albumart`, then local cover
  files).
- **2.2 Artist images (Deezer):** independent provider thread, exact
  match, persisted negative cache, 30 s cooldown, gated by the Settings
  network toggle (default on).
- **2.3 Noctalia theming:** follows the live Noctalia palette
  (watcher-polled) with a built-in fallback; semantic color roles only.

## Phase 3. Playback and Queue — Done

- Play always replaces the queue with the resolved context and plays
  immediately (see principles above); queue rows jump-play on their
  Play button.
- **Queue view:** full-page toggle from the playback bar — inspect,
  reorder (up/down), remove, clear, shuffle queue, now-playing
  indicator; underlying sidebar section stays selected.
- **Playback bar:** three zones (track info with clickable artwork →
  track details and artist/album links; transport + seek; repeat /
  shuffle / consume / volume-hover-popup / Queue toggle), state synced
  from MPD including changes by other clients.

## Phase 4. Playlists — Done (including management)

Done: list playlists (list/grid), open/browse detail, Play (replace
queue), per-track Play inside a playlist, add playlist to queue.

Management (server-side stored playlists, so changes are visible to
every connected client): create (empty, or create-and-add), rename,
delete, add tracks (track/album/artist/folder menus), remove tracks
(menu + Delete key), reorder (Alt+arrows / grip drag), clear, save queue as
playlist (create/append/replace). Dead entries (files replaced since
the playlist was made) are flagged against library membership.
External changes sync live through an `idle stored_playlist`
subscription, backed by targeted metadata reconciliation
(names/Last-Modified/`playlistlength` counts; failed mutations are
reported in the UI).

Dropped (decided 2026-12-25, confirmed 2026-12-31): bulk remove via
multi-selection, save-search-as-playlist, and duplicate/copy a
playlist — see Removed as out of scope.
- Large-playlist paging / server-side search (`listplaylistinfo`
  ranges, `searchplaylist` windows) — deferred optimization; loading
  and filtering locally is fine at current library scale.

## Phase 5. Settings — Partial

Done: Settings page with connection status/server/MPD version, library
rescan with progress state, audio-output enable/disable, configurable
persisted keybindings, Deezer network toggle. GUI editing of the MPD
connection (host/port/password/socket) is done too: a first-launch
first-launch onboarding wizard (Local folder + tested MPD connection)
persists `mpd.*`/`local.*`/`sources.*` settings and connects live
(precedence: environment > saved > localhost:6600); multi-source
browsing with independent playback source landed with the backends
refactor (see Features → Music sources).

## Phase 6. Search — Done

- Contextual search per page (Albums/Artists/Tracks/Folders/Playlists),
  debounced, with result highlighting; fields collapsed to a magnifier
  icon until clicked or typed into (type-to-focus), collapsing again
  on Esc / blur-with-empty-query.
- Global search (Ctrl+K by default, remappable): grouped artists/
  albums/tracks/playlists, keyboard navigation, persisted history.

## Phase 7. Advanced Playback

- **7.1 Repeat modes — Done:** off / repeat queue / repeat one / stop
  after track, synced with MPD (`repeat` + `single` states).
- **7.2 Shuffle — Done:** MPD random toggle (playback bar), synced.
  One-shot shuffled-play header buttons existed historically and are
  being removed (see 20.12.2026.md) — bar shuffle is the one shuffle.
- **7.3 Cut:** consume mode is **done** (bar toggle incl. oneshot
  display). Crossfade, MixRamp and ReplayGain were implemented once,
  then **cut**: MPD (null output) accepts but does not reliably report
  them in `status`, so they cannot be shown truthfully. See Removed
  as out of scope.

## Phase 8. Track Details (Now Playing)

- **8.1 Done as a track-details view:** opened from the playback-bar
  artwork; large artwork, TRACK INFORMATION + FILE DETAILS, clickable
  artist/album links, responsive layout. No transport controls of its
  own — the playback bar provides play/seek/shuffle/repeat. Favorite
  action pending Phase 9.
- **8.2 Lyrics — Delayed:** MPD has no native lyrics support; would need
  an independent provider (embedded/LRC/LRCLIB), sync and caching.
- **8.3 Planned:** open track details from anywhere in the library
  (today only via the playback-bar artwork).

## Phase 9. Personal Music Library — Planned

Favorites (MPD stickers) and 1–5 ratings with filtering. A prototype
exists on the unmerged `feature/personal-library` branch and is
intentionally not in the current line yet. Listening history /
most-played / play counts are **dropped** — listening statistics are
out of scope (see Removed).

## Phase 10. Interface Flexibility — Done (leftovers noted)

Done since the 2026-12-20 agenda (20.12.2026.md): per-page view modes
(grid ↔ list, Miller on Folders) with segmented switch, activation
model (single-click select / double-click activate), header sort
menus, unified list headers with click-to-sort, stepped grid zoom,
hideable sidebar destinations, three-dot entity menus, clear-search
on tab switch, single-shuffle cleanup. Superseded: column
drag-resize/reorder (unified headers replaced it — click-to-sort
only, column order persists, widths do not).

Leftovers:

- Play button coverage audit (Tracks header, tiles, playlist rows…).
- Per-page view modes (grid ↔ list on Albums, Artists, Playlists and
  Folders, plus a Luciole-style Miller columns mode on Folders),
  persisted per page and switched via a segmented header control
  (Ctrl+1/2/3). The Tracks page deliberately has no plain grid view
  — track cards would only duplicate the Albums grid. Planned
  instead: a grouped "album view" for Tracks, showing all tracks
  grouped into per-album sections (like the artist page's album
  cards) instead of one flat list.
- Activation follows the Luciole file-view model, with no setting:
  a single click only selects/highlights the entity, a double click
  (within 400 ms) activates it — opens albums/artists/playlists/
  folders and plays tracks in the current context. Explicit Play
  buttons remain single-click. Grid activation is release-based
  (drag cancels); right-click selects and opens the entity menu.
- Luciole view extras: header sort menus per page (persisted
  `sort.<page>`), Tracks details columns with click-to-sort,
  drag-resize and drag-reorder (`columns.tracks`), stepped grid
  zoom (Ctrl+=/-/0 and Ctrl+scroll, persisted `view.gridZoom`),
  arrow-key focus cursor with a distinct focus ring + Enter
  activation, and centered glyph empty/loading notices. Deliberately
  not adopted (music-player semantics): multi-selection, Luciole's
  per-folder view memory, details-column visibility menus, Miller
  column resize dividers/shared scrollbar, and type-ahead typing
  modes (typing drives the search fields here).
- Three-dot entity menus (done; Add to queue as a menu item, track
  info, show in file manager… — no Play Next, see Removed).
- Clear contextual search on sidebar-tab switch (Queue/track-details
  overlays excepted).
- Hideable sidebar destinations (persisted toggles).
- Single-shuffle cleanup: remove Shuffle buttons outside the bar.

## Phase 11. Desktop Integration — Partial

Done: MPRIS (`org.mpris.MediaPlayer2.sirinia`): Play/Pause/PlayPause/
Stop/Next/Previous/Seek/SetPosition, Metadata (incl. artUrl), Loop/
Shuffle/Volume, Quit; Raise is a no-op (CanRaise=false), OpenUri plays
a single file path, TrackList interface not implemented. This makes
Noctalia/playerctl/media-key control work. In-app configurable
shortcuts are done.

Planned: hardware media keys handling beyond what clients send via
MPRIS/playerctld, desktop notifications on track change, system media
controls beyond MPRIS, optional tray.

Priority backlog (from the Ubuntu/GNOME VM test, 2026-12-30):

- Optional in-app window controls: close / minimize / fullscreen
  buttons rendered by Sirinia itself (setting, off by default or
  auto-detected). Needed on compositors that draw no decorations for
  Sirinia — GNOME/mutter provides none (verified on Ubuntu 24.04:
  the window has no close/minimize affordance at all), while KWin
  draws SSD buttons by default, so avoid duplicating controls there.
- Follow the system light/dark theme: track the portal/settings
  color-scheme and switch the app palette automatically. Icons
  already follow via FollowsColorScheme themes; surfaces/text do
  not yet.
- Adopt server playback state on integration switch: switching the
  browse source to MPD must also fetch the server's current playback
  snapshot (track/position/state), not just the library. Today a
  fresh launch syncs correctly, but switching Local → MPD while MPD
  is already playing leaves the playback bar showing the old
  (idle local) state — the new worker's Playback updates are routed
  browse-only. Verified on the Fedora guest 2026-12-30. Fix at
  integration startup: initial status fetch on switch, adopting the
  server as playback source when nothing else is audibly playing
  (never interrupt an active local playback; existing handover
  rules still apply on first play from the browsed source).
- Custom color mode (revisit properly): removed from the UI
  2027-01-02 after repeated confusion — accent applying on
  focus-loss, an unidentifiable baseline canvas when no palette
  file was imported, and Automatic scheme secretly following
  Noctalia in a Pollen session. A future version should offer:
  staged key-color fields (primary/secondary/tertiary/error/
  surface/text) with a swatch palette picker, Preview (temporary,
  revertible) vs Apply (persisted) as the only ways to change the
  canvas, an explicit caption naming the base palette (imported
  file vs baseline), and palette JSON import/export restored.
  Stored appearance.custom*/accent keys are inert until then.

## Priority block — Ubuntu/Fedora portability + settings/appearance rework (2026-12-31)

One consolidated work block from the Ubuntu 24.04 (GNOME/mutter) and
Fedora 44 (KDE/kwin) VM tests. Verified there: source builds run and
render on both; the prebuilt Arch tarball does not load on Ubuntu
24.04. Items:

Status (2026-12-31): implemented on `feature/settings-toml` —
settings TOML migration + config/state split, Appearance tab
(mode/builtin/accent/custom import-export), in-app window controls,
portal follow-system resolution in the watcher, adopt-server-playback
on switch, vendored stb headers, libmpdclient <2.24 fallback,
per-distro BUILDING.md deps. Release baseline decision: tarball
stays Arch-built (recent ABIs documented); older distros build from
source (CI container rework deferred). Pollen Desktop support added
on `feature/pollen-integration` (built on settings-toml): Appearance
mode gains Pollen + Shell (auto) default; see below.

Settings storage migration (txt → TOML, config/state split):

- Replace the hand-rolled `key=value` store in
  `~/.local/state/sirinia/settings.txt` with TOML (typed values,
  sections, arrays — ends string-hacking like
  `columns.tracks=artist:56,title:56,…`). One-time importer from the
  txt file (keep a `.bak`); atomic writes.
- Split by XDG role: genuine configuration moves to
  `~/.config/sirinia/config.toml` (appearance, sources/endpoints,
  keybindings, stream settings); ephemeral UI state (columns, sort,
  view modes, sidebar width, search history) stays in
  `~/.local/state/sirinia/`.

Appearance tab (Settings; all values in `[appearance]` config):

- Mode: Shell (auto, follows the running shell) / Noctalia /
  Pollen / Builtin palette. (System mode — portal scheme over a
  hardcoded Ayu pair — removed 2027-01-02 as redundant with
  Builtin; stored mode=system loads as Shell (auto).)
- Builtin picker over the ported palettes (Ayu, Catppuccin,
  Dracula, Eldritch, Gruvbox, Kanagawa, Noctalia, Nord, Pollen,
  Rosé Pine, Tokyo-Night); extend the ported table if upstream adds
  more.
- Custom color mode: removed from the UI (2027-01-02) after
  repeated confusion; designed again from scratch later — see
  backlog. Stored custom keys are inert (cleared by Reset) and a
  stored mode=custom loads as Shell (auto).
- Optional in-app window controls (close/minimize/fullscreen,
  opt-in): compositors without decorations (GNOME/mutter) get none
  today; avoid duplicating KWin SSD buttons.
- Pollen Desktop as a second shell source (same repo, no fork):
  Appearance mode gains Pollen, and the default/reset value becomes
  Shell (auto) — Pollen when the session desktop names it
  (`XDG_CURRENT_DESKTOP` contains `pollen`), Noctalia otherwise.
  Pollen palette comes from its generated template file
  `~/.config/luciole/colors.toml` (`[colors]` follows the desktop,
  `[dark]`/`[light]` serve scheme overrides), regenerated by Pollen
  for every source type; fallback resolves `~/.local/state/pollen/
  pollen.toml` [theme] (same keys as Noctalia) via the ported builtin
  tables (+ Pollen's own palette) and v2/v3 JSON palettes. A future
  `pollen-templates` entry rendering `~/.config/sirinia/
  pollen-theme.toml` takes precedence when present.

Portability fixes from the distro tests:

- Release tarball needs representable baselines: the Arch-built
  tarball requires GLIBCXX_3.4.36 / libjxl 0.13 / libtag.so.2, absent
  on Ubuntu 24.04. Decide: build release tarballs on the oldest
  supported distro in CI, or document source builds as the 24.04 path.
- `stb_image_resize2.h`: Ubuntu 24.04's libstb-dev predates it.
  Vendor the needed stb headers (resize2 + write) into the repo or
  document the backfill.
- libmpdclient: meson gate already fixed to ≥2.24 (2.23 lacked
  `mpd_song_get_real_uri`). Ubuntu 24.04 ships 2.22 — either document
  the source backfill or add a compile-time fallback to
  `mpd_song_get_uri` for <2.24.
- Document verified per-distro build commands in BUILDING.md
  (Ubuntu 24.04 apt list; Fedora 44 dnf list incl. the
  `wayland-protocols-devel` rename).

Already in the Phase 11 backlog, part of this same block:

- Follow-the-system-theme resolution (portal) for the watcher.
- Adopt server playback state on Local → MPD integration switch.

## Phase 12. Audio and Quality of Life — Partial

Done: audio-output management (Settings toggles
plus a click-toggle devices popup in the playback bar), format/duration
info in track details. HTTP streaming (merged 2026-12-28):
`httpd`/`shout` outputs are labeled as stream outputs with a
configurable URL hint (`mpd.streamPort`/`mpd.streamPath`,
Settings → MPD), and local listening via mpv is opt-in
(Settings → Source → MPD → "Play stream locally", off by default; mpv
is an optional runtime dependency). Sirinia never toggles server
outputs automatically. The in-player volume button/popup was
removed — loudness is delegated to per-app system mixing
(PipeWire); MPRIS volume retained. Server setup is documented in
[Features](FEATURES.md).

Planned: filtering options beyond search (header sort menus on the
browsing pages are done). Removed as out of
scope: sleep timer, smart playlists, listening statistics (see below).

## Phase 13. Adaptive layout — Dropped as a planned phase

Research done (`ADAPTIVE_LAYOUT_RESEARCH.md`): today the fixed
three-zone bar clips off-canvas below ~830px and nothing re-layouts
on resize (bar built once, `prepareFrame` only relayouts). A first
tier implementation (Wide ≥1024 / Compact ≥768 / Narrow ≥520 /
Mini <520, two-row bar, hamburger nav, column/grid fallbacks,
360×420 minimum, player-only mini surface) was attempted on
2026-12-27 and **removed at user request** — small-window layout
needs a more careful, incremental pass, not a big-bang tier system.

Not planned. Only revisit as small incremental fixes if a concrete
need appears (bar fit first, validate at each scratchpad size) —
the tier system stays dropped; open questions remain in the
research doc §5.

---

## Removed as out of scope (by design)

These were considered and deliberately dropped under the principles
above; do not re-add without revisiting the principles:

- Primary "Add to queue" buttons, "Play Next", drag-and-drop queue
  construction, restore-previous-queue — queue construction is
  secondary/future (entity menus), not part of ordinary playback.
  (Save-queue-as-playlist itself is done, Phase 4.)
- Crossfade / MixRamp / ReplayGain — unreliable MPD reporting
  (see 7.3).
- Playlist file import/export (M3U path portability) — stored-playlist
  management is done (Phase 4); file import/export is not planned.
- Bulk multi-selection (everywhere) — decided against (Phases 4/10);
  queue building stays single-item via entity menus.
- Duplicate-a-playlist, save-search-as-playlist — no native MPD op /
  no use case found (Phase 4 deferred items, now dropped).
- Adaptive layout tiers (Phase 13) — attempted 2026-12-27, removed at
  user request; only small incremental fixes if a need appears.
- Listening history / most-played / play counts — listening
  statistics (Phase 9 keeps only favorites/ratings).
- Sleep timer, smart playlists, listening statistics — unrelated to
  the minimal Play-centric workflow.

## Development Principles

- Use the active backend as the source of truth for library and
  playback state (MPD, local files, or mock); keep the UI
  backend-agnostic behind `IMusicBackend`.
- Keep UI components independent of MPD implementation details.
- Keep external metadata providers independent of the UI.
- Reuse artwork loading/caching infrastructure.
- Avoid blocking the UI thread (worker/thread-owned MPD connection).
- Preserve remote-MPD compatibility (no local-filesystem assumptions
  except guarded artwork/show-in-file fallbacks).
- Prefer extending `noctalia-ui` over duplicating infrastructure;
  keep vendored-lib patches minimal and called out.
- Test against both mock mode and a real MPD server (prefer an
  isolated sandbox instance for destructive queue tests).
