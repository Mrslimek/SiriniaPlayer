# sirinia-git — AUR packaging

Arch Linux AUR package for Sirinia, a Wayland MPD music player built on the
vendored `noctalia-ui` library (`lib/` in the source repo).

- `PKGBUILD` — builds `master` from
  `https://github.com/Mrslimek/SiriniaPlayer.git` with Meson and installs to
  `/usr` (binary, desktop file, icons, and `lib/` assets).
- `.SRCINFO` — generated metadata; must stay in sync with `PKGBUILD`.
- `.gitignore` — keeps `makepkg` artifacts out of this repo.

`pkgver()` derives `<base>.r<revcount>.<shorthash>` from the cloned repo,
reading `<base>` from the `version:` field in `meson.build` (currently
`0.0.3`). At build time `makepkg` runs `pkgver()` and rewrites the static
`pkgver=` line in `PKGBUILD` in place (currently `0.0.3.r84.366d655`);
regenerate `.SRCINFO` afterwards so the two files match exactly.

## First upload to the AUR

```sh
git clone ssh://aur@aur.archlinux.org/sirinia-git.git
cp PKGBUILD .SRCINFO .gitignore sirinia-git/
cd sirinia-git
makepkg --printsrcinfo > .SRCINFO
git add PKGBUILD .SRCINFO .gitignore
git commit -m 'Initial import: sirinia-git'
git push
```

Review `PKGBUILD` and `.SRCINFO` before pushing. The `# Maintainer:`
line carries the upstream author's name/e-mail.

## Updating the package

Per project convention, `PATCH` in `meson.build` bumps at every merge to
`master` (see "Versioning" in the top-level `README.md`), so the base
version picked up by `pkgver()` moves with each merge. To refresh the AUR
package after a merge:

```sh
makepkg -f
makepkg --printsrcinfo > .SRCINFO
git add PKGBUILD .SRCINFO
git commit -m 'Update to <new version>'
git push
```

Only touch `PKGBUILD` when dependencies, sources, or the build itself
change (bump `pkgrel` for packaging-only changes); a new upstream commit
alone is picked up by `pkgver()`.

Before an AUR update tied to a feature-branch merge, re-check
`meson.build` / `lib/meson.build` in that tree: re-verify the `version:`
base, the `libmpdclient` floor in `depends` (currently `>=2.23`, matching
`meson.build`), and the test suites run by `check()`.

## Local test build

```sh
makepkg -f --noconfirm          # build only; do not install system-wide
pacman -Qlp sirinia-git-*.pkg.tar.zst
```

Without `-s`, `makepkg` uses dependencies already installed on the machine
instead of invoking `pacman -S`.
