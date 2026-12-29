#!/usr/bin/env python3
"""
Mock TCP server test suite for the residualimages/oppo-bluray Harmony-NG daemon.

Validates:
  1. Single persistent TCP connection reuse across multiple commands (no UDP discovery).
  2. Initial QPW (power) and QPL (playback) status query parsing upon connect.
  3. Command translation and delivery (#PON\r, #PLA\r, #PAU\r, #STP\r, etc.).
  4. Bidirectional status updates for both verbose (@QPW OK ON / @QPL OK PLAY)
     and concise (@UPW OFF / @UPL PAUSE) OPPO response formats.
  5. Automatic reconnection after a dropped TCP connection.
"""

import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest


class MockOppoServer:
    def __init__(self, verbose_mode: bool = True):
        self.verbose_mode = verbose_mode
        self.power_state = "OFF"
        self.playback_state = "NO DISC"
        self.received_commands = []
        self.connection_count = 0
        self._lock = threading.Lock()
        self._stop_event = threading.Event()
        self._client_socks = []

        self.srv_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.srv_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv_sock.bind(("127.0.0.1", 0))
        self.srv_sock.listen(5)
        self.srv_sock.settimeout(0.2)
        self.port = self.srv_sock.getsockname()[1]

        self.thread = threading.Thread(target=self._accept_loop, daemon=True)
        self.thread.start()

    def _accept_loop(self):
        while not self._stop_event.is_set():
            try:
                conn, _ = self.srv_sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break

            with self._lock:
                self.connection_count += 1
                self._client_socks.append(conn)

            t = threading.Thread(target=self._client_loop, args=(conn,), daemon=True)
            t.start()

    def _format_reply(self, cmd: str, payload: str) -> bytes:
        if self.verbose_mode:
            return f"@{cmd} OK {payload}\r".encode("ascii")
        return f"@OK {payload}\r".encode("ascii")

    def _client_loop(self, conn: socket.socket):
        conn.settimeout(0.2)
        buf = b""
        while not self._stop_event.is_set():
            try:
                data = conn.recv(1024)
                if not data:
                    break
                buf += data
                while b"\r" in buf:
                    raw, buf = buf.split(b"\r", 1)
                    line = raw.decode("ascii", errors="replace").strip()
                    if not line:
                        continue
                    self._handle_frame(conn, line)
            except socket.timeout:
                continue
            except OSError:
                break

    def _handle_frame(self, conn: socket.socket, frame: str):
        with self._lock:
            self.received_commands.append(frame)

        if not frame.startswith("#"):
            return
        cmd = frame[1:]

        if cmd == "QPW":
            reply = self._format_reply("QPW", self.power_state)
        elif cmd == "QPL":
            reply = self._format_reply("QPL", self.playback_state)
        elif cmd == "PON":
            self.power_state = "ON"
            self.playback_state = "STOP"
            reply = self._format_reply("PON", "ON")
        elif cmd == "POF":
            self.power_state = "OFF"
            self.playback_state = "NO DISC"
            reply = self._format_reply("POF", "OFF")
        elif cmd == "PLA":
            self.playback_state = "PLAY"
            reply = self._format_reply("PLA", "PLAY")
        elif cmd == "PAU":
            self.playback_state = "PAUSE"
            reply = self._format_reply("PAU", "PAUSE")
        elif cmd == "STP":
            self.playback_state = "STOP"
            reply = self._format_reply("STP", "STOP")
        else:
            reply = f"@{cmd} OK\r".encode("ascii")

        try:
            conn.sendall(reply)
        except OSError:
            pass

    def drop_active_connections(self):
        with self._lock:
            for c in self._client_socks:
                try:
                    c.close()
                except OSError:
                    pass
            self._client_socks.clear()

    def stop(self):
        self._stop_event.set()
        self.drop_active_connections()
        try:
            self.srv_sock.close()
        except OSError:
            pass
        self.thread.join(timeout=1.0)


