# ly-screensaver

A very small TUI screen locker/saver that looks like the
[ly](https://github.com/fairyglade/ly) greeter.

> Inspired by ly, the TUI display manager by fairyglade and contributors.
> This project is not affiliated with or endorsed by ly; it only borrows
> the stark centered-box aesthetic. Thanks to the ly authors for the design.

```
        ┌──────────────────────────────────────┐
        │  login: chand                        │
        │  password: ****                       │
        │  session: xfce                       │
        │  authentication error                │
        │  F1 shutdown  F2 reboot  F7 show     │
        └──────────────────────────────────────┘
```

## Features

- Centered box, white on black, `input_len 34` with `2x1` margins,
  matching stock `ly` (`/etc/ly/config.ini`: `blank_box=true`,
  `asterisk=*`, `animation=none`, no clock).
- Two backends sharing one layout:
  - `--tty`: termbox2 fullscreen for TTY development.
  - `-root` / `-window-id`: minimal X11 for `xfce4-screensaver`
    (xscreensaver-compatible flags, `fixed` font, no GTK dependency).
- Real locking via PAM (`xfce4-screensaver`, fallback `login`).
  Success exits 0; nothing else dismisses the locker.
- Safe defaults: `F1`/`F2` report `disabled in saver`,
  `F7` toggles password visibility, `Esc` clears the message,
  passwords are `mlock()`ed and wiped, `SIGTERM`/`SIGINT` handled.

## Requirements

- C11 compiler (`cc`/`gcc`), `make`
- `libX11` headers, `libpam` headers
- `termbox2.h` is vendored under `vendor/` (MIT, see header)

## Build

```sh
make
./ly-screensaver --help
./ly-screensaver --tty   # needs a real TTY; Ctrl-C exits (test only)
```

Strict build (what CI should run):

```sh
cc -std=c11 -Wall -Wextra -pedantic -D_POSIX_C_SOURCE=200809L \
  $(pkg-config --cflags xft) \
  -o ly-screensaver src/main.c -lX11 -lpam $(pkg-config --libs xft)
```

Bigger/smaller text (X11 only; TTY size follows the terminal font):

```sh
ly-screensaver -root --font-size 26
ly-screensaver -root --font monospace --font-size 18
```

## Install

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

| ly (`/etc/ly/config.ini`) | ly-screensaver           |
| ------------------------- | ------------------------ |
| `input_len = 34`          | `INPUT_LEN 34`           |
| `margin_box_h/v = 2 / 1`  | `MARGIN_H/V`             |
| `fg/border = white`       | X11 white / termbox WHITE|
| `bg = transparent`        | black                    |
| `asterisk = *`            | `*` mask                 |
| `animation/clock/bigclock`| none (not implemented)   |
| `clear_password = false`  | password kept on failure |
| `show_password_key = F7`  | toggles mask             |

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
