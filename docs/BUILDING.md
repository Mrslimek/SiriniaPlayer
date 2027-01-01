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
| `make pkg` | build the `sirinia-git` Arch package file (`packaging/aur`, clones upstream master) |
| `make sirinia-git` | build + install `sirinia-git` via pacman (`makepkg -si`) |
| `make sirinia-bin` | build + install `sirinia-bin` (prebuilt release tarball, `packaging/aur-bin`) |

Short aliases: `b` build, `t` test, `i` install, `r` run, `p` pkg.
Build dir and prefix are overridable: `make build BUILD_DIR=build-rel`,
`make install PREFIX=/usr/local`.

## Distro dependencies

Verified build environments (2026-12-30, in VMs). The release
tarball is built on current Arch and therefore needs recent library
ABIs (e.g. `GLIBCXX_3.4.36`, `libjxl.so.0.13`, `libtag.so.2`); on
older distributions build from source with the lists below.

Arch:

```bash
sudo pacman -S base-devel meson ninja pkgconf git nlohmann-json stb \
  wayland-protocols cairo curl fontconfig freetype2 gdk-pixbuf2 glib2 \
  glycin harfbuzz libglvnd libjxl libmpdclient libwebp libxkbcommon \
  taglib librsvg pango wayland
```

Ubuntu 24.04:

```bash
sudo apt-get update && sudo apt-get install -y \
  git meson ninja-build g++ pkg-config nlohmann-json3-dev libstb-dev \
  wayland-protocols libwayland-dev libxkbcommon-dev libglvnd-dev \
  libgles2-mesa-dev libcairo2-dev libcurl4-openssl-dev \
  libfontconfig1-dev libfreetype-dev libgdk-pixbuf-2.0-dev \
  libglib2.0-dev libharfbuzz-dev libjxl-dev libmpdclient-dev \
  libwebp-dev libtag1-dev librsvg2-dev libpango1.0-dev
# optional, for playback tests: mpd mpv mpc
```

Fedora 44 (note `wayland-protocols-devel`, renamed in Fedora 44):

```bash
sudo dnf install -y git meson ninja-build gcc-c++ pkgconf \
  nlohmann-json-devel stb-devel wayland-protocols-devel wayland-devel \
  libxkbcommon-devel libglvnd-devel cairo-devel libcurl-devel \
  fontconfig-devel freetype-devel gdk-pixbuf2-devel glib2-devel \
  harfbuzz-devel libjxl-devel libmpdclient-devel libwebp-devel \
  taglib-devel librsvg2-devel pango-devel
# optional, for playback tests: mpd mpv
```

`stb_image_resize2.h`/`stb_image_write.h` are vendored, so older
distro `stb` packages (missing `resize2`) build without backfills.

## Versioning

Three-part scheme `MAJOR.MINOR.PATCH` (current: **0.0.7**):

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
`make sirinia-git` builds and installs it into the local pacman
database.

`packaging/aur-bin/` contains the `sirinia-bin` package: the same
runtime dependencies, but `package()` installs a prebuilt release
tarball (no compiler needed). Tarballs are built by the
`.github/workflows/release.yml` workflow on every `v*` tag push (Arch
container, release build, GitHub Release asset +
`.sha256`); after a release, fill `sha256sums_x86_64` in from the
asset, regenerate `.SRCINFO` (`makepkg --printsrcinfo`), and publish
the `aur-bin` directory to the AUR `sirinia-bin` repo. Locally:
`make sirinia-bin`.

See also: [Configuration](CONFIGURATION.md) ·
[Architecture](ARCHITECTURE.md)
