# Contributing

Sirinia is an experimental personal project, developed largely with AI
assistance and used daily by its author. There is no support guarantee:
expect rough edges, a changing UI, and breaking changes without notice.
Contributions are welcome, but they land on the maintainer's terms:
small, focused changes that match the surrounding code have the best
chance of being merged quickly. Check the
[known issues](https://github.com/Mrslimek/SiriniaPlayer/issues) before
reporting a bug or opening a pull request.

## Building and testing

The build is Meson + Ninja, wrapped by the repo-root `Makefile`:

| Command | What it does |
|---|---|
| `make setup` | `meson setup build --prefix ~/.local` (skipped if present) |
| `make build` | compile the app and the tests |
| `make test` | run the unit suites (`meson test --print-errorlogs`) |
| `make run` | build, stop any stale instance, run from the build tree |
| `make install` | install to `~/.local` |
| `make pkg` | build the `sirinia-git` AUR package file |

Direct Meson works too: `meson setup build && ninja -C build`.
Per-distro dependency lists (Arch, Ubuntu 24.04, Fedora 44) are in
[docs/BUILDING.md](docs/BUILDING.md); update them in the same change
when packaging requirements move. `make help` lists every target.

Sirinia needs a Wayland compositor with `xdg-shell` to run. No MPD
server is required to develop on the UI: when nothing answers, the app
runs against the built-in mock library, and `--debug` additionally
enables the demo library and starts from a fresh in-memory config.

When testing a rebuild, restart any running instance first
(`pkill -x sirinia`): a long-lived process keeps rendering the old
binary, which makes correct fixes look broken.

## Code style

There is no formatter or linter gate in this repo; the executable rule
is to match the file you are touching and keep the build clean under
`-Wall -Wextra -Wpedantic`. Conventions the codebase already follows:

| | Convention | Example |
|---|---|---|
| Files | snake_case (`.hpp`/`.cpp`) | `mpd_worker.hpp` |
| Directories | snake_case | `backend/mpd/` |
| Types / classes | PascalCase | `MpdWorker` |
| Functions / methods | camelCase | `fetchPlayback()` |
| Variables / parameters | camelCase | `queueVersion` |
| Private members | `m_camelCase` | `m_sidebarWidth` |
| Enumerators | PascalCase | `BackendKind::Local` |

- `src/` and `lib/` are the include roots; project includes are
  relative to them (`#include "app/application.hpp"`).
- Headers use `#pragma once` and sit beside their sources; there is no
  separate `include/` tree.
- Brace the body of every `if`, `else`, `for`, and `while`, including
  single statements.
- Use `[[nodiscard]]` only where ignoring the result is likely a bug:
  calls with side effects that report failure, or calls handing back a
  handle something must own or consume. Pure getters go without it.
- Prefer modern C++23 idioms: `auto`, ranges, `std::string_view`,
  scoped enums with an explicit `std::uint8_t` underlying type where it
  makes sense, `std::make_unique`, no C-style casts, uppercase literal
  suffixes (`1.0F`).
- UI text: buttons, dialog titles, and settings labels use Title Case;
  tooltips, placeholders, and status lines use sentence case. Match the
  strings already on the page you are touching.

## Architecture rules

These are load-bearing, not preferences (see
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for the full picture):

- **The UI thread never touches libmpdclient** and never does network
  or file IO for artwork beyond a cached-path `stat`. The MPD worker
  thread owns its connection, serializes jobs, and posts results back
  via `DeferredCall`. New backend work goes on the worker, never on
  the UI thread.
- **Backends sit behind `IMusicBackend`** (`src/backend/backend.hpp`:
  MPD, local files, mock). Keep the UI backend-agnostic and free of
  MPD-specific details. Every new worker job needs mock parity, so the
  full control surface keeps working with no server reachable.
- **Play is the primary action**: playing an entity replaces the queue
  with that context and starts there; "add to queue" only appends.
  Do not reintroduce append/merge queue construction in browsing views.
- **Colors come from semantic palette roles only** (`ColorRole` /
  `colorSpecFromRole`). Do not hardcode colors, and do not blend a role
  with a literal alpha to fake a missing role; if no role fits, raise
  it in the PR instead.
- **`lib/` is code shared with noctalia-shell.** It is copied verbatim
  from [noctalia](https://github.com/noctalia-dev/noctalia) at the
  commit pinned in `docs/ARCHITECTURE.md`; do not edit it here. Make
  generic fixes upstream first and resync the copy, so the two trees
  do not drift apart. App-specific needs are implemented under `src/`
  instead. The local patches still present are tracked for removal in
  [#5](https://github.com/Mrslimek/SiriniaPlayer/issues/5); new patches
  to `lib/` will not be accepted.

## Comments

Comments explain what the current code does and any non-obvious
constraint a reader needs. Do not narrate history or rejected
alternatives; git and the issue tracker hold that. If a comment is
longer than the code it describes, cut it down.

A subtle constraint (an ordering, a lifetime check, a workaround, a
bug that must not come back) deserves a short comment at the code that
enforces it, naming the test that pins it.

## Testing

- Tests live in `tests/` and run with `meson test`. Write checks with
  `CHECK`, `CHECK_EQ_STR`, and `CHECK_EQ_INT` from
  `tests/test_harness.hpp`; never `assert`, which compiles away under
  `NDEBUG` and would let a release build pass a broken test silently.
- The always-on suites cover pure logic: models
  (grouping/search/sorting), theme (palette parsing/derivation),
  icon-resolver, and mpd-endpoint resolution.
- Two suites are environment-gated and skip cleanly otherwise: the
  sandbox-MPD playlist integration test (isolated `mpd` on port 16600
  via `tests/sandbox-mpd.sh`, `SIRINIA_TEST_MPD_PORT`) and the
  clipboard harness (live Wayland session, `SIRINIA_TEST_CLIPBOARD=1`).
  Destructive queue/playlist tests always run against the sandbox
  instance, never your real library.
- A new backend job or protocol behavior should come with a check in
  the closest suite, plus a manual pass in mock mode (`--debug` with no
  MPD reachable) and, when it touches MPD, against a real or sandbox
  server.

## Documentation

Update the docs in the same change as the behavior: `README.md` for
user-visible features and install paths, `docs/CONFIGURATION.md` for
settings and environment variables, `docs/BUILDING.md` for deps,
targets, and packaging, `docs/ARCHITECTURE.md` for structural rules and
the pinned `lib/` commit. Markdown only, no formatter; keep links accurate
and files ending in a newline.

## Pull requests and commits

### One change per pull request

Keep each pull request to a single feature, fix, or refactor.
Unrelated changes, including drive-by cleanups and reformatting of
untouched code, go in separate pull requests so each can be reviewed
and reverted on its own.

### Commit messages

Match the existing history: `area: summary` with a lowercase area
(`mpd:`, `ui:`, `ci:`, `theme:`), or a bare summary when no area helps.
Keep the summary concise, imperative, and specific.

Default to the summary line alone. Add a body only when it carries
information a reader would otherwise miss: a non-obvious root cause, a
constraint that forced the approach, a behavior change users will
notice, or a `Fixes #N` reference. Do not restate the diff or list
touched files.

Code is accepted however it was written: by hand, with AI assistance,
or generated outright. Commits are authored by the person who makes
them, and that person is responsible for every line in them, exactly
as if they had written it themselves: they must be able to explain it
in review and maintain it afterwards. Do not add credit trailers for
tools (`Co-authored-by`, `Generated-by`, `Assisted-by`) or "Generated
with" footers. Accountability is the point, not credit.

## Releases and versioning

`meson.build` is the single source of truth for the version (exposed to
the binary as `SIRINIA_VERSION`). Scheme: `PATCH` increments after
every merge to `master`, `MINOR` for larger feature sets, `MAJOR` for
breaking architecture changes; release tags are `vMAJOR.MINOR.PATCH`.
The maintainer bumps the version on merge, so feature pull requests
should not bump it. Pushing a `v*` tag builds the release tarball via
`.github/workflows/release.yml`; AUR packaging lives in `packaging/`.
