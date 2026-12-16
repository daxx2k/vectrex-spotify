#!/usr/bin/env python3
"""Reliable SSH to the Pi + shared config / sudo helpers used by every script.

Config resolution (first hit wins):
  1. environment variables: VX_PI_HOST / VX_PI_USER / VX_PI_PASS
  2. config.json next to this file: pi.hostname / pi.username / pi.password
  3. a documented fallback for host/user; there is NO baked-in password -- if
     none is configured we fall back to SSH key / agent authentication.

The Pi is often reachable only via IPv6 link-local (mDNS: <host>.local) when the
laptop and Pi land on different IPv4 subnets. paramiko can't parse the %scope
suffix, so we resolve via getaddrinfo (which keeps scope_id) and hand the
pre-connected socket to paramiko under a stable label ("vectrex-pi") so host-key
pinning stays consistent across IPv4 / IPv6 / literal addresses.

Usage:
    python pi_ssh.py "command; here"
    python pi_ssh.py @local_file        # read the remote command from a file
    from pi_ssh import connect, run, sudo_prefix, USER, HOME_DIR, cfg
"""
from __future__ import annotations
import hashlib
import json
import os
import shlex
import socket
import sys
from pathlib import Path

import paramiko

_CFG_PATH = Path(__file__).resolve().parent / "config.json"


def _load_cfg() -> dict:
    try:
        return json.loads(_CFG_PATH.read_text(encoding="utf-8"))
    except Exception:  # noqa: BLE001 -- missing/invalid config is fine
        return {}


_CFG = _load_cfg()


def cfg(section: str, key: str, default=None):
    """Return config.json value (section.key), else default."""
    return (_CFG.get(section) or {}).get(key, default)


def _mdns(name: str) -> str:
    """Bare hostname -> mDNS '.local'; leave FQDNs / IPs / literals untouched."""
    if not name:
        return name
    return name if ("." in name or ":" in name) else name + ".local"


HOSTNAME = (os.environ.get("VX_PI_HOST")
            or _mdns(cfg("pi", "hostname", "") or "")
            or "vectrex-pi.local")
USER = os.environ.get("VX_PI_USER") or cfg("pi", "username") or "vectrex"
# No working password default: from env, else config.json, else None -> key auth.
PASSWORD = os.environ.get("VX_PI_PASS") or cfg("pi", "password") or None
HOME_DIR = f"/home/{USER}"

LITERAL_ADDR = os.environ.get("VX_PI_ADDR", "").strip()
# Host-key policy: verify against known_hosts by default. Set VX_SSH_TRUST=1 to
# trust-on-first-use (adds + saves the key, prints its fingerprint) for the very
# first connection to a new Pi.
TRUST_NEW = os.environ.get("VX_SSH_TRUST", "").strip().lower() not in ("", "0", "false", "no")
_KNOWN_HOSTS = os.path.expanduser(os.environ.get("VX_KNOWN_HOSTS", "~/.ssh/known_hosts"))
_HOST_LABEL = "vectrex-pi"


def _client() -> paramiko.SSHClient:
    c = paramiko.SSHClient()
    try:
        c.load_system_host_keys()
    except Exception:  # noqa: BLE001
        pass
    if os.path.exists(_KNOWN_HOSTS):
        try:
            c.load_host_keys(_KNOWN_HOSTS)
        except Exception:  # noqa: BLE001
            pass
    # RejectPolicy (default) refuses unknown/changed keys -> no silent trust.
    c.set_missing_host_key_policy(
        paramiko.AutoAddPolicy() if TRUST_NEW else paramiko.RejectPolicy())
    return c


def _save_known(c: paramiko.SSHClient) -> None:
    try:
        key = c.get_transport().get_remote_server_key()
        fp = hashlib.sha256(key.asbytes()).digest()
        import base64
        sys.stderr.write("Trusted host key {} SHA256:{}\n".format(
            key.get_name(), base64.b64encode(fp).decode().rstrip("=")))
        os.makedirs(os.path.dirname(_KNOWN_HOSTS), exist_ok=True)
        c.save_host_keys(_KNOWN_HOSTS)
    except Exception:  # noqa: BLE001
        pass


def _try_socket(sockaddr, family, timeout) -> paramiko.SSHClient:
    s = socket.socket(family, socket.SOCK_STREAM)
    s.settimeout(timeout)
    s.connect(sockaddr)
    c = _client()
    kwargs = dict(sock=s, username=USER, timeout=timeout,
                  auth_timeout=180, banner_timeout=180)
    if PASSWORD:
        kwargs.update(password=PASSWORD, allow_agent=False, look_for_keys=False)
    else:
        kwargs.update(allow_agent=True, look_for_keys=True)
    c.connect(_HOST_LABEL, **kwargs)
    if TRUST_NEW:
        _save_known(c)
    return c


def connect(timeout: int = 60) -> paramiko.SSHClient:
    last = None
    # 1) Literal address override (VX_PI_ADDR): numeric, so getaddrinfo needs no
    #    mDNS and keeps the %scope_id for IPv6 link-local.
    if LITERAL_ADDR:
        try:
            info = socket.getaddrinfo(LITERAL_ADDR, 22, 0, socket.SOCK_STREAM)
            return _try_socket(info[0][4], info[0][0], timeout)
        except Exception as e:  # noqa: BLE001
            last = e
    # 2) mDNS hostname: IPv4 first (fast on same subnet), then IPv6 link-local.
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


def run(c: paramiko.SSHClient, cmd: str, timeout: int = 60, *, check: bool = False) -> str:
    _, o, e = c.exec_command(cmd, timeout=timeout)
    output = o.read().decode(errors="replace") + e.read().decode(errors="replace")
    if check:
        status = o.channel.recv_exit_status()
        if status:
            raise SystemExit(f"Remote operation failed (exit {status}): {output}")
    return output


def sudo_prefix(c: paramiko.SSHClient) -> str:
    """Return a shell prefix for privileged commands: 'sudo -n' when passwordless,
    else the password piped to 'sudo -S' (safely quoted). Fail clearly otherwise."""
    if "PASSWORDLESS" in run(c, "sudo -n true 2>&1 && echo PASSWORDLESS || echo NEEDPASS"):
        return "sudo -n"
    if PASSWORD:
        return f"echo {shlex.quote(PASSWORD)} | sudo -S"
    raise SystemExit(
        "sudo requires a password but none is configured. Set VX_PI_PASS or "
        "config.json pi.password, or enable passwordless (NOPASSWD) sudo on the Pi.")


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    arg = sys.argv[1] if len(sys.argv) > 1 else "hostname; hostname -I"
    # "@file" => read the remote command from a local file. Avoids the shell
    # mangling metacharacters ($(), 2>, pipes) in complex diagnostics.
    if arg.startswith("@"):
        with open(arg[1:], "r", encoding="utf-8") as fh:
            cmd = fh.read()
    else:
        cmd = arg
    c = connect()
    print(run(c, cmd, timeout=120))
    c.close()
