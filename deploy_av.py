#!/usr/bin/env python3
"""Build and deploy the Vectrex AV binary (audio + CRT text + joystick controls).

    python deploy_av.py build vectrex_av.c vectrex_av_new   # compile on the Pi
    python deploy_av.py install                             # install/enable systemd units

'build' uploads a .c and compiles it against the prebuilt PiTrex libs.
'install' sets up vectrex-audio (the RT binary) + vectrex-nowplaying (metadata
sidecar), ordered before go-librespot so the FIFO reader owns the pipe first.
It does NOT touch /etc/go-librespot/config.yml or state.json (Spotify auth).
"""
from __future__ import annotations
import argparse
import sys
from pathlib import Path

from pi_ssh import connect, run, PASSWORD

ROOT = Path(__file__).resolve().parent
HW = "/home/vectrex/pitrex/hello_world"
PITREX = "../pitrex/pitrex/build.raspbian"
VECTREX = "../pitrex/vectrex/build.raspbian"
OBJS = (
    f"{PITREX}/bcm2835.o {PITREX}/pitrexio-gpio.o "
    f"{VECTREX}/vectrexInterface.o {VECTREX}/osWrapper.o "
    f"{VECTREX}/baremetalUtil.o {VECTREX}/ini.o"
)
S = f"echo {PASSWORD} | sudo -S"

# vectrex-audio.service: runs vectrex_av under SCHED_FIFO 20. VX_DRAW_MODE=always
# draws title+artist while playing (mild buzz); switch to paused for 0 audio impact.
VECTREX_AUDIO = """[Unit]
Description=Vectrex AV bridge (Spotify FIFO -> DAC audio + CRT text + controls)
# Must be up before go-librespot opens the pipe, else go-librespot gets ENXIO.
# NB: no After=multi-user.target -- it is WantedBy that target; adding After too
# would create an ordering cycle so the unit silently never starts.
Before=go-librespot.service

[Service]
Type=simple
ExecStartPre=/bin/sh -c 'test -p /tmp/spotify.fifo || { rm -f /tmp/spotify.fifo; mkfifo -m 666 /tmp/spotify.fifo; }'
Environment=VX_DRAW_MODE=always
Environment=VX_DRAW_HZ=25
Environment=VX_BRIGHT=110
Environment=VX_CTRL=1
ExecStart=/usr/bin/chrt -f 20 /home/vectrex/vectrex_av /tmp/spotify.fifo
Restart=always
RestartSec=2
User=root

[Install]
WantedBy=multi-user.target
"""

# Metadata sidecar: NON-RT, polls go-librespot /status ~1 Hz, writes the file the
# AV binary reads on its non-RT thread. Retries on its own if the API is down.
NOWPLAYING = """[Unit]
Description=Vectrex now-playing sidecar (go-librespot /status -> /tmp/vx_nowplaying.txt)
After=go-librespot.service
Wants=go-librespot.service
PartOf=vectrex-audio.service

[Service]
Type=simple
ExecStart=/usr/bin/python3 /home/vectrex/nowplaying_poll.py
Restart=always
RestartSec=3
User=vectrex

[Install]
WantedBy=multi-user.target
"""

# go-librespot ordering drop-in (idempotent re-write).
GL_DROPIN = """[Unit]
After=vectrex-audio.service
Wants=vectrex-audio.service
PartOf=vectrex-audio.service
"""


def build(src: str, outname: str, extra: str = "-lm") -> None:
    c = connect()
    remote_c = f"{HW}/{Path(src).name}"
    print(f"=== upload {src} -> {remote_c} ===")
    sftp = c.open_sftp()
    sftp.put(str(ROOT / src), remote_c)
    sftp.close()
    run(c, f"sed -i 's/\\r$//' {remote_c}")

    print("=== compile ===")
    print(run(c,
        f"cd {HW} && gcc -Ofast -I../pitrex/ -DPIZERO -DRPI0 "
        f"-o /home/vectrex/{outname} {Path(src).name} {OBJS} {extra} "
        f"&& echo COMPILE_OK && ls -la /home/vectrex/{outname}",
        timeout=180))
    c.close()


def install_services() -> None:
    c = connect()
    print("=== upload sidecar + unit files ===")
    sftp = c.open_sftp()
    sftp.put(str(ROOT / "nowplaying_poll.py"), "/tmp/nowplaying_poll.py")
    for name, text in (("vectrex-audio.service", VECTREX_AUDIO),
                       ("vectrex-nowplaying.service", NOWPLAYING),
                       ("10-vectrex-order.conf", GL_DROPIN)):
        with sftp.open(f"/tmp/{name}", "w") as f:
            f.write(text)
    sftp.close()

    print("=== install files ===")
    print(run(c,
        f"{S} cp /tmp/nowplaying_poll.py /home/vectrex/nowplaying_poll.py && "
        f"{S} sed -i 's/\\r$//' /home/vectrex/nowplaying_poll.py && "
        f"{S} cp /tmp/vectrex-audio.service /etc/systemd/system/vectrex-audio.service && "
        f"{S} cp /tmp/vectrex-nowplaying.service /etc/systemd/system/vectrex-nowplaying.service && "
        f"{S} mkdir -p /etc/systemd/system/go-librespot.service.d && "
        f"{S} cp /tmp/10-vectrex-order.conf /etc/systemd/system/go-librespot.service.d/10-vectrex-order.conf && "
        f"{S} systemctl daemon-reload && "
        f"{S} systemctl enable vectrex-audio.service vectrex-nowplaying.service && "
        f"echo INSTALL_OK"))

    print("=== verify auth state untouched ===")
    print(run(c, f"{S} ls -la /etc/go-librespot/state.json; "
                 f"grep -c interactive /etc/go-librespot/config.yml && echo interactive-ok"))

    print("=== restart chain (audio -> go-librespot via PartOf) ===")
    run(c, f"{S} pkill -9 -x vectrex_av 2>/dev/null; sleep 1")
    print(run(c, f"{S} systemctl restart vectrex-audio.service; sleep 3; "
                 f"{S} systemctl restart vectrex-nowplaying.service; sleep 2; echo restarted"))

    print("=== VERIFY ===")
    print(run(c, "systemctl is-active vectrex-audio.service go-librespot.service vectrex-nowplaying.service"))
    print(run(c, "ps -C vectrex_av -o pid=,rtprio=,comm=; ps -C go-librespot -o pid=,comm="))
    print(run(c, "ls -la /tmp/spotify.fifo"))
    print(run(c, "cat /tmp/vx_nowplaying.txt 2>/dev/null || echo '(no file yet)'"))
    print(run(c, f"{S} journalctl -u vectrex-audio.service -n 12 --no-pager | tail -12"))
    c.close()


def main() -> None:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    p = argparse.ArgumentParser(description="Build/deploy the Vectrex AV binary + services.")
    sub = p.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build", help="upload a .c and compile it on the Pi")
    b.add_argument("src")
    b.add_argument("outname")
    b.add_argument("ldflags", nargs="?", default="-lm")
    sub.add_parser("install", help="install/enable the systemd units")
    args = p.parse_args()

    if args.cmd == "build":
        build(args.src, args.outname, args.ldflags)
    elif args.cmd == "install":
        install_services()


if __name__ == "__main__":
    main()
