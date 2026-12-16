#!/usr/bin/env python3
"""Set up Spotify Connect (go-librespot) on the Pi: install + one-time OAuth.

Network-only: does NOT touch the Vectrex display, GPIO, or boot config.

    python setup_spotify.py install                 # install go-librespot + systemd unit

If your network blocks local (zeroconf) discovery, log in once via OAuth:

    python setup_spotify.py auth-start              # prints a Spotify authorization link
    # open the link, approve, copy the redirect URL from the browser, then:
    python setup_spotify.py auth-complete "http://127.0.0.1:PORT/login?code=..."

After that, go-librespot reconnects from the saved state on every boot.
"""
from __future__ import annotations
import argparse
import re
import shlex
import sys
import time

from pi_ssh import connect, run, sudo_prefix, cfg

DEVICE_NAME = cfg("spotify", "deviceName", "Vectrex")

# Loopback OAuth redirect that go-librespot prints; anything else is rejected.
_CALLBACK_RE = re.compile(r"^http://127\.0\.0\.1:\d{1,5}/login\?\S+$")

# On-Pi installer. Downloads the right go-librespot build for the CPU, VERIFIES
# its SHA-256, writes a zeroconf config + systemd unit, and starts the service.
# NOTE: the checksums below are pinned to GO_LIBRESPOT_VERSION (v0.10.8). Bump both
# together if you change the version.
INSTALL_SH = r"""#!/bin/bash
# Spotify Connect only (no Vectrex display). Pi Zero W ARMv6 via go-librespot.
set -euo pipefail

INSTALL_DIR="/opt/go-librespot"
CONFIG_DIR="/etc/go-librespot"
STATE_DIR="/run/spotify_vectrex"
DEVICE_NAME="${SPOTIFY_DEVICE_NAME:-Vectrex}"
GO_LIBRESPOT_VERSION="${GO_LIBRESPOT_VERSION:-v0.10.8}"
ARCH="$(uname -m)"
LOG="/var/log/pitrex-spotify-connect-install.log"

exec > >(tee -a "$LOG") 2>&1
echo "=== spotify-connect-only $(date -Iseconds) arch=$ARCH ==="

if [[ "$(id -u)" -ne 0 ]]; then
  echo "Run as root: sudo $0" >&2
  exit 1
fi

# Stop any Vectrex/display programs that would fight for the DAC bus.
systemctl stop pitrex-spotify-display pitrex-spotify-media pitrex-spotify-audio-sink \
  pitrex-spotify-setup raspotify 2>/dev/null || true
systemctl disable pitrex-spotify-display pitrex-spotify-media pitrex-spotify-audio-sink \
  pitrex-spotify-setup 2>/dev/null || true

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y curl ca-certificates alsa-utils libasound2t64 libasound2 \
  libogg0 libvorbis0a libvorbisenc2 libflac14 2>/dev/null || \
  apt-get install -y curl ca-certificates alsa-utils libasound2 \
  libogg0 libvorbis0a libvorbisenc2 libflac12 2>/dev/null || \
  apt-get install -y curl ca-certificates alsa-utils

# Pick the go-librespot binary + its pinned SHA-256 for this CPU (v0.10.8).
case "$ARCH" in
  armv6l|armv6|armv7l|armv7)
    GZ="go-librespot_linux_armv6_rpi.tar.gz"
    SHA="78b5ce590013c8823390bd00b8cc3bafd1346fc672768a95e04afdcfdc4c1b66" ;;
  aarch64|arm64)
    GZ="go-librespot_linux_arm64.tar.gz"
    SHA="eb479598e2fc42654c10541621bb4762d20f3af751d9fe528836b63faa0a6444" ;;
  *) echo "Unsupported arch: $ARCH" >&2; exit 1 ;;
esac

URL="https://github.com/devgianlu/go-librespot/releases/download/${GO_LIBRESPOT_VERSION}/${GZ}"
echo "Downloading $URL"
curl -fsSL -o "/tmp/${GZ}" "$URL"
if [[ "$GO_LIBRESPOT_VERSION" == "v0.10.8" ]]; then
  echo "${SHA}  /tmp/${GZ}" | sha256sum -c - \
    || { echo "SHA-256 mismatch for ${GZ} -- aborting" >&2; exit 1; }
else
  echo "WARNING: version overridden to ${GO_LIBRESPOT_VERSION}; pinned checksum not verified" >&2
fi
rm -rf /tmp/go-librespot-extract
mkdir -p /tmp/go-librespot-extract "$INSTALL_DIR" "$CONFIG_DIR" "$STATE_DIR"
tar -xzf "/tmp/${GZ}" -C /tmp/go-librespot-extract
BIN="$(find /tmp/go-librespot-extract -type f -name 'go-librespot' | head -1)"
if [[ -z "$BIN" || ! -f "$BIN" ]]; then
  echo "go-librespot binary not found in the downloaded archive" >&2
  exit 1
fi
install -m 755 "$BIN" "$INSTALL_DIR/go-librespot"

# Leave system ALSA settings alone. The AV reader opens the same FIFO.
if [[ ! -p /tmp/spotify.fifo ]]; then
  mkfifo -m 600 /tmp/spotify.fifo
fi

cat > "$CONFIG_DIR/config.yml" <<EOF
device_name: "$DEVICE_NAME"
log_level: info
zeroconf_enabled: true
zeroconf_backend: avahi
credentials:
  type: zeroconf
  zeroconf:
    persist_credentials: true
audio_backend: pipe
audio_output_pipe: /tmp/spotify.fifo
audio_output_pipe_format: s16le
audio_output_pipe_wait_for_reader: true
server:
  enabled: true
  address: "127.0.0.1"
  port: 3678
bitrate: 160
EOF

mkdir -p /var/lib/go-librespot
cat > /etc/systemd/system/go-librespot.service <<EOF
[Unit]
Description=Spotify Connect (go-librespot) - $DEVICE_NAME
After=network-online.target sound.target avahi-daemon.service
Wants=network-online.target

[Service]
Type=simple
Environment=HOME=/var/lib/go-librespot
Environment=XDG_CONFIG_HOME=/var/lib/go-librespot
ExecStartPre=/bin/sh -c 'test -p /tmp/spotify.fifo || mkfifo -m 600 /tmp/spotify.fifo'
ExecStart=$INSTALL_DIR/go-librespot --config_dir $CONFIG_DIR
Restart=on-failure
RestartSec=5

[Install]
WantedBy=multi-user.target
EOF

systemctl daemon-reload
systemctl enable go-librespot
systemctl restart go-librespot
sleep 2

echo "=== Status ==="
systemctl is-active go-librespot
journalctl -u go-librespot -n 15 --no-pager || true
echo "Connect: Spotify app -> Devices -> $DEVICE_NAME"
"""

