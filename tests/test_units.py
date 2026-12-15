#!/usr/bin/env python3
"""Device-free unit tests for the relay/telemetry/automations/mqtt modules.

Run:  python3 tests/test_units.py        (or: python3 -m unittest discover tests)
No camera, no docker, no network required (MQTT integration tests use an
in-process fake broker on 127.0.0.1; ffmpeg-dependent tests skip if absent).
"""
import importlib.util
import json
import os
import shutil
import socket
import struct
import subprocess
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RELAY = os.path.join(ROOT, "src", "relay")
ANALYSIS = os.path.join(ROOT, "src", "analysis")


def _load(name, filename, base=None):
    spec = importlib.util.spec_from_file_location(name, os.path.join(base or RELAY, filename))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


mqtt_client = _load("mqtt_client", "mqtt_client.py")
telemetry = _load("telemetry", "telemetry.py")
automations = _load("automations", "automations.py")
talk_relay = _load("talk_relay", "talk-relay.py")
try:
    sleep_analysis = _load("sleep_analysis", "sleep_analysis.py", ANALYSIS)
except ImportError:  # numpy not installed
    sleep_analysis = None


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
            def sendall(self, b):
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
            def sendall(self, b):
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
                    "nlpattern 0", "nlpattern 255", "tz 60", "tz 0",
                    "tz -840", "tz 840",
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
                    "quality 3", "nlpattern 256", "nlpattern -1",
                    "tz 841", "tz -841", "tz 60x", "tz",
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


# --------------------------------------------------------------- MQTT integ --

def _read_mqtt_packet(sock):
    """Minimal MQTT packet reader: -> (fixed-header byte, body) or None."""
    hdr = sock.recv(1)
    if not hdr:
        return None
    mult, length = 1, 0
    while True:
        b = sock.recv(1)
        if not b:
            return None
        b = b[0]
        length += (b & 0x7F) * mult
        mult *= 128
        if not b & 0x80:
            break
    body = b""
    while len(body) < length:
        chunk = sock.recv(length - len(body))
        if not chunk:
            return None
        body += chunk
    return hdr[0], body


