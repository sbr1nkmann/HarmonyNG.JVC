#!/usr/bin/env python3
"""Tests of jvc_projector: the plugin runs as on the Hub, against a fake projector (TCP) and a fake
Hub (datagram socket). Run from the repository root: python3 test/test_jvc_projector.py"""
import http.server
import json
import os
import shutil
import socket
import socketserver
import subprocess
import tempfile
import threading
import time
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CC = os.environ.get("CC", "gcc")
# Shorter timings for the tests; the code's defaults are the same code
FAST = ["-DGREET_MS=300", "-DANSWER_MS=500", "-DPJACK_MS=1000", "-DPENDING_STEP_MS=200", "-DPENDING_MAX_MS=5000",
        "-DSTATE_POLL_MS=300", "-DSTATE_GONE_MS=300", "-DSTATE_FAST_MS=100", "-DHEARTBEAT_MS=800",
        "-DREPORT_GAP_MS=400"]


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


API_PORT = free_port()
FAST.append("-DHUB_API_PORT=%d" % API_PORT)


def read_n(sock, n):
    data = b""
    while len(data) < n:
        chunk = sock.recv(n - len(data))
        if not chunk:
            break
        data += chunk
    return data


class FakeProjector:
    """handshake: 'ok' (PJ_OK, PJREQ, PJACK), 'ng' (PJ_NG), 'none' (no greeting at all).
    power state '0' standby, '1' on, '2' cool-down; cool_left counts status requests in cool-down."""

    def __init__(self, handshake="ok", state="0", cool_left=0, refuse_off=0, refuse_input=0):
        self.handshake = handshake
        self.state = state
        self.cool_left = cool_left
        self.refuse_off = refuse_off  # power-offs refused after power-on
        self.refuse_input = refuse_input  # inputs refused while warming up
        self.response_delay = 0.02
        self.frames = []
        self.lock = threading.Lock()
        self.server = socketserver.ThreadingTCPServer(("127.0.0.1", 0), self._handler())
        self.server.daemon_threads = True
        self.port = self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def close(self):
        self.server.shutdown()
        self.server.server_close()

    def _handler(self):
        proj = self

        class Handler(socketserver.BaseRequestHandler):
            def handle(self):
                sock = self.request
                if proj.handshake == "ok":
                    sock.sendall(b"PJ_OK")
                    if read_n(sock, 5) != b"PJREQ":
                        return
                    sock.sendall(b"PJACK")
                elif proj.handshake == "ng":
                    sock.sendall(b"PJ_NG")
                    return
                buf = b""
                while True:
                    data = sock.recv(1024)
                    if not data:
                        return
                    buf += data
                    while b"\x0a" in buf:
                        frame, buf = buf.split(b"\x0a", 1)
                        proj.on_frame(frame, sock)

        return Handler

    def on_frame(self, frame, sock):
        with self.lock:
            hdr, unit, cmd, data = frame[0], frame[1:3], frame[3:5], frame[5:]
            assert unit == b"\x89\x01", frame
            self.frames.append((hdr, cmd, data))
            if hdr == 0x3F:  # reference: power state
                if self.state == "2":
                    if self.cool_left > 0:
                        self.cool_left -= 1
                    else:
                        self.state = "0"
                # as in the JVC manual: first the ACK, then the response
                sock.sendall(bytes([0x06, 0x89, 0x01]) + cmd + b"\x0a")
                time.sleep(self.response_delay)
                sock.sendall(bytes([0x40, 0x89, 0x01]) + cmd + self.state.encode() + b"\x0a")
                return
            ok = False
            if cmd == b"PW":
                if data == b"1" and self.state == "0":
                    self.state, ok = "1", True
                elif data == b"0" and self.state == "1":
                    if self.refuse_off > 0:
                        self.refuse_off -= 1
                    else:
                        self.state, ok = "2" if self.cool_left else "0", True
            elif cmd == b"IP" and self.refuse_input > 0:
                self.refuse_input -= 1
            elif cmd in (b"IP", b"RC", b"IS", b"IN"):  # IS: ISMA (mask), IN: INML (lens memory)
                ok = self.state == "1"
            if ok:
                sock.sendall(bytes([0x06, 0x89, 0x01]) + cmd + b"\x0a")

    def ops(self, cmd):
        with self.lock:
            return [(h, d) for (h, c, d) in self.frames if h == 0x21 and c == cmd]


