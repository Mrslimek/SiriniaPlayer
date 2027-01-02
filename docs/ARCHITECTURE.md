# Sirinia — Architecture

[← Back to README](../README.md)

```
src/
  main.cpp                  identity, palette, asset roots, codec install, run
  app/application.*         Wayland/GL setup, poll loop, input routing, state
  ui/main_window.cpp        scene construction (sidebar, pages, playback bar),
                            AlbumTile/EntityTile/TrackRow, adapters
  ui/adapters.hpp           AlbumGrid/EntityGrid/TrackList adapter declarations
  mpd/mpd_worker.*          worker thread owning the command mpd_connection
                            (+ a second idle-thread connection for
                            stored_playlist/output events); jobs in,
                            WorkerUpdates out (via DeferredCall)
  mpd/mpd_client.*          synchronous libmpdclient wrapper (worker thread only)
  mpd/mpd_endpoint.*        endpoint resolution (env > saved > default), probing
  models/models.*           Track/Album/PlaybackSnapshot + grouping/search/sort
  system/icon_resolver.*    freedesktop icon-theme resolution (+ color scheme)
  system/wayland_clipboard.* Wayland clipboard provider for text fields
  system/mpris_server.*     MPRIS D-Bus server
  metadata/artist_artwork.* Deezer artist-image provider
  theme/noctalia_palette.*  Noctalia palette parsing/watching/derivation
lib/                        noctalia-ui, vendored (see "Vendored lib" below)
```

Threading rule: the UI thread never touches libmpdclient and never
does network or file IO for artwork beyond a cached-path `stat`. The
worker thread serializes connect/library/playback/queue/artwork/
playlist/output jobs and posts finished `WorkerUpdate`s back with
`DeferredCall::callLater`, exactly like the shell's async services.
Playback state is refreshed once per second plus after every command;
the playback bar and sidebar status are updated in place (stored
widget pointers), so the 1 Hz refresh never rebuilds the scene.
Structural changes (page switch, library load, queue change while the
Queue page is visible) go through a full `buildScene` in the
surface's PrepareFrame/Layout phase. Lists are virtualized
(`VirtualListView`/`VirtualGridView` pooled rows/tiles everywhere,
including the artist page's grouped list); artwork arrivals rebind
single rows via `notifyItemChanged`.

## Vendored lib

`lib/` is a copy of upstream `noctalia-dev/noctalia`'s `lib/` at
commit `2ceac56ddfa5175666fd77cd983c0dcc156ab845`, integrated per
upstream's documented consumer pattern (`subdir('lib')`, outputs
`noctalia_ui_dep` and `noctalia_ui_codecs_dep`). The noctalia-ui MIT
license is in `lib/LICENSE` (the root `LICENSE` covers Sirinia itself).
It is *almost* verbatim — deliberate local patches, kept
minimal:

1. `Slider` tooltip support (`lib/ui/controls/slider.{h,cpp}`) —
   lib only stores tooltip text; the app renders the popup.
2. `VirtualListView::onSecondaryActivate` hook (+9 lines) for
   right-click row menus.
3. `ext-data-control-v1` protocol generation (`lib/meson.build`, one
   entry) for the clipboard provider — some compositors deliver
   clipboard selections only via ext-data-control, not core
   `wl_data_device`.

## Noctalia UI components reused

Windowing/rendering (from `lib/wayland`, `lib/render`):
`WaylandConnection` (outputs, seat events, cursor shape, fractional
scale), `ToplevelSurface`, `Surface` frame scheduling,
`GlSharedContext` + `RenderContext`, `AsyncTextureCache` as a
`PollSource`, the opt-in codec pack, `AnimationManager`,
`DeferredCall`, `Logger`, `UiPhaseScope`.

