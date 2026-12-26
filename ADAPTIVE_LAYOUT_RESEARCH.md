# Adaptive / compact layout research for Sirinia

Date: 2026-12-27. Research only — no code changed. All widths are **logical
px** unless stated (the app deals in logical units throughout; there is no
DPI scaling factor in the layout code).

Evidence tags used below:

- **[verified]** — read in the cited source (Sirinia code in this repo, or the
  external project's source/docs, fetched for this research).
- **[inferred]** — deduced from the cited code, not stated verbatim.
- **[secondary]** — from a third-party write-up/search snippet, not the
  primary source. Where evidence is thin it says so.

---

## 1. Sirinia today: layout audit

### 1.1 Window, frame loop, and why width changes don't re-layout the tree

- Initial size 1200×800, declared minimum **720×500**
  (`src/app/application.cpp:881-888`, `ToplevelSurfaceConfig`).
- `Application::prepareFrame` (`application.cpp:1077-1120`): on a size change
  it only re-`layout()`s the **existing** scene (`setSize` on root/main
  column + `layout()`). It does **not** call `buildScene`. Therefore any
  width branch inside `buildScene(width, height)` takes effect only on the
  next rebuild (page switch, library update, explicit `requestRebuild`).
  Right now there is exactly one such branch in the whole app: NowPlaying
  `wide = w >= 760` (`src/ui/main_window.cpp:4328`) [verified by grep].
- The playback bar is built **once per process** and detached/re-attached
  across rebuilds (`main_window.cpp:2938-2944`, `4525-4528`; only ever
  assigned at first build and on detach). So the bar's structure is frozen
  at whatever width the window had at first build (normally the initial
  1200, or the scratchpad size if launched there); resizing only re-runs
  Flex on that frozen tree. [verified]
- Flex overflow behaviour (`lib/ui/controls/flex.cpp:561-576,697-775`):
  non-growing children are measured at natural size; growing children share
  `max(0, remaining)`. Arrangement then advances a cursor by measured sizes
  with **no clamping to the container and no clipping**. If the natural
  sizes don't fit, children are simply placed past the container's right
  edge — off-canvas, clipped only by the window. This is the mechanical
  cause of every "goes off-canvas" symptom below. (Flex also has an unused
  `setWrap`, `flex.h:45`, which no app code enables.) [verified]
- Labels with `maxLines = 1` truncate when given a smaller exact width
  [inferred from measure-under-constraint behaviour]; controls with
  `minWidth` do not shrink below it.

### 1.2 Sidebar rail

`main_window.cpp:3108-3156`, `application.cpp:261-272,1671-1690`:

- Single icon-only rail, `minWidth 48`, `maxWidth 160`, `width =
  m_sidebarWidth` (persisted `sidebarWidth` setting; clamped 48–160 on
  load and while dragging; default 48). There is no "hidden" state.
- Buttons are glyph-only (`minWidth/minHeight 36`, rail padding 8, gap 10);
  no text label ever appears, even at 160px — a widened rail is icons
  centred in empty space. Plus a logo glyph on top and a reconnect button
  at the bottom. 5 destinations can be hidden via Settings
  (`sidebar.hidden`); Settings itself always stays.
- Drag handle: 10px-wide `InputArea` at the rail's right edge
  (`syncSidebarHandle`, `application.cpp:1705-1710`), col-resize cursor.
- The rail consumes width from the **body** (content column, padding 20,
  gap 16 — `main_window.cpp:3160-3165`) but not from the playback bar,
  which spans the full window width below the body. So a persisted 160px
  rail makes every header/grid/tracks problem below worse, while the bar
  problem is independent of it. [verified]

### 1.3 Playback bar (the reported breakage)

Built at `main_window.cpp:4528-4828`. Fixed structure, height 88, padding
16H/12V, gap 16 between three `flexGrow = 1` zones:

| Zone | Contents | Natural minimum |
|---|---|---|
| Left | Artwork button 56×56 fixed + gap 12 + info column (`maxWidth 300`, flexGrow 1): title label + artist/album text-buttons row | 68 + text-row natural width (artist + album buttons have no flex/max → they can push past the zone) |
| Center | `maxWidth 560` column: transport row (prev 40 + play/pause 44 + next 40, gap 8 = **140**) over progress row (time 36 + gap 10 + slider flex + gap 10 + duration 36) | 140 for transport; slider gets whatever remains |
| Right | repeat, shuffle, consume, volume, outputs, queue — 6 × `minWidth 36`, gap 8 | **256** |

Because all three zones have equal flexGrow, the bar divides its inner
width (≈ W−64 after padding+gaps) into thirds. The right zone needs 256px,
i.e. it only fits when W ≥ ~832. Computed overflow (verified arithmetic
from the constants above):

| Window W | Zone share | Right-zone overflow |
|---|---|---|
| 1000 | 312 | 0 |
| 900 | 279 | 0 |
| 800 | 245 | ~11px (queue button half-clipped) |
| 720 (current min) | 219 | ~37px (queue button fully off-canvas) |
| 640 | 192 | 64px (queue + outputs gone) |
| 480 | 139 | 117px |

This matches the report exactly: at the ~800px scratchpad the rightmost
button(s) go off-canvas, and it gets worse as the window is narrowed. The
center zone's slider is squeezed to ~150px at 800 / ~127px at 720, and the
left zone truncates title/artist aggressively. Nothing in the bar hides,
wraps, or moves as width decreases. [verified constants; overflow inferred
from Flex semantics in §1.1]

Volume (hover popup, ~130px wide) and outputs (popup **300px fixed**,
`main_window.cpp:6008-6021`) are positioned with x clamped to the scene,
so the popups themselves fit down to ~308px window width. [verified]

### 1.4 Page headers

`pageHeader()` (`main_window.cpp:2786-2813`) is a row: title/subtitle
column (`flexGrow 1`, so it truncates first) + caller-added controls,
gap 12. Every page reuses the same contextual search row (`searchRow`,
`main_window.cpp:3419-3471`):

- The row is **fixed width 300** (`width = 300.0F`). Collapsed, it shows
  only a 36px search icon but still reserves the full 300px (an invisible
  flex spacer holds the icon right). Expanded, it contains the input
  (flex) + a result-count label with `minWidth 90`. [verified]
- View switch: segmented control, glyph-only compact segments
  (`makeViewSwitch`, `main_window.cpp:3194-3211`); ~35px/segment [inferred
  from glyph size + compact padding in `lib/ui/controls/segmented.cpp:228-237`].
- Sort: 36px ghost icon button. Extra per page: Albums gets a text
  "Clear filter" button when an artist filter is active; Tracks and
  Folders get a text "Play" button; Playlists/PlaylistDetail get a 36px
  ⋯ menu; Queue gets jump-to-current (36) + text "Save as playlist…"
  (~140px) + text "Clear" (grows to "Click again to clear" when armed);
  Folders additionally has an "Up" text button and a 3-segment switch;
  PlaylistDetail has back + Play + ⋯.

Fixed (non-shrinking) header cost, collapsed search, by page [verified
constants; segment width inferred]:

| Page | Fixed controls | ≈ total before title can breathe |
|---|---|---|
| Albums/Artists | search 300 + switch ~70 + sort 36 + gaps 36 | ~440 |
| Playlists | + ⋯ 36 | ~480 |
| Tracks | search 300 + sort 36 + Play ~70 + gaps | ~450 |
| Folders | Up ~55 + search 300 + switch ~105 + sort 36 + Play ~70 + gaps | ~630 |
| Queue | search 300 + jump 36 + Save ~140 + Clear ~70-170 + gaps | ~600-700 |
| PlaylistDetail | back 36 + search 300 + Play ~70 + ⋯ 36 + gaps | ~490 |

Content width available = W − sidebar − 41 (padding + separator). At the
720 minimum with the default 48px rail that's 631px: Albums fits (title
squeezed to ~190px), Folders and Queue overflow their right-hand buttons
off the content area. With a persisted 160px rail (content 519px) even
Albums/Artists headers break. [inferred from constants + Flex semantics]