# Interactive login: zeroconf off, go-librespot prints an OAuth URL on start.
CONFIG_INTERACTIVE = f"""device_name: "{DEVICE_NAME}"
log_level: info
zeroconf_enabled: false
zeroconf_backend: avahi
credentials:
  type: interactive
audio_backend: pipe
audio_output_pipe: /tmp/spotify.fifo
audio_output_pipe_format: s16le
audio_output_pipe_wait_for_reader: true
server:
  enabled: true
  address: "127.0.0.1"
  port: 3678
bitrate: 160
"""

# Final config: reuses the saved state.json, zeroconf back on.
CONFIG_FINAL = CONFIG_INTERACTIVE.replace("zeroconf_enabled: false",
                                          "zeroconf_enabled: true")


def _put(c, remote_path: str, text: str) -> None:
    sftp = c.open_sftp()
    with sftp.open(remote_path, "w") as f:
        f.write(text.replace("\r\n", "\n"))
    sftp.close()


def install() -> None:
    c = connect()
    sudo = sudo_prefix(c)
    print("sudo:", "passwordless" if sudo == "sudo -n" else "via password")

    print("=== upload installer ===")
    remote = "/tmp/install-spotify-connect.sh"
    _put(c, remote, INSTALL_SH)

    print("=== run installer (this takes a minute) ===")
    print(run(c, f"chmod +x {remote} && {sudo} SPOTIFY_DEVICE_NAME={shlex.quote(DEVICE_NAME)} bash {remote}",
              timeout=300, check=True))

    print("=== service status ===")
    print(run(c, "systemctl is-active go-librespot; systemctl is-enabled go-librespot; "
                 "journalctl -u go-librespot -n 20 --no-pager 2>/dev/null | tail -20"))
    print("=== zeroconf advertise check ===")
    print(run(c, "avahi-browse -atp 2>/dev/null | grep -i spotify || "
                 "echo '(avahi-browse not available or service not announced yet)'"))
    c.close()
    print("=== DONE ===")


