"""ssh helpers for the QNX target (root login with the image's dedicated key)."""

from __future__ import annotations

import os
import subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
SSH_KEY = os.environ.get("CANXL_SSH_KEY", os.path.join(REPO, "image", "ssh", "id_ed25519"))
START_SCRIPT = "/system/etc/startup/canxl-start.sh"
CONSUMERS = ("canxl-rt", "canxl-app")  # SLM components of the two latency-probe consumers


def have_key() -> bool:
    return os.path.exists(SSH_KEY)


def ssh_cmd(host: str) -> list[str]:
    return ["ssh", "-i", SSH_KEY, "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
            "-o", "LogLevel=ERROR", "-o", "ConnectTimeout=3", "-o", "BatchMode=yes", f"root@{host}"]


def ssh(host: str, command: str, timeout: float = 20.0, check: bool = False) -> subprocess.CompletedProcess:
    return subprocess.run(ssh_cmd(host) + [command], capture_output=True, text=True, timeout=timeout, check=check)


def ssh_bg(host: str, command: str, capture: bool = False) -> subprocess.Popen:
    out = subprocess.PIPE if capture else subprocess.DEVNULL
    return subprocess.Popen(ssh_cmd(host) + [command], stdout=out, stderr=subprocess.DEVNULL, text=capture)


def restart_stack(host: str, prio: str | None = None, trace: int | None = None) -> str:
    env = []
    if prio:
        env.append(f"CANXL_PRIO={prio}")
    if trace is not None:
        env.append(f"CANXL_TRACE={trace}")
    r = ssh(host, f"{' '.join(env)} {START_SCRIPT} restart", timeout=30)
    return (r.stdout + r.stderr).strip()


def consumers(host: str, start: bool) -> str:
    """Start or stop the SLM-supervised latency-probe consumers."""
    verb = "start" if start else "stop"
    r = ssh(host, "slmctl " + " ".join(f'"{verb} {c}"' for c in CONSUMERS))
    return (r.stdout + r.stderr).strip()


def processes(host: str) -> str:
    r = ssh(host, "pidin -f anpl | grep -E 'dev-canxl|can-consumer|dlt-lite|cxl-load'")
    return r.stdout