class Plugin:
    """The plugin binary with a fake Hub: commands go to its socket, replies come back"""

    def __init__(self, binary, workdir):
        self.sock_path = os.path.join(workdir, "plugin.sock")
        self.hub_path = os.path.join(workdir, "hub.sock")
        self.hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.hub.bind(self.hub_path)
        self.hub.settimeout(5)
        env = dict(os.environ, HARMONY_HUB_SOCKET=self.hub_path, HARMONY_PLUGIN_DATA=workdir)
        self.log = open(os.path.join(workdir, "plugin.log"), "w")
        self.proc = subprocess.Popen([binary, self.sock_path], env=env, stdout=self.log, stderr=subprocess.STDOUT)
        for _ in range(100):
            if os.path.exists(self.sock_path):
                break
            time.sleep(0.02)
        self.out = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)

    def send(self, **cmd):
        cmd.setdefault("action", "tap")
        self.out.sendto(json.dumps(cmd).encode(), self.sock_path)

    def reply(self, timeout=5):
        self.hub.settimeout(timeout)
        try:
            return json.loads(self.hub.recv(4096).decode())
        except socket.timeout:
            return None

    def stop(self):
        self.proc.terminate()
        self.proc.wait(timeout=5)
        self.log.close()
        self.out.close()
        self.hub.close()


class PluginCase(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="jvc-test-")
        cls.binary = os.path.join(cls.tmp, "jvc_projector")
        cmd = [CC, "-Wall", "-Werror", "-Os", "-I", os.path.join(ROOT, "common"), *FAST,
               os.path.join(ROOT, "jvc_projector.c"), "-o", cls.binary]
        subprocess.run(cmd, check=True)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def setUp(self):
        self.workdir = tempfile.mkdtemp(prefix="jvc-case-", dir=self.tmp)
        self.proj = None
        self.plugin = None

    def tearDown(self):
        if self.plugin:
            self.plugin.stop()
        if self.proj:
            self.proj.close()

    def start(self, **proj_args):
        self.proj = FakeProjector(**proj_args)
        self.plugin = Plugin(self.binary, self.workdir)
        return self.proj, self.plugin

    def command(self, name, **extra):
        self.plugin.send(command=name, host="127.0.0.1", port=self.proj.port, id=name, **extra)
        return self.plugin.reply()