### 1.5 Grids (Albums/Artists/Playlists/Folders)

- Zoom ladder (`application.cpp:149-153`, persisted `view.gridZoom`
  0–6, step 2 default): tile widths {110, 130, **150**, 180, 210, 250, 300};
  Ctrl `+`/`-`/`0` steps/resets (`application.cpp:4043-4055`).
- `minCellWidth = gridCellWidth()`, cell height = that + 64 (tile text
  overhead), gaps 14 (`main_window.cpp:3182-3189`, `3506-3516`).
- Column count (`lib/ui/controls/virtual_grid_view.cpp:374-395`):
  `max(1, floor((avail+14)/(minCell+14)))`, then cells stretch to fill the
  width. So the grid **never overflows horizontally**: at default zoom the
  content area gets 4 columns at 800px window / 3 at 720 / 2 at ~430 /
  1 below. Cells only get *tiny* if the user's zoom step is large (at
  step 300px, a 500px content area is 1 giant column) or the width drops
  below 2×minCell. Tile internals: art = cellW−16 wide, cellH−64 tall,
  title/subtitle `maxWidth = artWidth` (truncate) (`main_window.cpp:284-309`).
  [verified]

### 1.6 Tracks details columns

`defaultTrackColumns()` (`src/models/models.cpp:58-60`): Title flex,
Artist 190, Album 190, Year 56, Genre 130, Duration 84 — fixed sum **650**
+ 5×12 gaps. Widths/order persist (`columns.tracks`,
`application.cpp:716-739,2412-2420`) and are user-resizable by dragging
header cells, so a user may already have wider columns than defaults.

Header math (`main_window.cpp:3228-3316`): `columnsWidth = max(200,
w − sidebarWidth − 200)`; flex (title) cell =
`max(90, (columnsWidth − fixedSum − gaps)/flexCount)`; fixed cells are
pinned `minWidth = maxWidth = def.width`. Row cells mirror this
(`bindColumns`, `main_window.cpp:1266-1274`, title flex min 80).

Consequence: the details header/rows need ~**900px of content width**
(650 fixed + 60 gaps + 90 title + 36 leading + 32 trailing + padding) to
fit at all, i.e. they overflow from roughly W≈1020 (48px rail) / W≈1130
(160px rail) downward, pushing Genre/Duration off the right edge —
well above the current 720 minimum and above the user's 800px scratchpad.
At 800px the overflow is ~180px (48 rail) to ~290px (160 rail). [inferred
from pinned widths + Flex semantics]

### 1.7 Other pages

- **Miller (Folders columns)**: one flexGrow column per path level, up to
  6, no minimum width (`main_window.cpp:3320-3385`) — columns squeeze to
  unreadable widths rather than overflow.
- **AlbumDetail hero**: fixed 148×148 art + 20 gap + info column
  (`main_window.cpp:3534-3608`); info (22px title, meta, Play button)
  truncates below ~250px content.
- **ArtistDetail**: manual rows sized by `max(200, w − sidebar − 40)`
  (`main_window.cpp:3843`) — fits by truncating rows.
- **NowPlaying**: the one existing breakpoint, `w >= 760` row vs column
  (`4328`); art = min(0.38w or 0.55w, 0.62h, 520); meta rows have a fixed
  190px name cell + 20 gap (`4362-4403`); info `minWidth 280`. Below
  ~420px the name cell eats half the width.
- **Track rows** (`TrackRow`, `main_window.cpp:911-1558`): 36px art, index
  min 32, title/subtitle column flex, duration min 44, optional 32px
  play/menu/delete buttons, 28px queue drag grip. Rows truncate gracefully
  — they are the most width-tolerant surface in the app. [verified]

### 1.8 Dialogs and popups (clamps)

