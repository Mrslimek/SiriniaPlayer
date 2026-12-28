# Sirinia — Building & development

[← Back to README](../README.md) ·
[Installation](../README.md#installation)

## Build shortcuts

The repo-root `Makefile` wraps the Meson workflow (`make help` lists
everything):

| Target | What it does |
|---|---|
| `make setup` | `meson setup build --prefix ~/.local` (skipped if present) |
| `make build` | compile app + tests |
| `make test` | `meson test --print-errorlogs` |
| `make install` | install to `~/.local` (+ desktop `Exec=` fix for launchers without `~/.local/bin` in `PATH`) |
| `make run` | build, stop any stale instance, run from the build tree |
| `make rebuild` | clean reconfigure from scratch |
| `make pkg` | build the Arch package (`packaging/aur`, clones upstream master) |
| `make pacman-install` | build + install the Arch package via pacman |

Short aliases: `b` build, `t` test, `i` install, `r` run, `p` pkg.
Build dir and prefix are overridable: `make build BUILD_DIR=build-rel`,
`make install PREFIX=/usr/local`.

## Versioning

Three-part scheme `MAJOR.MINOR.PATCH` (current: **0.0.5**):

- `PATCH` increments after **every merge to master** — the version
  landing on master always bumps it by one (`0.0.1` → `0.0.2` → ...).
- `MINOR` bumps for larger feature sets and resets `PATCH` to `0`;
  `MAJOR` bumps for breaking architecture changes (first stable
  release: `1.0.0`).
- Source of truth is `version` in `meson.build` (passed to the binary
  as `SIRINIA_VERSION`, shown in Settings → About and in the startup
  log). Release tags match the version: `v0.0.2`, `v0.0.3`, ...

## Tests

`meson test -C build` runs the unit suites: models (grouping, search,
sorting), theme (palette parsing/derivation), icon-resolver,
mpd-endpoint. Two suites are gated on a live environment and skip
cleanly otherwise:

- **Sandbox MPD integration** (`tests/test_mpd_playlists.cpp`): run
  against an isolated mpd on port 16600 via `tests/sandbox-mpd.sh`
  (start mpd + run tests + stop within one shell invocation so the
  daemon isn't reaped), with `SIRINIA_TEST_MPD_PORT=16600`.
- **Clipboard harness** (`tests/test_clipboard.cpp`, needs a live
  Wayland session + `SIRINIA_TEST_CLIPBOARD=1`): verifies the
  clipboard provider against the compositor directly.

Destructive queue/playlist tests always run against the sandbox
instance, never the user's real library.

## Packaging

`packaging/aur/` contains the prepared `sirinia-git` AUR package
(PKGBUILD + generated `.SRCINFO`); see its README for the upload
workflow. Locally: `make pkg` builds the package file,
`make pacman-install` builds and installs it into the local pacman
database.

See also: [Configuration](CONFIGURATION.md) ·
[Architecture](ARCHITECTURE.md)
