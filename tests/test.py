#!/usr/bin/env python3
"""Runs dcsaver in a pseudo terminal and checks what it sends.

usage: test.py PROGRAM

Best used with "make debug", which adds the address and undefined behaviour
sanitizers. The terminal emulator below is strict: it fails on anything that
dcsaver is not supposed to send, and on writing outside the screen.
"""
import fcntl
import os
import pty
import re
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time

PROGRAM = os.path.abspath(sys.argv[1])
THEMES = ["drift", "matrix", "snow", "fire", "stars", "life", "storm",
          "aquarium", "aurora", "pond", "fireflies", "lanterns",
          "glitch"]
ENV = {"TERM": "xterm-256color", "LANG": "C.UTF-8", "TZ": "UTC",
       "PATH": os.environ["PATH"], "USER": "tester"}
END = b"\x1b[?7h\x1b[?25h\x1b[?1049l"
failures = 0


def check(name, good, details=""):
    global failures
    failures += not good
    print("ok  " if good else "FAIL", name, "" if good else details, flush=True)


class Session:
    """dcsaver in a terminal of the given size."""

    def __init__(self, size, args, env=None):
        self.cols, self.rows = size
        self.cells = {}
        self.pens = {}  # the color of each character
        self.pen = ""
        self.colors = set()
        self.x = self.y = 0
        self.raw = self.left = b""
        self.status = None
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            time.sleep(0.05)  # until the size is set
            os.execve(PROGRAM, ["dcsaver", *args], {**ENV, **(env or {})})
        self.resize(*size)

    def resize(self, cols, rows):
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, cols, 0, 0))

    def read(self, seconds, parse=True):
        end = time.time() + seconds
        while time.time() < end:
            if select.select([self.fd], [], [], 0.02)[0]:
                try:
                    data = os.read(self.fd, 1 << 16)
                except OSError:
                    break
                self.raw += data
                if parse:
                    self.parse(data)
        return self

    def parse(self, data):
        data = self.left + data
        while data:
            escape = re.match(rb"\x1b\[([?0-9;]*)([HCDJmhl])", data)
            if escape:
                self.escape(escape[1].decode(), escape[2])
                data = data[escape.end():]
            elif data[0] == 27:
                assert len(data) < 40, data[:40]
                break  # the rest has not arrived
            elif data[0] in b"\n\r\b":
                self.y += data[0] == 10
                self.x = {10: self.x, 13: 0, 8: self.x - 1}[data[0]]
                assert self.x >= 0 and self.y < self.rows, "outside"
                data = data[1:]
            else:
                size = 1 if data[0] < 0x80 else 2 if data[0] < 0xe0 else 3
                if len(data) < size:
                    break
                char = data[:size].decode()
                assert char >= " ", repr(char)
                assert self.x < self.cols and self.y < self.rows, "outside"
                self.cells[self.y, self.x] = char
                self.pens[self.y, self.x] = self.pen
                self.x += 1
                data = data[size:]
        self.left = data

    def escape(self, args, command):
        if command == b"H":
            self.y, self.x = (int(n) - 1 for n in (args + ";1").split(";")[:2])
        elif command == b"C":
            self.x += int(args or 1)
        elif command == b"D":
            self.x -= int(args or 1)
        elif command == b"J":
            self.cells = {}
        elif command == b"m" and args != "0":
            self.colors.add(args)
            color = re.match(r"38;5;\d+|38;2;\d+;\d+;\d+|[39]\d(?=;|$)", args)
            self.pen = color[0] if color else self.pen

    def screen(self):
        return "\n".join("".join(self.cells.get((y, x), " ")
                                 for x in range(self.cols))
                         for y in range(self.rows))

    def pens_of(self, pattern):
        """The colors that the text matching this has on the screen."""
        found = re.search(pattern, self.screen())
        return {self.pens[divmod(i, self.cols + 1)]
                for i in range(*found.span())} if found else set()

    def finish(self, how=b"q"):
        """End it with a key or a signal; returns the exit status."""
        if isinstance(how, bytes):
            os.write(self.fd, how)
        else:
            os.kill(self.pid, how)
        end = time.time() + 5
        while time.time() < end:
            self.read(0.02, parse=False)
            time.sleep(0.01)  # read() returns at once when it has closed
            pid, status = os.waitpid(self.pid, os.WNOHANG)
            if pid:
                os.close(self.fd)
                return status
        os.kill(self.pid, signal.SIGKILL)
        os.waitpid(self.pid, 0)
        os.close(self.fd)
        return "does not end"


