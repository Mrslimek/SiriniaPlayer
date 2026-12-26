# Documented bugs

Known, currently-unfixed bugs. Parked items stay here until revisited —
do not silently re-attempt the same fixes without new evidence.

## 1. Track-details Artist/Album values vertically misaligned with their name labels

- **Status:** Open / parked. All attempted fixes reverted on 2026-12-19
  (branch `polishing`).
- **Area:** Now Playing / track-details page, TRACK INFORMATION section.
- **Severity:** Cosmetic, but persistent and user-visible on every toggle
  into the details view.

### Symptoms

In the track-details page, the **Artist** and **Album** values sit
vertically shifted (reported ~5 physical px upward) relative to their
left-hand name labels (`Artist`, `Album`). The plain (non-link) rows —
Title, Release Year, Genre, etc. — align correctly with their labels.

Artist/Album are the only rows whose values are clickable links
(`ButtonVariant::Ghost` buttons, `linkRow`); every other value is a plain
`Label` (`metaRow`). That difference is the strongest lead: whatever the
link rendering does differently introduces the offset.

Note the values legitimately use a larger font (`fontSizeBody`) than the
labels (`fontSizeCaption`), so glyph tops/bottoms will never coincide
exactly. The bug is a baseline shift beyond that inherent difference —
the values look like they belong to a different row.

A similar complaint was made earlier about the playback-bar artist/album
buttons.

### Reproduction

1. Start the app (fresh build — see "Stale-instance trap" below).
2. Open the track-details view **at runtime** by clicking the playback-bar
   artwork (or toggling Now Playing), i.e. after the app is already showing
   another page.
3. Compare the Artist/Album value baselines against their name labels and
   against the plain Title / Release Year rows.

The runtime-toggle path matters: agent-side screenshots taken a few
seconds after a **startup** launch of the details page measured aligned
(see Evidence), while user screenshots of the toggle-opened view show the
shift. Freshly-built pages may render differently on their first frame
before a later relayout corrects them — that timing difference was never
fully pinned down.

### Evidence gathered

- Screenshot pixel measurement (grim + PIL, display scale 2, crop around
  TRACK INFORMATION) of agent-launched builds at startup: with the
  hug-content 28px button build, Artist/Album glyph **tops were within
  1 physical px** of their labels and bottoms within ~1–2px — tied with
  the plain Title/Release Year rows. So at startup, seconds after launch,
  that build measured aligned.
- User screenshots of the runtime-toggled view consistently showed the
  shift on every build tried, including the one that measured aligned at
  startup (`f89a104`, double layout pass).
- These two facts conflict. Possible explanations, none proven:
  first-frame/stale-layout rendering that later relayouts heal (polls,
  resizes, hover, etc. trigger relayouts), and/or stale long-running
  instances rendering old binaries (see below).

### Attempted fixes (all reverted)

All in `src/ui/main_window.cpp` unless noted. Reverted by restoring the
file to its `e615233` state ("Align metadata values in a fixed column"),
plus removing uncommitted diagnostic scaffolding. Verified: file is now
byte-identical to `e615233`; no `MPDPLAYER_TEST_TOGGLE_NP` /
`m_testToggleNpAt` remnants in `src/`.

| Commit | Attempt | Outcome |
|---|---|---|
| `33f5b97` | Pin heights: `controlHeight` + `height` = 28px track-details links, 24px playback-bar artist/album buttons, on top of existing `minHeight` | User still saw the shift. |
| `372371c` | Replace `Button` links with `InputArea` + padded `Flex` + `Label` (hover fill via enter/leave) | Rows collapsed: `InputArea` measures at its assigned size (0 when unset) and only forwards layout, so the links measured zero height and stacked on top of each other. A later uncommitted variant with explicit height measured worse than plain labels. |
| `f34270e` | Hug-content `Ghost` buttons with default **center** content alignment (28px), name cells changed from `Box` to centered `Flex` rows; playback-bar buttons lose `contentAlign = Start` | Measured aligned in agent startup screenshots, but user still saw the shift in the toggled view. |
| `ca3ae9f` | "Restore hug-content buttons" — effectively a comment-only change on top of `f34270e` | No behavioral change; kept the stack honest about what was actually running. |
| `f89a104` | Run a **second full layout pass** at the end of `Application::buildScene` (`m_sceneRoot->layout(*m_renderer)`) | Based on the stale-assigned-height theory below. Startup screenshots measured aligned; user still saw the shift after toggling. Reverted. |

