"""Client for the dev-canxl 'vcan-udp' virtual CAN bus.

Each datagram = 4-byte magic "CXL2" + one wire frame.  The QNX node is the bus
hub: frames we send are received by /dev/canxl0 and forwarded to the other
peers; frames sent on QNX (or by other peers) are forwarded to us once QNX
knows our address (it learns it from any datagram we send, incl. keepalives).
"""

from __future__ import annotations

import socket
import struct
import time

from .frame import VCAN_MAGIC, VCAN_PORT, Frame

_MAGIC = struct.pack(">I", VCAN_MAGIC)
KEEPALIVE_INTERVAL = 30.0


class VCanBus:
    def __init__(self, qnx_host: str, port: int = VCAN_PORT, local_port: int = 0, validate: bool = True):
        self.remote = (qnx_host, port)
        self.validate = validate
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
        self.sock.bind(("0.0.0.0", local_port))
        self._last_tx = 0.0

    def close(self) -> None:
        self.sock.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def send(self, frame: Frame) -> None:
        if self.validate:
            frame.validate()
        self.sock.sendto(_MAGIC + frame.encode(), self.remote)
        self._last_tx = time.monotonic()

    def keepalive(self, force: bool = False) -> None:
        """Register/refresh this endpoint as a bus peer without sending a frame."""
        if force or time.monotonic() - self._last_tx > KEEPALIVE_INTERVAL:
            self.sock.sendto(_MAGIC, self.remote)
            self._last_tx = time.monotonic()

    def recv(self, timeout: float | None = None) -> Frame | None:
        """Receive one frame from the bus (None on timeout)."""
        deadline = None if timeout is None else time.monotonic() + timeout
        while True:
            remaining = None if deadline is None else max(0.0, deadline - time.monotonic())
            self.sock.settimeout(remaining)
            try:
                data, _ = self.sock.recvfrom(65535)
            except (socket.timeout, BlockingIOError):
                return None
            if len(data) > 4 and data[:4] == _MAGIC:
                try:
                    return Frame.decode(memoryview(data)[4:])
                except ValueError:
                    continue
            if deadline is not None and time.monotonic() >= deadline:
                return None
