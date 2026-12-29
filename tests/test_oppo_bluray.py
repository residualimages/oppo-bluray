#!/usr/bin/env python3
"""Virtual integration tests for the Harmony-NG v4.1+ oppo-bluray C plugin."""

import json
import os
import shutil
import socket
import subprocess
import tempfile
import threading
import time
import unittest


REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
BINARY_PATH = os.path.join(REPO_ROOT, "oppo-bluray")


class MockOppoTcpServer:
    """Simulates an OPPO Blu-ray player over a persistent TCP connection."""

    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(5)
        self.port = self.sock.getsockname()[1]

        self.power = "OFF"
        self.playback = "NO DISC"
        self.received_commands = []
        self.connection_count = 0
        self._clients = []
        self._lock = threading.Lock()
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._accept_loop, daemon=True)

    def start(self):
        self._thread.start()

    def stop(self):
        self._stop.set()
        try:
            self.sock.close()
        except OSError:
            pass
        self.drop_active_clients()
        self._thread.join(timeout=2)

    def drop_active_clients(self):
        with self._lock:
            clients = list(self._clients)
            self._clients.clear()
        for conn in clients:
            try:
                conn.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                conn.close()
            except OSError:
                pass

    def _accept_loop(self):
        self.sock.settimeout(0.2)
        while not self._stop.is_set():
            try:
                conn, _ = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break

            with self._lock:
                self.connection_count += 1
                self._clients.append(conn)

            t = threading.Thread(target=self._client_loop, args=(conn,), daemon=True)
            t.start()

    def _client_loop(self, conn):
        conn.settimeout(0.2)
        buf = b""
        try:
            while not self._stop.is_set():
                try:
                    data = conn.recv(1024)
                except socket.timeout:
                    continue
                except OSError:
                    break
                if not data:
                    break
                buf += data
                while b"\r" in buf:
                    raw, buf = buf.split(b"\r", 1)
                    cmd = raw.decode("ascii", errors="replace").strip()
                    if not cmd:
                        continue
                    with self._lock:
                        self.received_commands.append(cmd)
                    resp = self._handle_command(cmd)
                    if resp:
                        conn.sendall((resp + "\r").encode("ascii"))
        finally:
            with self._lock:
                if conn in self._clients:
                    self._clients.remove(conn)
            try:
                conn.close()
            except OSError:
                pass

    def _handle_command(self, cmd):
        if cmd == "#QPW":
            return f"@QPW OK {self.power}"
        if cmd == "#QPL":
            return f"@QPL OK {self.playback}"
        if cmd == "#PON":
            self.power = "ON"
            return "@PON OK ON"
        if cmd == "#POF":
            self.power = "OFF"
            self.playback = "STOP"
            return "@POF OK OFF"
        if cmd == "#PLA":
            self.power = "ON"
            self.playback = "PLAY"
            return "@PLA OK PLAY"
        if cmd == "#PAU":
            self.playback = "PAUSE"
            return "@PAU OK PAUSE"
        if cmd == "#STP":
            self.playback = "STOP"
            return "@STP OK STOP"
        return f"@{cmd.lstrip('#')} OK"


class TestOppoBlurayHarmonyNG(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not os.path.exists(BINARY_PATH):
            subprocess.run(["make"], cwd=REPO_ROOT, check=True)

    def setUp(self):
        self.tmpdir = tempfile.mkdtemp(prefix="oppo_ng_")
        self.socket_path = os.path.join(self.tmpdir, "oppo-bluray.sock")
        self.server = MockOppoTcpServer()
        self.server.start()

        env = os.environ.copy()
        env["HARMONY_PLUGIN_ID"] = "oppo-bluray"
        env["HARMONY_SOCKET"] = self.socket_path
        env["HARMONY_PLUGIN_DATA"] = self.tmpdir

        self.proc = subprocess.Popen(
            [BINARY_PATH],
            cwd=REPO_ROOT,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

        deadline = time.time() + 3.0
        while time.time() < deadline and not os.path.exists(self.socket_path):
            time.sleep(0.05)
        self.assertTrue(os.path.exists(self.socket_path), "Plugin failed to bind HARMONY_SOCKET")

        self.tx_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)

    def tearDown(self):
        try:
            self.tx_sock.close()
        except OSError:
            pass
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        if self.proc.stdout:
            self.proc.stdout.close()
        if self.proc.stderr:
            self.proc.stderr.close()
        self.server.stop()
        shutil.rmtree(self.tmpdir, ignore_errors=True)

    def _send_dgram(self, command, action="tap"):
        payload = {
            "plugin_id": "oppo-bluray",
            "device_id": "1",
            "device_name": "OPPO UDP-203",
            "hub_name": "Harmony Living",
            "command": command,
            "action": action,
            "value": 0,
            "ts": int(time.time()),
            "config": {
                "ip_address": "127.0.0.1",
                "port": self.server.port,
                "model": "udp-20x",
            },
        }
        self.tx_sock.sendto(json.dumps(payload).encode("utf-8"), self.socket_path)

    def _wait_for_command(self, expected, timeout=3.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            with self.server._lock:
                if expected in self.server.received_commands:
                    return
            time.sleep(0.05)
        with self.server._lock:
            seen = list(self.server.received_commands)
        self.fail(f"Timed out waiting for {expected!r}. Received: {seen}")

    def test_single_tcp_connection_and_command_dispatch(self):
        self._send_dgram("PowerOn", action="tap")
        self._wait_for_command("#QPW")
        self._wait_for_command("#QPL")
        self._wait_for_command("#PON")

        # Release events must be ignored so commands do not double-fire
        self._send_dgram("Play", action="release")
        time.sleep(0.15)
        with self.server._lock:
            self.assertNotIn("#PLA", self.server.received_commands)

        # Prefixed Harmony-NG keyCode command must map cleanly and reuse the same socket
        self._send_dgram("PLUGIN:oppo-bluray:Play", action="tap")
        self._wait_for_command("#PLA")
        self.assertEqual(self.server.connection_count, 1)

    def test_transparent_reconnect_after_socket_drop(self):
        self._send_dgram("PowerOn", action="tap")
        self._wait_for_command("#PON")
        self.assertEqual(self.server.connection_count, 1)

        # Simulate remote player closing idle TCP socket
        self.server.drop_active_clients()
        time.sleep(0.15)

        # Next command should transparently reconnect and deliver #STP
        self._send_dgram("Stop", action="tap")
        self._wait_for_command("#STP")
        self.assertGreaterEqual(self.server.connection_count, 2)


if __name__ == "__main__":
    unittest.main()
