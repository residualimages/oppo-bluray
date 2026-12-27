import json
import os
import socket
import subprocess
import tempfile
import threading
import time


def run_test():
    connections = 0
    received = []

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.bind(("127.0.0.1", 0))
    srv.listen(5)
    tcp_port = srv.getsockname()[1]

    disc_probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    disc_probe.bind(("127.0.0.1", 0))
    disc_port = disc_probe.getsockname()[1]
    disc_probe.close()

    def accept_loop():
        nonlocal connections
        while True:
            try:
                conn, _ = srv.accept()
                connections += 1
                buf = b""
                while True:
                    chunk = conn.recv(64)
                    if not chunk:
                        break
                    buf += chunk
                    while b"\r" in buf:
                        line, buf = buf.split(b"\r", 1)
                        received.append(line + b"\r")
                        if line == b"#PON":
                            conn.sendall(b"@OK ON\r")
                        elif line == b"#PLA":
                            conn.sendall(b"@OK PLAY\r")
                        elif line == b"#QPW":
                            conn.sendall(b"@OK ON\r")
                        elif line == b"#QPL":
                            conn.sendall(b"@OK PLAY\r")
                        else:
                            conn.sendall(b"@OK\r")
                conn.close()
            except OSError:
                break

    threading.Thread(target=accept_loop, daemon=True).start()

    with tempfile.TemporaryDirectory() as tmp:
        sock_path = os.path.join(tmp, "oppo-bluray.sock")
        reply_path = os.path.join(tmp, "reply.sock")

        reply_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        reply_sock.bind(reply_path)
        reply_sock.settimeout(2.0)

        env = os.environ.copy()
        env["OPPO_DISCOVERY_PORT"] = str(disc_port)
        proc = subprocess.Popen(["./oppo-bluray/oppo-bluray", sock_path], env=env)

        for _ in range(50):
            if os.path.exists(sock_path):
                break
            time.sleep(0.05)

        # 1. Simulate OPPO UDP discovery announcement on local discovery port
        announcer = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        announcer.sendto(
            f"NOTIFY * HTTP/1.1\r\nSERVER: OPPO UDP-203\r\nPort: {tcp_port}\r\n\r\n".encode(),
            ("127.0.0.1", disc_port),
        )
        announcer.close()
        time.sleep(0.15)

        # 2. Send commands with ip_address="auto" (relies on UDP discovery + persistent TCP)
        for cmd in ("PowerOn", "Play", "QueryStatus"):
            payload = {
                "plugin_id": "oppo-bluray",
                "device_id": "oppo-1",
                "command": cmd,
                "action": "tap",
                "config": {"ip_address": "auto", "port": 0},
            }
            reply_sock.sendto(json.dumps(payload).encode(), sock_path)
            time.sleep(0.15)

        # 3. Collect state & discovery JSON feedback from plugin
        messages = []
        while True:
            try:
                raw, _ = reply_sock.recvfrom(2048)
                messages.append(json.loads(raw.decode()))
            except socket.timeout:
                break

        proc.terminate()
        proc.wait(timeout=2)
        reply_sock.close()

    srv.close()

    assert connections == 1, f"Expected 1 persistent TCP connection, got {connections}"
    assert (
        b"#PON\r" in received and b"#PLA\r" in received and b"#QPW\r" in received
    ), f"Missing wire commands: {received}"
    states = [m for m in messages if m.get("type") == "state"]
    assert any(
        s.get("power") == "on" and s.get("playback") == "playing" for s in states
    ), f"Missing state feedback: {messages}"
    print(
        "PASS: Persistent TCP (1 conn), UDP auto-discovery, and live state feedback verified:",
        states[-1],
    )


if __name__ == "__main__":
    run_test()
    
