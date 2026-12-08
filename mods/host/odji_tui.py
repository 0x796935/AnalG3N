#!/usr/bin/env python3
"""odji_tui.py — a small curses UI over odji_ctl.py.

The TUI is a view; it never writes anything itself. Every action shells out
to `odji_ctl.py` with `--apply`, so the CLI remains the single implementation
and every write keeps its documented inverse.

Keys:
  ↑/↓ or j/k   move             enter/space  toggle the selected mod
  i            install          l            show logs
  r            refresh          q            quit
  ?            help

Minimum terminal: 80x24. Without curses (or on a too-small terminal) the TUI
degrades to a plain text list instead of crashing.

MIT, original code. Own hardware only.
"""
from __future__ import annotations

import curses
import json
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
CTL = HERE / "odji_ctl.py"
RISK_COLOUR = {"low": 1, "med": 2, "high": 3}

MIN_COLS, MIN_ROWS = 80, 24


def run_ctl(args: list[str], timeout: int = 180) -> tuple[int, dict | str]:
    cmd = [sys.executable, str(CTL)] + args
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    out = (r.stdout or "") + (r.stderr or "")
    try:
        return r.returncode, json.loads(r.stdout)
    except (json.JSONDecodeError, TypeError):
        return r.returncode, out


def fetch() -> tuple[dict | None, str, list[dict]]:
    rc, data = run_ctl(["list", "--json"])
    if isinstance(data, dict) and data.get("command") == "list":
        dev = data.get("device")
        label = "no device (manifest view)"
        if dev:
            label = f"{dev['name']}  model={dev['model']}  fw={dev.get('firmware') or '?'}  serial=SERIAL"
        return data, label, list(data.get("data", {}).get("mods", []))
    return None, "odji_ctl.py list failed", []


def toggle(mid: str) -> str:
    _, data = run_ctl(["list", "--json"])
    enabled = False
    if isinstance(data, dict):
        for m in data.get("data", {}).get("mods", []):
            if m.get("id") == mid:
                enabled = bool(m.get("enabled"))
                break
    action = "disable" if enabled else "enable"
    rc, out = run_ctl([action, mid, "--apply", "--json"])
    if rc != 0:
        return f"{action} {mid} failed (exit {rc})"
    return f"{action} {mid}: ok"


def install(mid: str) -> str:
    rc, out = run_ctl(["install", mid, "--apply", "--json"], timeout=900)
    if rc != 0:
        detail = out.get("error", {}).get("message") if isinstance(out, dict) else str(out)
        return f"install {mid} failed: {detail}"
    return f"install {mid}: ok (restart the UI to load it)"


def logs(mid: str | None) -> str:
    args = ["logs", "--json", "--lines", "20"]
    if mid:
        args += ["--mod", mid]
    rc, data = run_ctl(args)
    if rc != 0 or not isinstance(data, dict):
        return str(data)[-4000:]
    chunks = []
    for entry in data.get("data", {}).get("logs", []):
        chunks.append(f"== {entry['path']} ==\n{entry.get('content', '')}")
    return "\n\n".join(chunks) or "(no log output)"


def draw(stdscr, header: str, mods: list[dict], sel: int, status: str,
         scroll: int) -> int:
    stdscr.erase()
    h, w = stdscr.getmaxyx()
    stdscr.addnstr(0, 0, header[:w - 1], w - 1, curses.A_BOLD)
    stdscr.addnstr(1, 0, "-" * (w - 1), w - 1)

    cols = f"{'ON':3} {'INST':4} {'RISK':4} {'TYPE':7} {'ID':24} NAME"
    stdscr.addnstr(2, 0, cols[:w - 1], w - 1, curses.A_UNDERLINE)
    list_top = 3
    visible = max(1, h - list_top - 2)

    for row, m in enumerate(mods[scroll:scroll + visible]):
        i = scroll + row
        enabled = m.get("enabled")
        on = "-" if enabled is None else ("yes" if enabled else "no")
        inst = m.get("installed")
        ins = "-" if inst is None else ("yes" if inst else "no")
        line = (f"{on:3} {ins:4} {m['risk']:4} {m['type']:7} "
                f"{m['id']:24} {m['name']}")
        attr = curses.A_REVERSE if i == sel else curses.A_NORMAL
        risk_attr = curses.color_pair(RISK_COLOUR.get(m["risk"], 0))
        stdscr.addnstr(list_top + row, 0, line[:w - 1], w - 1,
                       attr | (risk_attr if i != sel else 0))
        if not m.get("supported", True):
            stdscr.addnstr(list_top + row, w - 6, "[n/a]", 5, curses.A_DIM)

    stdscr.addnstr(h - 3, 0, (status or "")[:w - 1], w - 1, curses.A_DIM)
    stdscr.addnstr(
        h - 2, 0,
        ("↑/↓ move  enter toggle  i install  l logs  r refresh  q quit  ? help")[:w - 1],
        w - 1, curses.A_DIM)
    stdscr.refresh()
    return visible


