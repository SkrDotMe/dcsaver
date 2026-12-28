# dcsaver

A lightweight terminal screensaver for Linux, written in plain C. It shows the
host name, or any text you give it, in large letters with thirteen animated themes,
and the user name, the date and the time below it. It works well over SSH and
needs nothing but libc.

| | | |
|---|---|---|
| ![drift](screenshots/drift.png) | ![matrix](screenshots/matrix.png) | ![snow](screenshots/snow.png) |
| ![fire](screenshots/fire.png) | ![stars, with a large clock](screenshots/only-clock.png) | ![life](screenshots/life.png) |
| ![storm](screenshots/storm.png) | ![aquarium](screenshots/aquarium.png) | ![aurora, with load and uptime](screenshots/aurora.png) |
| ![pond](screenshots/pond.png) | ![fireflies](screenshots/fireflies.png) | ![lanterns](screenshots/lanterns.png) |
| ![glitch](screenshots/glitch.png) | | |

Screenshots from Windows Terminal. First row: `drift`, `matrix`, `snow`; second
row: `fire`, `stars` with `--only-clock`, `life`; third row: `storm`, `aquarium`,
`aurora` with `--load --uptime`; fourth row: `pond`, `fireflies`, `lanterns`; last row:
`glitch`.

## Download

The [releases](https://github.com/SkrDotMe/dcsaver/releases) have static binaries
for x86-64 and ARM64. They run on any Linux distribution: unpack the archive and
copy `dcsaver` to a directory in your `PATH`.

## Build

You need a C compiler and make.

```sh
make
sudo make install          # optional, installs to /usr/local
```

This also installs the manual (`man dcsaver`) and the completion for bash.

`make static` builds a single file without any shared libraries. You can copy it
to other Linux machines with the same processor architecture. `make test` runs
the tests and needs Python 3.

### Optional: libraries for the debug build

**You can skip this.** Building with `make`, installing and using dcsaver do not need it.
Only `make debug`, a build for developers, uses AddressSanitizer and
UndefinedBehaviorSanitizer, which look for memory errors. If the linker then says
`cannot find libasan.so`, install them:

| System | Command |
|---|---|
| Fedora, RHEL, Rocky, Alma | `sudo dnf install libasan libubsan` |
| Debian, Ubuntu | `sudo apt install build-essential`, which has them |

## Usage

```sh
dcsaver                             # host name, random theme
dcsaver -t fire                     # choose a theme
dcsaver -t snow "Back at 14:30"     # your own text
dcsaver --only-clock                # large clock with the date below it
dcsaver --load --uptime             # also show the state of the machine
dcsaver --lock                      # ends only with your password
dcsaver -c 10                       # next theme every 10 minutes
dcsaver --no-user --no-date --no-clock   # only the large text
ssh -t server dcsaver               # run it on another machine
```

Any key ends it (but see `--lock`), except that the left and right arrow keys
switch themes and `L` [locks it](#locking). The `-t` of ssh is needed when you
start dcsaver directly, because it needs a terminal.

| Theme | |
|---|---|
| `drift` | bounces around and changes color at every edge |
| `matrix` | falling characters uncover the text |
| `snow` | snow gathers on the letters |
| `fire` | the letters burn |
| `stars` | a flight through space |
| `life` | Conway's game of life grows out of the text |
| `storm` | rain and lightning |
| `aquarium` | fish swim behind the letters |
| `aurora` | northern lights |
| `pond` | koi, water lilies and slow ripples |
| `fireflies` | a meadow in a summer night |
| `lanterns` | paper lanterns rise over a lake |
| `glitch` | a bad signal tears the letters |

| Option | |
|---|---|
| `-t`, `--theme NAME` | theme, or `random` (the default) |
| `-c`, `--cycle MIN` | switch to the next theme every MIN minutes |
| `-f`, `--fps N` | frames per second, 1-30; lower is slower and uses less power |
| `-d`, `--duration SEC` | end after SEC seconds |
| `-l`, `--lock` | end only with your password, see [Locking](#locking) |
| `-s`, `--stats` | print the resources used at the end |
| `--only-clock` | show only the time, in large letters, and the date below it |
| `--no-clock` | do not show the time |
| `--no-date` | do not show the date |
| `--no-user` | do not show the user name |
| `--seconds` | show the seconds as well |
| `--12h` | show the time with AM and PM |
| `--load` | also show the load average of the last minute |
| `--uptime` | also show how long the machine has been running |
| `--cpu` | also show how much CPU dcsaver itself uses |
| `--color MODE` | `auto`, `true`, `256`, `16` or `none` |
| `--palette NAME` | the colors of `drift`, `stars` and `life`, see [Colors](#colors) |
| `--ascii` | do not use block characters |
| `--unicode` | use block characters whatever the locale is |
| `-h`, `--help` | show the help |
| `-V`, `--version` | show the version |

The letters are made as large as the terminal allows. Long texts are wrapped, and
if a text does not fit even then, it is shown in normal characters. The built-in
font covers ASCII and the accented letters of Latin-1, such as `äöåéñ`. Other
characters are shown as `?`.

Everything in the line below the text is about the machine dcsaver runs on, so
over SSH it is about the server. Set `TZ` to see the time of another zone, for
example `TZ=Europe/Helsinki dcsaver`. In a narrow terminal the date is left out
first, then the user name, the CPU use, the uptime and the load.

With `--cpu` the line also shows the CPU use of dcsaver, such as `cpu 0.07%`. It
is a percentage of one core, averaged over the last 5 seconds. The work of the
terminal and of ssh is not included.

In every theme the text changes its place at least once a minute, so it does not
burn in.

### Default options

Set `DCSAVER_OPTS` to use the same options every time, for example in
`~/.bashrc`:

```sh
export DCSAVER_OPTS="-t aurora --load --uptime"
```

Words can be quoted as in the shell. Options on the command line come later and
win, and `DCSAVER_OPTS= dcsaver` ignores the defaults once.

### Colors

`drift`, `stars` and `life` can take their colors from the themes that the dc programs
share, for example `--palette nord`; `dcsaver --help` lists them. The other themes show
something that has colors of its own, such as fire or fish, and do not change. The
background is always black.

If you make the optional file `~/.config/dc/config`, all dc programs that know it use
its settings, and dcsaver takes the palette from the theme there:

```ini
theme = nord
color = auto         # or none, 16, 256, true
ascii = no
```

This is the same as `--palette shared`. Other palettes go before it: `--palette default` brings the original colors back.

### Starting it automatically

tmux can start dcsaver when nobody has pressed a key for a while. Add this to
`~/.tmux.conf`:

```
set -g lock-after-time 300
set -g lock-command "dcsaver"
```

Without `--lock` any key but `L` ends dcsaver, so it does not protect your
session.

### Locking

With `--lock`, dcsaver ends only when you type the password of your user account
and press Enter. Press any key to see the prompt. Esc clears what you have typed,
and it is forgotten after 15 seconds without a key.

You can also lock dcsaver while it runs: press `L` or `l`. A message at the
bottom tells whether it worked. If it did not, the reason is there, and any other
key still ends dcsaver. Once it is locked, `--duration` no longer ends it.

After a wrong password you have to wait before you can try again: 2 seconds
after each of the first two, then 5, 10, 20 and 40 seconds, and 60 seconds after
every further one. The prompt counts the time down, and keys are ignored until
then.

Once it is unlocked, dcsaver prints how many attempts failed and when. The times
of the latest 20 are kept, in memory only:

```
dcsaver: 2 failed attempts to unlock:
  Fri 18 Dec  19:03:12
  Fri 18 Dec  19:03:20
```

The password is checked by `unix_chkpwd`, a small program that comes with PAM
and is found on most Linux distributions, so dcsaver needs no special rights. It
only knows local passwords, not those of LDAP, for example. dcsaver refuses to
start with `--lock`, and `L` does not lock it, if it can tell that the password
could not be checked, for example because you log in with an SSH key and your
account has no password.

It locks one terminal, not the whole session:

- In tmux or screen, their own keys would get around the lock, so dcsaver does
  not lock there. Let tmux lock its clients instead, with
  `set -g lock-command "dcsaver --lock"` in `~/.tmux.conf`. It then starts after
  `lock-after-time`, or at once with `tmux lock-client`. tmux redraws the screen
  right after unlocking; with `"dcsaver --lock; sleep 3"` you have time to read
  the failed attempts.
- It does not lock your desktop, your other terminals or other virtual consoles.
- Over SSH it protects the session on the server. Someone at your computer can
  still close the connection.
- Anyone who can already run commands as you, or as root, can end it, for example
  with `pkill dcsaver`. This is also the way out if you cannot unlock it.

## Resource usage

Measured for one minute per theme on x86-64 Ubuntu (WSL 2) with the text
`build-box` and 256 colors:

| | 80x24 | 200x50 |
|---|---|---|
| CPU, percent of one core | 0.04-0.07 % | 0.06-0.14 % |
| Wakeups per second | 5-10 | 5-10 |
| Terminal output, `fire` | 12 KB/s | 27 KB/s |
| Terminal output, other themes | 1-6 KB/s | 3-20 KB/s |
| Memory | 2.3 MB | 2.5 MB |

Your terminal emulator uses power to draw the output as well. For the least work
at both ends, choose `fireflies` or lower the frame rate, for example `-f 4`. Use
`dcsaver -s -d 60` to measure your own setup.

How it gets there:

- One thread sleeps in `ppoll()` between frames and runs at 5 to 10 frames per
  second. The kernel may delay it by up to 20 ms to combine wakeups.
- Only the cells that changed are sent, in a single write per frame. They are
  sorted by color and the cursor takes the shortest way between them, because
  escape sequences take more bytes than the characters.
- The themes are designed to change few cells. In `drift`, for example, the
  colors stay in place while the text moves over them, so only the edges of the
  letters are redrawn.
- Writes never block. If the connection is slow or stalled, dcsaver skips frames
  and sleeps until the terminal accepts output again.

## Terminal notes

- True color is used if `COLORTERM` says so, and otherwise 256 or 16 colors
  depending on `TERM`. SSH usually does not pass `COLORTERM` on; use
  `--color true` if your terminal supports it. `NO_COLOR` is respected.
- With 16 colors the letters have a single color instead of a blend. `TERM` is
  often just `screen` or `xterm` although the terminal has 256 colors; try
  `--color 256` then.
- Block characters are used when the locale is UTF-8, and plain ASCII otherwise.
  If your SSH session has no UTF-8 locale but your terminal supports it, use
  `--unicode`.
- The terminal is restored on exit, also when dcsaver is ended by a signal.

## License

[MIT](LICENSE)
