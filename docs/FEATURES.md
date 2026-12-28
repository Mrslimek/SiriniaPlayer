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

## Music sources

Sirinia always has **one active browsing source** at a time; catalogs
are never merged across sources. Switch with the glyph button at the
top of the sidebar rail (horizontal glyph strip; names in tooltips).
Configured sources:

- **Local Library** — one configurable folder (default `~/Music`),
  scanned recursively with TagLib (embedded/sidecar lyrics included).
  Playback uses the optional `mpv` player; playlists are standard
  Extended M3U8 files under `~/.local/share/sirinia/playlists/`.
- **MPD server** — library, playlists, folders and audio outputs from
  the server (see HTTP streaming below).
- **Demo library** — built-in mock tracks, available only in
  `--debug` mode.

Browsing and playback sources are independent: switching the browsing
source never interrupts playback (the bar keeps showing the playing
source, with a tooltip naming it). Starting playback from the browsed
source replaces the previous playback source — previous MPD playback
is paused first, so the two never sound together. With one configured
source the rail top shows its glyph as a passive indicator.

First launch runs an onboarding wizard (Local folder and/or tested MPD
connection, each skippable; re-openable from Settings → Source).
`./build/sirinia --debug` starts with a fresh in-memory configuration
(nothing is read from or written to the settings file) — handy for
testing onboarding and source combinations.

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
  transport + seek, repeat/shuffle/consume,
  audio-outputs popup (click-toggle devices list), Queue toggle.
  There is no in-player volume control — loudness is per-app in the
  system mixer (PipeWire); MPRIS volume still works.
- Track rows show a playing/frozen equalizer on the artwork of the
  current track; tiles show it for the current album/entity.

### HTTP streaming (MPD `httpd` output)

MPD can serve its own playback as an HTTP stream: declare an
`audio_output` of type `httpd` in `mpd.conf` **on the MPD machine**
(e.g. encoder `flac`, port `8000`, a fixed `format`, several
clients), restart `mpd`, then toggle it from Sirinia's devices
popup. The port only opens when playback actually opens the output
(lazy bind). Sirinia labels `httpd`/`shout` outputs "HTTP stream"
and shows a stream-URL hint built from the endpoint host plus
`mpd.streamPort`/`mpd.streamPath` (Settings → MPD; skipped for
socket endpoints) — server configuration, not discovery.

Local listening is opt-in (Settings → Source → MPD → "Play stream
locally", **off by default**): while a stream output is enabled on
the server, Sirinia plays the stream on this machine via `mpv`
while transport, queue and seek stay on MPD (track changes ride
the continuous stream; local audio lags by the encoder buffer).
`mpv` is an optional runtime dependency — not needed to build or
run Sirinia; Settings shows its installed state. Sirinia never
toggles server outputs automatically: the stream is a broadcast
every listener (this machine, a phone, VLC) hears at once, and
disabling the output stops it for everyone. Settings → MPD also
edits the control connection inline (one connection-string field
plus password; empty = `localhost:6600`) with a non-destructive
Test probe and a separate Apply.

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
- Settings is a modal dialog (Source / Keybindings / Network /
  Sidebar / About) with search; sidebar tabs can be hidden, and the
  icon rail width is drag-resizable (48–160px, persisted).

See also: [Configuration](CONFIGURATION.md) ·
[Architecture](ARCHITECTURE.md) · [Building](BUILDING.md)
