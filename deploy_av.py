#!/usr/bin/env python3
"""Build and deploy the Vectrex AV binary (audio + CRT text + joystick controls).

    python deploy_av.py build vectrex_av.c vectrex_av_new   # compile on the Pi
    python deploy_av.py install                             # install/enable systemd units

'build' uploads a .c and compiles it against the prebuilt PiTrex libs.
'install' sets up vectrex-audio (the RT binary) + vectrex-nowplaying (metadata
sidecar), ordered before go-librespot so the FIFO reader owns the pipe first.
It does NOT touch /etc/go-librespot/config.yml or state.json (Spotify auth).

Paths and the Pi user come from config.json / env via pi_ssh.
"""
from __future__ import annotations
import argparse
import re
import shlex
import sys
from pathlib import Path

from pi_ssh import connect, run, sudo_prefix, USER, HOME_DIR

ROOT = Path(__file__).resolve().parent
HW = f"{HOME_DIR}/pitrex/hello_world"
PITREX = "../pitrex/pitrex/build.raspbian"
VECTREX = "../pitrex/vectrex/build.raspbian"
OBJS = (
    f"{PITREX}/bcm2835.o {PITREX}/pitrexio-gpio.o "
    f"{VECTREX}/vectrexInterface.o {VECTREX}/osWrapper.o "
    f"{VECTREX}/baremetalUtil.o {VECTREX}/ini.o"
)
_NAME_RE = re.compile(r"^[A-Za-z0-9._-]+$")      # safe output binary name
_LDFLAGS_RE = re.compile(r"^[A-Za-z0-9 _./+-]*$")  # safe-ish compiler flags

