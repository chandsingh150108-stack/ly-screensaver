# ly-screensaver

A very small TUI screen locker/saver that looks like the
[ly](https://github.com/fairyglade/ly) greeter.

> Inspired by ly, the TUI display manager by fairyglade and contributors.
> This project is not affiliated with or endorsed by ly; it only borrows
> the stark centered-box aesthetic. Thanks to the ly authors for the design.

![ly-screensaver lock screen](screenshot.png)

```
F1 shutdown F2 reboot F6 increase brightness F5 decrease brightness F7 toggle password
                ┌───────────────────────────────────────────────┐
                │  chand                                        │
                │  x11      xfce                                │
                │  login    chand                               │
                │  password ****█                               │
                │                                               │
                │                                               │
                │                                               │
                └───────────────────────────────────────────────┘
ly-screensaver 0.3.0
```

Close-up (2x) of the box, blitted from `default8x16`:

![box close-up](screenshot-box.png)

Pixel-for-pixel the ly greeter with stock `/etc/ly/config.ini`:
47x9 inner box (49x11 with borders), same rows, same corner hints,
same version line position. The X11 backend blits glyphs straight from
your console font (`/etc/vconsole.conf` `FONT`, here `default8x16`),
so letterforms and 8x16 metrics are identical to the TTY greeter.
Verified by rendering into a test window, reading it back with
`XGetImage`, and comparing every border/label pixel against the font
file: bit-identical.

## Features

- Centered box, white on black, `input_len 34` with `2x1` margins,
  matching stock `ly` (`/etc/ly/config.ini`: `blank_box=true`,
  `asterisk=*`, `animation=none`, no clock).
- Two backends sharing one layout:
  - `--tty`: termbox2 fullscreen for TTY development.
  - `-root` / `-window-id`: minimal X11 for `xfce4-screensaver`
    (xscreensaver-compatible flags, real console-font blits,
    no GTK/Xft dependency).
- Real locking via PAM (`xfce4-screensaver`, fallback `login`).
  Success exits 0; nothing else dismisses the locker.
- Safe defaults: `F1`/`F2`/`F5`/`F6` report `disabled in saver`,
  `F7` toggles password visibility, `Esc` clears the message,
  passwords are `mlock()`ed and wiped, `SIGTERM`/`SIGINT` handled.
- One deliberate difference: the bottom-left line reads
  `ly-screensaver <version>` instead of `Ly version <version>`.
  Everything else (positions, labels, hints, colors, glyphs) matches.

## Requirements

- C11 compiler (`cc`/`gcc`), `make`
- `libX11` headers, `libpam` headers, `zlib` (reads `.psf.gz`)
- `termbox2.h` is vendored under `vendor/` (MIT, see header)
- A Linux console font, e.g.
  `/usr/share/kbd/consolefonts/default8x16.psfu.gz` (package `kbd`)

## Build

```sh
make
./ly-screensaver --help
./ly-screensaver --tty   # needs a real TTY; Ctrl-C exits (test only)
```

Strict build (what CI should run):

```sh
cc -std=c11 -Wall -Wextra -pedantic -D_POSIX_C_SOURCE=200809L \
  -o ly-screensaver src/main.c -lX11 -lpam -lz
```

Use a different console font (default follows `/etc/vconsole.conf`):

```sh
ly-screensaver -root --consolefont /usr/share/kbd/consolefonts/latarcyrheb-sun16.psfu.gz
```

## Use standalone (no xfce4-screensaver)

```sh
cp ly-screensaver ~/.local/bin/
timeout 10 ~/.local/bin/ly-screensaver -root  # safe test, auto-exits

# route XFCE locking to it
xfconf-query -c xfce4-session -p /general/LockCommand \
  -s "$HOME/.local/bin/ly-screensaver -root" --create -t string

# stop + disable the old daemon
xfce4-screensaver-command --exit
mkdir -p ~/.config/autostart
cp /etc/xdg/autostart/xfce4-screensaver.desktop ~/.config/autostart/
echo "Hidden=true" >> ~/.config/autostart/xfce4-screensaver.desktop
```

`xflock4` (`Ctrl+Alt+L`) now locks with the ly box. Unlock with your
login password + `Enter`. (`F1`/`F2`/`F5`/`F6` report `disabled in
saver` by design; `F7` reveals the password.)

## Use as an xfce4-screensaver theme

System-wide (saver + `PATH` + desktop entry):

```sh
sudo make install
```

User-local (no root; point `Exec` at your copy):

```sh
mkdir -p ~/.local/bin ~/.local/share/applications/screensavers
cp ly-screensaver ~/.local/bin/
sed 's|^Exec=.*|Exec=$HOME/.local/bin/ly-screensaver -root|' \
  data/xfce-ly-screensaver.desktop \
  > ~/.local/share/applications/screensavers/xfce-ly-screensaver.desktop
```

Then select **Ly Screensaver** in `xfce4-screensaver-preferences`
and test with:

```sh
xfce4-screensaver-command -a   # activate
xfce4-screensaver-command -q   # query state
```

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

- `xfce4-screensaver` already locks when `lock-enabled=true`. Keeping it
  on means two prompts (this saver, then the built-in unlock). Either keep
  both (defense in depth) or set `lock-enabled=false` and trust this PAM
  path only.
- Never run the X11 saver as root; it grabs keyboard/pointer fullscreen.
- Passwords live only in RAM, are `mlock()`ed best-effort, and are wiped
  on auth, exit, and signal.

## License

GPL-2.0-only, see [LICENSE](LICENSE). `vendor/termbox2.h` remains MIT
under its own header and is compatible with GPL-2.0 distribution.
