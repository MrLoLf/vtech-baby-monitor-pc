#!/usr/bin/env python3
"""Device-free unit tests for the relay/telemetry/automations/mqtt modules.

Run:  python3 tests/test_units.py        (or: python3 -m unittest discover tests)
No camera, no docker, no network required.
"""
import importlib.util
import json
import os
import re
import struct
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RELAY = os.path.join(ROOT, "src", "relay")


def _load(name, filename):
    spec = importlib.util.spec_from_file_location(name, os.path.join(RELAY, filename))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


mqtt_client = _load("mqtt_client", "mqtt_client.py")
telemetry = _load("telemetry", "telemetry.py")
automations = _load("automations", "automations.py")
talk_relay = _load("talk_relay", "talk-relay.py")


class TestMqttUrl(unittest.TestCase):
    def test_full_url(self):
        c = mqtt_client.MqttClient("mqtt://user:pass@127.0.0.1:1884")
        self.assertEqual(c.host, "127.0.0.1")
        self.assertEqual(c.port, 1884)
        self.assertEqual(c.user, "user")
        self.assertEqual(c.password, "pass")

    def test_bare_url(self):
        c = mqtt_client.MqttClient("mqtt://localhost")
        self.assertEqual(c.host, "localhost")
        self.assertEqual(c.port, 1883)
        self.assertIsNone(c.user)
        self.assertIsNone(c.password)

    def test_user_only(self):
        c = mqtt_client.MqttClient("mqtt://user@host:1883")
        self.assertEqual(c.user, "user")
        self.assertIsNone(c.password)

    def test_bad_urls(self):
        for url in ("http://x", "mqtt://", "://x", "mqtt://host:notaport",
                    "", "mqtt://user:pass@host:1883/extra"):
            with self.assertRaises(ValueError, msg=url):
                mqtt_client.MqttClient(url)


class TestMqttWire(unittest.TestCase):
    def test_enc_str(self):
        self.assertEqual(mqtt_client._enc_str("MQTT"), b"\x00\x04MQTT")
        self.assertEqual(mqtt_client._enc_str(""), b"\x00\x00")

    def test_send_varint(self):
        c = mqtt_client.MqttClient("mqtt://x")

        class FakeSock:
            def __init__(self):
                self.data = b""
            def write(self, b):
                self.data += b

        sock = FakeSock()
        c._sock = sock
        # small body: single-byte remaining length
        c._send(0x30, b"ab")
        self.assertEqual(sock.data, bytes([0x30, 2]) + b"ab")
        # 300-byte body: two-byte varint (300 = 0b100101100 -> 0xAC 0x02)
        sock.data = b""
        c._send(0x30, b"x" * 300)
        self.assertEqual(sock.data[:3], bytes([0x30, 0xAC, 0x02]))
        self.assertEqual(len(sock.data), 3 + 300)

    def test_connect_packet(self):
        """CONNECT wire format against a fake broker socket."""
        c = mqtt_client.MqttClient("mqtt://u:p@h", client_id="cid", keepalive=30)

        class FakeSock:
            def __init__(self):
                self.written = b""
            def write(self, b):
                self.written += b
            def recv(self, n):
                # CONNACK: session not present, return code 0
                return bytes([0x20, 0x02, 0x00, 0x00])
            def settimeout(self, t):
                pass
            def close(self):
                pass

        sock = FakeSock()
        orig = mqtt_client.socket.create_connection
        mqtt_client.socket.create_connection = lambda *a, **k: sock
        try:
            c.connect()
        finally:
            mqtt_client.socket.create_connection = orig
        # fixed header 0x10, then varint length, then variable header
        self.assertEqual(sock.written[0], 0x10)
        body = sock.written
        # remaining length
        self.assertEqual(body[1], len(body) - 2)
        # protocol name + level + flags + keepalive
        self.assertIn(b"\x00\x04MQTT\x04", body)
        # layout: hdr(1) len(1) name(6 incl. length prefix) level(1) flags
        flags = body[body.index(b"\x00\x04MQTT") + 7]
        self.assertTrue(flags & 0x02)  # clean session
        self.assertTrue(flags & 0x80)  # user name
        self.assertTrue(flags & 0x40)  # password
        self.assertIn(struct.pack("!H", 30), body)
        self.assertIn(b"\x00\x03cid", body)
        self.assertIn(b"\x00\x01u", body)
        self.assertIn(b"\x00\x01p", body)


class TestTelemetryParsing(unittest.TestCase):
    def test_params_re(self):
        line = ("[bridge] talk: params: tempC=235 tempF=74 track=0 timer=0s "
                "sound_sens=2 volume=3 motion_sens=50")
        m = telemetry.PARAMS_RE.search(line)
        self.assertIsNotNone(m)
        self.assertEqual(m.group("tempC"), "235")
        self.assertEqual(m.group("tempF"), "74")
        self.assertEqual(m.group("motion_sens"), "50")

    def test_params_re_negative_temp(self):
        line = "talk: params: tempC=-5 tempF=23 track=2 timer=900s sound_sens=1 volume=0 motion_sens=25"
        m = telemetry.PARAMS_RE.search(line)
        self.assertIsNotNone(m)
        self.assertEqual(m.group("tempC"), "-5")

    def test_event_re(self):
        line = "[bridge] EVENT motion code=0x1fff ts=1700000000"
        m = telemetry.EVENT_RE.search(line)
        self.assertIsNotNone(m)
        self.assertEqual(m.group("rest"), "motion code=0x1fff ts=1700000000")

    def test_iso_minus_format(self):
        s = telemetry._iso_minus(60)
        self.assertRegex(s, r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}[+-]\d{4}$")


