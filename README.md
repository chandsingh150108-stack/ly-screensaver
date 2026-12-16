# ly-screensaver

A standalone TUI screen locker that looks exactly like the
[ly](https://github.com/fairyglade/ly) greeter. No desktop environment
or screensaver daemon required: just X11 or Wayland, PAM and a console font.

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
- Three backends sharing one layout:
  - `--tty`: termbox2 fullscreen for TTY development.
  - `-root` / `-window-id`: minimal X11 fullscreen lock
    (no GTK/Xft/screensaver-daemon dependency).
  - `--wayland`: native Wayland lock via `ext-session-lock-v1`
    (Sway, Hyprland, Wayfire, niri, ...), software-rendered shm.
- Real locking via PAM (own `ly-screensaver` service, installed to
  `/etc/pam.d/`, fallback `login` only when that service file is not
  installed). Authentication runs asynchronously in a short-lived helper
  process (30 s timeout), so the lock screen stays responsive. Success
  exits 0; nothing else dismisses the locker.
- Functional function keys just like ly: `F1` shuts down, `F2` reboots
  (`systemctl --no-ask-password`, falling back to `loginctl` and
  `shutdown`), `F5`/`F6` decrease/increase brightness in 10% steps
  (`brightnessctl`, with a `/sys/class/backlight` fallback), and `F7`
  toggles password visibility. Helper commands are bounded by a 5 s
  timeout; failures show `failed to ...` on the info line and log the
  detailed reason to stderr. `Esc` clears the message. Passwords are
  `mlock()`ed and wiped; `SIGTERM`/`SIGINT` are handled promptly in all
  backends.
- One deliberate difference: the bottom-left line reads
  `ly-screensaver <version>` instead of `Ly version <version>`.
  Everything else (positions, labels, hints, colors, glyphs) matches.

## Requirements

- C11 compiler (`cc`/`gcc`), `make`
- `libX11` headers, `libpam` headers, `zlib` (reads `.psf.gz`)
- For Wayland: `wayland-client`, `wayland-protocols`, `xkbcommon`,
  `wayland-scanner` (auto-detected; `make WAYLAND=0` to skip)
- `termbox2.h` is vendored under `vendor/` (MIT, see header)
- An 8x16 Linux console font, e.g.
  `/usr/share/kbd/consolefonts/default8x16.psfu.gz` (package `kbd`);
  fonts with a different cell height are rejected
- Optional: `brightnessctl` for the `F5`/`F6` brightness keys (a
  sysfs backlight fallback is used when it is absent)

## Build

```sh
make
./ly-screensaver --help
./ly-screensaver --tty   # needs a real TTY; Ctrl-C exits (test only)
```

Strict build (what CI should run):

```sh
cc -std=c11 -Wall -Wextra -pedantic -D_POSIX_C_SOURCE=200809L \
  -o ly-screensaver src/main.c src/shared.c -lX11 -lpam -lz
```

Wayland objects and protocol code are generated into `gen/` (git-ignored)
when the Wayland toolchain is present.

Use a different console font (default follows `/etc/vconsole.conf`):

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
one). Locking uses `ext-session-lock-v1`, so the compositor must
support it (Sway, Hyprland, Wayfire, niri and other wlroots-based
compositors do; GNOME does not). Multi-output is handled: one lock
surface per output, same pixels everywhere.

Wayland notes and limits:

- No key repeat yet; every physical press is one event.
- HiDPI outputs render at scale 1 (small but crisp) for now.
- `--dump-ppm out.ppm [WxH]` renders the lock screen without any
  display server; CI compares it pixel-for-pixel against the console
  font, exactly like the X11 `XGetImage` check.

Options: `--session NAME` changes the session label (default `xfce`),
`--consolefont PATH` overrides the console-font lookup, which covers
`/usr/share/kbd/consolefonts` (Arch/Fedora/Gentoo) and
`/usr/share/consolefonts` (Debian/Ubuntu). The console font must be an
8x16 PSF/PSFU (plain or gzipped); other glyph heights are rejected with
an error instead of rendering out of bounds.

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
