# ly-screensaver

A standalone TUI screen locker that looks exactly like the
[ly](https://github.com/fairyglade/ly) greeter. No desktop environment
or screensaver daemon required: just X11 or Wayland, PAM and an 8x16
console font (a built-in fallback is included).

> Inspired by ly, the TUI display manager by fairyglade and contributors.
> This project is not affiliated with or endorsed by ly; it only borrows
> the stark centered-box aesthetic. Thanks to the ly authors for the design.

![ly-screensaver lock screen](screenshot.png)

Close-up (2x) of the box, blitted from `default8x16`:

![box close-up](screenshot-box.png)

Pixel-for-pixel the ly greeter with stock `/etc/ly/config.ini`:
47x9 inner box (49x11 with borders), same rows, same corner hints,
same version line position. The X11 and Wayland backends blit glyphs
straight from your console font (`/etc/vconsole.conf` `FONT`, here
`default8x16`), so letterforms and 8x16 metrics are identical to the
TTY greeter.
Verified by rendering into a test window, reading it back with
`XGetImage`, and comparing every border/label pixel against the font
file: bit-identical.

## Features

- Centered box, white on black, `input_len 34` with `2x1` margins,
  matching stock `ly` (`/etc/ly/config.ini`: `blank_box=true`,
  `asterisk=*`, `animation=none`, no clock).
- Backends sharing one layout:
  - `--tty`: termbox2 fullscreen for TTY development.
  - `-root` / `-window-id`: optional minimal X11 fullscreen lock
    (no GTK/Xft/screensaver-daemon dependency).
  - `--wayland`: native Wayland lock via `ext-session-lock-v1`
    (Sway, Hyprland, Wayfire, niri, ...), software-rendered shm.
  - `--delegate`: opt-in handoff to the desktop's own native lock (GNOME
    ScreenSaver via `gdbus`, or `loginctl lock-session`).
- Real locking via PAM (own `ly-screensaver` service, installed to
  `/etc/pam.d/`, fallback `login` only when that service file is not
  installed). Authentication runs asynchronously in a short-lived helper
  process (30 s timeout), so the lock screen stays responsive. Success
  exits 0; nothing else dismisses the locker.
- Functional function keys just like ly: `F1` shuts down, `F2` reboots
  (`systemctl --no-ask-password`, falling back to `loginctl`, `shutdown`
  and generic `poweroff`/`reboot`), `F5`/`F6` decrease/increase brightness
  in 10% steps (`brightnessctl`, with a `/sys/class/backlight` fallback),
  and `F7` toggles password visibility. `--poweroff-cmd PATH` and
  `--reboot-cmd PATH` replace the built-in power chain with a user helper.
  Helper commands are bounded by a 5 s timeout; failures show
  `failed to ...` on the info line and log each detailed reason to
  stderr. `Esc` clears the message. Passwords are `mlock()`ed and wiped;
  `SIGTERM`/`SIGINT` are handled promptly in all backends.
- One deliberate difference: the bottom-left line reads
  `ly-screensaver <version>` instead of `Ly version <version>`.
  Everything else (positions, labels, hints, colors, glyphs) matches.

## Requirements

- C11 compiler (`cc`/`gcc`), `make`
- `libpam` headers, `zlib` (reads `.psf.gz`)
- Optional X11 backend: `libX11` headers/libs (auto-detected; use
  `make X11=0` for a Wayland/TTY-only build, `X11=1` to require it)
- Optional Wayland backend: `wayland-client`, `wayland-protocols`,
  `xkbcommon`, `wayland-scanner` (auto-detected; `WAYLAND=0`/`1`)
- `termbox2.h` is vendored under `vendor/` (MIT, see header)
- Console font: uses `/etc/vconsole.conf` `FONT=` / distro dirs when
  available, else the embedded 8x16 fallback (`default8x16` from `kbd`).
  Only 8x16 PSF/PSFU fonts are accepted; other heights are rejected.
- Optional: `brightnessctl` for the `F5`/`F6` brightness keys (a
  sysfs backlight fallback is used when it is absent)

## Packaging and distro integration

- **Nix / NixOS:** top-level `flake.nix` and `default.nix` provide the
  package, overlay and `programs.ly-screensaver` NixOS module (installs
  the package and `/etc/pam.d/ly-screensaver`).
