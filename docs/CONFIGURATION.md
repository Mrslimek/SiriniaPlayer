# Sirinia — Configuration

[← Back to README](../README.md)

## MPD connection

On first launch (no saved connection and no environment
configuration) a setup dialog probes this machine for a local MPD
(installed binary, default port `localhost:6600`, common socket
paths) and lets you connect there or to another server — host, port
and optional password, or a Unix socket path as the host. The choice
is saved and can be changed later in Settings → MPD → "Change
connection…"; reconnecting happens live without restarting the app.

Precedence: **environment > saved settings > `localhost:6600`**:

- Environment: `MPD_HOST`, `MPD_PORT`, `MPD_PASSWORD` override the
  saved connection when set (handy for sandbox instances).
- Saved: `mpd.host` / `mpd.port` / `mpd.password` / `mpd.setupDone`
  in `settings.txt`.
- `MPD_MUSIC_DIR` overrides the local music directory used to find
  cover files next to tracks (default `$HOME/Music`).

When no server answers, the app still launches with a built-in mock
library and the sidebar shows "Disconnected — mock library".

## Settings file

User settings persist in `$XDG_STATE_HOME/sirinia/settings.txt`
(fallback `~/.local/state/sirinia/settings.txt`; the legacy
`mpdplayer/` directory is migrated automatically). Keys include:

- `mpd.*` — connection (above), plus `mpd.streamPort` /
  `mpd.streamPath` for HTTP stream URLs
- `bind.*` — configurable keybindings (Settings → Keybindings, with
  conflict detection)
- `view.albums/artists/playlists/folders`, `view.<page>` modes,
  `view.gridZoom`, `sort.<page>` — per-page view/sort state
- `columns.tracks` — Tracks details-column order/widths
- `sidebarWidth` (48–160), `sidebar.hidden` (comma-separated hidden
  destinations)
- `artistImages` — Deezer artist-image provider on/off

## Default keybindings

| Keys | Action |
|---|---|
| `Space` | Play/Pause |
| `Ctrl+N` / `Ctrl+P` | Next / Previous track |
| `Ctrl+K` | Global search |
| `Esc` | Back / clear filter / close dialog |
| `Ctrl+Z` / `Ctrl+Y` | Undo / Redo (queue edits) |
| `Ctrl+1` / `Ctrl+2` / `Ctrl+3` | Grid / List / Columns view |
| `Ctrl+=` / `Ctrl+-` / `Ctrl+0` | Grid zoom in / out / reset |
| `↑` `↓` `←` `→` + `Enter` | Move focus cursor / activate |
| `Delete`, `Alt+↑/↓` | Queue/playlist row remove / move |

All except the plain letter-free ones are remappable in
Settings → Keybindings (letter keys always require a modifier, so
typing in search fields never triggers track switching).

## Debug aids (environment)

- `MPDPLAYER_START_PAGE=Albums|Artists|Tracks|Playlists|Folders|Queue|Settings|NowPlaying`
- `MPDPLAYER_TEST_OPEN_ALBUM=<substring>`, `MPDPLAYER_TEST_ARTIST=<name>`,
  `MPDPLAYER_TEST_PLAYLIST=<name>`, `MPDPLAYER_TEST_FOLDER=<path>`,
  `MPDPLAYER_TEST_PROMPT=1`, `MPDPLAYER_TEST_OUTPUTS_POPUP=1`
- `MPDPLAYER_NO_SETUP_DIALOG=1`, `MPDPLAYER_FORCE_MPD_SETUP=1`
- `MPDPLAYER_LAYOUT_TIER=wide|compact|narrow|mini` (debug override)
- `MPDPLAYER_APP_ASSETS_DIR` / `MPDPLAYER_LIBRARY_ASSETS_DIR` asset
  overrides (from the library)

Logs go to stderr and to `~/.cache/sirinia/sirinia.log`.

See also: [Features](FEATURES.md) · [Building](BUILDING.md)
