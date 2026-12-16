# Distribution packaging

The project builds on Linux with either optional backend disabled, and
packaging files for NixOS, Void Linux and Gentoo are kept here. All use
the release source archive at the `v0.5.0` git tag:

    https://github.com/chandsingh150108-stack/ly-screensaver/archive/refs/tags/v0.5.0.tar.gz
    sha256: 6b3c8bc87524b153a971bae8d215006391b8054127243a437a7bf7b62c3f2525

## Nix / NixOS

`flake.nix` exposes:

- `packages.<system>.ly-screensaver` (default; both X11 and Wayland enabled)
- `apps.<system>.default`
- `overlays.default`
- `nixosModules.default` / `nixosModules.ly-screensaver`
- `default.nix` for non-flake `nix-build`

```sh
nix build .#
./result/bin/ly-screensaver --help
# without X11 development libraries, use callPackage with enableX11 = false:
# {
#   inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
#   inputs.ly-screensaver.url = "github:chandsingh150108-stack/ly-screensaver";
# }
```

A NixOS configuration using the flake module:

```nix
{
  inputs.ly-screensaver.url = "github:chandsingh150108-stack/ly-screensaver";

  # in the NixOS module:
  imports = [ inputs.ly-screensaver.nixosModules.default ];
  programs.ly-screensaver.enable = true;
}
```

The module installs the package and, unless `configurePam = false`,
declares `/etc/pam.d/ly-screensaver` with the `login` stack. Do **not**
run `make install` on NixOS: `/etc` and `/usr/local` are managed by Nix.
To build only the Wayland/TTY flavor:

```nix
(pkgs.callPackage ./nix/package.nix { enableX11 = false; })
```

The package embeds the 8x16 fallback font, so `kbd` is not required at
runtime. On GNOME/Mutter Wayland use `--delegate` for the native lock UI
(see the main README).

## Void Linux

`packaging/void/template` is an xbps-src template. It builds both X11 and
Wayland backends and installs `/etc/pam.d/ly-screensaver` as a conffile.

```sh
mkdir -p ~/void-packages/srcpkgs/ly-screensaver
cp packaging/void/template ~/void-packages/srcpkgs/ly-screensaver/template
cd ~/void-packages
./xbps-src pkg ly-screensaver
sudo xbps-install --repository=hostdir/binpkgs ly-screensaver
```

Dependencies are declared in the template (`pam-devel`, `zlib-devel`,
`libX11-devel`, `wayland-devel`, `wayland-protocols`,
`libxkbcommon-devel` at build time; `pam` at runtime). Optional runtime
tools: `brightnessctl` for F5/F6, `elogind`/`loginctl` for F1/F2 without
a helper. On plain runit without elogind, use `--poweroff-cmd` /
`--reboot-cmd` with an admin-approved wrapper as described in the main
README. There is no binary package in the official Void repository yet;
this template is for local xbps-src builds or a future submission.

## Gentoo

Copy the ebuild and Manifest into a local overlay under
`x11-misc/ly-screensaver` (the category is only a conventional choice):

```sh
mkdir -p local-overlay/x11-misc/ly-screensaver
cp packaging/gentoo/ly-screensaver-0.5.0.ebuild \
   packaging/gentoo/Manifest local-overlay/x11-misc/ly-screensaver/
# add local-overlay to repos.conf, then:
emerge --ask x11-misc/ly-screensaver
```

USE flags:

- `X` (default on): build the X11 backend, requires `x11-libs/libX11`
- `wayland` (default on): build the Wayland backend, requires
  `dev-libs/wayland`, `dev-libs/wayland-protocols`,
  `x11-libs/libxkbcommon`, and `>=dev-util/wayland-scanner-1.15` to build

`sys-libs/pam` and `sys-libs/zlib` are mandatory. The ebuild installs
`/etc/pam.d/ly-screensaver`. On OpenRC without elogind, F1/F2 need a
configured helper or sudoers/polkit policy; `brightnessctl` is optional
for F5/F6. Build/test locally with Portage or in a Gentoo stage3 before
submitting to the Gentoo repository.

## Common verification

From a source checkout (or extracted release tarball):

```sh
make
make clean && make X11=0
ldd ly-screensaver | grep -qi libX11 && echo "unexpected X11" || true
make clean && make WAYLAND=0
make clean && make X11=0 WAYLAND=0
make clean && make
./ly-screensaver --version
LY_SCREENSAVER_FONT_DIRS=/nonexistent ./ly-screensaver --dump-ppm /tmp/lock.ppm 800x600
```

All builds use the Makefile's strict `-std=c11 -Wall -Wextra -pedantic`
flags. No package runs live Wayland lock tests in CI; `--dump-ppm` and
non-graphical tests are the default self-tests.