- **Void Linux:** `packaging/void/template` is a ready-to-use xbps-src
  template.
- **Gentoo:** `packaging/gentoo/ly-screensaver-0.5.0.ebuild` plus
  `Manifest` provide a local overlay ebuild with `X` and `wayland` USE
  flags.

See [packaging/README.md](packaging/README.md) for install commands and
distro-specific notes. The release source tarball used by distro packages
is the `v0.5.0` git tag.

## Build

```sh
make
./ly-screensaver --help
./ly-screensaver --tty   # needs a real TTY; Ctrl-C exits (test only)
```

Build matrix (all strict `-Wall -Wextra -pedantic`):

```sh
make                    # auto-detect X11 and Wayland
make X11=0              # Wayland + TTY, no libX11 dependency
make WAYLAND=0          # X11 + TTY
make X11=0 WAYLAND=0    # TTY/self-test only, no display libraries
```

Strict direct build of the portable core/TTY/self-test flavor (no X11 or
Wayland; full backends are built through `make`):

```sh
cc -std=c11 -Wall -Wextra -pedantic -D_POSIX_C_SOURCE=200809L \
  -o ly-screensaver src/main.c src/shared.c src/signals.c \
  src/builtin_font.c -lpam -lz
```

Wayland objects and protocol code are generated into `gen/` (git-ignored)
when the Wayland toolchain is present.

Use a different console font (default follows `/etc/vconsole.conf`, then
the embedded fallback):

```sh
ly-screensaver -root --consolefont /usr/share/kbd/consolefonts/latarcyrheb-sun16.psfu.gz
```

## Use standalone

```sh
sudo make install   # binary to /usr/local/bin, PAM to /etc/pam.d/
```

or user-local (PAM falls back to the `login` service, no root needed):

```sh
mkdir -p ~/.local/bin && cp ly-screensaver ~/.local/bin/
```

Safe test (auto-exits after 10s even if you do nothing):

```sh
timeout 10 ly-screensaver -root
```

Lock for real:

```sh
ly-screensaver -root   # fullscreen; unlock with password + Enter
```

On XFCE, route the lock key to it (example):

```sh
xfconf-query -c xfce4-session -p /general/LockCommand \
  -s "$HOME/.local/bin/ly-screensaver -root" --create -t string
# then disable the old daemon:
xfce4-screensaver-command --exit
mkdir -p ~/.config/autostart
cp /etc/xdg/autostart/xfce4-screensaver.desktop ~/.config/autostart/
echo "Hidden=true" >> ~/.config/autostart/xfce4-screensaver.desktop
```

`xflock4` (`Ctrl+Alt+L`) then locks with the ly box. Unlock with your
login password + `Enter`. `F1` shuts down, `F2` reboots, `F5`/`F6`
adjust brightness, and `F7` reveals the password.

## Use on Wayland

```sh
ly-screensaver --wayland   # fullscreen lock on every output
```

The backend is picked automatically: Wayland when `WAYLAND_DISPLAY`
is set, X11 otherwise (`--tty`/`-root`/`-window-id`/`--wayland` force
one; an X11-less build reports an explicit error instead of falling into
test mode). Locking uses `ext-session-lock-v1`, so the compositor must
support it (Sway, Hyprland, Wayfire, niri and other wlroots-based
compositors do; GNOME/Mutter does not). Multi-output is handled: one
lock surface per output, same pixels everywhere.

If `ext-session-lock-v1` is unavailable, `ly-screensaver --wayland`
refuses to start (never an insecure overlay) and prints the detected
desktop/session. On GNOME/Mutter or similar, use the desktop's native
lock explicitly:

```sh
ly-screensaver --delegate   # GNOME ScreenSaver via gdbus, or loginctl lock-session
```

`--delegate` uses the desktop's own lock UI, not the ly box; it refuses
to combine with other backend options and never runs implicitly.

Wayland notes and limits:

- No key repeat yet; every physical press is one event.
- HiDPI outputs render at scale 1 (small but crisp) for now.
- `--dump-ppm out.ppm [WxH]` renders the lock screen without any
  display server; CI compares it pixel-for-pixel against the console
  font, exactly like the X11 `XGetImage` check.