# vectrex-audio.service: runs vectrex_av under SCHED_FIFO 20. VX_DRAW_MODE=always
# draws title+artist while playing (mild buzz); switch to paused for 0 audio impact.
# (__HOME__ is substituted with the configured Pi home directory.)
VECTREX_AUDIO = """[Unit]
Description=Vectrex AV bridge (Spotify FIFO -> DAC audio + CRT text + controls)
# Must be up before go-librespot opens the pipe, else go-librespot gets ENXIO.
# NB: no After=multi-user.target -- it is WantedBy that target; adding After too
# would create an ordering cycle so the unit silently never starts.
Before=go-librespot.service

[Service]
Type=simple
ExecStartPre=/bin/sh -c 'test -p /tmp/spotify.fifo || mkfifo -m 600 /tmp/spotify.fifo'
Environment=VX_DRAW_MODE=always
Environment=VX_DRAW_HZ=25
Environment=VX_BRIGHT=110
Environment=VX_CTRL=1
ExecStart=/usr/bin/chrt -f 20 __HOME__/vectrex_av /tmp/spotify.fifo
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
ExecStart=/usr/bin/python3 __HOME__/nowplaying_poll.py
Restart=always
RestartSec=3
User=__USER__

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
    if not _NAME_RE.match(outname):
        raise SystemExit(f"unsafe output name: {outname!r} (allowed: A-Z a-z 0-9 . _ -)")
    if not _LDFLAGS_RE.match(extra):
        raise SystemExit(f"unsafe ldflags: {extra!r}")
    if not (ROOT / src).is_file():
        raise SystemExit(f"source not found: {src}")

    c = connect()
    run(c, f"cd {shlex.quote(HW)} && for obj in {OBJS}; do "
           'test -f "$obj" || { echo "Missing $obj. Build PiTrex first (README step 5)."; exit 1; }; done',
        check=True)
    base = Path(src).name
    remote_c = f"{HW}/{base}"
    print(f"=== upload {src} -> {remote_c} ===")
    sftp = c.open_sftp()
    sftp.put(str(ROOT / src), remote_c)
    sftp.close()
    run(c, f"sed -i 's/\\r$//' {shlex.quote(remote_c)}")

    out_path = f"{HOME_DIR}/{outname}"
    print("=== compile ===")
    print(run(c,
        f"cd {shlex.quote(HW)} && gcc -Ofast -I../pitrex/ -DPIZERO -DRPI0 "
        f"-o {shlex.quote(out_path)} {shlex.quote(base)} {OBJS} {extra} "
        f"&& echo COMPILE_OK && ls -la {shlex.quote(out_path)}",
        timeout=180, check=True))
    c.close()


def install_services() -> None:
    c = connect()
    su = sudo_prefix(c)
    va = VECTREX_AUDIO.replace("__HOME__", HOME_DIR)
    np = NOWPLAYING.replace("__HOME__", HOME_DIR).replace("__USER__", USER)

    staged = shlex.quote(f"{HOME_DIR}/vectrex_av_new")
    live = shlex.quote(f"{HOME_DIR}/vectrex_av")
    run(c, f"test -x {staged} || {{ echo 'Build vectrex_av_new first'; exit 1; }}", check=True)
    print("=== upload sidecar + unit files ===")
    sftp = c.open_sftp()
    sftp.put(str(ROOT / "nowplaying_poll.py"), "/tmp/nowplaying_poll.py")
    for name, text in (("vectrex-audio.service", va),
                       ("vectrex-nowplaying.service", np),
                       ("10-vectrex-order.conf", GL_DROPIN)):
        with sftp.open(f"/tmp/{name}", "w") as f:
            f.write(text)
    sftp.close()

    print("=== install files ===")
    print(run(c,
        f"if test -f {live}; then {su} cp -p {live} {live}.previous || exit 1; fi; "
        f"{su} install -m 755 {staged} {live}.next && {su} mv -f {live}.next {live} && "
        f"{su} cp /tmp/nowplaying_poll.py {HOME_DIR}/nowplaying_poll.py && "
        f"{su} sed -i 's/\\r$//' {HOME_DIR}/nowplaying_poll.py && "
        f"{su} cp /tmp/vectrex-audio.service /etc/systemd/system/vectrex-audio.service && "
        f"{su} cp /tmp/vectrex-nowplaying.service /etc/systemd/system/vectrex-nowplaying.service && "
        f"{su} mkdir -p /etc/systemd/system/go-librespot.service.d && "
        f"{su} cp /tmp/10-vectrex-order.conf /etc/systemd/system/go-librespot.service.d/10-vectrex-order.conf && "
        f"{su} systemctl daemon-reload && "
        f"{su} systemctl enable vectrex-audio.service vectrex-nowplaying.service && "
        f"echo INSTALL_OK", check=True))

    print("=== restart ordered services ===")
    print(run(c, f"{su} systemctl restart vectrex-audio.service go-librespot.service "
                 "vectrex-nowplaying.service && sleep 3", check=True))
    for unit in ("vectrex-audio", "go-librespot", "vectrex-nowplaying"):
        run(c, f"systemctl is-active {unit}.service", check=True)
    # An active process can still be stuck in v_init before opening the pipe.
    probe = """pid=$(systemctl show -p MainPID --value vectrex-audio)
for i in $(seq 1 15); do
    for fd in /proc/"$pid"/fd/*; do
        if test "$fd" -ef /tmp/spotify.fifo; then exit 0; fi
    done
    sleep 1
done
echo 'AV has not opened the FIFO. Check v_init and the PiTrex connection in the journal.'
exit 1"""
    run(c, f"{su} sh -c {shlex.quote(probe)}", check=True)
    print(run(c, "ps -C vectrex_av -o pid=,rtprio=,comm=; ps -C go-librespot -o pid=,comm="))
    print(run(c, "ls -la /tmp/spotify.fifo"))
    print(run(c, "cat /tmp/vx_nowplaying.txt 2>/dev/null || echo '(no file yet)'"))
    print(run(c, f"{su} journalctl -u vectrex-audio.service -n 12 --no-pager | tail -12"))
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
