import json, os, socket, subprocess, tempfile, threading, time

def run_test():
    received = []
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.bind(("127.0.0.1", 0))
    srv.listen(5)
    port = srv.getsockname()[1]

    def accept_loop():
        while True:
            try:
                conn, _ = srv.accept()
                data = conn.recv(64)
                if data:
                    received.append(data)
                    conn.sendall(b"@OK\r")
                conn.close()
            except OSError:
                break

    threading.Thread(target=accept_loop, daemon=True).start()

    with tempfile.TemporaryDirectory() as tmp:
        sock_path = os.path.join(tmp, "oppo-bluray.sock")
        proc = subprocess.Popen(["./oppo-bluray/oppo-bluray", sock_path])
        for _ in range(50):
            if os.path.exists(sock_path):
                break
            time.sleep(0.05)

        cli = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        for cmd in ("PowerOn", "Play", "Eject"):
            payload = {
                "plugin_id": "oppo-bluray",
                "device_id": "1",
                "command": cmd,
                "action": "tap",
                "config": {"ip_address": "127.0.0.1", "port": port}
            }
            cli.sendto(json.dumps(payload).encode(), sock_path)
            time.sleep(0.1)

        proc.terminate()
        proc.wait(timeout=2)
        cli.close()

    srv.close()
    assert received == [b"#PON\r", b"#PLA\r", b"#EJT\r"], f"Unexpected wire data: {received}"
    print("PASS: OPPO/Magnetar TCP wire commands verified:", received)

if __name__ == "__main__":
    run_test()