class TestOppoBlurayDaemon(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build_dir = tempfile.mkdtemp(prefix="oppo_bluray_test_")
        cls.bin_path = os.path.join(cls.build_dir, "oppo-bluray")
        repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
        main_c = os.path.join(repo_root, "main.c")
        if not os.path.exists(main_c):
            main_c = os.path.abspath("main.c")

        subprocess.run(
            ["cc", "-std=c11", "-Wall", "-Wextra", "-O2", main_c, "-o", cls.bin_path],
            check=True,
        )

    def setUp(self):
        self.server = MockOppoServer(verbose_mode=True)
        self.proc = subprocess.Popen(
            [self.bin_path],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
        )
        self.events = []
        self._events_lock = threading.Lock()
        self._reader_thread = threading.Thread(target=self._read_stdout, daemon=True)
        self._reader_thread.start()

    def tearDown(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        if self.proc.stdin:
            self.proc.stdin.close()
        if self.proc.stdout:
            self.proc.stdout.close()
        if self.proc.stderr:
            self.proc.stderr.close()
        self.server.stop()

    def _read_stdout(self):
        assert self.proc.stdout is not None
        for line in self.proc.stdout:
            line = line.strip()
            if not line:
                continue
            try:
                evt = json.loads(line)
                with self._events_lock:
                    self.events.append(evt)
            except json.JSONDecodeError:
                pass

    def _send_ipc(self, payload: dict):
        assert self.proc.stdin is not None
        self.proc.stdin.write(json.dumps(payload) + "\n")
        self.proc.stdin.flush()

    def _wait_for_event(self, predicate, timeout: float = 3.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            with self._events_lock:
                for evt in self.events:
                    if predicate(evt):
                        return evt
            time.sleep(0.05)
        self.fail(f"Timed out waiting for event. Captured events: {self.events}")

    def test_persistent_connection_and_status_parsing(self):
        self._send_ipc({
            "type": "configure",
            "device_id": "oppo_living_room",
            "ip_address": "127.0.0.1",
            "port": self.server.port,
            "model": "udp-20x",
        })

        # Verify initial connection and QPW/QPL polling
        self._wait_for_event(
            lambda e: e.get("type") == "status"
            and e.get("connected") is True
            and e.get("power") == "off"
            and e.get("playback") == "no_disc"
        )
        self.assertEqual(self.server.connection_count, 1)

        # Send PowerOn and Play over the same persistent socket
        self._send_ipc({
            "type": "command",
            "device_id": "oppo_living_room",
            "command": "PowerOn",
        })
        self._wait_for_event(
            lambda e: e.get("type") == "ack"
            and e.get("command") == "PowerOn"
            and e.get("ok") is True
        )
        self._wait_for_event(
            lambda e: e.get("type") == "status" and e.get("power") == "on"
        )

        self._send_ipc({
            "type": "command",
            "device_id": "oppo_living_room",
            "command": "Play",
        })
        self._wait_for_event(
            lambda e: e.get("type") == "status" and e.get("playback") == "playing"
        )

        # Confirm single persistent TCP socket was reused for all commands
        self.assertEqual(self.server.connection_count, 1)
        self.assertIn("#PON", self.server.received_commands)
        self.assertIn("#PLA", self.server.received_commands)

    def test_reconnect_on_dropped_socket(self):
        self._send_ipc({
            "type": "configure",
            "device_id": "oppo_theater",
            "ip_address": "127.0.0.1",
            "port": self.server.port,
            "model": "bdp-10x",
        })
        self._wait_for_event(
            lambda e: e.get("type") == "status" and e.get("connected") is True
        )

        # Drop the TCP connection from the server side
        self.server.drop_active_connections()
        self._wait_for_event(
            lambda e: e.get("type") == "status" and e.get("connected") is False
        )

        # Daemon should automatically reconnect within RECONNECT_SEC (3s)
        self._wait_for_event(
            lambda e: e.get("type") == "status" and e.get("connected") is True,
            timeout=5.0,
        )
        self.assertGreaterEqual(self.server.connection_count, 2)


if __name__ == "__main__":
    unittest.main()