| Surface | Width rule | Breaks at |
|---|---|---|
| Settings | panel `min(940, max(320, w−80))`, height `min(660, max(320, h−80))` (`4897-4898`); nav column **192 fixed** (`4986`); body width `max(320, panel−229)` (`5024`); each settings row has a fixed 180px end-control block (`5132-5134`) | Body needs panel ≥ ~549 (i.e. W ≳ 630); below that nav+body overflow the panel's right edge. At exactly the current 720 minimum it fits (panel 640, body 411, title column ~220px). |
| Setup (first-run / connection) | panel `min(540, max(320, w−80))` (`5360`); port input fixed 150, password `max(120, inner−162)` (`5492,5505`) | Fits down to W≈400; the 320 floor only bites below that. Best-clamped dialog in the app. |
| Name prompt / confirms | panel `min(440, max(320, w−80))` (`5581`) | Fits to W≈400. |
| Global search (Ctrl+K) | panel **640 fixed, no clamp** (`4853`), results 420 high | Overflows (centred, clipped both sides) below W≈672 — i.e. immediately if the minimum is lowered. Currently hidden by the 720 minimum. |
| Outputs popup | 300 fixed, x clamped (`6014,6114-6115`) | W < ~308 |
| Entity menus | 240 fixed, x clamped (`application.cpp:1519,1557`) | W < ~248 |
| Volume popup / tooltip | ~130 / max 340, x clamped (`5881,5789,5844`) | W < ~140 / ~348 |

### 1.9 What breaks first, as width decreases (default settings)

1. **~1130–1020px**: Tracks details columns (Genre, then Duration) slide
   off the right edge. (Earlier if the user widened columns.)
2. **~880px**: playback bar right zone starts clipping the Queue button;
   outputs follows. Worse every pixel below.