Also created and removed (never committed): temporary env-triggered
diagnostic (`MPDPLAYER_TEST_TOGGLE_NP`) that auto-toggled the Now Playing
view ~1.5s after startup to reproduce the runtime-toggle path for
screenshots. Removed together with the fixes; re-create it if needed for
the next investigation.

### Suspects / hypotheses (unproven)

1. **`Button::doLayout` label placement vs. assigned height**
   (`lib/ui/controls/button.cpp:838-924`). It snapshots
   `assignedHeight = height()` from the *previous* pass when
   `arrangingByLayout()` / size was assigned (lines 839-841), runs
   `Flex::doLayout`, then preserves the assigned box (858-860). For
   non-`Start` content alignment it vertically centers content with
   `targetTop = (height() - contentHeight) * 0.5F` (line 912) — using
   whatever `height()` is current at that moment. On a freshly built page
   that can be stale (0 or a previous layout's value), shifting text
   until a later relayout. This was the theory behind `f89a104`; the
   double layout pass did not convince the user, so treat as unproven.
   Note the current (reverted-to) `linkRow` uses
   `contentAlign = Start`, which skips the centering block entirely
   (line 872), relying on `Flex` + padding instead.
2. **Hover / Ghost / padding treatment — untested, user's suggestion.**
   The user explicitly suggested: *"try removing this hover effect to see
   if it would solve the problem."* This was **never tested**. In current
   code `Button` hover only changes colors (`applyVisualState`,
   `lib/ui/controls/button.cpp:751+`; Ghost hover = `ColorRole::Hover`
   fill), with no padding change found — but hover also goes through the
   internal `InputArea`, visual-state animation, and paint-dirty paths,
   and the buttons carry `paddingH = 6`. Worth an A/B: `setHoverSuppressed(true)`,
   a non-Ghost variant, and/or `paddingH = 0`, measured on the
   runtime-toggle path.
3. **Row alignment asymmetry.** `linkRow`'s row is `FlexAlign::Center`
   with a fixed-width `Box` name cell (190px, no layout participation
   beyond width), while `metaRow`'s row is `FlexAlign::Start`. The link
   button has `flexGrow = 1` and `minHeight = 28`. Any of these could
   interact with how the button's internal label is placed.
4. **Label vs. Button-label font metrics.** Button labels and plain
   labels may baseline differently at body size; the plain rows are the
   alignment reference and they are correct, so any fix must be checked
   against them, not just eyeballed.

### Relevant code

- `src/ui/main_window.cpp` — `metaRow` / `linkRow` lambdas in the
  NowPlaying case (~lines 1706-1747), TRACK INFORMATION assembly
  (~1765-1809); playback-bar artist/album buttons (~2199-2245).
- `lib/ui/controls/button.cpp` — `Button::doLayout` (838-924),
  `Button::doMeasure` (951-955), `applyVisualState` (751+),
  `resolveVisualStateColors` (714-749).
- `lib/render/scene/input_area.cpp` — `InputArea` measures at its assigned
  size (relevant to the collapsed-rows attempt).

### Next steps when revisiting

1. **Reproduce deterministically first.** Fresh binary, runtime toggle
   (click artwork), screenshot within ~1s of the toggle with the app
   window in front, then measure glyph tops/bottoms per row (plain rows
   as reference). Startup-page screenshots are not sufficient evidence —
   they measured aligned even for builds the user saw as broken.
2. **Test the hover hypothesis** (user's suggestion): suppress hover /
   change variant / drop `paddingH` on the link buttons only, re-measure
   on the toggle path.
3. If hover is innocent, instrument or unit-print laid-out label/button
   rects on a freshly built details page vs. after a relayout, to confirm
   or kill the stale-assigned-height theory in `Button::doLayout`.
4. Do not repeat the five attempts above without new evidence — in
   particular, do not rebuild the links on bare `InputArea` without an
   explicit measured height.

### Process traps found during this investigation

- **Stale-instance trap:** rebuilding does not affect an already-running
  `sirinia`. A long-running instance launched before several rebuilds
  kept rendering the old build and made correct fixes look broken.
  Always restart (`pkill -x sirinia` — never `pkill -f`, which can
  match your own shell) and confirm which binary is running before
  trusting any screenshot.
- **Screenshot loop:** the compositor (Noctalia's own) has no
  window-raise IPC, and no `wtype`/`ydotool`/`cage`/`weston` is
  available, so the user must click the app window to the front before
  `grim` captures it. `grim` + PIL crop/measurement worked well once the
  window was front (scale 2, 3200x2000).

## 2. Artist page is laggy for artists with many tracks

- **Status:** Fixed 2026-12-27 on `fix/backlog` (visual check
  pending). The artist page returned to the virtualized grouped
  list (`VirtualListView` + `TrackListAdapter::ArtistGrouped`, the
  same machinery as the Tracks page): only the visible window is
  built/laid out/painted, and artwork arrivals rebind single rows
  via `notifyItemChanged` instead of rebuilding the whole scene
  per cover. Trade-off: the bordered album cards of the manual
  build are gone — album headers are taller bold rows (Play +
  collapse chevron, double-click opens the album) and tracks are
  indented under them. (A first fix attempt kept the cards with
  custom spacer-based windowing; it broke scrolling paints and was
  removed entirely in favor of this proven path.)
- **Area:** Artist detail page (`Page::ArtistDetail` in
  `src/ui/main_window.cpp`); example: **C418** — 54 tracks across
  2 albums in the reporter's library.
- **Severity:** Performance / responsiveness. Opening, scrolling and
  hovering the page feels laggy; small artists (a handful of tracks)
  are fine.

### Symptoms

With a many-track artist (C418: 54 tracks, 2 albums), the artist page
is noticeably laggy to interact with — scrolling and hovering stutter,
worse while artwork is still arriving. The same library in
virtualized pages (Tracks, Queue, Artists list) scrolls smoothly.

### Suspected causes (from code inspection, not yet profiled)

1. **No virtualization on this page.** The artist page switched from
   the virtualized `TrackListAdapter` list to manually built
   `TrackRow`s for *every* track inside a plain `ScrollView`
   (album-card restructure, `0d71530`). All rows are constructed,
   laid out and painted regardless of visibility; other pages pool
   ~a dozen row widgets via `VirtualListView`.
2. **Artwork-arrival full rebuilds.** Since artwork became per-track
   (`f74d0a8`), opening a many-track artist enqueues one artwork
   fetch per track; each arrival matches the ArtistDetail branch in
   the `WorkerUpdate::Kind::Artwork` handler and sets
   `m_rebuildRequested`, i.e. a full `buildScene` per arrived cover —
   dozens of full rebuilds (recreating all rows) in quick succession.
3. **Per-row artwork binding cost.** Every rebuild re-runs
   `artPathForTrack` (map lookup + possible `stat`) and
   `Image::setSourceFile` bind attempts for every row.

### Possible directions (not yet attempted)

- Return the grouped artist list to `VirtualListView` (the
  `ArtistGrouped` adapter mode still exists) while keeping the card
  visuals via row styling — trades the true container for pooled rows.
- Debounce/coalesce artwork-arrival rebuilds on this page (e.g. one
  rebuild per batch/interval instead of per cover), or refresh rows
  in place like the virtual list's `notifyItemChanged`.
- Profile first: measure frame time while scrolling a 50+-track
  artist with artwork already cached vs. cold, to separate cause 1
  from cause 2 before choosing a fix.

### Reproduction

1. Open an artist with many tracks (e.g. C418, 54 tracks).
2. Scroll the page and hover rows while covers load.
3. Compare with the Tracks page scrolled over the same tracks
   (virtualized — smooth).

## 3. Duplicate artist entries for collaborations ("Jay-Z & …")

- **Status:** Fixed on `polishing` (see below); reported 2026-12-20.
- **Area:** Artists tab indexing/search (`summarizeArtists`).

### Symptoms

Searching "jay-z" in the Artists tab returned the plain "Jay-Z" entry
plus two more collaboration-credit entries ("Jay-Z & …" / "Jay-Z feat.
…"). The previously installed build (album-artist-based indexing) had
a single Jay-Z entry; the duplicates were considered incorrect.

### Root cause

The track-credit artist indexing added for the "Crazy For You" case
(`b4a59c9`) summarized artists from raw track credits, so every
distinct collaboration credit string became its own list entry.

### Fix

- The Artists **list** is album-based again (one entry per album
  artist, as before), so collaboration strings don't create entries.
- Artist **collections** (detail page, play-all) still match track
  credits — now via `trackCreditsArtist()`, which splits collaboration
  separators (`&`, `feat.`, `featuring`, `,`) so collab tracks land on
  each credited primary artist's page (e.g. "Crazy For You" still
  appears under Lana Del Rey, and Jay-Z collaborations under Jay-Z).
- Trade-off: an artist who only ever appears as a track credit (never
  as an album artist) has no Artists-list entry of their own.

## 4. Volume icon shows muted while volume is at 100%

- **Status:** Fixed 2026-12-27 on `fix/backlog`. Two compounding
  causes, both confirmed live:
  1. The server stops reporting `volume` in `status` when no
     mixer-capable output is enabled (`mpc status` shows
     `volume: n/a`; e.g. only the httpd stream output on), and
     libmpdclient returns `-1` for "no volume support" — lumped into
     `volume <= 0` → `volume-off`. Fix: `-1` (unknown) renders the
     neutral `volume` glyph (button still disabled — no mixer to
     control); a true `0` still renders `volume-off`.
  2. The loudness mapping was inverted for this Tabler version:
     `volume-3` is speaker+✕ (upstream aliases `volume-x →
     volume-3`), `volume-2` is one arc, and `volume` is two arcs —
     so volume 100 rendered the ✕ glyph (the reported symptom).
     Fix: `0` → `volume-off`, `1–49` → `volume-2`, `50–100` →
     `volume`.
- **Area:** Playback bar volume button glyph (`Application::syncPlaybackBar`,
  `src/ui/main_window.cpp:5930-5935`); volume value originates in
  `MpdClient::fetchPlayback` (`src/mpd/mpd_client.cpp:193`,
  `mpd_status_get_volume`).
- **Severity:** Cosmetic/confusing. The volume is fully up (100%, as
  shown by the popup slider), yet the bar icon renders the
  speaker-with-cross ("muted/off") glyph.

### Symptoms

- Bar volume icon shows `volume-off` despite the volume being at 100%
  in Sirinia (popup slider full).

### Suspects (unproven)

- `mpd_status_get_volume()` returns `-1` when the server reports no
  mixer volume (documented snapshot default is also `-1` =
  "no mixer"). The glyph selection treats every `volume <= 0` as
  muted (`volume-off`), so `-1` (unknown/no-mixer) and a real `0`
  (muted by user) collapse into the same icon — and the button is
  also disabled via `setEnabled(volume >= 0)` at line 5931. If the
  user's server (multiple outputs incl. `pulse` + `httpd`) omits
  `volume` from `status`, the icon reads "muted" while audio plays
  at full level through the output's own mixer.
- Alternatively the snapshot volume lags/stales (e.g. still `-1`/0
  from an earlier disconnected/mock update) while the popup slider
  shows a fresher value — check whether slider and glyph read the
  same field at the same time.

### Next steps when revisiting

1. Log `m_playback.volume` alongside the rendered glyph for one
   `syncPlaybackBar` call to pin which value drives the wrong icon.
2. Give "unknown" (`-1`) its own glyph treatment (e.g. plain
   `volume-2` enabled, or the off glyph only for a true `0`), and
   decide whether the button should stay enabled to *set* a volume
   even when the server reports none.

## 5. Double-click activation is unpredictable — user can't tell what it will do

- **Status:** Open, discoverability pass done 2026-12-27 on
  `fix/backlog` (visual check pending). Full surface audit done
  (table in the fix commit discussion): single=select /
  double=activate everywhere except global-search results
  (single-click activates; those rows already carry tooltips);
  explicit Play/chevron/menu buttons are the single-click
  exceptions. Implemented: hover tooltips on every row/tile slot
  naming the double-click action — adapters set the slot
  `InputArea` tooltip per bind ("Double-click to open the album",
  "Double-click to play from here (replaces the queue)", …);
  in-row buttons keep their own tooltips. Follow-up same day:
  contextual hover icons — a centered `arrow-up-right` glyph on
  the artwork for open-activation surfaces (album/artist tiles and
  rows, artist-page album headers; folder track tiles excluded —
  their Play button covers it), mirroring the track-row play glyph
  with the same priority (animated equalizer > hover/focus glyph;
  replaces frozen equalizer on hover). Playlist/folder *list* rows
  have no artwork, so their lead glyph/icon swaps to the same
  arrow on hover/focus (same footprint, no layout shift). Still open by decision:
  the 400 ms pairing window and the model itself (user chose
  tooltips-first; revisit timing — e.g. 600 ms — only if the slow
  second click still feels broken after trying the tooltips).
- **Area:** All entity activation. The double-click gate lives in
  `Application::activationAllowed()` (400 ms same-entity pairing,
  wired into the album grid, entity grid and track-list adapters in
  `src/ui/adapters.hpp` / `src/app/application.cpp`); outcomes are
  dispatched per adapter mode/page in `src/ui/main_window.cpp`.
- **Severity:** UX — core interaction model. The user reports they
  often don't know what a double-click on an entity will do before
  doing it.

### Symptoms

- Single click only selects/highlights; the activating second click
  within 400 ms then does something **context-dependent**:
  - Album tile/row → opens the album page (does not play).
  - Artist tile/row → opens the artist page.
  - Playlist tile/row → opens the playlist detail.
  - Folder → navigates into it (Miller columns behave differently
    again per column).
  - Track row (any page) → **plays the track in context**, which
    under Sirinia's Play semantics *replaces the whole queue*.
  - Artist-page album headers: the Play button and collapse chevron
    are single-click exceptions inside an otherwise double-click
    surface; tile hover Play buttons are likewise single-click.
- Nothing in the UI announces "double-click to …" — no tooltip,
  cursor, or hover affordance states the pending action, and the
  outcome differs per entity type and page, so it has to be memorized.
- Timing feel: a slower second click (>400 ms) silently does nothing
  (two selects), which reads as broken; a fast accidental
  double-click on a track replaces the queue without warning beyond
  the semantics themselves.
- Keyboard equivalence is equally hidden: Enter on the focused
  entity activates exactly like double-click (`activateIndex(...,
  gated=false)` bypasses the gate), with no visible hint.

### Related prior decisions (context, not to silently undo)

- Activation was deliberately reworked to the Luciole file-view model
  (single=select, double=open/play, Play buttons exempt) after an
  interim click-count setting was implemented and then removed at the
  user's request — "no setting" was the decision at the time. Any fix
  here should revisit discoverability first (affordances/hints/
  consistency), and only reintroduce configurability with the user.
- Play = replace queue with the selected context is a separate,
  deliberate spec decision; the surprise is the *hiddenness* of the
  trigger, not the semantics.

### Next steps when revisiting

1. Audit every activatable surface (grids, lists, Miller, artist
   page headers/rows, detail pages) and tabulate: single-click
   effect, double-click effect, keyboard-Enter effect, and any
   single-click exceptions. Look for inconsistencies beyond the
   intended open-vs-play split.
2. Add discoverability: e.g. hover tooltips naming the action
   ("Double-click to play from here"), a first-run/empty-state hint,
   or a subtle affordance on rows/tiles. Decide whether track rows
   need a stronger confirmation affordance given queue replacement.
3. Re-decide the timing/exemption rules with the user (400 ms window,
   Play-button and header exceptions, any setting) based on the audit
   — the model itself may be fine once it's predictable.

## 6. System icons do not follow the Noctalia color scheme (`FollowsColorScheme` themes)

- **Status:** Fixed 2026-12-27 on `fix/backlog`. The resolver now
  reports `FollowsColorScheme=true` theme roots across the active
  theme chain; `Application::applyIconColorScheme()` pushes the
  current palette via `codecs::setIconColorScheme()` at startup and
  on every palette change, and invalidates already-decoded icon
  textures (`AsyncTextureCache::invalidatePath`) so they re-decode
  with the new stylesheet. Verified by resolver unit invariants
  (roots exist and really declare the flag); visual confirmation
  against Luciole pending.
- **Area:** System icon-theme rendering (folder icons in the Folders
  views). `src/system/icon_resolver.{hpp,cpp}` resolves icon files but
  never applies the palette; the vendored lib already exposes
  `lib/render/codecs/icon_color_scheme.h` (`setIconColorScheme`) —
  Sirinia just never calls it.
- **Severity:** Visual consistency. With themes like Colloid/Papirus
  active, folder icons keep the theme's baked-in colors instead of
  following the Noctalia palette, while Luciole's follow it.

### Symptoms

- Install a `FollowsColorScheme=true` icon theme (e.g. Colloid):
  Sirinia's folder icons stay in the theme's stock colors; Luciole
  recolors the same icons to the active Noctalia palette.
- Switching the Noctalia palette (dark/light, builtin palettes)
  recolors all Sirinia UI but leaves the system icons unchanged.

### Root cause / mechanism

- Such themes ship SVGs with a `<style id="current-color-scheme">`
  block defining semantic colors (`Text`, `Highlight`, …) with
  baked-in defaults, meant to be overridden by the host application
  per the freedesktop icon-theme spec.
- Luciole does this via `IconResolver::colorSchemeThemeRoots()` +
  `WorkspaceApplication::updateIconColorScheme()`, pushing
  `iconColorSchemeStylesheet(palette)` on every palette change.
- Sirinia deliberately skipped this: `src/system/icon_resolver.hpp`
  documents "no … color-scheme following", and
  `NoctaliaPaletteWatcher` only calls `setPalette()` for the UI —
  nothing wires the palette into icon rendering. The lib machinery
  (`codecs::setIconColorScheme(roots, colors)`) already exists.

### Possible fix directions (not yet attempted)

- In Sirinia only (not vendored `lib/`): detect
  `FollowsColorScheme` theme roots in the resolver, subscribe to
  existing palette changes (`NoctaliaPaletteWatcher::setPalette`
  path), call `codecs::setIconColorScheme(...)` with the current
  palette, and force an icon-cache reload so rendered icons pick up
  the new stylesheet. Mind SVG-only applicability (PNG icons in the
  same theme should be left alone) and cache invalidation cost.

### Reproduction

1. Set a `FollowsColorScheme=true` theme (e.g. Colloid) as the
   system icon theme.
2. Open Sirinia's Folders page and compare folder icon colors with
   Luciole's, then switch the Noctalia palette and compare again.

## 7. Track artist hidden behind album artist — unsearchable, wrong in lists

- **Status:** Fixed 2026-12-27 on `fix/backlog` (visual check
  pending). `displayArtist()` now prefers the track artist
  (falling back to album artist), so rows, Tracks columns, the
  playback bar, MPRIS and "Open artist" all show/follow the track
  artist. Album grouping and the Artists list use the new
  `groupingArtist()` (album-artist-preferred), unchanged.
  `trackCreditsArtist()` now matches `artist`/`albumArtist`
  explicitly (it previously relied on `displayArtist()` being
  album-artist-preferred). All track searches (Tracks, Queue find,
  Playlist find, Folder filter, global search) go through
  `trackMatchesQuery()` — title, track artist, album artist and
  album — so both credits find the track. Pinned by unit tests
  (display preference, compilation grouping, search matching).
- **Area:** `Track::displayArtist()` (`src/models/models.hpp:32`) and
  every consumer of it: track rows/subtitles, Tracks details-columns
  Artist cell, playback bar, MPRIS metadata — and all search filters
  (Tracks page, Queue find, Folder filter, global search).
- **Severity:** Correctness/discoverability for compilation and
  various-artist albums. Guest/credited track artists simply do not
  exist in Sirinia's search or row display.

### Symptoms

Example: "Crazy For You" — track artist **Lana Del Rey**, album
artist **Grand Theft Auto VI** (as the track-details page itself
shows in separate Artist / Album Artist rows):

- Tracks page, search `lana del rey` → 4 tracks, "Crazy For You"
  missing, even though she is the track artist.
- Tracks page, search `crazy for you` → the track's Artist column
  reads "Grand Theft Auto VI", not "Lana Del Rey".
- By extension: row subtitles, the playback bar artist label, and
  MPRIS `artist` all show the album artist; the track menu's
  "Open artist" opens the album artist's page.

### Root cause

`displayArtist()` returns `albumArtist` whenever it is non-empty,
falling back to the track `artist` only when album artist is absent.
Search filters match against `displayArtist()` only — the track
`artist` field is never searched (Tracks filter
`application.cpp:2889`, Queue find `:2876`, global search `:3003`,
folder filter `:207`).

Note the deliberate distinction from bug #3: using album artist for
the **Artists list / album grouping key** (`albumKeyForTrack`,
`models.cpp:15`) was an intentional decision. The bug is that the
same album-artist preference leaked into **display and search**,
where the track artist is the meaningful value (and both fields
should be searchable). Artist *collections* already handle track
credits correctly via `trackCreditsArtist()` — search just doesn't
use it.

### Fix directions (not yet attempted)

- Rows/columns/bar/MPRIS: show the track artist (falling back to
  album artist only when track artist is empty) — or show track
  artist when it differs from album artist. Keep album-artist
  grouping untouched.
- Search: match against **both** `artist` and `albumArtist` (and
  ideally the split credits via `trackCreditsArtist()`), in Tracks,
  Queue find, Folder filter and global search alike.
- "Open artist" menu/bar actions: follow the track artist when one
  exists, since that's who the user clicked on.

## 8. Cannot paste from the clipboard into search inputs

- **Status:** Fixed 2026-12-27 on `fix/backlog` (visual check
  pending).
- **Area:** Text fields (`lib/ui/controls/input.cpp` paste handling);
  reported for search inputs.
- **Severity:** Input — Ctrl+V (and Shift+Insert) did nothing in any
  text field.

### Root cause

The lib's `Input` implements paste/copy/cut shortcuts, but only
when the application registers a `TextClipboard` provider via
`Input::setTextClipboard()` — Sirinia never did, so the clipboard
pointer stayed null and the paste branch was skipped entirely.

### Fix

New `src/system/wayland_clipboard.{hpp,cpp}`: a `TextClipboard`
provider with two transports. **ext-data-control is preferred**
when advertised — verified on this compositor (KWin-family) that
core `wl_data_device` never delivers selection events there, while
`ext_data_control` works; core remains the fallback. Reads are
asynchronous (`offer.receive()` into a pipe drained from the
existing poll loop, completing the lib's paste callback on the UI
thread; text cached per offer). Writes become the selection owner
(ext needs no input serial; core uses
`WaylandConnection::lastInputSerial()`). This also enables Ctrl+C /
Ctrl+X in fields and copy from selectable labels.

Two protocol details mattered (both verified live with a gated
harness, `tests/test_clipboard.cpp`):
- Offers arrive as `data_offer` → mime `offer` events → `selection`.
  Destroying the offer in the `data_offer` handler (an early
  version did, treating it as drag-and-drop) dead-ends the proxy so
  libwayland drops the `selection` event — offers must be adopted
  as *pending* and promoted on `selection`. Primary-selection
  offers also arrive via `data_offer`; dropping them must clear
  the pending slot (stale pointer crashed on the next offer).
- Drag-and-drop is not supported (offers destroyed at `enter`);
  Wayland primary selection paste is not implemented — the lib has
  no handling for it.
