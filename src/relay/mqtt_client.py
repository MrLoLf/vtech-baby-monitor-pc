#!/usr/bin/env python3
"""Minimal dependency-free MQTT 3.1.1 client (publisher-only).

Just enough of the protocol for local telemetry: CONNECT (optionally with
username/password), QoS0 PUBLISH (optionally retained), PINGREQ keepalive
and transparent reconnect. No TLS (local broker only); for mqtt+tls use a
real client.

Usage:
    from mqtt_client import MqttClient
    c = MqttClient("mqtt://user:pass@127.0.0.1:1883")
    c.connect()
    c.publish("vtech/telemetry", b'{"tempC": 240}')
"""
import re
import socket
import struct
import time

_URL_RE = re.compile(
    r"^mqtt://(?:(?P<user>[^:@/]*)(?::(?P<pass>[^@/]*))?@)?"
    r"(?P<host>[^:/?]+)(?::(?P<port>\d+))?$"
)


def _enc_str(s: str) -> bytes:
    b = s.encode()
    return struct.pack("!H", len(b)) + b


class MqttClient:
    def __init__(self, url: str, client_id: str = "vtech-baby-monitor",
                 keepalive: int = 60, timeout: float = 5.0):
        m = _URL_RE.match(url)
        if not m:
            raise ValueError(f"bad mqtt url: {url!r}")
        self.host = m.group("host")
        self.port = int(m.group("port") or 1883)
        self.user = m.group("user") or None
        self.password = m.group("pass") or None
        self.client_id = client_id
        self.keepalive = keepalive
        self.timeout = timeout
        self._sock = None
        self._last_ping = 0.0

    # --- connection -------------------------------------------------------
    def connect(self) -> None:
        self.close()
        s = socket.create_connection((self.host, self.port), self.timeout)
        s.settimeout(self.timeout)
        self._sock = s  # _send/_recv_exact write through self._sock
        flags = 0x02  # clean session
        payload = _enc_str(self.client_id)
        if self.user:
            flags |= 0x80
            payload += _enc_str(self.user)
            if self.password:
                flags |= 0x40
                payload += _enc_str(self.password)
        var = _enc_str("MQTT") + bytes([4, flags]) + struct.pack("!H", self.keepalive)
        self._send(0x10, var + payload)
        # CONNACK: 0x20 0x02 <session-present> <return-code>
        resp = self._recv_exact(4)
        if resp[0] != 0x20 or resp[3] != 0:
            raise ConnectionError(f"CONNACK refused (code={resp[3]})")
        self._sock = s
        self._last_ping = time.monotonic()

    def close(self) -> None:
        if self._sock:
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None

    # --- publish ----------------------------------------------------------
    def publish(self, topic: str, payload: bytes, retain: bool = False) -> None:
        """QoS0 publish; reconnects once on a dead socket."""
        if self._sock is None:
            self.connect()
        try:
            self._publish_inner(topic, payload, retain)
            self._last_ping = time.monotonic()
        except (OSError, ConnectionError):
            self.close()
            self.connect()
            self._publish_inner(topic, payload, retain)
            self._last_ping = time.monotonic()

    def _publish_inner(self, topic: str, payload: bytes, retain: bool) -> None:
        hdr = 0x30 | (0x01 if retain else 0)  # QoS0
        self._send(hdr, _enc_str(topic) + payload)

    def maybe_ping(self) -> None:
        """Send PINGREQ when the keepalive window elapsed (called from the
        publisher loop so an idle connection is not dropped by the broker)."""
        if self._sock and time.monotonic() - self._last_ping > self.keepalive / 2:
            self._send(0xC0, b"")
            self._last_ping = time.monotonic()

    # --- wire helpers -----------------------------------------------------
    def _send(self, cmd: int, body: bytes) -> None:
        # Remaining-length varint (MQTT spec, up to 4 bytes).
        n = len(body)
        out = bytearray()
        while True:
            b = n % 128
            n //= 128
            if n > 0:
                b |= 0x80
            out.append(b)
            if n == 0:
                break
        self._sock.sendall(bytes([cmd]) + bytes(out) + body)

    def _recv_exact(self, n: int) -> bytes:
        buf = b""
        while len(buf) < n:
            chunk = self._sock.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("connection closed by broker")
            buf += chunk
        return buf