3. **~800px (user's scratchpad)**: bar right side off-canvas as reported;
   Tracks details badly overflowed; Queue/Folders headers lose their
   right buttons if the rail is wide.
4. **720px (declared minimum)**: bar loses ~37px on the right; Folders and
   Queue headers overflow; Albums header title nearly gone; Settings
   dialog exactly at its fit limit; global search fits only because of
   the minimum.
5. **Below 720** (compositor-enforced tiles can do this despite the
   declared minimum): global-search panel clips, Settings dialog body
   slides out of the panel, Miller columns become unreadable, grids drop
   to 2 then 1 huge columns at high zoom steps.

Root causes, in one line each: (a) equal-third flex zones vs a 256px-fixed
right cluster; (b) fixed-width header furniture (300px search row even
when collapsed, text buttons) with no drop order; (c) pinned tracks-column
widths with no progressive hiding; (d) no width-tier concept anywhere —
one rebuild-time `w >= 760` branch, and a bar that is never rebuilt.

---

## 2. How other players handle narrow windows

### 2.1 GNOME patterns (libadwaita + HIG) [verified]

Primary sources: libadwaita's adaptive-layouts doc
(https://github.com/GNOME/libadwaita/blob/main/doc/adaptive-layouts.md) and
the HIG adaptiveness page
(https://developer.gnome.org/hig/guidelines/adaptive.html).

- **Breakpoints, not squeezing.** `AdwBreakpoint` conditions like
  `max-width: 400sp`, `max-width: 500sp`, `max-width: 550sp`,
  `max-width: 860sp` toggle properties (collapse a split view, reveal a
  bottom bar, hide a button). The doc stresses that with breakpoints the
  window has *no* automatic minimum — the app must declare its own
  smallest supported size (`width-request`/`height-request`).
- **Split views collapse to one pane.** `AdwNavigationSplitView` /
  `AdwOverlaySplitView` + breakpoint at **400sp**: sidebar becomes a
  navigable page-stack root (with a back button) or an overlay you open
  from a button that only appears when collapsed. Triple-pane examples
  collapse the outer pane at 860sp, then the inner at 500sp.
- **View switcher moves to the bottom** at **550sp** (`AdwViewSwitcherBar`
  revealed, header switcher hidden) — the canonical "navigation becomes a
  bottom strip" pattern.
- **Dialogs become bottom sheets** when narrow (`AdwDialog`), instead of
  staying floating panels.
- HIG guidance: design from the smallest size up; prefer list patterns
  (they scale to any width); subdividing into many small panes is hard to
  make adaptive; breakpoints should move controls to toolbars shown only
  when narrow; resizing should be smooth, controls shouldn't jump/vanish
  mid-drag (i.e. avoid rebuilding on every pixel); smallest recommended
  desktop size 1024×600, phone-appropriate apps should reach 360×294.
- HIG grid views: a list alternative should be offered for the same
  collection; grids should get a max width so rows don't stretch forever.
  List/column views should have explicit min/max widths. (No px numbers
  given.)

### 2.2 Amberol (GNOME, Rust/GTK4/libadwaita) [verified source]

Source: https://gitlab.gnome.org/World/amberol — `src/gtk/window.blp`,
`playback-control.blp`, `src/cover_picture.rs`.

- Window: `width-request 360`, `height-request 660`, default 800×~660.
- One breakpoint: **`max-width: 560sp` → playlist split view collapses**
  (`AdwOverlaySplitView` collapsed = sidebar-as-overlay; the queue button
  in the playback control opens it). Above 560sp the playlist is a
  side pane (max 330, fraction 0.4); below, only the player column shows.
- The player column is deliberately tiny and fixed: cover 192px (48px
  small variant in the queue), waveform + transport cluster
  `width-request 256`, centered; below it a single row: queue toggle +
  shuffle (left), repeat + menu (right). Long titles ellipsize.
- There is **no mini mode and no multi-tier scheme**: one collapse point,
  content is one centred column, so below 360px there is simply nothing
  left to squeeze. Its adaptive trick is having almost no chrome: header
  bar has no title widget at all.

### 2.3 Lollypop (GNOME, Python/GTK3/libhandy) [verified source]

Source: https://gitlab.gnome.org/World/lollypop — `lollypop/window.py`,
`container.py`, `toolbar.py`, `miniplayer.py`, `define.py`,
`application_actions.py`. (Legacy GTK3 codebase; patterns still current.)

- Window minimum **300×300** (`set_size_request(ArtSize.MINIPLAYER, …)`,
  `window.py:45`); toolbar minimum width 360 (`Size.PHONE`, `toolbar.py`).
  Named sizes: MINI 250, PHONE 360, SMALL 500, MEDIUM 720, NORMAL 850,
  BIG 1000 (`define.py`, class `Size`).
- Content is a nested **`Handy.Leaflet`** (the pre-libadwaita ancestor of
  the split-view pattern): when the children don't fit, the leaflet
  *folds* to one pane at a time (sidebar ↔ content with back navigation).
  The fold threshold is the widget's own preferred-width logic, not an
  explicit px constant in app code [inferred].
- On fold (`toolbar.hide_info_and_buttons(True)`): header-bar playback
  buttons, title, and info children are hidden; the window instead shows
  its **MiniPlayer bar**: small artwork button + ellipsized track label +
  big transport buttons, with progress.
- **Explicit mini mode** (action `app.miniplayer`, Shift+Alt+M): the same
  MiniPlayer *reveals* — square artwork (min(400, width/2)), progress,
  label — while toolbar and container hide, i.e. the window becomes only
  the mini player; the window resizes to its preferred size (saved
  normal size/maximized state restored on exit). So Lollypop has both:
  automatic slimming on fold, and a user-toggled full mini.
- Header title/info widths are computed from allocation: leftover =
  width − playback − end clusters; title gets leftover/3 (or /2.5 above
  1000px), info gets the rest split. Progressive shrinking by formula,
  not breakpoints, in the header itself. [verified]

### 2.4 Tauon Music Box (Python/SDL) [verified source + docs]

Docs: https://tauonmusicbox.rocks/manual/mini-mode and /manual/layouts.
Source: https://github.com/Taiko2k/TauonMusicBox,
`src/tauon/t_modules/t_main.py` (line numbers current HEAD).

Tauon is the most elaborate case: automatic compaction tiers **and** an
explicit mini mode. All thresholds below are `× gui.scale` (UI scale;
logical px at scale 1):

- **Main window minimum 560×330** (`update_window_minimum_size`,
  `t_main.py:18441-18455`). In mini mode the minimum drops to 100×80.
- **< 900**: left side panel auto-shrinks 220→180; **< 700**: →150; with
  the compact artist-list style → **75** and `compact_artist_list`
  (`18529-18556`). Side panels shrink in steps, never vanish.
- **< 750** in album mode: tracklist hidden entirely (`18657-18659`).
- **< 650**: bottom panel goes compact — play and pause are merged into
  one context button (only the relevant glyph shows, offsets shift;
  `42474ff`).
- **< 630**: `compact_bar` — volume meter shifts left 90px to make room,
  shuffle-lock and left window-control buttons are not drawn
  (`18954-18956`, `40997`, `41037`, `42943`).
- **< 600** (with art-in-top-panel): top bar switches to a tall
  100px art-header mode (`top_bar_mode2`, `18639-18651`); visualisers are
  disabled in compact/mini modes.
- Playlist tabs that don't fit collapse into a **17px overflow icon**
  opening an overflow menu (`41320-41375`) — progressive disclosure for
  the tab strip, analogous to Sirinia's page headers.
- Showcase art panel: if `w < h*1.9` it centres the art and drops the
  title/artist/album/date text (`53883-53951`).
- **Mini mode is explicit, not width-triggered**: F8, playback menu, or
  right-click on the bottom panel; styles Tab (330×80 slim bar: cover,
  title, progress), Mini (330×330 art only), Square/Square Large
  (350×429 / 430×430), Slate (350×545, art+text+skip+seek), Signal
  (640×460 spectrum). Entering saves size/position, drops window
  decorations, optionally always-on-top; F8 or double-clicking the title
  area exits and restores. [verified docs + `17857-17893`]
- Layouts themselves are user-switchable building-block arrangements
  (Tracks+Art, Tracks+Gallery (Compact), custom…), so "compaction" is
  partly delegated to layout choice rather than pure width logic. [verified docs]

### 2.5 Elisa (KDE Kirigami/QML) [verified source]

Source: https://github.com/KDE/elisa — `src/qml/ElisaMainWindow.qml`,
`ContentView.qml`, `ViewSelector.qml`, `Theme.qml`, `DataGridView.qml`,
`HeaderBar.qml`, `mobile/MobileMinimizedPlayerControl.qml`.

- Root is `Kirigami.ApplicationWindow` with a **SplitView** body:
  desktop sidebar (ViewSelector), content, optional playlist pane.
  Window minimum **34 grid units** desktop / 17 mobile (`gridUnit` is
  font-derived, ≈18px at default Breeze metrics [inferred] → ≈610px /
  ≈305px). Default size 50×36 gu.
- One named width threshold: `isWideScreen = width >= 44 gu`
  (≈790px [inferred conversion]) (`ElisaMainWindow.qml:257`,
  `Theme.viewSelectorSmallSizeThreshold`). Below it the playlist pane
  state can't activate — the right playlist sidebar only exists when
  wide *and* toggled (`ContentView.qml:281-303`).
- Sidebar (desktop) is resizable between an **icons-only minimum**
  (icon + padding; section headers fade out, labels clip) and a wide
  12gu preferred width (`ViewSelector.qml:22-34`, `ContentView.qml:151-169`).
  On mobile (`Kirigami.Settings.isMobile`, a platform switch rather than
  pure width) the sidebar becomes a `Kirigami.GlobalDrawer` (overlay).
- Playback lives in a collapsible header panel (drag handle; can shrink
  to a mini strip) on desktop. Volume slider is fixed 5gu; shuffle/repeat
  are menu buttons. On mobile the minimized footer below the threshold
  becomes a **thin progress bar on top**, hides transport buttons
  (`visible: isWidescreen`), and title/artist blocks cap at 16gu wide
  with right-elision (`MobileMinimizedPlayerControl.qml:79-211`).
- Grids: `columns = max(floor(width / 9gu), 2)` — a hard **2-column
  floor**; cells shrink rather than dropping to 1 column
  (`DataGridView.qml:169-185`). Content area minimum is
  `2 × gridDelegateSize + scrollbar` (`Theme.qml:40`).

### 2.6 Strawberry (Qt) — thin evidence, mostly manual [verified-ish]

Sources: https://github.com/strawberrymusicplayer/strawberry —
`src/core/mainwindow.cpp`, `src/widgets/fancytabbar.cpp`,
`src/constants/mainwindowsettings.h`.

- **No automatic width breakpoints were found** in the main window code
  (searched the relevant files; the layout is Qt splitter/layout driven,
  so at small widths widgets squeeze per Qt's size policies rather than
  through named tiers). No explicit window minimum size is set.
- The sidebar is a **user toggle** (Ctrl+B, persisted `show_sidebar`,
  default on) with four manually chosen tab modes: LargeSidebar
  (icon+text, tab min-width 70px), IconsSidebar, SmallSidebar (rotated
  text), and hidden (`fancytabbar.cpp:43-111`). Switching is the user's
  job — the app provides the small modes but doesn't auto-select them.

### 2.7 Cantata (Qt, MPD client) [verified source]

Source: https://github.com/CDrummond/cantata — `gui/mainwindow.cpp`
(`controlView`, `expandOrCollapse`), `gui/settings.cpp`,
`support/fancytabwidget.cpp`.

Cantata is the closest precedent for Sirinia (same problem, Qt widgets):

- Window minimum **400×480** (DPI-scaled) (`mainwindow.cpp:187-188`).
- **Responsive sidebar (default on)**, one threshold at **450px**:
  at ≤450 the sidebar style switches to Small + Top + IconOnly and the
  PlayQueue/Context pages are hidden; above 450 the user's style/pages
  are restored (`controlView`, `mainwindow.cpp:2869-2905`;
  `Settings::responsiveSidebar` default true, `settings.cpp:706-708`).
- Toolbar cover/stop tiers: **>550px** show stop button + cover;
  **450–550px** hide stop, keep cover; **<450px** hide both
  (`mainwindow.cpp:2843-2868`).
- **Anti-thrash hysteresis**: `controlView` re-evaluates only when the
  width changed by >20px since last time (`mainwindow.cpp:2839`).
- Play-queue header buttons hide when the queue pane is ≤320px wide
  (`controlPlayQueueButtons`).
- **Collapsed interface** (manual toggle, cover-widget click): hides the
  whole content stack, fixes the window height to toolbar+menubar, and
  remembers separate collapsed/expanded sizes (`expandOrCollapse`,
  `mainwindow.cpp:2921ff`). This is Cantata's "mini mode": not automatic
  by width, but a one-click slim window that keeps transport.
- Sidebar style/position (Large/Small/IconOnly, side/top/bottom) and
  splitter auto-hide for the queue pane are user settings otherwise.

### 2.8 Rhythmbox (GNOME) [verified history; current behaviour thin]

- Rhythmbox **removed its small-display mode in 2012**: commit
  "new more compact header layout" (28 Mar 2012) deleted the
  `small-display`/`small-width` (default 600) settings with the note
  *"Small display mode is also gone. It needs to be reimplemented as a
  separate window."* (https://mail.gnome.org/archives/commits-list/2012-March/msg12796.html).
  The same commit made the header one line (art, title, time, slider,
  volume) with the slider capped at 1/3 width, min 150.
- Since then, small-window behaviour exists only as **third-party
  plugins**: `smallwindow` (separate mini window keeping cover, seek,
  shuffle/repeat, fwd/back — https://github.com/fossfreedom/smallwindow)
  and `alternative-toolbar` (manually toggled compact/client-side-decorated
  toolbar, hideable play-controls/source toolbars —
  https://github.com/fossfreedom/alternative-toolbar). Neither is
  width-automatic [verified READMEs].
- I found no documented width breakpoints in current Rhythmbox core;
  treat its header at small widths as squeeze-until-minimum (GTK packing)
  rather than tiers. Evidence here is genuinely thin — no px thresholds
  could be verified from core source in this pass.

### 2.9 Spotify desktop Miniplayer [secondary]

Sources: Engadget launch coverage
(https://www.engadget.com/spotify-finally-launches-miniplayer-for-desktop-users-171507109.html)
and Spotify's community announcement (search-snippet level; direct fetch
failed, so control list is [secondary]).

- Explicit toggle (button at the far right of the main playback bar);
  a separate **resizable floating window**, not a width breakpoint of
  the main window and not automatic.
- Reshapable between a square (video) and a thin bar. The bar keeps:
  artwork, track info, play/pause, skip next/prev. Larger shapes add
  shuffle/repeat, volume, add-to-library, and picking tracks/playlists.
  Dropped vs main window: navigation, browsing, search, queue editing.
- No official px sizes are published [thin evidence].

### 2.10 Apple Music MiniPlayer (macOS) [verified docs]

Source: Apple Support, "Use Music MiniPlayer on Mac"
(https://support.apple.com/guide/music/use-music-miniplayer-mus71d7dcfce/mac).

- Explicit window switch (Window ▸ Switch to MiniPlayer; needs a playing
  song), resizable by dragging edges; optional keep-on-top. Not
  width-automatic, and no px sizes are documented [thin on numbers].
- Keeps: artwork, hover-revealed transport, seek slider under the art,
  volume, lyrics button, Playing Next (queue) popover, search. Two-step
  shrink: "Hide Large Artwork" drops to a small-artwork strip (controls
  on hover), avoiding wasted square pixels when the user only wants
  controls.

---

## 3. Cross-cutting principles (distilled)

1. **Tiers with named thresholds, not continuous squeezing.** Every
   system that handles this well switches structure at 1–4 widths
   (Amberol 560; Lollypop fold + 360/500/720/1000 size classes; Tauon
   600/630/650/700/750/900; Cantata 450/550; Elisa 44gu; libadwaita
   examples 400/500/550/860). Between tiers, Flex/grid stretching is fine.
2. **Transport + seek are the last things standing.** In every mini form
   (Tauon Tab/Slate, Lollypop folded bar, Cantata collapsed, Elisa
   minimized footer, Spotify bar, Apple strip): artwork (small),
   title/artist (ellipsized), prev/play/next, seek. Volume usually
   survives as one icon (popup slider); shuffle/repeat survive in the
   roomier minis, move to overflow in the smallest. Queue access survives
   as a popover/page switch, not as dedicated chrome.
3. **Merge toggle pairs instead of shrinking both** (Tauon's play/pause
   merge <650 is the cleanest example), and **move seek to a full-width
   row** rather than letting it be the squeeze victim in a 3-zone bar
   (Elisa mobile puts progress on top as a thin bar; Lollypop's mini
   progress is full-width).
4. **Sidebars degrade in steps**: wide (labels) → icon rail (Elisa
   minimum, Sirinia today) → top strip (Cantata ≤450 Small|Top|IconOnly;
   libadwaita view-switcher-to-bottom at 550) → overlay/hidden with an
   affordance button (libadwaita collapsed split views; Strawberry's
   toggle; Lollypop leaflet fold). The affordance must get *more*
   visible as the sidebar hides (hamburger appears only when collapsed).
5. **Secondary bar buttons move to an overflow (⋯) menu** before they
   are allowed to clip; the menu that replaces them is already a
   first-class widget in Sirinia (`showEntityMenu`). Tauon's tab overflow
   icon is the same idea for headers.
6. **Grids get a column floor and a tile-size floor; below that, list.**
   Elisa hard-floors 2 columns; HIG recommends offering the list view as
   the same content's narrow form. Sirinia's grid already stretches cells
   instead of overflowing — the fix needed is forcing list when tiles
   would be 1-across or absurdly wide, per the user's stated preference.
7. **Column views drop columns by priority, keeping the flex column.**
   (No player above documents exact column-drop px for a details view —
   **this specific evidence is thin**; the drop order below is our
   synthesis from Sirinia's column widths, following the general
   "hide secondary metadata first" pattern. GTK column views in the wild
   generally hide-to-menu rather than squeeze.)
8. **Hysteresis / rebuild-on-tier-change only.** Cantata re-evaluates
   after >20px change; libadwaita breakpoints fire on crossing. Rebuilding
   a scene per-pixel during a drag is both expensive and visually jumpy.
9. **Mini mode: explicit toggle is the industry norm; automatic-by-width
   is the exception.** Tauon (F8), Lollypop (action, but also auto-slim
   bar on fold), Cantata (collapsed toggle), Spotify, Apple — all user
   invoked, all restore the previous size/position. Pure width-automatic
   *content replacement* (not just chrome compaction) was not found in
   any player researched; automatic behaviour is always chrome-level
   (sidebar folds, buttons hide), while the "player-only" surface is a
   mode the user enters. (Lollypop's folded state is the closest hybrid.)

---

## 4. Recommendation for Sirinia

### 4.1 Proposed tiers (window logical width)

Four tiers. Tier changes (with hysteresis, §4.4) are the only moments the
scene/bar rebuild; inside a tier, Flex/grid stretching handles the rest.

| Tier | Width | Spirit |
|---|---|---|
| **Wide** | ≥ 1024 | Today's layout, minus defects (tracks columns already fit) |
| **Compact** | 768–1023 | Two-row bar, trimmed headers, genre column dropped |
| **Narrow** | 520–767 | Rail → overlay, overflow menu in bar, details view → plain rows, no grid theatre |
| **Mini** | < 520 | Player-only surface (see §4.3 for automatic-vs-toggle) |

Recommended new declared minimum **360×420** (Amberol width-request 360,
Cantata min 400, Lollypop min 300 — 360 keeps every dialog fixable with
32px margins). If the user rejects a sub-520 tier (§5), the floor could
instead be 520×500 and the Mini tier becomes an explicit toggle only.

### 4.2 Per-tier spec

**Window minimum:** 360×420 (from 720×500). Height 420: two-row bar
(~124px) + content; mini tier shrinks art to fit height.

**Sidebar rail**

- Wide: as today (persisted 48–160 honored).
- Compact: effective width clamped to **48** (rail is icon-only; wider is
  pure waste — §1.2). Persisted value untouched, re-applies when widened.
- Narrow/Mini: rail hidden (`visible` + `participatesInLayout` false);
  a hamburger button appears at the left of every page header and opens
  the rail as a floating overlay panel (240px entity-menu-style popup
  anchored top-left, containing the same nav buttons with labels).
  Selecting a destination closes it. This mirrors libadwaita's
  collapsed-overlay pattern and Cantata's ≤450 top/icon collapse, in
  Sirinia's popup idiom.
- Alternative considered: top icon strip (Cantata-style). Rejected as
  default because it permanently costs ~44px height in *every* narrow
  window; overlay costs height only while open. (User decision, §5.)

**Playback bar** — the core fix. Two-row layout from Compact down:

- **Wide (≥1024):** current three-zone bar (right zone fits: share ≥320
  > 256). Fix only the left zone: give artist/album row
  `flexGrow`/truncation so long names ellipsize instead of pushing out.
- **Compact (768–1023):** row 1 = [art 40px + title/artist (album button
  hidden, artist only, truncated)] · [prev/play/next, unchanged 140px] ·
  [shuffle, repeat, volume, queue] (4×36+gaps = 168). Row 2 = full-width
  seek: elapsed + slider + duration across the whole window. A ⋯
  overflow button (EntityMenu) holds **consume** and **outputs** (both
  are stateful popups/toggles that work fine from a menu: outputs opens
  the existing popup, consume toggles with its current tooltip text).
  Height grows 88 → ~116.
- **Narrow (520–767):** same two rows; right cluster shrinks to
  [volume, queue, ⋯] (repeat/shuffle move into ⋯ — their selected state
  is then only visible via the ⋯ button's selected style; acceptable,
  and Tauon/Lollypop make the same trade). Art 32px. Seek row unchanged
  (full width is the point).
- **Mini (<520):** bar is the *only* chrome: row 1 = [art 32 + title +
  artist truncated] [prev/play/next]; row 2 = seek full width; volume
  and queue move into ⋯ (queue still one tap away). No ⋯-hidden transport
  ever — transport+seek are never overflowed (principle 2).

Height cost is repaid by the sidebar/hiding wins in Narrow/Mini.

**Page headers**

- All tiers: collapsed search row width 300 → **36** (icon only reserves
  its own width; §1.4). Expanded search: input flexes to a cap of
  260 and the result-count label (`minWidth 90`) hides below Compact.
- Compact: subtitle hidden (title only); text "Play"/"Clear filter"
  buttons become icon-only (glyph + tooltip, keep glyph-only PlayButton
  style already used elsewhere); Queue's "Save as playlist…" becomes
  icon-only playlist-add; its "Clear" stays text (destructive affordance
  + armed state text must remain readable) but moves into the ⋯ if needed.
- Narrow: view-switch hidden (Ctrl+1/2/3 still work; persisted view
  preference untouched — ephemeral override only); sort stays (36px);
  Folders "Up" becomes icon-only; Queue jump-to-current stays.
- Mini: header = hamburger + title (truncated) + search icon + ⋯ if the
  page has one. (Content is the mini surface anyway, §4.3.)

**Grids**

- Effective `minCellWidth = max(zoomStepWidth, 130)`.
- If the resulting column count would be **< 2**, render the **list**
  view instead (ephemerally; don't write the persisted `view.*`
  preference). At default zoom this triggers only below ~340px content;
  at step-300 zoom it protects the user from 1-giant-tile layouts —
  exactly the "squeezed/absurd grids" the user doesn't want. Elisa's
  2-column floor is the precedent; we choose list-over-1-column per the
  user's stated preference. (Floor value 130 vs 150: user decision, §5.)
- Folders Miller: show at most `floor(contentWidth / 240)` trailing
  levels (min 1) in Narrow; in Compact cap at 3 visible levels. Deep
  levels remain reachable by opening folders (normal list navigation
  still exists).

**Track lists & Tracks details columns**

Drop order (widest/least essential first), applied to an *effective copy*
of `m_trackColumns` (persisted widths/order never rewritten):

- Wide ≥1024: all columns (needs ~900px content + rail; at 1024 with
  48px rail content ≈935 — just fits).
- Compact 768–1023: drop **Genre** (130). Visible need ≈ 770.
- Narrow 520–767: also drop **Year** (56) and **Album** (190) → Title +
  Artist + Duration only.
- Mini <520 (and Narrow if content < ~430): abandon details mode;
  render the standard `TrackRow` (title + "artist · album" subtitle +
  duration), which already truncates gracefully (§1.7). The header row
  hides with it; sorting by dropped columns remains available via the
  sort button menu on the Tracks page (it already exists).

Header cells array is fixed at 6 (`m_tracksHeaderCells`) — filtering must
skip hidden defs when assigning cells and when `bindColumns` indexes row
labels (both iterate defs positionally today).

**Other pages**

- AlbumDetail hero: art 148 → 96 (Compact) → 64 (Narrow); below that the
  hero becomes a single row (art 48 + texts + Play icon button).
- ArtistDetail: no change (rows already truncate); album cards get the
  Mini treatment only via the page-swap below.
- NowPlaying: generalise the existing `w >= 760` branch into the tier
  system: meta name-cell 190 → 120 (Compact) → stacked name-over-value
  (Mini); art fraction already responsive.

**Dialogs**

- Global search: panel `min(640, max(280, w−32))`, height capped by
  `h−32`. (One-line fix to `main_window.cpp:4853`.)
- Settings: below 640 width, nav column (192) becomes a **top chip row**
  (section buttons horizontally scrollable) and body width =
  panel − padding; above/at 640 keep today's two-column layout but fix
  the body-width formula to `panel − 229` without the 320 floor, and
  clamp the panel to `w−32` (not `w−80`) below 720. Row end-controls
  (180) shrink to 120 in Narrow/Mini.
- Setup: below 440 width, stack Port over Password (each full inner
  width) instead of side-by-side; panel floor 320 → `max(280, w−32)`.
- Prompt: panel `min(440, max(280, w−32))`; otherwise unchanged.
- Popups (outputs 300, menus 240, volume, tooltip): add the same
  `min(fixed, w−32)` clamp where missing; positions already clamp.

### 4.3 Mini mode: automatic, toggle, or both?

**Recommendation: responsive compaction down to 520, then a width-automatic
slim tier — but implement it as a tier, not a separate window mode —
plus an explicit toggle.** Reasoning:

- Every researched player makes the *player-only* surface a user toggle
  (Tauon F8, Lollypop action, Cantata collapsed, Spotify, Apple), because
  users resize windows for many reasons and losing their place is hostile.
  But Sirinia's actual use case is a compositor scratchpad whose *size is
  the user's intent signal*: if the window is <520px wide, the user is
  almost certainly in "background player" mode already.
- In <520 tier: replace page content with a NowPlaying-derived mini
  surface (artwork ~40% width capped, title/artist/album ellipsized,
  no metadata tables), keep the two-row bar (§4.2), nav via the header
  hamburger overlay. Scroll states and page state are preserved in the
  existing adapters, so widening restores the exact previous view —
  the "losing your place" objection mostly evaporates in this codebase.
- Additionally offer an explicit entry: a mini-toggle button in the bar's
  overflow (and/or keyboard shortcut) that forces the mini tier at any
  width ≤800, exiting on toggle. Two mechanisms, one code path (a
  `m_miniForced` flag OR'd with the tier check). This hedges both ways
  (§5 asks the user to choose the default emphasis).
- Not recommended: a separate always-on-top mini *window* (Tauon/Spotify
  style). Sirinia is a single-toplevel Wayland app; a second toplevel is
  a large addition for speculative benefit in a scratchpad workflow.

### 4.4 Implementation sketch (this codebase)

1. **Tier computation** (`src/app/application.hpp/.cpp`): add
   `enum class LayoutTier { Wide, Compact, Narrow, Mini }`,
   `LayoutTier tierForWidth(float w)` and
   `Application::m_layoutTier`, `m_miniForced`. Thresholds 1024/768/520.
2. **Rebuild-on-tier-change** (`application.cpp:1096-1117`): in
   `prepareFrame`, compute candidate tier each frame; if it differs from
   `m_layoutTier`, apply **hysteresis** (require crossing by 16px beyond
   the threshold, Cantata-style) then set `m_rebuildRequested = true` and
   update `m_layoutTier`. Per-pixel resizes keep today's cheap relayout.
3. **Bar rebuild on tier change**: the reuse path
   (`main_window.cpp:2940-2944`) must drop `m_playbackBarWidget` when the
   tier changed since the bar was built (store `m_barTier`), so §4.2's
   two-row bar is built fresh; `syncPlaybackBar()` already rebinds via
   out-pointers, and build-time focus stash exists. Buttons needed by
   both variants (play/pause etc.) keep the same member pointers;
   overflow-only controls (consume/outputs in Compact) still need their
   `Button*` members for state sync — build them into the overflow menu
   anchored entries instead and update `syncPlaybackBar` to drive menu
   item state/tooltips (the EntityMenu items are rebuilt on open, so
   they read current `m_playback` naturally).
4. **buildScene branches** (`main_window.cpp`): rail builder (3 variants:
   rail / clamped-48 rail / hidden+hamburger-overlay), header options
   (search-row width & count visibility, subtitle, view-switch, text→
   icon buttons via a `compact` flag threaded through `pageHeader`/
   `searchRow`/`makeViewSwitch` call sites), grid-vs-list decision
   (compute content width = `w − effectiveSidebar − 41`, column count
   from the same formula as `virtual_grid_view.cpp:382`; choose list
   when <2), effective tracks columns (filtered copy passed to both
   `makeTracksHeader` and row binding; header-cell assignment skips
   hidden indices), Miller visible-level slice, AlbumDetail/NowPlaying
   art sizes, dialog clamps (§4.2 — mostly one-line `min/max` changes at
   `4853`, `4897-4898`, `4986`, `5024`, `5360`, `5492-5505`, `5581`).
5. **Effective sidebar width**: `effectiveSidebarWidth()` =
   Wide ? clamp(persisted,48,160) : 48 (Narrow/Mini: 0). Used by
   buildScene *and* by the handle/drag code (`application.cpp:1677-1690`
   writes `m_sidebarWidth` on drag — in Compact the drag should still
   record the preference but render clamped; simplest: disable the
   handle outside Wide).
6. **Persisted-state hygiene**: tier overrides (grid→list, column drops,
   sidebar clamp, view-switch hiding) are *never* written back to
   `settings.txt` (`view.*`, `columns.tracks`, `sidebarWidth`,
   `view.gridZoom` all stay user-owned). Zoom step is read through
   `max(zoomWidth,130)` only.
7. **Window config**: `ToplevelSurfaceConfig{.minWidth = 360,
   .minHeight = 420}` (`application.cpp:881-888`).
8. Risks specific to this codebase:
   - Rebuilds during a compositor drag: hysteresis + tier-only rebuild
     bounds this to ≤3 rebuilds per drag across a boundary, but each
     `buildScene` currently detaches/reattaches the bar and rebuilds the
     page — measure drag smoothness; if janky, debounce tier rebuilds
     to configure-release (no release signal exists today; a short
     timer after last size change is the fallback).
   - `m_tracksHeaderCells` positional binding (§4.2) — the fiddliest part.
   - Search focus: `setSearchExpanded` toggles visibility in place;
     tier rebuilds re-enter through `m_searchExpanded || !query.empty()`
     (`main_window.cpp:3422`) — verify focus restore via the existing
     stash mechanism.
   - Bar overflow menu vs existing hover volume popup interplay: outputs
     popup anchors to a now-menu-hidden button in Compact — anchor it to
     the ⋯ button instead (store the anchor used at open time).

---

## 5. Open questions (decisions for the user)

1. **Mini entry**: automatic at <520 (recommended above), explicit toggle
   only (Tauon/Cantata style), or both? If automatic, is 520 the right
   trip point for a half-screen scratchpad?
2. **Window minimum**: 360×420 (enables the Mini tier) vs 520×500 (Mini
   becomes toggle-only; nothing below 520 ever renders) vs keep 720 and
   only fix ≥720 (Compact tier only)?
3. **Bar expendables**: at Compact, consume + outputs → overflow OK?
   At Narrow, repeat/shuffle (stateful toggles) → overflow OK, or must
   their active state stay visible in the bar?
4. **Sidebar at Narrow**: hamburger overlay (recommended) vs permanent
   top icon strip vs always-keep 48px rail (costs 48px even at 360)?
5. **Search at Narrow**: icon-expands-in-row (shrunk, §4.2) vs always a
   full-width overlay panel (current global-search style)?
6. **Tracks details**: acceptable drop order Genre → Year → Album →
   plain rows? Or is Album more expendable than Year for you?
7. **Grid floor**: force list below 2 columns at ≥130px tiles (Elisa
   precedent is 2-col floor at 9gu ≈162px [inferred]) — or keep today's
   stretch-to-1-column at high zoom steps?
8. **Settings at small widths**: top chip-row nav (recommended) vs
   56px icon rail nav?
9. **Height in Mini**: square artwork + controls (Tauon Square) vs
   bar-only slim strip (Tauon Tab 330×80 / Apple small strip)?

## Evidence quality note

Strong (primary source, fetched): Sirinia audit (in-repo code), GNOME
patterns, Amberol, Lollypop, Tauon (source + docs), Elisa, Cantata,
Rhythmbox's 2012 removal commit, Apple docs. Moderate: Strawberry
(no automatic tiers found in the files searched — absence of evidence,
not proof for the whole Qt codebase), Spotify control list (secondary;
official post unfetchable, no px sizes exist publicly). Thin/absent:
exact column-drop thresholds for details views anywhere (none found —
§4.2's order is synthesis), Rhythmbox current small-width behaviour,
any player doing fully automatic player-only content replacement by
width (none found; §4.3's automatic tier is therefore our extrapolation,
hedged with the explicit toggle).
