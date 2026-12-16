#!/usr/bin/env python3
"""Metadata sidecar: poll go-librespot /status ~1 Hz and atomically write
title+artist+status to a small file the AV binary reads on a NON-RT thread.

The RT audio loop must NEVER do this HTTP/file I/O -- this process is the only
thing that talks to the go-librespot API for now-playing metadata.

Endpoint (go-librespot 0.10.8): GET http://127.0.0.1:3678/status
Fields used: track.name, track.artist_names[], paused, stopped.

Out file (atomic temp+rename), e.g. /tmp/vx_nowplaying.txt:
    title=<track name, clipped>
    artist=<", ".join(artist_names), clipped>
    status=playing|paused|stopped|booting
    ready=1|0   (1 = go-librespot API reachable -> device up & castable)

`ready` is the AV binary's READINESS signal: it drives the small centered
spinning "ready" logo at idle. We write EVERY interval (even on API failure, with
ready=0) so the flag reflects CURRENT reachability, but we PRESERVE the last known
title/artist/status across transient API blips so the screen doesn't flicker.

Env: VX_API (default http://127.0.0.1:3678/status), VX_NP_FILE (default
/tmp/vx_nowplaying.txt), VX_NP_CLIP (default 18), VX_NP_INTERVAL (default 1.0).
"""
from __future__ import annotations
import json
import os
import subprocess
import threading
import sys
import time
import unicodedata
import urllib.request

API = os.environ.get("VX_API", "http://127.0.0.1:3678/status")
OUT = os.environ.get("VX_NP_FILE", "/tmp/vx_nowplaying.txt")
CLIP = int(os.environ.get("VX_NP_CLIP", "40"))  # marquee scrolls long titles
INTERVAL = float(os.environ.get("VX_NP_INTERVAL", "1.0"))


def clip(s: str, n: int = CLIP) -> str:
    s = " ".join(s.split())  # collapse whitespace/newlines
    if len(s) <= n:
        return s
    if n < 4:
        return s[:n]
    return s[: n - 3] + "..."


def sanitize(s: str) -> str:
    """Fold to the PiTrex default raster font, which supports only 0x20-0x6f and
    ONLY UPPERCASE ("large") letters. Lowercase p-z (0x70-0x7a) and any non-ASCII
    render as GARBAGE glyphs, so:
      - transliterate accents (café -> CAFE), drop other non-ASCII (emoji, CJK)
      - uppercase everything (a-z -> A-Z, which are in-range and drawable)
      - keep only 0x20..0x5F (space, digits, punctuation, A-Z); others -> space
      - drop '=' so it can't corrupt the key=value file format
    """
    s = unicodedata.normalize("NFKD", s).encode("ascii", "ignore").decode("ascii")
    s = s.upper()
    out = []
    for ch in s:
        o = ord(ch)
        if ch == "=":
            continue
        out.append(ch if 0x20 <= o <= 0x5F else " ")
    return "".join(out)


def poll_once() -> tuple[str, str, str]:
    with urllib.request.urlopen(API, timeout=3) as r:
        d = json.load(r)
    track = d.get("track") or {}
    title = sanitize(track.get("name", "") or "")
    artist = sanitize(", ".join(track.get("artist_names") or []))
    if d.get("stopped"):
        status = "stopped"
    elif d.get("paused"):
        status = "paused"
    else:
        status = "playing"
    return clip(title), clip(artist), status


def render(title: str, artist: str, status: str, ready: int) -> str:
    return "title={}\nartist={}\nstatus={}\nready={}\n".format(
        title, artist, status, ready
    )


def write_atomic(text: str) -> None:
    # Restrictive perms (0600): only the sidecar user (and root, i.e. the AV
    # binary) can read the current-track info -- not every local account.
    tmp = OUT + ".tmp"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(text)
        os.chmod(tmp, 0o600)  # force perms regardless of umask
        os.replace(tmp, OUT)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def stop_if_refused(line: str) -> bool:
    # v0.10.8 counts consecutive refusals, resetting on a playable track.
    # Ignore track titles, historical errors and a transfer that already recovered.
    if 'level=info msg="3 audio keys refused in a row, waiting ' not in line:
        return False
    with urllib.request.urlopen(API, timeout=2) as response:
        state = json.load(response)
    if not state.get("buffering") or state.get("stopped"):
        return False
    url = API.rsplit("/", 1)[0] + "/player/stop"
    with urllib.request.urlopen(url, data=b"", timeout=4):
        return True


def watch_refusals() -> None:
    # Keep journal I/O outside both the display poll and the real-time DAC loop.
    try:
        with subprocess.Popen(
            ["journalctl", "--quiet", "--follow", "--lines=0", "--output=cat",
             "--unit=go-librespot.service", "_COMM=go-librespot"],
            stdout=subprocess.PIPE, text=True, errors="replace",
        ) as journal:
            for line in journal.stdout:
                try:
                    if stop_if_refused(line):
                        print("Stopped playback after three Spotify audio key refusals.", flush=True)
                except (OSError, ValueError) as exc:
                    print(f"Playback guard: {exc}", file=sys.stderr)
        print("Playback guard lost journal access", file=sys.stderr)
    except OSError as exc:
        print(f"Playback guard unavailable: {exc}", file=sys.stderr)


def main() -> None:
    if os.environ.get("VX_SKIP_GUARD", "1") == "1" and API == "http://127.0.0.1:3678/status":
        threading.Thread(target=watch_refusals, daemon=True).start()
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    last_text = None
    # Last known-good metadata, preserved across transient API failures so the
    # screen doesn't flicker on a brief go-librespot restart.
    g_title, g_artist, g_status = "", "", "booting"
    while True:
        try:
            g_title, g_artist, g_status = poll_once()
            ready = 1  # API answered -> go-librespot up & device castable
        except Exception as e:  # noqa: BLE001 -- keep the sidecar alive
            ready = 0  # API unreachable -> NOT ready (booting / go-librespot down)
            sys.stderr.write("nowplaying_poll: {}\n".format(e))
            sys.stderr.flush()
        text = render(g_title, g_artist, g_status, ready)
        if text != last_text:
            write_atomic(text)
            last_text = text
        time.sleep(INTERVAL)


if __name__ == "__main__":
    main()