class JvcProjectorTests(PluginCase):
    def test_power_on_with_handshake(self):
        proj, plug = self.start(state="0")
        r = self.command("PowerOn")
        self.assertEqual(r, {"id": "PowerOn", "ok": True})
        self.assertEqual(proj.state, "1")
        self.assertEqual(proj.ops(b"PW"), [(0x21, b"1")])

    def test_power_off(self):
        proj, plug = self.start(state="1")
        r = self.command("PowerOff")
        self.assertEqual(r, {"id": "PowerOff", "ok": True})
        self.assertEqual(proj.state, "0")
        self.assertEqual(proj.ops(b"PW")[-1], (0x21, b"0"))

    def test_power_toggle_turns_off_when_on(self):
        proj, plug = self.start(state="1")
        r = self.command("PowerToggle")
        self.assertEqual(r, {"id": "PowerToggle", "ok": True})
        self.assertEqual(proj.state, "0")

    def test_hdmi2_selects_input_7(self):
        proj, plug = self.start(state="1")
        r = self.command("HDMI2")
        self.assertEqual(r, {"id": "HDMI2", "ok": True})
        self.assertEqual(proj.ops(b"IP"), [(0x21, b"7")])

    def test_remote_menu_sends_its_code(self):
        proj, plug = self.start(state="1")
        r = self.command("Menu")
        self.assertEqual(r, {"id": "Menu", "ok": True})
        self.assertEqual(proj.ops(b"RC"), [(0x21, b"732E")])

    def test_remote_picture_mode_code(self):
        proj, plug = self.start(state="1")
        self.command("PictureMode")
        self.assertEqual(proj.ops(b"RC"), [(0x21, b"73F4")])

    def test_mask_commands_send_isma(self):
        # JVC external control spec, table "MASK CMD DATA": 0 Custom 1, 1 Custom 2, 2 Off, 3 Custom 3
        proj, plug = self.start(state="1")
        for name in ("MaskOff", "MaskCustom1", "MaskCustom2", "MaskCustom3"):
            self.assertEqual(self.command(name), {"id": name, "ok": True})
        self.assertEqual([d for _, d in proj.ops(b"IS")], [b"MA2", b"MA0", b"MA1", b"MA3"])

    def test_lens_memory_sends_inml(self):
        proj, plug = self.start(state="1")
        for n in (1, 2, 10):
            self.assertTrue(self.command("LensMemory%d" % n)["ok"])
        self.assertEqual([d for _, d in proj.ops(b"IN")], [b"ML0", b"ML1", b"ML9"])

    def test_refused_setting_is_reported(self):
        proj, plug = self.start(state="0")
        r = self.command("MaskCustom1")
        self.assertFalse(r["ok"])
        self.assertIn("did not accept", r["reason"])

    def test_unknown_command_is_refused(self):
        proj, plug = self.start(state="1")
        r = self.command("Disco")
        self.assertEqual(r, {"id": "Disco", "ok": False, "reason": "unknown command"})

    def test_missing_host_is_refused(self):
        proj, plug = self.start(state="1")
        plug.send(command="PowerOn", id="nohost")
        self.assertEqual(plug.reply(), {"id": "nohost", "ok": False, "reason": "missing projector IP address"})

    def test_unreachable_projector(self):
        s = socket.socket()
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
        s.close()
        self.plugin = Plugin(self.binary, self.workdir)
        self.plugin.send(command="PowerOn", host="127.0.0.1", port=port, id="down")
        r = self.plugin.reply()
        self.assertFalse(r["ok"])
        self.assertIn("not reachable", r["reason"])

    def test_refused_handshake(self):
        proj, plug = self.start(handshake="ng", state="1")
        r = self.command("HDMI1")
        self.assertFalse(r["ok"])
        self.assertIn("refused", r["reason"])

    def test_projector_without_greeting_is_used(self):
        proj, plug = self.start(handshake="none", state="1")
        r = self.command("HDMI1")
        self.assertEqual(r, {"id": "HDMI1", "ok": True})
        self.assertEqual(proj.ops(b"IP"), [(0x21, b"6")])

    def test_power_on_repeats_during_cool_down(self):
        # Cool-down: the first power-on gets no ACK; the plugin asks the state and repeats
        # the command once the projector is in standby again
        proj, plug = self.start(state="2", cool_left=2)
        plug.send(command="PowerOn", host="127.0.0.1", port=proj.port, id="cool")
        self.assertIsNone(plug.reply(timeout=1))  # no ACK yet: no reply
        deadline = time.time() + 10
        while time.time() < deadline and proj.state != "1":
            time.sleep(0.05)
        self.assertEqual(proj.state, "1")
        self.assertGreaterEqual(len(proj.ops(b"PW")), 2)

    def wait_for(self, check, timeout=8):
        deadline = time.time() + timeout
        while time.time() < deadline and not check():
            time.sleep(0.05)
        self.assertTrue(check())

    def test_power_off_repeats_while_refused(self):
        proj, plug = self.start(state="1", refuse_off=2)
        plug.send(command="PowerOff", host="127.0.0.1", port=proj.port, id="off")
        self.wait_for(lambda: proj.state == "0")
        self.assertEqual(len(proj.ops(b"PW")), 3)

    def test_input_repeats_during_warm_up(self):
        proj, plug = self.start(state="0", refuse_input=2)
        self.assertTrue(self.command("PowerOn")["ok"])
        plug.send(command="HDMI2", host="127.0.0.1", port=proj.port, id="in")
        self.wait_for(lambda: len(proj.ops(b"IP")) == 3)
        time.sleep(1)
        self.assertEqual(proj.ops(b"IP"), [(0x21, b"7")] * 3)  # and not again after its ACK

    def test_input_in_standby_fails(self):
        self.start(state="0")
        self.assertFalse(self.command("HDMI1")["ok"])

    def test_power_on_when_already_on(self):
        self.start(state="1")
        self.assertEqual(self.command("PowerOn"), {"id": "PowerOn", "ok": True})

    def test_manual_power_on_after_off_is_kept(self):
        proj, plug = self.start(state="1", cool_left=50)
        self.assertTrue(self.command("PowerOff")["ok"])
        time.sleep(1)  # cool-down seen: the power-off is done
        proj.state = "1"
        time.sleep(1)
        self.assertEqual(proj.state, "1")

    def test_pending_power_stays_with_its_projector(self):
        proj, plug = self.start(state="2", cool_left=3)
        other = FakeProjector(state="1")
        try:
            plug.send(command="PowerOn", host="127.0.0.1", port=proj.port, id="a")
            plug.send(command="Menu", host="127.0.0.1", port=other.port, id="b")
            self.wait_for(lambda: proj.state == "1")
            self.assertEqual(other.ops(b"PW"), [])
        finally:
            other.close()

    def test_manifest_matches_the_plugin(self):
        with open(os.path.join(ROOT, "manifest.json")) as f:
            commands = json.load(f)["device_definition"]["default_commands"]
        self.start(state="1")
        for c in commands:
            self.assertEqual(c["keyCode"], "PLUGIN:jvc-projector:" + c["name"])
            if not c["name"].startswith("Power"):
                self.assertTrue(self.command(c["name"])["ok"], c["name"])