def run(*args, env=None):
    """dcsaver without a terminal."""
    return subprocess.run([PROGRAM, *args], env={**ENV, **(env or {})},
                          stdin=subprocess.DEVNULL, capture_output=True,
                          text=True, start_new_session=True, check=False)


def show(*args, size=(80, 24), env=None, seconds=0.7):
    session = Session(size, args, env).read(seconds)
    return session, session.finish()


# every theme in odd sizes, then with random sizes while it runs
for theme in THEMES:
    bad = []
    for size in (1, 1), (2, 1), (3, 2), (9, 3), (20, 5), (80, 24), (300, 90):
        for words in ["x"], ["a-long.host-name.example.com"], ["--only-clock"]:
            session, status = show("-f30", "-t", theme, *words, size=size,
                                   seconds=0.4)
            if status != 0 or END not in session.raw:
                bad.append((size, words, status, session.raw[-200:]))
    check(theme + " in all sizes", not bad, bad[:2])

    session = Session((80, 24), ["-f30", "-t", theme, "--seconds", "build-box"])
    for i in range(20):
        session.read(0.06, parse=False)
        session.resize(1 + i * 37 % 200, 1 + i * 23 % 60)
    check(theme + " while resizing", session.finish() == 0)

# endings
for name, how in {"a key": b"x", "Ctrl-C": b"\x03", "SIGTERM": signal.SIGTERM,
                  "SIGHUP": signal.SIGHUP}.items():
    session = Session((80, 24), ["hello"]).read(0.5)
    check("ends with " + name, session.finish(how) == 0 and END in session.raw)
session = Session((80, 24), ["-s", "-t", "drift", "hello"]).read(0.5)
for key in b"\x1b[C", b"\x1b[C", b"\x1b[D":
    os.write(session.fd, key)
    session.read(0.3)
check("arrow keys switch themes", session.finish() == 0 and
      b"matrix 80x24:" in session.raw, session.raw[-200:])

CLOCK = r"\d\d:\d\d"

# the colors of the theme before must not stay on the screen
for name, env in {"true color": {"COLORTERM": "truecolor"}, "256 colors": {},
                  "16 colors": {"TERM": "linux"}}.items():
    bad = []
    for i, theme in enumerate(THEMES):
        fresh = Session((80, 24), ["-t", theme, "hello"], env)
        later = Session((80, 24), ["-t", THEMES[i - 1], "hello"], env)
        good = fresh.read(0.3).pens_of(CLOCK)
        later.read(0.1)
        os.write(later.fd, b"\x1b[C")
        seen = later.read(0.3).pens_of(CLOCK)
        if len(good) != 1 or seen != good:
            bad.append((theme, good, seen))
        if fresh.finish() or later.finish():
            bad.append((theme, "does not end well"))
    check("all colors change with the theme in " + name, not bad, bad)

# the line below the text
DATE = r"[A-Z][a-z]{2} \d\d [A-Z][a-z]{2}"
UPTIME = r"(\d+d \d+h|\d+h \d+m|\d+m)"
for args, pattern in {
        (): DATE + "  " + CLOCK + " ",
        ("--no-date",): CLOCK + " ",
        ("--seconds",): DATE + "  " + CLOCK + r":\d\d ",
        ("--12h",): DATE + r"  \d{1,2}:\d\d [AP]M ",
        ("--12h", "--seconds"): DATE + r"  \d{1,2}:\d\d:\d\d [AP]M ",
        ("--load",): CLOCK + r"  load \d+\.\d+ ",
        ("--uptime",): CLOCK + "  up " + UPTIME + " ",
        ("--only-clock",): " " + DATE + " ",
        ("--only-clock", "--12h"): "[AP]M  " + DATE + " ",
        ("--only-clock", "--no-date", "--load"): r"  load \d+\.\d+ ",
}.items():
    session, status = show("-t", "drift", *args)
    check("line with " + (" ".join(args) or "no options"), status == 0 and
          re.search(pattern, session.screen()), session.screen())
session = Session((80, 24), ["-t", "drift", "--seconds"]).read(0.5)
before = re.search(CLOCK + r":\d\d", session.screen())[0]
after = re.search(CLOCK + r":\d\d", session.read(2.2).screen())[0]
check("the seconds run", session.finish() == 0 and before != after)