Controls and layout (from `lib/ui`): declarative builders
(`ui::column/row/button/label/box/glyph/image/slider/
virtualGridView/virtualListView`) on `Flex` — the whole UI is
composed with these; `VirtualGridView`/`AlbumGridAdapter` for album
grids, `VirtualListView`/`TrackListAdapter` for tracks/queue/
artists/playlists/folders (incl. the grouped artist-page mode and
details-columns mode), `Button`, `Label`, `Box`, `Image`, `Glyph`
(Tabler), `Separator`, `Slider`, `Input` (text fields with
clipboard/undo support via the app's `TextClipboard` provider),
`InputDispatcher`, and theming via `Palette`/`ColorRole`/
`colorSpecFromRole` + `Style` metrics. Startup uses the hooks the
library expects: `setApplicationIdentity()`, `setUiStrings()`,
`paths::setAssetRoots()`.

## Limitations found / workarounds

Gaps encountered while treating `noctalia-ui` as a standalone
library; none required modifying `lib/` beyond the patches above:

1. **No standalone example or app skeleton.** Initialization had to
   be assembled from the shell's `main.cpp`, `Application` init order
   and `SettingsWindow`. There is no default palette in the library,
   so a consumer must call `setPalette()` before building UI.
2. **The main loop is shell-only.** The app runs its own simplified
   poll loop (Wayland fd + `DeferredCall` wake fd + async-texture and
   clipboard poll sources + surface frame/render draining).
3. **Asset roots must be explicit for consumers.**
   `paths::setAssetRoots()` is mandatory; `main.cpp` tries
   exe-relative candidates (installed `../share/sirinia/assets`,
   build-tree `../../lib/assets`, env overrides).
4. **Codec pack is opt-in and easy to miss.** Without
   `noctalia_ui_build_codecs = true` +
   `codecs::installImageDecoder()` every `Image` stays blank.
5. **`VirtualGridAdapter::bindTile` gets no `Renderer`.** The adapter
   caches a `Renderer*` refreshed by the owner each frame (the same
   trick `WallpaperPanel` uses).
6. **`ProgressBar` is display-only** (no click/drag seek); transport
   uses `Slider` as the seekbar, committing on drag end.
7. **Tooltips need a host.** `Button` tooltips are stored by the lib;
   rendering the popup is the app's job (implemented host-side in
   `main_window.cpp`; row/tile slots carry per-bind tooltip text).
8. **Decorations are the application's problem** (by design). The
   compositor draws its own; header-drag moving is implemented
   manually. `TextInputService` is wired for the lib `Input` fields,
   but IME/virtual-keyboard paths remain untested.
9. **MPD artwork quirks (server-side, worked around in the worker):**
   `albumart` failures leave a sticky libmpdclient server error, so
   the worker reconnects after a failed fetch; `albumart` only finds
   art beside the file itself, so covers in a parent album folder
   (`CD1/`) need a local-file fallback — and `listallinfo` songs
   carry no `RealUri`, so the fallback reconstructs paths under
   `$HOME/Music` (`MPD_MUSIC_DIR` overrides). Artwork bytes are
   cached as files under `~/.cache/sirinia/art/`.
10. **Bare `search` is rejected by MPD** ("too few arguments"), so the
    library scan uses `listallinfo ""` in one pass.
11. **Font fallback is system-provided.** Titles in scripts the
    desktop fonts lack (e.g. CJK) render as tofu boxes — fontconfig/
    Pango behaviour shared with the shell.

Current product limits (see
[GitHub Issues](https://github.com/Mrslimek/SiriniaPlayer/issues)): no
adaptive layout yet (small windows rely on the window minimum; the
fixed bar can clip below ~830px — Phase 13), track-details
Artist/Album misalignment ([#4](https://github.com/Mrslimek/SiriniaPlayer/issues/4),
parked).

## Verification history

- Clean Meson+ninja build with `-Wall -Wextra -Wpedantic`; unit suites
  under `tests/` (`meson test`): models, theme, icon-resolver,
  mpd-endpoint, plus gated sandbox-MPD playlist integration and
  clipboard harness suites (see [Building](BUILDING.md)).
- Launched against real MPD servers (library scan, grids, queue,
  details, playback all verified live; artwork fetched embedded-first
  and cached under `~/.cache/sirinia/art/`).
- Mock-mode pass with MPD unreachable: full control surface works
  against the built-in library.
