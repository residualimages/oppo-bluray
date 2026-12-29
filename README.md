> **Note:** This standalone repository is a personal development sandbox. The official, signed plugin and curated device template are maintained in [**Harmony-NG/harmony-ng-plugins**](https://github.com/Harmony-NG/harmony-ng-plugins) (and available directly in the Harmony-NG Hub Marketplace).

# OPPO / Magnetar Blu-ray IP Control (`oppo-bluray`)

TCP/IP network control plugin for **Harmony-NG** (`v4-time64` / Harmony-NG 4.0+) supporting **OPPO Digital** and **Magnetar** Blu-ray disc players.

## Supported Players & Default TCP Ports

| Brand / Model Series | Default TCP Port | Notes |
| :--- | :--- | :--- |
| **OPPO UDP-203 / UDP-205** | `23` | Enable **Network Control** and **Network Standby** in player setup |
| **OPPO BDP-103 / BDP-103D / BDP-105 / BDP-105D** | `48360` | Enable **Network Control** in player setup |
| **OPPO BDP-93 / BDP-95** | `48360` | Enable **Network Control** in player setup |
| **OPPO BDP-83 / BDP-83SE** | `19999` | Requires RS-232/IP bridge or firmware with TCP control |
| **Magnetar UDP800 / UDP900** | `8102` | Enable **Network Control** and **Network Standby** in player setup |

## Prerequisites on the Blu-ray Player

1. Assign a **static IPv4 address** (or DHCP reservation) to your Blu-ray player.
2. Open the player's **Setup Menu -> Network Setup** and enable:
   * **Network Control** (`On`)
   * **Standby Mode -> Network Standby** (`On` — required so discrete `PowerOn` works while the player is turned off)

## Installation on Harmony-NG (`v4-time64`)

### Option A: Install via Plugin Repository URL (Recommended)
1. Open the Harmony-NG Web UI (`http://<hub-ip>:8089`) and go to **Plugins & Marketplace -> Repositories**.
2. Add the `repository.json` URL for the latest release:
   ```text
   https://github.com/residualimages/oppo-bluray/releases/latest/download/repository.json
   ```
3. Switch to the **Marketplace** tab, locate **OPPO / Magnetar Blu-ray IP Control**, and click **Install**.

### Option B: Direct Archive Upload
1. Download `oppo-bluray-v1.2.0-v4-time64.tar.gz` from the [GitHub Releases](https://github.com/residualimages/oppo-bluray/releases) page.
2. In **Plugins & Marketplace**, click **Upload Archive (`.tar.gz`)** and select the downloaded file.

## Device Configuration

In **Device Studio** (either when adding a new **OPPO / Magnetar Blu-ray** device or when assigning plugin commands to an existing Blu-ray device), configure the two required fields:

* **Player IP Address** — Static IPv4 address of your player (e.g., `192.168.1.50`).
* **TCP Control Port** — Enter the port for your model series (`23` for UDP-203/205, `48360` for BDP-93/95/103/105, `19999` for BDP-83, or `8102` for Magnetar).

## Protocol & Architecture Details

* **IPC Transport:** Listens on `$HARMONY_SOCKET` (`/tmp/plugins/oppo-bluray.sock`) via `AF_UNIX` `SOCK_DGRAM` and filters `release` actions to prevent double-firing.
* **Persistent TCP Session:** Maintains a single `TCP_NODELAY` + `SO_KEEPALIVE` socket to the player, settles `150 ms` on initial wake-up so the first command transmits cleanly, sends `#<CMD>
` commands immediately, and polls `#QPW
` every 15 seconds while idle.
* **Target Platform:** Built for `v4-time64` (MIPS32 big-endian Atheros AR9330 with uClibc-ng 64-bit `time_t`).

## Building & Testing Locally

```bash
# Build native test binary
make clean && make

# Run virtual AF_UNIX & mock TCP integration tests
python3 -u tests/test_oppo_bluray.py -v
```