def auth_start() -> None:
    c = connect()
    su = sudo_prefix(c)
    print("=== stopping the systemd service ===")
    print(run(c, f"{su} systemctl stop go-librespot; sleep 1; echo stopped"))

    print("=== writing the interactive config ===")
    _put(c, "/tmp/gl-config.yml", CONFIG_INTERACTIVE)
    print(run(c, f"{su} cp /tmp/gl-config.yml /etc/go-librespot/config.yml && "
                 f"{su} rm -f /var/lib/go-librespot/state.json && echo config-ok"))

    print("=== starting go-librespot in interactive mode ===")
    run(c, f"{su} rm -f /var/lib/go-librespot/oauth.log; "
           f"{su} bash -c 'HOME=/var/lib/go-librespot XDG_CONFIG_HOME=/var/lib/go-librespot "
           "setsid /opt/go-librespot/go-librespot --config_dir /etc/go-librespot "
           "> /var/lib/go-librespot/oauth.log 2>&1 < /dev/null &'; echo started")

    print("=== waiting for the authorization URL ===")
    url, log = "", ""
    for _ in range(15):
        time.sleep(2)
        log = run(c, f"{su} cat /var/lib/go-librespot/oauth.log 2>/dev/null")
        for line in log.splitlines():
            if "accounts.spotify.com/authorize" in line:
                url = line[line.find("https://accounts.spotify.com"):].strip().strip('"')
                break
        if url:
            break
    c.close()

    if url:
        print("\n================ AUTHORIZATION LINK ================")
        print(url)
        print("===================================================")
        print('Approve it, then run:\n'
              '  python setup_spotify.py auth-complete "<redirect-url-from-your-browser>"')
    else:
        print("\nNo URL found. Log tail:\n" + log[-1500:])


def auth_complete(callback_url: str) -> None:
    if not _CALLBACK_RE.match(callback_url):
        raise SystemExit("callback_url must look like "
                         "http://127.0.0.1:PORT/login?code=... (the loopback redirect).")
    c = connect()
    su = sudo_prefix(c)
    print("=== delivering the code to the local OAuth server ===")
    print(run(c, f'curl -s -m 20 {shlex.quote(callback_url)}; echo "[curl done]"'))

    print("=== waiting for the authentication result ===")
    ok, log = False, ""
    for _ in range(10):
        time.sleep(2)
        log = run(c, f"{su} tail -n 25 /var/lib/go-librespot/oauth.log 2>/dev/null")
        low = log.lower()
        if "failed" in low and "exchanging" in low:
            break
        if any(k in low for k in ("authenticated", "connected to spotify", "welcome", "accesspoint")):
            ok = True
            break
    print(log[-1500:])

    if not ok:
        print("\n=== RESULT === auth not confirmed - check the log; you may need to redo auth-start.")
        c.close()
        return

    print("=== stopping the manual process ===")
    print(run(c, f"{su} pkill -f '/opt/go-librespot/go-librespot' 2>/dev/null; "
                 f"sleep 2; {su} rm -f /etc/go-librespot/lockfile; echo killed"))

    print("=== writing the final config (reuses saved credentials) ===")
    _put(c, "/tmp/gl-final.yml", CONFIG_FINAL)
    print(run(c, f"{su} cp /tmp/gl-final.yml /etc/go-librespot/config.yml && echo config-ok"))

    print("=== restarting the systemd service ===")
    print(run(c, f"{su} systemctl restart go-librespot; sleep 8; systemctl is-active go-librespot"))
    print(run(c, f"{su} journalctl -u go-librespot -n 20 --no-pager | tail -20"))
    c.close()
    print("\n=== RESULT === OK (authenticated, systemd persistent)")


def main() -> None:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    p = argparse.ArgumentParser(description="Set up Spotify Connect (go-librespot) on the Pi.")
    sub = p.add_subparsers(dest="cmd", required=True)
    sub.add_parser("install", help="install go-librespot + systemd unit")
    sub.add_parser("auth-start", help="print the Spotify authorization link")
    ac = sub.add_parser("auth-complete", help="deliver the redirect URL and finalize")
    ac.add_argument("callback_url", help="the http://127.0.0.1:PORT/login?code=... URL")
    args = p.parse_args()

    if args.cmd == "install":
        install()
    elif args.cmd == "auth-start":
        auth_start()
    elif args.cmd == "auth-complete":
        auth_complete(args.callback_url)


if __name__ == "__main__":
    main()
