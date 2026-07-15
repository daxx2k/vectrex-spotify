#!/usr/bin/env python3
"""Reliable SSH to vectrex-pi.

The Pi is often reachable only via IPv6 link-local (mDNS: vectrex-pi.local)
when laptop and Pi land on different IPv4 subnets. paramiko can't parse the
%scope suffix, so we resolve via getaddrinfo (which keeps scope_id) and hand
the pre-connected socket to paramiko.

Usage:
    python pi_ssh.py "command; here"
    from pi_ssh import connect; c = connect(); ...
"""
from __future__ import annotations
import os
import socket
import sys
import paramiko

HOSTNAME = os.environ.get("VX_PI_HOST", "vectrex-pi.local")
USER = os.environ.get("VX_PI_USER", "vectrex")
# Never hardcode a real password. Default matches the throwaway login you set
# during SD-card prep (see config.template.json); override with VX_PI_PASS.
PASSWORD = os.environ.get("VX_PI_PASS", "vectrex")
# Windows' Python getaddrinfo does NOT do mDNS (.local) even though `ping` does.
# When the laptop and Pi are on different IPv4 subnets, the Pi is reachable only
# via IPv6 link-local (e.g. fe80::1%<ifindex>). Set VX_PI_ADDR
# to that literal (find it with: ping vectrex-pi.local) to bypass name resolution.
LITERAL_ADDR = os.environ.get("VX_PI_ADDR", "").strip()


def _try_socket(sockaddr, family, timeout):
    s = socket.socket(family, socket.SOCK_STREAM)
    s.settimeout(timeout)
    s.connect(sockaddr)
    c = paramiko.SSHClient()
    c.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    c.connect("vectrex-pi", sock=s, username=USER, password=PASSWORD,
              timeout=timeout, auth_timeout=180, banner_timeout=180,
              allow_agent=False, look_for_keys=False)
    return c


def connect(timeout: int = 60) -> paramiko.SSHClient:
    last = None
    # 1) Literal address override (VX_PI_ADDR) - numeric, so getaddrinfo needs no
    #    mDNS and keeps the %scope_id for IPv6 link-local.
    if LITERAL_ADDR:
        try:
            info = socket.getaddrinfo(LITERAL_ADDR, 22, 0, socket.SOCK_STREAM)
            return _try_socket(info[0][4], info[0][0], timeout)
        except Exception as e:  # noqa: BLE001
            last = e
    # 2) Fall back to mDNS hostname (works when getaddrinfo can resolve .local).
    #    IPv4 first (fast on same subnet), then IPv6 link-local.
    for family in (socket.AF_INET, socket.AF_INET6):
        try:
            info = socket.getaddrinfo(HOSTNAME, 22, family, socket.SOCK_STREAM)
            if not info:
                continue
            return _try_socket(info[0][4], family, timeout)
        except Exception as e:  # noqa: BLE001
            last = e
            continue
    raise SystemExit(f"Unable to connect to {HOSTNAME}: {last}")


def run(c: paramiko.SSHClient, cmd: str, timeout: int = 60) -> str:
    _, o, e = c.exec_command(cmd, timeout=timeout)
    return o.read().decode(errors="replace") + e.read().decode(errors="replace")


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    arg = sys.argv[1] if len(sys.argv) > 1 else "hostname; hostname -I"
    # "@file" => read the remote command from a local file. Avoids PowerShell
    # mangling shell metacharacters ($(), 2>, pipes) in complex diagnostics.
    if arg.startswith("@"):
        with open(arg[1:], "r", encoding="utf-8") as fh:
            cmd = fh.read()
    else:
        cmd = arg
    c = connect()
    print(run(c, cmd, timeout=120))
    c.close()
