# Vectrex Spotify — a Spotify Connect player for a 1982 vector console

[![Buy me a coffee](https://img.shields.io/badge/Buy_me_a_coffee-Support_my_projects-FFDD00?logo=buymeacoffee&logoColor=000000)](https://buymeacoffee.com/daxx2k)

Turn a **1982 Vectrex** into a full **Spotify Connect** player using a **Raspberry Pi
Zero W + [PiTrex](https://github.com/gtoal/pitrex)**: music on the console's own speaker,
vector graphics on the CRT (track text + a spinning 3D Spotify logo), and joystick
controls — all from **one binary that owns the single shared DAC**.

> Status: ✅ working.

The whole trick: the Vectrex uses **one DAC for both beam-drawing and audio**, on a
**single-core ARMv6** Pi — so audio and visuals are interleaved by hand inside one
real-time loop. Drawing a frame is a short, bounded audio mute; the samples that would
have played during the draw are dropped so playback stays time-synced instead of drifting.

---

## Hardware

- **Vectrex** console (1982)
- **Raspberry Pi Zero W** (Rev 1.1, ARMv6) running Raspberry Pi OS Lite (32-bit)
- **PiTrex** cartridge/interface board (with the PiTrex libraries built on the Pi)
- A Spotify **Premium** account (required by Spotify Connect / go-librespot)

> ARMv6 note: classic Raspotify does **not** run on a Pi Zero W v1.1 + recent Debian.
> This project uses **[go-librespot](https://github.com/devgianlu/go-librespot)** instead.

## Repo layout

```
vectrex_av.c                    # THE binary: RT audio DAC loop + interleaved vector drawing + input
nowplaying_poll.py              # metadata sidecar (runs on the Pi): go-librespot /status -> /tmp/vx_nowplaying.txt
setup_spotify.py                # go-librespot: install + one-time OAuth (install / auth-start / auth-complete)
deploy_av.py                    # AV binary: build + install systemd units (build / install)
pi_ssh.py                       # reliable SSH to the Pi (IPv4 / IPv6 link-local), shared by both CLIs
config.template.json            # copy to config.json (gitignored) and fill in
requirements.txt                # host-side Python deps
```

## Setup

### 1. Flash the SD card

Use [Raspberry Pi Imager](https://www.raspberrypi.com/software/):
- **OS:** Raspberry Pi OS Lite (32-bit)
- In the Imager's advanced settings (gear icon), set the **hostname**, **enable SSH**,
  and your **WiFi** (SSID/password/country). Use a dedicated SD, separate from any
  bare-metal games card.

### 2. Fill in local config

```bash
cp config.template.json config.json      # config.json is gitignored — never committed
```
The deploy scripts **read `config.json` at runtime** (`pi.hostname`, `pi.username`,
`pi.password`, `spotify.deviceName`); environment variables override it.

| Field | Example | Notes |
|-------|---------|-------|
| `wifi.ssid` / `wifi.password` / `wifi.country` | `YOUR_WIFI_SSID` / … / `GB` | your network |
| `pi.hostname` / `pi.username` / `pi.password` | `vectrex-spotify` / `pi` / … | SSH login |
| `spotify.deviceName` | `Vectrex` | name shown in the Spotify app |
| `hardware.model` | `zerow` | `zerow` = Pi Zero W v1.1 (ARMv6) · `zero2w` = Pi Zero 2 W |

### 3. Install host tooling

```bash
pip install -r requirements.txt
```
`pi_ssh.py` reaches the Pi over mDNS (`<hostname>.local`) or IPv6 link-local.
If Windows cannot resolve `<hostname>.local`, use the Pi's numeric IPv4 address without editing any Python files. In the same PowerShell session, before running `setup_spotify.py` or `deploy_av.py`:

```powershell
$env:VX_PI_ADDR = '192.168.1.42'  # replace with your Pi's actual IP address
```

`VX_PI_ADDR` also accepts an IPv6 link-local address with its interface scope (for example, `fe80::…%<ifindex>`).

**Authentication:** the Pi password comes from `config.json` (`pi.password`) or
`VX_PI_PASS`; if neither is set, SSH **key/agent** auth is used. There is no built-in
password. **Host keys are verified** against `known_hosts` — on the *first* connection to
a new Pi, run once with `VX_SSH_TRUST=1` to trust-on-first-use (it prints and saves the
key fingerprint); afterwards a changed key is rejected.

### 4. Deploy Spotify Connect (go-librespot)

```bash
python setup_spotify.py install     # installs go-librespot + systemd unit on the Pi
```
If your network blocks local (zeroconf) discovery, log in once via interactive OAuth:
```bash
python setup_spotify.py auth-start                       # prints a Spotify authorization link
# open the link, approve, copy the redirect URL from the browser, then:
python setup_spotify.py auth-complete "http://127.0.0.1:PORT/login?code=..."
```
After this, go-librespot reconnects from the saved state on every boot (no re-login).

### 5. Build & install the AV binary + services

Before running the deploy commands, SSH into the Pi as the same user configured in `pi.username`. Follow the [PiTrex build prerequisites](https://github.com/gtoal/pitrex#developing-on-pitrex) on the Pi. The deploy script expects the PiTrex checkout at `~/pitrex` (under `/home/<pi.username>`), not `~/src/pitrex`.

```bash
# Only if you don't already have a checkout at ~/pitrex:
git clone https://github.com/gtoal/pitrex.git ~/pitrex
make -C ~/pitrex/hello_world -f Makefile.raspbian pitrexLib
```

If you already have a checkout elsewhere, place or symlink it at `~/pitrex` instead of cloning it again. Once the build succeeds, run these commands from the Vectrex Spotify repo on your computer:

```bash
python deploy_av.py build vectrex_av.c vectrex_av_new
python deploy_av.py install         # promotes vectrex_av_new and installs the units
```
Open Spotify on your phone → pick **Vectrex** as the device → press play.

## Controls (joystick 1)

- **Button 1 / 2 / 3** — previous / play-pause / next
- **Button 4** — cycle visual mode (LOGO+TEXT → TEXT → BIG LOGO+TEXT → BIG LOGO → OFF)
- **Joystick up/down** — volume · **left/right** — toggle text scroll
- In **full-screen-logo** mode the joystick instead **tumbles the 3D logo** (orientation
  persists back into LOGO+TEXT). Idle/ready shows a small spinning coin + "System Ready…".

## Runtime parameters (env vars for `vectrex_av`)

| Var | Default | Meaning |
|-----|---------|---------|
| `VX_RATE` | `8000` | DAC output sample rate (Hz) |
| `VX_GAIN` | `1.5` | gain before 8-bit conversion (live volume is via go-librespot) |
| `VX_PRIO` | `20` | `SCHED_FIFO` priority of the RT player |
| `VX_MARGIN_US` | `15` | spin margin (µs) |
| `VX_DRAW_MODE` | `always` | `always` = draw while playing (~5% buzz) · `paused` = draw only when paused |
| `VX_DRAW_HZ` | `25` | interleave cadence; higher = brighter text + more buzz |
| `VX_BRIGHT` | `110` | raster brightness (0–127) |
| `VX_VIZ_MODE` | `1` (LOGO+TEXT) | initial visual mode |
| `VX_IDLE_CAP_Y` | — | vertical position of the idle "System Ready…" caption |
| `VX_FILL_W` / `VX_XS_MAX` / `VX_XS_MIN` | `115` / `120` / `34` | text scale-to-fill-width tuning |

**Redeploy after editing `vectrex_av.c`:**
```bash
python deploy_av.py build vectrex_av.c vectrex_av_new
python deploy_av.py install
```
Always restart **both** `vectrex-audio` and `vectrex-nowplaying`, or the on-screen text goes stale.

The installer keeps the previous binary as `~/vectrex_av.previous` and checks that
the running bridge actually opens the FIFO. If the log ends at `v_init()`, inspect
the PiTrex setup before troubleshooting Spotify.

**Playback and skipped tracks**

The installer pins go-librespot v0.10.8 and routes stereo s16le PCM to
`/tmp/spotify.fifo`. The control API listens on 127.0.0.1:3678. Finish step 5
before starting playback. An existing Pi with the same pipe and API settings
can keep its saved credentials. Installing the new sidecar alone requires
go-librespot v0.10.8 for the skip guard.

The now-playing service watches new go-librespot journal messages. After three
consecutive audio key refusals it requests Stop if the player is still buffering.
This limits unwanted skips. It cannot make Spotify authorize a refused track.
The service user needs journal access (typically via the adm group). Set
`VX_SKIP_GUARD=0` in the now-playing service environment to disable the guard.

**Health check:**
```bash
python pi_ssh.py "sudo journalctl -u vectrex-audio -n 20 --no-pager | grep -aE 'TEL|CTRL'"
```
`under_1s`/`tot` ≈ 0 with visuals off means clean audio.

## How it works (short version)

`go-librespot` decodes Spotify audio and writes raw PCM to a FIFO. `vectrex_av` reads the
FIFO into a lock-free ring buffer and, on a `SCHED_FIFO` real-time thread, streams 8-bit
mono samples to the Vectrex DAC at 8 kHz (8 kHz — not higher — because a higher wake-up
rate starves the decoder on the single ARMv6 core). Periodically it interleaves a short
vector-draw (text + 3D logo) on the same DAC. A non-RT thread polls go-librespot's HTTP
API (`nowplaying_poll.py` → `/tmp/vx_nowplaying.txt`) for metadata and performs volume /
transport actions, so the RT thread never blocks on the network.

## Security notes

- **`config.json` is gitignored** — it holds your WiFi credentials and Pi login. Only
  `config.template.json` (placeholders) is tracked. Never commit real credentials.
- **No built-in password:** credentials come from `config.json` / `VX_PI_PASS`, or SSH
  key/agent auth. Use a strong Pi password or keys.
- **Host-key verification** is on by default (`known_hosts`); `VX_SSH_TRUST=1` enables
  first-use trust. This prevents a rogue device from impersonating the Pi.
- The `go-librespot` download is **SHA-256 verified** against a pinned checksum before install.
- Spotify auth state lives on the Pi under `/etc/go-librespot/` and `/var/lib/go-librespot/`
  — it is never committed.

## Credits & license

Built on [PiTrex](https://github.com/gtoal/pitrex) and
[go-librespot](https://github.com/devgianlu/go-librespot). Spotify is a trademark of
Spotify AB; this is an unofficial hobby project. Licensed under the [MIT License](LICENSE).