class TestAutomations(unittest.TestCase):
    def test_cmd_re_accepts(self):
        for cmd in ("night 1", "vol 3", "lullaby 7", "lullabystop", "led 0",
                    "get params", "motion 50 1"):
            self.assertRegex(cmd, automations.CMD_RE, msg=cmd)

    def test_cmd_re_rejects_injection(self):
        # CMD_RE allows command + up to 5 args (6 tokens); 7 tokens must fail.
        for cmd in ("night 1; rm -rf /", "night 1\nstop",
                    "foo bar baz qux quux extra token",
                    "", "night $HOME", "night 1 | sh", "night `id`", "a\tb"):
            self.assertNotRegex(cmd, automations.CMD_RE, msg=cmd)

    def test_guess_event(self):
        self.assertEqual(automations._guess_event("motion code=0x1fff"), "motion")
        self.assertEqual(automations._guess_event("sound level=42"), "sound")
        self.assertEqual(automations._guess_event("baby cry detected"), "sound")
        self.assertIsNone(automations._guess_event("temp tempC=24"))
        self.assertIsNone(automations._guess_event(""))


class TestTalkRelayWhitelist(unittest.TestCase):
    def test_allowed(self):
        for cmd in ("night 0", "night 3", "nv 2", "lullaby 9", "lullabystop",
                    "nightrgb 255 128 0", "nightrgb 0 0 0", "nlnew 1",
                    "nlbright 1 100", "nltimer 1 60", "nltimer 0 0",
                    "vol 5", "lulltimer 30", "led 0", "dst 1",
                    "motion 50 1", "sound 1", "tempdet 1 400 300", "tempdet 0 100 50",
                    "quality 2", "get params", "get tz", "start", "stop",
                    "raw 7a2 01", "raw 1fff aabbcc"):
            self.assertTrue(talk_relay.ctrl_allowed(cmd), msg=cmd)

    def test_rejected(self):
        for cmd in ("", "night 9", "night -1", "vol 6", "foo", "get all",
                    "raw 7a2", "raw 7a2 zz", "raw 7a2 " + "ab" * 65,
                    "night 1\nstop", "night 1; reboot", "start extra",
                    "nightrgb 256 0 0", "nltimer 1 1441", "lulltimer 20",
                    "motion 51 1", "tempdet 1 401 300", "tempdet 1 400 301",
                    "quality 3",
                    "lullaby 10", "led 2"):
            self.assertFalse(talk_relay.ctrl_allowed(cmd), msg=cmd)

    def test_raw_cap(self):
        # payload cap is 64 bytes -> 128 hex chars max, 129 must fail
        self.assertTrue(talk_relay.ctrl_allowed("raw 7a2 " + "ab" * 64))
        self.assertFalse(talk_relay.ctrl_allowed("raw 7a2 " + "ab" * 65))


class TestMusicPlayerState(unittest.TestCase):
    def test_idle(self):
        p = talk_relay.MusicPlayer()
        self.assertFalse(p.active())
        st = p.status()
        self.assertFalse(st["playing"])
        self.assertEqual(st["source"], "")
        self.assertFalse(p.stop())  # nothing to stop

    def test_decoder_cmd_file(self):
        import shutil
        if not shutil.which("ffmpeg"):
            self.skipTest("ffmpeg not installed")
        p = talk_relay.MusicPlayer()
        cmd = p._decoder_cmd(file="/tmp/x.mp3")
        self.assertIn("-f", cmd)
        self.assertEqual(cmd[cmd.index("-f") + 1], "s16le")
        self.assertEqual(cmd[cmd.index("-ar") + 1], "8000")
        self.assertEqual(cmd[cmd.index("-ac") + 1], "1")

    def test_play_rejects_double_start(self):
        p = talk_relay.MusicPlayer()
        p.proc = object()  # fake "playing"
        with self.assertRaises(RuntimeError):
            p.play(file="/tmp/x.mp3")


class TestTelemetryDedup(unittest.TestCase):
    """The dedup logic in telemetry.main() is 'ts <= last_ts: skip' over
    timestamp-sorted docker log lines; verify the comparison semantics the
    loop relies on (string compare of RFC3339 timestamps)."""

    def test_timestamp_ordering(self):
        a = "2026-05-01T12:00:00.123456789Z"
        b = "2026-05-01T12:00:01.000000000Z"
        self.assertLess(a, b)
        last = a
        self.assertFalse(b <= last)   # newer -> process
        self.assertTrue(a <= last)    # same/older -> skip


if __name__ == "__main__":
    unittest.main(verbosity=2)