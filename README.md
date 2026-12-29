# OPPO / Magnetar Blu-ray IP Control (`oppo-bluray`)

TCP/IP network control and bidirectional status feedback plugin for **Harmony-NG** (`v4` and `v4-time64` architectures), supporting **OPPO** (`BDP-83`, `BDP-93/95`, `BDP-103/105`, `UDP-203/205`) and **Magnetar** (`UDP800`, `UDP900`) Blu-ray players.

## Features

- **Direct Persistent TCP Control:** Connects directly to your player's static IPv4 address and TCP control port with `TCP_NODELAY` and `SO_KEEPALIVE`—no UDP/SSDP discovery conflicts.
- **Bidirectional Status Feedback:** Polls and parses power state (`QPW` / `UPW`) and playback state (`QPL` / `UPL`) across both verbose (`@QPW OK ON`) and concise (`@OK ON`) firmware response formats.
- **Automatic Reconnection:** Automatically recovers dropped TCP sessions and refreshes player state on connect.
- **Full Remote Command Set:** Includes transport, navigation, menu, audio/subtitle, discrete power, HDMI/input switching, HDR, Pure Audio, and numeric keypad commands.

## Supported Models & Default TCP Ports

| Player Series | Models | Default TCP Port |
| :--- | :--- | :---: |
| **OPPO 4K UHD** | UDP-203, UDP-205 | `23` |
| **OPPO BDP-10X** | BDP-103, BDP-103D, BDP-105, BDP-105D | `48360` |
| **OPPO BDP-9X** | BDP-93, BDP-95 | `48360` |
| **OPPO BDP-8X** | BDP-83, BDP-83SE | `19999` |
| **Magnetar** | UDP800, UDP900 | `8102` |

## Player Preparation

1. Assign a **static IP address** (or DHCP reservation) to your Blu-ray player on your local network.
2. Enable **Network Control** in the player's network settings menu if applicable.
3. For discrete `PowerOn` (`#PON`) over IP, ensure **Network Standby** / **Quick Start** is enabled on your player so its Ethernet interface stays active while powered off.

## Harmony-NG Configuration

When adding the device in **Harmony-NG Device Studio** or the **Community Plugin Store**:

- **IP Address (`ip_address`):** Enter the player's static IPv4 address (e.g., `192.168.1.100`).
- **TCP Control Port (`port`):** Enter the port matching your player model (`23`, `48360`, `19999`, or `8102`).
- **Player Model (`model`):** Select your player generation (`udp-20x`, `bdp-10x`, `bdp-9x`, `bdp-83`, or `magnetar`).

## Repository Layout

```text
.
├── manifest.json             # Harmony-NG plugin metadata & config fields
├── devices/
│   └── oppo-bluray.json      # Transport settings, status mappings, and command table
├── main.c                    # Lightweight C TCP control & status daemon
├── tests/
│   └── test_oppo_bluray.py   # Mock TCP server integration test suite
└── README.md                 # Documentation and setup instructions
```

## Building & Testing

### Compile Locally

```bash
cc -std=c11 -Wall -Wextra -O2 main.c -o bin/oppo-bluray
```

### Run Mock TCP Server Tests

```bash
python3 tests/test_oppo_bluray.py
```

### Standalone CLI Smoke Test

```bash
./bin/oppo-bluray --ip 192.168.1.100 --port 23 --model udp-20x
```

## License

MIT