def help_screen(stdscr) -> None:
    stdscr.erase()
    h, w = stdscr.getmaxyx()
    text = [
        "odji-mods TUI",
        "",
        "Every action calls odji_ctl.py with --apply; nothing is written here.",
        "",
        "  ↑/↓, j/k   move selection",
        "  enter      enable/disable the selected mod",
        "  i          install the selected mod (pushes loader + .so)",
        "  l          show the selected mod's log (loader.log if none)",
        "  r          refresh device state",
        "  q          quit",
        "",
        "Exit codes from odji_ctl.py: 0 ok, 2 usage, 3 no device,",
        "4 unsupported device, 5 partial failure.",
        "",
        "Kill switch: /data/local/tmp/odji/DISABLED -> stock UI.",
        "Press any key to return.",
    ]
    for i, line in enumerate(text[:h - 1]):
        stdscr.addnstr(i, 0, line[:w - 1], w - 1)
    stdscr.refresh()
    stdscr.getch()


def tui(stdscr) -> int:
    curses.curs_set(0)
    curses.start_color()
    curses.use_default_colors()
    curses.init_pair(1, curses.COLOR_GREEN, -1)
    curses.init_pair(2, curses.COLOR_YELLOW, -1)
    curses.init_pair(3, curses.COLOR_RED, -1)
    curses.init_pair(4, curses.COLOR_CYAN, -1)

    data, header, mods = fetch()
    sel, scroll, status = 0, 0, ""
    while True:
        if not mods:
            status = "no mods (check mods/manifest.toml)"
        h, w = stdscr.getmaxyx()
        visible = draw(stdscr, header, mods, sel, status, scroll)
        ch = stdscr.getch()

        if ch in (ord("q"), 27):
            return 0
        if ch == ord("?"):
            help_screen(stdscr)
            continue
        if ch in (curses.KEY_UP, ord("k")):
            sel = max(0, sel - 1)
        elif ch in (curses.KEY_DOWN, ord("j")):
            sel = min(len(mods) - 1, sel + 1)
        elif ch in (curses.KEY_ENTER, 10, 13, ord(" ")):
            if mods:
                status = toggle(mods[sel]["id"])
        elif ch == ord("i"):
            if mods:
                status = install(mods[sel]["id"])
        elif ch == ord("l"):
            status = "log view open (any key to close)"
            show_log(stdscr, logs(mods[sel]["id"] if mods else None))
        elif ch == ord("r"):
            status = "refreshed"
        else:
            continue

        if ch == ord("r") or ch in (curses.KEY_ENTER, 10, 13, ord(" ")) or ch == ord("i"):
            data, header, mods = fetch()
            if sel >= len(mods):
                sel = max(0, len(mods) - 1)
        # keep the selection visible
        if sel < scroll:
            scroll = sel
        elif sel >= scroll + visible:
            scroll = sel - visible + 1


def show_log(stdscr, text: str) -> None:
    stdscr.erase()
    h, w = stdscr.getmaxyx()
    lines = []
    for raw in text.splitlines():
        while len(raw) > w - 1:
            lines.append(raw[:w - 1])
            raw = raw[w - 1:]
        lines.append(raw)
    for i, line in enumerate(lines[:h - 1]):
        stdscr.addnstr(i, 0, line, w - 1)
    stdscr.addnstr(h - 1, 0, "-- any key --", w - 1, curses.A_DIM)
    stdscr.refresh()
    stdscr.getch()


def plain() -> int:
    data, header, mods = fetch()
    print(header)
    print(f"{'ON':3} {'INST':4} {'RISK':4} {'TYPE':7} {'ID':24} NAME")
    for m in mods:
        enabled = m.get("enabled")
        on = "-" if enabled is None else ("yes" if enabled else "no")
        inst = m.get("installed")
        ins = "-" if inst is None else ("yes" if inst else "no")
        print(f"{on:3} {ins:4} {m['risk']:4} {m['type']:7} {m['id']:24} {m['name']}")
    print("\ncurses unavailable (or terminal < 80x24); use odji_ctl.py for actions.")
    return 0


def main() -> int:
    cols, rows = 0, 0
    try:
        import shutil
        size = shutil.get_terminal_size()
        cols, rows = size.columns, size.lines
    except Exception:  # noqa: BLE001
        pass
    if not sys.stdout.isatty() or cols < MIN_COLS or rows < MIN_ROWS:
        return plain()
    try:
        return curses.wrapper(tui)
    except Exception:  # noqa: BLE001
        return plain()


if __name__ == "__main__":
    sys.exit(main())
