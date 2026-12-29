# OPPO / Magnetar Blu-ray IP Control (`oppo-bluray`)

Native TCP/IP control plugin for **Harmony-NG (v4.1+)** supporting **OPPO** (BDP-83, BDP-93/95, BDP-103/105, UDP-203/205) and **Magnetar** (UDP800, UDP900) Blu-ray players over a persistent TCP connection with `#QPW` keep-alive polling.

## Supported Models & Default TCP Ports

| Model Series | Default TCP Port | Notes |
| :--- | :---: | :--- |
| **OPPO UDP-203 / UDP-205** | `23` | Raw Telnet/ASCII IP control over Ethernet or Wi-Fi |
| **OPPO BDP-103 / BDP-105** | `48360` | Legacy TCP control port |
| **OPPO BDP-93 / BDP-95** | `48360` | Legacy TCP control port |
| **OPPO BDP-83** | `19999` | Requires firmware with RS-232 over IP enabled |
| **Magnetar UDP800 / UDP900** | `8102` | Compatible OPPO ASCII command set |

## Player Preparation

1. Assign a **static IP address** (or DHCP reservation) to your Blu-ray player.
2. Enable **Network Standby** on the player so `#PON` (`PowerOn`) can wake the unit over TCP while powered off:
   - **OPPO UDP-203 / UDP-205:** *Setup -> Network Setup -> Network Control / Standby Mode -> On*
   - **OPPO BDP-103 / BDP-105:** *Setup -> Device Setup -> Standby Mode -> Network Standby*

## Installation on Harmony-NG (v4.1+)

1. Open the **Harmony-NG Web UI** (`http://<hub-ip>:8089`) and open **Plugins & Marketplace -> Repositories**.
2. Add the release URL (or `repository.json` URL), then install **OPPO / Magnetar Blu-ray IP Control** from the **Marketplace** tab.
3. Open **Device Studio -> Add Device**, choose **OPPO / Magnetar Blu-ray**, and enter:
   - **Player IP Address** (e.g., `192.168.1.50`)
   - **TCP Control Port** (`23`, `48360`, `19999`, or `8102`)
   - **Player Model Series**

## Building & Testing Locally

```sh
# Build native binary
make

# Run virtual AF_UNIX + mock TCP server integration tests
python3 -u tests/test_oppo_bluray.py -v
```

### Cross-Compiling for the Harmony Hub (MIPS32 Big-Endian / uClibc-ng)

Harmony Hub hardware runs an Atheros AR9330 (MIPS 24Kc big-endian) CPU with uClibc-ng:

```sh
mips-buildroot-linux-uclibc-gcc -Os -Wall -Wextra -std=c99 -s -o bin/oppo-bluray main.c
```
