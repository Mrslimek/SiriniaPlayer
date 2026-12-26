# Sirinia — Features

[← Back to README](../README.md)

## Browsing

- **Albums** — grid or list (switch in the header or with `Ctrl+1`/`Ctrl+2`),
  per-track artwork, hover Play button (pause/resume toggle while that
  album is current), equalizer overlay on the playing album.
- **Artists** — grid or list, one entry per album artist; artist images
  are fetched from Deezer (Settings → Network toggle). The artist page
  groups the artist's credited tracks under per-album headers (bold
  title, Play, collapse chevron; double-click opens the album).
- **Tracks** — flat list or details columns (Title/Artist/Album/Year/
  Genre/Duration: click to sort, drag to resize/reorder), header Play.
- **Folders** — list, grid, or Miller columns (Luciole-style), recursive
  folder Play, system icon-theme folder icons that follow the palette.
- **Playlists** — grid or list; full server-side stored-playlist
  management: create, rename, delete, add tracks/albums/artists/folders,
  remove, reorder (grip drag / Alt+arrows), clear, and save the queue
  as a playlist (create/append/replace). Changes by other clients sync
  live; entries pointing at deleted files are flagged as missing.
- View modes and grid zoom (`Ctrl+=`/`Ctrl+-`/`Ctrl+0`, Ctrl+scroll)
  persist per page; header sort menus persist per page.

## Activation model

Single click selects; **double-click or Enter activates** — opens
albums/artists/playlists/folders, or plays tracks in the current
context. Explicit Play buttons are single-click. Hover tooltips name
the double-click action on every row/tile, and the artwork shows a
contextual glyph on hover/focus: play triangle for track rows,
`arrow-up-right` for open actions (the animated equalizer outranks
both while playing).

## Playback and queue

- **Play always replaces the queue** with the selected context
  (album / track-in-context / recursive folder / artist / library /
  playlist) and starts at the selected track. "Add to queue" (entity
  menus) only appends.
- **Queue page**: find/filter (actions use real queue positions),
  jump-to-current, total duration, grip drag-reorder with drop-line,
  `Delete` to remove, `Alt+↑/↓` to move, two-step Clear, and
  undo/redo for move/delete/clear (`Ctrl+Z`/`Ctrl+Y`, rebindable).
- **Playback bar** (persistent): artwork (opens track details),
  transport + seek, repeat/shuffle/consume, volume hover popup,
  audio-outputs popup (click-toggle devices list), Queue toggle.
- Track rows show a playing/frozen equalizer on the artwork of the
  current track; tiles show it for the current album/entity.

## Search

- Per-page magnifier search fields (expand on click or typing, clear
  on tab switch), debounced with match highlighting. Track searches
  match title, track artist, album artist and album.
- Global search (`Ctrl+K` by default): grouped artists/albums/tracks/
  playlists, keyboard navigation, persisted history — and text fields
  support clipboard paste/copy/cut (`Ctrl+V`/`C`/`X`) over the Wayland
  clipboard (ext-data-control with core fallback).

## Theming and desktop integration

- Follows the **live Noctalia palette** (all builtin palettes, file
  palettes, wallpaper-derived; built-in Material fallback). System
  icon themes with `FollowsColorScheme` recolor with it too.
- **MPRIS**: `org.mpris.MediaPlayer2.sirinia` — Play/Pause/Next/
  Previous/Seek/SetPosition, metadata with `file://` artwork, Loop/
  Shuffle/Volume/Position, Quit.
- Settings is a modal dialog (MPD / Playback / Keybindings / Network /
  Sidebar / About) with search; sidebar tabs can be hidden, and the
  icon rail width is drag-resizable (48–160px, persisted).

See also: [Configuration](CONFIGURATION.md) ·
[Architecture](ARCHITECTURE.md) · [Building](BUILDING.md)
