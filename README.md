# OPPO / Magnetar Blu-ray IP Control (`oppo-bluray`)

[![CI Build & Test](https://github.com/residualimages/oppo-bluray/actions/workflows/ci.yml/badge.svg)](https://github.com/residualimages/oppo-bluray/actions/workflows/ci.yml)

Local TCP/IP network control plugin for **Harmony-NG** supporting **OPPO**, **Magnetar**, **Reavon**, and compatible 4K Ultra HD Blu-ray players.

## Features

* **Persistent TCP Keep-Alive:** Maintains an open TCP control socket (`SO_KEEPALIVE`, `#SVM 2`) for zero-latency button presses without per-command handshake overhead.
* **Live Status Feedback:** Polls `#QPW` (power) and `#QPL` (playback state) and listens for unsolicited `@UPW` / `@UPL` updates from the player.
* **Dual-Protocol Auto-Discovery:** Automatically locates players on the LAN via both OPPO/Magnetar UDP multicast/broadcast (`239.255.255.251:7624`) and standard UPnP SSDP (`239.255.255.250:1900`), probing the player's control port (`23`, `8102`, or `48360`) automatically.
* **Zero External Dependencies:** Single static/uClibc C micro-daemon (`< 40 KB`) compiled for both Harmony-NG `v4` and `v4-time64` hubs.

---

## Supported Players & Default Ports

| Brand / Model Family | Default TCP Port | Auto-Discovery | Notes |
| :--- | :---: | :---: | :--- |
| **OPPO UDP-203 / UDP-205** | `23` | SSDP (`1900`) + UDP (`7624`) | Set **Standby Mode** to **Network Standby** for IP wake (`PowerOn`) |
| **OPPO BDP-103 / BDP-105 / BDP-93 / BDP-95** | `48360` | SSDP (`1900`) + UDP (`7624`) | Legacy BDP series uses port `48360` |
| **Magnetar UDP800 / UDP900 (MKI & MKII)** | `8102` | SSDP (`1900`) + UDP (`7624`) | Uses identical `#CMD\r` protocol on port `8102` |
| **Reavon UBR-X100 / UBR-X200** | `23` | SSDP (`1900`) + UDP (`7624`) | Compatible `#CMD\r` ASCII protocol |

---

## Player Preparation

1. On your Blu-ray player, open **Setup > Network Setup** and verify **IP Control** is set to **On** (enabled by default).
2. Open **Setup > Device Setup > Standby Mode** and select **Network Standby** (instead of *Energy Efficient*). This keeps the player's network interface powered when off so `PowerOn` (`#PON\r`) and discovery packets work while the player is in standby.

---

## Installation in Harmony-NG

### Option 1: Community Plugin Marketplace (Recommended)
1. Open your Harmony-NG Hub Web UI (`http://<HUB_IP>:8089`).
2. Navigate to **Plugins & Marketplace > Repositories**.
3. Click **Add Repository** and paste:
   ```text
   https://github.com/residualimages/oppo-bluray/releases/latest/download/repository.json
   ```
   *(If testing a pre-release tag, use `https://github.com/residualimages/oppo-bluray/releases/download/<tag>/repository.json`.)*
4. Switch to the **Available** tab, locate **OPPO / Magnetar Blu-ray IP Control**, and click **Install**.

### Option 2: Manual / Dev Install via HTTP API
Download the archive matching your Hub firmware (`oppo-bluray-plugin-v4-time64.tar.gz` for Harmony-NG 4.0+, or `oppo-bluray-plugin.tar.gz` for legacy `v4`) from the [Releases](https://github.com/residualimages/oppo-bluray/releases) page and upload it via **Plugins & Marketplace > Install from Archive**.

---

## Configuration & Usage

### Adding as a Standalone Device
1. In **Plugins & Marketplace > Installed**, click **Add Device** on **OPPO / Magnetar Blu-ray IP Control** (or go to **Devices > Add Device** and choose **OPPO / Magnetar Blu-ray**).
2. Configure the connection settings:
   * **IP Address:** Enter your player's static/DHCP-reserved IP address (e.g., `192.168.1.100`) for instant connection on boot, or leave as `auto` to use UDP/SSDP auto-discovery.
   * **Port:** `23` for OPPO UDP-203/205 & Reavon, `8102` for Magnetar UDP800/900, or `48360` for OPPO BDP-103/105 (`0` auto-detects).

### Attaching to an Existing IR Device (Combined Device)
If you already have an IR-controlled OPPO device configured in your Activities:
1. Open the device's **Settings** page in Harmony-NG and switch its type to **Combined Device**.
2. Add **OPPO / Magnetar Blu-ray** as a secondary plugin transport and enter your player's **IP Address** and **Port**.
3. Rebind individual buttons (such as `PowerOn`, `Play`, `Pause`, `DirectionUp`, etc.) to `PLUGIN:oppo-bluray:<Command>` while keeping IR as a fallback if desired.

---

## Supported Commands

All commands map to `PLUGIN:oppo-bluray:<Command>`:

| Category | Harmony-NG Command Names |
| :--- | :--- |
| **Power & Status** | `PowerOn`, `PowerOff`, `PowerToggle`, `QueryStatus`, `Discover` |
| **Transport** | `Play`, `Pause`, `Stop`, `FastForward`, `Rewind`, `SkipForward`, `SkipBackward`, `Step`, `Slow`, `Eject` |
| **Navigation** | `DirectionUp`, `DirectionDown`, `DirectionLeft`, `DirectionRight`, `Select`, `Home`, `Menu`, `PopupMenu`, `Return`, `Setup`, `Option`, `Info` |
| **Playback & AV** | `Audio`, `Subtitle`, `Angle`, `Zoom`, `Repeat`, `ABRepeat`, `PureAudio`, `Dimmer`, `Resolution`, `HDR`, `3D`, `Picture`, `AVSync`, `Input`, `PageUp`, `PageDown` |
| **Numbers** | `Number0` – `Number9` |
| **Color Keys** | `Red`, `Green`, `Yellow`, `Blue` |
| **Volume** | `VolumeUp`, `VolumeDown`, `Mute` |
| **Raw Passthrough** | Any 3-letter OPPO ASCII command (e.g., `RAW:QVR` or `QVR` for firmware version) |

---

## Building from Source

```bash
# Native host build & automated test suite
make
python3 tests/test_oppo_bluray.py
make clean
```

Cross-compiled MIPS32 big-endian releases (`v4` and `v4-time64`) are built automatically via GitHub Actions whenever a `v*` tag is pushed.

## License

MIT License — see [LICENSE](LICENSE) for details.