# colors and characters
for name, args, env, good in [
        ("256 colors", [], {}, lambda c: any("8;5;" in x for x in c)),
        ("true color", [], {"COLORTERM": "truecolor"},
         lambda c: any("8;2;" in x for x in c)),
        ("16 colors", [], {"TERM": "linux"},
         lambda c: c and not any("8;" in x for x in c)),
        ("NO_COLOR", [], {"NO_COLOR": "1"}, lambda c: not c)]:
    for theme in THEMES:
        session, status = show("-t", theme, *args, "hello", env=env)
        if status != 0 or not good(session.colors):
            check(name + " in " + theme, False, session.colors)
            break
    else:
        check(name, True)
session, status = show("-t", "fire", "hello", size=(120, 30))
seen = {int(x) for args in session.colors for x in re.findall("8;5;(\\d+)", args)}
check("fire can be read in tmux with 8 colors", status == 0 and
      seen & set(range(226, 231)) and not seen & set(range(215, 226)), seen)

# colors shared by the dc programs
with tempfile.TemporaryDirectory() as home:
    os.mkdir(home + "/dc")
    env = {"XDG_CONFIG_HOME": home, "COLORTERM": "truecolor"}
    plain = {}
    for theme in "drift", "stars", "life", "fire":
        plain[theme] = show("-t", theme, "hello", env=env)[0].colors
    with open(home + "/dc/config", "w") as f:
        f.write("theme = nord\n")
    for theme in "drift", "stars", "life":
        session, status = show("-t", theme, "hello", env=env)
        check("shared colors in " + theme, status == 0 and
              not any("8;2;140;153;179" in x for x in plain[theme]) and
              any("8;2;140;153;179" in x for x in session.colors), session.colors)
    session, status = show("-t", "fire", "hello", env=env)
    check("fire keeps its colors", status == 0 and
          any("8;2;215;135;60" in x for x in session.colors))
    session, status = show("-t", "drift", "--palette", "default", "hello", env=env)
    check("--palette goes first", status == 0 and
          any("8;2;150;150;150" in x for x in session.colors))
    with open(home + "/dc/config", "w") as f:
        f.write("theme = snow\ncolor = 256\n")
    session, status = show("-t", "stars", "hello", env=env)
    check("shared color mode", status == 0 and any("8;5;" in x for x in session.colors)
          and not any("8;2;" in x for x in session.colors))
session, status = show("-t", "snow", "--ascii", "hello")
check("--ascii", status == 0 and session.screen().isascii())
for words in "a\x1b]0;x\x07", "\u20ac\U0001f600", "\x9b31m", "\xc5\xc4\xd6":
    session, status = show("-t", "drift", words)
    check("text %r" % words, status == 0)

# command line and DCSAVER_OPTS
check("--help", run("--help").returncode == 0 and
      all(theme in run("--help").stdout for theme in THEMES))
version = run("--version").stdout.split()[-1]
check("the manual is up to date", version in open(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "../dcsaver.1")).readline())
for args in (["-t", "x"], ["-f", "0"], ["-f", "31"], ["-c", "x"], ["-d", ""],
             ["--color", "red"], ["--palette", "x"], ["--bogus"], ["--only-clock", "text"],
             ["--lock", "-d", "5"]):
    result = run(*args)
    check("rejects " + " ".join(args), result.returncode == 2 and
          result.stderr and not result.stdout, result)
for value in "-t x", "--bogus", "'open":
    result = run("-V", env={"DCSAVER_OPTS": value})
    check("rejects DCSAVER_OPTS=" + value, result.returncode == 2 and
          "DCSAVER_OPTS" in result.stderr, result)
check("needs a terminal", "ssh -t" in run("x").stderr)
session, status = show("-s", env={"DCSAVER_OPTS": "-t snow --no-date 'a  b'"})
check("DCSAVER_OPTS", status == 0 and b"snow 80x24:" in session.raw and
      not re.search(DATE, session.screen()))
session, status = show("-s", "-t", "stars", env={"DCSAVER_OPTS": "-t snow"})
check("the command line wins", b"stars 80x24:" in session.raw)
for name in "TMUX", "STY":
    result = run("--lock", env={name: "x"})
    check("does not lock with " + name, result.returncode == 1 and
          "cannot lock" in result.stderr, result)
    for key in b"l", b"L":
        session = Session((80, 24), ["-t", "drift", "x"], {name: "x"}).read(0.5)
        os.write(session.fd, key)
        told = "Not locked: the keys of tmux" in session.read(0.5).screen()
        check("%s tells that it does not lock with %s" % (key, name),
              told and session.finish() == 0, session.screen())

print("%d failed" % failures if failures else "all passed")
sys.exit(failures > 0)