Options: `--session NAME` changes the session label (default `xfce`),
`--consolefont PATH` overrides the console-font lookup, which covers
`/usr/share/kbd/consolefonts` (Arch/Fedora/Gentoo) and
`/usr/share/consolefonts` (Debian/Ubuntu). An invalid explicit font
fails; otherwise a non-8x16/missing system font falls back to the
embedded 8x16 font. `LY_SCREENSAVER_FONT_DIRS=dir1:dir2` overrides the
font search directories (useful for tests or custom distributions).

## Compatibility and limits

- **Works on Linux distros** with PAM and either X11 or a Wayland
  compositor implementing `ext-session-lock-v1`, on systemd or another
  init. The embedded font means no system console font is required.
- **Wayland without `ext-session-lock-v1` (notably GNOME/Mutter):** no
  secure ly-styled lock is possible; use `--delegate` (native desktop
  UI), an X11 session, or the compositor's own lock shortcut.
- **Non-systemd without elogind and with root-only shutdown:** power
  keys cannot bypass OS permissions. Configure polkit/sudoers or pass a
  helper via `--poweroff-cmd PATH` / `--reboot-cmd PATH` (for example a
  user-owned wrapper invoking `sudo -n /sbin/poweroff`); otherwise F1/F2
  report failure and locking still works.
- **Non-Linux Unix (BSD/macOS):** not supported; console font paths,
  backlight sysfs, power helpers and PAM config locations are Linux
  oriented.

## Power keys on non-systemd systems

`F1`/`F2` try `systemctl --no-ask-password poweroff|reboot`,
`loginctl poweroff|reboot` (systemd or elogind), `shutdown -h|-r now`,
then generic `poweroff`/`reboot`. On systems where only root may shut
down, an unprivileged locker cannot override that policy. If you have an
admin-approved wrapper, point the keys at it (direct exec, no shell):

```sh
cat > ~/.local/bin/ly-poweroff <<'EOF'
#!/bin/sh
exec sudo -n /sbin/poweroff
EOF
chmod +x ~/.local/bin/ly-poweroff
ly-screensaver --poweroff-cmd "$HOME/.local/bin/ly-poweroff"
# --reboot-cmd works the same way for F2
```

`--poweroff-cmd`/`--reboot-cmd` replace the built-in chain and must be a
single executable path; use a wrapper script if you need arguments.
Failures from every built-in candidate are logged to stderr. Do not make
locker helpers setuid.

## Configuration mapping

| ly (`/etc/ly/config.ini`) | ly-screensaver                    |
| ------------------------- | --------------------------------- |
| `input_len = 34`          | `INPUT_LEN 34`, 47x9 inner box    |
| `margin_box_h/v = 2 / 1`  | `MARGIN_H/V`, 49x11 with borders  |
| `fg/border = white`       | console white on black            |
| `bg = transparent`        | black                             |
| `asterisk = *`            | `*` mask                          |
| `animation/clock/bigclock`| none (matches your config)        |
| `clear_password = false`  | password kept on failure          |
| `show_password_key = F7`  | toggles mask                      |
| `hide_key_hints = false`  | corner hints line, top-left       |
| `hide_version_string=false`| version line, bottom-left        |
| `FONT=default8x16`        | same `.psfu.gz` blitted verbatim  |

## Security notes

- Never run the X11 locker as root; it grabs keyboard/pointer fullscreen.
- Passwords live only in RAM, are `mlock()`ed best-effort, and are wiped
  on auth, exit, and signal.
- `sudo make install` drops in `/etc/pam.d/ly-screensaver` (auth +
  account against the `login` stack). Without it, the `login` service
  is used directly; a wrong password is never retried against both
  stacks.
- PAM runs in a short-lived helper process with a 30 s alarm; external
  power/brightness helpers are killed after 5 s if they hang. Their
  stdout/stderr is discarded and the final failure reason is logged to
  the locker's stderr.

## License

GPL-2.0-only, see [LICENSE](LICENSE). `vendor/termbox2.h` remains MIT
under its own header and is compatible with GPL-2.0 distribution.
The embedded fallback font is `default8x16.psfu` from kbd 2.10.0
(GPL-2.0-or-later, redistributed under GPL-2.0 terms; see
`data/fonts/README`).
