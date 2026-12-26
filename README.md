<p align="center"><img src="assets/logo.png" alt="Sirinia logo" width="360"></p>

# Sirinia

A minimal Wayland music player for [MPD](https://www.musicpd.org), built
**only** on Noctalia's [`noctalia-ui`](https://github.com/noctalia-dev/noctalia)
library — no GTK, Qt, QML, Electron or any other toolkit; all rendering,
layout, input and windowing come from vendored `noctalia-ui`.

Play is the primary action: pick an album, artist, playlist, folder or
track and play — the queue is replaced with that context and playback
starts there. Browse in grid/list/Miller views and details columns,
manage server-side playlists, route audio to outputs (including HTTP
streams), and follow your live Noctalia palette automatically. With no
MPD server reachable, the app runs against a built-in mock library so
every control still works.

- Play-centric queue with a full Queue page (find, reorder, undo/redo)
- Server-side playlists with live sync; audio-outputs popup; HTTP streaming
- Follows Noctalia palettes live (builtin, file and wallpaper-derived);
  system icon themes recolor with it
- MPRIS media control, global search (`Ctrl+K`), clipboard in all text fields

**[Screenshots](#screenshots)** · [Installation](#installation) ·
[Features](docs/FEATURES.md) · [Configuration](docs/CONFIGURATION.md) ·
[Architecture](docs/ARCHITECTURE.md) · [Building](docs/BUILDING.md) ·
[Roadmap](docs/ROADMAP.md)

## Screenshots

![Albums grid](docs/screenshots/albums-grid.jpg)
*Albums grid with artwork, hover Play buttons and the equalizer on the currently playing album.*

![Album detail](docs/screenshots/album-detail.jpg)
*Album detail page: hero artwork, Play, and the numbered track list.*

![Artists grid](docs/screenshots/artists-grid.jpg)
*Artists grid with remote artist images.*

![Artist page](docs/screenshots/artist-page.jpg)
*Artist page: tracks grouped under per-album headers (Play + collapse per album), tracks indented below.*

![Tracks page](docs/screenshots/tracks.jpg)
*Tracks page in details-columns mode (click-to-sort, resizable/reorderable columns).*

![Playlist detail](docs/screenshots/playlist-detail.jpg)
*Playlist detail with in-playlist find; server-side stored playlists, changes sync live.*

![Folders Miller columns](docs/screenshots/folders-miller.jpg)
*Folders in Miller columns view (Luciole-style), recursive folder Play.*

![Queue](docs/screenshots/queue.jpg)
*Queue page: find filter, total duration, jump-to-current, grip-reorder, now-playing equalizer.*

![Track details](docs/screenshots/track-details.jpg)
*Track details (Now Playing): large artwork, track information and file details.*

![Settings](docs/screenshots/settings.jpg)
*Settings dialog (MPD connection, playback, keybindings, network, sidebar, about).*

### Noctalia palettes

Sirinia follows the live Noctalia palette (builtin light/dark palettes, file palettes and wallpaper-derived colors are all expanded through the same derivation) — the same Albums grid under three built-in palettes:

![Albums grid — blue palette](docs/screenshots/palette-blue.jpg)
![Albums grid — olive palette](docs/screenshots/palette-olive.jpg)
![Albums grid — violet palette](docs/screenshots/palette-violet.jpg)

## Installation

> Sirinia is developed and tested on **Arch Linux** — currently the only
> tested distribution. Dependencies are listed in
> [`packaging/aur/PKGBUILD`](packaging/aur/PKGBUILD) (`depends` +
> `makedepends`); you also need a Wayland session and a reachable MPD
> server (first launch probes for a local one).

### Arch Linux (recommended)

```sh
git clone https://github.com/Mrslimek/SiriniaPlayer.git
cd SiriniaPlayer
make pacman-install
```

This builds the `sirinia-git` package and installs it into pacman's
local database (asks for your sudo password); updating means
`git pull` and re-running it. An AUR package is prepared in
`packaging/aur/` and will be published once AUR registrations reopen.

### Build from source

```sh
meson setup build
ninja -C build
./build/sirinia            # run from the build tree

# or install to ~/.local:
meson setup build --prefix ~/.local
ninja -C build install
sirinia
```

See [Building](docs/BUILDING.md) for Makefile shortcuts, versioning
and tests. Requires a Wayland compositor with `xdg-shell` (fractional
scaling and `wp_viewporter` are used when advertised).

## Project status

Sirinia is an experimental personal project, developed largely with AI
assistance ("vibe-coded"). It is used daily by its author and the test
suite is green, but expect rough edges, a changing UI, and breaking
changes without notice. There is no support guarantee — please check
the [known issues](docs/documented_bugs.md) before reporting a bug.

## Documentation

- [Features](docs/FEATURES.md) — browsing, playback, playlists, search
- [Configuration](docs/CONFIGURATION.md) — MPD connection, settings
  file, keybindings, environment variables
- [Architecture](docs/ARCHITECTURE.md) — how it's built on
  `noctalia-ui`, vendored-lib patches, limitations
- [Building & development](docs/BUILDING.md) — Makefile shortcuts,
  versioning, tests, packaging
- [Roadmap](docs/ROADMAP.md) · [Known issues](docs/documented_bugs.md)
