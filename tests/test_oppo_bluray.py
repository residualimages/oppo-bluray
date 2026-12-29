#!/usr/bin/env python3
import json
import os
import socket
import subprocess
import tempfile
import threading
import time
import unittest


class MockOppoTcpServer:
    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(5)
        self.sock.settimeout(0.2)
        self.port = self.sock.getsockname()[1]
        self.running = True
        self.connection_count = 0
        self.received_commands = []
        self.client_conns = []
        self.lock = threading.Lock()
        self.thread = threading.Thread(target=self._accept_loop, daemon=True)
        self.thread.start()

    def _accept_loop(self):
        while self.running:
            try:
                conn, _ = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            with self.lock:
                self.connection_count += 1
                self.client_conns.append(conn)
            t = threading.Thread(target=self._client_loop, args=(conn,), daemon=True)
            t.start()

    def _client_loop(self, conn):
        conn.settimeout(0.2)
        buf = b""
        while self.running:
            try:
                data = conn.recv(256)
                if not data:
                    break
                buf += data
                while b"\r" in buf:
                    line, buf = buf.split(b"\r", 1)
                    cmd = line.decode("ascii", errors="ignore").strip()
                    if not cmd:
                        continue
                    with self.lock:
                        self.received_commands.append(cmd)
                    if cmd == "#QPW":
                        conn.sendall(b"@QPW OK ON\r")
                    elif cmd == "#QPL":
                        conn.sendall(b"@QPL OK PLAY\r")
                    elif cmd.startswith("#"):
                        conn.sendall(f"@{cmd[1:]} OK\r".encode("ascii"))
            except socket.timeout:
                continue
            except OSError:
                break
        try:
            conn.close()
        except OSError:
            pass

    def close_active_clients(self):
        with self.lock:
            for c in self.client_conns:
                try:
                    c.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                try:
                    c.close()
                except OSError:
                    pass
            self.client_conns.clear()

    def stop(self):
        self.running = False
        self.close_active_clients()
        try:
            self.sock.close()
        except OSError:
            pass
        self.thread.join(timeout=1.0)


class TestOppoBlurayDaemon(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
        cls.bin_path = os.path.join(repo_root, "oppo-bluray")
        if not os.path.exists(cls.bin_path):
            subprocess.run(
                ["cc", "-Os", "-Wall", "-Wextra", "-std=c99", "-o", cls.bin_path, os.path.join(repo_root, "main.c")],
                check=True,
            )

    def setUp(self):
        self.tmpdir = tempfile.TemporaryDirectory()
        self.sock_path = os.path.join(self.tmpdir.name, "oppo-bluray.sock")
        self.server = MockOppoTcpServer()
        env = os.environ.copy()
        env["HARMONY_SOCKET"] = self.sock_path
        self.proc = subprocess.Popen([self.bin_path], env=env)
        deadline = time.time() + 3.0
        while time.time() < deadline and not os.path.exists(self.sock_path):
            time.sleep(0.02)
        self.assertTrue(os.path.exists(self.sock_path), "Plugin UNIX socket was not created")
        self.ipc_client = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)

    def tearDown(self):
        self.ipc_client.close()
        self.proc.terminate()
        try:
            self.proc.wait(timeout=2.0)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=1.0)
        self.server.stop()
        self.tmpdir.cleanup()

    def _send_ipc(self, payload):
        self.ipc_client.sendto(json.dumps(payload).encode("utf-8"), self.sock_path)

    def _wait_for_commands(self, expected, timeout=3.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            with self.server.lock:
                if all(cmd in self.server.received_commands for cmd in expected):
                    return
            time.sleep(0.03)
        with self.server.lock:
            self.fail(f"Timed out waiting for {expected}; got {self.server.received_commands}")

    def test_first_command_immediate_and_single_connection_reuse(self):
        self._send_ipc({
            "plugin_id": "oppo-bluray",
            "device_id": "1",
            "command": "PLUGIN:oppo-bluray:PowerOn",
            "action": "tap",
            "config": {"ip_address": "127.0.0.1", "port": self.server.port},
        })
        self._wait_for_commands(["#PON"])
        with self.server.lock:
            self.assertEqual(self.server.received_commands[0], "#PON")

        # Release action must not trigger a duplicate command
        self._send_ipc({
            "plugin_id": "oppo-bluray",
            "device_id": "1",
            "command": "PLUGIN:oppo-bluray:PowerOn",
            "action": "release",
            "config": {"ip_address": "127.0.0.1", "port": self.server.port},
        })
        time.sleep(0.1)

        self._send_ipc({
            "plugin_id": "oppo-bluray",
            "device_id": "1",
            "command": "Play",
            "action": "tap",
            "config": {"ip_address": "127.0.0.1", "port": self.server.port},
        })
        self._wait_for_commands(["#PON", "#PLA"])
        with self.server.lock:
            self.assertEqual(self.server.connection_count, 1)
            self.assertEqual(self.server.received_commands, ["#PON", "#PLA"])

    def test_reconnect_on_dropped_socket(self):
        self._send_ipc({
            "plugin_id": "oppo-bluray",
            "device_id": "1",
            "command": "PowerOn",
            "action": "tap",
            "config": {"ip_address": "127.0.0.1", "port": self.server.port},
        })
        self._wait_for_commands(["#PON"])

        self.server.close_active_clients()
        time.sleep(0.15)

        self._send_ipc({
            "plugin_id": "oppo-bluray",
            "device_id": "1",
            "command": "Pause",
            "action": "tap",
            "config": {"ip_address": "127.0.0.1", "port": self.server.port},
        })
        self._wait_for_commands(["#PON", "#PAU"])
        with self.server.lock:
            self.assertGreaterEqual(self.server.connection_count, 2)


if __name__ == "__main__":
    unittest.main()