class _FakeBroker:
    """Real TCP server speaking just enough MQTT 3.1.1 (CONNACK + PINGRESP)
    to exercise the client end-to-end on localhost. Records all packets."""

    def __init__(self, refuse=False):
        self.refuse = refuse
        self.lock = threading.Lock()
        self.packets = []
        self.connections = 0
        self._stop = False
        self.sock = socket.socket()
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(4)
        self.port = self.sock.getsockname()[1]
        self._t = threading.Thread(target=self._serve, daemon=True)
        self._t.start()

    def url(self):
        return f"mqtt://127.0.0.1:{self.port}"

    def wait_for(self, ptype, count, timeout=5.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            with self.lock:
                n = sum(1 for p, _ in self.packets if p == ptype)
            if n >= count:
                return True
            time.sleep(0.02)
        return False

    def _serve(self):
        while not self._stop:
            try:
                conn, _ = self.sock.accept()
            except OSError:
                return
            with self.lock:
                self.connections += 1
            threading.Thread(target=self._handle, args=(conn,), daemon=True).start()

    def _handle(self, conn):
        conn.settimeout(5)
        try:
            while True:
                pkt = _read_mqtt_packet(conn)
                if pkt is None:
                    break
                ptype, body = pkt
                with self.lock:
                    self.packets.append((ptype, body))
                if ptype == 0x10:  # CONNECT -> CONNACK
                    code = 5 if self.refuse else 0
                    conn.sendall(bytes([0x20, 0x02, 0x00, code]))
                elif ptype == 0xC0:  # PINGREQ -> PINGRESP
                    conn.sendall(bytes([0xD0, 0x00]))
        except (TimeoutError, OSError):
            pass
        finally:
            try:
                conn.close()
            except OSError:
                pass

    def stop(self):
        self._stop = True
        try:
            self.sock.close()
        except OSError:
            pass


def _parse_publish(body):
    """QoS0 PUBLISH body -> (topic, payload)."""
    n = struct.unpack("!H", body[:2])[0]
    topic = body[2:2 + n].decode()
    return topic, body[2 + n:]


class TestMqttIntegration(unittest.TestCase):
    def test_connect_publish_ping_roundtrip(self):
        broker = _FakeBroker()
        self.addCleanup(broker.stop)
        c = mqtt_client.MqttClient(broker.url(), client_id="t1", keepalive=30)
        c.connect()
        c.publish("vtech/telemetry", b'{"tempC": 240}')
        c.publish("vtech/events", b'{"event": "motion"}', retain=True)
        self.assertTrue(broker.wait_for(0x30, 1), "PUBLISH packet not seen")
        self.assertTrue(broker.wait_for(0x31, 1), "retained PUBLISH not seen")
        with broker.lock:
            packets = list(broker.packets)
        self.assertEqual(packets[0][0], 0x10)               # CONNECT first
        self.assertIn(b"t1", packets[0][1])                 # client id on wire
        pubs = [_parse_publish(b) for p, b in packets
                if p in (0x30, 0x31)]
        self.assertIn(("vtech/telemetry", b'{"tempC": 240}'), pubs)
        self.assertIn(("vtech/events", b'{"event": "motion"}'), pubs)
        c.close()

    def test_keepalive_ping(self):
        broker = _FakeBroker()
        self.addCleanup(broker.stop)
        c = mqtt_client.MqttClient(broker.url(), keepalive=1)
        c.connect()
        c._last_ping = time.monotonic() - 10  # keepalive window long elapsed
        c.maybe_ping()
        self.assertTrue(broker.wait_for(0xC0, 1), "PINGREQ not seen")
        c.close()

    def test_publish_reconnects_on_dead_socket(self):
        broker = _FakeBroker()
        self.addCleanup(broker.stop)
        c = mqtt_client.MqttClient(broker.url())
        c.connect()
        self.assertEqual(broker.connections, 1)
        c._sock.close()  # simulate broker dropping the connection
        c.publish("t", b"x")
        self.assertEqual(broker.connections, 2, "no reconnect happened")
        self.assertTrue(broker.wait_for(0x30, 1), "publish after reconnect lost")
        c.close()

    def test_connack_refused(self):
        broker = _FakeBroker(refuse=True)
        self.addCleanup(broker.stop)
        c = mqtt_client.MqttClient(broker.url())
        with self.assertRaises(ConnectionError):
            c.connect()


# ------------------------------------------------------- automations engine --

class _CallSink:
    """Callable sink: fire_* use `write(cmd)` and treat the return value as
    success; always truthy so the write_ctrl fallback never kicks in."""
    def __init__(self):
        self.calls = []
    def __call__(self, cmd):
        self.calls.append(cmd)
        return True
    def __iter__(self):
        return iter(self.calls)
    def __eq__(self, other):
        return self.calls == list(other)


class TestAutomationsEngine(unittest.TestCase):
    def test_schedule_fires_once_per_window(self):
        calls = _CallSink()
        last_fire = {}
        rules = [{"time": "21:30", "cmd": "nlnew 0", "name": "night"}]
        fired = automations.fire_schedule(rules, 1000.0, "21:30", "mon",
                                          last_fire, write=calls)
        self.assertEqual(fired, ["nlnew 0"])
        # inside the 90 s de-dup window -> no second fire
        fired = automations.fire_schedule(rules, 1050.0, "21:30", "mon",
                                          last_fire, write=calls)
        self.assertEqual(fired, [])
        # next day (window elapsed) -> fires again
        fired = automations.fire_schedule(rules, 86400.0, "21:30", "tue",
                                          last_fire, write=calls)
        self.assertEqual(fired, ["nlnew 0"])
        self.assertEqual(calls, ["nlnew 0", "nlnew 0"])

    def test_schedule_day_filter(self):
        calls = _CallSink()
        last_fire = {}
        rules = [{"time": "20:30", "days": ["mon", "tue"], "cmd": "lullaby 4"}]
        fired = automations.fire_schedule(rules, 1000.0, "20:30", "wed",
                                          last_fire, write=calls)
        self.assertEqual(fired, [])
        fired = automations.fire_schedule(rules, 2000.0, "20:30", "MON",
                                          last_fire, write=calls)
        self.assertEqual(fired, ["lullaby 4"])  # day match is case-insensitive

    def test_schedule_skips_bad_rules(self):
        calls = _CallSink()
        last_fire = {}
        rules = [
            {"time": "21:30", "enabled": False, "cmd": "nlnew 0"},
            {"time": "21:30", "cmd": "bad;cmd"},          # fails CMD_RE
            {"time": "21:30", "event": "motion", "cmd": "nlnew 1"},
        ]
        fired = automations.fire_schedule(rules, 1000.0, "21:30", "mon",
                                          last_fire, write=calls)
        self.assertEqual(fired, [])
        self.assertEqual(calls, [])

    def test_event_cooldown_and_guessing(self):
        calls = _CallSink()
        last_fire = {}
        rules = [{"event": "motion", "cmd": "nlnew 1", "cooldown_sec": 600}]
        # raw bridge line gets classified via _guess_event; junk lines ignored
        chunk = ('{"raw": "motion code=0x1fff ts=1"}\n'
                 "not-json\n"
                 '{"event": "sound"}\n')
        fired = automations.fire_events(rules, chunk, last_fire,
                                        now=1000.0, write=calls)
        self.assertEqual(fired, ["nlnew 1"])   # sound rule absent -> only motion
        # second motion event inside cooldown -> ignored
        fired = automations.fire_events(rules, '{"event": "motion"}', last_fire,
                                        now=1100.0, write=calls)
        self.assertEqual(fired, [])
        # cooldown elapsed -> fires again
        fired = automations.fire_events(rules, '{"event": "motion"}', last_fire,
                                        now=1700.0, write=calls)
        self.assertEqual(fired, ["nlnew 1"])
        self.assertEqual(calls, ["nlnew 1", "nlnew 1"])

    def test_event_disabled_rule_and_bad_cmd(self):
        calls = _CallSink()
        last_fire = {}
        rules = [
            {"event": "motion", "enabled": False, "cmd": "nlnew 1"},
            {"event": "motion", "cmd": "nlnew 1\nstop"},  # fails CMD_RE
        ]
        fired = automations.fire_events(rules, '{"event": "motion"}', last_fire,
                                        now=1.0, write=calls)
        self.assertEqual(fired, [])


# ------------------------------------------------------- telemetry pipeline --

PARAMS_LINE = ("[bridge] talk: params: tempC=235 tempF=74 track=0 timer=0s "
               "sound_sens=2 volume=3 motion_sens=50")


class TestTelemetryPipeline(unittest.TestCase):
    def test_parse_params_line(self):
        sample, event = telemetry.parse_log_line("TS", PARAMS_LINE)
        self.assertIsNone(event)
        self.assertEqual(sample["tempC"], 235)
        self.assertEqual(sample["volume"], 3)
        self.assertEqual(sample["ts"], "TS")

    def test_parse_event_line(self):
        sample, event = telemetry.parse_log_line(
            "TS", "[bridge] EVENT motion code=0x1fff ts=1700000000")
        self.assertIsNone(sample)
        self.assertEqual(event["raw"], "motion code=0x1fff ts=1700000000")
        self.assertEqual(event["ts"], "TS")

    def test_parse_unrelated_line(self):
        sample, event = telemetry.parse_log_line("TS", "some other log line")
        self.assertIsNone(sample)
        self.assertIsNone(event)

    def test_mqtt_publish_sends_json(self):
        class FakeMqtt:
            def __init__(self):
                self.sent = []
            def publish(self, topic, payload, retain=False):
                self.sent.append((topic, payload))
        fm = FakeMqtt()
        telemetry._mqtt_publish(fm, "vtech/telemetry", {"tempC": 235, "ts": "T"})
        self.assertEqual(len(fm.sent), 1)
        topic, payload = fm.sent[0]
        self.assertEqual(topic, "vtech/telemetry")
        self.assertEqual(json.loads(payload), {"tempC": 235, "ts": "T"})

    def test_mqtt_publish_swallows_errors(self):
        class BadMqtt:
            def publish(self, *a):
                raise OSError("broker down")
        telemetry._mqtt_publish(BadMqtt(), "t", {})  # must not raise

    def test_write_ctrl_to_fifo(self):
        """ctrl plumbing: write_ctrl delivers to a real fifo reader."""
        with tempfile.TemporaryDirectory() as d:
            ctrl = os.path.join(d, "talk-ctrl")
            os.mkfifo(ctrl)
            got = []

            def reader():
                with open(ctrl) as f:
                    got.append(f.read())
            t = threading.Thread(target=reader, daemon=True)
            t.start()
            orig = telemetry.CTRL
            telemetry.CTRL = ctrl
            try:
                self.assertTrue(telemetry.write_ctrl("get params"))
            finally:
                telemetry.CTRL = orig
            t.join(timeout=5)
            self.assertEqual(got, ["get params\n"])


# ------------------------------------------------- talk-relay HTTP wiring --

class TestTalkRelayHttp(unittest.TestCase):
    """HTTP handler wiring: request -> whitelist -> ctrl file / data files."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        d = self.tmp.name
        self.ctrl_path = os.path.join(d, "talk-ctrl")
        open(self.ctrl_path, "w").close()
        self._patch("CTRL", self.ctrl_path)
        events_path = os.path.join(d, "events.jsonl")
        with open(events_path, "w") as f:
            f.write('{"ts": "T1", "raw": "motion code=1"}\n')
        self._patch("EVENTS_PATH", events_path)
        telem_path = os.path.join(d, "telemetry.jsonl")
        with open(telem_path, "w") as f:
            f.write('{"tempC": 235, "ts": "T1"}\n')
        self._patch("TELEM_PATH", telem_path)
        self.srv = talk_relay.ThreadingHTTPServer(("127.0.0.1", 0),
                                                  talk_relay.Handler)
        self.port = self.srv.server_address[1]
        self.thread = threading.Thread(target=self.srv.serve_forever, daemon=True)
        self.thread.start()
        self.addCleanup(self._shutdown)

    def _patch(self, name, value):
        old = getattr(talk_relay, name)
        setattr(talk_relay, name, value)
        self.addCleanup(setattr, talk_relay, name, old)

    def _shutdown(self):
        self.srv.shutdown()
        self.srv.server_close()
        self.thread.join(timeout=5)
        self.tmp.cleanup()

    def _req(self, method, path, body=None):
        req = urllib.request.Request(f"http://127.0.0.1:{self.port}{path}",
                                     data=body, method=method)
        try:
            with urllib.request.urlopen(req, timeout=5) as r:
                return r.status, r.read()
        except urllib.error.HTTPError as e:
            return e.code, e.read()

    def test_health_telemetry_events(self):
        st, body = self._req("GET", "/health")
        self.assertEqual(st, 200)
        st, body = self._req("GET", "/telemetry")
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(body), [{"tempC": 235, "ts": "T1"}])
        st, body = self._req("GET", "/events")
        self.assertEqual(st, 200)
        data = json.loads(body)
        self.assertEqual(data["total"], 1)
        self.assertEqual(data["events"][0]["i"], 0)  # absolute line index
        self.assertEqual(data["events"][0]["raw"], "motion code=1")

    def test_ctrl_forwarding_and_whitelist(self):
        st, _ = self._req("POST", "/ctrl", b"vol 2")
        self.assertEqual(st, 200)
        st, _ = self._req("POST", "/ctrl", b"rm -rf /")
        self.assertEqual(st, 400)
        st, _ = self._req("POST", "/ctrl", b"night 1\nstop")
        self.assertEqual(st, 400)
        with open(self.ctrl_path) as f:
            self.assertEqual(f.read(), "vol 2\n")

    def test_unknown_route_404(self):
        st, _ = self._req("GET", "/nope")
        self.assertEqual(st, 404)
        st, _ = self._req("POST", "/nope", b"x")
        self.assertEqual(st, 404)


# --------------------------------------------------------- sleep analysis --

@unittest.skipIf(sleep_analysis is None, "numpy not installed")
class TestSleepAnalysis(unittest.TestCase):
    def test_denoise_removes_isolated_pixels(self):
        np = sleep_analysis.np
        mask = np.zeros((7, 7), bool)
        mask[3, 3] = True                  # isolated pixel -> gone
        mask[0:3, 0:3] = True              # solid 3x3 block -> survives
        out = sleep_analysis.denoise(mask)
        self.assertFalse(out[3, 3])
        self.assertTrue(out[1, 1])

    def test_label_two_blobs(self):
        np = sleep_analysis.np
        mask = np.zeros((10, 10), bool)
        mask[1:3, 1:3] = True
        mask[7:9, 7:9] = True
        blobs = sleep_analysis.label(mask)
        self.assertEqual(len(blobs), 2)
        self.assertEqual(sorted(b["area"] for b in blobs), [4, 4])
        cents = sorted((round(b["cx"], 1), round(b["cy"], 1)) for b in blobs)
        self.assertEqual(cents, [(1.5, 1.5), (7.5, 7.5)])

    def test_label_8connect_merges_diagonal(self):
        np = sleep_analysis.np
        mask = np.zeros((4, 4), bool)
        mask[0, 0] = True
        mask[1, 1] = True   # diagonal -> one 8-connected blob
        self.assertEqual(len(sleep_analysis.label(mask)), 1)

    def test_tracker_identity_and_gap(self):
        t = sleep_analysis.Tracker(max_dist=20.0, max_gap=3)
        t.step(0, [{"cx": 5.0, "cy": 5.0}])
        t.step(1, [{"cx": 6.0, "cy": 5.0}])   # close by -> same track
        self.assertEqual(t.next_id, 1)
        self.assertEqual(len(t.tracks), 1)
        self.assertEqual(t.tracks[0]["frames"], 2)
        t.step(2, [{"cx": 300.0, "cy": 5.0}])  # far -> new track
        self.assertEqual(t.next_id, 2)
        t.step(10, [{"cx": 300.0, "cy": 5.0}])  # track 0 stale > max_gap
        self.assertIn("end", t.tracks[0])

    def test_analyze_and_html_report(self):
        np = sleep_analysis.np
        frames = []
        for i in range(10):
            fr = np.zeros((48, 64), np.uint8)
            if i >= 5:  # bright blob appears (median bg then differs)
                fr[10:20, 20:30] = 255
            frames.append(fr)
        orig = sleep_analysis.frame_iter
        sleep_analysis.frame_iter = lambda *a, **k: iter(enumerate(frames))
        self.addCleanup(setattr, sleep_analysis, "frame_iter", orig)
        with tempfile.TemporaryDirectory() as d:
            jsonl = os.path.join(d, "a.jsonl")
            summary, minutes, tracker = sleep_analysis.analyze(
                "fake.mkv", fps=1.0, thresh=12, min_area=10, width=64,
                jsonl_path=jsonl)
            self.assertEqual(summary["frames"], 10)
            self.assertEqual(summary["persons_total"], 1)
            with open(jsonl) as f:
                self.assertEqual(json.loads(f.read())["file"], "fake.mkv")
            html_path = os.path.join(d, "r.html")
            sleep_analysis.html_report(summary, minutes, tracker, html_path)
            with open(html_path) as f:
                html = f.read()
            self.assertIn("Nacht-Analyse", html)
            self.assertIn("Person #0", html)

    def test_frame_iter_ffmpeg(self):
        if not shutil.which("ffmpeg") or not shutil.which("ffprobe"):
            self.skipTest("ffmpeg/ffprobe not installed")
        with tempfile.TemporaryDirectory() as d:
            vid = os.path.join(d, "v.mp4")
            subprocess.run(
                ["ffmpeg", "-v", "error", "-f", "lavfi",
                 "-i", "testsrc=size=64x48:rate=10", "-t", "1",
                 "-pix_fmt", "yuv420p", vid],
                check=True, capture_output=True)
            frames = list(sleep_analysis.frame_iter(vid, 2, 32))
        self.assertEqual(len(frames), 2)
        idx, arr = frames[0]
        self.assertEqual(idx, 0)
        self.assertEqual(arr.shape, (24, 32))  # aspect-preserved, even height
        self.assertEqual(arr.dtype, __import__("numpy").uint8)


# -------------------------------------------------------- HA config yaml --

class TestHomeAssistantConfig(unittest.TestCase):
    def test_example_yaml_structure(self):
        try:
            import yaml
        except ImportError:
            self.skipTest("pyyaml not installed")
        path = os.path.join(ROOT, "src", "bridge", "home-assistant",
                            "vtech_baby.example.yaml")
        with open(path) as f:
            cfg = yaml.safe_load(f)
        self.assertIn("camera", cfg)
        cam = cfg["camera"][0]
        self.assertEqual(cam["platform"], "ffmpeg")
        self.assertTrue(cam["input"].startswith("rtsp://"))

    def test_rules_example_json(self):
        path = os.path.join(ROOT, "automations", "rules.example.json")
        with open(path) as f:
            data = json.load(f)
        rules = data.get("rules", [])
        self.assertTrue(rules)
        for r in rules:
            self.assertRegex(r["cmd"], automations.CMD_RE)
            self.assertIsInstance(r.get("enabled", True), bool)
            if "cooldown_sec" in r:
                self.assertIsInstance(r["cooldown_sec"], int)


if __name__ == "__main__":
    unittest.main(verbosity=2)