class FakeHubApi:
    """GET /api/inventory of the Hub"""

    def __init__(self, devices):
        self.devices = devices
        api = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                body = json.dumps({"devices": api.devices}, indent=1).encode()
                self.send_response(200 if self.path == "/api/inventory" else 404)
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *args):
                pass

        class Server(http.server.ThreadingHTTPServer):
            allow_reuse_address = True

        self.server = Server(("127.0.0.1", API_PORT), Handler)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def close(self):
        self.server.shutdown()
        self.server.server_close()


class StateTests(PluginCase):
    """The power state reported to the Hub"""

    def start_with(self, source="plugin", **proj_args):
        self.proj = FakeProjector(**proj_args)
        self.api = FakeHubApi([
            {"id": "7", "plugin": "other", "stateSource": "plugin", "config": {"host": "127.0.0.1"}},
            {"id": "12", "plugin": "jvc-projector", "stateSource": source, "commands": [{"name": "PowerOn"}],
             "config": {"host": "127.0.0.1", "port": self.proj.port}}])
        self.addCleanup(self.api.close)
        self.plugin = Plugin(self.binary, self.workdir)

    def state(self, power, timeout=6):
        """Waits for a report with this power; the entry of the projector"""
        end = time.time() + timeout
        while time.time() < end:
            msg = self.plugin.reply(max(0.05, end - time.time()))
            if msg and "states" in msg:
                self.assertEqual(msg["reporter"], "jvc-projector")
                self.assertEqual([s["device"] for s in msg["states"]], ["12"])
                if msg["states"][0]["power"] == power:
                    return msg["states"][0]
        self.fail("no report with power " + power)

    def test_reported_without_a_command(self):
        self.start_with(state="1")
        self.assertTrue(self.state("on")["available"])

    def test_follows_the_projectors_own_remote(self):
        self.start_with(state="0")
        self.state("off")
        self.proj.state = "1"
        self.state("on")

    def test_warming_up_is_on_and_cooling_is_off(self):
        self.start_with(state="3")
        self.state("on")
        self.proj.cool_left = 1000
        self.proj.state = "2"
        self.state("off")

    def test_follows_a_command(self):
        self.start_with(state="0")
        self.state("off")
        self.plugin.send(command="PowerOn", host="127.0.0.1", port=self.proj.port, id="on")
        self.state("on")

    def test_error_is_unknown(self):
        self.start_with(state="4")
        self.assertTrue(self.state("unknown")["available"])

    def test_unreachable_is_unknown(self):
        self.start_with(state="1")
        self.state("on")
        self.proj.close()
        proj, self.proj = self.proj, None
        self.assertFalse(self.state("unknown")["available"])

    def test_repeated_while_nothing_changes(self):
        self.start_with(state="1")
        self.state("on")
        self.state("on")

    def test_reports_keep_the_hubs_distance(self):
        """The Hub drops a report that follows another too soon, and an empty one says nothing"""
        self.start_with(state="0")
        times = []
        for i in range(6):
            msg = self.plugin.reply(3)
            times.append(time.time())
            self.assertTrue(msg["states"])
            self.proj.state = "1" if i % 2 else "0"
        self.assertGreater(min(b - a for a, b in zip(times, times[1:])), 0.35)

    def test_not_reported_without_the_setting(self):
        self.start_with(source="commands", state="1")
        self.assertIsNone(self.plugin.reply(2))
        self.assertEqual(self.proj.frames, [])


if __name__ == "__main__":
    unittest.main(verbosity=2)
